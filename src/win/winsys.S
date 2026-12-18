/*
 * winsys.S - 兼容层到 Strange OS 系统调用的桥
 *
 * DLL 里的代码是 Windows x64 ABI（rcx/rdx/r8/r9 + 栈参数），
 * 而 OS 的系统调用是 Linux 约定（rax=号，rdi/rsi/rdx/r10/r8/r9）。
 * 这里把参数搬一下再发 syscall。
 *
 *   long wsys(long n, long a1, long a2, long a3, long a4, long a5, long a6);
 *
 * MS ABI 的栈参数位置：进入函数时 [rsp]=返回地址，[rsp+8..+40] 是
 * shadow space，第 4 个及以后的参数从 [rsp+40] 开始。
 */
    .text
    .globl  wsys
wsys:
    movq    %rcx, %rax          /* rax = 调用号 */
    movq    %rdx, %rdi          /* a1 */
    movq    %r8,  %rsi          /* a2 */
    movq    %r9,  %rdx          /* a3 */
    movq    40(%rsp), %r10      /* a4 */
    movq    48(%rsp), %r8       /* a5 */
    movq    56(%rsp), %r9       /* a6 */
    syscall
    ret
