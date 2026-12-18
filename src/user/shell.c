/*
 * shell.c -> SHELL.ELF
 *
 * CMD / Windows 风格命令行。
 *   - printf / puts  走完整链路： sys_write -> 内核打包 IPC -> VFS -> console
 *   - 键盘输入       走 sys_read(0, ...)，返回 0 时 SYS_YIELD 让出 CPU
 *   - 目录/文件等命令直接用 SYS_IPC_CALL(EP_VFS, &msg) 构造与接收消息
 *     （这些调用的回复负载在 msg.data 里，需要 COPY_MSG 整块拷回，
 *      故由 shell 自己收发消息）
 *   - RUN 从 FAT 文件系统加载 EFI 程序：VFS 读出 PE32+ 映像 ->
 *     SYS_SPAWN_IMAGE -> 内核装入新的 ring3 地址空间
 *   - CLS 直接向 EP_CONSOLE 发 MSG_CLS
 *   - MEM / PS 用原生 SYS_MEMINFO / SYS_PSLIST
 *   - C: / D: 两个 FAT 卷；'\' 与 '/' 路径分隔符等价，
 *     "D:" 切换当前驱动器，"CD /D" 同时切换盘符与目录
 */
#include "ulib.h"
#include "datetime.h"

/* ---------------- 前置声明 ---------------- */
static void dispatch(int argc, char** argv, char* prompt);
static void run_line(int argc, char** argv, char* prompt);
static void job_add(u32 tid, const char* name);
static void job_clear(u32 tid);

/* 作业控制的全局状态 */
static int  g_quiet;          /* 重定向期间不往被重定向的流里写 shell 提示 */
static int  g_bg;             /* 当前命令在后台运行（&） */

/* ---------------- 到 VFS 的直接 IPC 辅助 ---------------- */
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

static void str_copy(char* dst, const char* src, u32 cap)
{
    u32 i = 0;
    if (!src) { dst[0] = 0; return; }
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; ++i; }
    dst[i] = 0;
}

/* 取当前工作目录到 prompt_out；path 非空则切换，空则仅查询。
 * 也用于 "D:" 形式的切换驱动器请求，返回 VFS 的 ret 供错误提示。 */
static i64 vfs_chdir(const char* path, char* prompt_out)
{
    struct ipc_msg m;
    char p[64];
    p[0] = 0;
    if (path && path[0]) str_copy(p, path, sizeof(p));
    vfs_req(&m, SYS_CHDIR, 0, 0, p, (u32)strlen(p));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret == 0 && m.data[0]) {
        str_copy(prompt_out, (char*)m.data, 64);
    }
    return m.ret;
}

/* "C:" / "d:" 这类单独盘符命令（CMD 的切盘语法） */
static int is_drive_token(const char* s)
{
    char c = s[0];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    return (c >= 'A' && c <= 'Z') && s[1] == ':' && s[2] == 0;
}

/* 查询卷标与序列号；path 可带盘符（VOL D: / DIR D:\DATA） */
static void vfs_volume(const char* path)
{
    struct ipc_msg m;
    char p[64];
    p[0] = 0;
    if (path && path[0]) str_copy(p, path, sizeof(p));
    vfs_req(&m, MSG_VOLUME, 0, 0, p, (u32)strlen(p));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret == 0) {
        m.data[IPC_DATA_MAX - 1] = 0;
        printf("%s", (char*)m.data);
    } else {
        printf("The system cannot find the drive specified.\n");
    }
}

/* ---------------- 网络服务 IPC（NETD.ELF, EP_NET） ----------------
   多数网络命令是同步的：发请求 -> NETD 等到报文应答/超时 -> 回复文本。
   data 里放参数字符串，回复文本放在 m.data，输出时按 CRLF 转成换行。 */
static void net_cmd(u32 code, const char* args, int argc, char** argv)
{
    struct ipc_msg m;
    char buf[IPC_DATA_MAX];
    u32 n = 0;
    int i;
    zero_msg(&m);
    m.code = code;
    if (args && *args) {
        while (*args && n + 1 < (u32)sizeof(buf)) buf[n++] = *args++;
    } else if (argc > 1) {
        for (i = 1; i < argc; ++i) {
            const char* s = argv[i];
            if (i > 1 && n + 1 < (u32)sizeof(buf)) buf[n++] = ' ';
            while (*s && n + 1 < (u32)sizeof(buf)) buf[n++] = *s++;
        }
    }
    buf[n] = 0;
    if (n) { memcpy(m.data, buf, n); m.len = n; }
    sys_call2(SYS_IPC_CALL, EP_NET, (u64)&m);
    if (m.ret < 0 && !m.len) {
        printf("The network service is unavailable.\n");
        return;
    }
    m.data[IPC_DATA_MAX - 1] = 0;
    if (m.len) {
        char out[IPC_DATA_MAX];
        u32 k = 0;
        const char* p = (const char*)m.data;
        while (*p && k + 2 < (u32)sizeof(out)) {
            if (*p != '\r') out[k++] = *p;
            ++p;
        }
        out[k] = 0;
        if (k && out[k - 1] != '\n') { out[k++] = '\n'; out[k] = 0; }
        printf("%s", out);
    }
}

/* 到 CONSOLE 的直接 IPC 辅助（剪贴板） */
static void console_req(struct ipc_msg* m, u32 code, const char* data, u32 len)
{
    u32 i;
    zero_msg(m);
    m->code = code;
    if (data && len) {
        if (len > IPC_DATA_MAX) len = IPC_DATA_MAX;
        for (i = 0; i < len; ++i) m->data[i] = (u8)data[i];
        m->len = len;
    }
}


/* 读一行输入（CONSOLE 服务负责行编辑与回显，这里只收字符） */
static int read_line(char* out, u32 cap)
{
    u32 len = 0;
    for (;;) {
        char ch = 0;
        i64 r = sys_read(0, &ch, 1);
        /* 没有字符时真正阻塞，等 console 处理完键盘 IRQ 再唤醒。
           原来是 SYS_YIELD 忙轮询：队列永远非空，PID 0 从不被调度，
           cpu 恒显示 100% busy，还把每秒几十万次系统调用灌进内核。 */
        if (r <= 0) { sys_call0(SYS_WAIT_INPUT); continue; }
        if (ch == '\n') {
            sys_write(1, "\n", 1);
            out[len] = 0;
            return (int)len;
        }
        if (ch == '\b') {
            /* UTF-8 感知：一次删掉整个多字节字符，避免留半个字 */
            while (len > 0 && ((u8)out[len - 1] & 0xC0) == 0x80) --len;
            if (len > 0) --len;
            continue;
        }
        if ((u8)ch >= 0x20 && (u8)ch != 0x7F && len + 1 < cap)
            out[len++] = ch;
    }
}

/* ============================================================
 * 用户系统：login / logout / whoami / userlist / useradd / userdel
 *
 * shell 自己不降级（否则 logout 无法恢复），而是把「当前登录用户」
 * 告诉 VFS：VFS 按 tid 记住会话身份，写权限检查以它为准——
 *   uid 0（管理员）全盘可写；普通用户只能写自己 HOME 子树。
 * ============================================================ */
static u32  g_user_uid;
static char g_user_name[32];
/* 界面语言：0 = 简体中文，1 = English。
   偏好存在注册表 HKU/<用户名>/Language 的 Locale 项，登录时自动读取。 */
static int g_shell_lang;
#define SL(zh, en) (g_shell_lang ? (en) : (zh))
static void lang_notify(void);
static void lang_load(const char* name);

/* 从 userlist 的输出里找某个用户的 home（格式 name:uid:home） */
static int user_home_of(const char* name, char* out, u32 cap)
{
    char list[512];
    i64 n = sys_call2(SYS_USER_LIST, (u64)list, (u64)sizeof(list));
    char* p = list;

    out[0] = 0;
    if (n <= 0) return -1;
    while (*p) {
        char* e = p;
        char nm[32], uid[16], hm[64];
        u32 k = 0, seg = 0;
        while (*e && *e != '\n' && *e != '\r') ++e;
        nm[0] = uid[0] = hm[0] = 0;
        while (p < e && seg < 3) {
            char* dst = (seg == 0) ? nm : (seg == 1) ? uid : hm;
            u32 cap2 = (seg == 0) ? sizeof(nm) : (seg == 1) ? sizeof(uid) : sizeof(hm);
            u32 i = 0;
            /* 前两段按 ':' 切；第三段（home）一直取到行尾，
               因为盘符本身带冒号（C:\USERS\GUEST）。 */
            if (seg < 2) {
                while (p < e && *p != ':' && i + 1 < cap2) dst[i++] = *p++;
                dst[i] = 0;
                if (p < e && *p == ':') ++p;
            } else {
                while (p < e && i + 1 < cap2) dst[i++] = *p++;
                dst[i] = 0;
            }
            ++seg;
        }
        while (*e == '\n' || *e == '\r') ++e;
        p = e;
        if (seg >= 3 && strcasecmp(nm, name) == 0) {
            str_copy(out, hm, cap);
            return 0;
        }
    }
    return -1;
}

static void cmd_login(int argc, char** argv, char* prompt)
{
    char name[32], pass[32];
    i64 uid;
    char home[64];

    if (argc >= 3) {
        str_copy(name, argv[1], sizeof(name));
        str_copy(pass, argv[2], sizeof(pass));
    } else {
        printf("Username: ");
        read_line(name, sizeof(name));
        printf("Password: ");
        read_line(pass, sizeof(pass));
    }
    if (!name[0]) { printf("Login failed: empty user name.\n"); return; }

    uid = sys_call2(SYS_USER_AUTH, (u64)(u64*)name, (u64)(u64*)pass);
    if (uid < 0) {
        printf("Login failed: wrong user name or password.\n");
        return;
    }
    g_user_uid = (u32)uid;
    str_copy(g_user_name, name, sizeof(g_user_name));
    /* 告诉 VFS 现在的会话身份（权限检查按它来） */
    sys_call1(SYS_USER_LOGIN, (i64)uid);
    /* 切到该用户的 HOME */
    if (user_home_of(name, home, sizeof(home)) == 0 && home[0]) {
        if (vfs_chdir(home, prompt) < 0) {
            printf("Warning: home directory %s is not reachable.\n", home);
        }
    }
    printf("Welcome, %s. (uid %u)\n", g_user_name, g_user_uid);
    lang_load(g_user_name);       /* 跟随登录用户的语言偏好 */
    lang_notify();
}

static void cmd_logout(char* prompt)
{
    if (!g_user_name[0]) { printf("Not logged in.\n"); return; }
    printf("Goodbye, %s.\n", g_user_name);
    g_user_name[0] = 0;
    g_shell_lang = 0;             /* 登出恢复默认简体中文 */
    lang_notify();
    g_user_uid = 0;
    sys_call1(SYS_USER_LOGIN, 0);
    vfs_chdir("C:\\", prompt);
}

static void cmd_whoami(void)
{
    if (!g_user_name[0]) {
        printf("not logged in (administrator session)\n");
    } else {
        char home[64];
        user_home_of(g_user_name, home, sizeof(home));
        printf("%s  uid=%u  home=%s\n", g_user_name, g_user_uid, home);
    }
}

static void cmd_userlist(void)
{
    char list[512];
    i64 n = sys_call2(SYS_USER_LIST, (u64)list, (u64)sizeof(list));
    char* p = list;

    if (n <= 0) { printf("No accounts.\n"); return; }
    printf("%-10s %-6s %s\n", "NAME", "UID", "HOME");
    while (*p) {
        char* e = p;
        while (*e && *e != '\n' && *e != '\r') ++e;
        if (e != p) {
            char saved = *e;
            *e = 0;
            printf("%s\n", p);
            *e = saved;
        }
        while (*e == '\n' || *e == '\r') ++e;
        p = e;
    }
}

