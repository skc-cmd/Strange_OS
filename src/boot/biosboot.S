/*
 * biosboot.S - StrangeOS BIOS / Legacy 引导扇区
 *
 * 由 El Torito "no emulation" 启动项加载 2048 字节到物理 0x7C00，
 * CS=0x0000, IP=0x7C00, DL=模拟光驱号。
 *
 * 引导链（全部是真实的 x86 机器码，不是固件托管的 EFI 应用）：
 *   1. 16 位实模式：A20、INT 13h AH=42h (EDD LBA) 从 ISO 读取
 *      PAYLOAD.BIN 到低内存暂存区 0x10000。
 *   2. 32 位保护模式：把暂存区搬到物理 1 MiB (0x100000)，
 *      手工构造 PML4/PDPT/PD，用 2 MiB 大页 identity-map 低 4 GiB。
 *   3. 置 IA32_EFER.LME + CR4.PAE + CR0.PG 进入 x86-64 long mode。
 *   4. 从 boot_info (payload 头部) 读出 kernel_entry，跳转。
 *
 * 与 UEFI 加载器 efiload.c 完全对称：两者都把同一份 PAYLOAD.BIN
 * 放到 0x100000，RDI 指向 boot_info，然后进入同一个微内核。
 *
 * 构建脚本会在镜像的 0x600 / 0x604 处 patch 两个 u32：
 *   PAYLOAD 的 ISO LBA (2048 字节扇区) 与 PAYLOAD 的字节数。
 */
    .equ LOAD,      0x7C00          /* BIOS 加载地址 */
    .equ PATCH_LBA, 0x8200          /* LOAD + 0x600 */
    .equ PATCH_SZ,  0x8204          /* LOAD + 0x604 */
    .equ DRIVE,     0x8208          /* LOAD + 0x608，保存 DL */
    .equ STAGE,     0x10000         /* 32 KiB 弹跳缓冲（实模式可寻址） */
    .equ COPY_OFF,  0x8260          /* LOAD + 0x660：本段在 payload 内的字节偏移 */
    .equ COPY_LEN,  0x8264          /* LOAD + 0x664：本段字节数 */
    .equ DEST,      0x100000        /* payload / 内核目标地址 */
    .equ PML4,      0x90000
    .equ PDPT,      0x91000
    .equ PDT,       0x92000
    .equ MAGIC,     0x53544F53      /* "STOS" */
    /* VBE 的结构缓冲区：INT 10 会往这里写 512 字节 VbeInfoBlock 与
       256 字节 ModeInfoBlock。绝对不能放在 0x7C00..0x8400 ——
       那是引导扇区自己的代码区，写进去会把后面的指令改成垃圾。
       0xC000..0xFFFF 是传统内存里稳定空闲的一段。 */
    .equ VBE_VIB,   0xC000
    .equ VBE_MIB,   0xC200
    .equ VBE_OUT,   0xC300


    .globl _start
    .text

/* ---------------------------------------------------------------
 * 16 位实模式
 * --------------------------------------------------------------- */
    .code16
_start:
    cli
    cld
    xorw    %ax, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    $LOAD, %sp
    movb    %dl, DRIVE                  /* 保存 El Torito 模拟驱动器号 */

    movw    $(LOAD + (msg_bios - _start)), %si
    call    print16

    /* EDD 检测：INT 13h AH=41h, BX=55AAh */
    movb    $0x41, %ah
    movw    $0x55AA, %bx
    movb    DRIVE, %dl
    int     $0x13
    jc      disk_error
    cmpw    $0xAA55, %bx
    jne     disk_error
    testw   $1, %cx                     /* 支持 AH=42h 扩展读？ */
    jz      disk_error

    /* ---- 打开 A20 (Fast A20 / 端口 0x92) ---- */
    inb     $0x92, %al
    orb     $0x02, %al
    andb    $0xFE, %al                  /* 不要置 bit0 (复位) */
    outb    %al, $0x92

    /* ---- 读 PAYLOAD.BIN ----------------------------------------
     * 每轮最多读 16 个 2048 字节扇区 = 32 KiB 到固定弹跳缓冲 0x10000，
     * 然后进保护模式把这一块拷到 DEST + 已读偏移，再退回实模式继续读。
     *
     * 旧实现直接把 payload 累积读进 0x10000..0x9F000（572 KiB 上限），
     * 因为实模式 INT 13h 的缓冲区必须低于 1 MiB。现在 payload 里还要
     * 装下编辑器与编译器，所以改成"分段弹跳"：实模式只负责搬 32 KiB，
     * 高位地址由保护模式下的 rep movsl 写，容量只受内存限制。
     */
    /* 按扇区计数，避免 payload 长度不是 2048 倍数时最后一次下溢成死循环 */
    movl    PATCH_SZ, %ebp
    addl    $2047, %ebp
    shrl    $11, %ebp                   /* EBP = 总扇区数 */
    movl    $0, %ebx                    /* EBX = 已读扇区数 */
