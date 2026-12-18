/*
 * klog.c - 内核环形日志与崩溃现场记录
 *
 *   1) 所有 kprintf 输出都会同时进一个 8 KiB 环形缓冲，用户态用
 *      SYS_KLOG 读出来（log 命令），SYS_KLOGCLEAR 清空。
 *   2) ring3 异常 / kpanic 时把 trap_frame 的关键寄存器、进程名、
 *      启动方式、墙上时钟格式化成一份文本，用户态用 SYS_CRASHINFO
 *      读取（crash 命令），可落盘到 C:\SYSTEM\CRASH.DMP。
 *
 * 崩溃文本放在独立缓冲里，不受环形日志覆盖影响。
 */
#include "kernel.h"

#define KLOG_SIZE   8192
#define CRASH_SIZE  1024

static char g_klog[KLOG_SIZE];
static u32  g_klog_head;          /* 最老一条的起始位置 */
static u32  g_klog_used;

static char g_crash_text[CRASH_SIZE];
static u32  g_crash_len;
static u32  g_crash_valid;

/* ---------------- 小工具（内核里没有 snprintf） ---------------- */

static char* app_str(char* p, char* end, const char* s)
{
    while (*s && p + 1 < end) *p++ = *s++;
    *p = 0;
    return p;
}

static char* app_hex0x(char* p, char* end, u64 v)
{
    char tmp[20];
    int n = 0, i;
    if (p + 2 < end) { *p++ = '0'; *p++ = 'x'; }
    if (!v) { if (p + 1 < end) *p++ = '0'; *p = 0; return p; }
    do {
        int d = (int)(v & 0xF);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    } while (v);
    for (i = n - 1; i >= 0 && p + 1 < end; --i) *p++ = tmp[i];
    *p = 0;
    return p;
}

static char* app_dec(char* p, char* end, u64 v)
{
    char tmp[24];
    int n = 0, i;
    if (!v) { if (p + 1 < end) *p++ = '0'; *p = 0; return p; }
    while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    for (i = n - 1; i >= 0 && p + 1 < end; --i) *p++ = tmp[i];
    *p = 0;
    return p;
}

static char* app_kv(char* p, char* end, const char* k, u64 v)
{
    p = app_str(p, end, k);
    p = app_hex0x(p, end, v);
    return p;
}

/* ---------------- 环形日志 ---------------- */

void klog_put(const char* s, u32 len)
{
    u32 i;
    if (!s || !len) return;
    if (len > KLOG_SIZE) { s += len - KLOG_SIZE; len = KLOG_SIZE; }
    for (i = 0; i < len; ++i) {
        u32 at = (g_klog_head + g_klog_used) % KLOG_SIZE;
        g_klog[at] = s[i];
        if (g_klog_used < KLOG_SIZE) ++g_klog_used;
        else g_klog_head = (g_klog_head + 1) % KLOG_SIZE;
    }
}

u32 klog_read(char* dst, u32 cap)
{
    u32 i, n = g_klog_used < cap ? g_klog_used : cap;
    for (i = 0; i < n; ++i)
        dst[i] = g_klog[(g_klog_head + i) % KLOG_SIZE];
    return n;
}

void klog_clear(void)
{
    g_klog_head = 0;
    g_klog_used = 0;
}

/* ---------------- 服务通知缓冲 ----------------
   ring3 服务（netd 等）的提示信息不再直接 printf 到屏幕，而是 push
   到这里；shell 用 SYS_NOTICE_LIST 取出，用 notice 命令查看。
   按条环形存储：每条一行，最多 NOTICE_MAX 条。 */
#define NOTICE_MAX  64
#define NOTICE_LINE 96

static char g_notices[NOTICE_MAX][NOTICE_LINE];
static u32  g_notice_seq[NOTICE_MAX];   /* 每条的序号 */
static u32  g_notice_head;          /* 最老一条 */
static u32  g_notice_n;
static u32  g_notice_next_seq;      /* 下一条要分配的序号 */

/* 追加一条通知：a0=文本 a1=长度。返回当前通知条数 */
int notice_push(const char* s, u32 len)
{
    u32 at, i;
    if (!s || !len) return (int)g_notice_n;
    at = (g_notice_head + g_notice_n) % NOTICE_MAX;
    if (len >= NOTICE_LINE) len = NOTICE_LINE - 1;
    for (i = 0; i < len; ++i) g_notices[at][i] = s[i];
    g_notices[at][len] = 0;
    g_notice_seq[at] = ++g_notice_next_seq;
    if (g_notice_n < NOTICE_MAX) ++g_notice_n;
    else g_notice_head = (g_notice_head + 1) % NOTICE_MAX;
    return (int)g_notice_n;
}

