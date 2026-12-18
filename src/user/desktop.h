/*
 * desktop.h - Strange OS 图形桌面（Windows 11 视觉语言）
 *
 * 这是一个「实现单元」：只由 console.c 在文件末尾 #include 一次，
 * 因此可以直接复用 console 的 g_gop / g_fb / px() / make_color() /
 * font8x16 / 鼠标坐标 / mark_dirty_all() 等静态对象，不需要新建进程，
 * 也不需要重复映射帧缓冲。console 主循环保持 SYS_IPC_RECV，
 * 桌面只是一个状态机：键盘、鼠标、定时器消息转发进来即可。
 *
 * 版权说明：这里复刻的是「居中任务栏 / 圆角窗口 / 开始菜单 /
 * 亚克力配色」这类通用桌面设计语言，所有图标、壁纸、文字均为
 * 本项目自绘，不包含任何微软官方图标、壁纸或商标素材。
 */
#ifndef STRANGE_DESKTOP_IMPL_H
#define STRANGE_DESKTOP_IMPL_H

#include "datetime.h"

/* ==================================================================
 * 0. 基础绘图原语
 * ================================================================== */
/* 高 DPI 缩放：所有布局按「逻辑画布」计算，整数倍放大到物理帧缓冲。
   2560x1600 -> ui=2（相当于 Windows 200% 缩放），UI 不会缩成一小块。 */
static int d_ui = 1;
#define DW()   ((int)g_gop.width  / d_ui)
#define DH()   ((int)g_gop.height / d_ui)
#define TB_H   48                       /* 任务栏高度（逻辑像素） */
#define TBI_W  46                       /* 任务栏单个图标槽宽 */
#define D_CH   7                        /* 点阵字形占 6~7 列：6 会压掉笔画 */
#define START_W 560
#define START_H 610

static u32 d_rgb(u8 r, u8 g, u8 b) { return make_color(r, g, b); }

/* 直接写一个物理像素（不缩放）：仅由 d_fill / 指针绘制使用 */
static void d_rawpx(int x, int y, u32 c)
{
    volatile u8* p;
    if (x < 0 || y < 0 || x >= (int)g_gop.width ||
        y >= (int)g_gop.height) return;
    p = g_fb + ((u64)y * (u64)g_gop.stride + x) * 4;
    p[0] = (u8)c; p[1] = (u8)(c >> 8);
    p[2] = (u8)(c >> 16); p[3] = (u8)(c >> 24);
}

static void d_fill(int x, int y, int w, int h, u32 c)
{
    int j, i, X, Y, W, H;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > DW()) w = DW() - x;
    if (y + h > DH()) h = DH() - y;
    if (w <= 0 || h <= 0) return;
    X = x * d_ui; Y = y * d_ui; W = w * d_ui; H = h * d_ui;
    for (j = 0; j < H; ++j)
        for (i = 0; i < W; ++i) d_rawpx(X + i, Y + j, c);
}

/* 逻辑像素 -> ui x ui 物理方块。之后本文件里的 px() 全部走这里 */
static void d_px(u32 x, u32 y, u32 c) { d_fill((int)x, (int)y, 1, 1, c); }
#define px(x, y, c) d_px((x), (y), (c))

static void d_border(int x, int y, int w, int h, u32 c)
{
    d_fill(x, y, w, 1, c);
    d_fill(x, y + h - 1, w, 1, c);
    d_fill(x, y, 1, h, c);
    d_fill(x + w - 1, y, 1, h, c);
}

/* 圆角矩形填充：中间三条带 + 四角 1/4 圆 */
static void d_rrect(int x, int y, int w, int h, int r, u32 c)
{
    int i, j;
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (2 * r > w) r = w / 2;
    if (2 * r > h) r = h / 2;
    d_fill(x + r, y, w - 2 * r, h, c);
    d_fill(x, y + r, r, h - 2 * r, c);
    d_fill(x + w - r, y + r, r, h - 2 * r, c);
    for (j = 0; j < r; ++j) {
        for (i = 0; i < r; ++i) {
            int dx = r - i, dy = r - j;
            if (dx * dx + dy * dy > r * r + r) continue;
            px((u32)(x + i),          (u32)(y + j),          c);
            px((u32)(x + w - 1 - i),  (u32)(y + j),          c);
            px((u32)(x + i),          (u32)(y + h - 1 - j),  c);
            px((u32)(x + w - 1 - i),  (u32)(y + h - 1 - j),  c);
        }
    }
}

static void d_rrect2(int x, int y, int w, int h, int r, u32 edge, u32 body)
{
    d_rrect(x, y, w, h, r, edge);
    d_rrect(x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : 0, body);
}

static void d_grad(int x, int y, int w, int h,
                   u8 r0, u8 g0, u8 b0, u8 r1, u8 g1, u8 b1)
{
    int j;
    if (h <= 0) return;
    for (j = 0; j < h; ++j) {
        u32 t = (u32)((u64)j * 255ull / (u64)(h > 1 ? h - 1 : 1));
        u32 c = d_rgb((u8)(r0 + ((int)r1 - r0) * (int)t / 255),
                      (u8)(g0 + ((int)g1 - g0) * (int)t / 255),
                      (u8)(b0 + ((int)b1 - b0) * (int)t / 255));
        d_fill(x, y + j, w, 1, c);
    }
}

