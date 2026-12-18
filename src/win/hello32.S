/*
 * hello32.S -> HELLO32.EXE
 *
 * 一个真正的 32 位 Windows PE32 可执行文件（i386 兼容模式）。
 * 用 GNU as --32 + ld -m i386pe 生成，不带任何导入表 / CRT。
 *
 * Strange OS 的 WOW64 地基把它装进 IA-32e compat mode：
 * 系统调用走 int 0x80，参数用 i386 寄存器约定
 *   eax = 调用号, ebx/ecx/edx/esi/edi = 参数
 * SYS_WRITE = 1, SYS_EXIT = 60。
 */
    .code32
    .text
    .globl _start
_start:
    movl    $1, %eax            /* SYS_WRITE */
    movl    $1, %ebx            /* stdout */
    movl    $msg, %ecx          /* 缓冲区 */
    movl    $msglen, %edx       /* 长度 */
    int     $0x80

    movl    $60, %eax           /* SYS_EXIT */
    xorl    %ebx, %ebx          /* 退出码 0 */
    int     $0x80
    hlt

    .section .rdata
msg:
    .ascii  "Hello from a 32-bit Windows program!\r\n"
    .set    msglen, . - msg