read_loop:
    testl   %ebp, %ebp
    jz      read_done

    movl    %ebp, %eax
    cmpl    $16, %eax
    jbe     1f
    movl    $16, %eax
1:
    movw    %ax, (LOAD + (dap_count - _start))  /* 本次扇区数 */

    /* 先算好本段目标偏移与字节数（int 13 之后不再依赖任何 BIOS 输出） */
    movl    %ebx, %ecx
    shll    $11, %ecx                  /* 本段之前已读字节数 */
    movw    $COPY_OFF, %di             /* 0x8260 在实模式 16 位可直接寻址 */
    movl    %ecx, (%di)
    movl    %eax, %edx
    shll    $11, %edx                  /* 本段字节数 */
    movl    %edx, 4(%di)
    movl    PATCH_LBA, %ecx
    addl    %ebx, %ecx                 /* LBA = payload_lba + 已读扇区 */
    movl    %ecx, (LOAD + (dap_lba - _start))
    movl    $0,   (LOAD + (dap_lba + 4 - _start))

    /* 缓冲区固定在 0x10000，永远不跨 64 KiB 边界 */
    movw    $(STAGE >> 4), (LOAD + (dap_seg - _start))
    movw    $0, (LOAD + (dap_off - _start))

    movb    $0x42, %ah
    movb    DRIVE, %dl
    movw    $(LOAD + (dap - _start)), %si
    int     $0x13
    jc      disk_error

    /* 进保护模式把这一段拷到 1 MiB+。偏移/长度在 int 13 之前就已算好，
       因为 BIOS 可能改写 DAP 里的计数字段，不能回读它。
       已读扇区计数从 COPY_LEN 反推，EAX 在 INT 13 之后已不可信。 */
    movw    $COPY_LEN, %di
    movl    (%di), %eax
    shrl    $11, %eax
    addl    %eax, %ebx
    subl    %eax, %ebp

    cli
    lgdt    (LOAD + (gdtr - _start))
    movl    %cr0, %eax
    orl     $1, %eax
    movl    %eax, %cr0
    .byte   0x66, 0xEA                 /* 16:32 far jump -> 32 位代码段 */
    .long   (LOAD + (pm_copy - _start))
    .word   0x08

/* ---------------------------------------------------------------
 * 保护模式：拷贝一段弹跳数据，然后退回实模式继续读盘
 * --------------------------------------------------------------- */
    .code32
    .align 16
pm_copy:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    %ax, %gs
    movl    $0x7000, %esp              /* 32 KiB 弹跳缓冲之下的空闲区 */

    movl    $STAGE, %esi
    movl    COPY_OFF, %edi
    addl    $DEST, %edi
    movl    COPY_LEN, %ecx
    addl    $3, %ecx
    shrl    $2, %ecx
    cld
    rep     movsl

    /* 回实模式必须分两步：
       1) 先在 PE=1 时 far jump 到 GDT 里的 16 位代码段 0x20；
       2) 再清 CR0.PE，然后用实模式 far jump（选择子 0 = 物理 0 段）。
       直接"清 PE 再跳 0x20"会把选择子当实模式段地址，跳到 0x200 附近。 */
    .byte   0x66, 0xEA
    .word   (LOAD + (pm_rm16 - _start))
    .word   0x20

    .code16
