/*
 * netd.c -> NETD.ELF —— 用户态网卡驱动 + TCP/IP 协议栈服务（EP_NET）
 *
 * 单一 SYS_IPC_RECV(EP_NET, &m) 主循环，同时接收：
 *   - MSG_IRQ_NET    内核转发的网卡中断
 *   - MSG_NET_TICK   内核 PIT 每 100 ms 的时钟（重传 / ARP 老化 / DHCP）
 *   - MSG_NET_*      shell 发来的同步请求（必须回复）
 *
 * 网络是异步的：PING / NSLOOKUP / CONNECT / HTTPGET 这类命令先发起报文，
 * 回复要等对方应答或超时。请求挂起在 g_pending 上，事件到达后再 reply。
 * shell 那边用 SYS_IPC_CALL 阻塞等待，因此一次只允许一个挂起请求。
 */
#include "net.h"
#include "datetime.h"

#define REPLY_MAX   480

struct pending {
    u32  active;
    u32  from;
    u32  kind;                      /* 与 MSG_NET_* 相同 */
    u32  deadline;                  /* tick 截止 */
    u16  fd;
    u8   want_more;
    char host[64];
    char path[96];
};

static struct pending g_pend;
static char g_reply[REPLY_MAX];
static int  g_drv_ok;
static u16  g_local_port = 50000;

/* 二进制 DNS（MSG_NET_DNSBIN）的独立挂起槽：下载器 worker 需要拿到 4 字节
   IP 回填，而不是文本。与 g_pend 分离，避免和 ping/http/nslookup 抢单例。 */
static u32 g_dnsbin_from;
static u32 g_dnsbin_waiting;
static u32 g_dnsbin_deadline;

/* 服务通知：不直接 printf 上屏，交给内核通知缓冲，用户用 notice 命令查看 */
static void net_notice(const char* s)
{
    int n = 0;
    while (s[n] && n < 200) ++n;
    sys_call2(SYS_NOTICE_PUSH, (u64)s, (u64)n);
}

static int atoi_simple(const char* s)
{
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; ++s; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
    return neg ? -v : v;
}

static void pkt_init(struct ipc_msg* m)
{
    u8* p = (u8*)m;
    u32 i;
    for (i = 0; i < (u32)IPC_MSG_SIZE; ++i) p[i] = 0;
}

static void send_reply(u32 from, i64 ret)
{
    struct ipc_msg m;
    u32 n = (u32)strlen(g_reply);
    if (n >= IPC_DATA_MAX) n = IPC_DATA_MAX - 1;
    pkt_init(&m);
    m.len = n;
    if (n) memcpy(m.data, g_reply, n);
    m.data[n] = 0;
    m.ret = ret;
    sys_call2(SYS_IPC_REPLY, from, (u64)&m);
}

static void str_append(char* d, u32 cap, const char* s)
{
    u32 a = (u32)strlen(d), b = (u32)strlen(s);
    if (a + b + 1 > cap) b = cap - a - 1;
    if (b) memcpy(d + a, s, b);
    d[a + b] = 0;
}

static void p_set(const char* s)
{
    u32 n = (u32)strlen(s);
    if (n >= REPLY_MAX) n = REPLY_MAX - 1;
    memcpy(g_reply, s, n);
    g_reply[n] = 0;
}

/* ---------------- 命令实现 ---------------- */
static void cmd_info(void)
{
    char ip[20], mask[20], gw[20], dns[20], mac[24], ip6[48], ll[48];
    fmt_ip4(g_cfg.ip4, ip);
    fmt_ip4(g_cfg.mask, mask);
    fmt_ip4(g_cfg.gw, gw);
    fmt_ip4(g_cfg.dns[0], dns);
    fmt_mac(g_cfg.mac, mac);
    fmt_ip6(g_cfg.ip6, ip6);
    fmt_ip6(g_cfg.ip6_ll, ll);
    snprintf(g_reply, REPLY_MAX,
        "Windows IP Configuration\r\n\r\n"
        "   Ethernet adapter e1000:\r\n\r\n"
        "   Physical Address. . . . . : %s\r\n"
        "   DHCP Enabled. . . . . . . : %s\r\n"
        "   IPv4 Address. . . . . . . : %s\r\n"
        "   Subnet Mask . . . . . . . : %s\r\n"
        "   Default Gateway . . . . . : %s\r\n"
        "   DNS Servers . . . . . . . : %s\r\n"
        "   IPv6 Address. . . . . . . : %s/%u\r\n"
        "   Link-local IPv6 Address . : %s\r\n"
        "   Driver  . . . . . . . . . : Intel PRO/1000 MT (ring3)\r\n"
        "   Stack . . . . . . . . . . : IPv4 + IPv6 / TCP + UDP / ICMP + ARP + NDP\r\n"
        "   RX / TX / ARP / TCP . . . : %u / %u / %u / %u (dropped %u)\r\n",
        mac, g_cfg.dhcp_done ? "Yes" : "No (static)",
        g_cfg.ip4[0] ? ip : "0.0.0.0", mask, gw, dns,
        ip6, (unsigned)g_cfg.ip6_prefix, ll,
        (unsigned)g_stat_rx, (unsigned)g_stat_tx, (unsigned)g_stat_arp,
        (unsigned)g_stat_tcp, (unsigned)g_stat_drop);
}