static void cmd_useradd(int argc, char** argv)
{
    char name[32], pass[32], home[64];
    i64 uid;

    if (argc < 3) {
        printf("Usage: useradd <name> <password>\n");
        return;
    }
    str_copy(name, argv[1], sizeof(name));
    str_copy(pass, argv[2], sizeof(pass));
    snprintf(home, sizeof(home), "C:\\USERS\\%s", name);
    uid = sys_call3(SYS_USER_ADD, (u64)(u64*)name, (u64)(u64*)pass,
                    (u64)(u64*)home);
    if (uid == -2) { printf("User %s already exists.\n", name); return; }
    if (uid < 0) { printf("Failed to add user %s.\n", name); return; }
    printf("User %s created (uid %u, home %s).\n", name, (u32)uid, home);
}

static void cmd_userdel(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: userdel <name>\n");
        return;
    }
    if (sys_call1(SYS_USER_DEL, (u64)(u64*)argv[1]) < 0) {
        printf("No such user: %s\n", argv[1]);
        return;
    }
    printf("User %s removed.\n", argv[1]);
}

/* ---------------- 命令实现 ---------------- */
static void cmd_dir(const char* path)
{
    struct ipc_msg m;
    char p[64], first[IPC_DATA_MAX];
    u32 cur;
    int more;
    p[0] = 0;
    if (path && path[0]) str_copy(p, path, sizeof(p));

    /* 第一包：既验证路径有效，也缓存下来，让卷标信息仍排在清单前面 */
    vfs_req(&m, SYS_READDIR, 0, 0, p, (u32)strlen(p));
    m.a3 = 0;                              /* 起始行号 */
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret < 0) {
        printf("The system cannot find the path specified.\n");
        return;
    }
    m.data[IPC_DATA_MAX - 1] = 0;
    str_copy(first, (char*)m.data, sizeof(first));
    more = (int)m.a2;
    cur  = (u32)m.a3;

    vfs_volume(path);                      /* Windows DIR 先显示卷标 / 序列号 */
    printf("\n");
    printf("%s", first);

    /* 后续包：READDIR 用行号游标分页，任意长目录都能完整输出 */
    while (more) {
        u32 prev = cur;
        vfs_req(&m, SYS_READDIR, 0, 0, p, (u32)strlen(p));
        m.a3 = cur;
        sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
        if (m.ret < 0) break;
        m.data[IPC_DATA_MAX - 1] = 0;
        printf("%s", (char*)m.data);
        more = (int)m.a2;
        cur  = (u32)m.a3;
        if (more && cur == prev) break;    /* 游标没推进，异常保护 */
    }
}

/* CLIP：显示 / 设置 / 清空系统剪贴板，长度不受单条 IPC 限制 */
static void cmd_clip(int argc, char** argv)
{
    struct ipc_msg m;
    char text[IPC_DATA_MAX];
    u32 off = 0, total = 0;

    if (argc > 1) {
        if (strcasecmp(argv[1], "/C") == 0) {
            console_req(&m, MSG_CLIP_SET, NULL, 0);
            sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
            printf("Clipboard cleared.\n");
            return;
        }
        {
            int i;
            u32 k = 0;
            for (i = 1; i < argc; ++i) {
                const char* s = argv[i];
                u32 j = 0;
                if (i > 1 && k + 1 < (u32)sizeof(text)) text[k++] = ' ';
                while (s[j] && k + 1 < (u32)sizeof(text)) text[k++] = s[j++];
            }
            text[k] = 0;
            console_req(&m, MSG_CLIP_SET, text, k);
            sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
            if (m.ret < 0) printf("Clipboard unavailable.\n");
            else printf("Clipboard set: %d bytes. Press Ctrl+V to paste.\n",
                        (int)m.ret);
        }
        return;
    }

    printf("Clipboard:\n");
    for (;;) {
        u32 prev = off;
        console_req(&m, MSG_CLIP_GET, NULL, 0);
        m.a2 = off;                        /* 字节偏移游标 */
        sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
        if (m.ret < 0) { printf("Clipboard unavailable.\n"); return; }
        m.data[IPC_DATA_MAX - 1] = 0;
        printf("%s", (char*)m.data);
        total += (u32)m.ret;
        off = (u32)m.a3;
        if (!m.a2 || off == prev) break;
    }
    if (total == 0) printf("(empty)");
    printf("\n[%d bytes]\n", (int)total);
}

/* ---------------- DUMP：把文件按十六进制输出 ----------------
 * 「在 Strange OS 里编译 -> 拷到 Linux 上直接跑」需要一条导出通道。
 * DUMP 把文件按 16 字节一行打成十六进制（带偏移），宿主侧用
 * tools/hex2elf.py 从串口日志里还原成二进制文件。 */
static const char g_hexdig[] = "0123456789ABCDEF";

static void dump_emit_line(const u8* d, u32 n, u32 off)
{
    char line[80];
    u32 k = 0, j;
    for (j = 0; j < 8; ++j)
        line[k++] = g_hexdig[(off >> ((7 - j) * 4)) & 0xF];
    line[k++] = ' ';
    for (j = 0; j < 16; ++j) {
        if (j < n) {
            line[k++] = g_hexdig[d[j] >> 4];
            line[k++] = g_hexdig[d[j] & 15];
        } else {
            line[k++] = ' ';
            line[k++] = ' ';
        }
        line[k++] = ' ';
    }
    line[k++] = '\n';
    sys_write(1, line, (u64)k);
}

static void cmd_dump(const char* path)
{
    struct ipc_msg m;
    char p[64];
    char head[96];
    int fd, i;
    u32 total = 0, rn = 0;
    u8 row[16];

    str_copy(p, path, sizeof(p));
    vfs_req(&m, SYS_OPEN, 0, 0, p, (u32)strlen(p));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret < 3) {
        printf("The system cannot find the file specified.\n");
        return;
    }
    fd = (int)m.ret;

    {
        u32 k = 0;
        const char* t = "#HEXDUMP ";
        while (t[k]) { head[k] = t[k]; ++k; }
        {
            u32 n = (u32)strlen(p);
            for (i = 0; i < (int)n; ++i) head[k++] = p[i];
        }
        head[k++] = '\n';
        sys_write(1, head, (u64)k);
    }

    for (i = 0; i < 4096; ++i) {           /* 防止异常簇链导致死循环 */
        u32 k, n;
        vfs_req(&m, SYS_READ, (u64)fd, IPC_DATA_MAX, NULL, 0);
        m.len = IPC_DATA_MAX;
        sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
        if (m.ret <= 0) break;
        n = (u32)m.ret;
        for (k = 0; k < n; ++k) {
            row[rn++] = m.data[k];
            if (rn == 16) {
                dump_emit_line(row, 16, total);
                total += 16;
                rn = 0;
            }
        }
    }
    if (rn) {
        dump_emit_line(row, rn, total);
        total += rn;
    }
    {
        char tail[32];
        u32 k = 0;
        const char* t = "#END ";
        while (t[k]) { tail[k] = t[k]; ++k; }
        for (i = 0; i < 8; ++i)
            tail[k++] = g_hexdig[(total >> ((7 - i) * 4)) & 0xF];
        tail[k++] = '\n';
        sys_write(1, tail, (u64)k);
    }

    vfs_req(&m, SYS_CLOSE, (u64)fd, 0, NULL, 0);
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
}

static void cmd_type(const char* path)
{
    struct ipc_msg m;
    char p[64];
    int fd, i;

str_copy(p, path, sizeof(p));
    vfs_req(&m, SYS_OPEN, 0, 0, p, (u32)strlen(p));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret < 3) {
        printf("The system cannot find the file specified.\n");
        return;
    }
    fd = (int)m.ret;

    for (i = 0; i < 4096; ++i) {           /* 防止异常簇链导致死循环 */
        vfs_req(&m, SYS_READ, (u64)fd, IPC_DATA_MAX, NULL, 0);
        /* VFS 以 m.len 作为请求长度（与内核 posix_forward 一致），
           直接 IPC 需显式填写，否则会被当成 0 长度读取。 */
        m.len = IPC_DATA_MAX;
        sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
        if (m.ret <= 0) break;
        sys_write(1, m.data, (u64)m.ret);  /* 原样显示文件字节 */
    }

    vfs_req(&m, SYS_CLOSE, (u64)fd, 0, NULL, 0);
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
}

/* ---- 墙上时钟 ---- */
/* 解析最多两位的十进制数，遇到非数字就停。
   以前用 while (a[k] && k < 6)，会把分隔符 ':' 也当成数字算进去。 */
static int parse_two(const char* a, int* k)
{
    int v = 0, n = 0;
    while (a[*k] >= '0' && a[*k] <= '9' && n < 2) {
        v = v * 10 + (a[*k] - '0');
        ++*k;
        ++n;
    }
    return v;
}

static void cmd_date(void)
{
    long long t = (long long)sys_call0(SYS_GETTIME);
    int y; unsigned mo, d, h, mi, se;
    static const char* wd[7] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };
    static const char* mn[12] = { "Jan","Feb","Mar","Apr","May","Jun",
                                  "Jul","Aug","Sep","Oct","Nov","Dec" };
    long days;

    if (t <= 0) {
        printf("The system clock is not set. Use: time <hh:mm:ss>\n");
        return;
    }
    split_local(t, &y, &mo, &d, &h, &mi, &se);
    days = days_from_civil(y, mo, d);
    printf("%s %s %02u %02u:%02u:%02u UTC+8 %d\n",
           wd[(int)(((days % 7) + 11) % 7)],
           (mo >= 1 && mo <= 12) ? mn[mo - 1] : "???",
           d, h, mi, se, y);
}

/* time [hh:mm:ss] —— 不带参数显示当前时刻，带参数就对时 */
static void cmd_time(int argc, char** argv)
{
    long long t;

    if (argc >= 2) {
        int hh = 0, mm = 0, ss = 0;
        const char* a = argv[1];
        int k = 0;
        hh = parse_two(a, &k);
        if (a[k] == ':') { ++k; mm = parse_two(a, &k); }
        if (a[k] == ':') { ++k; ss = parse_two(a, &k); }
        /* 拒绝非数字尾巴与越界时间，免得把时钟设成荒唐值 */
        if (a[k] != 0 || hh > 23 || mm > 59 || ss > 59) {
            printf("Usage: time [hh:mm:ss]   (0-23 : 0-59 : 0-59)\n");
            return;
        }
        t = (long long)sys_call0(SYS_GETTIME);
        if (t <= 0) {
            /* 系统时钟还没对过：以 1970-01-01 为基准设 */
            int y; unsigned mo, d, h, mi, se;
            split_local(0, &y, &mo, &d, &h, &mi, &se);
            t = make_local(y, mo, d, (unsigned)hh, (unsigned)mm, (unsigned)ss);
        } else {
            int y; unsigned mo, d, h, mi, se;
            split_local(t, &y, &mo, &d, &h, &mi, &se);
            t = make_local(y, mo, d, (unsigned)hh, (unsigned)mm, (unsigned)ss);
        }
        sys_call1(SYS_SETTIME, (u64)t);
        printf("Clock set to %02d:%02d:%02d\n", hh, mm, ss);
        return;
    }
    t = (long long)sys_call0(SYS_GETTIME);
    if (t <= 0) { printf("The system clock is not set.\n"); return; }
    {
        int y; unsigned mo, d, h, mi, se;
        split_local(t, &y, &mo, &d, &h, &mi, &se);
        printf("Current time: %02d:%02d:%02d\n", h, mi, se);
        printf("Date: %04u-%02u-%02u\n", y, mo, d);
    }
}

static void cmd_cls(void)
{
    struct ipc_msg c;
    zero_msg(&c);
    c.code = MSG_CLS;
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&c);
}

