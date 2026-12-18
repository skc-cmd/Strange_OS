/* ============================================================
 * GET.ELF —— Strange OS 下载器
 *
 * 主控： get <url> [保存路径] [-t 线程数]
 * worker：--worker <key> <host> <port> <path> <https> <输出文件>
 *
 * 多线程 = 多进程：主控 spawn N 个 worker（SYS_SPAWN_IMAGE）。
 * 段调度（IDM 机制）：256 KB 小段 + 领取队列放在 netd 进程内存，
 * worker 每下完一段就去领下一段——快的线程自然多干，下完的帮别人。
 * 段文件：C:\TOOLS\<key2hex><seg6>.PAR，全部完成后主控按序合并。
 * HTTPS：mbedTLS 2.28（TLS 1.2 客户端 + X.509 证书链验证，内置 CA）。
 * ============================================================ */
#include "osdefs.h"
#include "ulib.h"
#include "umalloc.h"
#include "cacert.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"

#define SEGSIZE         (256u * 1024u)
#define MAX_HOST        96
#define MAX_PATH        240
#define IO_BUF          16384u          /* 静态缓冲，不放栈上 */
#define TCP_EST         2               /* net.h TCP_ESTABLISHED */
#define POLL_SLEEP      60000           /* msleep_simple 参数 */

static char  g_host[MAX_HOST];
static char  g_path[MAX_PATH];
static u16   g_port;
static int   g_https;
static u32   g_key;
static char  g_outfile[96];
static u8    g_iobuf[IO_BUF];

static u64 atoi10_simple(const char* s);

/* 让出 CPU（比 msleep_simple 忙等更友好：不饿死 netd 的 tick） */
static void yield_cpu(void)
{
    sys_call0(SYS_YIELD);
}

/* 让出 CPU 并加一点忙等延迟，避免 tight loop 刷爆 netd 的消息队列 */
static void net_wait(void)
{
    volatile u32 k;
    for (k = 0; k < 2000; ++k) { }
    sys_call0(SYS_YIELD);
}

/* ---------------- netd IPC 封装 ---------------- */
static i64 net_call(u32 code, u64 a0, u64 a1, u64 a2,
                    const u8* out, u32 olen, u8* in)
{
    struct ipc_msg m;
    zero_msg(&m);
    m.code = code;
    m.a0 = a0; m.a1 = a1; m.a2 = a2;
    if (out && olen) {
        u32 n = olen > IPC_DATA_MAX ? IPC_DATA_MAX : olen;
        memcpy(m.data, out, n);
        m.len = n;
    }
    sys_call2(SYS_IPC_CALL, EP_NET, (u64)&m);
    if (in && m.len) {
        u32 n = m.len > IPC_DATA_MAX ? IPC_DATA_MAX : m.len;
        memcpy(in, m.data, n);
    }
    return m.ret;
}

static int dns_resolve(const char* host, u32* ip_out)
{
    u8 out[4];
    u32 n = (u32)strlen(host);
    if (net_call(MSG_NET_DNSBIN, 0, 0, 0, (const u8*)host, n, out) == 0) {
        *ip_out = ((u32)out[0] << 24) | ((u32)out[1] << 16)
                | ((u32)out[2] << 8)  | (u32)out[3];
        return 0;
    }
    return -1;
}

/* 解析点分十进制 IPv4 字面量（如 "104.20.23.154"），失败返回 0 */
static u32 parse_ip4_lit(const char* s)
{
    u32 a = 0, b = 0, c = 0, d = 0;
    int n = 0;
    a = (u32)atoi10_simple(s);
    while (*s && *s != '.') ++s;
    if (*s != '.') return 0; ++s;
    b = (u32)atoi10_simple(s);
    while (*s && *s != '.') ++s;
    if (*s != '.') return 0; ++s;
    c = (u32)atoi10_simple(s);
    while (*s && *s != '.') ++s;
    if (*s != '.') return 0; ++s;
    d = (u32)atoi10_simple(s);
    (void)n;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
    return (a << 24) | (b << 16) | (c << 8) | d;
}

