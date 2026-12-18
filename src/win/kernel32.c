/*
 * kernel32.c -> kernel32.dll （Win32 兼容层的系统 API）
 *
 * 用 MinGW 编译成 PE32+ 动态库。这里实现 Windows 程序最常用的一批
 * kernel32 导出：标准句柄、文件读写、进程退出、堆与虚拟内存。
 * 真正干活的部分转成 Strange OS 的系统调用，所以行为与 OS 原生一致。
 */
#include "win32.h"

#define SYS_READ    0
#define SYS_WRITE   1
#define SYS_OPEN    0x78
#define SYS_CLOSE   0x79
#define SYS_LSEEK   0x80
#define SYS_EXIT    60
#define SYS_CPUINFO 0x110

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

/* ---- 伪句柄：0/1/2 是标准流，其它是 OS 的文件描述符 ---- */
static DWORD g_last_error;

DWORD WINAPI GetStdHandle(DWORD which)
{
    if (which == STD_INPUT_HANDLE)  return 0;
    if (which == STD_OUTPUT_HANDLE) return 1;
    if (which == STD_ERROR_HANDLE)  return 2;
    return (DWORD)(long)-1;
}

BOOL WINAPI WriteFile(HANDLE h, LPCVOID buf, DWORD n, DWORD* written,
                      LPVOID overlapped)
{
    long r;
    (void)overlapped;
    if (written) *written = 0;
    r = os_write((long)h, (long)buf, (long)n);
    if (r < 0) return FALSE;
    if (written) *written = (DWORD)r;
    return TRUE;
}

BOOL WINAPI ReadFile(HANDLE h, LPVOID buf, DWORD n, DWORD* read,
                     LPVOID overlapped)
{
    long r;
    (void)overlapped;
    if (read) *read = 0;
    r = os_read((long)h, (long)buf, (long)n);
    if (r < 0) return FALSE;
    if (read) *read = (DWORD)r;
    return TRUE;
}

HANDLE WINAPI CreateFileA(LPCSTR path, DWORD access, DWORD share,
                           LPVOID security, DWORD creation,
                           DWORD flags, HANDLE template)
{
    long fd;
    (void)share; (void)security; (void)template;
    /* access: GENERIC_READ=1, GENERIC_WRITE=2, READ_WRITE=3 */
    fd = os_open((long)path, (long)access);
    if (fd < 0) {
        g_last_error = 2;                 /* FILE_NOT_FOUND */
        return INVALID_HANDLE_VALUE;
    }
    (void)creation; (void)flags;
    return (HANDLE)fd;
}

BOOL WINAPI CloseHandle(HANDLE h) { return os_close((long)h) >= 0 ? TRUE : FALSE; }

DWORD WINAPI GetFileSize(HANDLE h, DWORD* high)
{
    long n;
    if (high) *high = 0;
    n = os_lseek((long)h, 0, 2);
    return (DWORD)(n < 0 ? 0 : n);
}

DWORD WINAPI SetFilePointer(HANDLE h, LONG dist, LONG* distHigh, DWORD method)
{
    (void)distHigh;
    return (DWORD)os_lseek((long)h, (long)dist, (long)method);
}

BOOL WINAPI DeleteFileA(LPCSTR path) { (void)path; return FALSE; }
BOOL WINAPI FlushFileBuffers(HANDLE h) { (void)h; return TRUE; }

void WINAPI ExitProcess(UINT code)
{
    os_exit((long)code);
    for (;;) {}
}

void WINAPI ExitThread(UINT code) { os_exit((long)code); for (;;) {} }
void WINAPI TerminateProcess(HANDLE p, UINT code) { (void)p; os_exit((long)code); }

DWORD WINAPI GetLastError(void) { return g_last_error; }
void WINAPI SetLastError(DWORD e) { g_last_error = e; }

HANDLE WINAPI GetModuleHandleA(LPCSTR name) { (void)name; return 0; }
HANDLE WINAPI GetCurrentProcess(void) { return (HANDLE)(long)-1; }
DWORD WINAPI GetCurrentProcessId(void) { return 1; }
DWORD WINAPI GetCurrentThreadId(void) { return 1; }

LPCSTR WINAPI GetCommandLineA(void)
{
    /* 内核把命令行放在参数页 +512 处 */
    return (LPCSTR)0x580200;
}

DWORD WINAPI GetTickCount(void)
{
    unsigned long long cpu[3];
    wsys(SYS_CPUINFO, (long)cpu, 0, 0, 0, 0, 0);
    return (DWORD)(cpu[0] * 10);       /* 100 Hz -> 毫秒 */
}

