/*
 * util.c - 内核自用字符串 / 格式化 / 调试输出
 * 调试输出走 COM1 串口（QEMU -serial stdio 可见），VGA 文本缓冲
 * 归用户态 console 服务独占，只有 panic 时内核才写它。
 */
#include "kernel.h"

void* memset(void* d, int c, u64 n)
{
    u8* p = (u8*)d;
    while (n--) *p++ = (u8)c;
    return d;
}

void* memcpy(void* d, const void* s, u64 n)
{
    u8* pd = (u8*)d;
    const u8* ps = (const u8*)s;
    while (n--) *pd++ = *ps++;
    return d;
}

int memcmp(const void* a, const void* b, u64 n)
{
    const u8* x = (const u8*)a;
    const u8* y = (const u8*)b;
    while (n--) {
        if (*x != *y) return (int)*x - (int)*y;
        ++x; ++y;
    }
    return 0;
}

u64 strlen(const char* s)
{
    u64 n = 0;
    while (s && s[n]) ++n;
    return n;
}

int strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char* a, const char* b, u64 n)
{
    while (n-- && *a && *a == *b) { ++a; ++b; }
    return n ? (int)(unsigned char)*a - (int)(unsigned char)*b : 0;
}

char* strncpy(char* d, const char* s, u64 n)
{
    u64 i = 0;
    for (; i < n && s[i]; ++i) d[i] = s[i];
    for (; i < n; ++i) d[i] = 0;
    return d;
}

void str_toupper(char* s)
{
    for (; s && *s; ++s)
        if (*s >= 'a' && *s <= 'z') *s = (char)(*s - 32);
}

/* ---------------- 串口 ---------------- */
static void serial_putc(char c)
{
    u32 spins = 200000;
    while (spins-- && !(port_in(0x3FD) & 0x20)) { }
    port_out(0x3F8, (u8)c);
}

static void serial_write(const char* s, u64 n)
{
    u64 i;
    for (i = 0; i < n; ++i) {
        if (s[i] == '\n') serial_putc('\r');
        serial_putc(s[i]);
    }
}

static char* fmt_num(char* p, u64 v, u32 base, int upper)
{
    static const char lo[] = "0123456789abcdef";
    static const char up[] = "0123456789ABCDEF";
    const char* digits = upper ? up : lo;
    char tmp[32];
    int n = 0;
    do { tmp[n++] = digits[v % base]; v /= base; } while (v && n < 32);
    while (n--) *p++ = tmp[n];
    return p;
}

void kprintf(const char* fmt, ...)
{
    char buf[1024];
    char* p = buf;
    char* end = buf + sizeof(buf) - 1;
    __builtin_va_list ap;
    const char* f = fmt;

    __builtin_va_start(ap, fmt);
    for (; *f && p < end; ++f) {
        if (*f != '%') { *p++ = *f; continue; }
        ++f;

        /* ---- 长度修饰符：l / ll / z ---- */
        int lmod = 0;                 /* 0=默认 1=l 2=ll 3=z */
        while (*f == 'l' || *f == 'z') {
            if (*f == 'z') lmod = 3;
            else lmod = (lmod == 1) ? 2 : 1;
            ++f;
        }

        /* ---- 宽度与零填充：%08x / %02x ---- */
        int width = 0, zeropad = 0;
        if (*f == '0') { zeropad = 1; ++f; }
        while (*f >= '0' && *f <= '9') {
            width = width * 10 + (*f - '0');
            ++f;
        }

        switch (*f) {
        case 's': {
            const char* s = __builtin_va_arg(ap, const char*);
            int slen = 0;
            if (!s) s = "(null)";
            while (s[slen]) ++slen;
            while (slen < width && p < end) *p++ = ' ';
            while (*s && p < end) *p++ = *s++;
            break;
        }
        case 'c':
            *p++ = (char)__builtin_va_arg(ap, int);
            break;
        case 'd': {
            i64 v;
            char tmp[24];
            int n = 0;
            u64 uv;
            /* 没有长度修饰符时按 int 取（变参里 32 位值只写了低 32 位，
               按 64 位读会拿到未定义的高位），有修饰符才按 64 位读。
               注意：va_arg 不能写在 ?: 里——GCC 在两条分支都会推进
               va_list，参数会错位，必须用 if/else。 */
            if (lmod == 0)      v = (i64)(int)__builtin_va_arg(ap, int);
            else if (lmod == 1) v = (i64)__builtin_va_arg(ap, i64);
            else if (lmod == 2) v = (i64)__builtin_va_arg(ap, i64);
            else                v = (i64)__builtin_va_arg(ap, long);
            if (v < 0) { *p++ = '-'; v = -v; }
            uv = (u64)v;
            do { tmp[n++] = (char)('0' + (uv % 10)); uv /= 10; } while (uv);
            {
                int pad = width - n;          /* 补齐到 width */
                while (pad > 0 && p < end) { *p++ = zeropad ? '0' : ' '; --pad; }
            }
            while (n > 0 && p < end) *p++ = tmp[--n];
            break;
        }
        case 'u': {
            u64 v;
            if (lmod == 0) v = (u64)(unsigned)__builtin_va_arg(ap, unsigned);
            else            v = __builtin_va_arg(ap, u64);
            p = fmt_num(p, v, 10, 0);
            break;
        }
        case 'x':
        case 'X': {
            u64 v;
            char tmp[24];
            int n = 0;
            u64 uv;
            if (lmod == 0) v = (u64)(unsigned)__builtin_va_arg(ap, unsigned);
            else            v = __builtin_va_arg(ap, u64);
            uv = v;
            do {
                int d = (int)(uv & 0xF);
                tmp[n++] = (char)(d < 10 ? '0' + d
                                  : (*f == 'X' ? 'A' : 'a') + d - 10);
                uv >>= 4;
            } while (uv);
            {
                int pad = width - n;          /* 补齐到 width */
                while (pad > 0 && p < end) { *p++ = zeropad ? '0' : ' '; --pad; }
            }
            while (n > 0 && p < end) *p++ = tmp[--n];
            break;
        }
        case 'p':
            *p++ = '0'; *p++ = 'x';
            p = fmt_num(p, (u64)__builtin_va_arg(ap, u64), 16, 0);
            break;
        case '%':
            *p++ = '%';
            break;
        default:
            *p++ = '?';
            break;
        }
    }
    __builtin_va_end(ap);
    *p = 0;
    serial_write(buf, (u64)(p - buf));
    klog_put(buf, (u32)(p - buf));      /* 内核输出同时留一份到环形日志 */
}

/* ---------------- panic ---------------- */
void kpanic(const char* why)
{
    volatile u16* vga = (volatile u16*)0xB8000u;
    crash_record((struct trap_frame*)0, 0xFF, why);
    const char* s = why ? why : "unknown";
    u32 i;
    kprintf("\n=== KERNEL PANIC: %s ===\n", why ? why : "unknown");
    for (i = 0; i < VGA_TEXT_COLS * 2 && *s; ++i, ++s)
        vga[i] = (u16)(0x1F00 | (unsigned char)*s);
    __asm__ volatile("cli");
    for (;;) __asm__ volatile("hlt");
}