/* 建 TCP 连接并阻塞等 ESTABLISHED（最多约 10 秒） */
static int tcp_open(u32 ip, u16 port)
{
    i64 fd = net_call(MSG_NET_SOCKBIN, 6, 0, 0, 0, 0, 0);
    int i;
    printf("tcp_open: SOCKBIN -> fd=%d\n", (int)fd);
    if (fd < 0) return -1;
    net_call(MSG_NET_CONNBIN, (u64)fd, (u64)ip, port, 0, 0, 0);
    printf("tcp_open: CONNBIN(connect) sent, polling state\n");
    for (i = 0; i < 4000; ++i) {
        i64 st = net_call(MSG_NET_CONNBIN, (u64)fd, (u64)ip | (1ull << 32),
                          0, 0, 0, 0);
        if (st == TCP_EST) { printf("tcp_open: ESTABLISHED fd=%d\n", (int)fd); return (int)fd; }
        if (st < 0) break;
        yield_cpu();
    }
    printf("tcp_open: fd=%d gave up after poll (state stuck)\n", (int)fd);
    net_call(MSG_NET_CLOSEBIN, (u64)fd, 0, 0, 0, 0, 0);
    return -1;
}

static void tcp_close(int fd)
{
    net_call(MSG_NET_CLOSEBIN, (u64)fd, 0, 0, 0, 0, 0);
}

/* 阻塞发送全部（TCP 发送窗满时轮询重试） */
static int tcp_send_all(int fd, const u8* p, u32 n)
{
    u32 off = 0;
    int stall = 0;
    while (off < n) {
        u32 c = n - off;
        i64 r;
        if (c > IPC_DATA_MAX - 1) c = IPC_DATA_MAX - 1;
        r = net_call(MSG_NET_SENDBIN, (u64)fd, 0, 0, p + off, c, 0);
        if (r <= 0) {
            if (++stall > 400) return -1;       /* 约 4 秒 */
            yield_cpu();
            continue;
        }
        stall = 0;
        off += (u32)r;
    }
    return 0;
}

/* 阻塞读取 1 字节（返回 -1=失败） */
static int io_getc(int fd)
{
    static u8 rbuf[IPC_DATA_MAX];
    static int rpos = 0, rlen = 0;
    if (rpos >= rlen) {
        i64 r;
        rpos = 0; rlen = 0;
        for (;;) {
            r = net_call(MSG_NET_RECVBIN, (u64)fd, 512, 0, 0, 0, rbuf);
            if (r > 0) { rlen = (int)r; break; }
            if (r < 0) {
                printf("io_getc: RECVBIN -> %d (closed/error)\n", (int)r);
                return -1;               /* 连接错误/关闭 */
            }
            yield_cpu();
        }
    }
    return rbuf[rpos++];
}

static int io_read(int fd, u8* p, u32 n)
{
    u32 i;
    for (i = 0; i < n; ++i) {
        int c = io_getc(fd);
        if (c < 0) break;
        p[i] = (u8)c;
    }
    return (int)i;
}

/* ---------------- TLS（mbedTLS 客户端） ---------------- */
static int g_tls_fd;

static int tls_send(void* ctx, const unsigned char* buf, size_t len)
{
    (void)ctx;
    return tcp_send_all(g_tls_fd, buf, (u32)len) == 0 ? (int)len : -1;
}

static int tls_recv(void* ctx, unsigned char* buf, size_t len)
{
    (void)ctx;
    for (;;) {
        i64 r = net_call(MSG_NET_RECVBIN, (u64)g_tls_fd, 512, 0, 0, 0, g_iobuf);
        if (r > 0) {
            u32 n = (u32)r;
            if (n > len) n = (u32)len;
            memcpy(buf, g_iobuf, n);
            return (int)n;
        }
        if (r < 0) return -1;
        yield_cpu();
    }
}

typedef struct {
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_x509_crt         cacert;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context  ent;
} tls_ctx;

static tls_ctx g_tls;