static void cmd_arp(void)
{
    int i, n = 0;
    char ip[20], mac[24];
    p_set("ARP / IPv6 Neighbor Cache\r\n\r\n"
          "  Internet Address      Physical Address      Type\r\n");
    for (i = 0; i < NEI_MAX; ++i) {
        if (!g_nei[i].used) continue;
        if (!ip_is_zero(g_nei[i].ip4)) {
            fmt_ip4(g_nei[i].ip4, ip);
            fmt_mac(g_nei[i].mac, mac);
            str_append(g_reply, REPLY_MAX, "  ");
            str_append(g_reply, REPLY_MAX, ip);
            str_append(g_reply, REPLY_MAX, "            ");
            str_append(g_reply, REPLY_MAX, mac);
            str_append(g_reply, REPLY_MAX, "   dynamic\r\n");
            ++n;
        }
    }
    if (!n) str_append(g_reply, REPLY_MAX, "  (empty)\r\n");
}

static void cmd_route(void)
{
    int i;
    char net[20], mask[20], gw[20];
    p_set("IPv4 Route Table\r\n\r\n"
          "  Network Destination   Netmask          Gateway       Metric\r\n");
    for (i = 0; i < ROUTE_MAX; ++i) {
        if (!g_route[i].used) continue;
        fmt_ip4(g_route[i].net, net);
        fmt_ip4(g_route[i].mask, mask);
        fmt_ip4(g_route[i].gw, gw);
        str_append(g_reply, REPLY_MAX, "  0.0.0.0                0.0.0.0        ");
        str_append(g_reply, REPLY_MAX, gw);
        str_append(g_reply, REPLY_MAX, "       10\r\n");
    }
    {
        char a[48];
        fmt_ip6(g_cfg.ip6_ll, a);
        str_append(g_reply, REPLY_MAX, "\r\nIPv6 Route Table\r\n  fe80::/64 -> link\r\n  2001:db8::/64 -> link\r\n  default -> fe80::1\r\n");
    }
}

static void cmd_stat(void)
{
    int i;
    char p[32];
    static const char* const ST[] = {
        "CLOSED", "SYN_SENT", "ESTABLISHED", "FIN_WAIT1", "FIN_WAIT2",
        "CLOSE_WAIT", "LAST_ACK", "TIME_WAIT", "LISTEN" };
    p_set("Active Connections\r\n\r\n"
          "  Proto  Local Port   Remote Port   State         fd\r\n");
    for (i = 0; i < SOCK_MAX; ++i) {
        struct socket* s = &g_sock[i];
        if (!s->type) continue;
        snprintf(p, sizeof(p), "  %-5s  %-11u  %-12u  %-13s %d\r\n",
                 s->type == SOCK_TCP ? "TCP" : "UDP",
                 (unsigned)s->lport, (unsigned)s->rport,
                 ST[s->state <= TCP_LISTEN ? s->state : 0], i);
        str_append(g_reply, REPLY_MAX, p);
    }
}

/* 解析 "host[:port]" / 命令参数：把首个空白之后的词依次取出 */
static int next_arg(const char* s, char* out, u32 cap)
{
    u32 i = 0;
    while (*s && isspace((u8)*s)) ++s;
    while (*s && !isspace((u8)*s) && i + 1 < cap) out[i++] = *s++;
    out[i] = 0;
    return i ? 0 : -1;
}

static const char* skip_arg(const char* s)
{
    while (*s && isspace((u8)*s)) ++s;
    while (*s && !isspace((u8)*s)) ++s;
    while (*s && isspace((u8)*s)) ++s;
    return s;
}

static int host_to_ip(const char* host, u8 out[IPV6_ALEN], int* is6)
{
    u8 v4[4];
    *is6 = 0;
    if (parse_ip4(host, v4) == 0) {
        memset(out, 0, IPV6_ALEN);
        memcpy(out, v4, 4);
        return 0;
    }
    if (parse_ip6(host, out) == 0) { *is6 = 1; return 0; }
    return -1;                      /* 需要 DNS */
}

static void cmd_ping(struct ipc_msg* m, int v6)
{
    char host[64];
    u8 target[IPV6_ALEN];
    int is6;
    const char* arg = (const char*)m->data;
    if (next_arg(arg, host, sizeof(host)) != 0) {
        p_set("Usage: PING <host|ip>  /  PING6 <host|ipv6>\r\n");
        send_reply(m->from, -1);
        return;
    }
    if (host_to_ip(host, target, &is6) != 0) {
        /* 域名需要异步 DNS，这里用 g_async.text 提示 */
        u8 tmp[4];
        if (net_dns_query(host, tmp, (u8*)0) >= 0) {
            p_set("Resolving host via DNS... use NSLOOKUP first.\r\n");
        } else {
            p_set("Ping request could not find host.\r\n");
        }
        send_reply(m->from, -1);
        return;
    }
    if (v6 && !is6) {
        p_set("PING6 requires an IPv6 address.\r\n");
        send_reply(m->from, -1);
        return;
    }
    net_ping_begin(is6, target);
    if (is6) net_ping6(target, net_ping_id(), net_ping_seq());
    else     net_ping4(target, net_ping_id(), net_ping_seq());
    /* 挂起等应答 */
    g_pend.active = 1;
    g_pend.from = m->from;
    g_pend.kind = v6 ? MSG_NET_PING : MSG_NET_PING;
    g_pend.deadline = g_ticks + 45;
    strncpy(g_pend.host, host, sizeof(g_pend.host) - 1);
    g_pend.host[sizeof(g_pend.host) - 1] = 0;
    {
        char t[48];
        char line[128];
        if (is6) fmt_ip6(target, t); else fmt_ip4(target, t);
        snprintf(line, sizeof(line), "\r\nPinging %s [%s] with 32 bytes of data:\r\n",
                 host, t);
        p_set(line);
        g_pend.want_more = 1;
    }
}

