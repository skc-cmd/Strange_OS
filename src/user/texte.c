/*
 * texte.c -> C:\WINDOWS\SYSTEM32\TEXTE.ELF
 *
 * texte —— Strange OS 的全屏文本编辑器，操作方式取自 vim：
 *
 *   普通模式 (NORMAL)
 *     i a I A o O      进入插入模式（光标前/后、行首、行尾、下方开新行、上方开新行）
 *     h j k l          左 下 上 右（方向键等价）
 *     0 ^ $            行首 / 首个非空字符 / 行尾
 *     w b              下一个 / 上一个单词
 *     gg G             文件首行 / 末行
 *     x                删除光标处字符
 *     dd               删除整行（同时放进寄存器）
 *     yy               复制整行到寄存器
 *     p P              在下方 / 上方粘贴寄存器里的行
 *     u                撤销上一次修改（单级撤销）
 *     /text  n         向下查找 / 重复查找
 *     :                进入命令行模式
 *
 *   插入模式 (INSERT)
 *     可打印字符 / 回车 / 退格 / Delete / Tab（4 列对齐）/ ESC 返回普通模式
 *
 *   命令行模式 (COMMAND)
 *     :w  :w <file>  :q  :q!  :e <file>  :<n>（跳到第 n 行）
 *     :wq  :x（保存并退出）  :noh（清除查找高亮）  :help
 *
 * 实现要点：
 *   - 屏幕是控制台的 80x25 文本网格，正文占 1..23 行，24 行状态栏，
 *     25 行命令行/消息。全部通过 ANSI 转义序列定位，不带颜色。
 *   - 每行最多写 79 列：写到第 80 列会触发控制台自动换行滚动。
 *   - 按键走 console 的原始模式（MSG_CONSOLE_RAW），方向键以 ESC [ A..D
 *     序列返回，本程序自己解析。
 *   - 列坐标按「显示格」计算：UTF-8 多字节序列在控制台上占 2 格，
 *     所以绘制与光标定位都要按字节解码后数格，否则中文行会错位。
 */
#include "ulib.h"

/* ---------------- 屏幕布局 ---------------- */
#define SCR_ROWS    25
#define SCR_COLS    80
#define TEXT_ROWS   23          /* 正文 1..23 行 */
#define STATUS_ROW  24
#define CMD_ROW     25
#define DRAW_COLS   79          /* 每行最多输出 79 格，避免触发换行 */

/* ---------------- 缓冲区 ---------------- */
#define MAX_LINES   200
#define MAX_COLS    160

static char g_buf[MAX_LINES][MAX_COLS + 1];
static u16  g_len[MAX_LINES];
static int  g_n;                /* 实际行数，至少 1 */

/* 单级撤销：每次修改前整块快照（约 32 KiB，纯 memcpy，代价可忽略） */
static char g_undo[MAX_LINES][MAX_COLS + 1];
static u16  g_undo_len[MAX_LINES];
static int  g_undo_n;
static int  g_undo_ok;

/* 光标与视口 */
static int g_cy, g_cx;          /* 光标：行号、字节列 */
static int g_top;               /* 视口首行 */
static int g_left;              /* 水平滚动：行首跳过的字节数 */

/* 文件与状态 */
static char g_name[64];
static int  g_modified;
static char g_msg[96];
static int  g_msg_is_err;

/* 三种模式 */
#define M_NORMAL 0
#define M_INSERT 1
#define M_CMD    2
static int  g_mode;
static char g_cmd[SCR_COLS + 1];
static int  g_cmdlen;
static int  g_cmdkind;          /* ':' 或 '/' */

/* 寄存器（yy/dd） */
static char g_yank[MAX_COLS + 1];
static int  g_yank_len;
static int  g_yank_ok;

/* 查找 */
static char g_pat[64];

/* ============================================================
 * 输出缓冲
 * ============================================================ */
#define OUT_MAX 8192
static char g_out[OUT_MAX];
static u32  g_on;

static void out_reset(void) { g_on = 0; }

static void out_ch(char c)
{
    if (g_on < OUT_MAX) g_out[g_on++] = c;
}

static void out_str(const char* s)
{
    while (*s) out_ch(*s++);
}

static void out_int(int v)
{
    char b[16];
    itoa10(v, b);
    out_str(b);
}

static void out_pad(int n)
{
    while (n-- > 0) out_ch(' ');
}

static void out_flush(void)
{
    if (g_on) write_all(1, g_out, g_on);
    g_on = 0;
}

static void out_goto(int row, int col)
{
    out_str("\x1b[");
    out_int(row);
    out_ch(';');
    out_int(col);
    out_ch('H');
}

/* ============================================================
 * 消息与提示
 * ============================================================ */
