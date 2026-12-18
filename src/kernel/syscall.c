/*
 * syscall.c - int 0x80 分发层
 *
 * 这里最能体现微内核：POSIX 系统调用（read/write/open/close/
 * execve/readdir/chdir/stat）在内核里**不做任何语义处理**，
 * 只是把参数打包成 ipc_msg 投递给 EP_VFS 用户态服务并阻塞等待回复。
 * 文件描述符、路径、FAT 全部由用户态解释。
 *
 * 内核自己只处理属于微内核职责的调用：IPC、线程、地址空间、
 * I/O 端口授权、boot 信息与进程表查询。
 */
#include "kernel.h"

/* console 处理完一次键盘 IRQ 后置位；消除「通知先于等待」的竞态 */
static u32 g_input_pending;

/* QEMU / Bochs VBE 配置端口：长模式下也能直接重设显示模式，
   不需要回到实模式调 INT 10h。索引口 0x1CE，数据口 0x1CF。 */
static inline void vbe_outw(u16 port, u16 val)
{
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port) : "memory");
}
static inline u16 vbe_inw(u16 port)
{
    u16 v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
#define VBE_DISPI_INDEX 0x1CE
#define VBE_DISPI_DATA  0x1CF

static int port_allowed(u16 p)
{
    return p == 0x60 || p == 0x64 || p == 0x61 ||
           p == 0x3D4 || p == 0x3D5 || p == 0x3F8 || p == 0x3FD;
}

/* PCI 配置空间：0xCF8 写地址、0xCFC 读写 32 位数据。
   网卡驱动在 ring3，只允许碰这两个端口，符合微内核「只授权设备」原则。 */
static int port32_allowed(u16 p)
{
    return p == 0xCF8 || p == 0xCFC;
}

static void block_on_recv(struct thread* t, u32 ep, u64 msg_ptr)
{
    sched_block_current(COPY_MSG, msg_ptr, IPC_MSG_SIZE);
    t->wait_ep   = ep;
    t->wait_tid  = 0;
    t->wait_irq  = 0;
}

/* 从用户态安全读取 NUL 结尾字符串：逐字节走页表检查，避免固定长度
 * 拷贝越过字符串尾部、踩进未映射页。返回写入字节数（含结尾 NUL）。 */
static int copy_user_string(struct thread* t, u64 uva, u8* dst, u32 cap)
{
    u32 i;
    u8 c;
    for (i = 0; i + 1 < cap; ++i) {
        if (copy_from_user(t, uva + i, &c, 1)) return -1;
        dst[i] = c;
        if (c == 0) return (int)(i + 1);
    }
    dst[cap - 1] = 0;
    return (int)cap;
}

/* 这几个调用的回复带文本负载，需要把 msg.data 回写到用户 buffer */
static int posix_reply_has_payload(u32 num)
{
    return num == SYS_READDIR || num == SYS_STAT || num == SYS_CHDIR ||
           num == SYS_USER_LIST;
}

/* 内核栈只有 4 KiB，日志/转储要用静态缓冲做中转 */
static char g_klog_xfer[8192];
static char g_crash_xfer[1024];
static char g_notice_xfer[4096];   /* 通知列表（64 条 × 96 字节） */
static char g_dev_xfer[512];     /* 设备清单/详情/事件日志，不超过 IPC_DATA_MAX */
static char g_dev_name[24];
static char g_dev_cls[12];
static char g_dev_drv[20];
static char g_dev_ev[80];

static void posix_forward(struct trap_frame* tf, u32 num,
                          u64 a0, u64 a1, u64 a2, u64 a3)
{
    struct thread* t = g_current;
    struct ipc_msg m;
    u32 cm = COPY_NONE;
    u64 ub = 0;
    u32 ul = 0;
    u32 len;
    int slen;

    memset(&m, 0, sizeof(m));
    m.from = t->tid;
    m.code = num;
    m.a0 = a0; m.a1 = a1; m.a2 = a2; m.a3 = a3;

    switch (num) {
    case SYS_WRITE:
        /* stdout 被重定向到文件时，改写到那个句柄（shell 的 > 与管道） */
        if (a0 == 1 && t->out_fd) m.a0 = t->out_fd;
        len = (u32)(a2 > IPC_DATA_MAX ? IPC_DATA_MAX : a2);
        if (copy_from_user(t, a1, m.data, len)) {
            tf->rax = (u64)-1; return;
        }
        m.len = len;
        break;
    case SYS_READ:
        /* stdin 被重定向到文件时，从那个句柄读（管道的下一段） */
        if (a0 == 0 && t->in_fd) m.a0 = t->in_fd;
        len = (u32)(a2 > IPC_DATA_MAX ? IPC_DATA_MAX : a2);
        m.len = len;
        cm = COPY_DATA;                    /* 回复里的 data 要写回用户 buffer */
        ub = a1;
        ul = len;
        break;
    case SYS_OPEN:
    case SYS_EXECVE:
    case SYS_READDIR:
    case SYS_CHDIR:
    case SYS_STAT:
        slen = copy_user_string(t, a0, m.data, IPC_DATA_MAX);
        if (slen < 0) { tf->rax = (u64)-1; return; }
        m.len = (u32)slen;
        /* 带负载的回复：a1=用户 buffer，a2=容量（0 表示按最大长度）。
           a1==0 时不回写，保持旧行为（只把 ret 写进 rax）。 */
        if (posix_reply_has_payload(num) && a1) {
            cm = COPY_DATA;
            ub = a1;
            ul = (a2 && a2 < IPC_DATA_MAX) ? (u32)a2 : (u32)IPC_DATA_MAX;
        }
        break;
    case SYS_USER_AUTH:
    case SYS_USER_ADD:
    case SYS_USER_DEL: {
        /* 参数是若干个以 NUL 分隔的字符串，顺序拷进 m.data */
        u32 off = 0;
        int r;
        r = copy_user_string(t, a0, m.data, 32);
        if (r < 0) { tf->rax = (u64)-1; return; }
        off += (u32)r;
        if (num != SYS_USER_DEL) {
            r = copy_user_string(t, a1, m.data + off, 32);
            if (r < 0) { tf->rax = (u64)-1; return; }
            off += (u32)r;
        }
        if (num == SYS_USER_ADD && a2) {
            r = copy_user_string(t, a2, m.data + off, 64);
            if (r < 0) { tf->rax = (u64)-1; return; }
            off += (u32)r;
        }
        m.len = off;
        break;
    }
    case SYS_USER_LIST:
        m.len = 0;
        if (a0) {
            cm = COPY_DATA;
            ub = a0;
            ul = (a1 && a1 < IPC_DATA_MAX) ? (u32)a1 : (u32)IPC_DATA_MAX;
        }
        break;
    case SYS_REG_GET:
    case SYS_REG_SET:
    case SYS_REG_DEL: {
        /* data = "key\0name\0[value\0]"，都是 NUL 分隔的字符串 */
        u32 off = 0;
        int r;
        r = copy_user_string(t, a0, m.data, 96);
        if (r < 0) { tf->rax = (u64)-1; return; }
        off += (u32)r;
        r = copy_user_string(t, a1, m.data + off, 96);
        if (r < 0) { tf->rax = (u64)-1; return; }
        off += (u32)r;
        if (num == SYS_REG_SET) {
            r = copy_user_string(t, a2, m.data + off, 256);
            if (r < 0) { tf->rax = (u64)-1; return; }
            off += (u32)r;
        }
        m.len = off;
        if (num == SYS_REG_GET && a2) {
            cm = COPY_DATA;
            ub = a2;
            ul = (a3 && a3 < IPC_DATA_MAX) ? (u32)a3 : (u32)IPC_DATA_MAX;
        }
        break;
    }
    case SYS_REG_LIST:
        m.len = 0;
        if (a0) {
            cm = COPY_DATA;
            ub = a0;
            ul = (a1 && a1 < IPC_DATA_MAX) ? (u32)a1 : (u32)IPC_DATA_MAX;
        }
        break;
    case SYS_SYMLINK:
    case SYS_LINK: {
        /* data = "link\0target\0" / "existing\0new\0" */
        u32 off = 0;
        int r;
        r = copy_user_string(t, a0, m.data, 96);
        if (r < 0) { tf->rax = (u64)-1; return; }
        off += (u32)r;
        r = copy_user_string(t, a1, m.data + off, 128);
        if (r < 0) { tf->rax = (u64)-1; return; }
        off += (u32)r;
        m.len = off;
        break;
    }
    case SYS_READLINK:
        slen = copy_user_string(t, a0, m.data, IPC_DATA_MAX);
        if (slen < 0) { tf->rax = (u64)-1; return; }
        m.len = (u32)slen;
        if (a1) {
            cm = COPY_DATA;
            ub = a1;
            ul = (a2 && a2 < IPC_DATA_MAX) ? (u32)a2 : (u32)IPC_DATA_MAX;
        }
        break;
    case SYS_UNLINK:
    case SYS_LOCKFILE:
        slen = copy_user_string(t, a0, m.data, 96);
        if (slen < 0) { tf->rax = (u64)-1; return; }
        m.len = (u32)slen;
        break;
    case SYS_LOCKLIST:
    case SYS_FSCK:
        m.len = 0;
        if (a0) {
            cm = COPY_DATA;
            ub = a0;
            ul = (a1 && a1 < IPC_DATA_MAX) ? (u32)a1 : (u32)IPC_DATA_MAX;
        }
        break;
    default:
        break;
    }

    if (!ipc_deliver(EP_VFS, &m)) { tf->rax = (u64)-1; return; }

    sched_block_current(cm, ub, ul);
    t->wait_ep  = EP_VFS;
    t->wait_tid = 0;
    /* tf->rax 留空：VFS 回复时由 wake_with_msg 写入 tf->rax */
}

void syscall_handle(struct trap_frame* tf)
{
    struct thread* t = g_current;
    u64 num = tf->rax;
    u64 a0, a1, a2, a3, a4;
    /* 64 位程序走 Linux x86-64 ABI（rdi/rsi/rdx/r10/r8/r9）；
       32 位兼容模式程序走 i386 ABI（eax=号, ebx/ecx/edx/esi/edi/ebp=参数）。
       32 位写寄存器会零扩展到 64 位，所以直接读 64 位字段即可。 */
    if (t && t->is_pe32) {
        a0 = tf->rbx; a1 = tf->rcx; a2 = tf->rdx;
        a3 = tf->rsi; a4 = tf->rdi;
    } else {
        a0 = tf->rdi; a1 = tf->rsi; a2 = tf->rdx;
        a3 = tf->r10; a4 = tf->r8;      /* 第 5 个参数（Linux ABI 的 r8） */
    }
    struct ipc_msg m;
    u64 pair[2];
    struct proc_info pi[MAX_THREADS];
    char name[MOD_NAME_MAX];
    u8 key;
    u32 i, n;

    if (!t) return;

    switch (num) {

    /* ---------------- 微内核 IPC ---------------- */
    case SYS_IPC_RECV:
        if (a0 >= EP_MAX) { tf->rax = (u64)-1; break; }
        if (ipc_try_recv((u32)a0, &m)) {
            copy_to_user(t, a1, &m, IPC_MSG_SIZE);
            tf->rax = (u64)m.ret;
        } else {
            block_on_recv(t, (u32)a0, a1);
        }
        break;

    case SYS_IPC_CALL: {
        struct ipc_msg cm;
        if (a0 >= EP_MAX || copy_from_user(t, a1, &cm, IPC_MSG_SIZE)) {
            tf->rax = (u64)-1; break;
        }
        cm.from = t->tid;
        if (!ipc_deliver((u32)a0, &cm)) { tf->rax = (u64)-1; break; }
        sched_block_current(COPY_MSG, a1, IPC_MSG_SIZE);
        t->wait_ep  = (u32)a0;
        t->wait_tid = g_endpoint_owner[a0];
        break;
    }

    case SYS_IPC_SEND: {
        struct ipc_msg sm;
        if (a0 >= EP_MAX || copy_from_user(t, a1, &sm, IPC_MSG_SIZE)) {
            tf->rax = (u64)-1; break;
        }
        sm.from = t->tid;
        tf->rax = ipc_deliver((u32)a0, &sm) ? 0 : (u64)-1;
        break;
    }

    case SYS_IPC_REPLY:
        if (copy_from_user(t, a1, &m, IPC_MSG_SIZE)) { tf->rax = (u64)-1; break; }
        tf->rax = ipc_reply((u32)a0, &m, t->tid) == 0 ? 0 : (u64)-1;
        break;

    case SYS_IRQ_WAIT:
        if (irq_take_key(&key)) {
            memset(&m, 0, sizeof(m));
            m.from = EP_KERNEL;
            m.code = MSG_IRQ_KEYBOARD;
            m.data[0] = key;
            m.len = 1;
            copy_to_user(t, a0, &m, IPC_MSG_SIZE);
            tf->rax = m.code;
        } else {
            sched_block_current(COPY_MSG, a0, IPC_MSG_SIZE);
            t->wait_irq = 1;
        }
        break;

    /* ---------------- 用户态驱动授权 ---------------- */
    case SYS_PORT_IN:
        tf->rax = port_allowed((u16)a0) ? port_in((u16)a0) : (u64)-1;
        break;
    case SYS_PORT_OUT:
        if (port_allowed((u16)a0)) { port_out((u16)a0, (u8)a1); tf->rax = 0; }
        else tf->rax = (u64)-1;
        break;
    case SYS_MAP_IO: {
        /* a2 = I/O 窗口内起始页偏移（0 保持旧行为：VGA 从窗口基址开始）。
           网卡驱动把 DMA 环放在前段、MMIO 寄存器放在后段，互不覆盖。 */
        u64 va = USER_IO_BASE + (a2 & 127ull) * 4096ull;
        tf->rax = (vmm_map_io(t->cr3, va, a0 & ~0xFFFull,
                              (u32)a1) == 0) ? 0 : (u64)-1;
        break;
    }

    /* ---------------- 网卡驱动硬件授权 ---------------- */
    case SYS_PORT_IN32:
        tf->rax = port32_allowed((u16)a0) ? port_in32((u16)a0) : (u64)-1;
        break;
    case SYS_PORT_OUT32:
        if (port32_allowed((u16)a0)) {
            port_out32((u16)a0, (u32)a1);
            tf->rax = 0;
        } else tf->rax = (u64)-1;
        break;
    case SYS_DMA_ALLOC: {
        u32 pages = (u32)a0;
        u32 slot  = (u32)a1;            /* I/O 窗口内起始页，避开 MMIO */
        u64 phys, va;
        if (!pages || slot + pages > USER_IO_PAGES) { tf->rax = 0; break; }
        phys = pmm_alloc_contig(pages);
        if (!phys) { tf->rax = 0; break; }
        va = USER_IO_BASE + (u64)slot * 4096ull;
        if (vmm_map_io(t->cr3, va, phys, pages) != 0) {
            tf->rax = 0;
            break;
        }
        tf->rax = phys;              /* 物理基址供 DMA 描述符使用 */
        break;
    }
    case SYS_VTOP:
        tf->rax = user_va_to_phys(t->cr3, a0);
        break;
    case SYS_IRQ_BIND:
        irq_bind_net((u8)a0);
        /* 同时把这条线登记进设备表，路由归属 NETD 的 eth0。
           网卡中断仍由 irq_net() 自己处理（带风暴抑制），这里只让
           设备表/IRQ 路由表能查到真实归属与中断次数。 */
        dev_irq_bind((u8)a0, EP_NET, "eth0", t ? t->tid : 0);
        tf->rax = 0;
        break;

    /* ---------------- 进程与系统信息 ---------------- */
    case SYS_SPAWN:
        /* 仅供启动期按 boot module 名装载系统服务；运行用户程序走
           SYS_SPAWN_IMAGE，映像由 VFS 从 FAT 文件系统读出。 */
        memset(name, 0, sizeof(name));
        if (copy_from_user(t, a0, name, MOD_NAME_MAX - 1)) {
            tf->rax = (u64)-1; break;
        }
        str_toupper(name);
        tf->rax = (u64)(i64)proc_spawn_by_name(name);
        break;

    case SYS_SPAWN_IMAGE: {
        char pname[MOD_NAME_MAX];
        char kcmd[USER_ARGS_MAX];
        const char* cmdline = (const char*)0;
        if (!a0 || !a1 || a1 > MAX_EXEC_IMAGE) { tf->rax = (u64)-1; break; }
        memset(pname, 0, sizeof(pname));
        if (a2) {
            if (copy_from_user(t, a2, pname, MOD_NAME_MAX - 1)) {
                tf->rax = (u64)-1; break;
            }
        } else {
            strncpy(pname, "PROGRAM.ELF", MOD_NAME_MAX - 1);
        }
        str_toupper(pname);
        /* a3 = 命令行字符串（可为 0）。内核只当它是不透明字节串，
           拷到内核栈上再交给 proc_create_from_user。 */
        if (a3) {
            memset(kcmd, 0, sizeof(kcmd));
            if (copy_from_user(t, a3, kcmd, sizeof(kcmd) - 1)) {
                tf->rax = (u64)-1; break;
            }
            cmdline = kcmd;
        }
        /* a4 = 真正的发起者 tid。程序一般是 VFS 代 shell 发起 spawn 的，
           调用者是 VFS，登录身份得从发起者那里取。 */
        {
            u32 sess = 0, ofd = 0, ifd = 0;
            if (a4) {
                u32 i;
                for (i = 0; i < MAX_THREADS; ++i)
                    if (g_threads[i].tid == (u32)a4) {
                        sess = g_threads[i].sess_uid;
                        ofd  = g_threads[i].out_fd;
                        ifd  = g_threads[i].in_fd;
                        break;
                    }
            }
            tf->rax = (u64)(i64)proc_create_from_user(pname, t, a0, a1,
                                                      cmdline, sess,
                                                      ofd, ifd);
        }
        break;
    }

    case SYS_IDLE:
        /* 仅 PID 0 可用：立即让出 CPU，这段时间由时钟中断计入 idle */
        if (!t->is_idle) { tf->rax = (u64)-1; break; }
        t->timeslice = 0;
        tf->rax = 0;
        /* 真正省电：开中断后 hlt，CPU 睡到下一个 IRQ 才醒来。
           只在 idle 的系统调用里做，此时内核没有其它操作在跑；
           iretq 会恢复用户态 RFLAGS(IF=1)，cli 只作用于内核这段。 */
        __asm__ volatile("sti; hlt; cli" ::: "memory");
        break;

    case SYS_CPUINFO: {
        u64 cpu[3];
        cpu[0] = g_cpu_ticks;
        cpu[1] = g_idle_ticks;
        cpu[2] = g_cpu_ticks - g_idle_ticks;
        tf->rax = copy_to_user(t, a0, cpu, sizeof(cpu)) == 0 ? 0 : (u64)-1;
        break;
    }

    /* ---- 墙上时钟 ---- */
    case SYS_GETTIME:
        tf->rax = kernel_now_unix();
        break;
    case SYS_SETTIME:
        clock_set_unix((u64)a0);
        if (g_boot && g_boot->boot_mode == BOOT_MODE_BIOS)
            rtc_write_unix((u64)a0);
        tf->rax = 0;
        break;

    /* ---- 用户身份 ---- */
    case SYS_GETUID:
        tf->rax = (u64)t->uid;
        break;
    case SYS_SETUID:
        /* 只能降级：普通进程不能把自己提权成 0 */
        if ((u32)a0 < t->uid) t->uid = (u32)a0;
        tf->rax = (u64)t->uid;
        break;

    case SYS_BOOTINFO:
        tf->rax = copy_to_user(t, a0, g_boot, sizeof(struct boot_info)) == 0                ? 0 : (u64)-1;
        break;

    case SYS_GOPINFO: {
        /* 只把帧缓冲交给显式请求的进程（console），并当场建立映射。
           内核本身不解析像素格式，也不绘制任何内容。 */
        struct gop_info gi;
        if (!g_boot || !g_boot->gop.fb_phys || !g_boot->gop.fb_size
            || g_boot->gop.format == 3 || !a0) {
            tf->rax = (u64)-1;
            break;
        }
        gi = g_boot->gop;
        gi.map_offset = gi.fb_phys & 0x1FFFFFull;
        if (vmm_map_framebuffer(t->cr3, gi.fb_phys, gi.fb_size) != 0) {
            tf->rax = (u64)-1;
            break;
        }
        tf->rax = copy_to_user(t, a0, &gi, sizeof(gi)) == 0 ? 0 : (u64)-1;
        break;
    }

    case SYS_SETRES: {
        /* 运行时调整分辨率：写 Bochs VBE DISPI 寄存器，读回确认，
           再更新 boot_info 并给调用者（console）重建帧缓冲映射。 */
        u32 w = (u32)a0, h = (u32)a1;
        u64 sz;
        u16 rx, ry;
        if (!g_boot || !g_boot->gop.fb_phys || w < 640 || w > 4096 ||
            h < 400 || h > 4096 || (w & 7)) { tf->rax = (u64)-1; break; }
        sz = (u64)w * (u64)h * 4ull;
        if (sz > 64ull * 1024ull * 1024ull) { tf->rax = (u64)-1; break; }
        vbe_outw(VBE_DISPI_INDEX, 4); vbe_outw(VBE_DISPI_DATA, 0x00);
        vbe_outw(VBE_DISPI_INDEX, 1); vbe_outw(VBE_DISPI_DATA, (u16)w);
        vbe_outw(VBE_DISPI_INDEX, 2); vbe_outw(VBE_DISPI_DATA, (u16)h);
        vbe_outw(VBE_DISPI_INDEX, 3); vbe_outw(VBE_DISPI_DATA, 32);
        vbe_outw(VBE_DISPI_INDEX, 4); vbe_outw(VBE_DISPI_DATA, 0x41);
        vbe_outw(VBE_DISPI_INDEX, 1); rx = vbe_inw(VBE_DISPI_DATA);
        vbe_outw(VBE_DISPI_INDEX, 2); ry = vbe_inw(VBE_DISPI_DATA);
        if (rx != (u16)w || ry != (u16)h) {
            /* 硬件不接受：把原分辨率写回去，绝不留下黑屏 */
            vbe_outw(VBE_DISPI_INDEX, 4); vbe_outw(VBE_DISPI_DATA, 0x00);
            vbe_outw(VBE_DISPI_INDEX, 1);
            vbe_outw(VBE_DISPI_DATA, (u16)g_boot->gop.width);
            vbe_outw(VBE_DISPI_INDEX, 2);
            vbe_outw(VBE_DISPI_DATA, (u16)g_boot->gop.height);
            vbe_outw(VBE_DISPI_INDEX, 3); vbe_outw(VBE_DISPI_DATA, 32);
            vbe_outw(VBE_DISPI_INDEX, 4); vbe_outw(VBE_DISPI_DATA, 0x41);
            tf->rax = (u64)-2;
            break;
        }
        g_boot->gop.width  = w;
        g_boot->gop.height = h;
        g_boot->gop.stride = w;
        g_boot->gop.fb_size = sz;
        if (vmm_map_framebuffer(t->cr3, g_boot->gop.fb_phys, sz) != 0) {
            tf->rax = (u64)-3;
            break;
        }
        tf->rax = 0;
        break;
    }

    case SYS_MEMINFO:
        pmm_stats(&pair[0], &pair[1]);
        tf->rax = copy_to_user(t, a0, pair, sizeof(pair)) == 0 ? 0 : (u64)-1;
        break;

    case SYS_PSLIST: {
        u32 max = (u32)(a1 > MAX_THREADS ? MAX_THREADS : a1);
        n = 0;
        for (i = 0; i < MAX_THREADS && n < max; ++i) {
            if (!g_threads[i].state) continue;
            pi[n].tid       = g_threads[i].tid;
            pi[n].state     = g_threads[i].state;
            pi[n].entry     = g_threads[i].entry;
            pi[n].cpu_ticks = g_threads[i].cpu_ticks;
            pi[n].is_idle   = g_threads[i].is_idle;
            pi[n].uid       = g_threads[i].uid;
            pi[n].sess_uid  = g_threads[i].sess_uid;
            strncpy(pi[n].name, g_threads[i].name, MOD_NAME_MAX - 1);
            pi[n].name[MOD_NAME_MAX - 1] = 0;
            ++n;
        }
        if (n) copy_to_user(t, a0, pi, (u64)n * sizeof(struct proc_info));
        tf->rax = n;
        break;
    }

    /* 阻塞式输入等待：没有按键时真正睡下去，而不是 yield 空转。
       console 把扫描码转成 ASCII、放进输入队列后调 SYS_NOTIFY_INPUT。
       g_input_pending 保证「通知先到、等待后到」也不会永久睡死。 */
    case SYS_WAIT_INPUT:
        if (g_input_pending) {
            g_input_pending = 0;
            tf->rax = 1;                       /* 已有输入，立即返回 */
        } else {
            sched_block_current(COPY_NONE, 0, 0);
            t->wait_ep   = 0;
            t->wait_tid  = 0;
            t->wait_irq  = 0;
            t->wait_input = 1;
            tf->rax = 0;
        }
        break;

    case SYS_NOTIFY_INPUT: {
        int wi;
        g_input_pending = 1;
        for (wi = 0; wi < MAX_THREADS; ++wi) {
            struct thread* w = &g_threads[wi];
            if (w->wait_input && w->state == PROC_STATE_BLOCKED) {
                w->wait_input = 0;
                w->copy_mode  = COPY_NONE;
                w->user_buf   = 0;
                w->user_len   = 0;
                if (w->tf) w->tf->rax = 1;
                sched_ready(w);
            }
        }
        tf->rax = 0;
        break;
    }

    case SYS_YIELD:
        t->timeslice = 0;
        tf->rax = 0;
        break;
    case SYS_GETTID:
    case SYS_GETPID:
        tf->rax = t->tid;
        break;
    case SYS_EXIT:
        t->state = PROC_STATE_DEAD;
        t->timeslice = 0;
        tf->rax = 0;
        break;

    /* ---------------- POSIX：一律转发给 VFS 服务 ---------------- */
    case SYS_READ:
    case SYS_WRITE:
    case SYS_OPEN:
    case SYS_CLOSE:
    case SYS_LSEEK:
    case SYS_EXECVE:
    case SYS_READDIR:
    case SYS_CHDIR:
    case SYS_STAT:
    case SYS_USER_AUTH:
    case SYS_USER_ADD:
    case SYS_USER_DEL:
    case SYS_USER_LIST:
    case SYS_REG_GET:
    case SYS_REG_SET:
    case SYS_REG_DEL:
    case SYS_REG_LIST:
    case SYS_SYMLINK:
    case SYS_READLINK:
    case SYS_LINK:
    case SYS_UNLINK:
    case SYS_LOCKFILE:
    case SYS_LOCKLIST:
    case SYS_FSCK:
        posix_forward(tf, (u32)num, a0, a1, a2, a3);
        break;

    /* Win32 兼容层：把一个 PE 动态库装进指定进程，并填好它的 IAT。
     * a0 = 目标 tid, a1 = 映像在调用者地址空间里的地址, a2 = 字节数,
     * a3 = DLL 名（调用者空间的字符串） */
    case SYS_LOAD_DLL: {
        struct thread* target = proc_find((u32)a0);
        char dll[24];
        if (!target || !a1 || !a2 || a2 > MAX_EXEC_IMAGE) {
            tf->rax = (u64)-1;
            break;
        }
        memset(dll, 0, sizeof(dll));
        if (copy_user_string(t, a3, (u8*)dll, sizeof(dll)) < 0) {
            tf->rax = (u64)-1;
            break;
        }
        tf->rax = (u64)(i64)pe_load_dll(target, t, a1, a2, dll);
        break;
    }
    /* WOW64：把 32 位 PE DLL 装进目标进程并填好 4 字节 IAT */
    case SYS_LOAD_DLL32: {
        struct thread* target = proc_find((u32)a0);
        char dll[24];
        if (!target || !a1 || !a2 || a2 > MAX_EXEC_IMAGE) {
            tf->rax = (u64)-1;
            break;
        }
        memset(dll, 0, sizeof(dll));
        if (copy_user_string(t, a3, (u8*)dll, sizeof(dll)) < 0) {
            tf->rax = (u64)-1;
            break;
        }
        tf->rax = (u64)(i64)pe32_load_dll(target, t, a1, a2, dll);
        break;
    }
    /* 放行被挂起的进程（Win32 兼容层装好 DLL 之后调用） */
    case SYS_RESUME: {
        struct thread* target = proc_find((u32)a0);
        if (!target) { tf->rax = (u64)-1; break; }
        if (target->pe_suspended) {
            target->pe_suspended = 0;
            target->state = PROC_STATE_READY;
            sched_ready(target);
        }
        tf->rax = 0;
        break;
    }

    /* 用户态堆：给兼容层的 malloc/VirtualAlloc 用。
     * 只往上分配，不回收（进程退出即释放）。 */
    case SYS_HEAPALLOC: {
        u64 len = a0;
        u64 npages = (len + 4095) / 4096;
        u64 va;
        u32 i;
        if (!len) { tf->rax = (u64)-1; break; }
        if (!t->heap_ptr) t->heap_ptr = USER_HEAP_BASE;
        va = t->heap_ptr;
        t->heap_ptr += npages * 4096;
        for (i = 0; i < npages; ++i) {
            u64 phys = pmm_alloc();
            if (!phys) { tf->rax = (u64)-1; break; }
            vmm_map_user(t->cr3, va + (u64)i * 4096, phys);
        }
        tf->rax = va;
        break;
    }

    /* ---- 内核日志与崩溃转储 ---- */
    case SYS_KLOG: {
        u32 cap = a1 < sizeof(g_klog_xfer) ? (u32)a1 : (u32)sizeof(g_klog_xfer);
        u32 n;
        if (!a0 || !cap) { tf->rax = 0; break; }
        n = klog_read(g_klog_xfer, cap);
        if (n && copy_to_user(t, a0, g_klog_xfer, n)) { tf->rax = (u64)-1; break; }
        tf->rax = n;
        break;
    }
    case SYS_KLOGCLEAR:
        klog_clear();
        crash_clear();
        tf->rax = 0;
        break;
    case SYS_CRASHINFO: {
        u32 cap = a1 < sizeof(g_crash_xfer) ? (u32)a1 : (u32)sizeof(g_crash_xfer);
        u32 n = crash_copy(g_crash_xfer, cap);
        if (n && copy_to_user(t, a0, g_crash_xfer, n)) { tf->rax = (u64)-1; break; }
        tf->rax = n;
        break;
    }

    /* ---- 统一设备框架 ---- */
    case SYS_DEV_LIST: {
        u32 cap = (a1 && a1 < sizeof(g_dev_xfer)) ? (u32)a1 : (u32)sizeof(g_dev_xfer);
        u32 next = 0;
        u32 n = dev_list_text(g_dev_xfer, cap, (u32)a2, &next);
        (void)next;                 /* 下一页索引写在文本的 NEXT= 行里 */
        if (a0 && n && copy_to_user(t, a0, g_dev_xfer, n)) {
            tf->rax = (u64)-1; break;
        }
        tf->rax = n;
        break;
    }
    case SYS_DEV_INFO: {
        u32 cap = (a2 && a2 < sizeof(g_dev_xfer)) ? (u32)a2 : (u32)sizeof(g_dev_xfer);
        u32 n;
        memset(g_dev_name, 0, sizeof(g_dev_name));
        if (!a0 || copy_user_string(t, a0, (u8*)g_dev_name,
                                    sizeof(g_dev_name)) < 0) {
            tf->rax = (u64)-1; break;
        }
        n = dev_info_text(g_dev_name, g_dev_xfer, cap);
        if (a1 && n && copy_to_user(t, a1, g_dev_xfer, n)) {
            tf->rax = (u64)-1; break;
        }
        tf->rax = n;
        break;
    }
    case SYS_DEV_EVENT: {
        if (a0 == 0) {
            /* 读事件日志：a1 = 用户缓冲，a2 = 容量 */
            u32 cap = (a2 && a2 < sizeof(g_dev_xfer)) ? (u32)a2
                                                      : (u32)sizeof(g_dev_xfer);
            u32 n = dev_events_text(g_dev_xfer, cap);
            if (a1 && n && copy_to_user(t, a1, g_dev_xfer, n)) {
                tf->rax = (u64)-1; break;
            }
            tf->rax = n;
        } else {
            /* 上报事件：a1 指向 "kind name"（如 "irq eth0"） */
            char kind[16], name[24];
            u32 i = 0, k = 0;
            memset(g_dev_ev, 0, sizeof(g_dev_ev));
            if (!a1 || copy_user_string(t, a1, (u8*)g_dev_ev,
                                        sizeof(g_dev_ev)) < 0) {
                tf->rax = (u64)-1; break;
            }
            while (g_dev_ev[i] && g_dev_ev[i] != ' ' && k + 1 < sizeof(kind))
                kind[k++] = g_dev_ev[i++];
            kind[k] = 0;
            while (g_dev_ev[i] == ' ') ++i;
            k = 0;
            while (g_dev_ev[i] && k + 1 < sizeof(name))
                name[k++] = g_dev_ev[i++];
            name[k] = 0;
            if (!kind[0] || !name[0]) { tf->rax = (u64)-1; break; }
            dev_event(kind, name);
            tf->rax = 0;
        }
        break;
    }
    case SYS_DEV_REG: {
        /* a0=name a1=class a2=driver a3=1 注册 / 0 注销 */
        memset(g_dev_name, 0, sizeof(g_dev_name));
        memset(g_dev_cls, 0, sizeof(g_dev_cls));
        memset(g_dev_drv, 0, sizeof(g_dev_drv));
        if (!a0 || copy_user_string(t, a0, (u8*)g_dev_name,
                                    sizeof(g_dev_name)) < 0) {
            tf->rax = (u64)-1; break;
        }
        if (a1) (void)copy_user_string(t, a1, (u8*)g_dev_cls, sizeof(g_dev_cls));
        if (a2) (void)copy_user_string(t, a2, (u8*)g_dev_drv, sizeof(g_dev_drv));
        if (!g_dev_cls[0]) strncpy(g_dev_cls, "generic", sizeof(g_dev_cls) - 1);
        if (!g_dev_drv[0]) strncpy(g_dev_drv, "user", sizeof(g_dev_drv) - 1);
        tf->rax = a3 ? (u64)(i64)dev_register(g_dev_name, g_dev_cls,
                                              g_dev_drv, 0xFF, 1, 0, 0)
                     : (u64)(i64)dev_unregister(g_dev_name);
        break;
    }

    /* ---- 设备 IRQ 路由 ---- */
    case SYS_DEV_IRQ: {
        char nm[20];
        u8 line = (u8)a0, ep = (u8)a1;
        memset(nm, 0, sizeof(nm));
        if (a2) (void)copy_user_string(t, a2, (u8*)nm, sizeof(nm));
        if (!nm[0]) strncpy(nm, "generic", sizeof(nm) - 1);
        tf->rax = a3 ? (u64)(i64)dev_irq_bind(line, ep, nm, t ? t->tid : 0)
                     : (u64)(i64)dev_irq_unbind(line);
        break;
    }
    case SYS_DEV_IRQLIST: {
        u32 cap = (a1 && a1 < sizeof(g_dev_xfer)) ? (u32)a1 : (u32)sizeof(g_dev_xfer);
        u32 n = dev_irq_text(g_dev_xfer, cap);
        if (a0 && n && copy_to_user(t, a0, g_dev_xfer, n)) {
            tf->rax = (u64)-1; break;
        }
        tf->rax = n;
        break;
    }

    case SYS_PCI_LIST: {
        u32 cap = (a1 && a1 < sizeof(g_dev_xfer)) ? (u32)a1
                                                  : (u32)sizeof(g_dev_xfer);
        u32 next = 0;
        u32 n = dev_pci_text(g_dev_xfer, cap, (u32)a2, &next);
        (void)next;                 /* 下一页索引写在文本的 NEXT= 行里 */
        if (a0 && n && copy_to_user(t, a0, g_dev_xfer, n)) {
            tf->rax = (u64)-1; break;
        }
        tf->rax = n;
        break;
    }

    case SYS_NOTICE_PUSH: {
        /* 服务上报通知：a0=文本 a1=长度，用静态缓冲避免栈溢出。
           a0=0 是控制操作：a1=0 清空、a1=1 返回当前条数。 */
        u32 cap = (u32)a1;
        if (!a0) {
            if (!a1) notice_clear();
            tf->rax = notice_count();
            break;
        }
        if (!cap) { tf->rax = -1; break; }
        if (cap > sizeof(g_notice_xfer)) cap = sizeof(g_notice_xfer);
        memset(g_notice_xfer, 0, sizeof(g_notice_xfer));
        if (copy_user_string(t, a0, (u8*)g_notice_xfer, cap) < 0) {
            tf->rax = (u64)-1; break;
        }
        tf->rax = (u64)notice_push(g_notice_xfer, (u32)strlen(g_notice_xfer));
        break;
    }
    case SYS_NOTICE_LIST: {
        u32 cap = (a1 && a1 < sizeof(g_notice_xfer)) ? (u32)a1
                                                     : (u32)sizeof(g_notice_xfer);
        u32 n = notice_read(g_notice_xfer, cap);
        if (a0 && n && copy_to_user(t, a0, g_notice_xfer, n)) {
            tf->rax = (u64)-1; break;
        }
        tf->rax = n;
        break;
    }

    /* 标准输入/输出重定向：句柄是 VFS 打开文件时给的 fd */
    case SYS_SETOUT:
        t->out_fd = (u32)a0;
        tf->rax = (u64)t->out_fd;
        break;
    case SYS_SETIN:
        t->in_fd = (u32)a0;
        tf->rax = (u64)t->in_fd;
        break;

    /* 电源管理 */
    case SYS_SHUTDOWN:
    case SYS_REBOOT: {
        int reboot = (num == SYS_REBOOT);
        kprintf(reboot ? "Rebooting...\n" : "Shutting down...\n");
        if (reboot) {
            /* 键盘控制器的复位脉冲（所有 PC 都认） */
            u8 st;
            int guard = 0;
            do { st = (u8)port_in(0x64); } while ((st & 0x02) && guard++ < 1000);
            port_out(0x64, 0xFE);
        } else {
            /* ACPI PM1a_CNT = S5（QEMU 的 PIIX4 在 0x604） */
            port_out(0x604, 0x00);
            port_out(0x605, 0x20);
        }
        for (;;) __asm__ volatile("hlt");
        break;
    }

    /* 会话身份：记录在调用者的线程结构里，子进程 spawn 时继承，
       logout 时置 0 即可恢复管理员。 */
    case SYS_USER_LOGIN:
        t->sess_uid = (u32)a0;
        tf->rax = (u64)t->sess_uid;
        break;

    default:
        tf->rax = (u64)-1;
        break;
    }
}