static void cmd_dns(struct ipc_msg* m)
{
    char name[64];
    if (next_arg((const char*)m->data, name, sizeof(name)) != 0) {
        p_set("Usage: NSLOOKUP <name>\r\n");
        send_reply(m->from, -1);
        return;
    }
    {
        u8 out4[4], out6[IPV6_ALEN];
        int r = net_dns_query(name, out4, out6);
        if (r == 0) {
            char ip[20];
            fmt_ip4(out4, ip);
            snprintf(g_reply, REPLY_MAX,
                     "Name:    %s\r\nAddress:  %s\r\n", name, ip);
            send_reply(m->from, 0);
            return;
        }
        if (r < 0 && !net_dns_pending()) {
            p_set("DNS: malformed hostname or no route\r\n");
            send_reply(m->from, -1);
            return;
        }
    }
    g_pend.active = 1;
    g_pend.from = m->from;
    g_pend.kind = MSG_NET_DNS;
    g_pend.deadline = g_ticks + 45;
    p_set("");
}

static void cmd_setip(struct ipc_msg* m)
{
    char a[24], b[24], c[24];
    const char* s = (const char*)m->data;
    if (next_arg(s, a, sizeof(a)) != 0) {
        p_set("Usage: IPCONFIG /SET <ip> <mask> <gateway>\r\n");
        send_reply(m->from, -1);
        return;
    }
    s = skip_arg(s);
    if (next_arg(s, b, sizeof(b)) != 0) { b[0] = 0; }
    s = skip_arg(s);
    if (next_arg(s, c, sizeof(c)) != 0) { c[0] = 0; }
    if (parse_ip4(a, g_cfg.ip4) != 0) {
        p_set("Invalid IPv4 address.\r\n");
        send_reply(m->from, -1);
        return;
    }
    if (b[0]) parse_ip4(b, g_cfg.mask);
    if (c[0]) parse_ip4(c, g_cfg.gw);
    if (ip_is_zero(g_cfg.mask)) ip_copy(g_cfg.mask, (const u8*)"\xFF\xFF\xFF\x00");
    g_route[0].used = 1;
    ip_copy(g_route[0].gw, g_cfg.gw);
    g_cfg.dhcp_done = 0;
    {
        char ip[20];
        fmt_ip4(g_cfg.ip4, ip);
        snprintf(g_reply, REPLY_MAX,
                 "IPv4 address set to %s (static).\r\n", ip);
    }
    send_reply(m->from, 0);
}

static int alloc_fd(void)
{
    int i;
    for (i = 0; i < SOCK_MAX; ++i)
        if (g_sock[i].type == SOCK_FREE) return i;
    return -1;
}

static void cmd_socket(struct ipc_msg* m)
{
    char proto[16], port[16];
    const char* s = (const char*)m->data;
    int fd;
    u16 p;
    if (next_arg(s, proto, sizeof(proto)) != 0) {
        p_set("Usage: SOCKET <TCP|UDP> <port>\r\n");
        send_reply(m->from, -1);
        return;
    }
    s = skip_arg(s);
    if (next_arg(s, port, sizeof(port)) != 0) port[0] = 0;
    fd = alloc_fd();
    if (fd < 0) {
        p_set("No free socket.\r\n");
        send_reply(m->from, -1);
        return;
    }
    memset(&g_sock[fd], 0, sizeof(g_sock[fd]));
    p = (u16)(port[0] ? (u16)atoi_simple(port) : g_local_port++);
    if (strcasecmp(proto, "TCP") == 0) {
        g_sock[fd].type = SOCK_TCP;
        g_sock[fd].state = TCP_CLOSED;
        g_sock[fd].lport = p;
    } else {
        net_udp_bind(fd, p);
    }
    snprintf(g_reply, REPLY_MAX, "Socket %d created (%s, port %u).\r\n",
             fd, g_sock[fd].type == SOCK_TCP ? "TCP" : "UDP", (unsigned)p);
    send_reply(m->from, fd);
}

static void cmd_connect(struct ipc_msg* m)
{
    char fds[16], host[64], port[16];
    const char* s = (const char*)m->data;
    int fd, is6;
    u8 dst[IPV6_ALEN];
    u16 p;
    if (next_arg(s, fds, sizeof(fds)) != 0) {
        p_set("Usage: CONNECT <fd> <host> <port>\r\n");
        send_reply(m->from, -1);
        return;
    }
    s = skip_arg(s);
    if (next_arg(s, host, sizeof(host)) != 0) host[0] = 0;
    s = skip_arg(s);
    if (next_arg(s, port, sizeof(port)) != 0) port[0] = 0;
    fd = atoi_simple(fds);
    p = (u16)(port[0] ? atoi_simple(port) : 80);
    if (fd < 0 || fd >= SOCK_MAX || g_sock[fd].type != SOCK_TCP) {
        p_set("CONNECT requires a TCP socket fd.\r\n");
        send_reply(m->from, -1);
        return;
    }
    if (host_to_ip(host, dst, &is6) != 0) {
        u8 tmp[4];
        net_dns_query(host, tmp, (u8*)0);
        p_set("Host must be an IP address (use NSLOOKUP for names).\r\n");
        send_reply(m->from, -1);
        return;
    }
    net_tcp_connect(fd, dst, p, is6);
    g_pend.active = 1;
    g_pend.from = m->from;
    g_pend.kind = MSG_NET_CONNECT;
    g_pend.deadline = g_ticks + 60;
    g_pend.fd = (u16)fd;
    p_set("");
}

