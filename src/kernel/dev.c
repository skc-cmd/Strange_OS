/*
 * dev.c -> 内核设备框架
 *
 * 目标：给"驱动"一个统一的登记处，让 shell / 兼容层 / 将来的热插拔
 * 代码都能用同一张表查询系统里有什么设备、归谁管、占哪条 IRQ。
 *
 * 设计取舍：
 *   - 设备表是内核里的静态数组（不是进程），因为驱动分散在
 *     console / vfs / netd 多个用户态服务里，没有单独的"设备管理器"进程；
 *     内核本来就是 IPC 与 IRQ 的枢纽，放这里最自然。
 *   - 注册/注销/事件上报都通过系统调用，用户态驱动不需要映射内核内存。
 *   - 事件日志是环形文本缓冲（带序号），devlist /events 能读到最近
 *     若干条 attach/detach/irq 事件，这就是热插拔的可观察入口。
 *   - 只读查询走 copy_to_user，内核绝不直接解引用用户指针。
 *   - 内核栈只有 4 KiB，所有中转缓冲放静态区。
 */
#include "kernel.h"

#define DEV_MAX        24
#define DEV_EVENT_MAX  20
#define DEV_TEXT_CAP   480       /* 不超过 IPC_DATA_MAX(512)，留 NUL 与余量 */

struct device {
    char name[20];
    char cls[12];               /* tty / input / timer / storage / net / display */
    char driver[20];            /* 拥有这个设备的服务名 */
    u8   state;                 /* 0 = offline, 1 = online */
    u8   hotplug;               /* 1 = 支持热插拔 */
    u8   irq;                   /* 0xFF = 无 IRQ */
    u8   unit;
    u64  io_base;
    u64  mmio_base;
    u32  flags;
};

static struct device g_devs[DEV_MAX];
static int  g_dev_n;
static char g_events[DEV_EVENT_MAX][80];
static u32  g_ev_seq[DEV_EVENT_MAX];
static int  g_ev_head;          /* 下一条要写的位置 */
static int  g_ev_n;
static u32  g_ev_next;

/* ---------------- 极简格式化（内核里没有 snprintf） ---------------- */
static char* d_str(char* p, char* end, const char* s)
{
    while (*s && p + 1 < end) *p++ = *s++;
    return p;
}

static char* d_dec(char* p, char* end, u64 v)
{
    char tmp[24];
    int n = 0;
    if (!v) { if (p + 1 < end) *p++ = '0'; return p; }
    while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && p + 1 < end) *p++ = tmp[--n];
    return p;
}

static char* d_hex(char* p, char* end, u64 v)
{
    static const char* hx = "0123456789abcdef";
    char tmp[20];
    int n = 0;
    if (!v) { if (p + 1 < end) *p++ = '0'; return p; }
    while (v) { tmp[n++] = hx[v & 0xF]; v >>= 4; }
    while (n > 0 && p + 1 < end) *p++ = tmp[--n];
    return p;
}

/* 固定宽度十六进制，用于 PCI vendor/device/BAR 对齐输出 */
static char* d_hexn(char* p, char* end, u64 v, int digits)
{
    static const char* hx = "0123456789abcdef";
    int i;
    for (i = digits - 1; i >= 0; --i) {
        if (p + 1 >= end) break;
        *p++ = hx[(v >> (i * 4)) & 0xFu];
    }
    return p;
}

static void d_finish(char* p) { *p = 0; }

/* ---------------- 事件日志 ---------------- */
void dev_event(const char* kind, const char* name)
{
    char* p = g_events[g_ev_head];
    char* end = p + sizeof(g_events[0]) - 1;
    char* q = p;

    q = d_dec(q, end, g_ev_next);
    q = d_str(q, end, " ");
    q = d_str(q, end, kind);
    q = d_str(q, end, " ");
    q = d_str(q, end, name);
    d_finish(q);
    g_ev_seq[g_ev_head] = g_ev_next++;
    g_ev_head = (g_ev_head + 1) % DEV_EVENT_MAX;
    if (g_ev_n < DEV_EVENT_MAX) ++g_ev_n;
}

u32 dev_events_text(char* dst, u32 cap)
{
    char* p = dst;
    char* end = dst + cap - 1;
    int k;

    if (!dst || !cap) return 0;
    p = d_str(p, end, "device events (newest last)\n");
    for (k = 0; k < g_ev_n; ++k) {
        int i = (g_ev_head - g_ev_n + k + DEV_EVENT_MAX * 2) % DEV_EVENT_MAX;
        p = d_str(p, end, g_events[i]);
        if (p + 1 < end) *p++ = '\n';
        if (p >= end - 2) break;
    }
    d_finish(p);
    return (u32)(p - dst);
}