pm_rm16:
    movw    $0x10, %ax                 /* 仍用 flat data 段，基址 0 */
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    $0x7C00, %sp
    movl    %cr0, %eax
    andl    $0xFFFFFFFE, %eax          /* 清 PE -> 实模式 */
    movl    %eax, %cr0
    .byte   0xEA                        /* 实模式 far jump: 段 0 + 物理偏移 */
    .word   (LOAD + (rm_back - _start))
    .word   0x0000

rm_back:
    movw    $0x0000, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    $LOAD, %sp
    sti
    jmp     read_loop

read_done:
    /* magic 自检延后到保护模式阶段进行（16 位模式寻址不到 1 MiB 以上） */

    /* ---- VBE 2.0：设置 640x480x32bpp 线性帧缓冲（LFB）----
       成功后 console 会通过 SYS_GOPINFO 拿到这块 framebuffer，
       用与 UEFI GOP 完全相同的点阵字体 + Aero 箭头路径绘制 CMD。
       失败则保持 boot_info.gop 全 0，console 自动回退 VGA 文本模式。 */
    call    vbe_setup

    /* ---- 进入 32 位保护模式 ---- */
    cli
    lgdt    (LOAD + (gdtr - _start))
    movl    %cr0, %eax
    orl     $1, %eax
    movl    %eax, %cr0
    /* 手写 66 EA imm32 sel16，确保 32 位 far jump（不依赖汇编器前缀推断） */
    .byte   0x66, 0xEA
    .long   (LOAD + (pm32 - _start))
    .word   0x08

/* ---------------------------------------------------------------
 * 16 位 BIOS 打印小工具
 * --------------------------------------------------------------- */
print16:
    lodsb
    testb   %al, %al
    jz      1f
    movb    $0x0E, %ah
    movw    $0x0007, %bx
    int     $0x10
    jmp     print16
1:
    ret

disk_error:
    movw    $(LOAD + (msg_disk - _start)), %si
    call    print16
    jmp     halt16
magic_error:
    movw    $(LOAD + (msg_magic - _start)), %si
    call    print16
halt16:
    cli
    hlt
    jmp     halt16

/* ---------------------------------------------------------------
 * VBE 2.0 图形模式设置（16 位实模式）
 *   成功：把 LFB 信息按 struct gop_info 的 BIOS 暂存布局写进
 *         vbe_gop，并置 vbe_ok=1；pm32 阶段再搬进 boot_info.gop(+416)。
 *   失败：vbe_ok=0，boot_info.gop 保持全 0（console 回退文本模式）。
 *   ModeInfoBlock 用引导扇区内 0x400 起的 256 字节暂存，代码区在
 *   0x2CE 前结束，patch 区在 0x600，互不重叠。
 * --------------------------------------------------------------- */
/* 串口单字符调试（引导早期，CONSOLE 服务还没接管串口） */
    .macro  SER ch
    pushw   %ax
    pushw   %dx
    movw    $0x3F8, %dx
    movb    $\ch, %al
    outb    %al, %dx
    popw    %dx
    popw    %ax
    .endm

