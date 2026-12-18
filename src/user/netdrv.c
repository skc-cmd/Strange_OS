/*
 * netdrv.c - Intel e1000 (82540EM, PCI 8086:100E) ring3 驱动
 *
 * QEMU 的默认网卡就是它。驱动通过 SYS_PORT_OUT32/IN32 读写 PCI 配置空间，
 * SYS_MAP_IO 把 MMIO 寄存器映射进本进程 I/O 窗口，SYS_DMA_ALLOC 拿到物理
 * 连续的 160 KiB 给 RX/TX 描述符环与收发缓冲区，SYS_IRQ_BIND 让内核把
 * 该 IRQ 线转发成 MSG_IRQ_NET 通知。
 *
 * 内核完全不认识以太网：它只授权端口、映射页表、开 PIC、投递中断。
 */
#include "net.h"

/* ---------------- e1000 寄存器（MMIO BAR0 偏移） ---------------- */
#define E1000_CTRL      0x0000
#define E1000_STATUS    0x0008
#define E1000_EECD      0x0010
#define E1000_EERD      0x0014
#define E1000_ICR       0x00C0
#define E1000_IMS       0x00D0
#define E1000_IMC       0x00D8
#define E1000_RCTL      0x0100
#define E1000_TCTL      0x0400
#define E1000_RAL       0x5400
#define E1000_RAH       0x5404
#define E1000_MTA_BASE  0x5200
#define E1000_RDBAL     0x2800
#define E1000_RDBAH     0x2804
#define E1000_RDLEN     0x2808
#define E1000_RDH       0x2810
#define E1000_RDT       0x2818
#define E1000_TDBAL     0x3800
#define E1000_TDBAH     0x3804
#define E1000_TDLEN     0x3808
#define E1000_TDH       0x3810
#define E1000_TDT       0x3818

#define CTRL_RST        0x04000000u
#define CTRL_ASDE       0x00000020u
#define CTRL_SLU        0x00000040u
#define RCTL_EN         0x00000002u
#define RCTL_UPE        0x00000008u   /* 单播混杂：接收所有单播帧 */
#define RCTL_MPE        0x00000010u   /* 组播混杂：IPv6 NDP 需要 */
#define RCTL_BAM        0x00008000u
#define RCTL_BSIZE_2048 0x00000000u
#define RCTL_SECRC      0x04000000u
#define TCTL_EN         0x00000002u
#define TCTL_PSP        0x00000008u
#define TCTL_CT         0x000000F0u
#define TCTL_COLD       0x0003F000u
#define IMS_RXT0        0x00000080u
#define IMS_RXDMT0      0x00000010u
#define IMS_TXDW        0x00000001u
#define IMS_LSC         0x00000004u

#define PCI_ADDR_PORT   0x0CF8
#define PCI_DATA_PORT   0x0CFC

static volatile u32* g_mmio;
static u64  g_dma_phys;                 /* 连续物理内存基址 */
static u8*  g_dma;                      /* 映射后的虚拟地址 USER_IO_BASE */
static struct rx_desc* g_rx;            /* DMA 区偏移 0 */
static struct tx_desc* g_tx;            /* DMA 区偏移 4096 */
static u8*  g_rxbuf;                    /* DMA 区偏移 8192  */
static u8*  g_txbuf;                    /* DMA 区偏移 8192 + 32*2048 */
static u32  g_rx_tail;                  /* 软件拥有的下一个 RX 描述符 */
static u32  g_tx_head;
static int  g_ready;

static u32 pci_read(u8 bus, u8 dev, u8 fn, u8 off)
{
    u32 addr = 0x80000000u | ((u32)bus << 16) | ((u32)dev << 11)
             | ((u32)fn << 8) | (off & 0xFCu);
    sys_call2(SYS_PORT_OUT32, PCI_ADDR_PORT, addr);
    return (u32)sys_call1(SYS_PORT_IN32, PCI_DATA_PORT);
}