static void cmd_send(struct ipc_msg* m)
{
    char fds[16];
    const char* s = (const char*)m->data;
    const char* text;
    int fd, n;
    if (next_arg(s, fds, sizeof(fds)) != 0) {
        p_set("Usage: SEND <fd> <text>\r\n");
        send_reply(m->from, -1);
        return;
    }
    fd = atoi_simple(fds);
    text = skip_arg(s);
    n = (int)strlen(text);
    if (n > 256) n = 256;
    if (fd < 0 || fd >= SOCK_MAX || !g_sock[fd].type) {
        p_set("Invalid socket fd.\r\n");
        send_reply(m->from, -1);
        return;
    }
    if (g_sock[fd].type == SOCK_TCP) {
        int r = net_tcp_send(fd, (const u8*)text, (u16)n);
        if (r < 0) { p_set("TCP not connected.\r\n"); send_reply(m->from, -1); return; }
        snprintf(g_reply, REPLY_MAX, "Sent %d bytes over TCP.\r\n", n);
    } else {
        u8 dst[4];
        ip_copy(dst, g_sock[fd].rip);
        if (ip_is_zero(dst)) ip_copy(dst, g_cfg.gw);
        net_udp_sendto(fd, dst, g_sock[fd].rport ? g_sock[fd].rport : 7,
                       (const u8*)text, (u16)n, 0);
        snprintf(g_reply, REPLY_MAX, "Sent %d bytes over UDP.\r\n", n);
    }
    send_reply(m->from, n);
}

static void cmd_recv(struct ipc_msg* m)
{
    char fds[16];
    int fd, n;
    u8 buf[256];
    next_arg((const char*)m->data, fds, sizeof(fds));
    fd = atoi_simple(fds);
    if (fd < 0 || fd >= SOCK_MAX) {
        p_set("Usage: RECV <fd>\r\n");
        send_reply(m->from, -1);
        return;
    }
    n = net_recv(fd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        p_set("(no data yet)\r\n");
        send_reply(m->from, 0);
        return;
    }
    buf[n] = 0;
    snprintf(g_reply, REPLY_MAX, "%s", (char*)buf);
    send_reply(m->from, n);
}

static void cmd_close(struct ipc_msg* m)
{
    char fds[16];
    int fd;
    next_arg((const char*)m->data, fds, sizeof(fds));
    fd = atoi_simple(fds);
    if (fd < 0 || fd >= SOCK_MAX) {
        p_set("Usage: CLOSE <fd>\r\n");
        send_reply(m->from, -1);
        return;
    }
    if (g_sock[fd].type == SOCK_TCP) net_tcp_close(fd);
    else { g_sock[fd].type = SOCK_FREE; }
    snprintf(g_reply, REPLY_MAX, "Socket %d closed.\r\n", fd);
    send_reply(m->from, 0);
}

static void cmd_http(struct ipc_msg* m)
{
    char host[64], path[96];
    const char* s = (const char*)m->data;
    int fd;
    if (next_arg(s, host, sizeof(host)) != 0) {
        p_set("Usage: HTTPGET <host-ip> <path>\r\n");
        send_reply(m->from, -1);
        return;
    }
    s = skip_arg(s);
    if (next_arg(s, path, sizeof(path)) != 0) path[0] = 0;
    fd = net_http_get(host, path[0] ? path : "/", (u8*)0, 0);
    if (fd == -2) {
        p_set("HTTPGET needs a literal IPv4 address (DNS is async).\r\n");
        send_reply(m->from, -1);
        return;
    }
    if (fd < 0) {
        p_set("No free socket for HTTP.\r\n");
        send_reply(m->from, -1);
        return;
    }
    g_pend.active = 1;
    g_pend.from = m->from;
    g_pend.kind = MSG_NET_HTTP;
    g_pend.deadline = g_ticks + 80;
    g_pend.fd = (u16)fd;
    strncpy(g_pend.host, host, sizeof(g_pend.host) - 1);
    p_set("");
}

static void cmd_dhcp(struct ipc_msg* m)
{
    int r;
    g_cfg.dhcp_done = 0;
    r = net_dhcp_start();
    if (r < 0) {
        p_set("DHCP discover could not be sent (no ARP entry yet).\r\n");
        send_reply(m->from, -1);
        return;
    }
    g_pend.active = 1;
    g_pend.from = m->from;
    g_pend.kind = MSG_NET_DHCP;
    g_pend.deadline = g_ticks + 60;
    p_set("");
}

/* ---------------- 挂起请求的完成 ---------------- */
static void finish_pending(void)
{
    if (!g_pend.active) return;
    if (!g_async.done) {
        if (g_ticks > g_pend.deadline) {
            g_pend.active = 0;
            p_set("Request timed out.\r\n");
            send_reply(g_pend.from, -1);
        }
        return;
    }
    {
        u32 from = g_pend.from;
        u32 kind = g_pend.kind;
        u16 fd = g_pend.fd;
        u8 was_more = g_pend.want_more;
        char prefix[160];
        strncpy(prefix, g_reply, sizeof(prefix) - 1);
        prefix[sizeof(prefix) - 1] = 0;
        g_pend.active = 0;
        g_pend.want_more = 0;
        if (kind == MSG_NET_HTTP || kind == MSG_NET_CONNECT) {
            int n = net_recv((int)fd, (u8*)g_reply, REPLY_MAX - 1);
            if (n > 0) {
                g_reply[n] = 0;
            } else {
                p_set(g_async.text[0] ? g_async.text : "(no data)\r\n");
            }
            send_reply(from, n >= 0 ? n : -1);
        } else {
            if (was_more && prefix[0]) {
                snprintf(g_reply, REPLY_MAX, "%s%s\r\n", prefix,
                         g_async.text[0] ? g_async.text : "Request timed out.");
            } else {
                snprintf(g_reply, REPLY_MAX, "%s\r\n",
                         g_async.text[0] ? g_async.text : "Request timed out.");
            }
            send_reply(from, g_async.ok ? 0 : -1);
        }
        g_async.done = 0;
        g_async.ok = 0;
        g_async.text[0] = 0;
    }
}

/* 二进制 DNS 挂起的完成检查：DNS 应答到达 g_async（kind==3）后，
   把 4 字节 IP 回填给等待的 worker。在每次 tick 里调用。 */
