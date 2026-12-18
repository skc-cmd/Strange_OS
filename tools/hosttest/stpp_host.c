/*
 * stpp_host.c - 开发机侧的 st++ 垫片（数值格式化 + 参数表）
 */
#include "stpp_host.h"

static int g_argc;
static char** g_argv;

void host_set_args(int argc, char** argv)
{
    g_argc = argc;
    g_argv = argv;
}

int st_argc(void) { return g_argc; }

const char* st_argv(int i)
{
    if (i < 0 || i >= g_argc) return "";
    return g_argv[i];
}

char* itoa10(i64 v, char* buf)
{
    char tmp[24];
    int n = 0, i = 0;
    int neg = 0;
    u64 x;
    if (v < 0) { neg = 1; x = (u64)(-v); } else x = (u64)v;
    if (x == 0) tmp[n++] = '0';
    while (x) { tmp[n++] = (char)('0' + (int)(x % 10)); x /= 10; }
    if (neg) buf[i++] = '-';
    while (n) buf[i++] = tmp[--n];
    buf[i] = 0;
    return buf;
}

char* utoa10(u64 v, char* buf) { return itoa10((i64)v, buf); }

char* utoa16(u64 v, char* buf, int upper)
{
    const char* d = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[24];
    int n = 0, i = 0;
    if (v == 0) tmp[n++] = '0';
    while (v) { tmp[n++] = d[v & 0xF]; v >>= 4; }
    while (n) buf[i++] = tmp[--n];
    buf[i] = 0;
    return buf;
}