static void cmd_echo(int argc, char** argv)
{
    int i;
    for (i = 1; i < argc; ++i) {
        printf("%s", argv[i]);
        if (i + 1 < argc) printf(" ");
    }
    printf("\n");
}

/* 启动一个可执行映像并可选地传命令行。
 * 消息 data 布局 = "路径" 0 "命令行" 0：VFS 取第一段解析路径，
 * 第二段原样交给内核，内核再拷进子进程 0x580000 的参数页。
 * 这里不报错——调用方常常要先试一个路径再试另一个，
 * 只有所有尝试都失败时才由调用方统一报告。 */
static i64 run_image(const char* prog, const char* args)
{
    struct ipc_msg m;
    u32 n = 0, i;

    zero_msg(&m);
    m.code = SYS_EXECVE;
    while (prog[n] && n + 2 < IPC_DATA_MAX) { m.data[n] = (u8)prog[n]; ++n; }
    m.data[n++] = 0;
    if (args && args[0]) {
        for (i = 0; args[i] && n + 2 < IPC_DATA_MAX; ++i)
            m.data[n++] = (u8)args[i];
        m.data[n++] = 0;
    }
    m.len = n;
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return m.ret;
}

/* VFS 返回的负数错误码 -> 人话 */
static void report_exec_error(const char* what, i64 err)
{
    printf("Unable to start %s (err %d)\n", what, (int)err);
    switch ((int)err) {
    case -2: printf("  file not found, or it is a directory\n"); break;
    case -3: printf("  size out of range (not an executable image)\n"); break;
    case -4: printf("  file is fragmented on disk; cannot map it in place\n"); break;
    case -5: printf("  kernel rejected the image (bad header or loader error)\n"); break;
    case -6: printf("  32-bit PE32 image needs its DLLs in C:/WINDOWS/SYSWOW64\n"); break;
    default: break;
    }
}

/* 等待子进程退出：全屏程序（texte）要独占键盘与屏幕，
 * shell 必须等它结束再回到提示符，否则两边抢键盘。 */
static void wait_exit(i64 tid)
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
        if (!alive) return;             /* 槽位已空或已标 DEAD */
        msleep_simple(120000);
    }
}

/* 把 argv[i..argc-1] 拼成一条以空格分隔的命令行 */
static void join_args(int argc, char** argv, int from, char* out, u32 cap)
{
    u32 n = 0;
    int i;
    out[0] = 0;
    for (i = from; i < argc; ++i) {
        const char* s = argv[i];
        if (i > from && n + 1 < cap) out[n++] = ' ';
        while (*s && n + 1 < cap) out[n++] = *s++;
    }
    out[n] = 0;
}

/* SYSTEM32 里的自带程序：找不到就退回单纯名字（VFS 按当前目录解析） */
static i64 run_tool(const char* name, const char* args, int wait)
{
    i64 tid;
    char path[64];
    snprintf(path, sizeof(path), "C:\\WINDOWS\\SYSTEM32\\%s", name);
    tid = run_image(path, args);
    if (tid < 0) tid = run_image(name, args);       /* 兜底：当作普通文件名再试一次 */
    if (tid < 0) {
        if (!g_quiet) report_exec_error(name, tid);
    } else {
        if (!g_quiet) printf("Started process %d\n", (int)tid);
        if (g_bg) job_add((u32)tid, name);
        if (wait) {
            wait_exit(tid);
            job_clear((u32)tid);
        }
    }
    return tid;
}

static void cmd_run(int argc, char** argv)
{
    char args[IPC_DATA_MAX];
    join_args(argc, argv, 2, args, sizeof(args));
    run_tool(argv[1], args, !g_bg);
}

/* 系统历史：按阶段回顾这条引导链真正做过的事，末尾带出品署名。
   VER 与横幅保持只写 Strange OS，署名只出现在这里和「关于」窗口。 */
static void cmd_history(void)
{
    printf("Strange OS - system history\n");
    printf("---------------------------\n");
    printf("  boot      BIOS VBE + UEFI GOP, both auto-scan the largest\n");
    printf("            32bpp widescreen linear framebuffer.\n");
    printf("  kernel    x86-64 long mode microkernel: pmm/vmm/sched/ipc/irq.\n");
    printf("  drivers   ring3 services: console, VFS, shell, netd.\n");
    printf("  fs        FAT32 volumes, symlinks, hard links, locks, fsck.\n");
    printf("  devices   device table, hotplug events, real IRQ routing.\n");
    printf("  compat    PE32+ and PE32 (WOW64) with kernel32 + msvcrt.\n");
    printf("  network   TCP/IP stack, DHCP, DNS, NTP, IPv6 ping.\n");
    printf("\n");
    printf("  Produced by Aircraft Stdio / Feiji Studio (飞机工作室).\n");
    printf("  Open source. Type help to see all commands.\n");
}

/* 显示能力：开机时引导链自动扫描最大宽屏模式，运行时可再调整 */
static void cmd_res(void)
{
    struct gop_info gi;
    u8* p = (u8*)&gi;
    int i;
    for (i = 0; i < (int)sizeof(gi); ++i) p[i] = 0;
    if (sys_call1(SYS_GOPINFO, (u64)&gi) != 0) {
        printf("res: no linear framebuffer available\n");
        return;
    }
    printf("display: %ux%u, 32bpp, stride %u\n",
           (unsigned)gi.width, (unsigned)gi.height, (unsigned)gi.stride);
    printf("presets: 1024x768 1280x720 1280x1024 1600x1200 1920x1080 2560x1600\n");
    printf("usage:   setres <width>x<height>\n");
    printf("zoom:    Ctrl+mouse wheel or Ctrl+/- to scale text\n");
}

static void cmd_setres(int argc, char** argv)
{
    struct ipc_msg m;
    const char* s;
    u32 w = 0, h = 0;
    i64 r;
    if (argc < 2) { printf("Usage: setres <width>x<height>\n"); return; }
    s = argv[1];
    while (*s >= '0' && *s <= '9') { w = w * 10 + (u32)(*s - '0'); ++s; }
    if (*s == 'x' || *s == 'X') {
        ++s;
        while (*s >= '0' && *s <= '9') { h = h * 10 + (u32)(*s - '0'); ++s; }
    }
    if (!w || !h || *s) { printf("Usage: setres <width>x<height>\n"); return; }
    console_req(&m, MSG_CONSOLE_SETRES, NULL, 0);
    m.a0 = w;
    m.a1 = h;
    r = sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
    if (r == 0) printf("resolution set to %ux%u\n", (unsigned)w, (unsigned)h);
    else        printf("setres failed (%d)\n", (int)r);
}

/* 把当前语言通知 console，让它重绘桌面 */
static void lang_notify(void)
{
    struct ipc_msg m;
    console_req(&m, MSG_CONSOLE_LANG, NULL, 0);
    m.a0 = (u64)g_shell_lang;
    if (g_user_name[0]) {
        u32 i;
        for (i = 0; g_user_name[i] && i + 1 < IPC_DATA_MAX; ++i)
            m.data[i] = (u8)g_user_name[i];
        m.len = i;
    }
    /* 必须同步 CALL：SEND 是异步的，console 还没读完缓冲 shell 就
       复用它做下一次请求，会把字符回灌进命令行（实测出现 'Cver'）。 */
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
}

/* 从注册表读取该用户的语言偏好 */
static void lang_load(const char* name)
{
    char key[80], buf[16];
    i64 n;
    snprintf(key, sizeof(key), "HKU/%s/Language", name ? name : "default");
    buf[0] = 0;
    n = sys_call6(SYS_REG_GET, (i64)(u64)(void*)key,
                  (i64)(u64)(void*)"Locale", (i64)(u64)(void*)buf,
                  (i64)sizeof(buf) - 1, 0, 0);
    g_shell_lang = (n > 0 && buf[0] == 'e') ? 1 : 0;
}

/* 把当前语言写进该用户的注册表项 */
static void lang_save(const char* name)
{
    char key[80], val[8];
    snprintf(key, sizeof(key), "HKU/%s/Language", name ? name : "default");
    snprintf(val, sizeof(val), "%s", g_shell_lang ? "en" : "zh");
    sys_call6(SYS_REG_SET, (i64)(u64)(void*)key,
              (i64)(u64)(void*)"Locale", (i64)(u64)(void*)val,
              0, 0, 0);
}

static void cmd_lang(int argc, char** argv)
{
    if (argc >= 2) {
        if (strcasecmp(argv[1], "zh") == 0 || strcasecmp(argv[1], "cn") == 0 ||
            strcasecmp(argv[1], "中文") == 0) {
            g_shell_lang = 0;
        } else if (strcasecmp(argv[1], "en") == 0 ||
                   strcasecmp(argv[1], "English") == 0) {
            g_shell_lang = 1;
        } else {
            printf(SL("用法：lang [zh|en]\n", "Usage: lang [zh|en]\n"));
            return;
        }
        lang_save(g_user_name[0] ? g_user_name : "default");
        lang_notify();
    }
    printf(SL("当前语言：简体中文（命令、提示均已切换）\n",
              "Language: English (commands and prompts updated)\n"));
}

/* 显示刷新帧率：向 console 查询最近一秒的刷新次数 */
static void cmd_fps(void)
{
    struct ipc_msg m;
    i64 fps;
    console_req(&m, MSG_CONSOLE_FPS, NULL, 0);
    if (sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m) < 0) {
        printf("fps: console service unavailable\n");
        return;
    }
    fps = m.ret;
    if (fps < 0) fps = 0;
    printf("Display refresh: %lld fps (target 80)\n", (long long)fps);
}

/* CPU 时间：来自内核的时钟 tick 记账 */
static void cmd_cpu(void)
{
    u64 cpu[3];
    unsigned idle_pct, busy_pct;
    cpu[0] = cpu[1] = cpu[2] = 0;
    sys_call1(SYS_CPUINFO, (u64)cpu);
    idle_pct = cpu[0] ? (unsigned)(cpu[1] * 100ULL / cpu[0]) : 0;
    /* busy 用补数，避免两个独立整除各自截断后出现 98% + 1% = 99% */
    busy_pct = cpu[0] ? 100u - idle_pct : 0;
    printf("CPU time: %llu ticks (idle %llu, busy %llu)\n",
           (unsigned long long)cpu[0], (unsigned long long)cpu[1],
           (unsigned long long)cpu[2]);
    printf("CPU:      %u percent idle, %u percent busy\n", idle_pct, busy_pct);
}

static void cmd_mem(void)
{
    u64 info[2];
    info[0] = info[1] = 0;
    sys_call1(SYS_MEMINFO, (u64)info);
    printf("Memory: total %llu pages, free %llu pages\n",
           (unsigned long long)info[0], (unsigned long long)info[1]);
    printf("        total %llu KiB, free %llu KiB\n",
           (unsigned long long)(info[0] * 4ULL),
           (unsigned long long)(info[1] * 4ULL));
}

/* Windows 任务管理器风格的进程列表，含 PID 0 System Idle Process */
static void cmd_ps(void)
{
    struct proc_info procs[16];
    u64 cpu[3];
    i64 n = sys_call2(SYS_PSLIST, (u64)procs, 16);
    int i;
    cpu[0] = cpu[1] = cpu[2] = 0;
    sys_call1(SYS_CPUINFO, (u64)cpu);
    printf(" PID  STATE  CPU   NAME\n");
    printf(" ---  -----  ----  --------------------\n");
    if (n < 0) n = 0;
    if (n > 16) n = 16;
    for (i = 0; i < (int)n; ++i) {
        unsigned pct;
        const char* st = "OTHER ";
        pct = cpu[0] ? (unsigned)(procs[i].cpu_ticks * 100ULL / cpu[0]) : 0;
        if (procs[i].state == PROC_STATE_RUNNING)      st = "RUN   ";
        else if (procs[i].state == PROC_STATE_READY)   st = "READY ";
        else if (procs[i].state == PROC_STATE_BLOCKED) st = "WAIT  ";
        else if (procs[i].state == PROC_STATE_DEAD)    st = "DEAD  ";
        printf(" %3d  %s  %3u   %s\n", (int)procs[i].tid, st, pct,
               procs[i].is_idle ? "System Idle Process" : procs[i].name);
    }
}

