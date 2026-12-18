/*
 * w32.S -> W32.DLL
 *
 * 32 位 PE32 动态库，给 WOW64 闭环验证用。导出 w32_puts(const char*)：
 * 自己算长度，再用 int 0x80 的 i386 ABI 调 SYS_WRITE。
 *
 * ImageBase 固定在 0x420000 —— 必须落在 Strange OS 的 2 MiB 用户窗口
 * (0x400000..0x600000) 内，因为 32 位指针够不到 6 GiB 以上的区域。
 */
    .code32
    .text
    .globl _w32_puts
_w32_puts:
    movl    4(%esp), %ecx       /* 参数：字符串 */
    movl    %ecx, %edx
0:
    cmpb    $0, (%edx)
    je      1f
    incl    %edx
    jmp     0b
1:
    subl    %ecx, %edx          /* edx = 长度 */
    movl    $1, %eax            /* SYS_WRITE */
    movl    $1, %ebx            /* stdout */
    int     $0x80
    movl    $1, %eax
    ret

    .globl DllMain
DllMain:
    movl    $1, %eax
    ret     $12
