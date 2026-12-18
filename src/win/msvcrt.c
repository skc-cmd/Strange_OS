/*
 * msvcrt.c -> msvcrt.dll （Win32 兼容层的 C 运行时）
 *
 * 用 MinGW 编译成真正的 PE32+ 动态库（Windows x64 ABI）。
 * 提供两类东西：
 *   1) 常见 C 库函数：printf / puts / malloc / str* / mem* ...
 *      printf 是自己实现的（输出走 OS 的 write 系统调用，所以重定向、
 *      管道都照常生效）。
 *   2) MinGW 的 CRT 启动代码需要的符号：__getmainargs / _amsg_exit /
 *      _initterm / _cexit / _onexit / _lock ... 缺一个 exe 就起不来。
 */
#include "win32.h"

/* OS 系统调用（编号与 osdefs.h 一致） */
#define SYS_READ    0
#define SYS_WRITE   1
#define SYS_OPEN    0x78
#define SYS_CLOSE   0x79
#define SYS_LSEEK   0x80
#define SYS_EXIT    60

/* 系统调用桥（winsys.S，MS ABI -> Linux syscall ABI） */
/* 注意：Windows 是 LLP64，long 只有 32 位！指针必须用 long long 传，
   否则 64 位地址会被截断（这就是兼容层里最容易踩的坑）。 */
extern long long wsys(long long n, long long a1, long long a2,
                        long long a3, long long a4, long long a5,
                        long long a6);

#define os_write(fd, buf, len)  wsys(SYS_WRITE, (long long)(fd), (long long)(buf), (long long)(len), 0, 0, 0)
#define os_read(fd, buf, len)   wsys(SYS_READ,  (long long)(fd), (long long)(buf), (long long)(len), 0, 0, 0)
#define os_open(path, flags)    wsys(SYS_OPEN,  (long long)(path), (long long)(flags), 0, 0, 0, 0)
#define os_close(fd)            wsys(SYS_CLOSE, (long long)(fd), 0, 0, 0, 0, 0)
#define os_lseek(fd, off, wh)   wsys(SYS_LSEEK, (long long)(fd), (long long)(off), (long long)(wh), 0, 0, 0)
#define os_exit(code)           wsys(SYS_EXIT,  (long long)(code), 0, 0, 0, 0, 0)

/* ================= 标准流（FILE*） ================= */

/* MinGW 的 FILE 结构（struct _iobuf），布局必须和它的头文件一致，
   否则 exe 里的 stdout/stderr 指针会指错地方。 */
struct _iobuf {
    char* _ptr;
    int   _cnt;
    char* _base;
    int   _flag;
    int   _file;
    int   _charbuf;
    int   _bufsiz;
    char* _tmpfname;
};
typedef struct _iobuf FILE;

/* 三个标准流。放 .data 而不是 .bss：MinGW 的链接器不导出 .bss 里的
   符号（--export-all-symbols 也一样），而 _fmode 这类数据符号必须
   能被 exe 导入。 */
static FILE g_iob[3] = {
    { 0, 0, 0, 0, 0, 0, 0, 0 },   /* stdin  */
    { 0, 0, 0, 0, 1, 0, 0, 0 },   /* stdout */
    { 0, 0, 0, 0, 2, 0, 0, 0 },   /* stderr */
};

/* MinGW 的 stdout/stderr 宏展开成 __acrt_iob_func(1)/(2)，
   旧的 CRT 启动代码用 __iob_func()。两个都要导出。 */
void* __iob_func(void) { return (void*)g_iob; }
void* __acrt_iob_func(unsigned index) { return (void*)&g_iob[index & 3]; }

/* 把 FILE* 换算成文件描述符：
   - 标准流（g_iob 里的）取下标；
   - 小整数指针是 fopen 伪装出来的裸 fd，直接用；
   - 其它按 stdout 处理。 */
static int stream_fd(void* stream)
{
    if (!stream) return 1;
    if (stream >= (void*)&g_iob[0] && stream <= (void*)&g_iob[2])
        return (int)((FILE*)stream - &g_iob[0]);
    if ((unsigned long)(unsigned long)stream < 4096ul)
        return (int)(long long)stream;
    return 1;
}

