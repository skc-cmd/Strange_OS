/*
 * irq.c - GDT / IDT / TSS、8259 PIC、PIT 与中断到 IPC 的转发
 *
 * 微内核不做设备驱动：IRQ1 到达后内核只把扫描码、IRQ12 到达后只把
 * PS/2 三字节包打包成 IPC 消息投递到 EP_CONSOLE，真正解释键盘与
 * 鼠标、绘制光标的是用户态 console 服务。
 */
#include "kernel.h"

/* ---------------- MSR ---------------- */
#define MSR_EFER    0xC0000080
#define MSR_STAR    0xC0000081
#define MSR_LSTAR   0xC0000082
#define MSR_FMASK   0xC0000084

struct idt_entry {
    u16 off_lo;
    u16 sel;
    u8  ist;
    u8  type;
    u16 off_mid;
    u32 off_hi;
    u32 reserved;
} __attribute__((packed));

struct pseudo_desc {
    u16 limit;
    u64 base;
} __attribute__((packed));

static struct idt_entry g_idt[256] __attribute__((aligned(16)));
static u8 g_keybuf[32];
static u32 g_key_head, g_key_tail;

/* IRQ12 的 PS/2 包解析状态与 IPC 消息都放在 .bss：
   内核中断栈只有 4 KiB，而 struct ipc_msg 是 576 字节。 */
static u8  s_mpkt[4];
static u32 s_mphase;
static u32 s_mplen = 3;              /* 3=普通鼠标, 4=带滚轮(IntelliMouse) */
static struct ipc_msg s_mouse_msg;

/* 网卡 IRQ：由 NETD 通过 SYS_IRQ_BIND 声明，内核只负责开 PIC 并转发通知。
   某些固件下 e1000 的 INTx 会持续拉高（驱动没清干净 / 中断共享），
   若每次 IRQ 都投递一条消息，32 槽 IPC 队列会被瞬间灌满，其它服务饿死。
   因此做速率限制：同一 PIT tick 内最多转发一次，且连续触发时自动
   屏蔽该 IRQ 线，把收包交给 100 ms 的 MSG_NET_TICK 轮询兜底。 */
static u8   s_net_irq = 0;           /* 0 = 尚未绑定 */
static struct ipc_msg s_net_msg;
static u32  s_net_last_tick;
static u32  s_net_count;
static u32  s_net_idle_ticks;

u8 irq_net_line(void) { return s_net_irq; }

/* PIC 掩码的通用助手：设备框架登记 IRQ 路由时也要开/关同一组寄存器 */
void irq_unmask_line(u8 line)
{
    u8 mask;
    if (line > 15) return;
    if (line < 8) {
        mask = port_in(0x21);
        port_out(0x21, (u8)(mask & ~(u8)(1u << line)));
    } else {
        mask = port_in(0xA1);
        port_out(0xA1, (u8)(mask & ~(u8)(1u << (line - 8))));
        /* 从片 IRQ 要送到 CPU，主片 IRQ2 必须开着 */
        port_out(0x21, (u8)(port_in(0x21) & ~0x04u));
    }
}

void irq_mask_line(u8 line)
{
    u8 mask;
    if (line > 15) return;
    if (line < 8) {
        mask = port_in(0x21);
        port_out(0x21, (u8)(mask | (u8)(1u << line)));
    } else {
        mask = port_in(0xA1);
        port_out(0xA1, (u8)(mask | (u8)(1u << (line - 8))));
    }
}

void irq_bind_net(u8 line)
{
    if (line < 8 || line > 15) return;
    s_net_irq = line;
    s_net_last_tick = 0;
    s_net_count = 0;
    irq_unmask_line(line);
}