static void set_msg(const char* s)
{
    u32 i = 0;
    if (!s) { g_msg[0] = 0; return; }
    while (s[i] && i + 1 < sizeof(g_msg)) { g_msg[i] = s[i]; ++i; }
    g_msg[i] = 0;
    g_msg_is_err = 0;
}

static void set_err(const char* s)
{
    set_msg(s);
    g_msg_is_err = 1;
}

/* ============================================================
 * UTF-8 辅助：一个字节序列在屏幕上占几格
 *   0xxxxxxx -> 1 格
 *   110xxxxx -> 2 格（连同后续 10xxxxxx 共 2 字节，占 2 格）
 *   1110xxxx -> 2 格（3 字节汉字，控制台映射成 1 个宽字符 = 2 格）
 *   11110xxx -> 2 格
 *   10xxxxxx -> 0 格（续字节）
 * ============================================================ */
static int u8_cells(u8 b)
{
    if (b < 0x80) return 1;
    if ((b & 0xC0) == 0x80) return 0;
    return 2;
}

static int u8_seq(u8 b)
{
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 1;                   /* 非法起始字节：当单字节处理 */
}

/* 从行首走到字节列 col，返回显示列（0 基） */
static int cell_of(int ln, int col)
{
    const char* s = g_buf[ln];
    int len = g_len[ln];
    int i = 0, cells = 0;
    while (i < len && i < col) {
        u8 b = (u8)s[i];
        int n = u8_seq(b);
        cells += u8_cells(b);
        i += n;
        if (n <= 0) break;
    }
    return cells;
}

/* 把字节列限制在「合法序列边界」上，避免把 UTF-8 截成半个字 */
static int snap_col(int ln, int col)
{
    int len = g_len[ln];
    if (col >= len) return len;
    if (col <= 0) return 0;
    while (col > 0 && col < len && ((u8)g_buf[ln][col] & 0xC0) == 0x80) --col;
    return col;
}

static int char_step(int ln, int col)
{
    int len = g_len[ln];
    if (col >= len) return len;
    col += u8_seq((u8)g_buf[ln][col]);
    if (col > len) col = len;
    return col;
}

static int char_back(int ln, int col)
{
    if (col <= 0) return 0;
    --col;
    while (col > 0 && ((u8)g_buf[ln][col] & 0xC0) == 0x80) --col;
    return col;
}

/* ============================================================
 * 缓冲区操作
 * ============================================================ */
static void undo_save(void)
{
    memcpy(g_undo, g_buf, sizeof(g_buf));
    memcpy(g_undo_len, g_len, sizeof(g_len));
    g_undo_n = g_n;
    g_undo_ok = 1;
}

static void undo_restore(void)
{
    if (!g_undo_ok) { set_err("Already at oldest change"); return; }
    memcpy(g_buf, g_undo, sizeof(g_buf));
    memcpy(g_len, g_undo_len, sizeof(g_len));
    g_n = g_undo_n;
    g_undo_ok = 0;
    g_modified = 1;
    if (g_cy >= g_n) g_cy = g_n - 1;
    if (g_cy < 0) g_cy = 0;
    g_cx = snap_col(g_cy, g_cx);
    set_msg("1 change undone");
}

static void clamp_cursor(void)
{
    if (g_cy < 0) g_cy = 0;
    if (g_cy >= g_n) g_cy = g_n - 1;
    if (g_cx < 0) g_cx = 0;
    if (g_cx > g_len[g_cy]) g_cx = g_len[g_cy];
    g_cx = snap_col(g_cy, g_cx);
}

/* 在 at 处插入一个空行 */
static void row_insert(int at)
{
    if (g_n >= MAX_LINES) { set_err("File is too large for texte"); return; }
    if (at < 0) at = 0;
    if (at > g_n) at = g_n;
    memmove(&g_buf[at + 1], &g_buf[at], (u64)(g_n - at) * (MAX_COLS + 1));
    memmove(&g_len[at + 1], &g_len[at], (u64)(g_n - at) * sizeof(u16));
    g_buf[at][0] = 0;
    g_len[at] = 0;
    ++g_n;
}

static void row_delete(int at)
{
    if (g_n <= 1) { g_buf[0][0] = 0; g_len[0] = 0; return; }
    if (at < 0 || at >= g_n) return;
    memmove(&g_buf[at], &g_buf[at + 1], (u64)(g_n - at - 1) * (MAX_COLS + 1));
    memmove(&g_len[at], &g_len[at + 1], (u64)(g_n - at - 1) * sizeof(u16));
    --g_n;
}

static void act_ins_ch(int ch)
{
    char* l = g_buf[g_cy];
    int len = g_len[g_cy];
    int i;
    if (len >= MAX_COLS) { set_err("Line is full"); return; }
    for (i = len; i > g_cx; --i) l[i] = l[i - 1];
    l[g_cx] = (char)ch;
    l[len + 1] = 0;
    g_len[g_cy] = (u16)(len + 1);
    g_cx = char_step(g_cy, g_cx);
    g_modified = 1;
    set_msg("");
}