vbe_setup:
    SER     0x31                        /* '1': entered */
    /* 先探测 VBE 2.0：INT 0x4F00 AX=4F00, ES:DI -> VbeInfoBlock。
       缓冲区物理地址 = LOAD + 0x400 (=0x8000)，ES=0, DI=该地址。 */
    movw    $0x0000, %ax
    movw    %ax, %es
    movw    $(VBE_VIB), %di
    movw    $0x4F00, %ax
    int     $0x10
    cmpw    $0x004F, %ax
    jne     vbe_fail
    SER     0x32                        /* '2': VBE detected */
    /* VbeInfoBlock +0..+3 必须是 "VESA" (小端 0x41534556) */
    cmpl    $0x41534556, (VBE_VIB)
    jne     vbe_fail
    SER     0x33                        /* '3': VESA signature ok */

    /* ---- 自动扫描屏幕能力 ----
       遍历 VbeInfoBlock.VideoModePtr 指向的模式号表（0xFFFF 结尾），
       逐个用 0x4F01 查询，只保留 32bpp + LFB 可用的模式，取面积最大者。
       QEMU / 真实显卡提供多大就用多大，不再硬编码任何分辨率。
       最佳面积/模式号存 VBE_OUT+0x30/+0x34，避免 BIOS 中断破坏寄存器。 */
    movw    (VBE_VIB + 0x0E), %si       /* VideoModePtr offset */
    movw    (VBE_VIB + 0x10), %ax       /* VideoModePtr segment */
    movw    %ax, %fs
    movl    $0, (VBE_OUT + 0x30)        /* best area */
    movw    $0, (VBE_OUT + 0x34)        /* best mode */
vbe_scan_loop:
    movw    %fs:(%si), %cx
    addw    $2, %si
    cmpw    $0xFFFF, %cx
    je      vbe_scan_done
    orw     $0x4000, %cx                /* 要求线性帧缓冲 */
    pushw   %es
    pushw   %fs
    pushw   %si
    pushw   %cx
    xorw    %ax, %ax
    movw    %ax, %es
    movw    $(VBE_MIB), %di
    movw    $0x4F01, %ax
    int     $0x10
    popw    %cx
    popw    %si
    popw    %fs
    popw    %es
    cmpw    $0x004F, %ax
    jne     vbe_scan_loop
    movw    (VBE_MIB), %ax              /* ModeAttributes */
    andw    $0x0081, %ax                /* bit0 支持 + bit7 LFB */
    cmpw    $0x0081, %ax
    jne     vbe_scan_loop
    cmpb    $32, (VBE_MIB + 0x19)      /* BitsPerPixel */
    jne     vbe_scan_loop
    movzwl  (VBE_MIB + 0x12), %eax     /* XResolution */
    movzwl  (VBE_MIB + 0x14), %edx     /* YResolution */
    mull    %edx                        /* edx:eax = 面积 */
    cmpl    (VBE_OUT + 0x30), %eax
    jbe     vbe_scan_loop
    movl    %eax, (VBE_OUT + 0x30)
    movw    %cx, (VBE_OUT + 0x34)
    jmp     vbe_scan_loop
vbe_scan_done:
    movw    (VBE_OUT + 0x34), %bx
    testw   %bx, %bx
    jz      vbe_fail
    SER     0x34                        /* '4': scan done */
    /* 重新取最佳模式的 ModeInfoBlock，随后按它设置模式 */
    xorw    %ax, %ax
    movw    %ax, %es
    movw    $(VBE_MIB), %di
    movw    $0x4F01, %ax
    movw    %bx, %cx
    int     $0x10
    cmpw    $0x004F, %ax
    jne     vbe_fail
    movw    $0x4F02, %ax                /* BX 已是含 LFB 位的最佳模式号 */
    int     $0x10
    cmpw    $0x004F, %ax
    jne     vbe_fail
    SER     0x36                        /* '6': mode set ok */

    /* ---- 解析 ModeInfoBlock -> BIOS 暂存 gop ----
       vbe_ok  @ LOAD+0x610 (1B)
       vbe_gop @ LOAD+0x620 (32B): width,height,stride,format,
                                   fb_phys(lo,hi),fb_size(lo,hi)
       均落在 patch 区(0x600..0x608)之后、DRIVE(0x608)之后的空闲区。 */
    movzwl  (VBE_MIB + 0x12), %eax          /* XResolution */
    movl    %eax, (VBE_OUT + 0x10)
    movzwl  (VBE_MIB + 0x14), %eax          /* YResolution */
    movl    %eax, (VBE_OUT + 0x14)
    movzwl  (VBE_MIB + 0x32), %eax          /* LinBytesPerScanLine / 4 = 像素 stride */
    shrl    $2, %eax
    movl    %eax, (VBE_OUT + 0x18)
    movl    $1,   (VBE_OUT + 0x1C)          /* format=1: BGRX，与 UEFI GOP 字节序一致 */
    movl    (VBE_MIB + 0x28), %eax          /* PhysBasePtr (LFB phys), 零扩展 64 位 */
    movl    %eax, (VBE_OUT + 0x20)
    movl    $0,   (VBE_OUT + 0x24)
    movzwl  (VBE_MIB + 0x32), %eax          /* fb_size = LinBytesPerScanLine * height */
    movzwl  (VBE_MIB + 0x14), %ecx
    mull    %ecx
    movl    %eax, (VBE_OUT + 0x28)
    movl    %edx, (VBE_OUT + 0x2C)
    movb    $1, (VBE_OUT + 0x00)            /* vbe_ok */
    SER     0x53                        /* 'S': success */
    ret