static void finish_dnsbin(void)
{
    if (!g_dnsbin_waiting) return;
    if (!(g_async.done && g_async.kind == 3)) {
        if (g_ticks > g_dnsbin_deadline) {
            g_dnsbin_waiting = 0;
            send_reply(g_dnsbin_from, -1);
        }
        return;
    }
    {
        struct ipc_msg rep;
        zero_msg(&rep);
        rep.code = MSG_NET_DNSBIN;
        rep.ret = 0;
        rep.data[0] = g_async.addr[0];
        rep.data[1] = g_async.addr[1];
        rep.data[2] = g_async.addr[2];
        rep.data[3] = g_async.addr[3];
        rep.len = 4;
        sys_call2(SYS_IPC_REPLY, g_dnsbin_from, (u64)&rep);
        g_dnsbin_waiting = 0;
        g_async.done = 0;
        g_async.ok = 0;
        g_async.text[0] = 0;
    }
}

/* ---------------- NTP 自动校时 ----------------
 * 开机后自动向默认 NTP 服务器问一次时间，把结果写回内核（SYS_SETTIME），
 * 顺带把 CMOS RTC 也设好。DNS + UDP 都在网络栈里，这里只做编排：
 *   1) 等网络就绪（有 IPv4 地址）
 *   2) 解析 NTP 服务器域名
 *   3) 发 48 字节 NTP 请求，等回包
 *   4) 取「服务器发送时间戳」换算成 Unix 秒，设置系统时钟
 * 失败会按退避节奏重试，最多几次；也可以用 ntp 命令手动触发。 */
#define NTP_PORT        123
#define NTP_EPOCH       2208988800ULL      /* 1900-01-01 -> 1970-01-01 */
#define NTP_MAX_TRY     6
#define NTP_MAX_SRV     4
#define NTP_SRV_FILE    "C:\\ETC\\NTPSRV.TXT"

/* 默认 NTP 服务器：time.baidu.com 打头，后面几个作为兜底。
   也可以在 C:\ETC\NTPSRV.TXT 里每行写一个服务器名覆盖它们。 */
static const char* g_ntp_default[NTP_MAX_SRV] = {
    "time.baidu.com",
    "ntp.aliyun.com",
    "time.windows.com",
    "ntp.ntsc.org.cn",
};
static const char* g_ntp_srv[NTP_MAX_SRV];
static int  g_ntp_srv_n;
static int  g_ntp_srv_idx;

static const char* ntp_server(void);     /* 当前使用的服务器（host 或 host:port） */

static int g_ntp_state;       /* 0=待启动 1=等 DNS 2=等应答 3=完成 */
static int g_ntp_tries;
static u32 g_ntp_next;        /* 下次尝试的 tick */
static u32 g_ntp_deadline;
static int g_ntp_fd = -1;
static char g_ntp_last[64];

static void ntp_apply(u64 unix_t)
{
    int y; unsigned mo, d, h, mi, se;

    sys_call1(SYS_SETTIME, unix_t);
{
        char t[96];
        snprintf(t, sizeof(t), "NTP: clock synced from %s", ntp_server());
        net_notice(t);
    }
    split_local((long long)unix_t, &y, &mo, &d, &h, &mi, &se);
    snprintf(g_ntp_last, sizeof(g_ntp_last),
             "%s synced: %04u-%02u-%02u %02u:%02u:%02u UTC+8",
             ntp_server(), y, mo, d, h, mi, se);
}

/* 从 C:\ETC\NTPSRV.TXT 读服务器列表；读不到就用内置默认表 */
static void ntp_load_servers(void)
{
    static char pool[NTP_MAX_SRV][64];
    int fd, i, n = 0;
    char buf[512];

    if (g_ntp_srv_n) return;          /* 只读一次 */
    fd = (int)sys_open(NTP_SRV_FILE, 0 /* O_RDONLY */);
    if (fd >= 0) {
        i64 r = sys_read(fd, buf, sizeof(buf) - 1);
        sys_close(fd);
        if (r > 0) {
            u32 k = 0;
            buf[r] = 0;
            while (k < (u32)r && n < NTP_MAX_SRV) {
                u32 j = k, len = 0;
                while (j < (u32)r && buf[j] != '\r' && buf[j] != '\n') ++j;
                while (k < j && len < 63) pool[n][len++] = buf[k++];
                pool[n][len] = 0;
                if (len && pool[n][0] != '#' && pool[n][0] != ';') ++n;
                while (k < (u32)r && (buf[k] == '\r' || buf[k] == '\n')) ++k;
            }
        }
    }
    if (!n) {
        for (i = 0; i < NTP_MAX_SRV; ++i) g_ntp_srv[i] = g_ntp_default[i];
        g_ntp_srv_n = NTP_MAX_SRV;
    } else {
        for (i = 0; i < n; ++i) g_ntp_srv[i] = pool[i];
        g_ntp_srv_n = n;
    }
}

static const char* ntp_server(void)
{
    return g_ntp_srv[g_ntp_srv_idx % g_ntp_srv_n];
}

/* 服务器项可以写成 host 或 host:port（端口默认 123） */
static u16 ntp_server_port(const char* item)
{
    const char* c = item;
    u16 port = NTP_PORT;
    while (*c && *c != ':') ++c;
    if (*c == ':') {
        int v = 0;
        ++c;
        while (*c >= '0' && *c <= '9') { v = v * 10 + (*c - '0'); ++c; }
        if (v > 0 && v < 65536) port = (u16)v;
    }
    return port;
}

/* 从服务器项里取出纯主机名（去掉 :port） */
static void ntp_server_host(const char* item, char* out, u32 cap)
{
    u32 k = 0;
    while (item[k] && item[k] != ':' && k + 1 < cap) { out[k] = item[k]; ++k; }
    out[k] = 0;
}