static void act_newline(void)
{
    /* 光标处断行：后半段移到新行 */
    char* cur = g_buf[g_cy];
    int tail = g_len[g_cy] - g_cx;
    int i;
    if (tail > MAX_COLS) tail = MAX_COLS;
    row_insert(g_cy + 1);
    if (g_n <= g_cy + 1) return;
    for (i = 0; i < tail; ++i) g_buf[g_cy + 1][i] = cur[g_cx + i];
    g_buf[g_cy + 1][tail] = 0;
    g_len[g_cy + 1] = (u16)tail;
    g_len[g_cy] = (u16)g_cx;
    cur[g_cx] = 0;
    ++g_cy;
    g_cx = 0;
    g_modified = 1;
}

static void act_backspace(void)
{
    if (g_cx > 0) {
        int prev = char_back(g_cy, g_cx);
        char* l = g_buf[g_cy];
        int len = g_len[g_cy];
        int i;
        for (i = prev; i < len - (g_cx - prev); ++i) l[i] = l[i + (g_cx - prev)];
        g_len[g_cy] = (u16)(len - (g_cx - prev));
        l[g_len[g_cy]] = 0;
        g_cx = prev;
        g_modified = 1;
    } else if (g_cy > 0) {
        /* 与上一行合并 */
        int plen = g_len[g_cy - 1];
        int len = g_len[g_cy];
        int i;
        if (plen + len <= MAX_COLS) {
            for (i = 0; i < len; ++i) g_buf[g_cy - 1][plen + i] = g_buf[g_cy][i];
            g_buf[g_cy - 1][plen + len] = 0;
            g_len[g_cy - 1] = (u16)(plen + len);
            row_delete(g_cy);
            --g_cy;
            g_cx = plen;
            g_modified = 1;
        }
    }
}

static void act_delete_char(void)
{
    char* l = g_buf[g_cy];
    int len = g_len[g_cy];
    int next, i;
    if (g_cx >= len) {
        if (g_cy + 1 < g_n) {          /* 行尾 Delete = 合并下一行 */
            int plen = len, nlen = g_len[g_cy + 1];
            if (plen + nlen <= MAX_COLS) {
                for (i = 0; i < nlen; ++i) l[plen + i] = g_buf[g_cy + 1][i];
                l[plen + nlen] = 0;
                g_len[g_cy] = (u16)(plen + nlen);
                row_delete(g_cy + 1);
                g_modified = 1;
            }
        }
        return;
    }
    next = char_step(g_cy, g_cx);
    for (i = g_cx; i < len - (next - g_cx); ++i) l[i] = l[i + (next - g_cx)];
    g_len[g_cy] = (u16)(len - (next - g_cx));
    l[g_len[g_cy]] = 0;
    g_modified = 1;
}

static void act_delete_line(void)
{
    int i;
    if (!g_yank_ok || 1) {
        g_yank_len = g_len[g_cy];
        for (i = 0; i < g_yank_len; ++i) g_yank[i] = g_buf[g_cy][i];
        g_yank[g_yank_len] = 0;
        g_yank_ok = 1;
    }
    row_delete(g_cy);
    clamp_cursor();
    g_modified = 1;
    set_msg("1 line deleted");
}

static void act_yank_line(void)
{
    int i;
    g_yank_len = g_len[g_cy];
    for (i = 0; i < g_yank_len; ++i) g_yank[i] = g_buf[g_cy][i];
    g_yank[g_yank_len] = 0;
    g_yank_ok = 1;
    set_msg("1 line yanked");
}

static void act_paste(int below)
{
    int i, at;
    if (!g_yank_ok) { set_err("Register is empty"); return; }
    at = below ? g_cy + 1 : g_cy;
    row_insert(at);
    if (g_n <= at) return;
    for (i = 0; i < g_yank_len; ++i) g_buf[at][i] = g_yank[i];
    g_buf[at][g_yank_len] = 0;
    g_len[at] = (u16)g_yank_len;
    if (below) ++g_cy;
    g_modified = 1;
    set_msg("1 line pasted");
}

/* ============================================================
 * 视口 / 光标
 * ============================================================ */
static void scroll_to_cursor(void)
{
    if (g_cy < g_top) g_top = g_cy;
    if (g_cy >= g_top + TEXT_ROWS) g_top = g_cy - TEXT_ROWS + 1;
    if (g_top < 0) g_top = 0;
    if (g_top > g_n - 1) g_top = g_n > 0 ? g_n - 1 : 0;

    {
        int cells = cell_of(g_cy, g_cx);
        if (cells < g_left) g_left = cell_of(g_cy, char_back(g_cy, g_cx));
        if (cells >= g_left + DRAW_COLS) g_left = cells - DRAW_COLS + 1;
        if (g_left < 0) g_left = 0;
        /* 光标在行首时直接回到 0，避免左移后残留偏移 */
        if (g_cx == 0) g_left = 0;
    }
}