vbe_fail:
    SER     0x46                        /* 'F': fail */
    movb    $0, (VBE_OUT + 0x00)
    ret

/* ---------------------------------------------------------------
 * 32 位保护模式：搬移 payload、构建页表、开启长模式
 * --------------------------------------------------------------- */
    .code32
    .align 16
pm32:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    %ax, %gs
    movl    $0x7000, %esp

    /* PAYLOAD.BIN 在分段读取阶段已经逐个 32 KiB 块拷到 DEST，
       这里不再整体搬移，直接校验 magic。 */

    /* payload 头 4 字节必须是 "STOS" */
    cmpl    $MAGIC, DEST
    je      3f
    movl    $0x1F421F21, 0xB8000        /* 白底蓝字 "!!" 提示后停机 */
    cli
4:  hlt
    jmp     4b
3:
    /* 填写引导信息（与 UEFI 加载器一致） */
    movl    $1, DEST + 48               /* boot_mode = BOOT_MODE_BIOS */
    movl    $0x40000, DEST + 72         /* mem_upper_kb = 256 MiB */

    /* 若 VBE 图形模式设置成功，把暂存 gop 搬进 boot_info.gop (+416)。
       +416 fb_phys(8) +424 fb_size(8) +432 width +436 height +440 stride
       +444 format ...（其余 mask/map_offset 保持 0，console 只用前几项） */
    cmpb    $0, (VBE_OUT + 0x00)
    je      5f
    movl    (VBE_OUT + 0x10), %eax
    movl    %eax, DEST + 432             /* width */
    movl    (VBE_OUT + 0x14), %eax
    movl    %eax, DEST + 436             /* height */
    movl    (VBE_OUT + 0x18), %eax
    movl    %eax, DEST + 440             /* stride */
    movl    (VBE_OUT + 0x1C), %eax
    movl    %eax, DEST + 444             /* format */
    movl    (VBE_OUT + 0x20), %eax
    movl    %eax, DEST + 416             /* fb_phys lo */
    movl    (VBE_OUT + 0x24), %eax
    movl    %eax, DEST + 420             /* fb_phys hi */
    movl    (VBE_OUT + 0x28), %eax
    movl    %eax, DEST + 424             /* fb_size lo */
    movl    (VBE_OUT + 0x2C), %eax
    movl    %eax, DEST + 428             /* fb_size hi */
5:

    /* 清空页表区 0x90000..0x94000 (32 KiB) */
    movl    $PML4, %edi
    movl    $(0x8000 >> 2), %ecx
    xorl    %eax, %eax
    rep     stosl

    /* PML4[0] -> PDPT */
    movl    $(PDPT | 3), %eax
    movl    %eax, PML4

    /* PDPT[0..3] -> 4 张 PD（每张覆盖 1 GiB） */
    movl    $PDPT, %edi
    movl    $(PDT | 3), %eax
    movl    $4, %ecx
1:
    movl    %eax, (%edi)
    addl    $0x1000, %eax
    addl    $8, %edi
    loop    1b

    /* 4 * 512 个 2 MiB 大页，identity-map 低 4 GiB，U/S=0（仅内核） */
    movl    $PDT, %edi
    xorl    %eax, %eax                 /* 当前物理地址 */
    movl    $2048, %ecx