/* ---------------- 设备表 ---------------- */
static struct device* dev_find(const char* name)
{
    int i;
    for (i = 0; i < g_dev_n; ++i)
        if (strcmp(g_devs[i].name, name) == 0) return &g_devs[i];
    return (struct device*)0;
}

int dev_register(const char* name, const char* cls, const char* driver,
                 u8 irq, u8 hotplug, u64 io_base, u64 mmio_base)
{
    struct device* d;
    int i;

    if (!name || !name[0]) return -1;
    d = dev_find(name);
    if (d) {
        /* 重复注册 = 重新上线（驱动重启） */
        d->state = 1;
        d->hotplug = hotplug;
        dev_event("online", name);
        return 0;
    }
    if (g_dev_n >= DEV_MAX) return -1;
    d = &g_devs[g_dev_n++];
    memset(d, 0, sizeof(*d));
    for (i = 0; name[i] && i + 1 < (int)sizeof(d->name); ++i) d->name[i] = name[i];
    for (i = 0; cls && cls[i] && i + 1 < (int)sizeof(d->cls); ++i) d->cls[i] = cls[i];
    for (i = 0; driver && driver[i] && i + 1 < (int)sizeof(d->driver); ++i)
        d->driver[i] = driver[i];
    d->state = 1;
    d->hotplug = hotplug;
    d->irq = irq;
    d->io_base = io_base;
    d->mmio_base = mmio_base;
    dev_event("attach", name);
    return 0;
}

int dev_unregister(const char* name)
{
    struct device* d = dev_find(name);
    if (!d) return -1;
    d->state = 0;
    dev_event("detach", name);
    return 0;
}

/* 紧凑清单：name|class|driver|state|irq，每行一条。
 * 一屏 IPC 装不下时写 "NEXT=<索引>"，调用方带着 start 再来一页。 */
u32 dev_list_text(char* dst, u32 cap, u32 start, u32* next_out)
{
    char* p = dst;
    char* end = dst + cap - 1;
    int i;

    *next_out = 0;
    if (!dst || !cap) return 0;
    if (start == 0) {
        p = d_str(p, end, "name             class      driver          state   irq\n");
        p = d_str(p, end, "--------------------------------------------------------\n");
    }
    for (i = (int)start; i < g_dev_n; ++i) {
        struct device* d = &g_devs[i];
        int n;
        /* 预留本行 + NEXT 标记的空间，避免半行截断 */
        if (p > end - 80) { *next_out = (u32)i; break; }
        n = (int)strlen(d->name);
        p = d_str(p, end, d->name);
        while (n++ < 17 && p + 1 < end) *p++ = ' ';
        n = (int)strlen(d->cls);
        p = d_str(p, end, d->cls);
        while (n++ < 11 && p + 1 < end) *p++ = ' ';
        n = (int)strlen(d->driver);
        p = d_str(p, end, d->driver);
        while (n++ < 16 && p + 1 < end) *p++ = ' ';
        p = d_str(p, end, d->state ? "online " : "offline");
        if (d->irq == 0xFF) p = d_str(p, end, "-");
        else p = d_dec(p, end, d->irq);
        if (p + 1 < end) *p++ = '\n';
    }
    if (*next_out) {
        p = d_str(p, end, "NEXT=");
        p = d_dec(p, end, *next_out);
        if (p + 1 < end) *p++ = '\n';
    }
    d_finish(p);
    return (u32)(p - dst);
}

