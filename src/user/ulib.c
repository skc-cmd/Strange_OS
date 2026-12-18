/*
 * ulib.c - 用户态最小 C 运行库实现 + 唯一入口 _start
 *
 *  编译选项： -ffreestanding -fno-builtin -fno-stack-protector
 *            -mno-stack-arg-probe -m64 -nostdlib -nodefaultlibs
 *  不使用任何 C 库头文件；varargs 用 GCC 内建 __builtin_va_*。
 */
#include "ulib.h"

/* ============================================================
 * 入口：链接脚本以 -e _start 指定。MinGW x64 符号不加前导下划线。
 * ============================================================ */
/*
 * MinGW-w64 会在名为 main 的函数开头插入 call __main（CRT 构造钩子）。
 * freestanding 下没有 libgcc / CRT，这里提供空实现。
 */
void __main(void)
{
}

void _start(void)
{
    int r = main();
    sys_exit(r);
    for (;;) { }
}

/* ============================================================
 * 内存
 * ============================================================ */
void* memcpy(void* dst, const void* src, u64 n)
{
    volatile u8* d = (volatile u8*)dst;
    const u8* s = (const u8*)src;
    u64 i;
    for (i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void* memmove(void* dst, const void* src, u64 n)
{
    volatile u8* d = (volatile u8*)dst;
    const u8* s = (const u8*)src;
    u64 i;
    if (d == s) return dst;
    if (d < s) {
        for (i = 0; i < n; ++i) d[i] = s[i];
    } else {
        for (i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
    return dst;
}

void* memset(void* dst, int c, u64 n)
{
    volatile u8* d = (volatile u8*)dst;
    u64 i;
    for (i = 0; i < n; ++i) d[i] = (u8)c;
    return dst;
}

int memcmp(const void* a, const void* b, u64 n)
{
    const u8* x = (const u8*)a;
    const u8* y = (const u8*)b;
    u64 i;
    for (i = 0; i < n; ++i) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

/* ============================================================
 * 字符串
 * ============================================================ */
u64 strlen(const char* s)
{
    u64 n = 0;
    while (s[n]) ++n;
    return n;
}

u64 strnlen(const char* s, u64 max)
{
    u64 n = 0;
    while (n < max && s[n]) ++n;
    return n;
}

int strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return (int)(u8)*a - (int)(u8)*b;
}

int strncmp(const char* a, const char* b, u64 n)
{
    u64 i;
    for (i = 0; i < n; ++i) {
        if (a[i] != b[i]) return (int)(u8)a[i] - (int)(u8)b[i];
        if (a[i] == 0) return 0;
    }
    return 0;
}

int strcasecmp(const char* a, const char* b)
{
    while (*a && *b) {
        int ca = toupper((int)(u8)*a);
        int cb = toupper((int)(u8)*b);
        if (ca != cb) return ca - cb;
        ++a; ++b;
    }
    return toupper((int)(u8)*a) - toupper((int)(u8)*b);
}

int strncasecmp(const char* a, const char* b, u64 n)
{
    u64 i;
    for (i = 0; i < n; ++i) {
        int ca = toupper((int)(u8)a[i]);
        int cb = toupper((int)(u8)b[i]);
        if (ca != cb) return ca - cb;
        if (a[i] == 0) return 0;
    }
    return 0;
}

char* strcpy(char* dst, const char* src)
{
    char* d = dst;
    while ((*d++ = *src++)) { }
    return dst;
}

char* strncpy(char* dst, const char* src, u64 n)
{
    u64 i = 0;
    for (; i < n && src[i]; ++i) dst[i] = src[i];
    for (; i < n; ++i) dst[i] = 0;
    return dst;
}

char* strcat(char* dst, const char* src)
{
    char* d = dst + strlen(dst);
    strcpy(d, src);
    return dst;
}

char* strchr(const char* s, int c)
{
    while (*s) {
        if ((int)(u8)*s == c) return (char*)s;
        ++s;
    }
    return (c == 0) ? (char*)s : NULL;
}

char* strrchr(const char* s, int c)
{
    const char* last = NULL;
    while (*s) {
        if ((int)(u8)*s == c) last = s;
        ++s;
    }
    if (c == 0) return (char*)s;
    return (char*)last;
}

char* strstr(const char* hay, const char* needle)
{
    u64 n = strlen(needle);
    if (!n) return (char*)hay;
    while (*hay) {
        if (strncmp(hay, needle, n) == 0) return (char*)hay;
        ++hay;
    }
    return NULL;
}

void str_upper(char* s)
{
    while (*s) {
        *s = (char)toupper((int)(u8)*s);
        ++s;
    }
}

/* ============================================================
 * 字符分类 / 转换
 * ============================================================ */
int toupper(int c)
{
    if (c >= 'a' && c <= 'z') return c - ('a' - 'A');
    return c;
}

int tolower(int c)
{
    if (c >= 'A' && c <= 'Z') return c + ('a' - 'A');
    return c;
}

int isspace(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

int isdigit(int c)
{
    return c >= '0' && c <= '9';
}

/* ============================================================
 * 数值格式化（写入调用者提供的缓冲区，返回 buf）
 * ============================================================ */
char* utoa10(u64 v, char* buf)
{
    char rev[32];
    int n = 0, i = 0;
    if (v == 0) { buf[0] = '0'; buf[1] = 0; return buf; }
    while (v) { rev[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n) buf[i++] = rev[--n];
    buf[i] = 0;
    return buf;
}

char* itoa10(i64 v, char* buf)
{
    if (v < 0) {
        buf[0] = '-';
        utoa10((u64)(-(v + 1)) + 1ULL, buf + 1);
        return buf;
    }
    return utoa10((u64)v, buf);
}

char* utoa16(u64 v, char* buf, int upper)
{
    const char* dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char rev[32];
    int n = 0, i = 0;
    if (v == 0) { buf[0] = '0'; buf[1] = 0; return buf; }
    while (v) { rev[n++] = dig[v % 16]; v /= 16; }
    while (n) buf[i++] = rev[--n];
    buf[i] = 0;
    return buf;
}

/* ============================================================
 * 简易格式化输出
 *   支持 % %s %c %d %i %u %x %X %o %p
 *   支持标志 '-' '0' '+' ' ' '#'、十进制宽度、'.'精度(忽略)、
 *        长度 l / ll / h / z / j / t / L / q
 *   snprintf / vsnprintf 返回「实际写入 buf 的字符数」（不含结尾 NUL），
 *   并保证在 size 内以 NUL 结尾。
 * ============================================================ */
static void vpf_char(char* buf, u64 size, u64* pos, char c)
{
    if (*pos + 1 < size) buf[(*pos)++] = c;
}

static void vpf_str(char* buf, u64 size, u64* pos, const char* s)
{
    if (!s) s = "(null)";
    while (*s) { vpf_char(buf, size, pos, *s); ++s; }
}

static void vpf_field(char* buf, u64 size, u64* pos,
                      const char* s, int width, int left, char pad)
{
    int len = (int)strlen(s);
    int padn = (width > len) ? (width - len) : 0;
    int i;
    if (!left) { for (i = 0; i < padn; ++i) vpf_char(buf, size, pos, pad); }
    vpf_str(buf, size, pos, s);
    if (left)  { for (i = 0; i < padn; ++i) vpf_char(buf, size, pos, pad); }
}

/* 把无符号数按 base 转成字符串接到 field[pos] 之后 */
static void vpf_digits(unsigned long long v, int base, const char* dig,
                       char* field, int* flen)
{
    char rev[64];
    int n = 0, i;
    if (v == 0) { field[(*flen)++] = '0'; return; }
    while (v) { rev[n++] = dig[v % base]; v /= (unsigned)base; }
    for (i = n - 1; i >= 0; --i) field[(*flen)++] = rev[i];
}

int vsnprintf(char* buf, u64 size, const char* fmt, __builtin_va_list ap)
{
    u64 pos = 0;
    const char* p = fmt;
    if (!fmt) { if (size) buf[0] = 0; return 0; }

    while (*p) {
        int left = 0, zero = 0, width = 0, lmod = 0;
        char conv;
        char field[80];
        int flen = 0;

        if (*p != '%') { vpf_char(buf, size, &pos, *p); ++p; continue; }
        ++p;
        if (*p == '%') { vpf_char(buf, size, &pos, '%'); ++p; continue; }

        /* 标志 */
        for (;;) {
            if (*p == '-')      { left = 1; ++p; }
            else if (*p == '0') { zero = 1; ++p; }
            else if (*p == '+' || *p == ' ' || *p == '#') { ++p; }
            else break;
        }
        /* 宽度 */
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); ++p; }
        /* 精度（忽略数值） */
        if (*p == '.') { ++p; while (*p >= '0' && *p <= '9') ++p; }
        /* 长度修饰 */
        while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' ||
               *p == 't' || *p == 'L' || *p == 'q') {
            if (*p == 'l') ++lmod;
            else if (*p == 'h') { }
            else lmod = 2;             /* z/j/t/L/q 当作 64 位 */
            ++p;
        }
        conv = *p;
        if (conv) ++p;

        switch (conv) {
        case 's': {
            char* s = __builtin_va_arg(ap, char*);
            vpf_field(buf, size, &pos, s ? s : "(null)", width, left, ' ');
            break;
        }
        case 'c': {
            int c = __builtin_va_arg(ap, int);
            field[0] = (char)c; field[1] = 0;
            vpf_field(buf, size, &pos, field, width, left, ' ');
            break;
        }
        case 'd':
        case 'i': {
            long long v = (lmod >= 2) ? __builtin_va_arg(ap, long long)
                        : (lmod == 1) ? __builtin_va_arg(ap, long)
                                      : __builtin_va_arg(ap, int);
            if (v < 0) {
                field[flen++] = '-';
                vpf_digits((unsigned long long)(-(v + 1)) + 1ULL, 10,
                           "0123456789", field, &flen);
            } else {
                vpf_digits((unsigned long long)v, 10, "0123456789", field, &flen);
            }
            field[flen] = 0;
            vpf_field(buf, size, &pos, field, width, left, zero ? '0' : ' ');
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            unsigned long long v = (lmod >= 2) ? __builtin_va_arg(ap, unsigned long long)
                                 : (lmod == 1) ? __builtin_va_arg(ap, unsigned long)
                                               : __builtin_va_arg(ap, unsigned int);
            int base = (conv == 'x' || conv == 'X') ? 16 : (conv == 'o' ? 8 : 10);
            const char* dig = (conv == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
            vpf_digits(v, base, dig, field, &flen);
            field[flen] = 0;
            vpf_field(buf, size, &pos, field, width, left, zero ? '0' : ' ');
            break;
        }
        case 'p': {
            void* vp = __builtin_va_arg(ap, void*);
            field[flen++] = '0'; field[flen++] = 'x';
            vpf_digits((unsigned long long)vp, 16, "0123456789abcdef", field, &flen);
            field[flen] = 0;
            vpf_field(buf, size, &pos, field, width, left, zero ? '0' : ' ');
            break;
        }
        default: {
            /* 未知转换：原样输出该字符 */
            field[0] = conv ? conv : '%'; field[1] = 0;
            vpf_field(buf, size, &pos, field, 0, 0, ' ');
            break;
        }
        }
    }

    if (size) buf[pos] = 0;
    return (int)pos;
}

int snprintf(char* buf, u64 size, const char* fmt, ...)
{
    __builtin_va_list ap;
    int n;
    __builtin_va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    __builtin_va_end(ap);
    return n;
}

int printf(const char* fmt, ...)
{
    static char out[1024];
    __builtin_va_list ap;
    int n;
    __builtin_va_start(ap, fmt);
    n = vsnprintf(out, (u64)sizeof(out), fmt, ap);
    __builtin_va_end(ap);
    if (n > 0) write_all(1, out, (u64)n);
    return n;
}

int puts(const char* s)
{
    u64 n = strlen(s);
    write_all(1, s, n);
    write_all(1, "\n", 1);
    return (int)n + 1;
}

/* osdefs.h 的 sys_write 已按 IPC_DATA_MAX 自动分片，这里只做薄封装 */
int write_all(int fd, const char* buf, u64 len)
{
    return (int)sys_write(fd, (const void*)buf, len);
}

void msleep_simple(u64 n)
{
    volatile u64 i;
    for (i = 0; i < n; ++i) { }
}

/* ============================================================
 * 命令行参数
 *
 * 内核在创建进程时把启动者给的命令行拷进 0x580000 处的参数页。
 * 这里只做一次切分，结果缓存下来；proc 死亡时整页丢弃，无需释放。
 * ============================================================ */
#define CMD_MAXARGS 16
static char g_cmd[USER_ARGS_MAX];
static char* g_argv[CMD_MAXARGS];
static int   g_argc = -1;

const char* cmd_line(void)
{
    const char* src = (const char*)USER_ARGS_BASE;
    u64 i;
    if (g_argc >= 0) return g_cmd;
    for (i = 0; i + 1 < USER_ARGS_MAX; ++i) {
        char c = src[i];
        g_cmd[i] = c;
        if (!c) break;
    }
    g_cmd[USER_ARGS_MAX - 1] = 0;
    return g_cmd;
}

u64 cmd_strlen(void)
{
    return strlen(cmd_line());
}

static void cmd_split(void)
{
    char* p;
    if (g_argc >= 0) return;
    cmd_line();
    g_argc = 0;
    p = g_cmd;
    for (;;) {
        char quote = 0;
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (g_argc >= CMD_MAXARGS) break;
        g_argv[g_argc++] = p;
        if (*p == '"' || *p == '\'') {
            quote = *p++;
            g_argv[g_argc - 1] = p;
            while (*p && *p != quote) ++p;
        } else {
            while (*p && *p != ' ' && *p != '\t') ++p;
        }
        if (*p) *p++ = 0;
    }
}

int cmd_argc(void)
{
    cmd_split();
    return g_argc;
}

const char* cmd_argv(int i)
{
    cmd_split();
    if (i < 0 || i >= g_argc) return "";
    return g_argv[i];
}

char* cmd_argv_copy(int i, char* dst, u64 cap)
{
    const char* s = cmd_argv(i);
    u64 n = strlen(s);
    if (cap == 0) return dst;
    if (n > cap - 1) n = cap - 1;
    memcpy(dst, s, n);
    dst[n] = 0;
    return dst;
}