/* Windows VOL [drive:] */
static void cmd_vol(const char* path)
{
    vfs_volume(path);
}

static void cmd_ver(void)
{
    printf("Strange OS\n");
}

/* ============================================================
 * FS 进阶命令：ln / readlink / rm / lock / locks / fsck
 * 设备框架命令：devlist / devinfo / devreg / devev
 *
 * 命令名一律小写；分发用 strcasecmp，所以输入大写也能用。
 * 带文本的回复走内核 COPY_DATA 回写，缓冲放静态区而不是栈上。
 * ============================================================ */
static char g_sys_buf[1024];

static void cmd_link(int argc, char** argv)
{
    int sym = 0, base = 1;
    i64 r;

    if (argc > 1 && strcasecmp(argv[1], "-s") == 0) { sym = 1; base = 2; }
    if (argc < base + 2) {
        printf("Usage: ln [-s] <target> <linkname>\n");
        return;
    }
    r = sys_call6(sym ? SYS_SYMLINK : SYS_LINK,
                  (i64)(u64)(void*)argv[base],
                  (i64)(u64)(void*)argv[base + 1], 0, 0, 0, 0);
    if (r == 0)
        printf("%s link created: %s -> %s\n", sym ? "symbolic" : "hard",
               argv[base + 1], argv[base]);
    else if (r == -2) printf("ln: %s already exists\n", argv[base + 1]);
    else if (r == -3) printf("ln: cross-volume hard link is not allowed\n");
    else printf("ln: failed (error %d)\n", (int)r);
}

static void cmd_readlink(int argc, char** argv)
{
    i64 n;
    if (argc < 2) { printf("Usage: readlink <linkname>\n"); return; }
    g_sys_buf[0] = 0;
    n = sys_call6(SYS_READLINK, (i64)(u64)(void*)argv[1],
                  (i64)(u64)(void*)g_sys_buf, (i64)sizeof(g_sys_buf), 0, 0, 0);
    if (n < 0) { printf("readlink: not a symbolic link\n"); return; }
    if (n < (i64)sizeof(g_sys_buf)) g_sys_buf[n] = 0;
    printf("%s\n", g_sys_buf);
}

static void cmd_rm(int argc, char** argv)
{
    i64 r;
    if (argc < 2) { printf("Usage: rm <file>\n"); return; }
    r = sys_call6(SYS_UNLINK, (i64)(u64)(void*)argv[1], 0, 0, 0, 0, 0);
    if (r == 0) printf("removed %s\n", argv[1]);
    else if (r == -3) printf("rm: %s is locked by another process\n", argv[1]);
    else printf("rm: cannot remove %s\n", argv[1]);
}

static void cmd_lock(int argc, char** argv)
{
    u32 mode = 2;
    i64 r;
    if (argc < 2) { printf("Usage: lock <file> [shared|exclusive|off]\n"); return; }
    if (argc > 2) {
        if (strcasecmp(argv[2], "off") == 0) mode = 0;
        else if (strcasecmp(argv[2], "shared") == 0) mode = 1;
    }
    r = sys_call6(SYS_LOCKFILE, (i64)(u64)(void*)argv[1], (i64)mode,
                  0, 0, 0, 0);
    if (r == 0) printf("lock: %s %s\n", argv[1],
                       mode == 0 ? "released" : mode == 1 ? "shared" : "exclusive");
    else if (r == -2) printf("lock: conflict on %s\n", argv[1]);
    else printf("lock: failed\n");
}

/* style=1：a0 就是缓冲、a1 是容量（devlist / locks / fsck）；
   style=0：a0 是名字/路径、a1 缓冲、a2 容量（devinfo / readlink）。 */
static void cmd_text_call(u32 code, u64 a0, int style)
{
    i64 n;
    g_sys_buf[0] = 0;
    if (style)
        n = sys_call6(code, (i64)(u64)(void*)g_sys_buf,
                      (i64)sizeof(g_sys_buf), 0, 0, 0, 0);
    else
        n = sys_call6(code, (i64)a0, (i64)(u64)(void*)g_sys_buf,
                      (i64)sizeof(g_sys_buf), 0, 0, 0);
    if (n <= 0) { printf("(empty)\n"); return; }
    if (n < (i64)sizeof(g_sys_buf)) g_sys_buf[n] = 0;
    printf("%s", g_sys_buf);
    if (g_sys_buf[n - 1] != '\n') printf("\n");
}

/* PCI 扫描结果和 devlist 一样按 NEXT= 自动翻页 */
static void cmd_pci(void)
{
    u32 start = 0;
    int round;
    for (round = 0; round < 8; ++round) {
        i64 n;
        u32 next = 0;
        char* q;
        g_sys_buf[0] = 0;
        n = sys_call6(SYS_PCI_LIST, (i64)(u64)(void*)g_sys_buf,
                      (i64)sizeof(g_sys_buf), (i64)start, 0, 0, 0);
        if (n <= 0) { if (!round) printf("(no PCI devices)\n"); return; }
        if (n < (i64)sizeof(g_sys_buf)) g_sys_buf[n] = 0;
        for (q = g_sys_buf; *q; ++q) {
            if (q[0] == 'N' && q[1] == 'E' && q[2] == 'X' &&
                q[3] == 'T' && q[4] == '=') {
                int k = 5;
                while (q[k] >= '0' && q[k] <= '9') {
                    next = next * 10 + (u32)(q[k] - '0');
                    ++k;
                }
                *q = 0;
                break;
            }
        }
        printf("%s", g_sys_buf);
        if (!next || next <= start) break;
        start = next;
    }
}

static void cmd_devlist(int argc, char** argv)
{
    u32 start = 0;
    int round;

    if (argc > 1 && strcasecmp(argv[1], "/pci") == 0) {
        cmd_pci();
        return;
    }
    if (argc > 1 && strcasecmp(argv[1], "/irqs") == 0) {
        cmd_text_call(SYS_DEV_IRQLIST, 0, 1);
        return;
    }
    if (argc > 1 && strcasecmp(argv[1], "/events") == 0) {
        i64 n;
        g_sys_buf[0] = 0;
        n = sys_call6(SYS_DEV_EVENT, 0,
                      (i64)(u64)(void*)g_sys_buf, (i64)sizeof(g_sys_buf),
                      0, 0, 0);
        if (n <= 0) { printf("(no device events)\n"); return; }
        if (n < (i64)sizeof(g_sys_buf)) g_sys_buf[n] = 0;
        printf("%s", g_sys_buf);
        if (g_sys_buf[n - 1] != '\n') printf("\n");
        return;
    }
    /* 设备表可能超过单次 IPC 的 512 字节：按 NEXT= 标记自动翻页 */
    for (round = 0; round < 8; ++round) {
        i64 n;
        u32 next = 0;
        char* q;
        g_sys_buf[0] = 0;
        n = sys_call6(SYS_DEV_LIST, (i64)(u64)(void*)g_sys_buf,
                      (i64)sizeof(g_sys_buf), (i64)start, 0, 0, 0);
        if (n <= 0) { if (!round) printf("(no devices)\n"); return; }
        if (n < (i64)sizeof(g_sys_buf)) g_sys_buf[n] = 0;
        for (q = g_sys_buf; *q; ++q) {
            if (q[0] == 'N' && q[1] == 'E' && q[2] == 'X' &&
                q[3] == 'T' && q[4] == '=') {
                int k = 5;
                while (q[k] >= '0' && q[k] <= '9') {
                    next = next * 10 + (u32)(q[k] - '0');
                    ++k;
                }
                *q = 0;                 /* 标记不显示给用户 */
                break;
            }
        }
        printf("%s", g_sys_buf);
        if (!next || next <= start) break;
        start = next;
    }
}

static void cmd_devinfo(int argc, char** argv)
{
    if (argc < 2) { printf("Usage: devinfo <name>\n"); return; }
    cmd_text_call(SYS_DEV_INFO, (u64)(u64)(void*)argv[1], 0);
}

static void cmd_devreg(int argc, char** argv)
{
    i64 r;
    if (argc < 4) {
        printf("Usage: devreg <name> <class> <driver> [on|off]\n");
        return;
    }
    r = sys_call6(SYS_DEV_REG, (i64)(u64)(void*)argv[1],
                  (i64)(u64)(void*)argv[2], (i64)(u64)(void*)argv[3],
                  (argc > 4 && strcasecmp(argv[4], "off") == 0) ? 0 : 1,
                  0, 0);
    printf("devreg: %s %s (%d)\n", argv[1],
           (argc > 4 && strcasecmp(argv[4], "off") == 0) ? "detached" : "attached",
           (int)r);
}

static void cmd_devev(int argc, char** argv)
{
    char text[80];
    if (argc < 3) { printf("Usage: devev <kind> <name>\n"); return; }
    snprintf(text, sizeof(text), "%s %s", argv[1], argv[2]);
    sys_call6(SYS_DEV_EVENT, 1, (i64)(u64)(void*)text, 0, 0, 0, 0);
    printf("dev: event %s recorded\n", text);
}

static void cmd_devirq(int argc, char** argv)
{
    int line = 0, ep = 0, i;
    i64 r;
    if (argc < 4) {
        printf("Usage: devirq <line> <endpoint> <name> [on|off]\n");
        return;
    }
    for (i = 0; argv[1][i] >= '0' && argv[1][i] <= '9'; ++i)
        line = line * 10 + (argv[1][i] - '0');
    for (i = 0; argv[2][i] >= '0' && argv[2][i] <= '9'; ++i)
        ep = ep * 10 + (argv[2][i] - '0');
    r = sys_call6(SYS_DEV_IRQ, (i64)line, (i64)ep,
                  (i64)(u64)(void*)argv[3],
                  (argc > 4 && strcasecmp(argv[4], "off") == 0) ? 0 : 1,
                  0, 0);
    printf("devirq: irq %d -> endpoint %d (%s) %s\n", line, ep, argv[3],
           (argc > 4 && strcasecmp(argv[4], "off") == 0) ? "unbound" :
           (r == 0 ? "bound" : "failed"));
}