u32 dev_info_text(const char* name, char* dst, u32 cap)
{
    struct device* d = dev_find(name);
    char* p = dst;
    char* end = dst + cap - 1;

    if (!dst || !cap) return 0;
    if (!d) {
        p = d_str(p, end, "no such device: ");
        p = d_str(p, end, name ? name : "(null)");
        d_finish(p);
        return (u32)(p - dst);
    }
    p = d_str(p, end, "name        : "); p = d_str(p, end, d->name);
    if (p + 1 < end) *p++ = '\n';
    p = d_str(p, end, "class       : "); p = d_str(p, end, d->cls);
    if (p + 1 < end) *p++ = '\n';
    p = d_str(p, end, "driver      : "); p = d_str(p, end, d->driver);
    if (p + 1 < end) *p++ = '\n';
    p = d_str(p, end, "state       : ");
    p = d_str(p, end, d->state ? "online" : "offline");
    if (p + 1 < end) *p++ = '\n';
    p = d_str(p, end, "hotplug     : ");
    p = d_str(p, end, d->hotplug ? "yes" : "no");
    if (p + 1 < end) *p++ = '\n';
    p = d_str(p, end, "irq         : ");
    if (d->irq == 0xFF) p = d_str(p, end, "none");
    else p = d_dec(p, end, d->irq);
    if (p + 1 < end) *p++ = '\n';
    p = d_str(p, end, "io_base     : 0x"); p = d_hex(p, end, d->io_base);
    if (p + 1 < end) *p++ = '\n';
    p = d_str(p, end, "mmio_base   : 0x"); p = d_hex(p, end, d->mmio_base);
    if (p + 1 < end) *p++ = '\n';
    d_finish(p);
    return (u32)(p - dst);
}

int dev_count(void) { return g_dev_n; }

/* ---------------- IRQ 路由 ----------------
 * 设备表不只是清单：驱动用 SYS_DEV_IRQ 把一条 PIC IRQ 线认领到自己的
 * endpoint，内核在中断总分发里按线转发 MSG_IRQ_DEVICE，并做风暴抑制。
 * 键盘/鼠标/网卡走各自固定的内核 handler，只通过 dev_irq_count() 记账；
 * 其余 IRQ 线由 dev_irq_notify() 真正转发给认领它的用户态驱动。
 */
struct irq_route {
    u8   line;
    u8   ep;
    u8   enabled;
    u8   reserved;
    char dev[20];
    u32  owner;
    u32  hits;
    u32  last_tick;
    u32  burst;
};
static struct irq_route g_irq_routes[16];
/* 中断上下文用静态消息，不能放在 4 KiB 内核中断栈上 */
static struct ipc_msg s_irq_msg;

static struct irq_route* irq_route_find(u8 line)
{
    int i;
    for (i = 0; i < 16; ++i)
        if (g_irq_routes[i].enabled && g_irq_routes[i].line == line)
            return &g_irq_routes[i];
    return (struct irq_route*)0;
}

int dev_irq_bind(u8 line, u8 ep, const char* dev, u32 owner)
{
    struct irq_route* r;
    int i, free_slot = -1;
    if (line > 15 || ep >= EP_MAX) return -1;
    r = irq_route_find(line);
    if (!r) {
        for (i = 0; i < 16; ++i)
            if (!g_irq_routes[i].enabled) { free_slot = i; break; }
        if (free_slot < 0) return -1;
        r = &g_irq_routes[free_slot];
        memset(r, 0, sizeof(*r));
        r->line = line;
    }
    r->ep = ep;
    r->owner = owner;
    r->enabled = 1;
    r->hits = 0;
    r->last_tick = 0;
    r->burst = 0;
    for (i = 0; dev && dev[i] && i + 1 < (int)sizeof(r->dev); ++i)
        r->dev[i] = dev[i];
    r->dev[i] = 0;
    irq_unmask_line(line);
    dev_event("irq-bind", r->dev);
    return 0;
}

int dev_irq_unbind(u8 line)
{
    struct irq_route* r = irq_route_find(line);
    if (!r) return -1;
    dev_event("irq-unbind", r->dev);
    r->enabled = 0;
    irq_mask_line(line);
    return 0;
}

/* 固定 handler 的 IRQ：只累计次数 */
void dev_irq_count(u8 line)
{
    struct irq_route* r = irq_route_find(line);
    if (r) ++r->hits;
}

/* 通用 IRQ：按路由转发到认领它的驱动服务 */
void dev_irq_notify(u8 line)
{
    struct irq_route* r = irq_route_find(line);
    u32 now = (u32)g_cpu_ticks;
    u32 i;
    if (!r) return;
    ++r->hits;
    /* 同一 tick 只算一次突发；连续太多 tick 都触发就屏蔽，防止队列灌满 */
    if (r->last_tick == now) ++r->burst;
    else {
        if (now - r->last_tick > 5) r->burst = 0;
        r->last_tick = now;
    }
    if (r->burst > 64) {
        irq_mask_line(line);
        dev_event("irq-storm", r->dev);
        return;
    }
    if (r->hits == 1 || (r->hits % 64) == 0) dev_event("irq", r->dev);

    memset(&s_irq_msg, 0, sizeof(s_irq_msg));
    s_irq_msg.from = EP_KERNEL;
    s_irq_msg.code = MSG_IRQ_DEVICE;
    s_irq_msg.data[0] = line;
    for (i = 0; r->dev[i] && i + 2 < IPC_DATA_MAX; ++i)
        s_irq_msg.data[1 + i] = (u8)r->dev[i];
    s_irq_msg.data[1 + i] = 0;
    s_irq_msg.len = i + 2;
    ipc_deliver(r->ep, &s_irq_msg);
}

