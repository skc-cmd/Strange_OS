/* ============================================================
 * mbedTLS 平台层（Strange OS ring3）
 *
 * 内存：映射到 umalloc 的 u_calloc / u_free
 * 时间：内核墙上时钟（Unix 秒，UTC）
 * 熵：时间 + tid + 地址 + 计数器混合（ctr_drbg 初始种子用）
 * ============================================================ */
#include <stddef.h>
#include <stdarg.h>
#include "osdefs.h"
#include "ulib.h"
#include "umalloc.h"

void* os_calloc(size_t n, size_t size);
void  os_free(void* p);
long long os_time(long long* t);
int   mbedtls_hardware_poll(void* data, unsigned char* output,
                           size_t len, size_t* olen);
int   os_vsnprintf(char* s, size_t n, const char* fmt, va_list ap);
int   os_snprintf(char* s, size_t n, const char* fmt, ...);

static u64 g_entropy_mix;

void* os_calloc(size_t n, size_t size)
{
    return u_calloc((u64)n, (u64)size);
}

void os_free(void* p)
{
    u_free(p);
}

long long os_time(long long* t)
{
    long long v = (long long)sys_call0(SYS_GETTIME);
    if (t) *t = v;
    return v;
}

/* mbedTLS 的格式化输出：包一层 ulib 的 vsnprintf（ALT 模式） */
int os_vsnprintf(char* s, size_t n, const char* fmt, va_list ap)
{
    return vsnprintf(s, (u64)n, fmt, (__builtin_va_list)ap);
}

int os_snprintf(char* s, size_t n, const char* fmt, ...)
{
    __builtin_va_list ap;
    int r;
    __builtin_va_start(ap, fmt);
    r = vsnprintf(s, (u64)n, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

/* MinGW 下 platform.c 会因 __MINGW32__ 编译出 mbedtls_platform_win32_vsnprintf，
   它调用 vsnprintf_s（freestanding 无此符号）。这里提供等价的实现，
   转发到 ulib 的 vsnprintf。count 参数忽略（我们总是截断）。 */
int vsnprintf_s(char* s, size_t n, size_t count, const char* fmt, va_list ap)
{
    (void)count;
    return vsnprintf(s, (u64)n, fmt, (__builtin_va_list)ap);
}

int mbedtls_hardware_poll(void* data, unsigned char* output,
                          size_t len, size_t* olen)
{
    u64 mix;
    size_t i;
    (void)data;
    mix = ((u64)sys_call0(SYS_GETTIME) * 1000003u)
        ^ ((u64)sys_call0(SYS_GETTID) * 0x9E3779B97F4A7C15ull)
        ^ ((u64)(u64)output * 0xBF58476D1CE4E5B9ull)
        ^ (++g_entropy_mix * 0xC6A4A7935BD1E995ull);
    for (i = 0; i < len; ++i) {
        mix ^= mix >> 12;
        mix ^= mix << 25;
        mix ^= mix >> 27;
        output[i] = (unsigned char)((mix * 2685821657736338717ull) >> 40);
    }
    *olen = len;
    return 0;
}