static void cmd_help(void)
{
    printf(SL("语言 / Language: lang [zh|en]  -  跟随登录用户\n\n",
              "Language: lang [zh|en]  -  follows the logged-in user\n\n"));
    printf("Available commands:\n");
    printf("  dir [path]        List directory contents\n");
    printf("  cd  [path]        Change or show current directory\n");
    printf("  cd /D D:\\DATA    Change drive AND directory\n");
    printf("  C:  D:            Switch current drive\n");
    printf("  type <file>       Print a text file\n");
    printf("  cls               Clear the screen\n");
    printf("  echo <text>       Print text\n");
    printf("  ver               Show the system title\n");
    printf("  login [user pass] Log in; logout / whoami / userlist\n");
    printf("  useradd <n> <p>   Create an account; userdel <name> removes it\n");
    printf("  date              Show the system date and time\n");
    printf("  time [hh:mm:ss]   Show or set the system clock\n");
    printf("  vol [drive:]      Show volume label and serial number\n");
    printf("  run <prog>        Run ELF64 / PE32+ / PE32 .EXE from C: or D:\n");
    printf("  history           System history, milestones and producer\n");
    printf("  res / setres      Show or change screen resolution at runtime\n");
    printf("  lang [zh|en]      Interface language (follows the logged-in user)\n");
    printf("  run cmd > file    Redirect the output into a file\n");
    printf("  sh <file.sh>      Run a batch script (also: type the .sh name)\n");
    printf("  set/if/goto/for   Script variables, conditions, labels, loops\n");
    printf("  notice [/clear]   Show service notifications (NTP status etc.)\n");
    printf("  log [/clear]      Show or clear the kernel ring log\n");
    printf("  crash [/save]     Show the last crash dump; /save writes CRASH.DMP\n");
    printf("  reg [get|set|del] Application registry (C:/SYSTEM/REGISTRY.DAT)\n");
    printf("  ln [-s] <t> <l>  Create a hard or symbolic link\n");
    printf("  readlink / rm     Show a link target / remove a directory entry\n");
    printf("  lock / locks      Lock a file (shared|exclusive|off) / list locks\n");
    printf("  fsck              Check both FAT volumes for consistency\n");
    printf("  devlist [/events] List devices / hotplug events; /irqs shows IRQ routes\n");
    printf("  pci              Scan PCI bus (vendor/device, BAR, IRQ); devlist /pci too\n");
    printf("  devinfo <name>    Show details of one device\n");
    printf("  devreg/devev/devirq  Register drivers, log events, bind IRQ lines\n");
    printf("  run cmd | cmd     Pipe one command into the next\n");
    printf("  run cmd &         Run in the background; jobs lists them\n");
    printf("  shutdown/halt/reboot  Power off or restart the machine\n");
    printf("  texte [file]      Full-screen vim-style text editor\n");
    printf("  stpp <file.cpp>   Compile C++ to a Linux-compatible ELF64 program (st++)\n");
    printf("  dump <file>       Print a file as hex (export to the host machine)\n");
    printf("  mem               Show physical memory statistics\n");
    printf("  cpu               Show CPU time and idle percentage\n");
    printf("  fps               Show display refresh rate (frames per second)\n");
    printf("  ps                List processes and CPU usage\n");
    printf("  clip [text]       Show / set the system clipboard\n");
    printf("  clip /C           Clear the clipboard\n");
    printf("  font [name]       List or switch dot-matrix fonts in C:\\FONTS\n");
    printf("  chcp [65001|936]  Show / set the system text code page (UTF-8 default)\n");
    printf("\n");
    printf("Networking (IPv4 + IPv6 / TCP + UDP):\n");
    printf("  ipconfig [/ALL]   Show IP config, MAC, DNS, IPv6, statistics\n");
    printf("  ipconfig /SET <ip> <mask> <gw>   Set a static IPv4 address\n");
    printf("  ipconfig /RENEW   Renew the DHCP lease\n");
    printf("  ntp [/set host]   NTP clock status; /set switches the server\n");
    printf("  ping  <host|ip>   ICMPv4 echo\n");
    printf("  ping6 <ipv6>      ICMPv6 echo\n");
    printf("  arp -A            Show ARP / IPv6 neighbor cache\n");
    printf("  route PRINT       Show IPv4 / IPv6 routing tables\n");
    printf("  netstat           Show TCP/UDP sockets and connection states\n");
    printf("  nslookup <name>   DNS A query\n");
    printf("  socket <TCP|UDP> <port>   Open a socket, returns fd\n");
    printf("  connect <fd> <host> <port> / SEND / RECV / CLOSE\n");
    printf("  httpget <host-ip> <path>  HTTP/1.0 GET over TCP\n");
    printf("  get <url> [path] [-t n]   Multi-thread downloader (HTTP/HTTPS)\n");
    printf("  help              Show this help\n");
    printf("  exit              Leave the shell\n");
    printf("\n");
    printf("  Left/Right Home/End  Move the CMD insertion caret\n");
    printf("  Up/Down              Command history | Insert: overtype\n");
    printf("  Ctrl+C copy | Ctrl+V paste | Ctrl+X cut | Ctrl+A copy screen\n");
    printf("  Shift+arrows select text | Shift+Ins paste\n");
    printf("  Mouse: click=set caret, drag=select+copy, right=menu\n");
    printf("  Right-click menu: Copy / Paste / Cut / Select All / Zoom\n");
    printf("  Wheel=scroll output history | Middle-click=page through history\n");
    printf("  IME: tap Shift to toggle Chinese pinyin input; type pinyin, 1-9\n");
    printf("  picks a candidate, Space picks the first, Esc/Backspace cancels.\n");
    printf("\n");
    printf("  Paths accept both '\\' and '/': DIR C:/WINDOWS == DIR C:\\WINDOWS\n");
    printf("  Drives: C: (system), D: (data); each keeps its own directory.\n");
}

/* ---------------- 命令行标题：按 os_20261120_2023 版，只输出引导方式 ---------------- */
static void banner(void)
{
    struct boot_info bi;
    memset(&bi, 0, sizeof(bi));
    if (sys_call1(SYS_BOOTINFO, (u64)&bi) == 0)
        printf("%s\n", bi.boot_mode == BOOT_MODE_UEFI ? "UEFI" : "BIOS");
}

/* ---------------- FONT：C:\FONTS 点阵字体切换 ---------------- */
/* 把用户输入的中文别名映射为 .FNT 短名；英文短名原样返回。 */
static const char* font_alias(const char* s)
{
    if (!s) return NULL;
    if (strcasecmp(s, "KAITI") == 0 ||
        strcmp(s, "\xE6\xA5\xB7\xE4\xBD\x93") == 0)          return "KAITI";     /* 楷体 */
    if (strcasecmp(s, "FANGSONG") == 0 ||
        strcmp(s, "\xE4\xBB\xBF\xE5\xAE\x8B\xE4\xBD\x93") == 0) return "FANGSONG"; /* 仿宋体 */
    if (strcasecmp(s, "SIMSUN") == 0 ||
        strcmp(s, "\xE6\x96\xB0\xE5\xAE\x8B\xE4\xBD\x93") == 0) return "SIMSUN";  /* 新宋体 */
    if (strcasecmp(s, "MSGOTHIC") == 0 ||
        strcmp(s, "MS Gothic") == 0)                         return "MSGOTHIC";
    if (strcasecmp(s, "CASCADIA") == 0 ||
        strcasecmp(s, "CASCADIOMONO") == 0)                  return "CASCADIA";
    if (strcasecmp(s, "CASCODE") == 0 ||
        strcasecmp(s, "CASCADIACODE") == 0)                  return "CASCODE";
    if (strcasecmp(s, "CONSOLA") == 0)                       return "CONSOLA";
    return s;
}

static void cmd_font(int argc, char** argv)
{
    struct ipc_msg m;
    const char* name;
    if (argc > 1) {
        name = font_alias(argv[1]);
        console_req(&m, MSG_FONT_SET, name, (u32)strlen(name));
        sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
        if (m.ret > 0)
            printf("Font: %s\n", name);
        else
            printf("Font not found: %s\n", argv[1]);
        return;
    }
    printf("Available fonts (C:\\FONTS):\n");
    console_req(&m, MSG_FONT_LIST, NULL, 0);
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
    if (m.ret < 0) { printf("Font service unavailable.\n"); return; }
    m.data[IPC_DATA_MAX - 1] = 0;
    printf("%s", (char*)m.data);
    printf("Usage: font <name>   e.g. font CONSOLA / font \xE6\xA5\xB7\xE4\xBD\x93\n");
}

/* ---------------- 命令分发 ---------------- */

/* ============================================================
 * 电源管理 + 作业控制
 *
 *   shutdown / reboot / halt   关机与重启（内核直接操作 ACPI / 键盘控制器）
 *   cmd > file                 输出重定向到文件
 *   cmd | cmd                  管道（用临时文件承接，按顺序传递）
 *   cmd &                      后台运行
 *   jobs                       列出后台作业
 *
 * 重定向的做法：shell 通过 VFS 打开目标文件拿到句柄，再用 SYS_SETOUT /
 * SYS_SETIN 告诉内核「本进程的 stdout/stdin 换成这个句柄」。内核在转发
 * write/read 时改写 fd，子进程 spawn 时继承这两个句柄，于是输出自然落到
 * 文件里。
 * ============================================================ */
#define PIPE_FILE  "C:/TEMP/PIPE.TXT"
#define MAX_JOBS   8

struct job {
    u32  tid;
    char name[28];
};
static struct job g_jobs[MAX_JOBS];
static int  g_job_n;
static void job_add(u32 tid, const char* name)
{
    int i;
    if (g_job_n >= MAX_JOBS) return;
    for (i = 0; i < g_job_n; ++i)
        if (g_jobs[i].tid == tid) return;
    g_jobs[g_job_n].tid = tid;
    strncpy(g_jobs[g_job_n].name, name, sizeof(g_jobs[0].name) - 1);
    g_jobs[g_job_n].name[sizeof(g_jobs[0].name) - 1] = 0;
    ++g_job_n;
}

static void job_clear(u32 tid)
{
    int i, j;
    for (i = j = 0; i < g_job_n; ++i)
        if (g_jobs[i].tid != tid) {
            if (i != j) g_jobs[j] = g_jobs[i];
            ++j;
        }
    g_job_n = j;
}

/* jobs：列出后台作业及其状态 */
static void cmd_jobs(void)
{
    struct proc_info procs[16];
    i64 n = sys_call2(SYS_PSLIST, (u64)procs, 16);
    int i;

    if (g_job_n == 0) { printf("No active jobs.\n"); return; }
    printf("%-6s %-20s %s\n", "PID", "NAME", "STATE");
    for (i = 0; i < g_job_n; ++i) {
        const char* st = "dead";
        int alive = 0;
        i64 k;
        for (k = 0; k < n; ++k)
            if ((u32)procs[k].tid == g_jobs[i].tid) {
                alive = 1;
                st = (procs[k].state == PROC_STATE_DEAD) ? "dead" : "running";
                break;
            }
        if (!alive) {                  /* 已经退出了，作业表里清掉 */
            job_clear(g_jobs[i].tid);
            --i;
            continue;
        }
        printf("%-6u %-20s %s\n", g_jobs[i].tid, g_jobs[i].name, st);
    }
    if (g_job_n == 0) printf("(no jobs)\n");
}

/* 电源管理 */
static void cmd_power(int what)
{
    printf("%s...\n", what == 0 ? "Shutting down" : "Rebooting");
    sys_call0(what == 0 ? SYS_SHUTDOWN : SYS_REBOOT);
    printf("System did not respond.\n");
}


/* 打开文件拿到 VFS 句柄；失败返回 -1。
 * 直接 IPC 调 VFS 时：路径放在消息 data 里，打开标志放 a1。 */
static int vfs_open_fd(const char* path, u32 flags)
{
    struct ipc_msg m;
    vfs_req(&m, SYS_OPEN, 0, flags, path, (u32)strlen(path));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return (int)m.ret;
}

/* ============================================================
 * 日志与转储：log / crash
 *
 * 内核把 kprintf 的输出同时留一份到 8 KiB 环形日志；ring3 异常或
 * kpanic 时另存一份寄存器现场。这里读出来给用户看，也可以落盘。
 * ============================================================ */
static void cmd_log(int argc, char** argv)
{
    static char buf[8192];      /* 静态区，别放 4 KiB 的用户栈上 */
    i64 n;
    if (argc > 1 && strcasecmp(argv[1], "/clear") == 0) {
        sys_call0(SYS_KLOGCLEAR);
        printf("Kernel log and crash record cleared.\n");
        return;
    }
    n = sys_call2(SYS_KLOG, (u64)(u64*)buf, (u64)sizeof(buf));
    if (n <= 0) { printf("(kernel log is empty)\n"); return; }
    sys_write(1, buf, (u64)n);
    if (buf[n - 1] != '\n') printf("\n");
}