static int tls_setup(int fd, const char* host)
{
    int r, i;
    g_tls_fd = fd;
    mbedtls_ssl_init(&g_tls.ssl);
    mbedtls_ssl_config_init(&g_tls.conf);
    mbedtls_x509_crt_init(&g_tls.cacert);
    mbedtls_ctr_drbg_init(&g_tls.drbg);
    mbedtls_entropy_init(&g_tls.ent);

    r = mbedtls_ctr_drbg_seed(&g_tls.drbg, mbedtls_entropy_func,
                              &g_tls.ent, (const unsigned char*)"strangeos-dl", 11);
    if (r != 0) return r;
    for (i = 0; i < CA_COUNT; ++i) {
        r = mbedtls_x509_crt_parse(&g_tls.cacert,
                                   (const unsigned char*)ca_list[i],
                                   (size_t)strlen(ca_list[i]) + 1);
        if (r != 0) return r;
    }
    r = mbedtls_ssl_config_defaults(&g_tls.conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0) return r;
    mbedtls_ssl_conf_rng(&g_tls.conf, mbedtls_ctr_drbg_random, &g_tls.drbg);
    mbedtls_ssl_conf_ca_chain(&g_tls.conf, &g_tls.cacert, 0);
    mbedtls_ssl_conf_authmode(&g_tls.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    r = mbedtls_ssl_setup(&g_tls.ssl, &g_tls.conf);
    if (r != 0) return r;
    r = mbedtls_ssl_set_hostname(&g_tls.ssl, host);
    if (r != 0) return r;
    mbedtls_ssl_set_bio(&g_tls.ssl, 0, tls_send, tls_recv, 0);
    for (;;) {
        r = mbedtls_ssl_handshake(&g_tls.ssl);
        if (r == 0) break;
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE)
            return r;
    }
    return 0;
}

static void tls_free_all(void)
{
    mbedtls_ssl_free(&g_tls.ssl);
    mbedtls_ssl_config_free(&g_tls.conf);
    mbedtls_x509_crt_free(&g_tls.cacert);
    mbedtls_ctr_drbg_free(&g_tls.drbg);
    mbedtls_entropy_free(&g_tls.ent);
}

static int tls_read(u8* p, u32 n)
{
    int r;
    for (;;) {
        r = mbedtls_ssl_read(&g_tls.ssl, p, n);
        if (r >= 0) return r;
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE)
            return r;
        if (r == MBEDTLS_ERR_SSL_WANT_WRITE) yield_cpu();
    }
}

static int tls_write_all(const u8* p, u32 n)
{
    u32 off = 0;
    while (off < n) {
        int r = mbedtls_ssl_write(&g_tls.ssl, p + off, n - off);
        if (r > 0) { off += (u32)r; continue; }
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE)
            return -1;
    }
    return 0;
}

/* ---------------- VFS 文件操作 ---------------- */
static void vfs_req(struct ipc_msg* m, u32 code, u64 a0, u64 a1,
                    const char* data, u32 len)
{
    u32 i;
    zero_msg(m);
    m->code = code;
    m->a0 = a0;
    m->a1 = a1;
    if (data && len) {
        if (len > IPC_DATA_MAX) len = IPC_DATA_MAX;
        for (i = 0; i < len; ++i) m->data[i] = (u8)data[i];
        m->len = len;
    }
}

static int file_open(const char* path, u32 flags)
{
    struct ipc_msg m;
    vfs_req(&m, SYS_OPEN, 0, flags, path, (u32)strlen(path));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return (int)m.ret;
}

static int file_write(int fd, const u8* p, u32 n)
{
    u32 off = 0;
    while (off < n) {
        struct ipc_msg m;
        u32 c = n - off;
        if (c > IPC_DATA_MAX) c = IPC_DATA_MAX;
        vfs_req(&m, SYS_WRITE, (u64)fd, c, (const char*)p + off, c);
        sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
        if (m.ret != (i64)c) return -1;
        off += c;
    }
    return 0;
}

static int file_read_all(const char* path, u8* buf, u32 cap)
{
    struct ipc_msg m;
    int fd = file_open(path, O_RDONLY);
    u32 got = 0;
    if (fd < 3) return -1;
    while (got < cap) {
        u32 c = cap - got;
        if (c > IPC_DATA_MAX) c = IPC_DATA_MAX;
        vfs_req(&m, SYS_READ, (u64)fd, c, 0, 0);
        sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
        if (m.ret <= 0) break;
        memcpy(buf + got, m.data, (u32)m.ret);
        got += (u32)m.ret;
    }
    vfs_req(&m, SYS_CLOSE, (u64)fd, 0, 0, 0);
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return (int)got;
}