2:
    movl    %eax, %ebx
    orl     $0x83, %ebx                 /* P=1 RW=1 PS=1 */
    movl    %ebx, (%edi)
    movl    $0, 4(%edi)
    addl    $0x200000, %eax
    addl    $8, %edi
    loop    2b

    /* CR3 -> PML4 */
    movl    $PML4, %eax
    movl    %eax, %cr3

    /* IA32_EFER.LME = 1 */
    movl    $0xC0000080, %ecx
    rdmsr
    orl     $0x100, %eax
    wrmsr

    /* CR4.PAE = 1 */
    movl    %cr4, %eax
    orl     $0x20, %eax
    movl    %eax, %cr4

    /* CR0.PG = 1 -> 进入 long mode（此时 CS 仍是 32 位段，处于兼容模式） */
    movl    %cr0, %eax
    orl     $0x80000000, %eax
    movl    %eax, %cr0

    /* far jump 到 L=1 的 64 位代码段，正式进入 64 位模式 */
    ljmp    $0x18, $(LOAD + (lm64 - _start))

/* ---------------------------------------------------------------
 * 64 位长模式：设置栈与参数，跳入微内核
 * --------------------------------------------------------------- */
    .code64
    .align 16
lm64:
    movq    $0x300000, %rsp
    movq    $DEST, %rcx                 /* boot_info*（Microsoft x64 ABI: RCX） */
    movq    (DEST + 40), %rax           /* boot_info.kernel_entry */
    testq   %rax, %rax
    jz      bad_entry
    jmp     *%rax
bad_entry:
    cli
    hlt
    jmp     bad_entry

/* ---------------------------------------------------------------
 * 静态数据（全部用 "LOAD + (符号-_start)" 计算绝对地址，避免重定位）
 * --------------------------------------------------------------- */
    .align 8
dap:
    .byte   0x10, 0x00                 /* DAP 大小 / 保留 */
dap_count:
    .word   16                         /* 扇区数（patch） */
dap_off:
    .word   0x0000                     /* buffer offset（patch） */
dap_seg:
    .word   (STAGE >> 4)               /* buffer segment（patch） */
dap_lba:
    .quad   0                          /* 起始 LBA（patch） */

msg_bios:
    .asciz  "StrangeOS: BIOS boot (real -> protected -> long mode)\r\n"
msg_disk:
    .asciz  "\r\nBIOS: INT13 extended read failed.\r\n"
msg_magic:
    .asciz  "\r\nBIOS: PAYLOAD magic mismatch (CD sector size?).\r\n"

/* patch 区：构建脚本把 payload LBA / 字节数写在这里 */
    .org 0x600, 0x00
patch_area:
    .long   0                          /* 0x600 payload LBA */
    .long   0                          /* 0x604 payload size */
    .long   0                          /* 0x608 保留（DRIVE 使用该地址） */


/* GDT 必须避开 0x8000..0x8200：那是 VBE 的 VbeInfoBlock/ModeInfoBlock
   缓冲区，INT 10 会把整个 512 字节结构写进去。旧的 GDT 就在这个区间里，
   代码一变长就被 VBE 覆盖，lgdt 之后 far jump 直接 triple fault。
   放到 LOAD+0x700 (0x8300)：在 patch 区之后、引导签名之前。 */
    .org 0x700, 0x00
gdt:
    .quad   0x0000000000000000         /* 0x00 null */
    .quad   0x00CF9A000000FFFF         /* 0x08 32-bit code (D=1) */
    .quad   0x00CF92000000FFFF         /* 0x10 flat data */
    .quad   0x00AF9A000000FFFF         /* 0x18 64-bit code (L=1, D=0) */
    .quad   0x00009A000000FFFF         /* 0x20 16-bit code (段读取弹跳用) */
gdt_end:
gdtr:
    .word   (gdt_end - gdt - 1)
    .long   (LOAD + (gdt - _start))

/* 2048 字节镜像末尾的引导签名（no-emulation 下 BIOS 不强制检查，保留兼容） */
    .org 0x7FE, 0x00
    .byte   0x55, 0xAA