void WINAPI Sleep(DWORD ms)
{
    volatile unsigned long long i;
    unsigned long long n = (unsigned long long)ms * 20000ULL;
    for (i = 0; i < n; ++i) { }
}

HANDLE WINAPI GetProcessHeap(void) { return (HANDLE)(long)0x1000; }

HANDLE WINAPI HeapAlloc(HANDLE heap, DWORD flags, SIZE_T size)
{
    (void)heap; (void)flags;
    return (HANDLE)wsys(0x120, (long)size, 0, 0, 0, 0, 0);   /* SYS_HEAPALLOC */
}

BOOL WINAPI HeapFree(HANDLE heap, DWORD flags, LPVOID mem)
{
    (void)heap; (void)flags; (void)mem;
    return TRUE;
}

LPVOID WINAPI VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD prot)
{
    (void)addr; (void)type; (void)prot;
    return (LPVOID)wsys(0x120, (long)size, 0, 0, 0, 0, 0);
}

BOOL WINAPI VirtualFree(LPVOID addr, SIZE_T size, DWORD type)
{
    (void)addr; (void)size; (void)type;
    return TRUE;
}

/* MinGW 的 CRT 启动会调用这些，缺一个程序就起不来 */
typedef struct {
    DWORD cb;
    void* lpReserved;
    void* lpDesktop;
    void* lpTitle;
    DWORD dwX, dwY, dwXSize, dwYSize;
    DWORD dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    WORD  wShowWindow, cbReserved2;
    void* lpReserved2;
    void* hStdInput;
    void* hStdOutput;
    void* hStdError;
} STARTUPINFOA;

void WINAPI GetStartupInfoA(STARTUPINFOA* si)
{
    if (!si) return;
    si->cb = sizeof(*si);
    si->hStdInput  = (void*)0;
    si->hStdOutput = (void*)1;
    si->hStdError  = (void*)2;
}

void* WINAPI GetEnvironmentStringsA(void) { return (void*)0x580200; }
void  WINAPI FreeEnvironmentStringsA(void* p) { (void)p; }

DWORD WINAPI GetEnvironmentVariableA(LPCSTR name, LPSTR buf, DWORD size)
{
    (void)name; (void)buf; (void)size;
    return 0;
}

BOOL WINAPI SetEnvironmentVariableA(LPCSTR name, LPCSTR value)
{
    (void)name; (void)value;
    return FALSE;
}

DWORD WINAPI TlsAlloc(void) { return 0; }
BOOL  WINAPI TlsFree(DWORD index) { (void)index; return TRUE; }
void* WINAPI TlsGetValue(DWORD index) { (void)index; return 0; }
BOOL  WINAPI TlsSetValue(DWORD index, void* v) { (void)index; (void)v; return TRUE; }

void WINAPI InitializeCriticalSection(void* cs) { (void)cs; }
void WINAPI DeleteCriticalSection(void* cs) { (void)cs; }
void WINAPI EnterCriticalSection(void* cs) { (void)cs; }
void WINAPI LeaveCriticalSection(void* cs) { (void)cs; }

BOOL WINAPI QueryPerformanceCounter(long long* c) { if (c) *c = 0; return TRUE; }
BOOL WINAPI QueryPerformanceFrequency(long long* f) { if (f) *f = 1000; return TRUE; }
void WINAPI GetSystemTimeAsFileTime(long long* t) { if (t) *t = 0; }

void WINAPI RtlUnwind(void* a, void* b, void* c, void* d)
{
    (void)a; (void)b; (void)c; (void)d;
}

unsigned long WINAPI RaiseException(unsigned long c, unsigned long a,
                                     unsigned long b, void* p)
{
    (void)c; (void)a; (void)b; (void)p;
    return 0;
}

/* ================= 应用注册表（Win32 Reg* API） =================
 * 真 Windows 的注册表是分层的 HKEY 树；这里把 HKEY 简化成「键路径的
 * 句柄」，数据由 VFS 存在 C:\SYSTEM\REGISTRY.DAT（key|name|value）。
 * Windows 程序调用 RegQueryValueExA 时走 SYS_REG_GET，内核转发给 VFS，
 * 行为与 shell 的 reg 命令完全一致。
 */
#define SYS_REG_GET   0x12C
#define SYS_REG_SET   0x12D
#define SYS_REG_DEL   0x12E
#define SYS_REG_LIST  0x12F

#define REG_SZ               1
#define ERROR_SUCCESS        0
#define ERROR_FILE_NOT_FOUND 2

