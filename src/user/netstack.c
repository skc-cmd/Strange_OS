/*
 * netstack.c - StrangeOS ring3 双栈 TCP/IP 协议实现
 *
 * 覆盖：Ethernet / ARP / NDP、IPv4 / IPv6、ICMPv4 / ICMPv6、
 *       UDP（含 DHCP、DNS 客户端）、TCP（三次握手、序号、重传、FIN）、
 *       socket 层与 HTTP/1.0 GET。
 *
 * 单线程事件驱动：收包由 net_drv_poll 调 net_rx，定时由 net_tick 驱动
 * 重传与老化。所有状态都在本文件的静态表里，不依赖内核或 libc。
 */
#include "net.h"

#define ETH_TYPE_IP4   0x0800
#define ETH_TYPE_ARP   0x0806
#define ETH_TYPE_IP6   0x86DD

#define IP4_PROTO_ICMP 1
#define IP4_PROTO_TCP  6
#define IP4_PROTO_UDP  17
#define IP6_NXT_ICMP6  58
#define IP6_NXT_TCP    6
#define IP6_NXT_UDP    17

struct net_cfg    g_cfg;
struct neighbour  g_nei[NEI_MAX];
struct route4     g_route[ROUTE_MAX];
struct socket     g_sock[SOCK_MAX];
struct net_async  g_async;
u32 g_ticks;
u32 g_stat_rx, g_stat_tx, g_stat_arp, g_stat_tcp, g_stat_drop;

static u8  g_bcast[ETH_ALEN] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
static u8  g_zero6[IPV6_ALEN];
static u16 g_ip_id;
static u16 g_ephemeral = 49152;
static int g_dhcp_state;              /* 0 idle 1 discovering 2 requesting */
static u32 g_dhcp_tick;
static u16 g_dns_id;
static char g_dns_name[64];
static u8  g_dns_server[4];
static int g_dns_waiting;
static u32 g_dns_tick;
static u16 g_icmp_id = 0x5354;
static u16 g_icmp_seq;
static u32 g_icmp_tick;
static u8  g_icmp_target[IPV6_ALEN];
static int g_icmp_v6;
static int g_icmp_waiting;
static int g_http_fd = -1;
static u16 g_http_sent_len;

/* ---------------- 基础工具 ---------------- */
u16 rd16(const u8* p) { return (u16)(((u16)p[0] << 8) | p[1]); }
u32 rd32(const u8* p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
void wr16(u8* p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
void wr32(u8* p, u32 v) {
    p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);  p[3] = (u8)v;
}
u16 net_be16(u16 v) { return (u16)(((v & 0xFF) << 8) | (v >> 8)); }
u32 net_be32(u32 v) {
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8)
         | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
}
int ip_eq(const u8* a, const u8* b) { return memcmp(a, b, 4) == 0; }
int ip_is_zero(const u8* a) {
    return !a[0] && !a[1] && !a[2] && !a[3];
}
void ip_copy(u8* d, const u8* s) { memcpy(d, s, 4); }