u32 dev_irq_text(char* dst, u32 cap)
{
    char* p = dst;
    char* end = dst + cap - 1;
    int i;
    if (!dst || !cap) return 0;
    p = d_str(p, end, "irq  device           endpoint  owner  hits   state\n");
    p = d_str(p, end, "--------------------------------------------------\n");
    for (i = 0; i < 16; ++i) {
        struct irq_route* r = &g_irq_routes[i];
        int n;
        if (!r->enabled) continue;
        p = d_dec(p, end, r->line);
        p = d_str(p, end, "    ");
        n = (int)strlen(r->dev);
        p = d_str(p, end, r->dev);
        while (n++ < 18 && p + 1 < end) *p++ = ' ';
        p = d_dec(p, end, r->ep);
        p = d_str(p, end, "         ");
        p = d_dec(p, end, r->owner);
        p = d_str(p, end, "       ");
        p = d_dec(p, end, r->hits);
        p = d_str(p, end, "    ");
        p = d_str(p, end, r->burst > 64 ? "masked" : "active");
        if (p + 1 < end) *p++ = '\n';
        if (p > end - 60) break;
    }
    d_finish(p);
    return (u32)(p - dst);
}

/* ---------------- 内置设备 ---------------- */
/* ---------------- PCI 总线扫描（内核侧，只读配置空间） ---------------- */
#define PCI_MAX_DEV       32
#define PCI_CFG_ADDR_PORT 0x0CF8u
#define PCI_CFG_DATA_PORT 0x0CFCu

struct pci_dev {
    u8  bus, slot, fn;
    u16 vendor, device;
    u8  cls, sub, progif;
    u8  irq;
    u32 bar0;
};

static struct pci_dev g_pci[PCI_MAX_DEV];
static int g_pci_n;

static u32 pci_cfg_read(u8 bus, u8 slot, u8 fn, u8 off)
{
    u32 addr = 0x80000000u | ((u32)bus << 16) | ((u32)slot << 11)
             | ((u32)fn << 8) | ((u32)(off & 0xFCu));
    port_out32(PCI_CFG_ADDR_PORT, addr);
    return port_in32(PCI_CFG_DATA_PORT);
}

static const char* pci_cls_name(u8 c)
{
    switch (c) {
    case 0x00: return "legacy";
    case 0x01: return "storage";
    case 0x02: return "net";
    case 0x03: return "display";
    case 0x04: return "media";
    case 0x05: return "memory";
    case 0x06: return "bridge";
    case 0x0C: return "serial";
    default:   return "other";
    }
}

void dev_pci_scan(void)
{
    u32 bus, slot, fn;
    g_pci_n = 0;
    for (bus = 0; bus < 4u; ++bus) {
        for (slot = 0; slot < 32u; ++slot) {
            u32 id0 = pci_cfg_read((u8)bus, (u8)slot, 0, 0);
            u32 hdr, maxfn;
            u16 v0 = (u16)(id0 & 0xFFFFu);
            if (!v0 || v0 == 0xFFFFu) continue;
            hdr = pci_cfg_read((u8)bus, (u8)slot, 0, 0x0C);
            maxfn = (hdr & 0x80u) ? 8u : 1u;
            for (fn = 0; fn < maxfn; ++fn) {
                u32 id = (fn == 0) ? id0
                         : pci_cfg_read((u8)bus, (u8)slot, (u8)fn, 0);
                u32 cc, bar, ir;
                u16 v = (u16)(id & 0xFFFFu);
                struct pci_dev* p;
                if (!v || v == 0xFFFFu) continue;
                if (g_pci_n >= PCI_MAX_DEV) return;
                p = &g_pci[g_pci_n++];
                p->bus = (u8)bus; p->slot = (u8)slot; p->fn = (u8)fn;
                p->vendor = v; p->device = (u16)(id >> 16);
                cc = pci_cfg_read((u8)bus, (u8)slot, (u8)fn, 0x08);
                p->cls = (u8)(cc >> 24); p->sub = (u8)(cc >> 16);
                p->progif = (u8)(cc >> 8);
                bar = pci_cfg_read((u8)bus, (u8)slot, (u8)fn, 0x10);
                p->bar0 = (bar & 1u) ? (bar & 0xFFFFFFFEu)
                                     : (bar & 0xFFFFFFF0u);
                ir = pci_cfg_read((u8)bus, (u8)slot, (u8)fn, 0x3C);
                p->irq = (u8)ir;
                /* 真实网卡的 IRQ/BAR 回填到 eth0，让设备表反映硬件事实 */
                if (p->cls == 0x02u && p->sub == 0x00u && p->irq >= 3u
                    && p->irq <= 15u) {
                    struct device* eth = dev_find("eth0");
                    if (eth) {
                        eth->irq = p->irq;
                        eth->mmio_base = p->bar0;
                        dev_event("pci-bind", "eth0");
                    }
                }
            }
        }
    }
}

