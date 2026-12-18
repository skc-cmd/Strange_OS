/*
 * net.h - StrangeOS 用户态网络服务内部接口
 *
 * 微内核原则：内核只授权 PCI 端口 / MMIO / DMA 页 / IRQ 转发，
 * 网卡驱动与整个 TCP/IP 协议栈都在 ring3 的 NETD.ELF 里。
 * 本头文件只被 NETD 的三个编译单元共享，不属于公共 ABI。
 */
#ifndef NET_H
#define NET_H

#include "ulib.h"

/* ---------------- 以太网 / 收发环 ---------------- */
#define ETH_ALEN    6
#define ETH_MTU     1514
#define RX_DESC_N   32
#define TX_DESC_N   16
#define BUF_SIZE    2048
#define DMA_PAGES   40                 /* 160 KiB：RX/TX 描述符环 + 缓冲区 */
#define MMIO_SLOT   96                 /* I/O 窗口内 MMIO 起始页（32 页 = 128 KiB） */
#define MMIO_PAGES  32

struct rx_desc {
    u64 addr;                          /* 缓冲区物理地址 */
    u16 length;
    u16 checksum;
    u8  status;
    u8  errors;
    u16 special;
} __attribute__((packed));

struct tx_desc {
    u64 addr;
    u16 length;
    u8  cso;
    u8  cmd;
    u8  status;
    u8  css;
    u16 special;
} __attribute__((packed));

#define RD_DD       0x01               /* Descriptor Done */
#define TD_CMD_EOP  0x01
#define TD_CMD_IFCS 0x02
#define TD_CMD_RS   0x08
#define TD_STA_DD   0x01

/* ---------------- 网络配置 ---------------- */
#define IPV6_ALEN   16
#define NEI_MAX     16                 /* ARP / NDP 邻居缓存条目数 */
#define SOCK_MAX    8
#define DNS_MAX     4
#define ROUTE_MAX   4

struct neighbour {
    u8  mac[ETH_ALEN];
    u8  ip4[4];                        /* IPv4 邻居；全 0 = 纯 IPv6 项 */
    u8  ip6[IPV6_ALEN];
    u32 age;                           /* tick 计数，用于老化 */
    u8  used;
};

struct route4 {
    u8  net[4];
    u8  mask[4];
    u8  gw[4];
    u8  used;
};

struct net_cfg {
    u8  mac[ETH_ALEN];
    u8  ip4[4];
    u8  mask[4];
    u8  gw[4];
    u8  dns[DNS_MAX][4];
    u8  dns6[IPV6_ALEN];
    u8  ip6[IPV6_ALEN];               /* 全局/静态 IPv6 */
    u8  ip6_ll[IPV6_ALEN];            /* fe80::/64 EUI-64 链路本地 */
    u8  ip6_prefix;                    /* 前缀长度，默认 64 */
    u8  dhcp_done;
    u8  has_ip6;
    u32 xid;                           /* DHCP / DNS 事务 ID */
};

/* TCP 状态机（客户端 + 被动监听的简化集合） */
#define TCP_CLOSED      0
#define TCP_SYN_SENT    1
#define TCP_ESTABLISHED 2
#define TCP_FIN_WAIT1   3
#define TCP_FIN_WAIT2   4
#define TCP_CLOSE_WAIT  5
#define TCP_LAST_ACK    6
#define TCP_TIME_WAIT   7
#define TCP_LISTEN      8

#define SOCK_FREE       0
#define SOCK_UDP        1
#define SOCK_TCP        2

struct socket {
    u8  type;
    u8  state;
    u8  ipv6;
    u16 lport;
    u16 rport;
    u8  rip[IPV6_ALEN];               /* IPv4 时只用了前 4 字节 */
    u32 snd_nxt;
    u32 snd_una;
    u32 rcv_nxt;
    u32 iss;
    u16 rwin;
    u32 retry;                         /* 重传倒计时（tick） */
    u8  retries;
    u8  syn_acked;
    u8  rxbuf[512];
    u16 rxlen;
    u8  txbuf[512];
    u16 txlen;
    u8  pending_fin;
};

