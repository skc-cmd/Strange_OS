/*
 * main.c - 微内核初始化与中断总分发
 *
 * 这里没有文件系统、没有控制台、没有 shell：
 * 内核启动后只把 CONSOLE / VFS / SHELL 三个服务，以及 PID 0 的
 * System Idle Process，作为 ring3 进程装入各自地址空间，然后进入 ring3。
 * 之后内核只负责响应 int 0x80、时钟抢占与把 IRQ1 转成 IPC 消息。
 */
#include "kernel.h"

u64 g_cpu_ticks  = 0;
u64 g_idle_ticks = 0;
/* 时钟中断里投递的通知放在 .bss，避免占用 4 KiB 内核中断栈 */
static struct ipc_msg s_timer_msg;
static struct ipc_msg s_net_tick_msg;

/* 用 rep stosq 一次清零 68 MiB（内核 identity 映射覆盖到 4 GiB） */
static void zero_qwords(void* p, u64 count)
{
    __asm__ volatile("rep stosq"
                     : "+D"(p), "+c"(count)
                     : "a"(0ULL)
                     : "memory");
}

/* 把 PAYLOAD.BIN 里的稀疏包展开成完整的双 FAT32 卷组。
   放在 vmm_init() 之后执行：此时用的是内核自己的 4 GiB identity 页表，
   不依赖 UEFI 固件遗留的映射范围。 */
static void ramdisk_expand(struct boot_info* bi)
{
    struct sparse_hdr* h;
    const u8* rec;
    u8* dst = (u8*)RAMDISK_PHYS_BASE;
    u64 expected = (u64)VOLUME_COUNT * VOLUME_SIZE_BYTES;
    u32 i;

    if (!bi->ramdisk_sparse_phys || !bi->ramdisk_sparse_size)
        kpanic("ramdisk: sparse package missing");
    if (bi->ramdisk_phys != RAMDISK_PHYS_BASE || bi->ramdisk_size != expected)
        kpanic("ramdisk: target layout mismatch");

    h = (struct sparse_hdr*)bi->ramdisk_sparse_phys;
    if (h->magic != SPARSE_MAGIC || h->sector_size != SPARSE_SECTOR
        || h->image_size != expected)
        kpanic("ramdisk: sparse header invalid");
    if ((u64)h->count * (SPARSE_SECTOR + 4ULL) + sizeof(struct sparse_hdr)
        > bi->ramdisk_sparse_size)
        kpanic("ramdisk: sparse package truncated");

    zero_qwords(dst, expected / 8);
    rec = (const u8*)(bi->ramdisk_sparse_phys + sizeof(struct sparse_hdr));
    for (i = 0; i < h->count; ++i) {
        u32 lba = *(const u32*)rec;
        if (lba >= expected / SPARSE_SECTOR)
            kpanic("ramdisk: sparse LBA out of range");
        memcpy(dst + (u64)lba * SPARSE_SECTOR, rec + 4, SPARSE_SECTOR);
        rec += SPARSE_SECTOR + 4;
    }

    if (dst[510] != 0x55 || dst[511] != 0xAA || dst[82] != 'F')
        kpanic("ramdisk: expanded volume has no FAT32 boot sector");
    kprintf("ramdisk: %u nonzero sectors -> %u MiB FAT32 volume group @0x%x\n",
            h->count, (unsigned)(expected >> 20), (unsigned)RAMDISK_PHYS_BASE);
}

struct trap_frame* dispatch_trap(struct trap_frame* tf)
{
    u64 v = tf->vector;