static void pci_write(u8 bus, u8 dev, u8 fn, u8 off, u32 val)
{
    u32 addr = 0x80000000u | ((u32)bus << 16) | ((u32)dev << 11)
             | ((u32)fn << 8) | (off & 0xFCu);
    sys_call2(SYS_PORT_OUT32, PCI_ADDR_PORT, addr);
    sys_call2(SYS_PORT_OUT32, PCI_DATA_PORT, val);
}

static u32 reg(u32 off)  { return g_mmio[off >> 2]; }
static void setreg(u32 off, u32 v) { g_mmio[off >> 2] = v; }

static void delay_us(u32 n)
{
    volatile u32 i;
    for (i = 0; i < n * 64u; ++i) { __asm__ volatile("pause"); }
}

/* 从 EEPROM 读 MAC：QEMU 的 e1000 也把 MAC 放在 RAL/RAH，直接读更快。 */
static void read_mac(u8 out[ETH_ALEN])
{
    u32 lo = reg(E1000_RAL), hi = reg(E1000_RAH);
    /* RAL/RAH 恒为 0 时退回 EEPROM（EERD 的 16 位数据在高半字） */
    if (!lo && !hi) {
        u16 w[3];
        int k;
        for (k = 0; k < 3; ++k) {
            setreg(E1000_EERD, 0x1u | ((u32)k << 8));
            delay_us(200);
            {
                u32 v = reg(E1000_EERD);
                int guard;
                for (guard = 0; guard < 100 && !(v & 0x10u); ++guard) {
                    delay_us(100);
                    v = reg(E1000_EERD);
                }
                w[k] = (u16)(v >> 16);
            }
        }
        out[0] = (u8)(w[0] & 0xFF); out[1] = (u8)(w[0] >> 8);
        out[2] = (u8)(w[1] & 0xFF); out[3] = (u8)(w[1] >> 8);
        out[4] = (u8)(w[2] & 0xFF); out[5] = (u8)(w[2] >> 8);
        return;
    }
    out[0] = (u8)(lo);        out[1] = (u8)(lo >> 8);
    out[2] = (u8)(lo >> 16);  out[3] = (u8)(lo >> 24);
    out[4] = (u8)(hi);        out[5] = (u8)(hi >> 8);
}

void net_drv_mac(u8 out[ETH_ALEN])
{
    int i;
    for (i = 0; i < ETH_ALEN; ++i) out[i] = g_cfg.mac[i];
}