extern struct net_cfg  g_cfg;
extern struct neighbour g_nei[NEI_MAX];
extern struct route4   g_route[ROUTE_MAX];
extern struct socket   g_sock[SOCK_MAX];
extern u32             g_ticks;
extern u32             g_stat_rx, g_stat_tx, g_stat_arp, g_stat_tcp, g_stat_drop;

/* ---------------- 字节序 / 校验和（netstack.c） ---------------- */
u16  rd16(const u8* p);
u32  rd32(const u8* p);
void wr16(u8* p, u16 v);
void wr32(u8* p, u32 v);
u16  net_be16(u16 v);
u32  net_be32(u32 v);
u16  cksum(const u8* p, u32 len, u32 init);
u16  cksum_pseudo4(const u8* src, const u8* dst, u8 proto, u16 len);
u16  cksum_pseudo6(const u8* src, const u8* dst, u8 nxt, u16 len);
int  ip_eq(const u8* a, const u8* b);
int  ip_is_zero(const u8* a);           /* 地址是否全 0（还没拿到 IP 时） */
void ip_copy(u8* d, const u8* s);
int  parse_ip4(const char* s, u8 out[4]);
int  parse_ip6(const char* s, u8 out[IPV6_ALEN]);
void fmt_ip4(const u8 a[4], char* out);
void fmt_ip6(const u8 a[IPV6_ALEN], char* out);
void fmt_mac(const u8 a[ETH_ALEN], char* out);

/* ---------------- 网卡驱动（netdrv.c） ---------------- */
int  net_drv_init(void);               /* 0 成功；-1 未找到网卡 */
void net_drv_mac(u8 out[ETH_ALEN]);
int  net_drv_send(const u8* frame, u32 len);
void net_drv_poll(void);               /* 中断/定时器里调用，逐包回调 net_rx */

/* ---------------- 协议栈（netstack.c） ---------------- */
void net_init(void);
void net_rx(const u8* frame, u32 len); /* 驱动收包入口 */
void net_tick(void);                   /* 100 ms 一次 */
int  net_if_up(void);                  /* 配置默认路由/链路本地地址 */
int  net_send_ip4(const u8* dst, u8 proto, const u8* payload, u16 len);
int  net_send_ip6(const u8* dst, u8 nxt, const u8* payload, u16 len);
int  net_send_udp4(const u8* dst, u16 sp, u16 dp, const u8* data, u16 len);
int  net_send_udp6(const u8* dst, u16 sp, u16 dp, const u8* data, u16 len);
void net_arp_request(const u8* ip);
int  net_resolve4(const u8* ip, u8 mac[ETH_ALEN]);
int  net_resolve6(const u8* ip, u8 mac[ETH_ALEN]);

/* ICMP / DNS / DHCP / TCP 对外操作 */
int  net_ping4(const u8* ip, u16 id, u16 seq);
int  net_ping6(const u8* ip, u16 id, u16 seq);
int  net_dns_query(const char* name, u8* out4, u8* out6);
int  net_dns_pending(void);        /* 是否有 DNS 查询在等应答 */
int  net_dhcp_start(void);
void net_dhcp_parse(const u8* udp, u16 len);
int  net_tcp_connect(int fd, const u8* dst, u16 port, int ipv6);
int  net_tcp_send(int fd, const u8* data, u16 len);
int  net_tcp_close(int fd);
int  net_udp_bind(int fd, u16 port);
int  net_udp_sendto(int fd, const u8* dst, u16 port, const u8* data, u16 len, int ipv6);
int  net_recv(int fd, u8* buf, u16 cap);
int  net_http_get(const char* host, const char* path, u8* out, u16 cap);

/* ping 等待状态（netstack.c 导出，netd.c 使用） */
void net_ping_begin(int v6, const u8* target);
u16  net_ping_id(void);
u16  net_ping_seq(void);
u8*  net_ping_target(void);
int  net_ping_is_v6(void);

/* 结果回调：echo / DNS 应答等异步结果写入这里，供 netd 查询 */
struct net_async {
    u8  kind;                          /* 1=ping4 2=ping6 3=dns 4=http */
    u8  done;
    u8  ok;
    u16 id;
    u32 rtt_ms;
    u8  addr[IPV6_ALEN];
    char text[256];
};
extern struct net_async g_async;

#endif /* NET_H */