    if (v == VEC_SYSCALL) {
        syscall_handle(tf);
    } else if (v == IRQ_TIMER) {
        irq_eoi(0);
        irq_net_tick();
        /* CPU 时间记账：每个 tick 记到当前进程名下，idle 单独累计 */
        ++g_cpu_ticks;
        if (g_current) {
            ++g_current->cpu_ticks;
            if (g_current->is_idle) ++g_idle_ticks;
            if (g_current->timeslice > 0)
                --g_current->timeslice;
        }
        /* 每 50 tick（100Hz -> 2Hz）给 console 一个刷新节拍：光标闪烁与
           帧率统计都按它走。绝不能每个 tick 都投递——100Hz 的 TIMER 消息
           会塞满全局 IPC 队列，把 shell 的输出与 VFS 请求全挤丢。
           若上一条 TIMER 还没被 console 取走则直接跳过（合并）。 */
        if (g_cpu_ticks % 50 == 0 && g_endpoint_owner[EP_CONSOLE] &&
            !ipc_queued(EP_CONSOLE, MSG_IRQ_TIMER)) {
            memset(&s_timer_msg, 0, sizeof(s_timer_msg));
            s_timer_msg.from = EP_KERNEL;
            s_timer_msg.code = MSG_IRQ_TIMER;
            ipc_deliver(EP_CONSOLE, &s_timer_msg);
        }
        /* 每 10 tick（100 Hz -> 100 ms）给协议栈一个时钟，用于 TCP 重传、
           ARP/ND 老化、DHCP 超时。内核不解释任何网络语义。
           同样合并：上一条没被取走就跳过。 */
        if (g_cpu_ticks % 10 == 0 && g_endpoint_owner[EP_NET] &&
            !ipc_queued(EP_NET, MSG_NET_TICK)) {
            memset(&s_net_tick_msg, 0, sizeof(s_net_tick_msg));
            s_net_tick_msg.from = EP_KERNEL;
            s_net_tick_msg.code = MSG_NET_TICK;
            ipc_deliver(EP_NET, &s_net_tick_msg);
        }
    } else if (v == IRQ_KEYBOARD) {
        irq_eoi(1);
        irq_keyboard();
        dev_irq_count(1);              /* 设备表：IRQ1 记账 */
    } else if (v == IRQ_MOUSE) {
        irq_eoi(12);
        irq_mouse();
        dev_irq_count(12);            /* 设备表：IRQ12 记账 */
    } else if (irq_net_line() && v == 0x20u + irq_net_line() &&
               g_endpoint_owner[EP_NET]) {
        irq_eoi(irq_net_line());
        irq_net();                /* 内部有速率抑制，计数也在那里做 */
    } else if (v >= 0x20u && v <= 0x2Fu) {
        /* 其余 PIC IRQ：先 EOI，再按设备表里的路由转发给认领它的驱动。
           没有路由就只是忽略（含 spurious IRQ7/IRQ15），绝不能当成异常。 */
        u8 line = (u8)(v - 0x20u);
        irq_eoi(line);
        dev_irq_notify(line);
    } else {
        kprintf("exception vec=0x%x rip=0x%x err=0x%x cs=0x%x tid=%u\n",
                v, tf->rip, tf->error, tf->cs,
                g_current ? g_current->tid : 0);
        /* 只记录第一次崩溃现场（后续异常不覆盖它，方便事后查） */
        if (!crash_valid()) crash_record(tf, v, "user-mode exception");
        if (tf->cs & 3) {
            /* 用户态异常：终止该进程，切到别的线程（不 iretq 回出错栈帧） */
            if (g_current) {
                g_current->state = PROC_STATE_DEAD;
                g_current->timeslice = 0;
            }
        } else {
            kpanic("exception in kernel mode");
        }
    }

    return sched_pick(tf);
}

void kernel_main(struct boot_info* bi)
{
    struct trap_frame* first;
    int a, b, c, d, e;

    g_boot = bi;
    if (!bi || bi->magic != PAYLOAD_MAGIC)
        kpanic("invalid PAYLOAD / boot_info magic");
    if (!bi->kernel_entry)
        kpanic("kernel entry is null");

    pmm_init();
    vmm_init();          /* 丢弃固件页表，建立内核自己的 identity 页表 */
    ramdisk_expand(bi);  /* 展开稀疏包，得到完整的 C:/D: 双 FAT32 卷组 */
    irq_init();          /* GDT/IDT/TSS + 8259 + PIT */
    clock_init(bi);      /* 墙上时钟基准：UEFI 用固件时间，BIOS 读 CMOS RTC */
    ipc_init();
    dev_init();          /* 统一设备表：内置设备 + 热插拔事件日志 */
    proc_init();
    sched_init();

    kprintf("\nStrange OS (x86-64 long mode)\n");
    kprintf("boot mode: %s | payload @0x%x, %u bytes, %u modules\n",
            bi->boot_mode == BOOT_MODE_BIOS ? "BIOS" : "UEFI",
            (u64)bi->phys_base, (u32)bi->total_size, bi->module_count);
    kprintf("kernel entry 0x%x | ramdisk 0x%x (%u bytes)\n",
            bi->kernel_entry, bi->ramdisk_phys, (u32)bi->ramdisk_size);
    kprintf("microkernel: pmm/vmm/sched/ipc/irq only; drivers+fs+shell are ring3\n");

    /* ring3 系统服务 + PID 0 系统空闲进程，全部是 PE32+ EFI 映像 */
    a = proc_spawn_by_name("CONSOLE.ELF");   /* VGA + 键盘驱动服务 */
    b = proc_spawn_by_name("VFS.ELF");       /* FAT + POSIX 服务 */
    c = proc_spawn_by_name("SHELL.ELF");     /* CMD 风格命令行 */
    d = proc_spawn_by_name("IDLE.ELF");      /* PID 0 System Idle Process */
    e = proc_spawn_by_name("NETD.ELF");      /* 网卡驱动 + TCP/IP 协议栈 */

    kprintf("spawned: console=%d vfs=%d shell=%d netd=%d idle_pid=%d\n",
            a, b, c, e, d);
    if (a < 0 || b < 0 || c < 0 || d < 0)
        kpanic("a boot module is missing");
    if (!g_idle || !g_idle->is_idle || g_idle->tid != 0)
        kpanic("system idle process (PID 0) missing");

    /* 选第一个就绪进程并进入 ring3；RFLAGS.IF=1 会随之打开中断 */
    first = sched_pick((struct trap_frame*)0);
    if (!first)
        kpanic("no runnable thread");
    kprintf("entering ring3 (first tid=%u)...\n", g_current->tid);
    enter_ring3(first);

    kpanic("enter_ring3 unexpectedly returned");
}