/* ============================================================
 * 绘制
 * ============================================================ */
static void draw_line_body(int ln)
{
    const char* s = g_buf[ln];
    int len = g_len[ln];
    int i = 0, cells = 0, col = 0;

    /* 跳到水平滚动起点：g_left 是显示列 */
    while (i < len && cells < g_left) {
        u8 b = (u8)s[i];
        int n = u8_seq(b);
        if (b == '\t') {
            int w = 4 - (cells & 3);
            cells += w;
        } else {
            cells += u8_cells(b);
        }
        i += n;
    }
    col = cells - g_left;
    if (col < 0) col = 0;

    while (i < len && col < DRAW_COLS) {
        u8 b = (u8)s[i];
        if (b == '\t') {
            int w = 4 - (col & 3);
            while (w-- > 0 && col < DRAW_COLS) { out_ch(' '); ++col; }
            ++i;
        } else if (b < 0x20) {
            out_ch('^');
            ++col;
            if (col < DRAW_COLS) { out_ch((char)(b + 0x40)); ++col; }
            ++i;
        } else {
            int n = u8_seq(b);
            int k;
            int need = u8_cells(b);
            if (col + need > DRAW_COLS) break;
            for (k = 0; k < n; ++k) out_ch((char)s[i + k]);
            col += need;
            i += n;
        }
    }
}

static void draw_status(void)
{
    char left[SCR_COLS + 1];
    char right[32];
    int n = 0, i, lw, rw;
    const char* mode = "NORMAL";
    char modebuf[16];

    if (g_mode == M_INSERT) mode = "INSERT";
    else if (g_mode == M_CMD) mode = "COMMAND";
    snprintf(modebuf, sizeof(modebuf), "-- %s --", mode);

    /* 左半：文件名 + 修改标记 */
    for (i = 0; g_name[i] && n < 40; ++i) left[n++] = g_name[i];
    if (g_modified) {
        const char* m = " [+]";
        for (i = 0; m[i] && n < 46; ++i) left[n++] = m[i];
    }
    left[n] = 0;

    /* 右半：行,列  模式 */
    snprintf(right, sizeof(right), "%d,%d  %s", g_cy + 1,
             cell_of(g_cy, g_cx) + 1, modebuf);

    out_goto(STATUS_ROW, 1);
    lw = (int)strlen(left);
    rw = (int)strlen(right);
    /* 右边一定要放得下，左边多了就截断（绝不写到第 80 列） */
    if (lw + rw + 2 > DRAW_COLS) {
        lw = DRAW_COLS - rw - 2;
        if (lw < 0) lw = 0;
        left[lw] = 0;
    }
    out_str(left);
    if (lw + rw < DRAW_COLS) out_pad(DRAW_COLS - lw - rw);
    out_str(right);
    out_str("\x1b[K");
}

static void draw_cmdline(void)
{
    out_goto(CMD_ROW, 1);
    if (g_mode == M_CMD) {
        out_ch((char)g_cmdkind);
        out_flush();                    /* 先刷出提示符，再写命令内容 */
        if (g_cmdlen > 0) write_all(1, g_cmd, (u64)g_cmdlen);
        out_str("\x1b[K");
    } else {
        char t[DRAW_COLS + 1];
        int i = 0;
        while (g_msg[i] && i < DRAW_COLS - 1) { t[i] = g_msg[i]; ++i; }
        t[i] = 0;
        out_str(t);
        out_str("\x1b[K");
    }
}

static void draw_all(void)
{
    int r;
    out_reset();
    for (r = 0; r < TEXT_ROWS; ++r) {
        int ln = g_top + r;
        out_goto(r + 1, 1);
        if (ln >= 0 && ln < g_n) draw_line_body(ln);
        else                     out_str("~");
        out_str("\x1b[K");
    }
    draw_status();
    out_flush();
    draw_cmdline();
    out_flush();

    /* 光标：先定位，最后再刷一次，保证它落在正文里 */
    if (g_mode != M_CMD) {
        int cr = g_cy - g_top + 1;
        int cc = cell_of(g_cy, g_cx) - g_left + 1;
        if (cr < 1) cr = 1;
        if (cr > TEXT_ROWS) cr = TEXT_ROWS;
        if (cc < 1) cc = 1;
        if (cc > SCR_COLS - 1) cc = SCR_COLS - 1;
        out_reset();
        out_goto(cr, cc);
        out_flush();
    } else {
        out_reset();
        out_goto(CMD_ROW, g_cmdlen + 2);
        out_flush();
    }
}

