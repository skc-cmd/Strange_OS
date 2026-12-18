/*
 * start.S - 微内核 64 位入口、IDT stub、上下文切换与底层硬件例程
 *
 * 关键设计：内核态永远关中断（所有 IDT 门为 interrupt-gate，int 0x80
 * 由 ring3 触发），因此 CPU 中断栈帧始终是 ring3->ring0 的完整 5 项
 * (RIP/CS/RFLAGS/RSP/SS)，trap_frame 布局唯一，调度只需换 RSP + CR3。
 * 单核 + 关中断也让 IPC 队列天然原子，无需锁。
 */
    .code64
    .section .text

/* ---------------------------------------------------------------
 * 内核入口：RDI = boot_info*（BIOS 引导扇区 / UEFI 加载器都会这样设置）
 * --------------------------------------------------------------- */
    .globl _start
_start:
    cli
    cld
    movq    $0x300000, %rsp
    /* 内核用 x86_64-w64-mingw32-gcc 编译，遵循 Microsoft x64 ABI：
       第一个参数在 RCX（不是 System V 的 RDI），且调用方必须为
       被调函数预留 32 字节 shadow/home space。 */
    movq    %rcx, %r15              /* 暂存 boot_info 指针 */
    subq    $32, %rsp
    call    kernel_main
    cli
1:  hlt
    jmp     1b

/* ---------------------------------------------------------------
 * 中断 / 系统调用 stub
 *
 * 0..47 号向量各自占 16 字节，C 侧 IDT 地址 = isr_stub_base + vec*16。
 * 每个 stub: push $0 (伪错误码) ; push $vec ; jmp isr_common ; 7 字节填充。
 * 带 CPU 错误码的异常会多压一项，dispatch_trap 对这些向量直接 panic，
 * 不做 iretq，因此不影响正常路径的栈帧。
 * --------------------------------------------------------------- */
    .macro STUB v
    .align 16
    push    $0                      /* 伪错误码 */
    push    $\v
    jmp     isr_common
    .space  7
    .endm

    /* CPU 会自动压错误码的异常（#DF/#TS/#NP/#SS/#GP/#PF/#AC/#CP/
       #VC/#SX）绝不能再 push 伪错误码：否则 isr_common 保存的
       trap_frame 会比 struct trap_frame 多 8 字节，tf->rip / tf->cs
       全部错位。这里用两个 NOP 顶替，保持每个 stub 恰好 16 字节。 */
    .macro STUB_ERR v
    .align 16
    .byte   0x90, 0x90
    push    $\v
    jmp     isr_common
    .space  7
    .endm

    .align 16
    .globl isr_stub_base
isr_stub_base:
    STUB 0
    STUB 1
    STUB 2
    STUB 3
    STUB 4
    STUB 5
    STUB 6
    STUB 7
    STUB_ERR 8
    STUB 9
    STUB_ERR 10
    STUB_ERR 11
    STUB_ERR 12
    STUB_ERR 13
    STUB_ERR 14
    STUB 15
    STUB 16
    STUB_ERR 17
    STUB 18
    STUB 19
    STUB 20
    STUB_ERR 21
    STUB 22
    STUB 23
    STUB 24
    STUB 25
    STUB 26
    STUB 27
    STUB 28
    STUB_ERR 29
    STUB_ERR 30
    STUB 31
    STUB 32
    STUB 33
    STUB 34
    STUB 35
    STUB 36
    STUB 37
    STUB 38
    STUB 39
    STUB 40
    STUB 41
    STUB 42
    STUB 43
    STUB 44
    STUB 45
    STUB 46
    STUB 47

    .align 16
    .globl isr_syscall
isr_syscall:
    push    $0
    push    $0x80
    jmp     isr_common

/* ---------------------------------------------------------------
 * syscall 指令入口（Linux x86-64 ABI，ELF 程序用这条指令）
 *
 * 与 int 0x80 不同，`syscall` 既不切栈也不压帧：
 *   进来时 rcx = 返回 rip，r11 = rflags，rsp 还是用户栈。
 * 这里先把手上的用户 rsp 存到全局（单核，无并发），切到本进程的
 * 内核栈，再照 int 门的样子手工压出一个 trap_frame，
 * 之后直接跳进 isr_common，返回路径完全共用。
 * --------------------------------------------------------------- */
    .align 16
    .globl syscall_entry
syscall_entry:
    movq    %rsp, g_syscall_ursp(%rip)
    movq    g_tss_rsp0(%rip), %rsp          /* TSS.RSP0 = 当前进程内核栈顶 */
    pushq   $0x23                           /* ss     = SEL_UDATA */
    pushq   g_syscall_ursp(%rip)            /* rsp */
    pushq   %r11                            /* rflags */
    pushq   $0x1B                           /* cs     = SEL_UCODE */
    pushq   %rcx                            /* rip */
    pushq   $0                                /* error */
    pushq   $0x80                             /* vector */
    jmp     isr_common

    .align 16
    .globl isr_default
isr_default:
    push    $0
    push    $0xFF
    jmp     isr_common

/* ---------------------------------------------------------------
 * 通用入口：保存全部 GPR -> C 分发 -> 可能换栈 -> 恢复 -> iretq
 *
 * struct trap_frame 从低地址到高地址：
 *   rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15, vector, error,
 *   rip,cs,rflags,rsp,ss
 * --------------------------------------------------------------- */
    .globl isr_common