void irq_net(void)
{
    /* 同一个 100 Hz tick 内只转发一次，避免队列被瞬间灌满 */
    if (s_net_last_tick == g_cpu_ticks) return;
    s_net_last_tick = g_cpu_ticks;
    ++s_net_count;
    /* 连续 64 个 tick 都有中断且驱动没有把它清掉 -> 判为风暴，屏蔽该线。
       计数按「空闲 tick 后归零」重置，正常长跑不会被误伤；
       屏蔽后仍由 MSG_NET_TICK 每 100 ms 轮询收包。 */
    if (s_net_count > 64) {
        u8 mask;
        if (s_net_irq < 8) {
            mask = port_in(0x21);
            port_out(0x21, (u8)(mask | (u8)(1u << s_net_irq)));
        } else {
            mask = port_in(0xA1);
            port_out(0xA1, (u8)(mask | (u8)(1u << (s_net_irq - 8))));
        }
        return;
    }
    /* 合并：netd 还没取走上一条 IRQ 通知就跳过，风暴期间队列里
       至多只有一条 MSG_IRQ_NET，不会把全局队列挤满。 */
    if (ipc_queued(EP_NET, MSG_IRQ_NET)) return;
    memset(&s_net_msg, 0, sizeof(s_net_msg));
    s_net_msg.from = EP_KERNEL;
    s_net_msg.code = MSG_IRQ_NET;
    s_net_msg.len = 1;
    s_net_msg.data[0] = s_net_irq;
    dev_irq_count(s_net_irq);       /* 设备表：只在真正转发时记账 */
    ipc_deliver(EP_NET, &s_net_msg);
}

/* PIT 每个 tick 调用：中断停了一段时间就把风暴计数清零 */
void irq_net_tick(void)
{
    if (s_net_last_tick && g_cpu_ticks - s_net_last_tick > 5)
        s_net_count = 0;
    (void)s_net_idle_ticks;
}

static void set_gate(u32 vec, u64 addr, u8 type)
{
    struct idt_entry* e = &g_idt[vec];
    e->off_lo   = (u16)(addr & 0xFFFF);
    e->sel      = GDT_KCODE;
    e->ist      = 0;
    e->type     = type;
    e->off_mid  = (u16)((addr >> 16) & 0xFFFF);
    e->off_hi   = (u32)(addr >> 32);
    e->reserved = 0;
}

static void init_gdt_idt(void)
{
    struct pseudo_desc gdtr, idtr;
    u64 base = (u64)g_tss;
    u64 limit = 103;                 /* 64 位 TSS 最小长度 */

    /* GDT[5] / GDT[6] = 16 字节的 64 位 TSS 描述符 */
    g_gdt[5] = (limit & 0xFFFF)
             | ((base & 0xFFFF) << 16)
             | (((base >> 16) & 0xFF) << 32)
             | (0x89ULL << 40)          /* P=1, type=9 (available TSS) */
             | (((base >> 24) & 0xFF) << 56);
    g_gdt[6] = (u32)(base >> 32);

    memset(g_idt, 0, sizeof(g_idt));
    for (u32 i = 0; i < 256; ++i)
        set_gate(i, (u64)isr_default, 0x8E);          /* interrupt gate, DPL0 */
    for (u32 i = 0; i < 48; ++i)
        set_gate(i, (u64)isr_stub_base + (u64)i * 16, 0x8E);
    set_gate(0x80, (u64)isr_syscall, 0xEE);           /* DPL=3: ring3 可用 */

    gdtr.limit = 8 * 8 - 1;      /* 含 GDT[7] = 32 位兼容模式代码段 */
    gdtr.base  = (u64)g_gdt;
    gdt_load(&gdtr);                                   /* 同时刷新 CS=0x08 */

    __asm__ volatile(
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        : : : "rax", "memory");

    tss_load(GDT_TSS);

    idtr.limit = 256 * 16 - 1;
    idtr.base  = (u64)g_idt;
    idt_load(&idtr);

    /* ---- syscall 指令（ELF 程序用的 Linux ABI 入口） ----
     * int 0x80 走 IDT 门，硬件自动切栈压帧；
     * syscall 不切栈，所以入口地址和"进入内核先关中断"都得自己配。
     * STAR[47:32] = 内核 CS(0x08)，硬件会把 SS 设成 0x10。 */
    wrmsr(MSR_STAR,  (u64)GDT_KCODE << 32);
    wrmsr(MSR_LSTAR, (u64)(u64)syscall_entry);
    wrmsr(MSR_FMASK, 0x200);                        /* 清 IF，进入即关中断 */
    wrmsr(MSR_EFER,  rdmsr(MSR_EFER) | 1);          /* EFER.SCE = 1 */
}