/* ============================================================
 * 键盘
 * ============================================================ */
#define KEY_UP      1000
#define KEY_DOWN    1001
#define KEY_RIGHT   1002
#define KEY_LEFT    1003
#define KEY_HOME    1004
#define KEY_END     1005
#define KEY_DEL     1006
#define KEY_INS     1007
#define KEY_PGUP    1008
#define KEY_PGDN    1009
#define KEY_ESC     1010
#define KEY_NONE    (-1)

static int kb_get_block(void)
{
    char c = 0;
    for (;;) {
        i64 r = sys_read(0, &c, 1);
        if (r > 0) return (int)(u8)c;
        sys_call0(SYS_YIELD);
        msleep_simple(400);
    }
}

static int kb_get_soon(void)
{
    char c = 0;
    int i;
    for (i = 0; i < 400; ++i) {
        i64 r = sys_read(0, &c, 1);
        if (r > 0) return (int)(u8)c;
        sys_call0(SYS_YIELD);
        msleep_simple(200);
    }
    return KEY_NONE;
}

static int read_key(void)
{
    int c = kb_get_block();
    int c2, c3;

    if (c != 0x1b) return c;
    c2 = kb_get_soon();
    if (c2 < 0) return KEY_ESC;
    if (c2 != '[' && c2 != 'O') return KEY_ESC;
    c3 = kb_get_soon();
    if (c3 < 0) return KEY_ESC;

    switch (c3) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case '2': kb_get_soon(); return KEY_INS;
    case '3': kb_get_soon(); return KEY_DEL;
    case '5': kb_get_soon(); return KEY_PGUP;
    case '6': kb_get_soon(); return KEY_PGDN;
    default:  return KEY_NONE;
    }
}

/* ============================================================
 * 查找
 * ============================================================ */
static int find_next(int from_line, int from_col)
{
    int ln, i;
    u32 plen = strlen(g_pat);
    if (!g_pat[0]) return 0;
    for (ln = from_line; ln < g_n; ++ln) {
        int start = (ln == from_line) ? from_col : 0;
        for (i = start; i + (int)plen <= g_len[ln]; ++i)
            if (strncmp(g_buf[ln] + i, g_pat, plen) == 0) {
                g_cy = ln;
                g_cx = snap_col(ln, i);
                scroll_to_cursor();
                return 1;
            }
    }
    return 0;
}

static void do_search(const char* pat)
{
    u32 i = 0;
    while (pat[i] && i + 1 < sizeof(g_pat)) { g_pat[i] = pat[i]; ++i; }
    g_pat[i] = 0;
    if (!g_pat[0]) return;
    if (!find_next(g_cy, char_step(g_cy, g_cx))) {
        if (!find_next(0, 0)) set_err("Pattern not found");
        else set_msg("");
    } else set_msg("");
}

/* ============================================================
 * 单词移动
 * ============================================================ */
static int is_word(u8 c) { return (c > ' ' && c < 0x7F); }

static void move_word_fwd(void)
{
    int ln = g_cy, c = g_cx;
    if (c >= g_len[ln]) {
        if (ln + 1 >= g_n) return;
        ++ln; c = 0;
    } else {
        while (c < g_len[ln] && is_word((u8)g_buf[ln][c])) ++c;
    }
    while (ln < g_n) {
        while (c < g_len[ln] && !is_word((u8)g_buf[ln][c])) ++c;
        if (c < g_len[ln]) break;
        if (ln + 1 >= g_n) break;
        ++ln; c = 0;
    }
    g_cy = ln;
    g_cx = snap_col(ln, c);
    scroll_to_cursor();
}

static void move_word_back(void)
{
    int ln = g_cy, c = g_cx;
    if (c == 0) {
        if (ln == 0) return;
        --ln; c = g_len[ln];
    } else {
        --c;
    }
    while (ln >= 0) {
        while (c > 0 && !is_word((u8)g_buf[ln][c])) --c;
        if (c > 0 || (c == 0 && g_len[ln] > 0 && is_word((u8)g_buf[ln][0]))) break;
        if (ln == 0) break;
        --ln; c = g_len[ln];
    }
    g_cy = ln;
    g_cx = snap_col(ln, c);
    scroll_to_cursor();
}

/* ============================================================
 * 文件读写
 * ============================================================ */
static void buf_reset(void)
{
    memset(g_buf, 0, sizeof(g_buf));
    memset(g_len, 0, sizeof(g_len));
    g_n = 1;
    g_cy = g_cx = g_top = g_left = 0;
    g_modified = 0;
    g_undo_ok = 0;
    g_yank_ok = 0;
    g_yank_len = 0;
}