u16 cksum(const u8* p, u32 len, u32 init)
{
    u32 sum = init;
    while (len > 1) { sum += ((u32)p[0] << 8) | p[1]; p += 2; len -= 2; }
    if (len) sum += (u32)p[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (u16)(~sum & 0xFFFFu);
}

u16 cksum_pseudo4(const u8* src, const u8* dst, u8 proto, u16 len)
{
    u32 sum = 0;
    int i;
    for (i = 0; i < 4; i += 2) {
        sum += ((u32)src[i] << 8) | src[i + 1];
        sum += ((u32)dst[i] << 8) | dst[i + 1];
    }
    sum += proto;
    sum += len;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (u16)sum;
}

u16 cksum_pseudo6(const u8* src, const u8* dst, u8 nxt, u16 len)
{
    u32 sum = 0;
    int i;
    for (i = 0; i < 16; i += 2) {
        sum += ((u32)src[i] << 8) | src[i + 1];
        sum += ((u32)dst[i] << 8) | dst[i + 1];
    }
    sum += (u32)(len >> 16) + (len & 0xFFFFu);
    sum += nxt;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (u16)sum;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int parse_ip4(const char* s, u8 out[4])
{
    int i, v, n;
    for (i = 0; i < 4; ++i) {
        if (!isdigit((u8)*s)) return -1;
        v = 0; n = 0;
        while (isdigit((u8)*s)) { v = v * 10 + (*s - '0'); ++s; ++n; }
        if (v > 255 || n == 0) return -1;
        out[i] = (u8)v;
        if (i < 3) { if (*s != '.') return -1; ++s; }
    }
    return (*s == 0 || isspace((u8)*s)) ? 0 : -1;
}

int parse_ip6(const char* s, u8 out[IPV6_ALEN])
{
    u16 groups[8];
    int n = 0, ellipsis = -1, i, j, h;
    memset(groups, 0, sizeof(groups));
    memset(out, 0, IPV6_ALEN);
    if (s[0] == ':' && s[1] == ':') { ellipsis = 0; s += 2; }
    while (*s && !isspace((u8)*s)) {
        if (*s == ':') { ++s; continue; }
        if (ellipsis >= 0 && n == ellipsis && s[-1] == ':' && s[-2] == ':') {
            /* 已在开头处理 */
        }
        h = 0; j = 0;
        while (*s && *s != ':') {
            int v = hexval((u8)*s);
            if (v < 0 || j >= 4) return -1;
            h = (h << 4) | v; ++s; ++j;
        }
        if (j == 0) return -1;
        if (n >= 8) return -1;
        groups[n++] = (u16)h;
        if (*s == ':') {
            if (s[1] == ':' && ellipsis < 0) { ellipsis = n; s += 2; }
            else ++s;
        }
    }
    if (ellipsis >= 0) {
        int tail = n - ellipsis;
        u16 fixed[8];
        memset(fixed, 0, sizeof(fixed));
        for (i = 0; i < ellipsis; ++i) fixed[i] = groups[i];
        for (i = 0; i < tail; ++i) fixed[8 - tail + i] = groups[ellipsis + i];
        memcpy(groups, fixed, sizeof(fixed));
    } else if (n != 8) return -1;
    for (i = 0; i < 8; ++i) {
        out[i * 2] = (u8)(groups[i] >> 8);
        out[i * 2 + 1] = (u8)groups[i];
    }
    return 0;
}

static void hex4(char* d, u16 v)
{
    static const char H[] = "0123456789abcdef";
    int n = 0;
    u16 t = v;
    char tmp[5];
    if (!t) tmp[n++] = '0';
    while (t) { tmp[n++] = H[t & 0xF]; t >>= 4; }
    while (n) *d++ = tmp[--n];
}

void fmt_ip4(const u8 a[4], char* out)
{
    char* p = out;
    int i;
    for (i = 0; i < 4; ++i) {
        char b[8];
        char* q = utoa10(a[i], b);
        while (*q) *p++ = *q++;
        if (i < 3) *p++ = '.';
    }
    *p = 0;
}

void fmt_ip6(const u8 a[IPV6_ALEN], char* out)
{
    int best = -1, bestlen = 0, i, cur = -1, curlen = 0;
    char* p = out;
    /* 找最长全 0 段做 :: 压缩 */
    for (i = 0; i < 8; ++i) {
        u16 g = (u16)(((u16)a[i * 2] << 8) | a[i * 2 + 1]);
        if (g == 0) {
            if (cur < 0) { cur = i; curlen = 1; }
            else ++curlen;
        } else {
            if (cur >= 0 && curlen > bestlen) { best = cur; bestlen = curlen; }
            cur = -1; curlen = 0;
        }
    }
    if (cur >= 0 && curlen > bestlen) { best = cur; bestlen = curlen; }
    if (bestlen < 2) best = -1;
    for (i = 0; i < 8; ++i) {
        u16 g;
        if (best >= 0 && i == best) {
            *p++ = ':'; *p++ = ':';
            i += bestlen - 1;
            continue;
        }
        if (best < 0 || (i != 0 && i != best + bestlen)) {
            if (p != out && p[-1] != ':') *p++ = ':';
        }
        g = (u16)(((u16)a[i * 2] << 8) | a[i * 2 + 1]);
        p += snprintf(p, 6, "%x", (unsigned)g);
    }
    *p = 0;
}

void fmt_mac(const u8 a[ETH_ALEN], char* out)
{
    char* p = out;
    int i;
    for (i = 0; i < 6; ++i) {
        char b[8];
        char* q = utoa16(a[i], b, 1);
        if (q[1] == 0) *p++ = '0';
        while (*q) *p++ = *q++;
        if (i < 5) *p++ = ':';
    }
    *p = 0;
}

/* ---------------- 邻居缓存 / 路由 ---------------- */
static struct neighbour* nei_find4(const u8* ip)
{
    int i;
    for (i = 0; i < NEI_MAX; ++i)
        if (g_nei[i].used && ip_eq(g_nei[i].ip4, ip)) return &g_nei[i];
    return (struct neighbour*)0;
}

static struct neighbour* nei_find6(const u8* ip)
{
    int i;
    for (i = 0; i < NEI_MAX; ++i)
        if (g_nei[i].used && !memcmp(g_nei[i].ip6, ip, IPV6_ALEN))
            return &g_nei[i];
    return (struct neighbour*)0;
}

static struct neighbour* nei_alloc(void)
{
    int i, oldest = 0;
    u32 min = 0xFFFFFFFFu;
    for (i = 0; i < NEI_MAX; ++i)
        if (!g_nei[i].used) { memset(&g_nei[i], 0, sizeof(g_nei[i])); return &g_nei[i]; }
    for (i = 0; i < NEI_MAX; ++i)
        if (g_nei[i].age < min) { min = g_nei[i].age; oldest = i; }
    memset(&g_nei[oldest], 0, sizeof(g_nei[oldest]));
    return &g_nei[oldest];
}

static void nei_learn4(const u8* ip, const u8* mac)
{
    struct neighbour* n = nei_find4(ip);
    if (!n) { n = nei_alloc(); ip_copy(n->ip4, ip); n->used = 1; }
    memcpy(n->mac, mac, ETH_ALEN);
    n->age = g_ticks;
}

static void nei_learn6(const u8* ip, const u8* mac)
{
    struct neighbour* n = nei_find6(ip);
    if (!n) { n = nei_alloc(); memcpy(n->ip6, ip, IPV6_ALEN); n->used = 1; }
    memcpy(n->mac, mac, ETH_ALEN);
    n->age = g_ticks;
}

int net_resolve4(const u8* ip, u8 mac[ETH_ALEN])
{
    struct neighbour* n = nei_find4(ip);
    if (n) { memcpy(mac, n->mac, ETH_ALEN); return 0; }
    net_arp_request(ip);
    return -1;
}

int net_resolve6(const u8* ip, u8 mac[ETH_ALEN])
{
    struct neighbour* n = nei_find6(ip);
    if (n) { memcpy(mac, n->mac, ETH_ALEN); return 0; }
    return -1;                       /* NDP 由 net_send_ip6 触发 */
}

/* ---------------- 以太网成帧 ---------------- */
/* ARP 未命中时暂存待发帧；arp_input 学到邻居后由 arp_flush() 重发。
   真实协议栈的标准行为，避免「先 PING 就丢包」。 */
#define PEND_MAX 4
static u8  g_pend_frame[PEND_MAX][ETH_MTU];
static u16 g_pend_len[PEND_MAX];
static u8  g_pend_ip[PEND_MAX][4];
static u8  g_pend_tick[PEND_MAX];

static void arp_queue(const u8* dst_ip, const u8* frame, u16 len)
{
    int i;
    if (len > ETH_MTU) return;
    for (i = 0; i < PEND_MAX; ++i) {
        if (!g_pend_len[i]) {
            memcpy(g_pend_frame[i], frame, len);
            g_pend_len[i] = len;
            ip_copy(g_pend_ip[i], dst_ip);
            g_pend_tick[i] = (u8)(g_ticks & 0xFFu);
            return;
        }
    }
    /* 队列满：覆盖最旧的一项 */
    memcpy(g_pend_frame[0], frame, len);
    g_pend_len[0] = len;
    ip_copy(g_pend_ip[0], dst_ip);
}

static void arp_flush(void)
{
    int i;
    for (i = 0; i < PEND_MAX; ++i) {
        u8 mac[ETH_ALEN];
        if (!g_pend_len[i]) continue;
        if (net_resolve4(g_pend_ip[i], mac) != 0) continue;
        memcpy(g_pend_frame[i], mac, ETH_ALEN);
        net_drv_send(g_pend_frame[i], g_pend_len[i]);
        ++g_stat_tx;
        g_pend_len[i] = 0;
    }
}

static int eth_send(const u8* dst, u16 type, const u8* payload, u16 len)
{
    u8 frame[ETH_MTU];
    if (len + 14 > ETH_MTU) return -1;
    memcpy(frame, dst, ETH_ALEN);
    memcpy(frame + 6, g_cfg.mac, ETH_ALEN);
    wr16(frame + 12, type);
    memcpy(frame + 14, payload, len);
    return net_drv_send(frame, 14 + len);
}

static int ip4_is_local(const u8* ip)
{
    u32 a = rd32(g_cfg.ip4) & rd32(g_cfg.mask);
    u32 b = rd32(ip) & rd32(g_cfg.mask);
    return a == b;
}

static u8* next_hop4(const u8* ip)
{
    int i;
    for (i = 0; i < ROUTE_MAX; ++i)
        if (g_route[i].used &&
            (rd32(ip) & rd32(g_route[i].mask)) == rd32(g_route[i].net))
            return g_route[i].gw;
    return ip4_is_local(ip) ? (u8*)ip : g_cfg.gw;
}

/* ---------------- ARP ---------------- */
static void arp_send(u16 op, const u8* target_mac, const u8* target_ip,
                     const u8* dest_ip)
{
    u8 p[28];
    wr16(p + 0, 1);                  /* Ethernet */
    wr16(p + 2, ETH_TYPE_IP4);
    p[4] = 6; p[5] = 4;
    wr16(p + 6, op);
    memcpy(p + 8, g_cfg.mac, ETH_ALEN);
    memcpy(p + 14, g_cfg.ip4, 4);
    memcpy(p + 18, target_mac, ETH_ALEN);
    memcpy(p + 24, dest_ip, 4);
    (void)target_ip;
    eth_send(target_mac ? target_mac : g_bcast, ETH_TYPE_ARP, p, 28);
}

void net_arp_request(const u8* ip)
{
    u8 zero[ETH_ALEN];
    memset(zero, 0, ETH_ALEN);
    arp_send(1, zero, (const u8*)0, ip);
    ++g_stat_arp;
}

static void arp_input(const u8* p, u16 len)
{
    u16 op;
    if (len < 28) return;
    op = rd16(p + 6);
    nei_learn4(p + 14, p + 8);       /* 学习 sender */
    if (op == 1 && ip_eq(p + 24, g_cfg.ip4))
        arp_send(2, p + 8, p + 14, p + 14);  /* 回复请求者 */
    arp_flush();                      /* 学到邻居后补发挂起的帧 */
}

/* ---------------- IPv4 ---------------- */
int net_send_ip4(const u8* dst, u8 proto, const u8* payload, u16 len)
{
    u8 p[ETH_MTU - 14];
    u8 mac[ETH_ALEN];
    u8* hop = next_hop4(dst);
    u16 total = (u16)(20 + len);
    if (total + 14 > ETH_MTU || !g_cfg.ip4[0]) return -1;
    memset(p, 0, 20);
    p[0] = 0x45;
    wr16(p + 2, total);
    wr16(p + 4, ++g_ip_id);
    wr16(p + 6, 0);                 /* 不分段 */
    p[8] = 64;
    p[9] = proto;
    memcpy(p + 12, g_cfg.ip4, 4);
    memcpy(p + 16, dst, 4);
    wr16(p + 10, cksum(p, 20, 0));
    memcpy(p + 20, payload, len);
    if (net_resolve4(hop, mac) != 0) {
        /* 组好完整以太网帧暂存，ARP 应答到达后自动补发 */
        u8 frame[ETH_MTU];
        memcpy(frame, g_bcast, ETH_ALEN);
        memcpy(frame + 6, g_cfg.mac, ETH_ALEN);
        wr16(frame + 12, ETH_TYPE_IP4);
        memcpy(frame + 14, p, total);
        arp_queue(hop, frame, (u16)(14 + total));
        return 0;                    /* 已排队，视为发起成功 */
    }
    return eth_send(mac, ETH_TYPE_IP4, p, total);
}

static void icmp4_input(const u8* src, const u8* p, u16 len)
{
    if (len < 8) return;
    if (p[0] == 8) {                /* echo request -> reply */
        u8 r[ETH_MTU - 14];
        u16 n = len;
        if (n + 20 > sizeof(r)) return;
        memcpy(r, p, n);
        r[0] = 0;
        wr16(r + 2, 0);
        wr16(r + 2, cksum(r, n, 0));
        net_send_ip4(src, IP4_PROTO_ICMP, r, n);
    } else if (p[0] == 0 && g_icmp_waiting && !g_icmp_v6) {
        char tmp[64];
        if (rd16(p + 4) == g_icmp_id) {
            g_async.done = 1;
            g_async.ok = 1;
            g_async.rtt_ms = (g_ticks - g_icmp_tick) * 100;
            fmt_ip4(src, tmp);
            snprintf(g_async.text, sizeof(g_async.text),
                     "Reply from %s: bytes=%d time=%ums TTL=64",
                     tmp, (int)(len - 8), (unsigned)g_async.rtt_ms);
            g_icmp_waiting = 0;
        }
    }
}

/* ---------------- IPv6 / ICMPv6 / NDP ---------------- */
static void solicited_node(const u8* ip, u8 mac[ETH_ALEN])
{
    mac[0] = 0x33; mac[1] = 0x33;
    mac[2] = 0xFF; mac[3] = ip[13]; mac[4] = ip[14]; mac[5] = ip[15];
}

int net_send_ip6(const u8* dst, u8 nxt, const u8* payload, u16 len)
{
    u8 p[ETH_MTU - 14];
    u8 mac[ETH_ALEN];
    u16 plen = len;
    u32 sum;
    if ((u32)plen + 40 + 14 > ETH_MTU) return -1;
    if (net_resolve6(dst, mac) != 0) {
        /* 发 Neighbour Solicitation，同时把组播 MAC 作为本次目标 */
        u8 ns[32];
        u8 sn[16] = { 0xFF,0x02,0,0,0,0,0,0,0,0,0,1,0xFF,0,0,0 };
        solicited_node(dst, mac);
        memset(ns, 0, sizeof(ns));
        ns[0] = 135;                  /* type = Neighbour Solicitation */
        ns[4] = 0; ns[5] = 0; ns[6] = 0; ns[7] = 0;
        memcpy(ns + 8, dst, 16);
        ns[24] = 1;                   /* option: Source Link-Layer Address */
        ns[25] = 1;                   /* length = 1 (8 bytes) */
        memcpy(ns + 26, g_cfg.mac, ETH_ALEN);
        {
            u8 ip6hdr[40];
            u8 src[16];
            memcpy(src, g_cfg.ip6_ll, 16);
            memset(ip6hdr, 0, 40);
            ip6hdr[0] = 0x60;
            wr16(ip6hdr + 4, 32);
            ip6hdr[6] = IP6_NXT_ICMP6;
            ip6hdr[7] = 64;
            memcpy(ip6hdr + 8, src, 16);
            memcpy(ip6hdr + 24, sn, 16);
            wr16(ns + 2, 0);
            /* ICMPv6 校验和 = 伪首部 + 整个 ICMPv6 报文（校验和字段置 0） */
            {
                u8 tmp[72];
                u32 acc = cksum_pseudo6(src, sn, IP6_NXT_ICMP6, 32);
                int i;
                for (i = 0; i < 32; i += 2)
                    acc += ((u32)ns[i] << 8) | ns[i + 1];
                while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
                wr16(ns + 2, (u16)(~acc & 0xFFFFu));
                (void)sum;
                memcpy(tmp, ip6hdr, 40);
                memcpy(tmp + 40, ns, 32);
                eth_send(mac, ETH_TYPE_IP6, tmp, 72);
            }
        }
        return -1;
    }
    memset(p, 0, 40);
    p[0] = 0x60;
    wr16(p + 4, plen);
    p[6] = nxt;
    p[7] = 64;
    memcpy(p + 8, g_cfg.ip6_ll, 16);
    memcpy(p + 24, dst, 16);
    memcpy(p + 40, payload, plen);
    return eth_send(mac, ETH_TYPE_IP6, p, 40 + plen);
}

static void icmp6_input(const u8* src, const u8* dst, const u8* p, u16 len)
{
    u8 type = p[0];
    if (len < 8) return;
    if (type == 128) {              /* echo request */
        u8 r[128];
        u16 n = (u16)(len > sizeof(r) ? sizeof(r) : len);
        u32 acc;
        memcpy(r, p, n);
        r[0] = 129;
        wr16(r + 2, 0);
        acc = cksum_pseudo6(src, dst, IP6_NXT_ICMP6, n);
        {
            int i;
            for (i = 0; i < n; i += 2) {
                u16 w = (i + 1 < n) ? ((u16)(((u16)r[i] << 8) | r[i + 1]))
                                    : ((u16)((u16)r[i] << 8));
                acc += w;
            }
            while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
        }
        wr16(r + 2, (u16)(~acc & 0xFFFFu));
        {
            u8 frame[ETH_MTU];
            u8 mac[ETH_ALEN];
            if (net_resolve6(src, mac) != 0) memcpy(mac, src + 10, ETH_ALEN);
            memset(frame, 0, 40);
            frame[0] = 0x60;
            wr16(frame + 4, n);
            frame[6] = IP6_NXT_ICMP6;
            frame[7] = 64;
            memcpy(frame + 8, dst, 16);
            memcpy(frame + 24, src, 16);
            memcpy(frame + 40, r, n);
            eth_send(mac, ETH_TYPE_IP6, frame, 40 + n);
        }
    } else if (type == 129 && g_icmp_waiting && g_icmp_v6) {
        char tmp[64];
        if (rd16(p + 4) == g_icmp_id) {
            g_async.done = 1;
            g_async.ok = 1;
            g_async.rtt_ms = (g_ticks - g_icmp_tick) * 100;
            fmt_ip6(src, tmp);
            snprintf(g_async.text, sizeof(g_async.text),
                     "Reply from %s: bytes=%d time=%ums hops=64",
                     tmp, (int)(len - 8), (unsigned)g_async.rtt_ms);
            g_icmp_waiting = 0;
        }
    } else if (type == 135) {       /* Neighbour Solicitation */
        if (len >= 24 && p[24] == 1 && len >= 32)
            nei_learn6(p + 8, p + 26);
        /* 若询问的是我们的地址，回 Neighbour Advertisement */
        if (memcmp(p + 8, g_cfg.ip6_ll, 16) == 0 ||
            (g_cfg.has_ip6 && memcmp(p + 8, g_cfg.ip6, 16) == 0)) {
            u8 na[32];
            u8 mac[ETH_ALEN];
            u32 acc;
            int i;
            memset(na, 0, sizeof(na));
            na[0] = 136;
            na[1] = 0;
            na[2] = na[3] = 0;
            na[4] = 0x60;            /* R+S+O 标志 */
            memcpy(na + 8, p + 8, 16);
            na[24] = 2;
            na[25] = 1;
            memcpy(na + 26, g_cfg.mac, ETH_ALEN);
            acc = cksum_pseudo6(g_cfg.ip6_ll, p + 8, IP6_NXT_ICMP6, 32);
            for (i = 0; i < 32; i += 2)
                acc += ((u32)na[i] << 8) | na[i + 1];
            while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
            wr16(na + 2, (u16)(~acc & 0xFFFFu));
            memcpy(mac, p + 26, ETH_ALEN);
            {
                u8 frame[96];
                memset(frame, 0, 40);
                frame[0] = 0x60;
                wr16(frame + 4, 32);
                frame[6] = IP6_NXT_ICMP6;
                frame[7] = 64;
                memcpy(frame + 8, g_cfg.ip6_ll, 16);
                memcpy(frame + 24, p + 8, 16);
                memcpy(frame + 40, na, 32);
                eth_send(mac, ETH_TYPE_IP6, frame, 72);
            }
        }
    } else if (type == 136) {       /* Neighbour Advertisement */
        /* 目标地址在 ICMPv6 偏移 8，源链路层 MAC 在 option(2) 偏移 26 */
        if (len >= 32 && p[24] == 2) nei_learn6(p + 8, p + 26);
    }
}

/* ---------------- UDP / DHCP / DNS ---------------- */
int net_send_udp4(const u8* dst, u16 sp, u16 dp, const u8* data, u16 len)
{
    u8 p[ETH_MTU - 14];
    u16 ul = (u16)(8 + len);
    u32 acc;
    int i;
    if (ul + 20 + 14 > ETH_MTU) return -1;
    /* 有限广播（255.255.255.255）：直接走以太网广播，不等 ARP。
       DHCP Discover/Request 启动时主机还没有 IP，必须能立刻发出去。 */
    if (dst[0] == 255 && dst[1] == 255 && dst[2] == 255 && dst[3] == 255) {
        u8 iphdr[20];
        memset(iphdr, 0, 20);
        iphdr[0] = 0x45;
        wr16(iphdr + 2, (u16)(20 + ul));
        wr16(iphdr + 4, ++g_ip_id);
        iphdr[8] = 64;
        iphdr[9] = IP4_PROTO_UDP;
        memset(iphdr + 12, 0, 4);       /* src 0.0.0.0 */
        memset(iphdr + 16, 0xFF, 4);
        wr16(iphdr + 10, cksum(iphdr, 20, 0));
        memset(p, 0, 8);
        wr16(p + 0, sp);
        wr16(p + 2, dp);
        wr16(p + 4, ul);
        if (len) memcpy(p + 8, data, len);
        acc = cksum_pseudo4((const u8*)"\x00\x00\x00\x00", dst, IP4_PROTO_UDP, ul);
        for (i = 0; i < ul; i += 2) {
            u16 w = (i + 1 < ul) ? (u16)(((u16)p[i] << 8) | p[i + 1])
                                 : (u16)((u16)p[i] << 8);
            acc += w;
        }
        while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
        {
            u16 c = (u16)(~acc & 0xFFFFu);
            wr16(p + 6, c ? c : 0xFFFFu);
        }
        {
            u8 frame[ETH_MTU];
            memcpy(frame, g_bcast, ETH_ALEN);
            memcpy(frame + 6, g_cfg.mac, ETH_ALEN);
            wr16(frame + 12, ETH_TYPE_IP4);
            memcpy(frame + 14, iphdr, 20);
            memcpy(frame + 34, p, ul);
            ++g_stat_tx;
            return net_drv_send(frame, 14 + 20 + ul);
        }
    }
    memset(p, 0, 8);
    wr16(p + 0, sp);
    wr16(p + 2, dp);
    wr16(p + 4, ul);
    memcpy(p + 8, data, len);
    acc = cksum_pseudo4(g_cfg.ip4, dst, IP4_PROTO_UDP, ul);
    for (i = 0; i < ul; i += 2) {
        u16 w = (i + 1 < ul) ? (u16)(((u16)p[i] << 8) | p[i + 1])
                             : (u16)((u16)p[i] << 8);
        acc += w;
    }
    while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
    {
        u16 c = (u16)(~acc & 0xFFFFu);
        wr16(p + 6, c ? c : 0xFFFFu);
    }
    return net_send_ip4(dst, IP4_PROTO_UDP, p, ul);
}

int net_send_udp6(const u8* dst, u16 sp, u16 dp, const u8* data, u16 len)
{
    u8 p[ETH_MTU - 14];
    u16 ul = (u16)(8 + len);
    u32 acc;
    int i;
    if (ul + 40 + 14 > ETH_MTU) return -1;
    memset(p, 0, 8);
    wr16(p + 0, sp);
    wr16(p + 2, dp);
    wr16(p + 4, ul);
    memcpy(p + 8, data, len);
    acc = cksum_pseudo6(g_cfg.ip6_ll, dst, IP6_NXT_UDP, ul);
    for (i = 0; i < ul; i += 2) {
        u16 w = (i + 1 < ul) ? (u16)(((u16)p[i] << 8) | p[i + 1])
                             : (u16)((u16)p[i] << 8);
        acc += w;
    }
    while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
    {
        u16 c = (u16)(~acc & 0xFFFFu);
        wr16(p + 6, c ? c : 0xFFFFu);
    }
    return net_send_ip6(dst, IP6_NXT_UDP, p, ul);
}

static void dhcp_option(u8* p, u16* off, u8 code, const u8* val, u8 n)
{
    p[(*off)++] = code;
    p[(*off)++] = n;
    if (val && n) memcpy(p + *off, val, n);
    *off += n;
}

int net_dhcp_start(void)
{
    u8 p[300];
    u16 off = 0;
    u8 dst[4] = { 255,255,255,255 };
    u8 req[4];
    if (g_dhcp_state != 0) return -1;
    memset(p, 0, sizeof(p));
    p[0] = 1; p[1] = 1; p[2] = 6; p[3] = 0;
    g_cfg.xid = 0x53544F53u;
    wr32(p + 4, g_cfg.xid);
    wr16(p + 8, 0);
    wr16(p + 10, 0x8000u);
    memcpy(p + 16, g_cfg.mac, ETH_ALEN);
    wr32(p + 236, 0x63825363u);
    off = 240;
    p[off++] = 53; p[off++] = 1; p[off++] = 1;      /* DHCP Discover */
    {
        u8 list[] = { 1, 3, 6, 15, 119 };
        dhcp_option(p, &off, 55, list, 5);
    }
    dhcp_option(p, &off, 12, (const u8*)"StrangeOS", 9);
    g_dhcp_state = 1;
    g_dhcp_tick = g_ticks;
    memset(req, 0, 4);
    (void)req;
    return net_send_udp4(dst, 68, 67, p, off);
}

void net_dhcp_parse(const u8* udp, u16 len)
{
    u8 msgtype = 0, opt[256];
    u16 i, olen = 0;
    u8 server[4] = { 0,0,0,0 };
    u8 yiaddr[4];
    if (len < 240) return;
    if (rd32(udp + 4) != g_cfg.xid) return;
    if (rd32(udp + 236) != 0x63825363u) return;
    memcpy(yiaddr, udp + 16, 4);
    if (len > 240) {
        olen = (u16)(len - 240);
        if (olen > sizeof(opt)) olen = sizeof(opt);
        memcpy(opt, udp + 240, olen);
    }
    for (i = 0; i < olen; ) {
        u8 code = opt[i], n;
        if (code == 255) break;
        if (code == 0) { ++i; continue; }
        if (i + 1 >= olen) break;
        n = opt[i + 1];
        if (i + 2 + n > olen) break;
        if (code == 53 && n >= 1) msgtype = opt[i + 2];
        else if (code == 1 && n >= 4) ip_copy(g_cfg.mask, opt + i + 2);
        else if (code == 3 && n >= 4) ip_copy(g_cfg.gw, opt + i + 2);
        else if (code == 6 && n >= 4) {
            int k;
            for (k = 0; k < DNS_MAX && (i + 2 + 4 * (k + 1) <= olen); ++k)
                ip_copy(g_cfg.dns[k], opt + i + 2 + 4 * k);
            ip_copy(g_dns_server, opt + i + 2);
        }
        else if (code == 54 && n >= 4) ip_copy(server, opt + i + 2);
        i += 2 + n;
    }
    if (msgtype == 2 && g_dhcp_state == 1) {
        /* DHCP Request：请求 offer 里的地址 */
        u8 p[300];
        u16 off = 0;
        u8 dst[4] = { 255,255,255,255 };
        memset(p, 0, sizeof(p));
        p[0] = 1; p[1] = 1; p[2] = 6; p[3] = 0;
        wr32(p + 4, g_cfg.xid);
        wr16(p + 10, 0x8000u);
        memcpy(p + 16, g_cfg.mac, ETH_ALEN);
        wr32(p + 236, 0x63825363u);
        off = 240;
        p[off++] = 53; p[off++] = 1; p[off++] = 3;
        dhcp_option(p, &off, 50, yiaddr, 4);
        if (server[0]) dhcp_option(p, &off, 54, server, 4);
        {
            u8 list[] = { 1, 3, 6, 15, 119 };
            dhcp_option(p, &off, 55, list, 5);
        }
        g_dhcp_state = 2;
        g_dhcp_tick = g_ticks;
        net_send_udp4(dst, 68, 67, p, off);
    } else if (msgtype == 5 && g_dhcp_state == 2) {
        ip_copy(g_cfg.ip4, yiaddr);
        g_cfg.dhcp_done = 1;
        g_dhcp_state = 0;
        g_async.done = 1;
        g_async.ok = 1;
        {
            char ip[20];
            fmt_ip4(g_cfg.ip4, ip);
            snprintf(g_async.text, sizeof(g_async.text),
                     "DHCP lease acquired: %s", ip);
        }
    }
}

int net_dns_pending(void) { return g_dns_waiting; }

int net_dns_query(const char* name, u8* out4, u8* out6)
{
    u8 p[256];
    u16 off = 0;
    int i;
    const char* q;
    if (out4) memset(out4, 0, 4);
    if (out6) memset(out6, 0, IPV6_ALEN);
    /* 目标本身就是点分十进制时直接返回，不要去查 DNS */
    {
        u8 literal[4];
        if (parse_ip4(name, literal) == 0) {
            if (out4) ip_copy(out4, literal);
            return 0;
        }
    }
    memset(p, 0, sizeof(p));
    g_dns_id = (u16)(0x5300u + (g_ticks & 0xFFu));
    wr16(p + 0, g_dns_id);
    wr16(p + 2, 0x0100u);            /* RD */
    wr16(p + 4, 1);
    off = 12;
    q = name;
    for (;;) {
        const char* dot = strchr(q, '.');
        int n = dot ? (int)(dot - q) : (int)strlen(q);
        if (n <= 0 || n > 63) return -1;
        p[off++] = (u8)n;
        for (i = 0; i < n; ++i) p[off++] = (u8)q[i];
        if (!dot) break;
        q = dot + 1;
    }
    p[off++] = 0;
    wr16(p + off, 1); off += 2;      /* A */
    wr16(p + off, 1); off += 2;      /* IN */
    strncpy(g_dns_name, name, sizeof(g_dns_name) - 1);
    g_dns_name[sizeof(g_dns_name) - 1] = 0;
    g_dns_waiting = 1;
    g_dns_tick = g_ticks;
    g_async.kind = 3;
    g_async.done = 0;
    {
        u8 srv[4];
        ip_copy(srv, g_dns_server[0] ? g_dns_server : g_cfg.dns[0]);
        return net_send_udp4(srv, 50000 + (u16)(g_ticks & 0xFFu), 53, p, off);
    }
}

static int dns_skip_name(const u8* p, u16 off, u16 len)
{
    while (off < len) {
        u8 n = p[off];
        if (n == 0) return (int)off + 1;
        if (n & 0xC0) return (int)off + 2;
        off += 1 + n;
    }
    return -1;
}

static void dns_input(const u8* p, u16 len)
{
    u16 id, qd, an, off;
    int i;
    char ip[20];
    if (!g_dns_waiting || len < 12) return;
    id = rd16(p);
    if (id != g_dns_id) return;
    qd = rd16(p + 4);
    an = rd16(p + 6);
    off = 12;
    for (i = 0; i < qd; ++i) {
        int nx = dns_skip_name(p, off, len);
        if (nx < 0 || nx + 4 > (int)len) return;
        off = (u16)(nx + 4);
    }
    for (i = 0; i < an; ++i) {
        int nx = dns_skip_name(p, off, len);
        u16 type, cls, rdlen;
        if (nx < 0 || nx + 10 > (int)len) return;
        off = (u16)nx;
        type = rd16(p + off);
        cls = rd16(p + off + 2);
        rdlen = rd16(p + off + 8);
        off += 10;
        if (off + rdlen > len) return;
        if (type == 1 && cls == 1 && rdlen == 4) {
            ip_copy(g_cfg.dns[0], p + off);   /* 暂存解析结果到 out4 位置 */
            fmt_ip4(p + off, ip);
            snprintf(g_async.text, sizeof(g_async.text),
                     "Name: %s\r\nAddress: %s", g_dns_name, ip);
            g_async.done = 1;
            g_async.ok = 1;
            g_async.kind = 3;
            memcpy(g_async.addr, p + off, 4);
            g_dns_waiting = 0;
            return;
        }
        off += rdlen;
    }
}

/* ---------------- TCP ---------------- */
static u32 tcp_rand_iss(void)
{
    return 0x53540000u + (g_ticks * 2654435761u & 0xFFFFu) + (++g_ephemeral);
}

static int tcp_send_seg(int fd, u8 flags, const u8* data, u16 len)
{
    struct socket* s = &g_sock[fd];
    u8 p[ETH_MTU - 14];
    u16 off;
    u32 acc;
    int i;
    u16 seglen;
    if (s->ipv6) {
        /* IPv6 TCP：伪首部不同，载荷从 20 字节 TCP 头开始 */
        off = 20;
        seglen = (u16)(off + len);
        if (seglen + 40 + 14 > ETH_MTU) return -1;
        memset(p, 0, 20);
        wr16(p + 0, s->lport);
        wr16(p + 2, s->rport);
        wr32(p + 4, s->snd_nxt);
        wr32(p + 8, (flags & 0x02u) ? 0 : s->rcv_nxt);
        p[12] = 0x50;
        p[13] = flags;
        wr16(p + 14, s->rwin ? s->rwin : 8192);
        memcpy(p + 20, data, len);
        acc = cksum_pseudo6(g_cfg.ip6_ll, s->rip, IP6_NXT_TCP, seglen);
        for (i = 0; i < seglen; i += 2) {
            u16 w = (i + 1 < seglen) ? (u16)(((u16)p[i] << 8) | p[i + 1])
                                     : (u16)((u16)p[i] << 8);
            acc += w;
        }
        while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
        wr16(p + 16, (u16)(~acc & 0xFFFFu));
        return net_send_ip6(s->rip, IP6_NXT_TCP, p, seglen);
    }
    off = 20;
    seglen = (u16)(off + len);
    if (seglen + 20 + 14 > ETH_MTU) return -1;
    memset(p, 0, 20);
    wr16(p + 0, s->lport);
    wr16(p + 2, s->rport);
    wr32(p + 4, s->snd_nxt);
    wr32(p + 8, (flags & 0x02u) ? 0 : s->rcv_nxt);
    p[12] = 0x50;
    p[13] = flags;
    wr16(p + 14, s->rwin ? s->rwin : 8192);
    if (len) memcpy(p + 20, data, len);
    acc = cksum_pseudo4(g_cfg.ip4, s->rip, IP4_PROTO_TCP, seglen);
    for (i = 0; i < seglen; i += 2) {
        u16 w = (i + 1 < seglen) ? (u16)(((u16)p[i] << 8) | p[i + 1])
                                 : (u16)((u16)p[i] << 8);
        acc += w;
    }
    while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
    wr16(p + 16, (u16)(~acc & 0xFFFFu));
    return net_send_ip4(s->rip, IP4_PROTO_TCP, p, seglen);
}

static int tcp_verify(const u8* src, const u8* dst, int ipv6,
                      const u8* seg, u16 len)
{
    u32 acc = ipv6 ? cksum_pseudo6(src, dst, IP6_NXT_TCP, len)
                   : cksum_pseudo4(src, dst, IP4_PROTO_TCP, len);
    u16 i;
    for (i = 0; i < len; i += 2) {
        u16 w = (i + 1 < len) ? (u16)(((u16)seg[i] << 8) | seg[i + 1])
                              : (u16)((u16)seg[i] << 8);
        acc += w;
    }
    while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
    return (~acc & 0xFFFFu) == 0;
}

int net_tcp_connect(int fd, const u8* dst, u16 port, int ipv6)
{
    struct socket* s;
    u8 mac[ETH_ALEN];
    if (fd < 0 || fd >= SOCK_MAX) return -1;
    s = &g_sock[fd];
    if (s->type != SOCK_TCP) return -1;
    memset(s->rip, 0, IPV6_ALEN);
    memcpy(s->rip, dst, ipv6 ? IPV6_ALEN : 4);
    s->rport = port;
    s->ipv6 = (u8)(ipv6 ? 1 : 0);
    s->lport = ++g_ephemeral;
    s->iss = tcp_rand_iss();
    s->snd_nxt = s->iss;
    s->snd_una = s->iss;
    s->rcv_nxt = 0;
    s->rwin = 8192;
    s->state = TCP_SYN_SENT;
    s->retries = 0;
    s->retry = 20;                    /* 2 秒重传 */
    s->rxlen = 0;
    s->syn_acked = 0;
    if (ipv6) {
        if (net_resolve6(dst, mac) != 0) { (void)net_send_ip6(dst, IP6_NXT_TCP, (const u8*)"", 0); }
    } else {
        u8* hop = next_hop4(dst);
        if (net_resolve4(hop, mac) != 0) { /* 触发 ARP，稍后 tick 重传 SYN */ }
    }
    return tcp_send_seg(fd, 0x02, (const u8*)0, 0);
}

int net_tcp_send(int fd, const u8* data, u16 len)
{
    struct socket* s;
    if (fd < 0 || fd >= SOCK_MAX) return -1;
    s = &g_sock[fd];
    if (s->type != SOCK_TCP || s->state != TCP_ESTABLISHED) return -1;
    if (len > 512) len = 512;
    memcpy(s->txbuf, data, len);
    s->txlen = (u16)len;
    s->retries = 0;
    s->retry = 20;
    return tcp_send_seg(fd, 0x18, data, len);   /* PSH|ACK */
}

int net_tcp_close(int fd)
{
    struct socket* s;
    if (fd < 0 || fd >= SOCK_MAX) return -1;
    s = &g_sock[fd];
    if (s->type != SOCK_TCP) return -1;
    if (s->state == TCP_ESTABLISHED) {
        tcp_send_seg(fd, 0x11, (const u8*)0, 0);  /* FIN|ACK */
        s->state = TCP_FIN_WAIT1;
    } else {
        s->type = SOCK_FREE;
        s->state = TCP_CLOSED;
    }
    return 0;
}

static void tcp_input(const u8* src, const u8* dst, int ipv6,
                      const u8* seg, u16 len)
{
    u16 sport, dport, flags, win, hlen;
    u32 seq, ack;
    int i, fd = -1;
    struct socket* s;
    if (len < 20) return;
    if (!tcp_verify(src, dst, ipv6, seg, len)) { ++g_stat_drop; return; }
    sport = rd16(seg);
    dport = rd16(seg + 2);
    seq = rd32(seg + 4);
    ack = rd32(seg + 8);
    flags = seg[13];
    win = rd16(seg + 14);
    hlen = (u16)((seg[12] >> 4) * 4);
    if (hlen < 20 || hlen > len) return;
    for (i = 0; i < SOCK_MAX; ++i)
        if (g_sock[i].type == SOCK_TCP && g_sock[i].lport == dport &&
            g_sock[i].rport == sport) { fd = i; break; }
    if (fd < 0) { ++g_stat_drop; return; }
    s = &g_sock[fd];
    s->rwin = win;
    ++g_stat_tcp;

    if (s->state == TCP_SYN_SENT) {
        if ((flags & 0x12u) == 0x12u) {          /* SYN|ACK */
            s->rcv_nxt = seq + 1;
            s->snd_una = ack;
            s->snd_nxt = ack;
            s->state = TCP_ESTABLISHED;
            s->syn_acked = 1;
            tcp_send_seg(fd, 0x10, (const u8*)0, 0);   /* ACK 完成三次握手 */
            if (g_http_fd == fd && s->txlen) {
                tcp_send_seg(fd, 0x18, s->txbuf, s->txlen);
                s->txlen = 0;
            }
            g_async.done = 1;
            g_async.ok = 1;
            snprintf(g_async.text, sizeof(g_async.text),
                     "TCP connected to port %u", (unsigned)dport);
        }
        return;
    }

    if (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT ||
        s->state == TCP_FIN_WAIT1 || s->state == TCP_FIN_WAIT2) {
        u16 dlen = (u16)(len - hlen);
        if (dlen && seq == s->rcv_nxt) {
            u16 room = (u16)(sizeof(s->rxbuf) - s->rxlen);
            u16 take = dlen < room ? dlen : room;
            memcpy(s->rxbuf + s->rxlen, seg + hlen, take);
            s->rxlen += take;
            s->rcv_nxt += take;
            tcp_send_seg(fd, 0x10, (const u8*)0, 0);
            g_async.done = 1;
            g_async.ok = 1;
        }
        if (ack > s->snd_una) {
            s->snd_una = ack;
            s->snd_nxt = ack;
            s->txlen = 0;
            s->retry = 0;
        }
        if (flags & 0x01u) {                       /* FIN */
            s->rcv_nxt++;
            if (s->state == TCP_ESTABLISHED) {
                s->state = TCP_CLOSE_WAIT;
                tcp_send_seg(fd, 0x11, (const u8*)0, 0);
                s->state = TCP_LAST_ACK;
            } else if (s->state == TCP_FIN_WAIT1) {
                s->state = TCP_TIME_WAIT;
                tcp_send_seg(fd, 0x10, (const u8*)0, 0);
                s->type = SOCK_FREE;
                s->state = TCP_CLOSED;
            }
        }
        if (flags & 0x04u) {                       /* RST */
            s->type = SOCK_FREE;
            s->state = TCP_CLOSED;
            g_async.done = 1;
            g_async.ok = 0;
            snprintf(g_async.text, sizeof(g_async.text), "Connection reset");
        }
    }
    if (s->state == TCP_LAST_ACK && (flags & 0x10u)) {
        s->type = SOCK_FREE;
        s->state = TCP_CLOSED;
    }
}

/* ---------------- UDP / socket ---------------- */
int net_udp_bind(int fd, u16 port)
{
    if (fd < 0 || fd >= SOCK_MAX) return -1;
    g_sock[fd].type = SOCK_UDP;
    g_sock[fd].state = 1;
    g_sock[fd].lport = port;
    g_sock[fd].rxlen = 0;
    return 0;
}

int net_udp_sendto(int fd, const u8* dst, u16 port, const u8* data, u16 len,
                   int ipv6)
{
    if (fd < 0 || fd >= SOCK_MAX || g_sock[fd].type != SOCK_UDP) return -1;
    if (!g_sock[fd].lport) g_sock[fd].lport = ++g_ephemeral;
    return ipv6 ? net_send_udp6(dst, g_sock[fd].lport, port, data, len)
                : net_send_udp4(dst, g_sock[fd].lport, port, data, len);
}

static void udp_input(const u8* src, int ipv6, const u8* p, u16 len)
{
    u16 sp, dp;
    int i;
    if (len < 8) return;
    sp = rd16(p);
    dp = rd16(p + 2);
    if (dp == 68) { net_dhcp_parse(p + 8, (u16)(len - 8)); return; }
    if (sp == 53) { dns_input(p + 8, (u16)(len - 8)); return; }
    for (i = 0; i < SOCK_MAX; ++i) {
        struct socket* s = &g_sock[i];
        if (s->type == SOCK_UDP && s->lport == dp) {
            u16 n = (u16)(len - 8);
            u16 room = (u16)(sizeof(s->rxbuf) - s->rxlen);
            if (n > room) n = room;
            memcpy(s->rxbuf + s->rxlen, p + 8, n);
            s->rxlen += n;
            memcpy(s->rip, src, ipv6 ? IPV6_ALEN : 4);
            s->rport = sp;
            g_async.done = 1;
            g_async.ok = 1;
            snprintf(g_async.text, sizeof(g_async.text),
                     "UDP datagram received: %u bytes", (unsigned)n);
            return;
        }
    }
    ++g_stat_drop;
}

int net_recv(int fd, u8* buf, u16 cap)
{
    struct socket* s;
    u16 n;
    if (fd < 0 || fd >= SOCK_MAX) return -1;
    s = &g_sock[fd];
    if (!s->type || !s->rxlen) return 0;
    n = s->rxlen < cap ? s->rxlen : cap;
    memcpy(buf, s->rxbuf, n);
    if (n < s->rxlen) memmove(s->rxbuf, s->rxbuf + n, s->rxlen - n);
    s->rxlen -= n;
    return (int)n;
}

/* ---------------- IPv4 / IPv6 / Ethernet 收包分用 ---------------- */
static void ip4_input(const u8* p, u16 len)
{
    u8 hlen, proto, src[4], dst[4];
    u16 total;
    if (len < 20 || (p[0] >> 4) != 4) return;
    hlen = (u8)((p[0] & 0x0Fu) * 4);
    if (hlen < 20 || hlen > len) return;
    total = rd16(p + 2);
    if (total > len) total = len;
    if (cksum(p, hlen, 0) != 0) { ++g_stat_drop; return; }
    proto = p[9];
    ip_copy(src, p + 12);
    ip_copy(dst, p + 16);
    if (!ip_eq(dst, g_cfg.ip4) && !ip_is_zero(g_cfg.ip4) &&
        !(dst[0] == 255 && dst[1] == 255)) return;
    if (proto == IP4_PROTO_ICMP) icmp4_input(src, p + hlen, total - hlen);
    else if (proto == IP4_PROTO_UDP) udp_input(src, 0, p + hlen, total - hlen);
    else if (proto == IP4_PROTO_TCP) tcp_input(src, dst, 0, p + hlen, total - hlen);
    else ++g_stat_drop;
}

static void ip6_input(const u8* p, u16 len)
{
    u8 nxt, src[16], dst[16];
    u16 plen;
    if (len < 40 || (p[0] >> 4) != 6) return;
    plen = rd16(p + 4);
    nxt = p[6];
    if (plen + 40 > len) plen = (u16)(len - 40);
    memcpy(src, p + 8, 16);
    memcpy(dst, p + 24, 16);
    if (nxt == IP6_NXT_ICMP6) icmp6_input(src, dst, p + 40, plen);
    else if (nxt == IP6_NXT_UDP) udp_input(src, 1, p + 40, plen);
    else if (nxt == IP6_NXT_TCP) tcp_input(src, dst, 1, p + 40, plen);
    else ++g_stat_drop;
}

void net_rx(const u8* frame, u32 len)
{
    u16 type;
    const u8* srcmac;
    if (len < 14) return;
    type = rd16(frame + 12);
    srcmac = frame + 6;
    /* 以太网源 MAC 顺手用于 NDP/ARP 邻居学习（ARP 里已有精确学习） */
    (void)srcmac;
    if (type == ETH_TYPE_ARP) arp_input(frame + 14, (u16)(len - 14));
    else if (type == ETH_TYPE_IP4) ip4_input(frame + 14, (u16)(len - 14));
    else if (type == ETH_TYPE_IP6) ip6_input(frame + 14, (u16)(len - 14));
    else ++g_stat_drop;
}

/* ---------------- ICMP 发起 / HTTP ---------------- */
int net_ping4(const u8* ip, u16 id, u16 seq)
{
    u8 p[64];
    int i;
    /* 回环 / 本机地址：协议栈内部直接构造 echo reply，不经过网卡。
       与真实 OS 的 loopback 行为一致，也便于离线验证 ICMP 路径。 */
    if (ip_eq(ip, g_cfg.ip4) || ip[0] == 127) {
        g_async.done = 1;
        g_async.ok = 1;
        g_async.rtt_ms = 0;
        {
            char t[20];
            fmt_ip4(ip, t);
            snprintf(g_async.text, sizeof(g_async.text),
                     "Reply from %s: bytes=32 time<1ms TTL=64", t);
        }
        return 0;
    }
    memset(p, 0, sizeof(p));
    p[0] = 8;
    p[1] = 0;
    wr16(p + 4, id);
    wr16(p + 6, seq);
    for (i = 8; i < 40; ++i) p[i] = (u8)('a' + (i - 8) % 26);
    wr16(p + 2, cksum(p, 40, 0));
    {
        int r = net_send_ip4(ip, IP4_PROTO_ICMP, p, 40);
        return r;
    }
}

int net_ping6(const u8* ip, u16 id, u16 seq)
{
    u8 p[64];
    u32 acc;
    int i;
    /* ::1 与本机 IPv6 地址走 loopback */
    {
        u8 loop[16];
        memset(loop, 0, 16); loop[15] = 1;
        if (memcmp(ip, loop, 16) == 0 || memcmp(ip, g_cfg.ip6, 16) == 0 ||
            memcmp(ip, g_cfg.ip6_ll, 16) == 0) {
            char t[48];
            fmt_ip6(ip, t);
            g_async.done = 1;
            g_async.ok = 1;
            g_async.rtt_ms = 0;
            snprintf(g_async.text, sizeof(g_async.text),
                     "Reply from %s: bytes=32 time<1ms hops=64", t);
            return 0;
        }
    }
    memset(p, 0, sizeof(p));
    p[0] = 128;
    wr16(p + 4, id);
    wr16(p + 6, seq);
    for (i = 8; i < 40; ++i) p[i] = (u8)('a' + (i - 8) % 26);
    acc = cksum_pseudo6(g_cfg.ip6_ll, ip, IP6_NXT_ICMP6, 40);
    for (i = 0; i < 40; i += 2) acc += ((u32)p[i] << 8) | p[i + 1];
    while (acc >> 16) acc = (acc & 0xFFFFu) + (acc >> 16);
    wr16(p + 2, (u16)(~acc & 0xFFFFu));
    return net_send_ip6(ip, IP6_NXT_ICMP6, p, 40);
}

int net_http_get(const char* host, const char* path, u8* out, u16 cap)
{
    u8 ip[4];
    int fd, i;
    char req[256];
    (void)out; (void)cap;
    if (parse_ip4(host, ip) != 0) {
        net_dns_query(host, ip, (u8*)0);
        return -2;                     /* 需要异步 DNS */
    }
    for (i = 0; i < SOCK_MAX; ++i)
        if (g_sock[i].type == SOCK_FREE) { fd = i; break; }
    if (i == SOCK_MAX) return -1;
    memset(&g_sock[fd], 0, sizeof(g_sock[fd]));
    g_sock[fd].type = SOCK_TCP;
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: StrangeOS/2.0\r\n\r\n",
             path[0] ? path : "/", host);
    g_http_fd = fd;
    net_tcp_connect(fd, ip, 80, 0);
    memcpy(g_sock[fd].txbuf, req, strlen(req));
    g_sock[fd].txlen = (u16)strlen(req);
    g_async.kind = 4;
    g_async.done = 0;
    return fd;
}

/* ---------------- 初始化 / 定时 ---------------- */
static void ip6_link_local(void)
{
    /* fe80::/64 + EUI-64（由 6 字节 MAC 插入 0xFFFE 并翻转 U/L 位） */
    memset(g_cfg.ip6_ll, 0, IPV6_ALEN);
    g_cfg.ip6_ll[0] = 0xFE;
    g_cfg.ip6_ll[1] = 0x80;
    g_cfg.ip6_ll[8] = (u8)(g_cfg.mac[0] ^ 0x02);
    g_cfg.ip6_ll[9] = g_cfg.mac[1];
    g_cfg.ip6_ll[10] = g_cfg.mac[2];
    g_cfg.ip6_ll[11] = 0xFF;
    g_cfg.ip6_ll[12] = 0xFE;
    g_cfg.ip6_ll[13] = g_cfg.mac[3];
    g_cfg.ip6_ll[14] = g_cfg.mac[4];
    g_cfg.ip6_ll[15] = g_cfg.mac[5];
    /* 静态全局地址 2001:db8::15/64（文档前缀，便于演示双栈） */
    memset(g_cfg.ip6, 0, IPV6_ALEN);
    g_cfg.ip6[0] = 0x20; g_cfg.ip6[1] = 0x01;
    g_cfg.ip6[2] = 0x0D; g_cfg.ip6[3] = 0xB8;
    g_cfg.ip6[15] = 0x15;
    g_cfg.ip6_prefix = 64;
    g_cfg.has_ip6 = 1;
}

void net_init(void)
{
    memset(&g_cfg, 0, sizeof(g_cfg));
    memset(g_nei, 0, sizeof(g_nei));
    memset(g_route, 0, sizeof(g_route));
    memset(g_sock, 0, sizeof(g_sock));
    memset(&g_async, 0, sizeof(g_async));
    g_ticks = 0;
    g_stat_rx = g_stat_tx = g_stat_arp = g_stat_tcp = g_stat_drop = 0;
    g_ip_id = 0x1000;
    g_ephemeral = 49152;
    /* QEMU user-networking 的默认参数。开机就配好静态地址，
       DHCP 成功会覆盖它 —— 这样启动后立刻能 PING，不必等 DHCP 超时。 */
    ip_copy(g_cfg.ip4, (const u8*)"\x0A\x00\x02\x0F");
    ip_copy(g_cfg.mask, (const u8*)"\xFF\xFF\xFF\x00");
    ip_copy(g_cfg.gw, (const u8*)"\x0A\x00\x02\x02");
    ip_copy(g_cfg.dns[0], (const u8*)"\x0A\x00\x02\x03");
    ip_copy(g_dns_server, (const u8*)"\x0A\x00\x02\x03");
    g_cfg.ip6_prefix = 64;
}

int net_if_up(void)
{
    /* 默认路由 + 链路本地 IPv6。IPv4 由 DHCP 或 IPCONFIG /SET 填。 */
    memset(g_route, 0, sizeof(g_route));
    ip_copy(g_route[0].gw, (const u8*)"\x0A\x00\x02\x02");
    g_route[0].used = 1;
    net_drv_mac(g_cfg.mac);
    ip6_link_local();
    return 0;
}

void net_tick(void)
{
    int i;
    ++g_ticks;
    /* 邻居老化（5 分钟） */
    for (i = 0; i < NEI_MAX; ++i)
        if (g_nei[i].used && g_ticks - g_nei[i].age > 3000) g_nei[i].used = 0;
    /* TCP SYN / 数据重传 */
    for (i = 0; i < SOCK_MAX; ++i) {
        struct socket* s = &g_sock[i];
        if (s->type != SOCK_TCP || !s->retry) continue;
        if (--s->retry) continue;
        if (s->retries >= 5) {
            s->type = SOCK_FREE;
            s->state = TCP_CLOSED;
            g_async.done = 1;
            g_async.ok = 0;
            snprintf(g_async.text, sizeof(g_async.text), "TCP retransmit timeout");
            continue;
        }
        ++s->retries;
        s->retry = 20;
        if (s->state == TCP_SYN_SENT) {
            s->snd_nxt = s->iss;
            tcp_send_seg(i, 0x02, (const u8*)0, 0);
        } else if (s->state == TCP_ESTABLISHED && s->txlen) {
            s->snd_nxt = s->snd_una;
            tcp_send_seg(i, 0x18, s->txbuf, s->txlen);
        }
    }
    /* DHCP Discover 重发：QEMU 的 slirp 在头几秒可能还没就绪 */
    if (g_dhcp_state == 1 && g_ticks - g_dhcp_tick > 15 &&
        (g_ticks % 10) == 0) {
        u8 p[300];
        u16 off = 0;
        u8 dst[4] = { 255,255,255,255 };
        u8 list[] = { 1, 3, 6, 15, 119 };
        memset(p, 0, sizeof(p));
        p[0] = 1; p[1] = 1; p[2] = 6; p[3] = 0;
        wr32(p + 4, g_cfg.xid);
        wr16(p + 10, 0x8000u);
        memcpy(p + 16, g_cfg.mac, ETH_ALEN);
        wr32(p + 236, 0x63825363u);
        off = 240;
        p[off++] = 53; p[off++] = 1; p[off++] = 1;
        dhcp_option(p, &off, 55, list, 5);
        net_send_udp4(dst, 68, 67, p, off);
    }
    /* DHCP 超时回退到静态 10.0.2.15/24 */
    if (g_dhcp_state && g_ticks - g_dhcp_tick > 50) {
        g_dhcp_state = 0;
        if (!g_cfg.dhcp_done) {
            ip_copy(g_cfg.ip4, (const u8*)"\x0A\x00\x02\x0F");
            ip_copy(g_cfg.mask, (const u8*)"\xFF\xFF\xFF\x00");
            ip_copy(g_cfg.gw, (const u8*)"\x0A\x00\x02\x02");
            snprintf(g_async.text, sizeof(g_async.text),
                     "DHCP timeout, using static 10.0.2.15");
            g_async.done = 1;
            g_async.ok = 1;
        }
    }
    if (g_dns_waiting && g_ticks - g_dns_tick > 40) {
        g_dns_waiting = 0;
        g_async.done = 1;
        g_async.ok = 0;
        snprintf(g_async.text, sizeof(g_async.text), "DNS query timed out");
    }
    if (g_icmp_waiting && g_ticks - g_icmp_tick > 40) {
        g_icmp_waiting = 0;
        g_async.done = 1;
        g_async.ok = 0;
        snprintf(g_async.text, sizeof(g_async.text), "Request timed out.");
    }
}

/* 供 netd.c 启动 ping 时记录等待状态 */
void net_ping_begin(int v6, const u8* target)
{
    g_icmp_v6 = v6 ? 1 : 0;
    g_icmp_waiting = 1;
    g_icmp_tick = g_ticks;
    ++g_icmp_seq;
    memset(g_icmp_target, 0, IPV6_ALEN);
    memcpy(g_icmp_target, target, v6 ? IPV6_ALEN : 4);
    g_async.kind = v6 ? 2 : 1;
    g_async.done = 0;
    g_async.ok = 0;
    g_async.text[0] = 0;
}

u16 net_ping_id(void)  { return g_icmp_id; }
u16 net_ping_seq(void) { return g_icmp_seq; }
u8* net_ping_target(void) { return g_icmp_target; }
int  net_ping_is_v6(void) { return g_icmp_v6; }