u32 dev_pci_text(char* dst, u32 cap, u32 start, u32* next_out)
{
    char* p;
    char* end;
    u32 i;
    if (!dst || !cap) return 0;
    p = dst;
    end = dst + cap - 1;
    if (next_out) *next_out = 0;
    p = d_str(p, end, "B:D.F   vendor:device  class    irq  bar0\n");
    for (i = start; i < (u32)g_pci_n; ++i) {
        struct pci_dev* d = &g_pci[i];
        const char* cn = pci_cls_name(d->cls);
        int pad;
        p = d_hexn(p, end, d->bus, 2);
        p = d_str(p, end, ":");
        p = d_hexn(p, end, d->slot, 2);
        p = d_str(p, end, ".");
        p = d_hexn(p, end, d->fn, 1);
        p = d_str(p, end, "   ");
        p = d_hexn(p, end, d->vendor, 4);
        p = d_str(p, end, ":");
        p = d_hexn(p, end, d->device, 4);
        p = d_str(p, end, "  ");
        p = d_str(p, end, cn);
        for (pad = (int)strlen(cn); pad < 8; ++pad)
            if (p + 1 < end) *p++ = ' ';
        p = d_str(p, end, "  ");
        if (d->irq >= 3u && d->irq <= 15u) p = d_dec(p, end, d->irq);
        else p = d_str(p, end, "-");
        p = d_str(p, end, "  0x");
        p = d_hexn(p, end, d->bar0, 8);
        p = d_str(p, end, "\n");
        if (p >= end - 64) { ++i; break; }   /* i 变成下一页起点 */
    }
    if (i < (u32)g_pci_n && next_out) {
        p = d_str(p, end, "NEXT=");
        p = d_dec(p, end, i);
        p = d_str(p, end, "\n");
    }
    d_finish(p);
    return (u32)(p - dst);
}

void dev_init(void)
{
    memset(g_devs, 0, sizeof(g_devs));
    g_dev_n = 0;
    g_ev_head = 0;
    g_ev_n = 0;
    g_ev_next = 1;

    /* 下面这些设备本来就由现有服务驱动，登记进表里只是让它们
       变得可查询、可统计；不改动任何实际驱动逻辑。 */
    dev_register("console",   "tty",      "console.elf", 0xFF, 0, 0xB8000, 0);
    dev_register("serial0",   "tty",      "kernel",      4,    0, 0x3F8,   0);
    dev_register("keyboard",  "input",    "console.elf", 1,    1, 0x60,    0);
    dev_register("mouse",     "input",    "console.elf", 12,   1, 0x60,    0);
    dev_register("pit",       "timer",    "kernel",      0,    0, 0x40,    0);
    dev_register("rtc",       "timer",    "kernel",      8,    0, 0x70,    0);
    dev_register("ramdisk-c", "storage",  "vfs.elf",     0xFF, 0, 0,       0);
    dev_register("ramdisk-d", "storage",  "vfs.elf",     0xFF, 0, 0,       0);
    dev_register("eth0",      "net",      "netd.elf",    11,   1, 0,       0);
    dev_register("framebuf",  "display",  "console.elf", 0xFF, 0, 0,
                 g_boot ? g_boot->gop.fb_phys : 0);

    /* 扫描真实 PCI 总线：补齐 eth0 的 IRQ/BAR，结果可用 pci 命令查看 */
    dev_pci_scan();

    /* 键盘/鼠标是内核固定 handler，也登记进 IRQ 路由表，
       让「哪条线归谁、触发了多少次」在服务里可查。 */
    dev_irq_bind(1, EP_CONSOLE, "keyboard", 0);
    dev_irq_bind(12, EP_CONSOLE, "mouse", 0);
}