static int load_file(const char* path)
{
    int fd;
    char chunk[512];
    i64 got;
    int ln = 0, col = 0;

    buf_reset();
    fd = (int)sys_open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(g_msg, sizeof(g_msg), "\"%s\" [New File]", path);
        return 0;
    }
    while ((got = sys_read(fd, chunk, sizeof(chunk))) > 0) {
        i64 i;
        for (i = 0; i < got; ++i) {
            char c = chunk[i];
            if (c == '\r') continue;
            if (c == '\n') {
                g_buf[ln][col] = 0;
                g_len[ln] = (u16)col;
                ++ln;
                col = 0;
                if (ln >= MAX_LINES) {
                    set_err("File truncated at 200 lines");
                    goto done;
                }
                continue;
            }
            if (col < MAX_COLS) g_buf[ln][col++] = c;
        }
    }
    if (col > 0 || ln == 0) {
        g_buf[ln][col] = 0;
        g_len[ln] = (u16)col;
        ++ln;
    }
done:
    sys_close(fd);
    g_n = ln > 0 ? ln : 1;
    g_cy = g_cx = 0;
    g_top = g_left = 0;
    g_modified = 0;
    return 1;
}

static int save_file(const char* path)
{
    int fd, i;
    char crlf[2];
    crlf[0] = '\r';
    crlf[1] = '\n';

    fd = (int)sys_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) return 0;
    for (i = 0; i < g_n; ++i) {
        if (g_len[i]) sys_write(fd, g_buf[i], g_len[i]);
        sys_write(fd, crlf, 2);
    }
    sys_close(fd);
    g_modified = 0;
    return 1;
}

/* ============================================================
 * 模式切换与命令行
 * ============================================================ */
static void enter_insert(void)
{
    g_mode = M_INSERT;
    set_msg("");
}

static void enter_normal(void)
{
    g_mode = M_NORMAL;
    set_msg("");
    clamp_cursor();
}

static void enter_cmd(int kind)
{
    g_mode = M_CMD;
    g_cmdkind = kind;
    g_cmdlen = 0;
    g_cmd[0] = 0;
    if (kind == '/') set_msg("");
}

static void quit_editor(int code)
{
    struct ipc_msg m;
    /* 退出前恢复控制台的行编辑模式并清屏，把提示符位置交回 shell */
    zero_msg(&m);
    m.code = MSG_CONSOLE_RAW;
    m.a0 = 0;
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);
    write_all(1, "\x1b[2J\x1b[H", 7);
    sys_exit(code);
}

static int resolve_name(const char* arg, char* out, u32 cap)
{
    u32 i = 0;
    if (!arg || !arg[0]) {
        snprintf(out, cap, "%s", g_name[0] ? g_name : "UNTITLED.TXT");
        return 1;
    }
    while (arg[i] && i + 1 < cap) { out[i] = arg[i]; ++i; }
    out[i] = 0;
    return 1;
}

static void exec_command(void)
{
    char buf[SCR_COLS + 1];
    char file[64];
    int i = 0;
    while (i < g_cmdlen) { buf[i] = g_cmd[i]; ++i; }
    buf[i] = 0;

    if (buf[0] == 0) { g_mode = M_NORMAL; return; }

    if (strcmp(buf, "help") == 0) {
        set_msg("i a A o O ins | x dd yy p u | /pat n | :w :q :wq :e :noh");
        g_mode = M_NORMAL;
        return;
    }
    if (strcmp(buf, "noh") == 0) {
        g_pat[0] = 0;
        set_msg("");
        g_mode = M_NORMAL;
        return;
    }
    if (strcmp(buf, "w") == 0) {
        if (g_name[0] == 0) { set_err("No file name, use :w <file>"); g_mode = M_NORMAL; return; }
        if (save_file(g_name)) {
            char m2[96];
            snprintf(m2, sizeof(m2), "\"%s\" %d lines written", g_name, g_n);
            set_msg(m2);
        } else set_err("Write failed: check the path");
        g_mode = M_NORMAL;
        return;
    }
    if (strncmp(buf, "w ", 2) == 0) {
        resolve_name(buf + 2, file, sizeof(file));
        if (save_file(file)) {
            snprintf(g_name, sizeof(g_name), "%s", file);
            char m2[96];
            snprintf(m2, sizeof(m2), "\"%s\" %d lines written", g_name, g_n);
            set_msg(m2);
        } else set_err("Write failed: check the path");
        g_mode = M_NORMAL;
        return;
    }
    if (strcmp(buf, "q") == 0) {
        if (g_modified) { set_err("No write since last change, :q! to abandon"); g_mode = M_NORMAL; return; }
        quit_editor(0);
    }
    if (strcmp(buf, "q!") == 0) quit_editor(0);
    if (strcmp(buf, "wq") == 0 || strcmp(buf, "x") == 0) {
        if (g_name[0] == 0) { set_err("No file name, use :w <file>"); g_mode = M_NORMAL; return; }
        if (save_file(g_name)) quit_editor(0);
        set_err("Write failed, file kept");
        g_mode = M_NORMAL;
        return;
    }
    if (strncmp(buf, "e ", 2) == 0) {
        resolve_name(buf + 2, file, sizeof(file));
        load_file(file);
        snprintf(g_name, sizeof(g_name), "%s", file);
        set_msg("");
        g_mode = M_NORMAL;
        return;
    }
    /* :<number> 跳行 */
    {
        int n = 0, k = 0, digits = 1;
        while (buf[k]) {
            if (!isdigit((u8)buf[k])) { digits = 0; break; }
            n = n * 10 + (buf[k] - '0');
            ++k;
        }
        if (digits && k > 0) {
            g_cy = n - 1;
            clamp_cursor();
            g_cx = 0;
            scroll_to_cursor();
            g_mode = M_NORMAL;
            return;
        }
    }
    set_err("Not a texte command (:help)");
    g_mode = M_NORMAL;
}

