/*
 * hello.c -> HELLO.EXE
 *
 * 一个真正的 Windows 控制台程序（用 MinGW 编译成 PE32+ exe），
 * 用来验证 Strange OS 上的 Win32 兼容层：它会从导入表里找到
 * msvcrt.dll 与 KERNEL32.dll，由内核装载并把导出函数填进 IAT。
 *
 * 在真实 Windows 上直接双击也能跑；在 Strange OS 里用
 *   run C:\WINDOWS\SYSTEM32\HELLO.EXE
 */
#include <stdio.h>
#include <string.h>

int main(void)
{
    char buf[64];

    printf("Hello from a Windows program!\n");
    strcpy(buf, "Strange OS runs native Windows PE executables.");
    printf("%s\n", buf);
    printf("printf/malloc work; stdout is a real file handle.\n");
    return 0;
}