/* 查看服务通知（netd 的 NTP 状态等不再直接上屏，统一放这里） */
static void cmd_notice(int argc, char** argv)
{
    static char buf[4096];      /* 静态区，别放 4 KiB 用户栈上 */
    i64 n;
    if (argc > 1 && strcasecmp(argv[1], "/clear") == 0) {
        sys_call2(SYS_NOTICE_PUSH, 0, 0);    /* a0=0 表示控制操作，a1=0 清空 */
        printf("Notifications cleared.\n");
        return;
    }
    n = sys_call2(SYS_NOTICE_LIST, (u64)(u64*)buf, (u64)sizeof(buf));
    if (n <= 0) { printf("(no notifications)\n"); return; }
    sys_write(1, buf, (u64)n);
}

/* 用 VFS IPC 把一段文本写进文件（先截断再写） */
static int vfs_write_file(const char* path, const char* data, u32 len)
{
    struct ipc_msg m;
    char p[80];
    int fd;
    u32 off = 0;

    strncpy(p, path, sizeof(p) - 1);
    p[sizeof(p) - 1] = 0;
    vfs_req(&m, SYS_OPEN, 0, O_WRONLY | O_CREAT | O_TRUNC, p,
            (u32)strlen(p));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret < 3) return -1;
    fd = (int)m.ret;

    while (off < len) {
        u32 chunk = len - off;
        if (chunk > IPC_DATA_MAX) chunk = IPC_DATA_MAX;
        vfs_req(&m, SYS_WRITE, (u64)fd, chunk, data + off, chunk);
        m.len = chunk;
        sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
        off += chunk;
    }
    vfs_req(&m, SYS_CLOSE, (u64)fd, 0, NULL, 0);
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return (int)len;
}

static void cmd_crash(int argc, char** argv)
{
    static char buf[1024];
    i64 n = sys_call2(SYS_CRASHINFO, (u64)(u64*)buf, (u64)sizeof(buf));
    if (n <= 0) {
        printf("No crash recorded. The system is running normally.\n");
        return;
    }
    if (argc > 1 && strcasecmp(argv[1], "/save") == 0) {
        if (vfs_write_file("C:/SYSTEM/CRASH.DMP", buf, (u32)n) < 0)
            printf("crash: cannot write C:/SYSTEM/CRASH.DMP\n");
        else
            printf("Crash dump saved to C:/SYSTEM/CRASH.DMP (%d bytes)\n",
                   (int)n);
    }
    sys_write(1, buf, (u64)n);
    if (buf[n - 1] != '\n') printf("\n");
}

/* 应用注册表：reg [list] / get / set / del */
static void cmd_reg(int argc, char** argv)
{
    static char buf[1024];
    char val[256];
    i64 n;

    if (argc >= 4 && strcasecmp(argv[1], "get") == 0) {
        n = sys_call6(SYS_REG_GET, (i64)(u64)(void*)argv[2],
                      (i64)(u64)(void*)argv[3], (i64)(u64)(void*)buf,
                      (i64)sizeof(buf), 0, 0);
        if (n <= 0) printf("%s\\%s is not set\n", argv[2], argv[3]);
        else { sys_write(1, buf, (u64)n); printf("\n"); }
        return;
    }
    if (argc >= 5 && strcasecmp(argv[1], "set") == 0) {
        join_args(argc, argv, 4, val, sizeof(val));
        n = sys_call6(SYS_REG_SET, (i64)(u64)(void*)argv[2],
                      (i64)(u64)(void*)argv[3], (i64)(u64)(void*)val,
                      0, 0, 0);
        if (n < 0) printf("reg: cannot write the registry\n");
        else printf("reg: %s\\%s = %s\n", argv[2], argv[3], val);
        return;
    }
    if (argc >= 4 && strcasecmp(argv[1], "del") == 0) {
        (void)sys_call6(SYS_REG_DEL, (i64)(u64)(void*)argv[2],
                        (i64)(u64)(void*)argv[3], 0, 0, 0, 0);
        printf("reg: deleted %s\\%s\n", argv[2], argv[3]);
        return;
    }
    if (argc == 1 || strcasecmp(argv[1], "list") == 0) {
        n = sys_call6(SYS_REG_LIST, (i64)(u64)(void*)buf,
                      (i64)sizeof(buf), 0, 0, 0, 0);
        if (n <= 0) { printf("(registry is empty)\n"); return; }
        sys_write(1, buf, (u64)n);
        if (buf[n - 1] != '\n') printf("\n");
        return;
    }
    printf("Usage: reg [list] | get <key> <name> | "
           "set <key> <name> <value> | del <key> <name>\n");
}

/* ============================================================
 * 脚本引擎：.SH 批处理
 *
 *   sh <file.sh> [args]      %0 脚本名，%1..%9 参数
 *   set name=value           变量，用 %name% 展开
 *   echo / rem / # / ::      输出 / 注释
 *   if [not] exist <p> <cmd>    文件存在判断
 *   if [not] <a>==<b> <cmd>    字符串比较
 *   goto <label> / :label       跳转（标签预扫描，支持前后跳）
 *   for %i in (a b c) do <cmd> 逐项循环
 *   exit                        结束脚本
 *
 * 其它行原样交给 run_line，所以 > / | / & 在脚本里照样可用。
 * ============================================================ */
#define SH_BUF      8192
#define SH_LINES    160
#define SH_VARS     24
#define SH_LABELS   32
#define SH_MAXSTEP  2000

struct sh_var   { char n[24], v[96]; };
struct sh_label { char n[24]; int line; };

static char  g_sh_buf[SH_BUF];
static char* g_sh_lines[SH_LINES];
static int   g_sh_nlines;
static struct sh_var   g_sh_vars[SH_VARS];
static int   g_sh_nvars;
static struct sh_label g_sh_labels[SH_LABELS];
static int   g_sh_nlabels;
static char  g_sh_args[10][96];
static int   g_sh_in;

/* 分词：空格分隔，就地写 NUL */
static int sh_tokenize(char* line, char** argv, int max)
{
    int argc = 0;
    char* p = line;
    while (*p && argc < max) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        if (*p) *p++ = 0;
    }
    return argc;
}

static void sh_set(const char* name, const char* val)
{
    int i;
    for (i = 0; i < g_sh_nvars; ++i)
        if (strcasecmp(g_sh_vars[i].n, name) == 0) {
            strncpy(g_sh_vars[i].v, val, sizeof(g_sh_vars[i].v) - 1);
            g_sh_vars[i].v[sizeof(g_sh_vars[i].v) - 1] = 0;
            return;
        }
    if (g_sh_nvars >= SH_VARS) return;
    strncpy(g_sh_vars[g_sh_nvars].n, name, sizeof(g_sh_vars[0].n) - 1);
    g_sh_vars[g_sh_nvars].n[sizeof(g_sh_vars[0].n) - 1] = 0;
    strncpy(g_sh_vars[g_sh_nvars].v, val, sizeof(g_sh_vars[0].v) - 1);
    g_sh_vars[g_sh_nvars].v[sizeof(g_sh_vars[0].v) - 1] = 0;
    ++g_sh_nvars;
}

static const char* sh_get(const char* name)
{
    int i;
    if (name[0] >= '0' && name[0] <= '9' && !name[1])
        return g_sh_args[name[0] - '0'];
    for (i = 0; i < g_sh_nvars; ++i)
        if (strcasecmp(g_sh_vars[i].n, name) == 0) return g_sh_vars[i].v;
    return "";
}

/* 展开 %name% / %0..%9 / %i（for 变量）；%% 是字面 % */
static void sh_expand(const char* src, char* dst, u32 cap)
{
    u32 o = 0;
    while (*src && o + 1 < cap) {
        if (*src == '%') {
            const char* e;
            char nm[32], key[2];
            const char* v;
            u32 n, vl;
            char c1 = src[1];
            if (!c1) { dst[o++] = *src++; continue; }
            if (c1 == '%') { dst[o++] = '%'; src += 2; continue; }
            /* %0..%9 是脚本参数，永远只吃一个字符，优先于 %name% */
            if (c1 >= '0' && c1 <= '9') {
                key[0] = c1; key[1] = 0;
                v = sh_get(key);
                vl = (u32)strlen(v);
                if (o + vl < cap) { memcpy(dst + o, v, vl); o += vl; }
                src += 2;
                continue;
            }
            e = strchr(src + 1, '%');
            if (e && (u32)(e - src - 1) < sizeof(nm)) {
                n = (u32)(e - src - 1);
                memcpy(nm, src + 1, n); nm[n] = 0;
                v = sh_get(nm);
                vl = (u32)strlen(v);
                if (o + vl < cap) { memcpy(dst + o, v, vl); o += vl; }
                src = e + 1;
                continue;
            }
            /* 没有闭合的 %：单字符形式（for 的 %i 变量） */
            key[0] = c1; key[1] = 0;
            v = sh_get(key);
            vl = (u32)strlen(v);
            if (o + vl < cap) { memcpy(dst + o, v, vl); o += vl; }
            src += 2;
            continue;
        }
        dst[o++] = *src++;
    }
    dst[o] = 0;
}

/* 从 VFS 把脚本整个读进缓冲，返回字节数（失败 -1） */
static int sh_read_file(const char* path, char* buf, u32 cap)
{
    struct ipc_msg m;
    char p[80];
    int fd, total = 0;

    strncpy(p, path, sizeof(p) - 1);
    p[sizeof(p) - 1] = 0;
    vfs_req(&m, SYS_OPEN, 0, 0, p, (u32)strlen(p));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret < 3) return -1;
    fd = (int)m.ret;

    for (;;) {
        u32 n;
        vfs_req(&m, SYS_READ, (u64)fd, IPC_DATA_MAX, NULL, 0);
        m.len = IPC_DATA_MAX;
        sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
        if (m.ret <= 0) break;
        n = (u32)m.ret;
        if (total + n + 1 > cap) n = cap - total - 1;
        if (!n) break;
        memcpy(buf + total, m.data, n);
        total += n;
    }
    buf[total] = 0;
    vfs_req(&m, SYS_CLOSE, (u64)fd, 0, NULL, 0);
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return total;
}

/* 文件是否存在（打开成功即存在） */
static int sh_exists(const char* path)
{
    struct ipc_msg m;
    char p[80];
    int fd;
    strncpy(p, path, sizeof(p) - 1);
    p[sizeof(p) - 1] = 0;
    vfs_req(&m, SYS_OPEN, 0, 0, p, (u32)strlen(p));
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    if (m.ret < 3) return 0;
    fd = (int)m.ret;
    vfs_req(&m, SYS_CLOSE, (u64)fd, 0, NULL, 0);
    sys_call2(SYS_IPC_CALL, EP_VFS, (u64)&m);
    return 1;
}

static int sh_split_lines(char* buf, char** lines, int max)
{
    int n = 0;
    char* p = buf;
    while (*p && n < max) {
        char* s = p;
        while (*p && *p != '\n' && *p != '\r') ++p;
        if (*p) {
            *p = 0; ++p;
            while (*p == '\r' || *p == '\n') ++p;
        }
        lines[n++] = s;
    }
    return n;
}

static void sh_scan_labels(void)
{
    int i;
    g_sh_nlabels = 0;
    for (i = 0; i < g_sh_nlines; ++i) {
        char* s = g_sh_lines[i];
        char nm[24];
        u32 k = 0;
        while (*s == ' ' || *s == '\t') ++s;
        if (*s != ':' || s[1] == ':') continue;   /* :: 是注释 */
        ++s;
        while (*s && *s != ' ' && k + 1 < sizeof(nm)) nm[k++] = *s++;
        nm[k] = 0;
        if (!nm[0] || g_sh_nlabels >= SH_LABELS) continue;
        strncpy(g_sh_labels[g_sh_nlabels].n, nm,
                sizeof(g_sh_labels[0].n) - 1);
        g_sh_labels[g_sh_nlabels].n[sizeof(g_sh_labels[0].n) - 1] = 0;
        g_sh_labels[g_sh_nlabels].line = i;
        ++g_sh_nlabels;
    }
}