/* ============================================================
 * 各模式的按键处理
 * ============================================================ */
static int g_pending;           /* 0 / 'd' / 'y' / 'g' */

static void handle_normal(int k)
{
    if (g_pending == 'd') {
        g_pending = 0;
        if (k == 'd') { undo_save(); act_delete_line(); }
        return;
    }
    if (g_pending == 'y') {
        g_pending = 0;
        if (k == 'y') act_yank_line();
        return;
    }
    if (g_pending == 'g') {
        g_pending = 0;
        if (k == 'g') { g_cy = 0; g_cx = 0; scroll_to_cursor(); }
        return;
    }

    switch (k) {
    case 'h': case KEY_LEFT:
        if (g_cx > 0) g_cx = char_back(g_cy, g_cx);
        scroll_to_cursor();
        break;
    case 'l': case KEY_RIGHT:
        if (g_cx < g_len[g_cy]) g_cx = char_step(g_cy, g_cx);
        scroll_to_cursor();
        break;
    case 'j': case KEY_DOWN:
        if (g_cy + 1 < g_n) ++g_cy;
        clamp_cursor();
        scroll_to_cursor();
        break;
    case 'k': case KEY_UP:
        if (g_cy > 0) --g_cy;
        clamp_cursor();
        scroll_to_cursor();
        break;
    case '0': case KEY_HOME:
        g_cx = 0;
        scroll_to_cursor();
        break;
    case '^': {
        int c = 0;
        while (c < g_len[g_cy] && (g_buf[g_cy][c] == ' ' || g_buf[g_cy][c] == '\t')) ++c;
        g_cx = c;
        scroll_to_cursor();
        break;
    }
    case '$': case KEY_END:
        g_cx = g_len[g_cy];
        scroll_to_cursor();
        break;
    case 'w': move_word_fwd(); break;
    case 'b': move_word_back(); break;
    case 'g': g_pending = 'g'; break;
    case 'G': g_cy = g_n - 1; clamp_cursor(); g_cx = 0; scroll_to_cursor(); break;
    case KEY_PGUP:
        g_cy -= TEXT_ROWS - 1;
        if (g_cy < 0) g_cy = 0;
        clamp_cursor();
        scroll_to_cursor();
        break;
    case KEY_PGDN:
        g_cy += TEXT_ROWS - 1;
        clamp_cursor();
        scroll_to_cursor();
        break;
    case 'i': case KEY_INS: enter_insert(); break;
    case 'a':
        if (g_cx < g_len[g_cy]) g_cx = char_step(g_cy, g_cx);
        enter_insert();
        break;
    case 'I': g_cx = 0; enter_insert(); break;
    case 'A': g_cx = g_len[g_cy]; enter_insert(); break;
    case 'o':
        undo_save();
        row_insert(g_cy + 1);
        ++g_cy;
        g_cx = 0;
        g_modified = 1;
        enter_insert();
        break;
    case 'O':
        undo_save();
        row_insert(g_cy);
        g_cx = 0;
        g_modified = 1;
        enter_insert();
        break;
    case 'x': undo_save(); act_delete_char(); clamp_cursor(); break;
    case KEY_DEL: undo_save(); act_delete_char(); clamp_cursor(); break;
    case 'd': g_pending = 'd'; break;
    case 'y': g_pending = 'y'; break;
    case 'p': undo_save(); act_paste(1); clamp_cursor(); scroll_to_cursor(); break;
    case 'P': undo_save(); act_paste(0); clamp_cursor(); scroll_to_cursor(); break;
    case 'u': undo_restore(); scroll_to_cursor(); break;
    case ':': enter_cmd(':'); break;
    case '/': enter_cmd('/'); break;
    case 'n':
        if (g_pat[0]) {
            if (!find_next(g_cy, char_step(g_cy, g_cx))) {
                if (!find_next(0, 0)) set_err("Pattern not found");
            }
        } else set_err("No previous search pattern");
        break;
    case 'J':
        if (g_cy + 1 < g_n) {
            undo_save();
            act_delete_char();      /* 行尾 Delete = 与下一行合并 */
            g_modified = 1;
        }
        break;
    default:
        break;
    }
}