/* ================= 字符串与内存 ================= */

unsigned long strlen(const char* s)
{
    unsigned long n = 0;
    while (s[n]) ++n;
    return n;
}

unsigned long strnlen(const char* s, unsigned long max)
{
    unsigned long n = 0;
    while (n < max && s[n]) ++n;
    return n;
}

int strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return (int)((unsigned char)*a) - (int)((unsigned char)*b);
}

int strncmp(const char* a, const char* b, unsigned long n)
{
    while (n && *a && *a == *b) { ++a; ++b; --n; }
    if (!n) return 0;
    return (int)((unsigned char)*a) - (int)((unsigned char)*b);
}

int stricmp(const char* a, const char* b)
{
    while (*a && *b) {
        int x = toupper((unsigned char)*a);
        int y = toupper((unsigned char)*b);
        if (x != y) return x - y;
        ++a; ++b;
    }
    return (int)((unsigned char)*a) - (int)((unsigned char)*b);
}

int strcasecmp(const char* a, const char* b) { return stricmp(a, b); }

char* strcpy(char* dst, const char* src)
{
    char* d = dst;
    while ((*d++ = *src++) != 0) {}
    return dst;
}

char* strncpy(char* dst, const char* src, unsigned long n)
{
    unsigned long i = 0;
    while (i < n && src[i]) { dst[i] = src[i]; ++i; }
    while (i < n) dst[i++] = 0;
    return dst;
}

char* strcat(char* dst, const char* src)
{
    char* d = dst;
    while (*d) ++d;
    while ((*d++ = *src++) != 0) {}
    return dst;
}

char* strchr(const char* s, int c)
{
    for (; *s; ++s)
        if (*s == (char)c) return (char*)s;
    return (c == 0) ? (char*)s : 0;
}

char* strrchr(const char* s, int c)
{
    const char* last = 0;
    for (; *s; ++s)
        if (*s == (char)c) last = s;
    if (c == 0) return (char*)s;
    return (char*)last;
}