static void ntp_begin(void)
{
    u8 pkt[48];
    u8 ip4[4];

    /* DNS 已经解析好（net_dns_query 返回 0 表示立刻拿到地址） */
    {
        char host[64];
        ntp_server_host(ntp_server(), host, sizeof(host));
        if (net_dns_query(host, ip4, (u8*)0) == 0) goto have_ip;
    }
    {
        if (!net_dns_pending()) {
            {
                char t[96];
                snprintf(t, sizeof(t), "NTP: cannot resolve %s (no DNS route)", ntp_server());
                net_notice(t);
            }
            g_ntp_state = 0;
            g_ntp_next = g_ticks + 60;
            return;
        }
        g_ntp_state = 1;              /* 等异步应答 */
        g_ntp_deadline = g_ticks + 60;
        return;
    }
have_ip:
    {
        int fd = alloc_fd();
        if (fd < 0) return;
        memset(&g_sock[fd], 0, sizeof(g_sock[fd]));
        net_udp_bind(fd, 0);
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = 0x1B;                /* LI=0, VN=4, Mode=3（客户端） */
        net_udp_sendto(fd, ip4, ntp_server_port(ntp_server()), pkt,
                       sizeof(pkt), 0);
        g_ntp_fd = fd;
        g_ntp_state = 2;
        g_ntp_deadline = g_ticks + 60;
    }
}

/* 每 100 ms 的网络 tick 里跑一次 */
static void ntp_poll(void)
{
    if (g_ntp_state == 3) return;
    if (g_ntp_state == 0) {
        if (!ip_is_zero(g_cfg.ip4) && g_ticks >= g_ntp_next) {
            if (g_ntp_tries >= NTP_MAX_TRY) return;
            ++g_ntp_tries;
            ntp_load_servers();
            ntp_begin();
        }
        return;
    }
    if (g_ntp_state == 1) {
        if (g_async.done && g_async.kind == 3) {
            u8 ip4[4];
            char host[64];
            memcpy(ip4, g_async.addr, 4);
            ntp_server_host(ntp_server(), host, sizeof(host));
            g_async.done = 0;
            g_async.ok = 0;
            g_async.text[0] = 0;
            {
                u8 pkt[48];
                int fd = alloc_fd();
                if (fd < 0) { g_ntp_state = 0; g_ntp_next = g_ticks + 60; return; }
                memset(&g_sock[fd], 0, sizeof(g_sock[fd]));
                net_udp_bind(fd, 0);
                memset(pkt, 0, sizeof(pkt));
                pkt[0] = 0x1B;
                net_udp_sendto(fd, ip4, ntp_server_port(ntp_server()),
                               pkt, sizeof(pkt), 0);
                g_ntp_fd = fd;
                g_ntp_state = 2;
                g_ntp_deadline = g_ticks + 60;
            }
            return;
        }
        if (g_ticks > g_ntp_deadline) {
            {
                char t[96];
                snprintf(t, sizeof(t), "NTP: DNS timeout for %s", ntp_server());
                net_notice(t);
            }
            g_ntp_state = 0;
            g_ntp_next = g_ticks + 60;
        }
        return;
    }
    if (g_ntp_state == 2) {
        u8 buf[64];
        int n = net_recv(g_ntp_fd, buf, sizeof(buf));
        if (n >= 48) {
            u32 ntp = rd32(buf + 40);          /* 发送时间戳的高 32 位 = 秒 */
            if (ntp > NTP_EPOCH) {
                ntp_apply((u64)ntp - NTP_EPOCH);
                g_ntp_state = 3;
                return;
            }
        }
        if (g_ticks > g_ntp_deadline) {
            {
                char t[96];
                snprintf(t, sizeof(t), "NTP: no reply from %s:%d, next server in 60s",
                         ntp_server(), NTP_PORT);
                net_notice(t);
            }
            g_ntp_state = 0;
            ++g_ntp_srv_idx;             /* 换下一台服务器 */
            g_ntp_next = g_ticks + 60;
            if (g_ntp_fd >= 0) { g_sock[g_ntp_fd].type = SOCK_FREE; g_ntp_fd = -1; }
        }
        return;
    }
}

/* shell 的 ntp 命令：
 *   ntp            查看校时状态
 *   ntp /set host  换服务器（可写 host:port），立即重新尝试
 *   ntp /sync      立即重新尝试一次
 */
static void cmd_ntp(struct ipc_msg* m)
{
    const char* s = (const char*)m->data;

    if (s && s[0] == '/') {
        if (strncmp(s, "/set", 4) == 0) {
            static char pool[NTP_MAX_SRV][64];
            char host[64];
            u32 k = 0;
            s += 4;
            while (*s == ' ') ++s;
            while (s[k] && k + 1 < sizeof(host)) { host[k] = s[k]; ++k; }
            host[k] = 0;
            if (!host[0]) {
                snprintf(g_reply, REPLY_MAX,
                         "Usage: ntp /set <host[:port]>\r\n");
                send_reply(m->from, -1);
                return;
            }
            for (k = 0; k < sizeof(pool[0]) - 1 && host[k]; ++k)
                pool[0][k] = host[k];
            pool[0][k] = 0;
            g_ntp_srv[0] = pool[0];
            g_ntp_srv_n = 1;
            g_ntp_srv_idx = 0;
            g_ntp_tries = 0;
            g_ntp_state = 0;
            g_ntp_next = g_ticks;
            g_ntp_last[0] = 0;
            snprintf(g_reply, REPLY_MAX,
                     "NTP server set to %s; syncing now...\r\n", host);
            send_reply(m->from, 0);
            return;
        }
        if (strncmp(s, "/sync", 5) == 0) {
            g_ntp_tries = 0;
            g_ntp_state = 0;
            g_ntp_next = g_ticks;
        }
    }

    if (g_ntp_state != 3) {
        g_ntp_tries = 0;
        g_ntp_state = 0;
        g_ntp_next = g_ticks;
    }
    snprintf(g_reply, REPLY_MAX,
             "%s\r\n",
             g_ntp_last[0] ? g_ntp_last
                : "NTP not synced yet; the daemon retries every 60s.");
    send_reply(m->from, 0);
}