static u32 d_getpx(int x, int y)
{
    volatile u8* p;
    /* 指针保存/恢复用的是物理坐标，不受逻辑画布缩放影响 */
    if (x < 0 || y < 0 || x >= (int)g_gop.width ||
        y >= (int)g_gop.height) return 0;
    p = g_fb + ((u64)y * (u64)g_gop.stride + x) * 4;
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* 半透明叠加：读回帧缓冲、按 alpha 混合、再写回 */
static void d_blend(int x, int y, int w, int h, u8 r, u8 g, u8 b, u8 a)
{
    int j, i;
    for (j = 0; j < h; ++j) {
        int yy = y + j;
        if (yy < 0 || yy >= DH()) continue;
        for (i = 0; i < w; ++i) {
            int xx = x + i;
            volatile u8* p;
            u8 br, bg, bb;
            int nr, ng, nb;
            if (xx < 0 || xx >= DW()) continue;
            /* 从物理帧缓冲取样，混合结果再按逻辑像素放大写回 */
            p = g_fb + ((u64)(yy * d_ui) * (u64)g_gop.stride
                        + (u64)(xx * d_ui)) * 4;
            if (g_gop.format == 0) { br = p[0]; bg = p[1]; bb = p[2]; }
            else                   { bb = p[0]; bg = p[1]; br = p[2]; }
            nr = br + ((int)r - br) * (int)a / 255;
            ng = bg + ((int)g - bg) * (int)a / 255;
            nb = bb + ((int)b - bb) * (int)a / 255;
            px((u32)xx, (u32)yy, d_rgb((u8)nr, (u8)ng, (u8)nb));
        }
    }
}

static void d_shadow(int x, int y, int w, int h, int r)
{
    int k;
    for (k = 5; k >= 1; --k)
        d_blend(x + 3, y + k * 2, w + 2, h + 2, 4, 8, 18, (u8)(10 + k * 4));
    (void)r;
}

/* 8x16 点阵，sc = 整数放大倍数；只画前景，背景透明 */
static void d_glyph(int x, int y, char ch, u32 fg, int sc)
{
    const u8* g = font8x16 + (u8)ch * FONT_H;
    int j, i;
    if (sc < 1) sc = 1;
    for (j = 0; j < FONT_H; ++j)
        for (i = 0; i < FONT_W; ++i)
            if (g[j] & (0x80u >> i))
                d_fill(x + i * sc, y + j * sc, sc, sc, fg);
}

/* 界面语言：g_ui_lang 由 console 主循环持有（MSG_CONSOLE_LANG 更新）。
   T(zh,en) 在绘制时即时选择，切语言后全量重绘即可生效。 */
#define T(zh, en) (g_ui_lang ? (en) : (zh))

/* UTF-8 解码：取一个字符的码点并报告它占几个字节。
   非 UTF-8 首字节按单字节处理，避免死循环。 */
static u32 d_utf8_next(const char* s, int* used)
{
    u8 c = (u8)s[0];
    if (c < 0x80)  { *used = 1; return c; }
    if ((c & 0xE0) == 0xC0) {
        *used = 2;
        return (u32)(((c & 0x1F) << 6) | ((u8)s[1] & 0x3F));
    }
    if ((c & 0xF0) == 0xE0) {
        *used = 3;
        return (u32)(((c & 0x0F) << 12) |
                     (((u8)s[1] & 0x3F) << 6) | ((u8)s[2] & 0x3F));
    }
    *used = 1;
    return 0xFFFD;
}

static int d_text_w(const char* s, int sc)
{
    int w = 0, used;
    while (*s) {
        u32 cp = d_utf8_next(s, &used);
        w += (cp >= 0x80) ? 16 * sc : D_CH * sc;
        s += used;
    }
    return w;
}

static void d_text(int x, int y, const char* s, u32 fg, int sc)
{
    while (*s) {
        int used;
        u32 cp = d_utf8_next(s, &used);
        if (cp >= 0x80 && g_hanzi_loaded) {
            /* 与 console 共用 UNICODE.FNT 反查表，画出真 16x16 汉字 */
            int gi = uni_lookup(cp);
            if (gi >= 0) {
                const u8* bits = g_hanzi + (u64)gi * 32;
                int j, i;
                for (j = 0; j < 16; ++j) {
                    u8 hi = bits[j * 2], lo = bits[j * 2 + 1];
                    for (i = 0; i < 16; ++i) {
                        u8 b = (i < 8) ? hi : lo;
                        if (b & (0x80u >> (i & 7)))
                            d_fill(x + i * sc, y + j * sc, sc, sc, fg);
                    }
                }
                x += 16 * sc;
            } else {
                x += D_CH * sc;      /* 缺字留空，不画方框 */
            }
        } else {
            d_glyph(x, y, (char)cp, fg, sc);
            x += D_CH * sc;
        }
        s += used;
    }
}

static void d_text_c(int x, int y, int w, const char* s, u32 fg, int sc)
{
    d_text(x + (w - d_text_w(s, sc)) / 2, y, s, fg, sc);
}

/* ==================================================================
 * 1. 主题与全局状态
 * ================================================================== */
struct d_theme {
    u8 wall_t[3], wall_b[3], glow[3];
    u8 task[3], panel[3], edge[3];
    u8 text[3], dim[3], accent[3];
    u8 win[3], wtitle[3], hover[3];
    u8 task_a;                 /* 任务栏底色的 alpha */
};

static const struct d_theme d_light = {
    { 24, 92, 178}, { 8, 32, 88}, { 96, 176, 255},
    { 243, 246, 250}, { 250, 251, 253}, { 214, 219, 226},
    { 24, 28, 34}, { 96, 104, 116}, { 0, 103, 192},
    { 255, 255, 255}, { 246, 248, 251}, { 226, 233, 242},
    222
};
static const struct d_theme d_dark = {
    { 12, 30, 56}, { 5, 12, 28}, { 46, 96, 168},
    { 30, 33, 40}, { 42, 45, 53}, { 76, 80, 90},
    { 240, 243, 247}, { 158, 165, 176}, { 76, 158, 240},
    { 32, 35, 42}, { 39, 42, 50}, { 58, 62, 72},
    224
};

static const struct d_theme* d_th;
static int  d_dark_mode = 0;
static int  d_wall_style = 0;      /* 0 蓝 / 1 紫 / 2 青 */
static int  d_on = 0;
static int  d_start = 0;
static int  d_last_btn = 0;
static int  d_drag = -1, d_drag_dx = 0, d_drag_dy = 0;
static int  d_hh = -1, d_mm = -1;
static char d_search[24];
static int  d_focus = 0;

#define DWIN 4
struct d_win {
    int open, min, max, focus;
    int x, y, w, h, rx, ry, rw, rh;
    const char* title;
};
static struct d_win d_wins[DWIN];
static const char* d_win_en[DWIN] = {
    "File Explorer", "Terminal", "Settings", "About Strange OS"
};
static const char* d_win_zh[DWIN] = {
    "文件资源管理器", "终端", "设置", "关于 Strange OS"
};
static int d_z[DWIN];              /* 由底到顶的窗口索引 */

#define CUR_W 14
#define CUR_H 20
static u32 d_cur_back[CUR_W * CUR_H];
static int d_cur_x = 0, d_cur_y = 0, d_cur_valid = 0;
static const char* const d_cur_bits[18] = {
    "X...........", "XX..........", "XOX.........", "XOOX........",
    "XOOOX.......", "XOOOOX......", "XOOOOOX.....", "XOOOOOOX....",
    "XOOOOOOOX...", "XOOOOOOOOX..", "XOOOOOXOOX..", "XOOX..XOOX..",
    "XOX....XOOX.", "XX......XOX.", "X........XX.", "............",
    "............", "............"
};

static u32 d_c(u8 v[3]) { return d_rgb(v[0], v[1], v[2]); }

/* 1280 逻辑宽为 100%：2560 -> 200%，3840 -> 300% */
static void d_calc_ui(void)
{
    d_ui = (int)g_gop.width / 1280;
    if (d_ui < 1) d_ui = 1;
    if (d_ui > 3) d_ui = 3;
}

static void d_wall_colors(u8 t[3], u8 b[3], u8 gl[3])
{
    int k;
    if (d_wall_style == 1) {           /* 紫 */
        u8 a[3] = { 74, 36, 128}, z[3] = { 22, 10, 52}, g[3] = { 176, 116, 236};
        for (k = 0; k < 3; ++k) { t[k]=a[k]; b[k]=z[k]; gl[k]=g[k]; }
    } else if (d_wall_style == 2) {    /* 青 */
        u8 a[3] = { 10, 106, 122}, z[3] = { 4, 32, 52}, g[3] = { 84, 214, 208};
        for (k = 0; k < 3; ++k) { t[k]=a[k]; b[k]=z[k]; gl[k]=g[k]; }
    } else {
        for (k = 0; k < 3; ++k) {
            t[k] = d_th->wall_t[k]; b[k] = d_th->wall_b[k]; gl[k] = d_th->glow[k];
        }
    }
}

/* ==================================================================
 * 2. 自绘图标（全部为几何图形，无外部素材）
 * ================================================================== */
/* Aircraft Stdio 主图标（候选 4：A 字母尾翼），全整数几何自绘：
   青绿圆角底 + 白色 A 形双翼 + 琥珀色航迹点。s 是逻辑像素尺寸。 */
static void d_ico_start(int x, int y, int s)
{
    int u = d_ui;
    int mid = x + s / 2;
    int base = y + s * 3 / 4;
    int apex = y + s / 5;
    int wing = s * 3 / 10;
    int k, t;

    d_rrect(x, y, s, s, s / 5, d_rgb(15, 110, 86));
    /* A 的两条斜翼：逐行画线宽随 s 缩放。底部不加横杠，避免像跑道 */
    for (k = 0; k < wing; ++k) {
        t = (k * (base - apex)) / wing;
        d_px((u32)(mid - (base - apex) / 2 + t + k), (u32)(apex + t),
             d_rgb(255, 255, 255));
        d_px((u32)(mid + (base - apex) / 2 - t - k), (u32)(apex + t),
             d_rgb(255, 255, 255));
    }
    /* 顶部航迹与琥珀色奇点；底部横杠已按反馈去掉 */
    d_fill(mid - s / 24, y + s / 12, s / 12, s / 5, d_rgb(250, 199, 117));
    d_px((u32)(x + s - s / 5), (u32)(y + s / 6), d_rgb(250, 199, 117));
    (void)u;
}

/* 应用图标统一底座：圆角方块 + 顶部高光分层（Fluent 风格，全自绘） */
static void d_app_base(int x, int y, int s, u32 dark, u32 light)
{
    int r = s / 4;
    d_rrect(x, y, s, s, r, dark);
    /* 高光只覆盖上半部：浅色圆角底 + 下半部用深色盖回 */
    d_fill(x + r / 2, y + s / 10, s - r, s / 2, light);
    d_fill(x + 1, y + s / 2, s - 2, s / 2 - 1, dark);
}

static void d_ico_search(int x, int y, int s, u32 fg)
{
    int cx = x + s / 2 - 1, cy = y + s / 2 - 1, i, j, r = s / 3;
    (void)fg;
    d_app_base(x, y, s, d_rgb(2, 136, 209), d_rgb(79, 195, 247));
    for (j = -r; j <= r; ++j)
        for (i = -r; i <= r; ++i) {
            int v = i * i + j * j;
            if (v >= (r - 2) * (r - 2) && v <= (r + 1) * (r + 1))
                px((u32)(cx + i), (u32)(cy + j), d_rgb(255, 255, 255));
        }
    for (i = 0; i <= r / 2; ++i)
        px((u32)(cx + r - 1 + i), (u32)(cy + r - 1 + i), d_rgb(255, 255, 255));
}

static void d_ico_folder(int x, int y, int s)
{
    d_app_base(x, y, s, d_rgb(245, 124, 0), d_rgb(255, 183, 77));
    /* 标签片 + 文件夹主体：浅黄色，中间一条深色分隔 */
    d_fill(x + s / 5, y + s / 3, s / 4, s / 8, d_rgb(255, 224, 130));
    d_fill(x + s / 5, y + 2 * s / 5, s * 3 / 5, s * 2 / 5,
           d_rgb(255, 224, 130));
    d_fill(x + s / 5, y + 3 * s / 5, s * 3 / 5, 1, d_rgb(255, 183, 77));
}

static void d_ico_terminal(int x, int y, int s)
{
    int k;
    d_app_base(x, y, s, d_rgb(38, 50, 56), d_rgb(69, 90, 100));
    /* 白色 > 由两条斜线组成 */
    for (k = 0; k < s / 4; ++k) {
        px((u32)(x + s / 4 + k), (u32)(y + s / 3 + k), d_rgb(255, 255, 255));
        px((u32)(x + s / 4 + k), (u32)(y + 2 * s / 3 - k), d_rgb(255, 255, 255));
    }
    d_fill(x + s / 2, y + 2 * s / 3, s / 3, s / 12, d_rgb(105, 240, 174));
}

static void d_ico_settings(int x, int y, int s, u32 fg)
{
    int cx = x + s / 2, cy = y + s / 2, r = s / 3, k, i, j;
    static const int ox[8] = { 0, 6, 8, 6, 0, -6, -8, -6 };
    static const int oy[8] = { -8, -6, 0, 6, 8, 6, 0, -6 };
    (void)fg;
    d_app_base(x, y, s, d_rgb(84, 110, 122), d_rgb(120, 144, 156));
    for (j = -r; j <= r; ++j)
        for (i = -r; i <= r; ++i) {
            int v = i * i + j * j;
            if (v >= (r - 2) * (r - 2) && v <= (r + 1) * (r + 1))
                px((u32)(cx + i), (u32)(cy + j), d_rgb(255, 255, 255));
        }
    for (k = 0; k < 8; ++k) {
        int tx = ox[k] * r / 8, ty = oy[k] * r / 8;
        d_fill(cx + tx - 1, cy + ty - 1, 3, 3, d_rgb(255, 255, 255));
    }
    d_fill(cx - s / 12, cy - s / 12, s / 6, s / 6, d_rgb(255, 255, 255));
}

static void d_ico_info(int x, int y, int s)
{
    int i, j, cx = x + s / 2, cy = y + s / 2, r = s / 3;
    d_app_base(x, y, s, d_rgb(25, 118, 210), d_rgb(100, 181, 246));
    for (j = -r; j <= r; ++j)
        for (i = -r; i <= r; ++i) {
            int v = i * i + j * j;
            if (v >= (r - 2) * (r - 2) && v <= (r + 1) * (r + 1))
                px((u32)(cx + i), (u32)(cy + j), d_rgb(255, 255, 255));
        }
    d_fill(cx - 1, cy - r / 2, 3, 3, d_rgb(255, 255, 255));
    d_fill(cx - 1, cy - r / 4, 3, r / 2, d_rgb(255, 255, 255));
}

/* 网络与回收站：开始菜单 / 桌面用的具象软件图标 */
static void d_ico_network(int x, int y, int s)
{
    int i, j, cx = x + s / 2, cy = y + s / 2, r = s / 3;
    d_app_base(x, y, s, d_rgb(0, 131, 143), d_rgb(77, 208, 225));
    for (j = -r; j <= r; ++j)
        for (i = -r; i <= r; ++i)
            if (i * i + j * j <= (r + 1) * (r + 1))
                px((u32)(cx + i), (u32)(cy + j), d_rgb(255, 255, 255));
    for (j = -r; j <= r; ++j)
        for (i = -r; i <= r; ++i) {
            int v = i * i + j * j;
            if (v >= (r - 2) * (r - 2) && v <= (r + 1) * (r + 1))
                px((u32)(cx + i), (u32)(cy + j), d_rgb(0, 131, 143));
        }
    d_fill(cx - r, cy - 1, r * 2 + 1, 1, d_rgb(0, 131, 143));
}

static void d_ico_recycle(int x, int y, int s)
{
    int w = s / 2;
    d_app_base(x, y, s, d_rgb(84, 110, 122), d_rgb(120, 144, 156));
    d_fill(x + s / 4, y + 2 * s / 5, w, s / 2, d_rgb(255, 255, 255));
    d_fill(x + s / 3, y + s / 3, s / 3, s / 10, d_rgb(255, 255, 255));
    d_fill(x + s / 3 + s / 16, y + s / 2, s / 24, s / 3,
           d_rgb(176, 190, 197));
    d_fill(x + s / 2 - s / 24, y + s / 2, s / 24, s / 3,
           d_rgb(176, 190, 197));
    d_fill(x + s * 2 / 3 - s / 16 - s / 24, y + s / 2, s / 24, s / 3,
           d_rgb(176, 190, 197));
}

/* 任务栏托盘：网络 / 音量 / 电池，全部几何近似 */
static void d_tray_icons(int x, int y, u32 fg)
{
    int i;
    for (i = 0; i < 3; ++i) {
        int h = 3 + i * 3;
        d_fill(x + i * 4, y + 10 - h, 2, h, fg);
    }
    d_fill(x + 16, y + 5, 3, 6, fg);
    d_fill(x + 19, y + 2, 2, 12, fg);
    d_fill(x + 22, y + 5, 3, 6, fg);
    d_fill(x + 30, y + 3, 12, 8, fg);
    d_fill(x + 42, y + 5, 2, 4, fg);
    d_fill(x + 31, y + 4, 8, 6, d_c((u8*)d_th->task));
}

/* ==================================================================
 * 3. 指针：保存/恢复背景，避免每次移动都全屏重绘
 * ================================================================== */
static void d_cur_save(int x, int y)
{
    int j, i;
    d_cur_x = x; d_cur_y = y; d_cur_valid = 1;
    for (j = 0; j < CUR_H; ++j)
        for (i = 0; i < CUR_W; ++i)
            d_cur_back[j * CUR_W + i] = d_getpx(x + i, y + j);
}

static void d_cur_restore(void)
{
    int j, i;
    if (!d_cur_valid) return;
    for (j = 0; j < CUR_H; ++j)
        for (i = 0; i < CUR_W; ++i)
            d_rawpx(d_cur_x + i, d_cur_y + j, d_cur_back[j * CUR_W + i]);
    d_cur_valid = 0;
}

static void d_cur_draw(int x, int y)
{
    int j, i;
    u32 white = d_rgb(255, 255, 255), black = d_rgb(16, 18, 24);
    for (j = 0; j < 18; ++j)
        for (i = 0; i < 12; ++i) {
            char c = d_cur_bits[j][i];
            if (c == 'X')      d_rawpx(x + i, y + j, black);
            else if (c == 'O') d_rawpx(x + i, y + j, white);
        }
}

/* ==================================================================
 * 4. 壁纸 / 桌面图标
 * ================================================================== */
/* 把「当前行的渐变底色」与光晕色预混，避免逐像素读回帧缓冲。
   2560x1600 下 alpha 混合要读写数百万次，预混后每像素只写一次。 */
static u32 d_wall_mix(int y, u8 t[3], u8 b[3], u8 gl[3], int a)
{
    u32 q = DH() > 1 ? (u32)((u64)y * 255ull / (u64)(DH() - 1)) : 0;
    int br = t[0] + ((int)b[0] - t[0]) * (int)q / 255;
    int bg = t[1] + ((int)b[1] - t[1]) * (int)q / 255;
    int bb = t[2] + ((int)b[2] - t[2]) * (int)q / 255;
    return d_rgb((u8)(br + ((int)gl[0] - br) * a / 255),
                 (u8)(bg + ((int)gl[1] - bg) * a / 255),
                 (u8)(bb + ((int)gl[2] - bb) * a / 255));
}

static void d_paint_wall(void)
{
    u8 t[3], b[3], gl[3];
    int y, cx, cy, k;
    d_wall_colors(t, b, gl);
    d_grad(0, 0, DW(), DH(), t[0], t[1], t[2], b[0], b[1], b[2]);

    /* 抽象柔光：几层椭圆光晕 + 一条斜向光带，全部几何生成 */
    cx = DW() * 62 / 100; cy = DH() * 38 / 100;
    for (k = 4; k >= 1; --k) {
        int rad = k * DW() / 14, ry = rad / 2, a = 6 + k * 3;
        for (y = cy - ry; y <= cy + ry; ++y) {
            int yy = y - cy, half;
            if (yy * yy > ry * ry) continue;
            half = rad - (yy * yy * rad) / (ry * ry + 1);
            if (half <= 1) continue;
            d_fill(cx - half, y, half * 2, 1, d_wall_mix(y, t, b, gl, a));
        }
    }
    for (y = 0; y < DH(); ++y) {
        int bx = DW() * 12 / 100 + y * DW() / (DH() * 2);
        d_fill(bx, y, DW() / 9, 1, d_wall_mix(y, t, b, gl, 14));
    }
}

static void d_desktop_icon(int x, int y, const char* label, int kind)
{
    u32 fg = d_rgb(255, 255, 255);
    if (kind == 0) d_ico_folder(x + 6, y, 34);
    else if (kind == 2) d_ico_recycle(x + 6, y, 34);
    else           d_ico_info(x + 6, y, 34);
    d_text_c(x - 12, y + 38, 68, label, fg, 1);
}

static void d_paint_desktop_icons(void)
{
    d_desktop_icon(24, 28, T("此电脑", "This PC"), 1);
    d_desktop_icon(24, 112, T("文件", "Files"), 0);
    d_desktop_icon(24, 196, T("回收站", "Recycle Bin"), 2);
}

/* ==================================================================
 * 5. 任务栏
 * ================================================================== */
static int d_tb_y(void) { return DH() - TB_H; }
static int d_tb_first_x(void) { return DW() / 2 - (5 * TBI_W) / 2; }
static int d_tb_icon_x(int i) { return d_tb_first_x() + i * TBI_W; }

static void d_tb_button(int i, int active, int hover)
{
    int x = d_tb_icon_x(i), y = d_tb_y() + 4;
    u32 bg = hover ? d_c((u8*)d_th->hover) : d_c((u8*)d_th->task);
    u32 fg = d_c((u8*)d_th->text);
    if (hover) d_rrect(x + 2, y, TBI_W - 4, TB_H - 8, 6, bg);
    if (i == 0)      d_ico_start(x + TBI_W / 2 - 12, y + 8, 24);
    else if (i == 1) d_ico_search(x + TBI_W / 2 - 12, y + 8, 24, fg);
    else if (i == 2) d_ico_folder(x + TBI_W / 2 - 12, y + 8, 24);
    else if (i == 3) d_ico_terminal(x + TBI_W / 2 - 12, y + 8, 24);
    else             d_ico_settings(x + TBI_W / 2 - 12, y + 8, 24, fg);
    if (active) d_fill(x + TBI_W / 2 - 8, d_tb_y() + TB_H - 5, 16, 2,
                       d_c((u8*)d_th->accent));
}

static void d_paint_clock(void)
{
    int y = d_tb_y(), x = DW() - 150;
    long long t = (long long)sys_call0(SYS_GETTIME);
    int yy; unsigned mo, dd, hh, mi, ss;
    char buf[32];
    u32 fg = d_c((u8*)d_th->text), dim = d_c((u8*)d_th->dim);
    split_unix(t, &yy, &mo, &dd, &hh, &mi, &ss);
    /* 不铺实底：时钟变化时由 desktop_tick() 全量重绘，
       这里若填一块不透明色会破坏任务栏的亚克力观感。 */
    d_tray_icons(x + 6, y + 16, fg);
    snprintf(buf, sizeof(buf), "%02u:%02u", hh, mi);
    d_text(x + 68, y + 7, buf, fg, 1);
    snprintf(buf, sizeof(buf), "%04d/%02u/%02u", yy, mo, dd);
    d_text(x + 68, y + 25, buf, dim, 1);
    d_hh = (int)hh; d_mm = (int)mi;
}

static void d_paint_taskbar(void)
{
    int y = d_tb_y(), i;
    u8 tk[3];
    for (i = 0; i < 3; ++i) tk[i] = d_th->task[i];
    /* 亚克力：把主题色按 alpha 叠到壁纸上 */
    d_blend(0, y, DW(), TB_H, tk[0], tk[1], tk[2], d_th->task_a);
    d_fill(0, y, DW(), 1, d_c((u8*)d_th->edge));
    for (i = 0; i < 5; ++i) {
        int active = (i >= 2 && i <= 4 && d_wins[i - 2].open && !d_wins[i - 2].min);
        d_tb_button(i, active, 0);
    }
    d_paint_clock();
}

/* ==================================================================
 * 6. 窗口
 * ================================================================== */
static void d_win_defaults(void)
{
    int i;
    const char* titles[DWIN] = { "File Explorer", "Terminal",
                                 "Settings", "About Strange OS" };
    for (i = 0; i < DWIN; ++i) {
        struct d_win* w = &d_wins[i];
        w->open = 0; w->min = 0; w->max = 0; w->focus = 0;
        w->w = (i == 3) ? 460 : 640;
        w->h = (i == 3) ? 300 : 420;
        w->x = (DW() - w->w) / 2 + (i - 1) * 26;
        w->y = (DH() - TB_H - w->h) / 2 + (i - 1) * 22;
        if (w->y < 12) w->y = 12;
        w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h;
        w->title = titles[i];
        d_z[i] = i;
    }
}

static void d_win_open(int id)
{
    int k, pos = -1;
    struct d_win* w = &d_wins[id];
    w->open = 1; w->min = 0;
    for (k = 0; k < DWIN; ++k) if (d_z[k] == id) { pos = k; break; }
    if (pos >= 0) {
        for (k = pos; k < DWIN - 1; ++k) d_z[k] = d_z[k + 1];
        d_z[DWIN - 1] = id;
    }
    for (k = 0; k < DWIN; ++k) d_wins[k].focus = (k == id);
    d_focus = id;
    d_start = 0;
}

static void d_win_rect(struct d_win* w, int* x, int* y, int* ww, int* hh)
{
    if (w->max) { *x = 0; *y = 0; *ww = DW(); *hh = DH() - TB_H; }
    else { *x = w->x; *y = w->y; *ww = w->w; *hh = w->h; }
}

static void d_paint_win_content(int id, int x, int y, int w, int h)
{
    u32 fg = d_c((u8*)d_th->text), dim = d_c((u8*)d_th->dim);
    u32 acc = d_c((u8*)d_th->accent);
    char buf[96];
    int i;
    if (id == 0) {                       /* 文件资源管理器 */
        u32 side = d_c((u8*)d_th->wtitle);
        d_fill(x + 1, y + 1, 150, h - 2, side);
        d_text(x + 14, y + 16, T("快速访问", "Quick access"), dim, 1);
        {
            static const char* nav_en[5] = { "Home", "This PC", "C:", "D:", "Documents" };
            static const char* nav_zh[5] = { "主页", "此电脑", "C:", "D:", "文档" };
            for (i = 0; i < 5; ++i) {
                int ny = y + 44 + i * 30;
                if (i == 1) d_rrect(x + 6, ny - 5, 138, 26, 5,
                                    d_c((u8*)d_th->hover));
                d_text(x + 18, ny, T(nav_zh[i], nav_en[i]), fg, 1);
            }
        }
        d_text(x + 168, y + 14, "C:\\  >  Windows  >  System32", dim, 1);
        {
            static const char* items[8] = { "WINDOWS", "USERS", "DOCS",
                "SCRIPTS", "TOOLS", "FONTS", "ETC", "BOOTLOG.TXT" };
            for (i = 0; i < 8; ++i) {
                int cx = x + 176 + (i % 4) * 108;
                int cy = y + 52 + (i / 4) * 108;
                if (i < 7) d_ico_folder(cx + 8, cy, 40);
                else       d_ico_info(cx + 8, cy, 40);
                d_text_c(cx - 8, cy + 46, 72, items[i], fg, 1);
            }
        }
        d_fill(x + 151, y + 1, 1, h - 2, d_c((u8*)d_th->edge));
    } else if (id == 1) {               /* 终端：真实系统数据 */
        u64 cpu[3];
        u32 bg = d_rgb(16, 18, 28);
        d_fill(x + 1, y + 1, w - 2, h - 2, bg);
        sys_call1(SYS_CPUINFO, (u64)cpu);
        d_text(x + 16, y + 14, T("Strange OS  [开源]", "Strange OS  [open source]"),
               d_rgb(120, 226, 150), 1);
        d_text(x + 16, y + 38, "--------------------------------------------",
               d_rgb(60, 70, 90), 1);
        snprintf(buf, sizeof(buf), T("CPU 时钟 : %llu", "cpu ticks : %llu"), (unsigned long long)cpu[0]);
        d_text(x + 16, y + 60, buf, d_rgb(210, 216, 226), 1);
        snprintf(buf, sizeof(buf), T("空闲      : %llu", "idle      : %llu"), (unsigned long long)cpu[1]);
        d_text(x + 16, y + 80, buf, d_rgb(210, 216, 226), 1);
        snprintf(buf, sizeof(buf), T("繁忙      : %llu", "busy      : %llu"), (unsigned long long)cpu[2]);
        d_text(x + 16, y + 100, buf, d_rgb(210, 216, 226), 1);
        {
            struct proc_info procs[16];
            i64 n = sys_call2(SYS_PSLIST, (u64)procs, 16);
            snprintf(buf, sizeof(buf), T("进程数    : %d", "processes : %d"), (int)(n < 0 ? 0 : n));
            d_text(x + 16, y + 120, buf, d_rgb(210, 216, 226), 1);
        }
        d_text(x + 16, y + 152, "C:\\> _", d_rgb(120, 226, 150), 1);
        d_text(x + 16, y + h - 34,
               T("在命令行输入 gui 可重新打开桌面。",
                 "Type gui again in CMD to reopen the desktop."), dim, 1);
    } else if (id == 2) {               /* 设置 */
        d_text(x + 24, y + 20, T("个性化", "Personalization"), fg, 2);
        d_fill(x + 24, y + 52, w - 48, 1, d_c((u8*)d_th->edge));
        d_text(x + 24, y + 70, T("主题", "Theme"), fg, 1);
        d_rrect2(x + 24, y + 92, 110, 30, 6, d_c((u8*)d_th->edge),
                 d_dark_mode ? d_c((u8*)d_th->hover) : acc);
        d_text_c(x + 24, y + 99, 110, T("浅色", "Light"), d_rgb(255,255,255), 1);
        d_rrect2(x + 142, y + 92, 110, 30, 6, d_c((u8*)d_th->edge),
                 d_dark_mode ? acc : d_c((u8*)d_th->hover));
        d_text_c(x + 142, y + 99, 110, T("深色", "Dark"), d_rgb(255,255,255), 1);
        d_text(x + 24, y + 144, T("壁纸", "Wallpaper"), fg, 1);
        {
            static const char* nm_en[3] = { "Blue", "Violet", "Teal" };
            static const char* nm_zh[3] = { "蓝色", "紫色", "青色" };
            static const u8 col[3][3] = { {24,92,178}, {74,36,128}, {10,106,122} };
            for (i = 0; i < 3; ++i) {
                int bx = x + 24 + i * 122;
                d_rrect2(bx, y + 166, 110, 34, 6, d_c((u8*)d_th->edge),
                         d_rgb(col[i][0], col[i][1], col[i][2]));
                d_text_c(bx, y + 175, 110, T(nm_zh[i], nm_en[i]), d_rgb(255,255,255), 1);
                if (d_wall_style == i)
                    d_border(bx - 2, y + 164, 114, 38, acc);
            }
        }
        d_text(x + 24, y + 224, T("显示", "Display"), dim, 1);
        snprintf(buf, sizeof(buf), T("%d x %d  -  32 位线性帧缓冲", "%d x %d  -  32-bit linear framebuffer"), DW(), DH());
        d_text(x + 24, y + 248, buf, fg, 1);
        /* 语言按钮：点一下即时切换整个桌面 */
        d_text(x + 24, y + 264, T("语言", "Language"), dim, 1);
        d_rrect2(x + 380, y + 256, 90, 26, 6, d_c((u8*)d_th->edge),
                 !g_ui_lang ? acc : d_c((u8*)d_th->hover));
        d_text_c(x + 380, y + 262, 90, "中文", d_rgb(255,255,255), 1);
        d_rrect2(x + 480, y + 256, 90, 26, 6, d_c((u8*)d_th->edge),
                 g_ui_lang ? acc : d_c((u8*)d_th->hover));
        d_text_c(x + 480, y + 262, 90, "English", d_rgb(255,255,255), 1);
        d_text(x + 24, y + 270, T("分辨率（点击切换）", "Resolution (click to change)"), fg, 1);
        {
            static const int rw[4] = { 1024, 1280, 1600, 1920 };
            static const int rh[4] = { 768, 720, 1200, 1080 };
            for (i = 0; i < 4; ++i) {
                int bx = x + 24 + i * 130;
                d_rrect2(bx, y + 292, 118, 28, 6,
                         d_c((u8*)d_th->edge), d_c((u8*)d_th->hover));
                snprintf(buf, sizeof(buf), "%dx%d", rw[i], rh[i]);
                d_text_c(bx, y + 300, 118, buf, fg, 1);
            }
        }
        d_text(x + 24, y + h - 40,
               T("命令行：res 查看，setres <宽>x<高> 即时调整",
               "CMD: res lists / setres <W>x<H> changes it at runtime."), dim, 1);
    } else {                            /* 关于 */
        d_ico_info(x + 26, y + 22, 40);
        d_text(x + 82, y + 26, "Strange OS", fg, 2);
        d_text(x + 82, y + 58, T("开源业余操作系统", "Open source hobby operating system"),
               dim, 1);
        d_fill(x + 24, y + 92, w - 48, 1, d_c((u8*)d_th->edge));
        d_text(x + 24, y + 108, T("x86-64 长模式 / 微内核", "x86-64 long mode / microkernel"), fg, 1);
        d_text(x + 24, y + 130,
               T("用户态：VFS、控制台、命令行、网络、桌面",
                 "ring3: VFS, console, shell, netd, desktop"), fg, 1);
        d_text(x + 24, y + 152,
               T("支持 ELF64 / PE32+ / PE32 可执行文件",
                 "ELF64 + PE32+ / PE32 (WOW64) executables"), fg, 1);
        snprintf(buf, sizeof(buf), T("桌面：%d x %d，%s 主题", "desktop: %d x %d, %s theme"), DW(), DH(),
                 d_dark_mode ? T("深色","dark") : T("浅色","light"));
        d_text(x + 24, y + 174, buf, dim, 1);
    }
}

static void d_paint_win(int id)
{
    struct d_win* w = &d_wins[id];
    int x, y, ww, hh;
    u32 edge = d_c((u8*)d_th->edge), body = d_c((u8*)d_th->win);
    u32 ttl = d_c((u8*)d_th->wtitle), fg = d_c((u8*)d_th->text);
    if (!w->open || w->min) return;
    d_win_rect(w, &x, &y, &ww, &hh);
    if (!w->max) d_shadow(x, y, ww, hh, 10);
    d_rrect2(x, y, ww, hh, w->max ? 0 : 10,
             w->focus ? d_c((u8*)d_th->accent) : edge, body);
    d_fill(x + 1, y + 33, ww - 2, 1, edge);
    d_rrect(x + 1, y + 1, ww - 2, 32, w->max ? 0 : 9, ttl);
    /* 标题栏小图标与标题 */
    if (id == 0) d_ico_folder(x + 12, y + 7, 20);
    else if (id == 1) d_ico_terminal(x + 12, y + 7, 20);
    else if (id == 2) d_ico_settings(x + 12, y + 7, 20, fg);
    else d_ico_info(x + 12, y + 7, 20);
    d_text(x + 40, y + 9, T(d_win_zh[id], d_win_en[id]), fg, 1);
    /* 三个窗口按钮 */
    {
        int bx = x + ww - 46 * 3;
        d_text(bx + 14, y + 9, "-", fg, 1);
        d_text(bx + 60, y + 9, "[ ]", fg, 1);
        d_text(bx + 110, y + 9, "x", fg, 1);
    }
    d_paint_win_content(id, x + 1, y + 34, ww - 2, hh - 35);
}

static void d_paint_windows(void)
{
    int k;
    for (k = 0; k < DWIN; ++k) d_paint_win(d_z[k]);
}

/* ==================================================================
 * 7. 开始菜单
 * ================================================================== */
struct d_app { const char* name; int kind; u8 col[3]; };
static const char* d_app_zh[6] = {
    "资源管理器", "终端", "设置", "关于", "文件", "网络"
};
static const struct d_app d_apps[6] = {
    { "Explorer", 0, { 255, 185,  60} },
    { "Terminal", 1, {  40,  44,  58} },
    { "Settings", 2, {  56, 150, 230} },
    { "About",    3, {  70, 170, 120} },
    { "Files",    0, { 230, 150,  70} },
    { "Network",  4, { 130,  96, 210} }
};

static void d_start_rect(int* x, int* y, int* w, int* h)
{
    *w = START_W < DW() - 20 ? START_W : DW() - 20;
    *h = START_H < DH() - TB_H - 20 ? START_H : DH() - TB_H - 20;
    *x = (DW() - *w) / 2;
    *y = d_tb_y() - *h - 10;
}

static void d_paint_start(void)
{
    int x, y, w, h, i, j;
    u32 panel = d_c((u8*)d_th->panel), fg = d_c((u8*)d_th->text);
    u32 dim = d_c((u8*)d_th->dim), edge = d_c((u8*)d_th->edge);
    char buf[40];
    if (!d_start) return;
    d_start_rect(&x, &y, &w, &h);
    d_shadow(x, y, w, h, 12);
    /* 亚克力面板：先铺主题色，再让壁纸透出一点 */
    d_rrect2(x, y, w, h, 12, edge, panel);
    d_blend(x + 1, y + 1, w - 2, h - 2,
            (u8)d_th->wall_t[0], (u8)d_th->wall_t[1],
            (u8)d_th->wall_t[2], 12);

    /* 搜索框 */
    d_rrect2(x + 34, y + 22, w - 68, 36, 6, edge, d_c((u8*)d_th->win));
    d_ico_search(x + 44, y + 28, 24, dim);
    if (d_search[0]) d_text(x + 78, y + 32, d_search, fg, 1);
    else d_text(x + 78, y + 32, T("搜索应用和设置", "Search for apps and settings"),
               dim, 1);

    d_text(x + 34, y + 76, T("已固定", "Pinned"), fg, 1);
    d_text(x + w - 110, y + 76, T("所有应用 >", "All apps >"),
               d_c((u8*)d_th->accent), 1);
    for (i = 0; i < 6; ++i) {
        int cx = x + 34 + (i % 3) * ((w - 68) / 3);
        int cy = y + 104 + (i / 3) * 96;
        u32 ic = d_rgb(d_apps[i].col[0], d_apps[i].col[1], d_apps[i].col[2]);
        int kw = (w - 68) / 3 - 12;
        d_rrect(cx, cy, kw, 80, 8, d_c((u8*)d_th->hover));
        d_rrect(cx + kw / 2 - 20, cy + 14, 40, 40, 9, ic);
        if (d_apps[i].kind == 0) d_ico_folder(cx + kw / 2 - 14, cy + 20, 28);
        else if (d_apps[i].kind == 1) d_ico_terminal(cx + kw / 2 - 14, cy + 20, 28);
        else if (d_apps[i].kind == 2) d_ico_settings(cx + kw / 2 - 14, cy + 20, 28, fg);
        else if (d_apps[i].kind == 3) d_ico_info(cx + kw / 2 - 14, cy + 20, 28);
        else d_ico_network(cx + kw / 2 - 14, cy + 20, 28);
        d_text_c(cx, cy + 60, kw, T(d_app_zh[i], d_apps[i].name), fg, 1);
    }

    d_text(x + 34, y + 306, T("推荐的项目", "Recommended"), fg, 1);
    for (j = 0; j < 3; ++j) {
        int ry = y + 332 + j * 48;
        d_rrect(x + 34, ry, w - 68, 42, 6, d_c((u8*)d_th->hover));
        d_ico_info(x + 44, ry + 6, 30);
        snprintf(buf, sizeof(buf), T("最近使用的项目 %d", "Recent item %d"), j + 1);
        d_text(x + 86, ry + 8, buf, fg, 1);
        d_text(x + 86, ry + 24, "C:\\DOCS", dim, 1);
    }

    /* 底部用户栏 */
    d_fill(x + 1, y + h - 66, w - 2, 1, edge);
    d_fill(x + 34, y + h - 50, 34, 34, d_c((u8*)d_th->accent));
    d_text_c(x + 34, y + h - 42, 34, "A", d_rgb(255,255,255), 1);
    d_text(x + 82, y + h - 42, T("管理员", "Administrator"), fg, 1);
    d_rrect(x + w - 74, y + h - 52, 40, 38, 6, d_c((u8*)d_th->hover));
    d_text(x + w - 62, y + h - 42, T("电源", "PWR"), fg, 1);
    (void)i;
}

/* ==================================================================
 * 8. 全量绘制
 * ================================================================== */
static void d_paint_all(void)
{
    if (!d_on || !g_use_gop) return;
    d_cur_valid = 0;
    d_th = d_dark_mode ? &d_dark : &d_light;
    d_paint_wall();
    d_paint_desktop_icons();
    d_paint_windows();
    d_paint_taskbar();
    if (d_start) d_paint_start();
    d_cur_save(g_mx, g_my);
    d_cur_draw(g_mx, g_my);
}

/* ==================================================================
 * 9. 命中测试与事件
 * ================================================================== */
static int d_in(int px_, int py_, int x, int y, int w, int h)
{
    return px_ >= x && px_ < x + w && py_ >= y && py_ < y + h;
}

static void d_win_top(int id, int* x, int* y, int* w, int* h)
{
    d_win_rect(&d_wins[id], x, y, w, h);
}

static void d_click(int bx, int by)
{
    int i, k, x, y, w, h;
    /* 鼠标给的是物理坐标，布局一律按逻辑画布 */
    bx /= d_ui;
    by /= d_ui;
    /* 开始菜单优先 */
    if (d_start) {
        d_start_rect(&x, &y, &w, &h);
        if (!d_in(bx, by, x, y, w, h)) { d_start = 0; d_paint_all(); return; }
        /* 应用磁贴 */
        for (i = 0; i < 6; ++i) {
            int cx = x + 34 + (i % 3) * ((w - 68) / 3);
            int cy = y + 104 + (i / 3) * 96;
            int kw = (w - 68) / 3 - 12;
            if (d_in(bx, by, cx, cy, kw, 80)) {
                int id = d_apps[i].kind;
                d_win_open(id); d_paint_all(); return;
            }
        }
        /* 电源按钮 -> 退出桌面 */
        if (d_in(bx, by, x + w - 74, y + h - 52, 40, 38)) {
            desktop_leave(); return;
        }
        d_paint_all();
        return;
    }
    /* 窗口：从最上层往下 */
    for (k = DWIN - 1; k >= 0; --k) {
        int id = d_z[k];
        struct d_win* wi = &d_wins[id];
        if (!wi->open || wi->min) continue;
        d_win_top(id, &x, &y, &w, &h);
        if (!d_in(bx, by, x, y, w, h)) continue;
        if (d_in(bx, by, x + w - 46, y, 46, 33)) {   /* 关闭 */
            wi->open = 0; d_paint_all(); return;
        }
        if (d_in(bx, by, x + w - 92, y, 46, 33)) {   /* 最小化 */
            wi->min = 1; d_paint_all(); return;
        }
        if (d_in(bx, by, x + w - 138, y, 46, 33)) {  /* 最大化/还原 */
            if (wi->max) { wi->max = 0; }
            else { wi->max = 1; }
            d_paint_all(); return;
        }
        if (d_in(bx, by, x, y, w - 138, 33)) {       /* 标题栏：开始拖动 */
            d_drag = id; d_drag_dx = bx - x; d_drag_dy = by - y;
            wi->max = 0;
            d_win_open(id); d_paint_all(); return;
        }
        if (id == 2) {                                /* 设置里的按钮 */
            static const int rw[4] = { 1024, 1280, 1600, 1920 };
            static const int rh[4] = { 768, 720, 1200, 1080 };
            if (d_in(bx, by, x + 24, y + 34 + 92, 110, 30)) d_dark_mode = 0;
            else if (d_in(bx, by, x + 142, y + 34 + 92, 110, 30)) d_dark_mode = 1;
            else if (d_in(bx, by, x + 380, y + 34 + 256, 90, 26) ||
                     d_in(bx, by, x + 480, y + 34 + 256, 90, 26)) {
                /* 桌面语言切换：写注册表持久化，shell 登录后自动跟随 */
                char key[80], val[8];
                g_ui_lang = d_in(bx, by, x + 480, y + 34 + 256, 90, 26) ? 1 : 0;
                snprintf(key, sizeof(key), "HKU/%s/Language",
                         g_ui_lang_user[0] ? g_ui_lang_user : "default");
                snprintf(val, sizeof(val), "%s", g_ui_lang ? "en" : "zh");
                sys_call6(SYS_REG_SET, (i64)(u64)(void*)key,
                          (i64)(u64)(void*)"Locale", (i64)(u64)(void*)val,
                          0, 0, 0);
                d_paint_all(); return;
            }
            else {
                for (i = 0; i < 3; ++i)
                    if (d_in(bx, by, x + 24 + i * 122, y + 34 + 166, 110, 34))
                        d_wall_style = i;
                for (i = 0; i < 4; ++i)
                    if (d_in(bx, by, x + 24 + i * 130, y + 34 + 292, 118, 28)) {
                        console_apply_res((u32)rw[i], (u32)rh[i]);
                        return;                  /* 内部已按新分辨率全量重绘 */
                    }
            }
            d_paint_all(); return;
        }
        d_win_open(id); d_paint_all(); return;
    }
    /* 任务栏 */
    if (by >= d_tb_y()) {
        int first = d_tb_first_x();
        if (d_in(bx, by, first, d_tb_y(), 5 * TBI_W, TB_H)) {
            i = (bx - first) / TBI_W;
            if (i == 0) { d_start = !d_start; d_paint_all(); return; }
            if (i == 1) { d_start = 1; d_paint_all(); return; }
            if (i >= 2) { d_win_open(i - 2); d_paint_all(); return; }
        }
        if (bx >= DW() - 150) { d_paint_clock(); return; }
    }
    /* 桌面图标 */
    if (d_in(bx, by, 18, 24, 76, 250)) {
        d_win_open(bx < 100 && by < 100 ? 3 : 0);
        d_paint_all(); return;
    }
    d_paint_all();
}

/* ---------------- 对外接口（由 console.c 调用） ---------------- */
void desktop_enter(void)
{
    if (!g_use_gop || d_on) return;
    d_calc_ui();
    d_th = d_dark_mode ? &d_dark : &d_light;
    d_on = 1; d_start = 0; d_search[0] = 0;
    d_last_btn = 0; d_drag = -1; d_hh = -1; d_mm = -1;
    d_win_defaults();
    d_win_open(0);                 /* 开机先给一个资源管理器窗口 */
    d_paint_all();
}

void desktop_leave(void)
{
    if (!d_on) return;
    d_on = 0; d_start = 0; d_drag = -1; d_cur_valid = 0;
    /* 重画 CMD：渐变背景铺满 + 全部文本行重建 */
    gop_clear_screen();
    mark_dirty_all();
    flush_dirty();
}

int desktop_on(void) { return d_on; }

void desktop_mouse(int btn, int dx, int dy, int dz)
{
    int down;
    (void)dx; (void)dy; (void)dz;
    if (!d_on) return;
    down = (btn & 1) && !(d_last_btn & 1);
    d_last_btn = btn;
    if (d_drag >= 0 && (btn & 1)) {
        struct d_win* wi = &d_wins[d_drag];
        wi->x = g_mx / d_ui - d_drag_dx;
        wi->y = g_my / d_ui - d_drag_dy;
        if (wi->x < 0) wi->x = 0;
        if (wi->y < 0) wi->y = 0;
        if (wi->x + wi->w > DW()) wi->x = DW() - wi->w;
        if (wi->y + wi->h > DH() - TB_H) wi->y = DH() - TB_H - wi->h;
        d_paint_all();
        return;
    }
    if (!(btn & 1) && d_drag >= 0) d_drag = -1;
    d_cur_restore();
    if (down) {
        d_click(g_mx, g_my);       /* d_click 内部会 paint_all 并画指针 */
        return;
    }
    d_cur_save(g_mx, g_my);
    d_cur_draw(g_mx, g_my);
}

void desktop_key(u8 sc)
{
    int n;
    char ch;
    if (!d_on) return;
    if (sc == 0x01) {                     /* Esc */
        if (d_start) { d_start = 0; d_paint_all(); }
        else desktop_leave();
        return;
    }
    if (!d_start) return;
    if (sc == 0x0E) {                     /* Backspace */
        n = 0; while (d_search[n]) ++n;
        if (n > 0) d_search[n - 1] = 0;
        d_paint_all(); return;
    }
    ch = (u8)g_kmap[sc];
    if (g_shift && ch >= 'a' && ch <= 'z') ch = (u8)(ch - 32);
    if (ch < 32 || ch >= 127) return;
    n = 0; while (d_search[n]) ++n;
    if (n < (int)sizeof(d_search) - 2) { d_search[n] = ch; d_search[n + 1] = 0; }
    d_paint_all();
}

void desktop_tick(void)
{
    long long t;
    int yy; unsigned mo, dd, hh, mi, ss;
    if (!d_on) return;
    t = (long long)sys_call0(SYS_GETTIME);
    split_unix(t, &yy, &mo, &dd, &hh, &mi, &ss);
    if ((int)hh != d_hh || (int)mi != d_mm) d_paint_all();
}

/* 由 shell 的 setres 命令（经 MSG_CONSOLE_SETRES）或设置面板调用。
   必须在 console 进程上下文执行：SYS_SETRES 重映射的是调用者的页表。 */
i64 console_apply_res(u32 w, u32 h)
{
    struct gop_info gi;
    u8* p = (u8*)&gi;
    u32 i;
    i64 r = sys_call2(SYS_SETRES, (i64)w, (i64)h);
    if (r != 0) return r;
    for (i = 0; i < (u32)sizeof(gi); ++i) p[i] = 0;
    if (sys_call1(SYS_GOPINFO, (u64)&gi) != 0) return -4;
    g_gop = gi;
    g_fb = (volatile u8*)(GOP_IO_BASE + gi.map_offset);
    d_calc_ui();
    g_txt_ox = ((int)gi.width - VGA_TEXT_COLS * FONT_W) / 2;
    g_txt_oy = ((int)gi.height - VGA_TEXT_ROWS * FONT_H) / 2;
    if (g_txt_ox < 0) g_txt_ox = 0;
    if (g_txt_oy < 0) g_txt_oy = 0;
    g_mw = (int)gi.width;
    g_mh = (int)gi.height;
    if (g_mx >= g_mw) g_mx = g_mw - 1;
    if (g_my >= g_mh) g_my = g_mh - 1;
    if (desktop_on()) {
        /* 窗口按新画布重新居中，保留打开/最小化状态 */
        for (i = 0; i < DWIN; ++i) {
            struct d_win* wi = &d_wins[i];
            int nx = (DW() - wi->w) / 2 + ((int)i - 1) * 26;
            int ny = (DH() - TB_H - wi->h) / 2 + ((int)i - 1) * 22;
            if (nx < 0) nx = 0;
            if (ny < 12) ny = 12;
            wi->x = nx; wi->y = ny;
        }
        d_cur_valid = 0;
        d_paint_all();
    } else {
        gop_clear_screen();
        mark_dirty_all();
        flush_dirty();
    }
    return 0;
}

#endif /* STRANGE_DESKTOP_IMPL_H */