static void file_unlink(const char* path)
{
    struct ipc_msg m;
    vfs_req(&m, SYS_UNLINK, 0, 0, path, (u32)strlen(path));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
}

static void seg_name(char* out, u32 cap, u32 seg)
{
    snprintf(out, cap, "C:\\TOOLS\\%02X%06u.PAR", (unsigned)(g_key & 0xFF), (unsigned)seg);
}

/* ---------------- HTTP ---------------- */
/* 状态行解析辅助 */
static u64 atoi10_simple(const char* s)
{
    u64 v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (u64)(*s - '0'); ++s; }
    return v;
}

/* 发请求。返回 fd（已连好，TLS 可选），失败 -1。
   to==0 且 !probe：Range: bytes=from-（开放结尾，读到连接关闭） */
static int http_begin(u32 ip, u64 from, u64 to, int probe)
{
    int fd = tcp_open(ip, g_port);
    char req[384];
    u32 n;
    if (fd < 0) return -1;
    if (g_https) {
        if (tls_setup(fd, g_host) != 0) { tcp_close(fd); return -1; }
    }
    if (probe)
        n = (u32)snprintf(req, sizeof(req),
                          "GET %s HTTP/1.1\r\nHost: %s\r\n"
                          "Range: bytes=0-0\r\nConnection: close\r\n\r\n",
                          g_path, g_host);
    else if (to > 0)
        n = (u32)snprintf(req, sizeof(req),
                          "GET %s HTTP/1.1\r\nHost: %s\r\n"
                          "Range: bytes=%u-%u\r\nConnection: close\r\n\r\n",
                          g_path, g_host, (unsigned)from, (unsigned)to);
    else
        n = (u32)snprintf(req, sizeof(req),
                          "GET %s HTTP/1.1\r\nHost: %s\r\n"
                          "Range: bytes=%u-\r\nConnection: close\r\n\r\n",
                          g_path, g_host, (unsigned)from);
    if (g_https) {
        if (tls_write_all((const u8*)req, n) != 0) { tls_free_all(); tcp_close(fd); return -1; }
    } else {
        if (tcp_send_all(fd, (const u8*)req, n) != 0) {
            printf("http_begin: send failed\n");
            tcp_close(fd); return -1;
        }
    }
    printf("http_begin: sent %u bytes request, waiting response\n", (unsigned)n);
    return fd;
}

static int http_getc(int fd)
{
    if (g_https) {
        static u8 tbuf[IO_BUF];
        static int tpos = 0, tlen = 0;
        if (tpos >= tlen) {
            int r = tls_read(tbuf, IO_BUF);
            if (r <= 0) return -1;
            tlen = r; tpos = 0;
        }
        return tbuf[tpos++];
    }
    return io_getc(fd);
}

/* 读响应头到 g_iobuf，返回头长度；0=失败。解析关键字段到 out 参数 */
typedef struct {
    u64  content_len;       /* -1 未知 */
    u64  range_total;       /* Content-Range 的总大小，-1 未知 */
    int  code;              /* 状态码 */
} http_hdr;

static int http_read_header(int fd, http_hdr* h)
{
    u32 n = 0;
    int cr = 0;
    h->content_len = (u64)-1;
    h->range_total = (u64)-1;
    h->code = 0;
    while (n < IO_BUF - 1) {
        int c = http_getc(fd);
        if (c < 0) return 0;
        g_iobuf[n++] = (u8)c;
        if (c == '\n') {
            if (cr) break;          /* \r\n\r\n */
            cr = 1;
        } else if (c != '\r') {
            cr = 0;
        }
    }
    g_iobuf[n] = 0;
    {
        char* p = (char*)g_iobuf;
        char* e = (char*)g_iobuf + n;
        char* line = p;
        if (n > 9 && memcmp(p, "HTTP/", 5) == 0)
            h->code = atoi10_simple(p + 9);
        while (line < e) {
            char* nl = strchr(line, '\n');
            char* next;
            if (!nl) break;
            *nl = 0;
            next = nl + 1;
            {
                char* q = line;
                while (*q && *q != ':') ++q;
                if (*q == ':') {
                    *q = 0;
                    ++q;
                    while (*q == ' ') ++q;
                    if (strcasecmp(line, "Content-Length") == 0)
                        h->content_len = (u64)atoi10_simple(q);
                    else if (strcasecmp(line, "Content-Range") == 0) {
                        char* slash = strchr(q, '/');
                        if (slash) h->range_total = (u64)atoi10_simple(slash + 1);
                    }
                }
            }
            line = next;
        }
    }
    return (int)n;
}