#define REG_KEY_MAX   16
#define REG_PATH_MAX  160
#define REG_VAL_MAX   256

typedef void* HKEY;
typedef long  LONG;
typedef DWORD REGSAM;

static char g_reg_keys[REG_KEY_MAX][REG_PATH_MAX];
static int  g_reg_nkeys;
static char g_reg_val[REG_VAL_MAX];

static void reg_cpy(char* dst, const char* src, int cap)
{
    int i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; ++i; }
    dst[i] = 0;
}

static const char* reg_key_of(HKEY h)
{
    unsigned long long idx = (unsigned long long)h;
    if (!idx || idx > (unsigned long long)g_reg_nkeys) return (const char*)0;
    return g_reg_keys[idx - 1];
}

LONG WINAPI RegOpenKeyExA(HKEY parent, LPCSTR sub, DWORD opt,
                          REGSAM sam, HKEY* out)
{
    int idx;
    const char* base;
    (void)opt; (void)sam;
    if (!sub || !out || g_reg_nkeys >= REG_KEY_MAX)
        return ERROR_FILE_NOT_FOUND;
    idx = g_reg_nkeys++;
    base = reg_key_of(parent);
    if (base) {
        int i = 0, j = 0;
        while (base[i] && j + 1 < REG_PATH_MAX)
            g_reg_keys[idx][j++] = base[i++];
        if (j + 1 < REG_PATH_MAX) g_reg_keys[idx][j++] = '\\';
        i = 0;
        while (sub[i] && j + 1 < REG_PATH_MAX)
            g_reg_keys[idx][j++] = sub[i++];
        g_reg_keys[idx][j] = 0;
    } else {
        reg_cpy(g_reg_keys[idx], sub, REG_PATH_MAX);
    }
    *out = (HKEY)(unsigned long long)(idx + 1);
    return ERROR_SUCCESS;
}

LONG WINAPI RegCreateKeyExA(HKEY h, LPCSTR sub, DWORD reserved, LPCSTR cls,
                            DWORD opt, REGSAM sam, void* sa,
                            HKEY* out, DWORD* disp)
{
    (void)reserved; (void)cls; (void)sa;
    if (disp) *disp = 1;
    return RegOpenKeyExA(h, sub, opt, sam, out);
}

LONG WINAPI RegCloseKey(HKEY h)
{
    (void)h;
    return ERROR_SUCCESS;
}

LONG WINAPI RegQueryValueExA(HKEY h, LPCSTR name, DWORD* reserved,
                             DWORD* type, unsigned char* data, DWORD* size)
{
    const char* key = reg_key_of(h);
    long long n;
    DWORD i, cap, copy;
    (void)reserved;
    if (!key) return ERROR_FILE_NOT_FOUND;
    n = wsys(SYS_REG_GET, (long long)key,
             (long long)(name ? name : ""),
             (long long)g_reg_val, REG_VAL_MAX - 1, 0, 0);
    if (n <= 0) return ERROR_FILE_NOT_FOUND;
    if (type) *type = REG_SZ;
    if (data && size) {
        cap = *size;
        copy = (DWORD)n + 1;
        if (copy > cap) copy = cap;
        for (i = 0; i < copy; ++i) data[i] = (unsigned char)g_reg_val[i];
    }
    if (size) *size = (DWORD)n + 1;
    return ERROR_SUCCESS;
}

LONG WINAPI RegSetValueExA(HKEY h, LPCSTR name, DWORD reserved, DWORD type,
                           const unsigned char* data, DWORD size)
{
    const char* key = reg_key_of(h);
    DWORD i;
    (void)reserved; (void)type;
    if (!key || !data) return ERROR_FILE_NOT_FOUND;
    for (i = 0; i < size && i + 1 < REG_VAL_MAX && data[i]; ++i)
        g_reg_val[i] = (char)data[i];
    g_reg_val[i] = 0;
    wsys(SYS_REG_SET, (long long)key, (long long)(name ? name : ""),
         (long long)g_reg_val, 0, 0, 0);
    return ERROR_SUCCESS;
}

LONG WINAPI RegDeleteValueA(HKEY h, LPCSTR name)
{
    const char* key = reg_key_of(h);
    if (!key) return ERROR_FILE_NOT_FOUND;
    wsys(SYS_REG_DEL, (long long)key, (long long)(name ? name : ""),
         0, 0, 0, 0);
    return ERROR_SUCCESS;
}

BOOL WINAPI IsDebuggerPresent(void) { return FALSE; }
void WINAPI SetUnhandledExceptionFilter(LPVOID f) { (void)f; }

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reason; (void)reserved;
    return TRUE;
}