static int sh_find_label(const char* nm)
{
    int i;
    for (i = 0; i < g_sh_nlabels; ++i)
        if (strcasecmp(g_sh_labels[i].n, nm) == 0)
            return g_sh_labels[i].line;
    return -1;
}

/* 去掉字符串两端的引号 */
static void sh_unquote(char* s)
{
    u32 n = (u32)strlen(s);
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
        memmove(s, s + 1, n - 2);
        s[n - 2] = 0;
    }
}

/* 解析 if 条件：成立返回 1，剩余命令写进 out */
static int sh_if(char* s, char* out, u32 cap)
{
    char* p = s + 2;                 /* 跳过 "if" */
    int neg = 0;
    while (*p == ' ') ++p;
    if (strncasecmp(p, "not ", 4) == 0) { neg = 1; p += 4; while (*p == ' ') ++p; }

    if (strncasecmp(p, "exist ", 6) == 0) {
        char path[80];
        u32 k = 0;
        p += 6;
        while (*p && *p != ' ' && k + 1 < sizeof(path)) path[k++] = *p++;
        path[k] = 0;
        while (*p == ' ') ++p;
        strncpy(out, p, cap - 1); out[cap - 1] = 0;
        return (sh_exists(path) ? 1 : 0) ^ neg;
    }

    {   /* <lhs>==<rhs> <cmd> */
        char* eq = 0;
        char* q;
        char lhs[96], rhs[96];
        u32 k;
        for (q = p; *q; ++q)
            if (q[0] == '=' && q[1] == '=') { eq = q; break; }
        if (!eq) return 0;
        {
            char* e = eq;
            while (e > p && e[-1] == ' ') --e;
            k = (u32)(e - p);
            if (k >= sizeof(lhs)) k = sizeof(lhs) - 1;
            memcpy(lhs, p, k); lhs[k] = 0;
            sh_unquote(lhs);
        }
        q = eq + 2;
        while (*q == ' ') ++q;
        {
            char* r = q;
            while (*r && *r != ' ') ++r;
            k = (u32)(r - q);
            if (k >= sizeof(rhs)) k = sizeof(rhs) - 1;
            memcpy(rhs, q, k); rhs[k] = 0;
            sh_unquote(rhs);
            while (*r == ' ') ++r;
            strncpy(out, r, cap - 1); out[cap - 1] = 0;
        }
        return (strcmp(lhs, rhs) == 0 ? 1 : 0) ^ neg;
    }
}

/* ulib 里没有 strstr，脚本引擎只需要找一个短子串 */
static char* sh_strstr(char* hay, const char* needle)
{
    u32 nl = (u32)strlen(needle);
    char* p = hay;
    if (!nl) return hay;
    while (*p) {
        if (strncmp(p, needle, nl) == 0) return p;
        ++p;
    }
    return (char*)0;
}

/* for %i in (a b c) do <cmd> */
static void sh_for(char* s, char* prompt)
{
    char* lb = strchr(s, '(');
    char* rb = lb ? strchr(lb, ')') : (char*)0;
    char* dow = rb ? sh_strstr(rb, " do ") : (char*)0;
    char vname[24];
    char items[256];
    char one[64];
    char* p;
    u32 k = 0;

    if (!lb || !rb || !dow) { printf("sh: bad for syntax\n"); return; }
    /* 变量名：for 和 ( 之间的 %x */
    {
        char* q = s + 3;
        while (*q == ' ') ++q;
        if (*q == '%') ++q;
        k = 0;
        while (*q && *q != ' ' && k + 1 < sizeof(vname)) vname[k++] = *q++;
        vname[k] = 0;
    }
    k = (u32)(rb - lb - 1);
    if (k >= sizeof(items)) k = sizeof(items) - 1;
    memcpy(items, lb + 1, k); items[k] = 0;

    dow += 4;                       /* 跳过 " do " */
    p = items;
    while (*p) {
        char* av[8];
        int ac;
        char work[512], exp[512];
        while (*p == ' ') ++p;
        if (!*p) break;
        k = 0;
        while (*p && *p != ' ' && k + 1 < sizeof(one)) one[k++] = *p++;
        one[k] = 0;
        while (*p == ' ') ++p;
        sh_set(vname, one);
        strncpy(work, dow, sizeof(work) - 1); work[sizeof(work) - 1] = 0;
        sh_expand(work, exp, sizeof(exp));
        ac = sh_tokenize(exp, av, 8);
        if (ac) run_line(ac, av, prompt);
    }
}

static void cmd_sh(int argc, char** argv, char* prompt)
{
    char work[512], exp[512], tail[512];
    int i, pc, steps = 0;

    if (argc < 2) { printf("Usage: sh <file.sh> [args]\n"); return; }
    if (g_sh_in) { printf("sh: nested scripts are not supported\n"); return; }
    if (sh_read_file(argv[1], g_sh_buf, sizeof(g_sh_buf)) < 0) {
        printf("sh: cannot open %s\n", argv[1]);
        return;
    }

    g_sh_in = 1;
    g_sh_nvars = 0;
    memset(g_sh_args, 0, sizeof(g_sh_args));
    strncpy(g_sh_args[0], argv[1], sizeof(g_sh_args[0]) - 1);
    for (i = 2; i < argc && i <= 9; ++i) {
        strncpy(g_sh_args[i - 1], argv[i], sizeof(g_sh_args[0]) - 1);
        g_sh_args[i - 1][sizeof(g_sh_args[0]) - 1] = 0;
    }
    g_sh_nlines = sh_split_lines(g_sh_buf, g_sh_lines, SH_LINES);
    sh_scan_labels();

    for (pc = 0; pc < g_sh_nlines;) {
        char* s = g_sh_lines[pc];
        char* av[8];
        int ac;
        if (++steps > SH_MAXSTEP) break;
        while (*s == ' ' || *s == '\t') ++s;
        if (!*s || *s == '#' || *s == ':' ||
            strncasecmp(s, "rem ", 4) == 0 ||
            strcasecmp(s, "rem") == 0) { ++pc; continue; }

        /* for 行不能先展开（%i 是循环变量） */
        strncpy(work, s, sizeof(work) - 1); work[sizeof(work) - 1] = 0;
        if (strncasecmp(work, "for ", 4) == 0) {
            sh_for(work, prompt);
            ++pc; continue;
        }

        sh_expand(work, exp, sizeof(exp));

        if (strncasecmp(exp, "set ", 4) == 0) {
            char* eq = strchr(exp + 4, '=');
            if (eq) {
                *eq = 0;
                sh_set(exp + 4, eq + 1);
            } else {
                printf("sh: set needs name=value\n");
            }
            ++pc; continue;
        }
        if (strncasecmp(exp, "goto ", 5) == 0) {
            int target = sh_find_label(exp + 5);
            if (target < 0) { printf("sh: label not found: %s\n", exp + 5); ++pc; }
            else pc = target + 1;
            continue;
        }
        if (strcasecmp(exp, "exit") == 0 ||
            strncasecmp(exp, "exit ", 5) == 0) break;
        if (strncasecmp(exp, "if ", 3) == 0) {
            if (sh_if(exp, tail, sizeof(tail)) && tail[0]) {
                char* tav[8];
                int tac = sh_tokenize(tail, tav, 8);
                if (tac) run_line(tac, tav, prompt);
            }
            ++pc; continue;
        }

        ac = sh_tokenize(exp, av, 8);
        if (ac) run_line(ac, av, prompt);
        ++pc;
    }
    if (steps > SH_MAXSTEP)
        printf("sh: step limit reached (possible infinite loop)\n");
    g_sh_in = 0;
}

/* 解析并执行一行：支持 > file、| cmd、& 三种记号。
 * 管道用临时文件承接：前一段的输出写进文件，后一段从文件读，
 * 两段按顺序执行（不是真并发管道，但结果一致）。 */
static void run_line(int argc, char** argv, char* prompt)
{
    char* seg[2][16];
    int  segn[2];
    int  cur = 0, bg = 0, npipe = 0;
    char* outfile = 0;
    int  i;

    segn[0] = segn[1] = 0;
    for (i = 0; i < argc; ++i) {
        const char* a = argv[i];
        if (!a) continue;
        if (strcmp(a, "|") == 0) {
            if (cur == 0) { cur = 1; npipe = 1; }
            continue;
        }
        if (strcmp(a, "&") == 0) { bg = 1; continue; }
        if (strcmp(a, ">") == 0 && i + 1 < argc) {
            outfile = argv[i + 1];
            ++i;
            continue;
        }
        if (cur < 2 && segn[cur] < 16) seg[cur][segn[cur]++] = (char*)a;
    }
    if (segn[0] == 0) return;

    g_bg = bg;

    if (npipe) {
        int fd;
        fd = vfs_open_fd(PIPE_FILE, O_WRONLY | O_CREAT | O_TRUNC);
        if (fd < 3) {
            printf("pipe: cannot create %s\n", PIPE_FILE);
            return;
        }
        sys_call1(SYS_SETOUT, (i64)fd);
        g_quiet = 1;
        dispatch(segn[0], seg[0], prompt);
        g_quiet = 0;
        sys_call1(SYS_SETOUT, 0);
        sys_close(fd);

        fd = vfs_open_fd(PIPE_FILE, O_RDONLY);
        if (fd < 3) {
            printf("pipe: cannot reopen %s\n", PIPE_FILE);
            return;
        }
        sys_call1(SYS_SETIN, (i64)fd);
        g_quiet = 1;
        dispatch(segn[1], seg[1], prompt);
        g_quiet = 0;
        sys_call1(SYS_SETIN, 0);
        sys_close(fd);
        return;
    }

    if (outfile) {
        int fd = vfs_open_fd(outfile, O_WRONLY | O_CREAT | O_TRUNC);
        if (fd < 3) {
            printf("cannot create %s\n", outfile);
            return;
        }
        sys_call1(SYS_SETOUT, (i64)fd);
        g_quiet = 1;
        dispatch(segn[0], seg[0], prompt);
        g_quiet = 0;
        sys_call1(SYS_SETOUT, 0);
        sys_close(fd);
        return;
    }

    dispatch(segn[0], seg[0], prompt);
}