/* ---------------- 下载单段 ----------------
   请求开放结尾 Range: bytes=from-，读到连接关闭为止（末段自然收尾），
   写 C:\TOOLS\<key2hex><seg6>.PAR */
static void file_close2(int fd);

static int dl_seg(u32 ip, u32 seg)
{
    u64 from = (u64)seg * SEGSIZE;
    int fd, fdout;
    u64 got = 0;
    char fname[64];

    seg_name(fname, sizeof(fname), seg);
    fdout = file_open(fname, O_WRONLY | O_CREAT | O_TRUNC);
    if (fdout < 3) return -1;

    fd = http_begin(ip, from, 0, 0);
    if (fd < 0) { file_close2(fdout); file_unlink(fname); return -1; }
    {
        http_hdr h;
        if (!http_read_header(fd, &h) || h.code != 206) {
            if (g_https) tls_free_all();
            tcp_close(fd);
            file_close2(fdout);
            file_unlink(fname);
            return -1;
        }
    }
    for (;;) {
        int r = g_https ? tls_read(g_iobuf, IO_BUF)
                        : io_read(fd, g_iobuf, IO_BUF);
        if (r <= 0) break;
        if (file_write(fdout, g_iobuf, (u32)r) != 0) break;
        got += (u32)r;
    }
    if (g_https) tls_free_all();
    tcp_close(fd);
    file_close2(fdout);
    if (got == 0) {
        file_unlink(fname);
        return -1;
    }
    return 0;
}

static void file_close2(int fd)
{
    struct ipc_msg m;
    if (fd < 3) return;
    vfs_req(&m, SYS_CLOSE, (u64)fd, 0, 0, 0);
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
}

/* 探测总大小（Range bytes=0-0）。返回 total；不支持 Range 时把
   整个文件直写输出文件并返回 -2 表示已完成（单线程模式）。
   失败返回 -1，并释放探测权让别的 worker 重试。 */
static i64 probe_total(u32 ip)
{
    int fd, hd;
    http_hdr h;
    u64 total = 0;
    fd = http_begin(ip, 0, 0, 1);
    if (fd < 0) {
        printf("probe: connect failed (ip=%u.%u.%u.%u)\n",
               (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255),
               (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255));
        net_call(MSG_DL_SETTOTAL, g_key, 0, 0, 0, 0, 0); return -1;
    }
    printf("probe: connected, reading header...\n");
    hd = http_read_header(fd, &h);
    if (!hd) {
        printf("probe: read header failed\n");
        if (g_https) tls_free_all();
        tcp_close(fd);
        net_call(MSG_DL_SETTOTAL, g_key, 0, 0, 0, 0, 0);
        return -1;
    }
    printf("probe: code=%d total=%u\n", h.code, (unsigned)h.range_total);
    if (h.code == 200) {
        /* 不支持 Range：把整个 body 收下来写最终文件 */
        int fdout = file_open(g_outfile, O_WRONLY | O_CREAT | O_TRUNC);
        int r;
        if (fdout < 3) {
            if (g_https) tls_free_all();
            tcp_close(fd);
            net_call(MSG_DL_SETTOTAL, g_key, 0, 0, 0, 0, 0);
            return -1;
        }
        if (h.content_len != (u64)-1) total = h.content_len;
        while ((r = (g_https ? tls_read(g_iobuf, IO_BUF)
                             : io_read(fd, g_iobuf, IO_BUF))) > 0) {
            file_write(fdout, g_iobuf, (u32)r);
        }
        if (g_https) tls_free_all();
        tcp_close(fd);
        file_close2(fdout);
        net_call(MSG_DL_SETTOTAL, g_key, total, SEGSIZE, 0, 0, 0);
        net_call(MSG_DL_REPORT, g_key, 0, 1, 0, 0, 0);
        return -2;
    }
    if (h.code != 206 || h.range_total == (u64)-1) {
        if (g_https) tls_free_all();
        tcp_close(fd);
        net_call(MSG_DL_SETTOTAL, g_key, 0, 0, 0, 0, 0);
        return -1;
    }
    total = h.range_total;
    if (g_https) tls_free_all();
    tcp_close(fd);
    net_call(MSG_DL_SETTOTAL, g_key, total, SEGSIZE, 0, 0, 0);
    return (i64)total;
}

