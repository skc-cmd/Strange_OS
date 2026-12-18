/*
 * hello32dll.S -> DLLTEST.EXE
 *
 * 32 位 Windows PE32 程序，导入 W32.DLL 的 w32_puts。
 * 验证 WOW64 闭环：PE32 装载 -> 4 字节 IAT 解析 -> 32 位 DLL 导出 ->
 * int 0x80 系统调用 -> 输出。
 */
    .code32
    .text
    .globl _start
    .extern _w32_puts
_start:
    pushl   $msg
    call    _w32_puts           /* 通过 IAT 跳进 W32.DLL */
    addl    $4, %esp
    movl    $60, %eax           /* SYS_EXIT */
    xorl    %ebx, %ebx
    int     $0x80
    hlt

    .section .rdata
msg:
    .ascii  "Hello from a 32-bit Windows DLL!\r\n"