static void init_pic(void)
{
    /* ICW1..ICW4：主片 IRQ0-7 -> 0x20..0x27，从片 IRQ8-15 -> 0x28..0x2F */
    port_out(0x20, 0x11);
    port_out(0xA0, 0x11);
    port_out(0x21, 0x20);
    port_out(0xA1, 0x28);
    port_out(0x21, 0x04);
    port_out(0xA1, 0x02);
    port_out(0x21, 0x01);
    port_out(0xA1, 0x01);
    /* 主片开放 IRQ0(定时器)、IRQ1(键盘)、IRQ2(级联从片)；
       从片开放 IRQ12(PS/2 鼠标)。IRQ2 不开的话从片中断根本送不到 CPU。 */
    port_out(0x21, 0xF8);
    port_out(0xA1, 0xEF);
}

/* ---------------- PS/2 AUX 鼠标初始化 ----------------
   内核这里只做「让设备开始上报数据」的最低限度配置：
   使能辅助端口、打开控制器配置字节的 IRQ12、解除鼠标时钟禁止、
   恢复默认参数并开启数据流。所有语义解释都在用户态 console。 */
static int i8042_wait_out(void)
{
    int i;
    for (i = 0; i < 200000; ++i)
        if (!(port_in(0x64) & 0x02)) return 1;   /* 输入缓冲空 */
    return 0;
}

static int i8042_wait_in(void)
{
    int i;
    for (i = 0; i < 200000; ++i)
        if (port_in(0x64) & 0x01) return 1;      /* 输出缓冲有数据 */
    return 0;
}

static void mouse_write(u8 b)
{
    i8042_wait_out();
    port_out(0x64, 0xD4);        /* 下一个 0x60 写入发给辅助设备 */
    i8042_wait_out();
    port_out(0x60, b);
}

static void mouse_ack(void)
{
    int i;
    for (i = 0; i < 8; ++i) {
        if (!i8042_wait_in()) return;
        if (port_in(0x60) == 0xFA) return;       /* ACK */
    }
}

static void init_mouse(void)
{
    u8 cfg;
    int i;

    /* 先丢弃端口里可能残留的键盘/鼠标字节 */
    for (i = 0; i < 32 && (port_in(0x64) & 0x01); ++i)
        (void)port_in(0x60);

    i8042_wait_out();
    port_out(0x64, 0xA8);                        /* 使能 AUX 端口 */
    i8042_wait_out();
    port_out(0x64, 0x20);                        /* 读控制器配置字节 */
    if (!i8042_wait_in()) return;
    cfg = port_in(0x60);
    cfg = (u8)((cfg | 0x02) & ~0x20u);           /* bit1=IRQ12, bit5=鼠标时钟 */
    i8042_wait_out();
    port_out(0x64, 0x60);
    i8042_wait_out();
    port_out(0x60, cfg);

    mouse_write(0xF6); mouse_ack();               /* 恢复默认值 */
    mouse_write(0xE8); mouse_ack();               /* 分辨率 1 count/mm */
    mouse_write(0x00); mouse_ack();
    mouse_write(0xF3); mouse_ack();               /* 采样率 100/s */
    mouse_write(100);  mouse_ack();

    /* 探测 / 启用 IntelliMouse 滚轮：采样率魔数 200,100,80 让鼠标
       切到 4 字节包（第 4 字节为 Z 轴滚轮增量）。QEMU 的 PS/2 鼠标
       支持；不支持时读 ID 得不到 3，回退到 3 字节包。 */
    mouse_write(0xF3); mouse_ack(); mouse_write(200); mouse_ack();
    mouse_write(0xF3); mouse_ack(); mouse_write(100); mouse_ack();
    mouse_write(0xF3); mouse_ack(); mouse_write(80);  mouse_ack();
    mouse_write(0xF2);                            /* Read Device ID */
    /* 不要先 mouse_ack() 吞掉 ID：0xF2 的应答顺序是 ACK(0xFA) 再 ID。
       直接连读几个字节，找到 0x03 即确认 IntelliMouse（4 字节包）。 */
    {
        int k;
        s_mplen = 4;                              /* 魔数序列后默认按滚轮模式 */
        for (k = 0; k < 4; ++k) {
            if (!i8042_wait_in()) break;
            {
                u8 r = port_in(0x60);
                if (r == 0x00) { s_mplen = 3; break; }  /* 老式鼠标 ID=0 */
            }
        }
    }

    mouse_write(0xF4); mouse_ack();               /* 允许上报数据包 */
    s_mphase = 0;
}