/* ---------------- worker ---------------- */
static int worker_main(u32 ip)
{
    int probes_left = 10;
    printf("worker: started, ip=%u.%u.%u.%u key=%u\n",
           (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255),
           (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255),
           (unsigned)g_key);
    for (;;) {
        i64 seg = net_call(MSG_DL_NEXT, g_key, 0, 0, 0, 0, 0);
        printf("worker: DL_NEXT -> %d\n", (int)seg);
        if (seg == -1) break;                       /* 全部完成 */
        if (seg == -3) return 3;                    /* 槽没了 */
        if (seg == -5) {                            /* 别的 worker 在探测 */
            net_wait();
            continue;
        }
        if (seg == -2) {
            i64 t;
            if (probes_left-- <= 0) return 4;
            t = probe_total(ip);
            if (t == -1) { net_wait(); continue; }
            if (t == -2) break;                     /* 单线程模式已完成 */
            continue;
        }
        {
            int ok = dl_seg(ip, (u32)seg);
            net_call(MSG_DL_REPORT, g_key, (u64)seg, ok ? 1 : 0, 0, 0, 0);
        }
    }
    return 0;
}

/* ---------------- 主控 ---------------- */
static i64 run_image2(const char* prog, const char* args)
{
    struct ipc_msg m;
    u32 n = 0;
    zero_msg(&m);
    m.code = SYS_EXECVE;
    while (*prog && n + 2 < IPC_DATA_MAX) m.data[n++] = (u8)*prog++;
    m.data[n++] = 0;
    if (args && args[0]) {
        while (*args && n + 2 < IPC_DATA_MAX) m.data[n++] = (u8)*args++;
        m.data[n++] = 0;
    }
    m.len = n;
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return m.ret;
}

static int wait_proc(i64 tid)
{
    struct proc_info procs[16];
    for (;;) {
        i64 n = sys_call2(SYS_PSLIST, (u64)procs, 16);
        i64 k;
        int alive = 0;
        for (k = 0; k < n; ++k)
            if ((i64)procs[k].tid == tid && procs[k].state != PROC_STATE_DEAD) {
                alive = 1;
                break;
            }
        if (!alive) return 0;
        net_wait();
    }
}

static void merge_parts(void)
{
    int fdout = file_open(g_outfile, O_WRONLY | O_CREAT | O_TRUNC);
    u32 s;
    if (fdout < 3) return;
    for (s = 0; s < 100000; ++s) {
        char fname[64];
        struct ipc_msg m;
        int fd;
        i64 r;
        seg_name(fname, sizeof(fname), s);
        fd = file_open(fname, O_RDONLY);
        if (fd < 3) break;                  /* 段文件连续，打开失败=结束 */
        for (;;) {
            vfs_req(&m, SYS_READ, (u64)fd, IO_BUF, 0, 0);
            sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
            r = m.ret;
            if (r <= 0) break;
            file_write(fdout, m.data, (u32)r);
        }
        file_close2(fd);
        file_unlink(fname);
    }
    file_close2(fdout);
}

