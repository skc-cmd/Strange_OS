/*
 * mcrt32.c -> C:/WINDOWS/SYSWOW64/MSVCRT.DLL (32 位 PE32)
 *
 * WOW64 的 32 位 C 运行库。只实现让真实 32 位 C 程序跑起来必需的
 * 一小撮函数：printf/puts/strlen/strcmp/memcpy/memset/malloc/free/exit。
 * printf 支持 %s %d %u %x %c %%，足够演示而不用拖进 MinGW 的 CRT
 * （本机工具链只有 64 位的 libmingw32.a，链接不了 32 位 CRT）。
 *
 * 输出走 Strange OS 的 SYS_WRITE(fd=1)，int 0x80 的 i386 ABI。
 */
typedef unsigned int u32;
typedef unsigned long uptr;

static inline int sys3(int num, int a, int b, int c)
{
    int ret;
    __asm__ volatile("int $0x80"
                     : "=a"(ret)
                     : "a"(num), "b"(a), "c"(b), "d"(c)
                     : "memory");
    return ret;
}

static int out_len(const char* s)
{
    int n = 0;
    if (!s) return 0;
    while (s[n]) ++n;
    return n;
}

static int out_write(const char* s, int n)
{
    return sys3(1, 1, (int)(uptr)s, n);
}

int w32_printf(const char* fmt, ...)
{
    char buf[512];
    int n = 0;
    __builtin_va_list ap;

    __builtin_va_start(ap, fmt);
    while (*fmt && n < (int)sizeof(buf) - 1) {
        char ch = *fmt++;
        if (ch != '%') { buf[n++] = ch; continue; }
        ch = *fmt++;
        if (!ch) break;
        if (ch == '%') { buf[n++] = '%'; continue; }
        if (ch == 's') {
            const char* s = __builtin_va_arg(ap, const char*);
            if (!s) s = "(null)";
            while (*s && n < (int)sizeof(buf) - 1) buf[n++] = *s++;
        } else if (ch == 'c') {
            buf[n++] = (char)__builtin_va_arg(ap, int);
        } else if (ch == 'd' || ch == 'u' || ch == 'x') {
            int v = __builtin_va_arg(ap, int);
            unsigned int uv;
            char tmp[16];
            int k = 0, base = (ch == 'x') ? 16 : 10;
            if (ch == 'd' && v < 0) { buf[n++] = '-'; uv = (unsigned int)(-v); }
            else uv = (unsigned int)v;
            if (!uv) tmp[k++] = '0';
            while (uv && k < 15) {
                int d = (int)(uv % (unsigned int)base);
                tmp[k++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
                uv /= (unsigned int)base;
            }
            while (k > 0 && n < (int)sizeof(buf) - 1) buf[n++] = tmp[--k];
        } else {
            buf[n++] = '%';
            buf[n++] = ch;
        }
    }
    __builtin_va_end(ap);
    buf[n] = 0;
    out_write(buf, n);
    return n;
}

int w32_puts(const char* s)
{
    int n = out_len(s);
    if (n) out_write(s, n);
    out_write("\r\n", 2);
    return n + 2;
}

int w32_strlen(const char* s)    { return out_len(s); }

int w32_strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

void* w32_memcpy(void* d, const void* s, u32 n)
{
    unsigned char* p = (unsigned char*)d;
    const unsigned char* q = (const unsigned char*)s;
    u32 i;
    for (i = 0; i < n; ++i) p[i] = q[i];
    return d;
}

void* w32_memset(void* d, int c, u32 n)
{
    unsigned char* p = (unsigned char*)d;
    u32 i;
    for (i = 0; i < n; ++i) p[i] = (unsigned char)c;
    return d;
}

/* 32 位指针够不到 6 GiB 以上的用户堆，所以 malloc 用 DLL 自己的
   静态池；g_used 必须放在 .data（.bss 不保证初始为 0）。 */
__attribute__((section(".data"))) static u32 g_used = 0;
static char g_heap[16384];

void* w32_malloc(u32 n)
{
    u32 a = (g_used + 15u) & ~15u;
    if (!n || a + n > (u32)sizeof(g_heap)) return (void*)0;
    g_used = a + n;
    return (void*)(uptr)&g_heap[a];
}

void w32_free(void* p) { (void)p; }

void w32_exit(int code)
{
    sys3(60, code, 0, 0);
    for (;;) { }
}

int DllMain(void* h, u32 reason, void* p)
{
    (void)h; (void)reason; (void)p;
    return 1;
}