isr_common:
    push    %r15
    push    %r14
    push    %r13
    push    %r12
    push    %r11
    push    %r10
    push    %r9
    push    %r8
    push    %rbp
    push    %rdi
    push    %rsi
    push    %rdx
    push    %rcx
    push    %rbx
    push    %rax
    movq    %rsp, %rcx              /* Microsoft x64 ABI：tf 指针走 RCX */
    cld
    subq    $32, %rsp               /* shadow space；call 后 RSP%16=8 */
    call    dispatch_trap
    movq    %rax, %rsp              /* 切到目标线程的保存帧（同时丢弃 shadow） */
    pop     %rax
    pop     %rbx
    pop     %rcx
    pop     %rdx
    pop     %rsi
    pop     %rdi
    pop     %rbp
    pop     %r8
    pop     %r9
    pop     %r10
    pop     %r11
    pop     %r12
    pop     %r13
    pop     %r14
    pop     %r15
    addq    $16, %rsp               /* 跳过 vector / error */
    iretq

/* ---------------------------------------------------------------
 * 内核初始化完成后第一次进入 ring3：直接加载 idle 线程的陷阱帧
 * --------------------------------------------------------------- */
    .globl enter_ring3
enter_ring3:
    movq    %rcx, %rsp
    pop     %rax
    pop     %rbx
    pop     %rcx
    pop     %rdx
    pop     %rsi
    pop     %rdi
    pop     %rbp
    pop     %r8
    pop     %r9
    pop     %r10
    pop     %r11
    pop     %r12
    pop     %r13
    pop     %r14
    pop     %r15
    addq    $16, %rsp
    iretq

/* ---------------------------------------------------------------
 * 底层硬件例程（Microsoft x64 ABI：RCX/RDX/R8/R9）
 * --------------------------------------------------------------- */
/* 加载 GDT 后用 far return 把 CS 刷新成 0x08（固件/引导器的 CS 选择子不同） */
    .globl gdt_load
gdt_load:
    lgdt    (%rcx)
    popq    %rax                /* 返回地址 */
    pushq   $0x08
    pushq   %rax
    lretq

    .globl idt_load
idt_load:
    lidt    (%rcx)
    ret

    .globl tss_load
tss_load:
    ltr     %cx
    ret

    .globl write_cr3
write_cr3:
    movq    %rcx, %cr3
    ret

    .globl read_cr3
read_cr3:
    movq    %cr3, %rax
    ret

    .globl invlpg
invlpg:
    invlpg  (%rcx)
    ret

    .globl port_in
port_in:
    movw    %cx, %dx
    xorl    %eax, %eax
    inb     %dx, %al
    ret

    .globl port_out
port_out:
    movb    %dl, %al
    movw    %cx, %dx
    outb    %al, %dx
    ret

    /* PCI 配置空间用 0xCF8(地址) / 0xCFC(数据)，是 32 位端口。
       仅由 SYS_PORT_IN32 / SYS_PORT_OUT32 授权给用户态网卡驱动。 */
    .globl port_in32
port_in32:
    movw    %cx, %dx
    inl     %dx, %eax
    ret

    .globl port_out32
port_out32:
    movl    %edx, %eax          /* 先取 32 位值，再改 dx 端口（会覆盖低 16 位） */
    movw    %cx, %dx
    outl    %eax, %dx
    ret

/* ---------------------------------------------------------------
 * GDT / TSS 静态数据
 * --------------------------------------------------------------- */
    .section .data
    .align 16
    .globl g_gdt
g_gdt:
    .quad   0x0000000000000000      /* 0x00 null          */
    .quad   0x00AF9A000000FFFF      /* 0x08 ring0 code 64 */
    .quad   0x00CF92000000FFFF      /* 0x10 ring0 data    */
    .quad   0x00AFFA000000FFFF      /* 0x18 ring3 code 64 */
    .quad   0x00CFF2000000FFFF      /* 0x20 ring3 data    */
    .quad   0x0000000000000000      /* 0x28 TSS (C 填充)  */
    .quad   0x0000000000000000
    .quad   0x00CFFA000000FFFF      /* 0x38 ring3 code 32 (compat mode, L=0 D=1) */

    .align 16
    .globl g_tss
    .globl g_tss_rsp0
g_tss:
    .long   0                       /* reserved0 */
g_tss_rsp0:
    .quad   0                       /* RSP0，调度时更新 */
    .quad   0                       /* RSP1 */
    .quad   0                       /* RSP2 */
    .quad   0                       /* reserved */
    .quad   0,0,0,0                /* IST1..IST4 */
    .quad   0,0,0                  /* IST5..IST7 */
    .quad   0                       /* reserved */
    .long   0                       /* I/O map base + reserved */

    /* 旧版 kernel.h 中声明的 isr_entry_table 保留为兼容符号 */
    .globl isr_entry_table
isr_entry_table:
    .quad   isr_stub_base

    /* syscall_entry 切栈前暂存用户 RSP（单核，全局槽足够） */
    .align 8
    .globl g_syscall_ursp
g_syscall_ursp:
    .quad   0