/* ---------------- 下载器段调度 ----------------
   状态放 netd 进程内存：worker / 主控都是 netd 的 IPC 客户端，
   天然互斥（netd 单线程串行处理），不用文件锁。
   槽按 key（主控 tid）索引，支持最多 4 个并发下载任务。 */
#define DL_SLOTS    4
#define DL_MAX_SEGS 512

typedef struct {
    u32 key;
    u8  used;
    u8  probed;                 /* 总大小已探测 */
    u8  probe_busy;             /* 有 worker 正在探测 */
    u32 total;
    u32 segsize;
    u32 segs;
    u32 done;
    u32 fail;
    u8  state[DL_MAX_SEGS];     /* 0=未分配 1=进行中 2=完成 */
    u32 cursor;
} dl_slot;

static dl_slot g_dl[DL_SLOTS];

static dl_slot* dl_find(u32 key)
{
    int i;
    for (i = 0; i < DL_SLOTS; ++i)
        if (g_dl[i].used && g_dl[i].key == key) return &g_dl[i];
    return 0;
}

static dl_slot* dl_alloc(u32 key)
{
    int i;
    for (i = 0; i < DL_SLOTS; ++i)
        if (!g_dl[i].used) {
            memset(&g_dl[i], 0, sizeof(dl_slot));
            g_dl[i].used = 1;
            g_dl[i].key = key;
            return &g_dl[i];
        }
    return 0;
}

static void dl_cmd_init(struct ipc_msg* m)
{
    dl_slot* s = dl_find((u32)m->a0);
    if (!s) s = dl_alloc((u32)m->a0);
    send_reply(m->from, s ? 0 : -1);
}

static void dl_cmd_next(struct ipc_msg* m)
{
    dl_slot* s = dl_find((u32)m->a0);
    u32 i;
    if (!s) { send_reply(m->from, -3); return; }
    if (!s->probed) {
        /* 探测互斥：只让一个 worker 拿探测权，其余等（-5） */
        if (!s->probe_busy) { s->probe_busy = 1; send_reply(m->from, -2); }
        else                { send_reply(m->from, -5); }
        return;
    }
    for (i = 0; i < s->segs; ++i) {
        u32 n = (s->cursor + i) % s->segs;
        if (s->state[n] == 0) {
            s->state[n] = 1;
            s->cursor = (n + 1) % s->segs;
            send_reply(m->from, (i64)n);
            return;
        }
    }
    send_reply(m->from, -1);
}

static void dl_cmd_report(struct ipc_msg* m)
{
    dl_slot* s = dl_find((u32)m->a0);
    u32 seg = (u32)m->a1;
    if (!s || seg >= s->segs) { send_reply(m->from, -1); return; }
    if (m->a2) { s->state[seg] = 2; ++s->done; }
    else       { s->state[seg] = 0; ++s->fail; }   /* 失败重新开放 */
    send_reply(m->from, 0);
}

static void dl_cmd_settotal(struct ipc_msg* m)
{
    dl_slot* s = dl_find((u32)m->a0);
    u32 segs;
    if (!s) { send_reply(m->from, -1); return; }
    s->total = (u32)m->a1;
    s->segsize = (u32)m->a2;
    /* total==0 且还没探测成功：表示探测失败，释放探测权让别的 worker
       重试，但不设 probed（下次 NEXT 会再给探测权）。 */
    if (s->total == 0 && !s->probed) {
        s->probe_busy = 0;
        send_reply(m->from, -1);
        return;
    }
    if (!s->segsize) s->segsize = 262144;
    segs = (s->total + s->segsize - 1) / s->segsize;
    if (segs < 1) segs = 1;
    if (segs > DL_MAX_SEGS) segs = DL_MAX_SEGS;
    s->segs = segs;
    s->probed = 1;
    s->probe_busy = 0;
    send_reply(m->from, (i64)segs);
}

static void dl_cmd_status(struct ipc_msg* m)
{
    dl_slot* s = dl_find((u32)m->a0);
    i64 r;
    if (!s) { send_reply(m->from, -1); return; }
    r = (i64)s->done * 0x10000 + (i64)s->fail;
    m->data[0] = s->probed ? 1 : 0;
    m->data[1] = 0;
    m->len = 1;
    send_reply(m->from, r);
}