/* 从 URL 取文件名（路径最后一段），8.3 截断 */
static void url_filename(const char* url, char* out, u32 cap)
{
    const char* p = url + strlen(url);
    u32 n = 0;
    while (p > url && p[-1] != '/') --p;
    while (*p && *p != '?' && *p != '#' && n + 1 < cap) {
        char c = *p++;
        if (c == '%' && p[0] && p[1]) {
            /* %XX 解码（16 进制） */
            int hi = p[0], lo = p[1];
            int v = 0;
            if (hi >= '0' && hi <= '9') v = (hi - '0') << 4;
            else if (hi >= 'a' && hi <= 'f') v = (hi - 'a' + 10) << 4;
            else if (hi >= 'A' && hi <= 'F') v = (hi - 'A' + 10) << 4;
            if (lo >= '0' && lo <= '9') v |= lo - '0';
            else if (lo >= 'a' && lo <= 'f') v |= lo - 'a' + 10;
            else if (lo >= 'A' && lo <= 'F') v |= lo - 'A' + 10;
            out[n++] = (char)v;
            p += 2;
        } else {
            out[n++] = c;
        }
    }
    out[n] = 0;
    if (!n) { out[0] = 'D'; out[1] = 'O'; out[2] = 'W'; out[3] = 'N';
              out[4] = 'L'; out[5] = 'O'; out[6] = 'A'; out[7] = 'D'; out[8] = 0; }
}

/* URL -> host/port/path/https */
static int parse_url(const char* url)
{
    const char* p = url;
    const char* host;
    const char* ps;
    u32 n;
    if (strncasecmp(p, "https://", 8) == 0) { g_https = 1; g_port = 443; p += 8; }
    else if (strncasecmp(p, "http://", 7) == 0) { g_https = 0; g_port = 80; p += 7; }
    else { g_https = 0; g_port = 80; }
    host = p;
    ps = strchr(p, '/');
    n = 0;
    while (*p && *p != '/' && *p != ':' && n + 1 < MAX_HOST)
        g_host[n++] = *p++;
    g_host[n] = 0;
    if (*p == ':') {
        ++p;
        g_port = (u16)atoi10_simple(p);
        while (*p && *p != '/') ++p;
    }
    if (*p == '/') strncpy(g_path, p, MAX_PATH - 1);
    else strncpy(g_path, "/", MAX_PATH - 1);
    g_path[MAX_PATH - 1] = 0;
    (void)host; (void)ps;
    return (n > 0) ? 0 : -1;
}

