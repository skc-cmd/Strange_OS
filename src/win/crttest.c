/*
 * crttest.c -> C:/WINDOWS/SYSWOW64/CRTTEST.EXE
 *
 * 一个用 32 位 C 源码编出来的真 Windows PE32 程序：导入表里带
 * KERNEL32.DLL 与 MSVCRT.DLL，通过 IAT 调用标准 Windows API。
 * 用来验证 WOW64 的"32 位 CRT 闭环"：PE32 装载 -> SYSWOW64 里
 * 找到 32 位 DLL -> 4 字节 IAT 填充 -> 32 位 DLL 用 int 0x80 输出。
 *
 * 本机 MinGW 没有 32 位 libmingw32.a，所以用 -ffreestanding 编译、
 * ld -m i386pe 直接链接两个自建 DLL，入口是 crtmain（无 CRT 启动代码）。
 */
typedef unsigned int u32;

extern int printf(const char* fmt, ...);
extern int puts(const char* s);
extern void* malloc(u32 n);
extern u32 GetStdHandle(u32 n);
extern int WriteFile(u32 h, const void* buf, u32 len, u32* written, void* ov);
extern void ExitProcess(u32 code);

int crtmain(void)
{
    u32 written = 0;
    char* p = (char*)malloc(24);

    if (!p) return 1;
    p[0] = 'o'; p[1] = 'k'; p[2] = 0;

    printf("32-bit CRT: printf works, malloc=%s, number=%d, hex=%x\n",
           p, 32, 0x2A);
    puts("32-bit CRT: puts works");
    WriteFile(GetStdHandle((u32)-11),
              "32-bit CRT: WriteFile + GetStdHandle work\r\n", 43,
              &written, (void*)0);
    printf("32-bit CRT: wrote %u bytes via kernel32\n", written);
    ExitProcess(0);
    return 0;
}