/* ---------------- 主循环 ---------------- */
int main(void)
{
    struct ipc_msg m;

    net_init();
    g_drv_ok = (net_drv_init() == 0);
    if (g_drv_ok) {
        net_if_up();
        /* 起机先发 ARP 找网关，随后 DHCP；超时会回落到静态 10.0.2.15 */
        net_arp_request(g_cfg.gw);
        net_dhcp_start();
    }

    for (;;) {
        sys_call2(SYS_IPC_RECV, EP_NET, (u64)&m);
        switch (m.code) {
        case MSG_IRQ_NET:
        case MSG_NET_TICK:
            if (g_drv_ok) net_drv_poll();
            if (m.code == MSG_NET_TICK) net_tick();
            ntp_poll();
            finish_pending();
            finish_dnsbin();
            break;

        case MSG_NET_INFO:   cmd_info();            send_reply(m.from, 0); break;
        case MSG_NET_ARP:    cmd_arp();             send_reply(m.from, 0); break;
        case MSG_NET_ROUTE:  cmd_route();           send_reply(m.from, 0); break;
        case MSG_NET_STAT:   cmd_stat();            send_reply(m.from, 0); break;
        case MSG_NET_PING: {
            /* data[0]='6' 表示 PING6 命令 */
            int v6 = (m.len > 0 && m.data[0] == '6');
            const char* arg = (const char*)(v6 ? m.data + 1 : m.data);
            if (v6) {
                char tmp[IPC_DATA_MAX];
                strncpy(tmp, arg, sizeof(tmp) - 1);
                tmp[sizeof(tmp) - 1] = 0;
                memcpy(m.data, tmp, IPC_DATA_MAX);
            }
            cmd_ping(&m, v6);
            break;
        }
        case MSG_NET_DNS:     cmd_dns(&m);     break;
        case MSG_NET_SETIP:   cmd_setip(&m);   break;
        case MSG_NET_NTP:     cmd_ntp(&m);     break;
        case MSG_NET_SOCKET:  cmd_socket(&m);  break;
        case MSG_NET_CONNECT: cmd_connect(&m); break;
        case MSG_NET_SEND:    cmd_send(&m);    break;
        case MSG_NET_RECV:    cmd_recv(&m);    break;
        case MSG_NET_CLOSE:   cmd_close(&m);   break;
        case MSG_NET_HTTP:    cmd_http(&m);    break;
        case MSG_NET_DHCP:    cmd_dhcp(&m);    break;

        /* ---- 二进制接口（下载器/应用程序用） ---- */
        case MSG_NET_SOCKBIN: {
            int fd = alloc_fd();
            if (fd < 0) { send_reply(m.from, -1); break; }
            memset(&g_sock[fd], 0, sizeof(g_sock[fd]));
            if ((u32)m.a0 == 6) {
                g_sock[fd].type = SOCK_TCP;
                g_sock[fd].state = TCP_CLOSED;
                g_sock[fd].lport = (u16)m.a1;
            } else {
                net_udp_bind(fd, (u16)m.a1);
            }
            send_reply(m.from, fd);
            break;
        }
        case MSG_NET_CONNBIN: {
            /* a1 低 32 位=IPv4(大端数值) a1 高 32 位=模式(0 发起/1 查询) a2=端口 */
            int fd = (int)m.a0;
            u32 ip = (u32)(m.a1 & 0xFFFFFFFFu);
            u32 mode = (u32)(m.a1 >> 32);
            if (fd < 0 || fd >= SOCK_MAX || g_sock[fd].type != SOCK_TCP) {
                send_reply(m.from, -1); break;
            }
            /* 拉一次网卡：发起/查询轮询期间 TCP 状态机才能推进 */
            if (g_drv_ok) net_drv_poll();
            if (mode == 0) {
                u8 dst[4];
                dst[0] = (u8)(ip >> 24); dst[1] = (u8)(ip >> 16);
                dst[2] = (u8)(ip >> 8);  dst[3] = (u8)ip;
                send_reply(m.from,
                           (i64)net_tcp_connect(fd, dst, (u16)m.a2, 0));
            } else {
                send_reply(m.from, (i64)g_sock[fd].state);
            }
            break;
        }
        case MSG_NET_SENDBIN: {
            int fd = (int)m.a0;
            if (fd < 0 || fd >= SOCK_MAX || g_sock[fd].type != SOCK_TCP) {
                send_reply(m.from, -1); break;
            }
            send_reply(m.from, (i64)net_tcp_send(fd, m.data, (u16)m.len));
            break;
        }
        case MSG_NET_RECVBIN: {
            int fd = (int)m.a0;
            u8 buf[IPC_DATA_MAX];
            int n;
            if (fd < 0 || fd >= SOCK_MAX) { send_reply(m.from, -1); break; }
            /* 拉一次网卡：worker 轮询时数据才会进来 */
            if (g_drv_ok) net_drv_poll();
            n = net_recv(fd, buf, IPC_DATA_MAX - 1);
            if (n > 0) {
                memcpy(m.data, buf, (u32)n);
                m.len = (u32)n;
            } else {
                m.len = 0;
            }
            send_reply(m.from, (i64)n);
            break;
        }
        case MSG_NET_CLOSEBIN: {
            int fd = (int)m.a0;
            if (fd >= 0 && fd < SOCK_MAX) net_tcp_close(fd);
            send_reply(m.from, 0);
            break;
        }
        case MSG_NET_DNSBIN: {
            u8 out4[4], out6[IPV6_ALEN];
            char name[64];
            u32 n = 0;
            while (n < m.len && n < sizeof(name) - 1) { name[n] = (char)m.data[n]; ++n; }
            name[n] = 0;
            if (net_dns_query(name, out4, out6) == 0) {
                /* 点分十进制 IP 或已有结果：立即回 4 字节 */
                m.data[0] = out4[0]; m.data[1] = out4[1];
                m.data[2] = out4[2]; m.data[3] = out4[3];
                m.len = 4;
                send_reply(m.from, 0);
            } else {
                /* 域名异步解析：挂起，等 DNS 应答（finish_dnsbin 里回填） */
                g_dnsbin_from = m.from;
                g_dnsbin_waiting = 1;
                g_dnsbin_deadline = g_ticks + 60;
            }
            break;
        }

        /* ---- 下载器段调度 ---- */
        case MSG_DL_INIT:     dl_cmd_init(&m);     break;
        case MSG_DL_NEXT:     dl_cmd_next(&m);     break;
        case MSG_DL_REPORT:   dl_cmd_report(&m);   break;
        case MSG_DL_SETTOTAL: dl_cmd_settotal(&m); break;
        case MSG_DL_STATUS:   dl_cmd_status(&m);   break;
        default:
            p_set("NETD: unknown request.\r\n");
            send_reply(m.from, -1);
            break;
        }
    }
    return 0;
}