void* memcpy(void* dst, const void* src, unsigned long n)
{
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    unsigned long i;
    for (i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void* memmove(void* dst, const void* src, unsigned long n)
{
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    unsigned long i;
    if (d == s || !n) return dst;
    if (d < s) {
        for (i = 0; i < n; ++i) d[i] = s[i];
    } else {
        for (i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
    return dst;
}

void* memset(void* dst, int c, unsigned long n)
{
    unsigned char* d = (unsigned char*)dst;
    unsigned long i;
    for (i = 0; i < n; ++i) d[i] = (unsigned char)c;
    return dst;
}

int memcmp(const void* a, const void* b, unsigned long n)
{
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    unsigned long i;
    for (i = 0; i < n; ++i)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

int toupper(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }
int tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int isspace(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

/* ================= 堆 =================
 * 每个进程一份静态池（动态库被映射进进程地址空间）。 */
#define HEAP_SIZE (2 * 1024 * 1024)
static char g_heap[HEAP_SIZE];
static unsigned long g_heap_used;

void* malloc(unsigned long size)
{
    unsigned long need = (size + 15u) & ~15UL;
    char* p;
    if (!size) return 0;
    if (g_heap_used + need > HEAP_SIZE) return 0;
    p = g_heap + g_heap_used;
    g_heap_used += need;
    memset(p, 0, size);
    return p;
}

void* calloc(unsigned long n, unsigned long size)
{
    unsigned long total = n * size;
    void* p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void* realloc(void* old, unsigned long size)
{
    void* p = malloc(size);
    if (p && old) memcpy(p, old, size);
    return p;
}

void free(void* p) { (void)p; }

char* _strdup(const char* s)
{
    unsigned long n = strlen(s) + 1;
    char* p = (char*)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ================= 格式化输出 ================= */

typedef struct {
    char*  buf;
    unsigned long cap;
    unsigned long len;
} sbuf;

static void sb_putc(sbuf* b, char c)
{
    if (b->buf && b->len + 1 < b->cap) b->buf[b->len] = c;
    ++b->len;
}

static void sb_puts(sbuf* b, const char* s)
{
    while (*s) sb_putc(b, *s++);
}

static void sb_num(sbuf* b, unsigned long long v, int base, int upper, int neg,
                   int width, int zero, int left)
{
    char tmp[32];
    int n = 0, i;
    char pad = zero ? '0' : ' ';

    if (v == 0) tmp[n++] = '0';
    while (v) {
        int d = (int)(v % (unsigned)base);
        tmp[n++] = (char)(d < 10 ? '0' + d : (upper ? 'A' : 'a') + d - 10);
        v /= (unsigned)base;
    }
    if (neg) tmp[n++] = '-';
    if (!left)
        for (i = n; i < width; ++i) sb_putc(b, pad);
    while (n > 0) sb_putc(b, tmp[--n]);
    if (left)
        for (i = n; i < width; ++i) sb_putc(b, ' ');
}

static int vsnprintf_impl(char* buf, unsigned long cap, const char* fmt,
                           __builtin_va_list ap)
{
    sbuf b;
    b.buf = buf;
    b.cap = cap;
    b.len = 0;

    while (*fmt) {
        int width = 0, zero = 0, left = 0, lng = 0, spec = 0;

        if (*fmt != '%') { sb_putc(&b, *fmt++); continue; }
        ++fmt;
        if (*fmt == '%') { sb_putc(&b, '%'); ++fmt; continue; }
        while (*fmt == '-' || *fmt == '0' || *fmt == '+' || *fmt == ' ') {
            if (*fmt == '-') left = 1;
            else if (*fmt == '0') zero = 1;
            ++fmt;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            ++fmt;
        }
        while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z') {
            if (*fmt == 'l') ++lng;
            ++fmt;
        }
        spec = *fmt ? *fmt++ : 0;

        switch (spec) {
        case 'd': case 'i': {
            long long v = lng ? __builtin_va_arg(ap, long long)
                              : (long long)__builtin_va_arg(ap, int);
            int neg = v < 0;
            unsigned long long u = neg ? (unsigned long long)(-v)
                                       : (unsigned long long)v;
            sb_num(&b, u, 10, 0, neg, width, zero, left);
            break;
        }
        case 'u': {
            unsigned long long v = lng ? __builtin_va_arg(ap, unsigned long long)
                                       : (unsigned long long)__builtin_va_arg(ap, unsigned int);
            sb_num(&b, v, 10, 0, 0, width, zero, left);
            break;
        }
        case 'x': case 'X': {
            unsigned long long v = lng ? __builtin_va_arg(ap, unsigned long long)
                                       : (unsigned long long)__builtin_va_arg(ap, unsigned int);
            sb_num(&b, v, 16, spec == 'X', 0, width, zero, left);
            break;
        }
        case 'o': {
            unsigned long long v = lng ? __builtin_va_arg(ap, unsigned long long)
                                       : (unsigned long long)__builtin_va_arg(ap, unsigned int);
            sb_num(&b, v, 8, 0, 0, width, zero, left);
            break;
        }
        case 'p': {
            unsigned long long v = (unsigned long long)__builtin_va_arg(ap, void*);
            sb_puts(&b, "0x");
            sb_num(&b, v, 16, 0, 0, width, zero, left);
            break;
        }
        case 'c': {
            int c = __builtin_va_arg(ap, int);
            if (!left)
                for (; width > 1; --width) sb_putc(&b, ' ');
            sb_putc(&b, (char)c);
            if (left)
                for (; width > 1; --width) sb_putc(&b, ' ');
            break;
        }
        case 's': {
            const char* s = __builtin_va_arg(ap, const char*);
            unsigned long n;
            if (!s) s = "(null)";
            n = strlen(s);
            if (!left)
                for (; width > n; --width) sb_putc(&b, ' ');
            sb_puts(&b, s);
            if (left)
                for (; width > n; --width) sb_putc(&b, ' ');
            break;
        }
        case 0:
            break;
        default:
            sb_putc(&b, '%');
            sb_putc(&b, (char)spec);
            break;
        }
    }
    if (buf && cap) buf[b.len < cap ? b.len : cap - 1] = 0;
    return (int)b.len;
}

int vsnprintf(char* buf, unsigned long cap, const char* fmt,
              __builtin_va_list ap)
{
    return vsnprintf_impl(buf, cap, fmt, ap);
}

int snprintf(char* buf, unsigned long cap, const char* fmt, ...)
{
    int n;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    n = vsnprintf_impl(buf, cap, fmt, ap);
    __builtin_va_end(ap);
    return n;
}

int sprintf(char* dst, const char* fmt, ...)
{
    int n;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    n = vsnprintf_impl(dst, 0x10000, fmt, ap);
    __builtin_va_end(ap);
    return n;
}

int printf(const char* fmt, ...)
{
    char buf[4096];
    int n;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    n = vsnprintf_impl(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    if (n > 0) os_write(1, buf, (unsigned long)n);
    return n;
}

int fprintf(void* stream, const char* fmt, ...)
{
    char buf[4096];
    int n;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    n = vsnprintf_impl(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    if (n > 0) os_write(stream_fd(stream), buf, (unsigned long)n);
    return n;
}

/* vfprintf：带 va_list 的 fprintf，CRT 与用户程序都会用 */
int vfprintf(void* stream, const char* fmt, void* ap)
{
    char buf[4096];
    int n = vsnprintf_impl(buf, sizeof(buf), fmt, *(__builtin_va_list*)ap);
    if (n > 0) os_write(stream_fd(stream), buf, (unsigned long)n);
    return n;
}

int puts(const char* s)
{
    unsigned long n = strlen(s);
    os_write(1, s, n);
    os_write(1, "\n", 1);
    return (int)n + 1;
}

int putchar(int c)
{
    char ch = (char)c;
    os_write(1, &ch, 1);
    return c;
}

int fputs(const char* s, void* stream)
{
    unsigned long n = strlen(s);
    os_write(stream_fd(stream), s, n);
    return (int)n;
}

int fputc(int c, void* stream)
{
    char ch = (char)c;
    os_write(stream_fd(stream), &ch, 1);
    return c;
}

/* ================= 文件（FILE* 用整数 fd 伪装） ================= */

void* fopen(const char* path, const char* mode)
{
    long flags = WIN_OPEN_READONLY;
    if (mode && mode[0] == 'w') flags = WIN_OPEN_WRITEONLY | WIN_OPEN_CREATE | WIN_OPEN_TRUNCATE;
    else if (mode && mode[0] == 'a') flags = WIN_OPEN_WRITEONLY | WIN_OPEN_CREATE;
    else if (mode && mode[1] == '+') flags = WIN_OPEN_READWRITE;
    {
        long fd = os_open(path, flags);
        if (fd < 0) return 0;
        return (void*)fd;
    }
}

int fclose(void* f) { return os_close((long long)f) < 0 ? -1 : 0; }

unsigned long fread(void* ptr, unsigned long size, unsigned long count, void* f)
{
    long long n = os_read((long long)f, ptr, size * count);
    if (n <= 0) return 0;
    return (unsigned long)n / size;
}

unsigned long fwrite(const void* ptr, unsigned long size, unsigned long count,
                     void* f)
{
    long long n = os_write((long long)f, ptr, size * count);
    if (n <= 0) return 0;
    return (unsigned long)n / size;
}

int fseek(void* f, long off, int wh) { return os_lseek((long long)f, off, wh) < 0 ? -1 : 0; }
long ftell(void* f) { return (long)os_lseek((long long)f, 0, 1); }
int fflush(void* f) { (void)f; return 0; }
int ferror(void* f) { (void)f; return 0; }
int feof(void* f) { (void)f; return 0; }

char* fgets(char* s, int size, void* f)
{
    int i = 0;
    while (i < size - 1) {
        char c;
        long long n = os_read((long long)f, &c, 1);
        if (n <= 0) break;
        s[i++] = c;
        if (c == '\n') break;
    }
    if (i == 0) return 0;
    s[i] = 0;
    return s;
}

/* ================= 杂项 ================= */

int atoi(const char* s)
{
    int v = 0, neg = 0;
    while (*s == ' ' || *s == '\t') ++s;
    if (*s == '-') { neg = 1; ++s; }
    else if (*s == '+') ++s;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
    return neg ? -v : v;
}

long atol(const char* s) { return (long)atoi(s); }

char* strstr(const char* hay, const char* needle)
{
    unsigned long nl = strlen(needle);
    if (!nl) return (char*)hay;
    while (*hay) {
        if (strncmp(hay, needle, nl) == 0) return (char*)hay;
        ++hay;
    }
    return 0;
}

void abort(void) { os_exit(134); }
void exit(int code) { os_exit(code); }
void _exit(int code) { os_exit(code); }

int getchar(void)
{
    char c;
    long n = os_read(0, &c, 1);
    return n > 0 ? (int)(unsigned char)c : -1;
}

/* ================= MinGW CRT 启动需要的符号 ================= */

/* MinGW 的 crt2.o 会引用一批 CRT 内部符号，缺一个 exe 就起不来。
   老 mingw 与 mingw-w64 用到的名字不完全一样，两套都补上。 */

/* 命令行：老 CRT 通过 __p__acmdln() 取 &_acmdln，再把它的值当成
   命令行字符串的指针——所以 _acmdln 必须是 char* 变量，不能是数组。
   内核把命令行放在参数页 +0x200 处（0x580200），这里直接指过去。
   必须放在 .data 段：MinGW 的链接器不导出 .bss 里的符号，
   --export-all-symbols 也一样，数据符号被丢掉就导入不到。 */
__attribute__((section(".data")))
char* _acmdln = (char*)0x580200;

/* 文件模式标志：同样是数据符号 */
__attribute__((section(".data")))
int _fmode = 0;

char** __p__acmdln(void) { return (char**)&_acmdln; }

/* 内核在参数页里放好了 Windows 风格的参数：
 *   [0x580000] argc
 *   [0x580008] argv[0..] NULL
 *   [0x580200] 命令行字符串
 *   [0x580300] envp[0..] NULL
 * 这里原样交给 CRT。 */
int __getmainargs(int* argc, char*** argv, char*** envp, int do_wildcard,
                  int* startinfo)
{
    int ac = *(int*)0x580000;
    char** av = (char**)0x580008;
    int i;

    /* 老 CRT 拿 _acmdln 当 argv[0]；内核已经放好了命令行 */
    if (av[0] == 0) av[0] = _acmdln;
    for (i = 0; i < 64 && av[i]; ++i) { /* 数一下有几个参数 */ }
    if (argc) *argc = i;
    if (argv) *argv = av;
    if (envp) *envp = (char**)0x580300;
    (void)do_wildcard;
    (void)startinfo;
    return 0;
}

/* 环境变量表 */
char*** __initenv(void) { return (char***)0x580300; }

/* 异常处理：兼容层不支持 SEH，遇到就直接返回「继续搜索」 */
int __C_specific_handler(void* a, unsigned long b, unsigned long c, void* d,
                         void* e, unsigned long f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

/* 数学错误处理、locale 初始化：都做成空操作 */
void __setusermatherr(void* f) { (void)f; }
void __lconv_init(void) { }

/* 信号：不支持，一律返回 SIG_ERR */
void (*signal(int sig, void (*handler)(int)))(int)
{
    (void)sig; (void)handler;
    return (void (*)(int))-1;
}

void _amsg_exit(int code) { os_exit(code); for (;;) {} }
void _initterm(void (**a)(void), void (**b)(void)) { (void)a; (void)b; }
void _initterm_e(void (**a)(void), void (**b)(void)) { (void)a; (void)b; }
void _cexit(void) { }
int  _onexit(void (*f)(void), void* arg, void* d) { (void)f; (void)arg; (void)d; return 0; }
int  _lock(int id) { (void)id; return 0; }
int  _unlock(int id) { (void)id; return 0; }
int  _controlfp(unsigned short f, unsigned short mask) { (void)f; (void)mask; return 0; }
void _set_app_type(int t) { (void)t; }
void __set_app_type(int t) { (void)t; }
int* __p__fmode(void) { return &_fmode; }
int  __mingw_app_type = 1;
int  __main(void) { return 0; }

/* DllMain：动态库被装载时调用 */
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reason; (void)reserved;
    return TRUE;
}