int main(void)
{
    int argc = cmd_argc();
    if (argc >= 2 && strcmp(cmd_argv(0), "--worker") == 0) {
        /* worker：--worker key ip host port path https outfile
           ip=点分十进制（主控已解析好），host=域名（TLS SNI/证书用） */
        char b[16];
        u32 ip;
        cmd_argv_copy(1, b, sizeof(b));
        g_key = (u32)atoi10_simple(b);
        cmd_argv_copy(2, b, sizeof(b));
        ip = parse_ip4_lit(b);
        cmd_argv_copy(3, g_host, MAX_HOST);
        cmd_argv_copy(4, b, sizeof(b));
        g_port = (u16)atoi10_simple(b);
        cmd_argv_copy(5, g_path, MAX_PATH);
        cmd_argv_copy(6, b, sizeof(b));
        g_https = (b[0] == '1');
        cmd_argv_copy(7, g_outfile, sizeof(g_outfile));
        return worker_main(ip);
    }
    {
        const char* url = cmd_argv(0);
        const char* out = 0;
        int threads = 4;
        u32 ip;
        i64 tids[8];
        int i;
        u64 t0, t1, done, segs;
        if (!*url) {
            printf("Usage: get <http|https URL> [save-path] [-t threads]\n");
            return 1;
        }
        /* 解析 -t 选项，其余非 url 参数作为 save-path */
        for (i = 1; i < argc; ++i) {
            const char* a = cmd_argv(i);
            if (strcmp(a, "-t") == 0 && i + 1 < argc) {
                threads = (int)atoi10_simple(cmd_argv(i + 1));
                ++i;
            } else if (!out) {
                out = a;
            }
        }
        if (threads < 1) threads = 1;
        if (threads > 8) threads = 8;
        if (parse_url(url) != 0) {
            printf("get: bad url\n");
            return 1;
        }
        if (out && *out) strncpy(g_outfile, out, sizeof(g_outfile) - 1);
        else {
            char fn[64];
            url_filename(url, fn, sizeof(fn));
            snprintf(g_outfile, sizeof(g_outfile), "C:\\%s", fn);
        }
        g_outfile[sizeof(g_outfile) - 1] = 0;
        printf("Downloading %s -> %s\n  (host %s:%u, %d workers, HTTPS %s)\n",
               url, g_outfile, g_host, (unsigned)g_port, threads,
               g_https ? "yes" : "no");
        if (dns_resolve(g_host, &ip) != 0) {
            printf("get: DNS failed for %s\n", g_host);
            return 1;
        }
        g_key = (u32)sys_call0(SYS_GETTID);
        net_call(MSG_DL_INIT, g_key, 0, 0, 0, 0, 0);
        for (i = 0; i < threads; ++i) {
            char args[300];
            snprintf(args, sizeof(args),
                     "--worker %u %u.%u.%u.%u %s %u %s %d %s",
                     (unsigned)g_key,
                     (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255),
                     (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255),
                     g_host, (unsigned)g_port, g_path,
                     g_https ? 1 : 0, g_outfile);
            tids[i] = run_image2("C:\\TOOLS\\GET.ELF", args);
            if (tids[i] < 0) {
                printf("get: cannot spawn worker %d (err %d)\n", i, (int)tids[i]);
                return 1;
            }
        }
        t0 = (u64)sys_call0(SYS_GETTIME);
        for (;;) {
            i64 st;
            u8 fl = 0;
            int alive = 0;
            st = net_call(MSG_DL_STATUS, g_key, 0, 0, 0, 0, &fl);
            done = (u64)(st >> 16) & 0xFFFF;
            for (i = 0; i < threads; ++i) {
                struct proc_info procs[16];
                i64 n = sys_call2(SYS_PSLIST, (u64)procs, 16);
                i64 k;
                for (k = 0; k < n; ++k)
                    if ((i64)procs[k].tid == tids[i] &&
                        procs[k].state != PROC_STATE_DEAD) { alive = 1; break; }
                if (alive) break;
            }
            if (!alive) break;
            net_wait();
        }
        {
            i64 st = net_call(MSG_DL_STATUS, g_key, 0, 0, 0, 0, 0);
            printf("\n  %u segment(s) done, %u failed\n",
                   (unsigned)((st >> 16) & 0xFFFF), (unsigned)(st & 0xFFFF));
        }
        /* 有失败段时再补一轮 worker（失败段已重新开放） */
        {
            i64 st = net_call(MSG_DL_STATUS, g_key, 0, 0, 0, 0, 0);
            int fail = (int)(st & 0xFFFF);
            int round = 0;
            while (fail > 0 && round < 2) {
                i64 nt[4];
                int j, done0;
                printf("\n  retrying %d failed segment(s)...\n", fail);
                for (j = 0; j < threads && j < 4; ++j) {
                    char args[300];
                    snprintf(args, sizeof(args),
                             "--worker %u %u.%u.%u.%u %s %u %s %d %s",
                             (unsigned)g_key,
                             (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255),
                             (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255),
                             g_host, (unsigned)g_port, g_path,
                             g_https ? 1 : 0, g_outfile);
                    nt[j] = run_image2("C:\\TOOLS\\GET.ELF", args);
                }
                done0 = 0;
                for (;;) {
                    i64 s2;
                    int alive = 0, j;
                    s2 = net_call(MSG_DL_STATUS, g_key, 0, 0, 0, 0, 0);
                    fail = (int)(s2 & 0xFFFF);
                    done0 = (int)((s2 >> 16) & 0xFFFF);
                    for (j = 0; j < threads && j < 4; ++j) {
                        struct proc_info procs[16];
                        i64 n = sys_call2(SYS_PSLIST, (u64)procs, 16);
                        i64 k;
                        if (nt[j] < 0) continue;
                        for (k = 0; k < n; ++k)
                            if ((i64)procs[k].tid == nt[j] &&
                                procs[k].state != PROC_STATE_DEAD) { alive = 1; break; }
                        if (alive) break;
                    }
                    if (!alive) break;
                    net_wait();
                }
                ++round;
                (void)done0;
            }
            if (fail > 0)
                printf("get: %d segment(s) failed after retry\n", fail);
        }
        printf("\nMerging segments...\n");
        merge_parts();
        t1 = (u64)sys_call0(SYS_GETTIME);
        printf("Saved to %s\n  in %u s\n", g_outfile, (unsigned)(t1 - t0));
    }
    return 0;
}