static void init_pit(void)
{
    u32 div = 1193182u / 100u;      /* 100 Hz */
    port_out(0x43, 0x36);
    port_out(0x40, (u8)(div & 0xFF));
    port_out(0x40, (u8)((div >> 8) & 0xFF));
}

void irq_init(void)
{
    g_key_head = g_key_tail = 0;
    s_mphase = 0;
    init_gdt_idt();
    init_pic();
    init_pit();
    init_mouse();
    /* 不 sti：内核态始终关中断，首次 iretq 进 ring3 时由 RFLAGS.IF 打开 */
}

void irq_eoi(u8 irq)
{
    port_out(0x20, 0x20);
    if (irq >= 8) port_out(0xA0, 0x20);
}

void irq_keyboard(void)
{
    struct ipc_msg m;
    u8 sc = port_in(0x60);

    memset(&m, 0, sizeof(m));
    m.from = EP_KERNEL;
    m.code = MSG_IRQ_KEYBOARD;
    m.data[0] = sc;
    m.len  = 1;

    /* 首选：作为普通消息投递给 console 服务的单一 RECV 循环 */
    ipc_deliver(EP_CONSOLE, &m);

    /* 若驱动改用 SYS_IRQ_WAIT 阻塞等中断，也直接唤醒它，
       保证两种驱动写法都能收到 IRQ 通知（不会留下死路径） */
    if (g_endpoint_owner[EP_CONSOLE]) {
        struct thread* c = proc_find(g_endpoint_owner[EP_CONSOLE]);
        if (c && c->state == PROC_STATE_BLOCKED && c->wait_irq)
            wake_with_msg(c, &m);
    }

    /* 同时保留一份扫描码，供选择 SYS_IRQ_WAIT 的驱动读取 */
    {
        u32 nx = (g_key_tail + 1) % 32;
        if (nx != g_key_head) {
            g_keybuf[g_key_tail] = sc;
            g_key_tail = nx;
        }
    }
}

int irq_take_key(u8* out)
{
    if (g_key_head == g_key_tail) return 0;
    *out = g_keybuf[g_key_head];
    g_key_head = (g_key_head + 1) % 32;
    return 1;
}

void irq_mouse(void)
{
    u8 b = port_in(0x60);
    i32 sdy;

    /* 首字节 bit3 恒为 1，用它做包对齐；bit6/7 表示 X/Y 溢出，丢弃整包。
       4 字节包（滚轮）的第 4 字节 bit3 也恒为 1，不能用它对齐。 */
    if (s_mphase == 0 && !(b & 0x08)) return;
    s_mpkt[s_mphase++] = b;
    if (s_mphase < s_mplen) return;
    s_mphase = 0;
    if (s_mpkt[0] & 0xC0) return;

    /* PS/2 的 Y 轴向上为正，屏幕坐标向下为正，这里统一成屏幕方向 */
    sdy = -(i32)(i8)s_mpkt[2];
    if (sdy < -127) sdy = -127;
    if (sdy >  127) sdy =  127;

    memset(&s_mouse_msg, 0, sizeof(s_mouse_msg));
    s_mouse_msg.from = EP_KERNEL;
    s_mouse_msg.code = MSG_IRQ_MOUSE;
    s_mouse_msg.data[0] = (u8)(s_mpkt[0] & 0x07);   /* bit0左 bit1右 bit2中 */
    s_mouse_msg.data[1] = s_mpkt[1];                 /* dx 补码 */
    s_mouse_msg.data[2] = (u8)(i8)sdy;               /* dy 补码 */
    /* 滚轮方向统一：向上=正。QEMU 上报 wheel-up 为负，这里取反，
       让 console 的 view_scroll(dz>0=上滚看历史) 与之一致。 */
    s_mouse_msg.data[3] = (s_mplen == 4) ? (u8)(-(i8)s_mpkt[3]) : 0;
    s_mouse_msg.len = 4;
    ipc_deliver(EP_CONSOLE, &s_mouse_msg);
}