/* 读出全部通知为一段文本，格式 "序号 文本\r\n"。返回字节数 */
u32 notice_read(char* dst, u32 cap)
{
    char* p = dst;
    char* end = dst + cap - 1;
    u32 i;
    if (!dst || !cap) return 0;
    for (i = 0; i < g_notice_n; ++i) {
        const char* s = g_notices[(g_notice_head + i) % NOTICE_MAX];
        u32 seq = g_notice_seq[(g_notice_head + i) % NOTICE_MAX];
        if (p + 1 >= end) break;
        {
            char tmp[12];
            int n = 0, j;
            u32 v = seq;
            while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
            if (!n) tmp[n++] = '0';
            for (j = n - 1; j >= 0; --j) { if (p < end) *p++ = tmp[j]; }
        }
        if (p + 1 < end) *p++ = ' ';
        while (*s && p + 1 < end) *p++ = *s++;
        if (p + 2 < end) { *p++ = '\r'; *p++ = '\n'; }
    }
    *p = 0;
    return (u32)(p - dst);
}

void notice_clear(void)
{
    g_notice_head = 0;
    g_notice_n = 0;
    g_notice_next_seq = 0;
}
u32  notice_count(void) { return g_notice_n; }

/* ---------------- 崩溃现场 ---------------- */

u32 crash_valid(void) { return g_crash_valid; }
void crash_clear(void) { g_crash_valid = 0; g_crash_len = 0; }

u32 crash_copy(char* dst, u32 cap)
{
    u32 n = g_crash_len < cap ? g_crash_len : cap;
    u32 i;
    if (!g_crash_valid) return 0;
    for (i = 0; i < n; ++i) dst[i] = g_crash_text[i];
    return n;
}

void crash_record(struct trap_frame* tf, u32 vec, const char* why)
{
    char* p = g_crash_text;
    char* end = g_crash_text + sizeof(g_crash_text) - 1;
    struct thread* t = g_current;

    g_crash_len = 0;
    p = app_str(p, end, "=== Strange OS crash dump ===\n");
    if (why) {
        p = app_str(p, end, "reason: ");
        p = app_str(p, end, why);
        p = app_str(p, end, "\n");
    }
    p = app_str(p, end, "vector=");
    p = app_hex0x(p, end, vec);
    p = app_str(p, end, " err=");
    p = app_hex0x(p, end, tf ? tf->error : 0);
    p = app_str(p, end, "\n");

    if (tf) {
        p = app_kv(p, end, "rip=", tf->rip);   p = app_str(p, end, " ");
        p = app_kv(p, end, "rsp=", tf->rsp);   p = app_str(p, end, " ");
        p = app_kv(p, end, "cs=",  tf->cs);    p = app_str(p, end, " ");
        p = app_kv(p, end, "rflags=", tf->rflags);
        p = app_str(p, end, "\n");
        p = app_kv(p, end, "rax=", tf->rax);   p = app_str(p, end, " ");
        p = app_kv(p, end, "rbx=", tf->rbx);   p = app_str(p, end, " ");
        p = app_kv(p, end, "rcx=", tf->rcx);   p = app_str(p, end, " ");
        p = app_kv(p, end, "rdx=", tf->rdx);
        p = app_str(p, end, "\n");
        p = app_kv(p, end, "rsi=", tf->rsi);   p = app_str(p, end, " ");
        p = app_kv(p, end, "rdi=", tf->rdi);   p = app_str(p, end, " ");
        p = app_kv(p, end, "rbp=", tf->rbp);   p = app_str(p, end, " ");
        p = app_kv(p, end, "r8=",  tf->r8);
        p = app_str(p, end, "\n");
        p = app_kv(p, end, "r9=",  tf->r9);    p = app_str(p, end, " ");
        p = app_kv(p, end, "r10=", tf->r10);   p = app_str(p, end, " ");
        p = app_kv(p, end, "r11=", tf->r11);   p = app_str(p, end, " ");
        p = app_kv(p, end, "r12=", tf->r12);
        p = app_str(p, end, "\n");
    }
    if (t) {
        p = app_str(p, end, "tid=");
        p = app_dec(p, end, t->tid);
        p = app_str(p, end, " uid=");
        p = app_dec(p, end, t->uid);
        p = app_str(p, end, " name=");
        p = app_str(p, end, t->name);
        p = app_str(p, end, " cr3=");
        p = app_hex0x(p, end, t->cr3);
        p = app_str(p, end, "\n");
    }
    p = app_str(p, end, "boot mode=");
    p = app_dec(p, end, g_boot ? g_boot->boot_mode : 999);
    p = app_str(p, end, " uptime(s)=");
    p = app_dec(p, end, g_cpu_ticks / 100);
    p = app_str(p, end, " wallclock=");
    p = app_dec(p, end, kernel_now_unix());
    p = app_str(p, end, "\n=== end of dump ===\n");

    g_crash_len = (u32)(p - g_crash_text);
    g_crash_text[g_crash_len] = 0;
    g_crash_valid = 1;
}