static void handle_insert(int k)
{
    switch (k) {
    case KEY_ESC:
        enter_normal();
        break;
    case '\r':
        undo_save();
        act_newline();
        scroll_to_cursor();
        break;
    case 0x7F: case '\b':
        undo_save();
        act_backspace();
        scroll_to_cursor();
        break;
    case KEY_DEL:
        undo_save();
        act_delete_char();
        break;
    case KEY_UP:
        if (g_cy > 0) --g_cy;
        clamp_cursor();
        scroll_to_cursor();
        break;
    case KEY_DOWN:
        if (g_cy + 1 < g_n) ++g_cy;
        clamp_cursor();
        scroll_to_cursor();
        break;
    case KEY_LEFT:
        if (g_cx > 0) g_cx = char_back(g_cy, g_cx);
        scroll_to_cursor();
        break;
    case KEY_RIGHT:
        if (g_cx < g_len[g_cy]) g_cx = char_step(g_cy, g_cx);
        scroll_to_cursor();
        break;
    case KEY_HOME:
        g_cx = 0;
        scroll_to_cursor();
        break;
    case KEY_END:
        g_cx = g_len[g_cy];
        scroll_to_cursor();
        break;
    case '\t': {
        int n = 4 - (cell_of(g_cy, g_cx) & 3);
        undo_save();
        while (n-- > 0) act_ins_ch(' ');
        break;
    }
    default:
        if (k >= 0x20 && k < 0x7F) {
            undo_save();
            act_ins_ch(k);
            scroll_to_cursor();
        }
        break;
    }
}

static void handle_cmd(int k)
{
    switch (k) {
    case KEY_ESC:
        g_mode = M_NORMAL;
        set_msg("");
        break;
    case '\r':
        if (g_cmdkind == '/') {
            char pat[SCR_COLS + 1];
            int i;
            for (i = 0; i < g_cmdlen; ++i) pat[i] = g_cmd[i];
            pat[i] = 0;
            g_mode = M_NORMAL;
            do_search(pat);
        } else {
            exec_command();
        }
        break;
    case 0x7F: case '\b':
        if (g_cmdlen > 0) g_cmd[--g_cmdlen] = 0;
        else g_mode = M_NORMAL;
        break;
    default:
        if (k >= 0x20 && k < 0x7F && g_cmdlen < SCR_COLS - 3) {
            g_cmd[g_cmdlen++] = (char)k;
            g_cmd[g_cmdlen] = 0;
        }
        break;
    }
}

/* ============================================================
 * 入口
 * ============================================================ */
int main(void)
{
    struct ipc_msg m;
    int name_arg = 0;

    memset(g_buf, 0, sizeof(g_buf));
    memset(g_len, 0, sizeof(g_len));
    memset(g_undo, 0, sizeof(g_undo));
    memset(g_undo_len, 0, sizeof(g_undo_len));
    g_name[0] = 0;
    g_msg[0] = 0;
    g_pat[0] = 0;
    g_pending = 0;
    g_mode = M_NORMAL;
    buf_reset();

    /* 参数：TEXTE [file]。多个参数时取第一个。 */
    if (cmd_argc() > 0) {
        const char* a = cmd_argv(0);
        if (a && a[0]) {
            u32 i = 0;
            while (a[i] && i + 1 < sizeof(g_name)) { g_name[i] = a[i]; ++i; }
            g_name[i] = 0;
            name_arg = 1;
        }
    }

    /* 进入原始按键模式，接管整屏 */
    zero_msg(&m);
    m.code = MSG_CONSOLE_RAW;
    m.a0 = 1;
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&m);

    if (name_arg) {
        load_file(g_name);
        {
            char t[96];
            snprintf(t, sizeof(t), "\"%s\" %d lines", g_name, g_n);
            set_msg(t);
        }
    } else {
        snprintf(g_name, sizeof(g_name), "UNTITLED.TXT");
        set_msg("texte: :w <file> to save, :q to quit, :help for keys");
    }

    for (;;) {
        draw_all();
        {
            int k = read_key();
            if (k == KEY_NONE) continue;
            if (k == KEY_ESC) {
                if (g_mode != M_NORMAL) { g_mode = M_NORMAL; set_msg(""); }
                continue;
            }
            if (g_mode == M_NORMAL)      handle_normal(k);
            else if (g_mode == M_INSERT) handle_insert(k);
            else                         handle_cmd(k);
        }
    }
    return 0;
}