int net_drv_init(void)
{
    u32 bar0, cmd, irq, i;
    u8 bus = 0, dev = 0, fn = 0;
    int found = 0;

    /* 扫描 bus0 的 32 个设备，找 vendor 8086 / device 100E（e1000）。
       也接受 100F/1004/1013 等常见 e1000 变体，便于换 QEMU 机型。 */
    for (dev = 0; dev < 32 && !found; ++dev) {
        u32 id = pci_read(bus, dev, 0, 0);
        u16 vendor = (u16)(id & 0xFFFFu);
        u16 device = (u16)(id >> 16);
        if (vendor == 0x8086 &&
            (device == 0x100E || device == 0x100F || device == 0x1004 ||
             device == 0x1013 || device == 0x1075 || device == 0x10D3)) {
            found = 1;
            break;
        }
    }
    if (!found) return -1;

    /* BAR0 = 32 位内存 BAR；屏蔽低 4 位属性位 */
    bar0 = pci_read(bus, dev, fn, 0x10) & 0xFFFFFFF0u;
    if (!bar0) return -1;

    /* 打开 PCI 命令寄存器的 MEM space(bit1) 与 Bus Master(bit2)，
       并清除 Interrupt Disable(bit10)。QEMU 默认走 INTx 而非 MSI，
       若固件开了 MSI 就遍历 capability 把它关掉，保证 PIC 能收到中断。 */
    cmd = pci_read(bus, dev, fn, 0x04);
    cmd |= 0x0007u;
    cmd &= ~0x0400u;
    pci_write(bus, dev, fn, 0x04, cmd);
    {
        u32 status = pci_read(bus, dev, fn, 0x06);
        /* 0x06 起 4 字节的低 16 位是 PCI STATUS，bit4 = Capabilities List */
        if (status & 0x00000010u) {
            u8 cap = (u8)(pci_read(bus, dev, fn, 0x34) & 0xFCu);
            int guard;
            for (guard = 0; cap && guard < 48; ++guard) {
                u32 c = pci_read(bus, dev, fn, cap);
                u8 id = (u8)(c & 0xFFu);
                if (id == 0x05) {            /* MSI capability */
                    u32 ctl = c >> 16;
                    pci_write(bus, dev, fn, cap,
                              (c & 0x0000FFFFu) | ((ctl & ~0x0001u) << 16));
                }
                cap = (u8)((c >> 8) & 0xFCu);
            }
        }
    }

    irq = (u8)(pci_read(bus, dev, fn, 0x3C) & 0xFFu);
    if (irq < 3 || irq > 15) irq = 11;      /* QEMU INTA 通常是 11 */

    /* MMIO 映射到窗口高段，DMA 连续页映射到窗口低段（两者不重叠） */
    if (sys_call3(SYS_MAP_IO, bar0, MMIO_PAGES, MMIO_SLOT) != 0) return -1;
    g_mmio = (volatile u32*)(u64)(USER_IO_BASE + (u64)MMIO_SLOT * 4096ull);

    g_dma_phys = (u64)sys_call2(SYS_DMA_ALLOC, DMA_PAGES, 0);
    if (!g_dma_phys) return -1;
    g_dma = (u8*)(u64)USER_IO_BASE;

    /* 布局：RX desc @0，TX desc @4096，RX buf @8192，TX buf @73728 */
    g_rx    = (struct rx_desc*)(g_dma);
    g_tx    = (struct tx_desc*)(g_dma + 4096);
    g_rxbuf = g_dma + 8192;
    g_txbuf = g_dma + 8192 + (u64)RX_DESC_N * BUF_SIZE;

    /* 复位并等待 RST 自清 */
    setreg(E1000_CTRL, reg(E1000_CTRL) | CTRL_RST);
    delay_us(20000);
    for (i = 0; i < 100 && (reg(E1000_CTRL) & CTRL_RST); ++i) delay_us(1000);
    setreg(E1000_CTRL, reg(E1000_CTRL) | CTRL_ASDE | CTRL_SLU);
    delay_us(1000);

    read_mac(g_cfg.mac);

    /* 组播表清零、MAC 过滤写回（保证单播能被接收） */
    for (i = 0; i < 128; ++i) setreg(E1000_MTA_BASE + i * 4, 0);
    {
        u32 lo = (u32)g_cfg.mac[0] | ((u32)g_cfg.mac[1] << 8)
               | ((u32)g_cfg.mac[2] << 16) | ((u32)g_cfg.mac[3] << 24);
        u32 hi = (u32)g_cfg.mac[4] | ((u32)g_cfg.mac[5] << 8) | 0x80000000u;
        setreg(E1000_RAL, lo);
        setreg(E1000_RAH, hi);
    }

    /* RX 描述符环：每个 desc 指向一个 2048 字节缓冲区 */
    for (i = 0; i < RX_DESC_N; ++i) {
        u64 p = g_dma_phys + 8192 + (u64)i * BUF_SIZE;
        g_rx[i].addr = p;
        g_rx[i].length = 0;
        g_rx[i].checksum = 0;
        g_rx[i].status = 0;
        g_rx[i].errors = 0;
        g_rx[i].special = 0;
    }
    for (i = 0; i < TX_DESC_N; ++i) {
        u64 p = g_dma_phys + 8192 + (u64)RX_DESC_N * BUF_SIZE + (u64)i * BUF_SIZE;
        g_tx[i].addr = p;
        g_tx[i].length = 0;
        g_tx[i].cso = 0;
        g_tx[i].cmd = 0;
        g_tx[i].status = TD_STA_DD;
        g_tx[i].css = 0;
        g_tx[i].special = 0;
    }

    setreg(E1000_RDBAL, (u32)(g_dma_phys & 0xFFFFFFFFu));
    setreg(E1000_RDBAH, (u32)(g_dma_phys >> 32));
    setreg(E1000_RDLEN, RX_DESC_N * sizeof(struct rx_desc));
    setreg(E1000_RDH, 0);
    setreg(E1000_RDT, RX_DESC_N - 1);
    /* 混杂接收：QEMU user-net 的部分入向单播帧目标 MAC 不是我们的 MAC，
       若只靠 RAL 过滤会被硬件静默丢弃。IP 层已按目标地址过滤，安全。 */
    setreg(E1000_RCTL, RCTL_EN | RCTL_UPE | RCTL_MPE | RCTL_BAM
                        | RCTL_BSIZE_2048 | RCTL_SECRC);

    setreg(E1000_TDBAL, (u32)((g_dma_phys + 4096) & 0xFFFFFFFFu));
    setreg(E1000_TDBAH, (u32)((g_dma_phys + 4096) >> 32));
    setreg(E1000_TDLEN, TX_DESC_N * sizeof(struct tx_desc));
    setreg(E1000_TDH, 0);
    setreg(E1000_TDT, 0);
    setreg(E1000_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD);

    /* 开中断：接收、接收环将空、发送完成、链路状态变化 */
    setreg(E1000_IMC, 0xFFFFFFFFu);
    (void)reg(E1000_ICR);
    /* 只开「收到包」中断。RXDMT0（RX 环将空）在环空闲时会持续拉高
       INTx，是 IRQ 风暴的根源；LSC/TXDW 同样只在轮询里处理即可。
       MSG_NET_TICK 每 100 ms 也会 poll 一次作为兜底。 */
    setreg(E1000_IMS, IMS_RXT0);

    sys_call1(SYS_IRQ_BIND, irq);
    g_rx_tail = 0;
    g_tx_head = 0;
    g_ready = 1;
    return 0;
}

