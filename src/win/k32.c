/*
 * k32.c -> C:/WINDOWS/SYSWOW64/KERNEL32.DLL (32 位 PE32)
 *
 * WOW64 的 32 位 kernel32。用 gcc -m32 -c 编成 COFF 对象，再用
 * ld -m i386pe --shared 生成真正的 PE32 动态库；导出名由 k32.def
 * 映射成 Windows 标准的无下划线名字（GetStdHandle / WriteFile ...）。
 *
 * 这里没有 Windows 内核，所有 API 直接落到 Strange OS 的 i386
 * 系统调用 ABI：int 0x80，eax=号，ebx/ecx/edx=前三个参数。
 * 32 位程序与 32 位 DLL 都跑在 IA-32e 兼容模式里，地址全在 4 GiB 以下。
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

#define STD_OUTPUT_HANDLE ((u32)-11)
#define STD_ERROR_HANDLE  ((u32)-12)

int w32_GetStdHandle(u32 n)
{
    if (n == STD_OUTPUT_HANDLE) return 1;
    if (n == STD_ERROR_HANDLE)  return 2;
    return 0;
}

int w32_WriteFile(u32 h, const void* buf, u32 len, u32* written, void* ov)
{
    int r = sys3(1, (int)h, (int)(uptr)buf, (int)len);
    (void)ov;
    if (written) *written = (r > 0) ? (u32)r : 0;
    return (r > 0) ? 1 : 0;
}

int w32_ReadFile(u32 h, void* buf, u32 len, u32* got, void* ov)
{
    int r = sys3(0, (int)h, (int)(uptr)buf, (int)len);
    (void)ov;
    if (got) *got = (r > 0) ? (u32)r : 0;
    return (r > 0) ? 1 : 0;
}

void w32_ExitProcess(u32 code)
{
    sys3(60, (int)code, 0, 0);
    for (;;) { }
}

const char* w32_GetCommandLineA(void)
{
    static const char cmd[] = "CRTTEST.EXE";
    return cmd;
}

u32 w32_GetVersion(void)          { return 0x00040004u; }
u32 w32_GetModuleHandleA(const char* name) { (void)name; return 0x00400000u; }
int w32_CloseHandle(u32 h)        { (void)h; return 1; }
void w32_Sleep(u32 ms)            { (void)ms; sys3(0x10C, 0, 0, 0); }  /* SYS_YIELD */
u32 w32_GetTickCount(void)        { return (u32)sys3(0x117, 0, 0, 0); } /* SYS_GETTIME */
u32 w32_GetCurrentProcessId(void) { return (u32)sys3(39, 0, 0, 0); }    /* SYS_GETPID */

int w32_lstrlenA(const char* s)
{
    int n = 0;
    if (!s) return 0;
    while (s[n]) ++n;
    return n;
}

int w32_MultiByteToWideChar(u32 cp, u32 flags, const char* src, int n,
                            unsigned short* dst, int cap)
{
    int i;
    (void)cp; (void)flags;
    if (n < 0) n = w32_lstrlenA(src);
    for (i = 0; i < n && i < cap; ++i) dst[i] = (unsigned short)(unsigned char)src[i];
    return n;
}

int DllMain(void* h, u32 reason, void* p)
{
    (void)h; (void)reason; (void)p;
    return 1;
}