static void dispatch(int argc, char** argv, char* prompt)
{
    const char* c = argv[0];

    /* 直接输入 xxx.SH 也当脚本跑，参数原样传下去 */
    {
        u32 n = (u32)strlen(c);
        if (n > 3 && strcasecmp(c + n - 3, ".SH") == 0) {
            /* av 要能装下 av[0]="sh" + 最多 9 个参数（cmd_sh 只认 %1..%9）。
               以前这里是 av[8] 却传 argc+1，参数一多就读到数组外 -> #PF。 */
            char* av[10];
            int i, nargs = argc < 9 ? argc : 9;
            av[0] = (char*)"sh";
            for (i = 0; i < nargs; ++i) av[i + 1] = argv[i];
            cmd_sh(nargs + 1, av, prompt);
            return;
        }
    }

    /* 单独输入 "D:" = 切换当前驱动器（CMD 语法） */
    if (is_drive_token(c)) {
        if (vfs_chdir(c, prompt) < 0)
            printf("The system cannot find the drive specified.\n");
        return;
    }

    if      (strcasecmp(c, "DIR") == 0)     cmd_dir(argc > 1 ? argv[1] : NULL);
    else if (strcasecmp(c, "CD") == 0) {
        if (argc > 2 && (strcasecmp(argv[1], "/D") == 0
                         || strcasecmp(argv[1], "-D") == 0)) {
            const char* p = argv[2];
            if (p[1] == ':') {          /* 先切盘，再改该盘目录 */
                char drv[3];
                drv[0] = p[0]; drv[1] = ':'; drv[2] = 0;
                vfs_chdir(drv, prompt);
            }
            if (vfs_chdir(p, prompt) < 0)
                printf("The system cannot find the path specified.\n");
        } else if (argc > 1) {
            if (vfs_chdir(argv[1], prompt) < 0)
                printf("The system cannot find the path specified.\n");
        } else {
            printf("%s\n", prompt);
        }
    }
    else if (strcasecmp(c, "TYPE") == 0) {
        if (argc > 1) cmd_type(argv[1]);
        else          printf("The syntax of the command is incorrect.\n");
    }
    else if (strcasecmp(c, "DUMP") == 0) {
        if (argc > 1) cmd_dump(argv[1]);
        else          printf("The syntax of the command is incorrect.\n");
    }
    else if (strcasecmp(c, "DATE") == 0)   cmd_date();
    else if (strcasecmp(c, "TIME") == 0) {
        if (argc > 1) cmd_time(argc, argv);
        else {
            char av[2][16];
            av[0][0] = 't'; av[0][1] = 0;
            cmd_time(1, (char**)av);
        }
    }
    else if (strcasecmp(c, "LOGIN") == 0)  cmd_login(argc, argv, prompt);
    else if (strcasecmp(c, "LOGOUT") == 0) cmd_logout(prompt);
    else if (strcasecmp(c, "WHOAMI") == 0) cmd_whoami();
    else if (strcasecmp(c, "USERLIST") == 0) cmd_userlist();
    else if (strcasecmp(c, "USERADD") == 0) cmd_useradd(argc, argv);
    else if (strcasecmp(c, "USERDEL") == 0) cmd_userdel(argc, argv);
    else if (strcasecmp(c, "JOBS") == 0)   cmd_jobs();
    else if (strcasecmp(c, "NOTICE") == 0) cmd_notice(argc, argv);
    else if (strcasecmp(c, "LOG") == 0)    cmd_log(argc, argv);
    else if (strcasecmp(c, "CRASH") == 0)  cmd_crash(argc, argv);
    else if (strcasecmp(c, "REG") == 0)    cmd_reg(argc, argv);
    else if (strcasecmp(c, "HISTORY") == 0) cmd_history();
    else if (strcasecmp(c, "RES") == 0)    cmd_res();
    else if (strcasecmp(c, "LANG") == 0)   cmd_lang(argc, argv);
    else if (strcasecmp(c, "SETRES") == 0) cmd_setres(argc, argv);
    else if (strcasecmp(c, "LN") == 0)     cmd_link(argc, argv);
    else if (strcasecmp(c, "READLINK") == 0) cmd_readlink(argc, argv);
    else if (strcasecmp(c, "RM") == 0)     cmd_rm(argc, argv);
    else if (strcasecmp(c, "LOCK") == 0)   cmd_lock(argc, argv);
    else if (strcasecmp(c, "LOCKS") == 0)  cmd_text_call(SYS_LOCKLIST, 0, 1);
    else if (strcasecmp(c, "FSCK") == 0)   cmd_text_call(SYS_FSCK, 0, 1);
    else if (strcasecmp(c, "DEVLIST") == 0) cmd_devlist(argc, argv);
    else if (strcasecmp(c, "DEVINFO") == 0) cmd_devinfo(argc, argv);
    else if (strcasecmp(c, "DEVREG") == 0) cmd_devreg(argc, argv);
    else if (strcasecmp(c, "DEVEV") == 0)  cmd_devev(argc, argv);
    else if (strcasecmp(c, "PCI") == 0)    cmd_pci();
    else if (strcasecmp(c, "DEVIRQ") == 0) cmd_devirq(argc, argv);
    else if (strcasecmp(c, "SH") == 0)     cmd_sh(argc, argv, prompt);
    else if (strcasecmp(c, "REM") == 0)    { /* 批处理注释 */ }
    else if (strcasecmp(c, "SHUTDOWN") == 0) cmd_power(0);
    else if (strcasecmp(c, "HALT") == 0)     cmd_power(0);
    else if (strcasecmp(c, "REBOOT") == 0)   cmd_power(1);
    else if (strcasecmp(c, "CLS") == 0)    cmd_cls();
    else if (strcasecmp(c, "ECHO") == 0)   cmd_echo(argc, argv);
    else if (strcasecmp(c, "RUN") == 0) {
        if (argc > 1) cmd_run(argc, argv);
        else          printf("The syntax of the command is incorrect.\n");
    }
    /* ---- 自带工具：texte（vim 风格编辑器）与 st++（C++ 编译器） ---- */
    else if (strcasecmp(c, "TEXTE") == 0) {
        char args[256];
        join_args(argc, argv, 1, args, sizeof(args));
        run_tool("TEXTE.ELF", args, 1);      /* 全屏程序：等它退出再回提示符 */
    }
    else if (strcasecmp(c, "STPP") == 0) {
        char args[256];
        if (argc < 2) {
            printf("st++ - Strange OS C++ compiler (x86-64, C++ subset)\n");
            printf("Usage: stpp <source.cpp> [-o <output>] [-S] [--efi]\n");
            printf("  default output: ELF64 static executable, runs directly on Linux\n");
            printf("  --efi          : PE32+ EFI application for Strange OS\n");
        } else {
            join_args(argc, argv, 1, args, sizeof(args));
            run_tool("STPP.ELF", args, 1);
        }
    }
    else if (strcasecmp(c, "MEM") == 0)    cmd_mem();
    else if (strcasecmp(c, "FPS") == 0)    cmd_fps();
    else if (strcasecmp(c, "CPU") == 0)    cmd_cpu();
    else if (strcasecmp(c, "PS") == 0)     cmd_ps();
    else if (strcasecmp(c, "CLIP") == 0)   cmd_clip(argc, argv);
    else if (strcasecmp(c, "FONT") == 0)   cmd_font(argc, argv);
    else if (strcasecmp(c, "CHCP") == 0) {
        if (argc > 1) {
            struct ipc_msg cm;
            console_req(&cm, MSG_CODEPAGE, argv[1], (u32)strlen(argv[1]));
            sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&cm);
            printf("Active code page: %s\n", (char*)cm.data);
        } else {
            struct ipc_msg cm;
            console_req(&cm, MSG_CODEPAGE, NULL, 0);
            sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&cm);
            printf("Active code page: %s\n", (char*)cm.data);
        }
    }
    /* ---------------- 网络命令 ---------------- */
    else if (strcasecmp(c, "IPCONFIG") == 0) {
        if (argc > 1 && strcasecmp(argv[1], "/RENEW") == 0)
            net_cmd(MSG_NET_DHCP, NULL, argc, argv);
        else if (argc > 1 && strcasecmp(argv[1], "/SET") == 0) {
            char args[IPC_DATA_MAX];
            int i; u32 n = 0;
            for (i = 2; i < argc; ++i) {
                const char* s = argv[i];
                if (i > 2 && n + 1 < sizeof(args)) args[n++] = ' ';
                while (*s && n + 1 < sizeof(args)) args[n++] = *s++;
            }
            args[n] = 0;
            net_cmd(MSG_NET_SETIP, args, 0, NULL);
        } else
            net_cmd(MSG_NET_INFO, NULL, argc, argv);
    }
    else if (strcasecmp(c, "PING") == 0 ||
             strcasecmp(c, "PING6") == 0) {
        char args[IPC_DATA_MAX];
        int i; u32 n = 0;
        int v6 = (strcasecmp(c, "PING6") == 0);
        if (v6) args[n++] = '6';       /* NETD 用首字节 '6' 区分 PING6 */
        for (i = 1; i < argc; ++i) {
            const char* s = argv[i];
            if (i > 1 && n + 1 < sizeof(args)) args[n++] = ' ';
            while (*s && n + 1 < sizeof(args)) args[n++] = *s++;
        }
        args[n] = 0;
        net_cmd(MSG_NET_PING, args, 0, NULL);
    }
    else if (strcasecmp(c, "ARP") == 0)     net_cmd(MSG_NET_ARP, NULL, argc, argv);
    else if (strcasecmp(c, "NTP") == 0) {
        char nargs[128];
        if (argc > 1) {
            join_args(argc, argv, 1, nargs, sizeof(nargs));
            net_cmd(MSG_NET_NTP, nargs, 0, NULL);
        } else {
            net_cmd(MSG_NET_NTP, NULL, 0, NULL);
        }
    }
    else if (strcasecmp(c, "ROUTE") == 0)   net_cmd(MSG_NET_ROUTE, NULL, argc, argv);
    else if (strcasecmp(c, "NETSTAT") == 0) net_cmd(MSG_NET_STAT, NULL, argc, argv);
    else if (strcasecmp(c, "NSLOOKUP") == 0) net_cmd(MSG_NET_DNS, NULL, argc, argv);
    else if (strcasecmp(c, "SOCKET") == 0)  net_cmd(MSG_NET_SOCKET, NULL, argc, argv);
    else if (strcasecmp(c, "CONNECT") == 0) net_cmd(MSG_NET_CONNECT, NULL, argc, argv);
    else if (strcasecmp(c, "SEND") == 0)    net_cmd(MSG_NET_SEND, NULL, argc, argv);
    else if (strcasecmp(c, "RECV") == 0)    net_cmd(MSG_NET_RECV, NULL, argc, argv);
    else if (strcasecmp(c, "CLOSE") == 0)   net_cmd(MSG_NET_CLOSE, NULL, argc, argv);
    else if (strcasecmp(c, "HTTPGET") == 0) net_cmd(MSG_NET_HTTP, NULL, argc, argv);
    else if (strcasecmp(c, "GET") == 0) {
        char args[IPC_DATA_MAX];
        i64 tid;
        join_args(argc, argv, 1, args, sizeof(args));
        tid = run_image("C:\\TOOLS\\GET.ELF", args);
        if (tid < 0) report_exec_error("GET.ELF", tid);
        else if (!g_bg) wait_exit(tid);
    }
    else if (strcasecmp(c, "VER") == 0)    cmd_ver();
    else if (strcasecmp(c, "VOL") == 0)    cmd_vol(argc > 1 ? argv[1] : NULL);
    else if (strcasecmp(c, "HELP") == 0)   cmd_help();
    else if (strcasecmp(c, "EXIT") == 0) {
        sys_exit(0);
        for (;;) sys_call0(SYS_YIELD);      /* 双保险：不返回提示符 */
    }
    else {
        printf("'%s' is not recognized as an internal or external command,\n", c);
        printf("operable program or batch file.\n");
    }
}

int main(void)
{
    char line[128];
    char prompt[64];
    struct ipc_msg m;

    strcpy(prompt, "C:\\");
    vfs_chdir(NULL, prompt);                /* 取 VFS 当前目录作为提示符 */
    /* VFS 已就绪：此时才让 console 去读 C:\FONTS 点阵字库。
       若放在 console 启动阶段会和尚未就绪的 VFS 互相等待而黑屏。 */
    console_req(&m, MSG_FONT_INIT, NULL, 0);
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
    lang_load("default");
    banner();

    for (;;) {
        int len = 0;
        printf("%s> ", prompt);

        /* 读一行：CONSOLE.ELF 已负责行编辑、插入光标、方向键、鼠标
           定位和回显，这里只收集整行文本，回车时输出一个换行。 */
        len = read_line(line, (u32)sizeof(line));

        /* 分词 */
        {
            char* argv[16];
            int argc = 0;
            char* p = line;
            while (*p && argc < 16) {
                while (*p == ' ') ++p;
                if (!*p) break;
                argv[argc++] = p;
                while (*p && *p != ' ') ++p;
                if (*p) *p++ = 0;
            }
            if (argc == 0) continue;
            run_line(argc, argv, prompt);
        }
    }
    return 0;
}