int net_drv_send(const u8* frame, u32 len)
{
    struct tx_desc* d;
    u32 tdt;
    if (!g_ready || !len || len > BUF_SIZE) return -1;
    tdt = reg(E1000_TDT);
    d = &g_tx[tdt];
    if (len > ETH_MTU) len = ETH_MTU;
    memcpy(g_txbuf + (u64)tdt * BUF_SIZE, frame, len);
    d->addr = g_dma_phys + 8192 + (u64)RX_DESC_N * BUF_SIZE + (u64)tdt * BUF_SIZE;
    d->length = (u16)len;
    d->cso = 0;
    d->cmd = TD_CMD_EOP | TD_CMD_IFCS | TD_CMD_RS;
    d->status = 0;
    d->css = 0;
    d->special = 0;
    tdt = (tdt + 1) % TX_DESC_N;
    setreg(E1000_TDT, tdt);
    g_tx_head = tdt;
    ++g_stat_tx;
    return (int)len;
}

/* 中断或定时器触发：把 RX 环里所有 DD 的包交给协议栈并回收描述符 */
void net_drv_poll(void)
{
    int budget = RX_DESC_N;
    u32 rdh;
    if (!g_ready) return;
    (void)reg(E1000_ICR);                 /* 读即清中断 */
    rdh = reg(E1000_RDH);
    while (budget-- > 0) {
        struct rx_desc* d = &g_rx[g_rx_tail];
        u16 len;
        if (!(d->status & RD_DD)) break;
        len = d->length;
        if (len >= 14 && len <= ETH_MTU && !(d->errors & 0x07u)) {
            net_rx(g_rxbuf + (u64)g_rx_tail * BUF_SIZE, len);
            ++g_stat_rx;
        } else {
            ++g_stat_drop;
        }
        d->status = 0;
        d->length = 0;
        g_rx_tail = (g_rx_tail + 1) % RX_DESC_N;
        /* RDT 指向软件最后处理的描述符 */
        {
            u32 prev = (g_rx_tail == 0) ? (RX_DESC_N - 1) : (g_rx_tail - 1);
            setreg(E1000_RDT, prev);
        }
    }
    (void)rdh;
}
