/*
 * console.c -> CONSOLE.ELF
 *
 * 用户态控制台 + 键盘 / 鼠标驱动服务，绑定 EP_CONSOLE。
 *
 * 显示后端两条，共用同一份 80x25 的 cell 缓冲：
 *   - BIOS：VGA 文本缓冲 0xB8000（硬件文本模式）
 *   - UEFI：GOP 线性帧缓冲 + 内置 8x16 点阵字体（OVMF/GOP 图形模式）
 *
 * 两套光标，互不干扰、可同时在屏：
 *   1) CMD 插入光标（文本光标）：输入行的插入点，方向键 / Home / End /
 *      上下历史 / Ctrl+左右 都能移动，鼠标左键点输入行可直接定位。
 *      I 形竖线光标：亮相位白色、灭相位灰色，两种相位都可见。
 *   2) 鼠标指针：由 aero_arrow_xl.bmp 转换而来的 20x32 Aero 白箭头。
 *      GOP 下逐像素绘制；VGA 文本模式下用半块字符拼出相同轮廓。
 *      位置来自内核 IRQ12 转发的 PS/2 相对位移。
 *      左键点输入行 -> 定位插入点；左键拖拽 -> 框选并自动复制；
 *      右键 -> 粘贴到插入点。
 *
 * 行编辑由本服务完成：shell 打印提示符后开始轮询 SYS_READ，console
 * 把当前 (row,col) 记为输入行起点，键盘字符直接绘制到该行，回车时
 * 把整行（含换行）放进键盘环形缓冲，shell 逐字读出执行。
 *
 * 剪贴板：
 *   - Shift+方向键 选择屏幕文本；Ctrl+C 复制选区（无选区时复制当前输入行）
 *   - Ctrl+A 复制整屏；Ctrl+V / Shift+Ins 粘贴到插入点
 *   - 鼠标拖拽框选自动复制，右键粘贴
 *   - CLIP 命令通过 MSG_CLIP_GET / MSG_CLIP_SET 分页读写，任意长度不截断
 *
 * 单一 SYS_IPC_RECV(EP_CONSOLE, &m) 主循环，同时接收：
 *   - VFS 转发来的 SYS_WRITE / SYS_READ / MSG_CLS 请求（需回复）
 *   - 内核 IRQ1 / IRQ12 / PIT 的通知（异步，不回复）
 *   - shell 的剪贴板请求（需回复）
 */
#include "ulib.h"
#include "font8x16.h"
#include "aero_arrow.h"
#include "inflate.h"

#define VGA_CELLS   (VGA_TEXT_ROWS * VGA_TEXT_COLS)   /* 2000 */

/* ---------------- 屏幕历史回滚（滚轮 / 中键翻页） ----------------
   scroll_up 丢弃顶行前先存进环形缓冲；g_view_back>0 时显示历史视图，
   屏幕内容与显示视图解耦：所有渲染走 view_cell()/view_wide()。 */
#define HIST_LINES   256                 /* 约 10 屏历史，环形覆盖 */

static u16 g_scrhist[HIST_LINES][VGA_TEXT_COLS];
static u8  g_scrhist_wide[HIST_LINES][VGA_TEXT_COLS];
static int g_hist_lines;                 /* 已累积历史行数 0..HIST_LINES */
static int g_hist_head;                  /* 环形写位置 */
static int g_view_back;                  /* 向上翻的行数，0=实时屏幕 */

static void mark_dirty_all(void);        /* 前置声明（view_scroll 用到） */

/* ---------------- 字体与文本编码子系统 ----------------
   系统默认 UTF-8（代码页 65001），CHCP 936 可切回 GBK 兼容模式。
   字库全部放在 C:\FONTS\*.FNT / *.FNZ，经 VFS 用 SYS_OPEN/SYS_READ 载入：
     ASCII<n>.FNT   7 套 8x16 ASCII 点阵（运行时切换）
     HANZI.FNZ      DEFLATE 压缩的 6768*32 字节 16x16 汉字点阵
     UNICODE.FNT    Unicode 码点 -> GB2312 索引的升序映射表（6768 项）

   屏幕 cell 里始终存 GB2312 的 lead/trail 两字节（渲染层只认这个），
   UTF-8 输入先解码成码点，再查 UNICODE.FNT 反查 GB2312 索引后转回
   lead/trail。这样 GOP 绘制、历史回滚、选区命中测试全都不用改。 */
#define FNT_MAGIC   0x314E4654u
#define FNZ_MAGIC   0x315A4E46u
#define UNI_MAGIC   0x324E4655u
#define FNT_HDR     32
#define FNZ_HDR     16
#define FONT_SHORT  8
#define FONT_CNT    7
#define HANZI_CNT   6768
#define CODEPAGE_UTF8 65001
#define CODEPAGE_GBK  936

static u8  g_ascii[256 * 16];        /* 当前字体的 ASCII 8x16 点阵 */
static u8  g_hanzi[HANZI_CNT * 32];  /* 共享 GB2312 16x16 点阵 */
static u8  g_zipbuf[150 * 1024];     /* 压缩字库读入缓冲（仅启动期用） */
static u8  g_unimap[32 + HANZI_CNT * 4]; /* UNICODE.FNT 原样载入 */
static u8  g_wide[VGA_CELLS];        /* 'L' / 'T' / 0 */
static u8  g_gbk_lead;               /* GBK 待配对首字节，0=无 */
/* UTF-8 多字节序列收集状态 */
static u32 g_u8_cp;                  /* 正在累积的码点 */
static int g_u8_need;                /* 还需几个续字节 */
static int g_u8_min;                 /* 码点最小值（拒绝过长编码） */
static u32 g_codepage = CODEPAGE_UTF8; /* 系统默认 UTF-8 */
static int  g_hanzi_loaded;          /* 共享中文字库是否加载成功 */
static int  g_unimap_loaded;         /* Unicode 映射表是否可用 */
static char g_font_short[FONT_SHORT + 1];  /* 当前字体短名 */

/* ---------------- 中文输入法（拼音 → 单字）----------------
   Shift 单按切换中英文；中文状态敲拼音，候选条显示在屏幕最后一行，
   数字键 1-9 选字上屏，空格选第一个，Esc/Backspace 取消。 */
static int  g_ime_on;                       /* 1 = 中文拼音输入 */
static char g_ime_py[16];                   /* 拼音缓冲 */
static int  g_ime_pylen;
static u32  g_ime_cands[9];                 /* 候选字 Unicode 码点 */
static int  g_ime_candn;
static int  g_ime_row = -1;                 /* 候选条所在行（-1=未显示） */
static u16  g_ime_row_save[VGA_TEXT_COLS];  /* 候选条行原始内容 */
static u8   g_ime_row_wide[VGA_TEXT_COLS];
static u8   g_shift_pressed;                /* Shift 当前是否按下 */
static u8   g_shift_used;                   /* 按住 Shift 期间是否打了别的键 */

/* 精简拼音表：每项是一个音节对应的常用单字（Unicode 码点）。
   先覆盖高频字，够"从一个字开始"；后续可扩充。 */
struct ime_entry { const char* py; const u32* cps; u8 n; };

/* 候选字 Unicode 码点（GB2312 一级常用字，uni_lookup 都能查到） */
static const u32 IME_A[]    = { 0x554A, 0x963F, 0x54C8, 0x82FA, 0x7231 }; /* 啊阿埃挨哎爱 */
static const u32 IME_BA[]   = { 0x516B, 0x5DF4, 0x62D4, 0x9748, 0x767D }; /* 八把爸霸白 */
static const u32 IME_ZHONG[]= { 0x4E2D, 0x79CD, 0x4F17, 0x7EC8 };         /* 中种众终 */
static const u32 IME_WEN[]  = { 0x6587, 0x95EE, 0xFF0F, 0x7EB9 };         /* 文问，纹 */
static const u32 IME_NI[]   = { 0x4F60, 0x6CE8, 0x5C3C, 0x62DF };         /* 你泥尼拟 */
static const u32 IME_HAO[]  = { 0x597D, 0x53F7, 0x8017, 0x6BDB };         /* 好号耗毛 */
static const u32 IME_SHI[]  = { 0x662F, 0x65F6, 0x5E02, 0x4E8B, 0x53F2 }; /* 是时市事史 */
static const u32 IME_DE[]   = { 0x7684, 0x5F97, 0x5730 };                 /* 的得地 */
static const u32 IME_WO[]   = { 0x6211, 0x5A04, 0x814E };                 /* 我窝握 */
static const u32 IME_TA[]   = { 0x4ED6, 0x5B83, 0x8E0F, 0x62C9 };         /* 他她它踏拉 */
static const u32 IME_YI[]   = { 0x4E00, 0x4EE5, 0x533A, 0x5F02, 0x8863 }; /* 一以区异衣 */
static const u32 IME_BU[]   = { 0x4E0D, 0x6B65, 0x90E8, 0x5E03 };         /* 不步部布 */
static const u32 IME_LE[]   = { 0x4E86, 0x4E50, 0x52B3, 0x7C7B };         /* 了乐劳类 */
static const u32 IME_ZAI[]  = { 0x5728, 0x518D, 0x8F7D, 0x675D };         /* 在再载宰 */
static const u32 IME_REN[]  = { 0x4EBA, 0x8BA4, 0x65E5, 0x4EFB };         /* 人认日任 */
static const u32 IME_YOU[]  = { 0x6709, 0x53CB, 0x6CB9, 0x5E74 };         /* 有友油年 */
static const u32 IME_DA[]   = { 0x5927, 0x6253, 0x8FBE, 0x7B54 };         /* 大打达答 */
static const u32 IME_XIAO[] = { 0x5C0F, 0x7B11, 0x6548, 0x9500 };         /* 小笑效销 */
static const u32 IME_TIAN[] = { 0x5929, 0x7530, 0x6DFB, 0x7B14 };         /* 天田添笔 */
static const u32 IME_DI[]   = { 0x5730, 0x7B2C, 0x5F1F, 0x5E95 };         /* 地第弟底 */

static const struct ime_entry IME_TABLE[] = {
    { "a",    IME_A,    5 }, { "ba",   IME_BA,   5 },
    { "zhong",IME_ZHONG,4 }, { "wen",  IME_WEN,  4 },
    { "ni",   IME_NI,   4 }, { "hao",  IME_HAO,  4 },
    { "shi",  IME_SHI,  5 }, { "de",   IME_DE,   3 },
    { "wo",   IME_WO,   3 }, { "ta",   IME_TA,   4 },
    { "yi",   IME_YI,   5 }, { "bu",   IME_BU,   4 },
    { "le",   IME_LE,   4 }, { "zai",  IME_ZAI,  4 },
    { "ren",  IME_REN,  4 }, { "you",  IME_YOU,  4 },
    { "da",   IME_DA,   4 }, { "xiao", IME_XIAO, 4 },
    { "tian", IME_TIAN, 4 }, { "di",   IME_DI,   4 },
};
#define IME_TBL_N ((int)(sizeof(IME_TABLE)/sizeof(IME_TABLE[0])))

/* UTF-8 解码与宽字符写入会调用渲染层函数，后者定义在后面 */
static void newline(void);
static void put_char(char c);
static void mark_dirty_row(int r);

static const char* const FONT_NAMES[FONT_CNT] = {
    "CASCADIA", "CASCODE", "CONSOLA", "MSGOTHIC",
    "KAITI", "FANGSONG", "SIMSUN"
};
/* 系统默认 UTF-8，中文标签一律用 UTF-8 字节序列 */
static const char* const FONT_LABELS[FONT_CNT] = {
    "Cascadia Mono", "Cascadia Code", "Consolas", "MS Gothic",
    "\xE6\xA5\xB7\xE4\xBD\x93",                    /* 楷体 */
    "\xE4\xBB\xBF\xE5\xAE\x8B\xE4\xBD\x93",        /* 仿宋体 */
    "\xE6\x96\xB0\xE5\xAE\x8B\xE4\xBD\x93"         /* 新宋体 */
};

#define VGA_ATTR    0x07                              /* 浅灰/黑 */
#define ATTR_REV    0x70                              /* 黑/浅灰：反色 */
#define ATTR_MOUSE  0x0F                              /* 亮白箭头 / 黑底 */
#define ATTR_CARET  0x0F                              /* 亮白竖线光标 */
#define CLIP_MAX    4096
#define KB_SIZE     4096
#define EDIT_MAX    200
#define HIST_MAX    8

static volatile u16* g_vga;      /* = (volatile u16*)USER_IO_BASE */
static u16  g_screen[VGA_CELLS];  /* 低 8 位字符，高 8 位属性 */
static int  g_row, g_col;
static int  g_cursor_on = 1;
static int  g_line_start;         /* 当前输出行在 g_screen 里的线性起点 */
static int  g_dirty_r0 = VGA_TEXT_ROWS, g_dirty_r1 = -1;

/* ---------------- GOP 图形后端 ---------------- */
/* 纯 CMD：已移除 gui 全屏桌面，只剩命令行。
   setres 运行时切分辨率的实现保留在本文件（原先放在 desktop.h 末尾）。 */
i64  console_apply_res(u32 w, u32 h);

/* 界面语言：0 = 简体中文，1 = English。由 MSG_CONSOLE_LANG 更新，
   CMD 的提示与横幅按它切换。 */
static int  g_ui_lang;
static char g_ui_lang_user[32];

static volatile u8* g_fb;
static struct gop_info g_gop;
/* 文本区在图形帧缓冲里的居中偏移：整屏纯黑底，80x25 终端面板居中，
   鼠标指针和右键菜单都画在同一块帧缓冲上。 */
static int g_txt_ox, g_txt_oy;
static int  g_use_gop;
static u32  g_light, g_dark, g_white, g_shadow;

/* ---------------- 键盘环形缓冲 ---------------- */
static u8  g_kbuf[KB_SIZE];
static u32 g_khead, g_ktail;
static int g_shift, g_ctrl, g_alt;
static int g_skip_ext;           /* 跳过/解释 0xE0 扩展键的下一字节 */
/* 锁定键状态：直接影响 LED 灯，也影响数字小键盘出数字还是方向键 */
static int g_caps, g_numlock, g_scroll;
static int g_raw_mode;           /* 1 = 全屏程序原始按键模式（不回显、送 ANSI 序列） */

/* 扫描码 -> ASCII（按下码，bit7=0）。索引 0..0x7F */
static u8 g_kmap[128];
static u8 g_kmap_shift[128];

/* ---------------- CMD 行编辑器 / 插入光标 ---------------- */
static int  g_edit_active;
static int  g_edit_base;               /* 输入行首字符在 g_screen 的线性下标 */
static char g_edit[EDIT_MAX];
static int  g_edit_len, g_caret;
static int  g_overwrite;               /* Insert 键切换插入 / 改写 */
static char g_hist[HIST_MAX][EDIT_MAX];
static int  g_hist_count, g_hist_pos;

/* ---------------- 选区与剪贴板 ---------------- */
static u8  g_clip[CLIP_MAX];
static u32 g_clip_len;
static int g_sel_active;
static int g_sel_anchor, g_sel_caret;
static int g_sel_row, g_sel_col;

/* ---------------- 鼠标 ---------------- */
static int g_mx, g_my;                 /* 指针绝对坐标（屏幕像素） */
static int g_mw, g_mh;                 /* 允许的坐标范围 */
static int g_mprev;                    /* 上一次按键位图 */
static int g_mdrag;                    /* 左键拖拽中 */
static int g_mdown_cell;
static int g_mdown_is_input;
static int g_mdraw_shown, g_mdraw_x, g_mdraw_y, g_mdraw_cell;
static int g_mdraw_cells[ARROW_TEXT_COLS * ARROW_TEXT_ROWS];
static int g_mouse_dirty;              /* 指针需要擦除/重画 */
static int s_mouse_dz;                 /* 最近一次滚轮增量（诊断用） */

/* ---------------- 右键菜单（Win10 风格） ----------------
   浅色面板 + 1px 灰边框 + 蓝色悬停高亮 + 分组分隔线；
   几何用"逻辑坐标"存储，绘制与命中按 g_txt_scale 缩放。 */
#define MENU_W_CH   12                 /* 菜单宽（逻辑字符格） */
#define MENU_ITEMS  7
typedef struct { const char* zh; const char* en; u8 sep; } menu_item_t;
static const menu_item_t MENU_IT[MENU_ITEMS] = {
    { "复制",   "Copy",       0 },
    { "粘贴",   "Paste",      0 },
    { "剪切",   "Cut",        0 },
    { NULL,     NULL,         1 },      /* 分隔线 */
    { "全选",   "Select All", 0 },
    { "放大",   "Zoom In",    0 },
    { "缩小",   "Zoom Out",   0 },
};
static int g_menu_open;
static int g_menu_px, g_menu_py;       /* 菜单左上角（逻辑坐标） */
static int g_menu_sel;                 /* 当前高亮项下标，-1 无 */
static int g_menu_drawn;               /* 上一帧是否画过菜单（用于擦除） */
static int g_menu_changed;             /* 菜单位置/开关变化：需要擦底重画 */
static int g_menu_repaint;             /* 菜单内容变化（开/关/悬停）：需要重画 */
static int g_menu_rx0, g_menu_ry0, g_menu_rx1, g_menu_ry1;  /* 物理像素范围（擦除用） */

static void kb_put(u8 c)
{
    u32 n = (g_khead + 1) % KB_SIZE;
    if (n != g_ktail) { g_kbuf[g_khead] = c; g_khead = n; }
}

static int kb_get(u8* c)
{
    if (g_khead == g_ktail) return 0;
    *c = g_kbuf[g_ktail];
    g_ktail = (g_ktail + 1) % KB_SIZE;
    return 1;
}

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

/* ---------------- 键盘映射表 ---------------- */
static void keyboard_init_maps(void)
{
    int i;
    for (i = 0; i < 128; ++i) { g_kmap[i] = 0; g_kmap_shift[i] = 0; }

    g_kmap[0x02] = '1'; g_kmap[0x03] = '2'; g_kmap[0x04] = '3';
    g_kmap[0x05] = '4'; g_kmap[0x06] = '5'; g_kmap[0x07] = '6';
    g_kmap[0x08] = '7'; g_kmap[0x09] = '8'; g_kmap[0x0A] = '9';
    g_kmap[0x0B] = '0'; g_kmap[0x0C] = '-'; g_kmap[0x0D] = '=';
    g_kmap_shift[0x02] = '!'; g_kmap_shift[0x03] = '@';
    g_kmap_shift[0x04] = '#'; g_kmap_shift[0x05] = '$';
    g_kmap_shift[0x06] = '%'; g_kmap_shift[0x07] = '^';
    g_kmap_shift[0x08] = '&'; g_kmap_shift[0x09] = '*';
    g_kmap_shift[0x0A] = '('; g_kmap_shift[0x0B] = ')';
    g_kmap_shift[0x0C] = '_'; g_kmap_shift[0x0D] = '+';

    g_kmap[0x0E] = '\b';                 /* Backspace */
    g_kmap[0x0F] = '\t';                 /* Tab */
    g_kmap[0x1C] = '\n';                 /* Enter */
    g_kmap[0x39] = ' ';                  /* Space */

    g_kmap[0x10] = 'q'; g_kmap[0x11] = 'w'; g_kmap[0x12] = 'e';
    g_kmap[0x13] = 'r'; g_kmap[0x14] = 't'; g_kmap[0x15] = 'y';
    g_kmap[0x16] = 'u'; g_kmap[0x17] = 'i'; g_kmap[0x18] = 'o';
    g_kmap[0x19] = 'p'; g_kmap[0x1A] = '['; g_kmap[0x1B] = ']';
    g_kmap_shift[0x10] = 'Q'; g_kmap_shift[0x11] = 'W';
    g_kmap_shift[0x12] = 'E'; g_kmap_shift[0x13] = 'R';
    g_kmap_shift[0x14] = 'T'; g_kmap_shift[0x15] = 'Y';
    g_kmap_shift[0x16] = 'U'; g_kmap_shift[0x17] = 'I';
    g_kmap_shift[0x18] = 'O'; g_kmap_shift[0x19] = 'P';
    g_kmap_shift[0x1A] = '{'; g_kmap_shift[0x1B] = '}';

    g_kmap[0x1E] = 'a'; g_kmap[0x1F] = 's'; g_kmap[0x20] = 'd';
    g_kmap[0x21] = 'f'; g_kmap[0x22] = 'g'; g_kmap[0x23] = 'h';
    g_kmap[0x24] = 'j'; g_kmap[0x25] = 'k'; g_kmap[0x26] = 'l';
    g_kmap[0x27] = ';'; g_kmap[0x28] = '\''; g_kmap[0x29] = '`';
    g_kmap_shift[0x1E] = 'A'; g_kmap_shift[0x1F] = 'S';
    g_kmap_shift[0x20] = 'D'; g_kmap_shift[0x21] = 'F';
    g_kmap_shift[0x22] = 'G'; g_kmap_shift[0x23] = 'H';
    g_kmap_shift[0x24] = 'J'; g_kmap_shift[0x25] = 'K';
    g_kmap_shift[0x26] = 'L'; g_kmap_shift[0x27] = ':';
    g_kmap_shift[0x28] = '"'; g_kmap_shift[0x29] = '~';

    g_kmap[0x2C] = 'z'; g_kmap[0x2D] = 'x'; g_kmap[0x2E] = 'c';
    g_kmap[0x2F] = 'v'; g_kmap[0x30] = 'b'; g_kmap[0x31] = 'n';
    g_kmap[0x32] = 'm'; g_kmap[0x33] = ','; g_kmap[0x34] = '.';
    g_kmap[0x35] = '/';
    g_kmap_shift[0x2C] = 'Z'; g_kmap_shift[0x2D] = 'X';
    g_kmap_shift[0x2E] = 'C'; g_kmap_shift[0x2F] = 'V';
    g_kmap_shift[0x30] = 'B'; g_kmap_shift[0x31] = 'N';
    g_kmap_shift[0x32] = 'M'; g_kmap_shift[0x33] = '<';
    g_kmap_shift[0x34] = '>'; g_kmap_shift[0x35] = '?';
    /* 0x2B = 反斜杠键（evdev KEY_BACKSLASH）：shift 之后是 '|'，
       shell 的管道记号要用它。之前漏了，导致 | 打不出来。 */
    g_kmap[0x2B] = '\\'; g_kmap_shift[0x2B] = '|';
}

/* ---------------- COM1 镜像输出 / 事件日志 ----------------
   两条引导链都把控制台字符送到串口，便于自动化验证；
   UEFI/GOP 下这是除图形帧缓冲之外的第二路可靠输出。 */
static void serial_putc(char c)
{
    u32 spins = 20000;
    while (spins-- && !(sys_call1(SYS_PORT_IN, 0x3FD) & 0x20)) { }
    sys_call2(SYS_PORT_OUT, 0x3F8, (u64)(unsigned char)c);
}

static void serial_hex32(u32 v)
{
    int i;
    for (i = 28; i >= 0; i -= 4) {
        u32 d = (v >> (u32)i) & 0xF;
        serial_putc((char)(d < 10 ? '0' + d : 'a' + d - 10));
    }
}

static void serial_puts(const char* s)
{
    while (*s) serial_putc(*s++);
}

static void serial_dec(int v)
{
    char buf[16];
    int i = 0;
    if (v < 0) { serial_putc('-'); v = -v; }
    if (v == 0) { serial_putc('0'); return; }
    while (v) { buf[i++] = (char)('0' + v % 10); v /= 10; }
    while (i) serial_putc(buf[--i]);
}

/* 自动化验证用的结构化事件，不影响屏幕内容 */
static void serial_event(const char* what, int n)
{
    serial_puts("\r\n[console] ");
    serial_puts(what);
    serial_putc(' ');
    serial_dec(n);
    serial_puts("\r\n");
}

static void serial_edit_base(int idx)
{
    serial_puts("\r\n[edit] base ");
    serial_dec(idx / VGA_TEXT_COLS);
    serial_putc(',');
    serial_dec(idx % VGA_TEXT_COLS);
    serial_puts("\r\n");
}

static void serial_mouse_pos(int btn)
{
    serial_puts("\r\n[M] ");
    serial_dec(g_mx);
    serial_putc(',');
    serial_dec(g_my);
    serial_putc(' ');
    serial_dec((g_mx - g_txt_ox) / FONT_W);
    serial_putc(',');
    serial_dec((g_my - g_txt_oy) / FONT_H);
    serial_puts(" b");
    serial_dec(btn);
    serial_puts(" z");
    serial_dec(s_mouse_dz);
    serial_puts("\r\n");
}

static void serial_note(const char* what, u32 n)
{
    serial_puts("\r\n[clipboard] ");
    serial_puts(what);
    serial_putc(' ');
    serial_dec((int)n);
    serial_puts(" bytes\r\n");
}

/* ---------------- 字体加载（经 VFS） ---------------- */
/* 打开 "C:\FONTS\<name>" 并把前 max 字节读进 dst，返回读到的字节数，失败 -1。
   通过 SYS_OPEN/SYS_READ 走内核 POSIX 转发到 EP_VFS，无需改内核。 */
static int font_read_file(const char* path, u8* dst, u32 max)
{
    char full[64];
    int i = 0, fd;
    u32 got = 0;
    const char* p = "C:\\FONTS\\";
    while (*p) full[i++] = *p++;
    p = path;
    while (*p && i < (int)sizeof(full) - 1) full[i++] = *p++;
    full[i] = 0;
    fd = (int)sys_call2(SYS_OPEN, (u64)(u64)full, 0);
    if (fd < 3) return -1;
    while (got < max) {
        u32 want = max - got;
        i64 n;
        if (want > IPC_DATA_MAX) want = IPC_DATA_MAX;
        /* SYS_READ 的回复负载写回 dst+got，长度 want */
        n = sys_call3(SYS_READ, (u64)fd, (u64)(dst + got), (u64)want);
        if (n <= 0) break;
        got += (u32)n;
    }
    sys_call1(SYS_CLOSE, (u64)fd);
    return (int)got;
}

/* 校验 .FNT 头：magic + kind + count + bpr + 尺寸，返回点阵数据偏移或 -1 */
static int font_header_ok(const u8* d, u32 kind, u32 count, u32 bpr, u32 cw)
{
    u32 magic, k, cnt, bp, h, w;
    magic = (u32)d[0] | ((u32)d[1] << 8) | ((u32)d[2] << 16) | ((u32)d[3] << 24);
    k     = (u32)d[4] | ((u32)d[5] << 8) | ((u32)d[6] << 16) | ((u32)d[7] << 24);
    cnt   = (u32)d[8] | ((u32)d[9] << 8) | ((u32)d[10] << 16) | ((u32)d[11] << 24);
    bp    = (u32)d[12] | ((u32)d[13] << 8) | ((u32)d[14] << 16) | ((u32)d[15] << 24);
    h     = (u32)d[16] | ((u32)d[17] << 8) | ((u32)d[18] << 16) | ((u32)d[19] << 24);
    w     = (u32)d[20] | ((u32)d[21] << 8) | ((u32)d[22] << 16) | ((u32)d[23] << 24);
    return (magic == FNT_MAGIC && k == kind && cnt == count &&
            bp == bpr && h == 16 && w == cw) ? FNT_HDR : -1;
}

/* 加载压缩中文字库：HANZI.FNZ 的 16 字节头 + raw DEFLATE 流，
   解压到 g_hanzi（6768*32 字节）。PAYLOAD 里只存压缩版，省约 70 KiB。 */
static int font_load_hanzi(void)
{
    u8 hdr[FNZ_HDR];
    u32 magic, raw, comp;
    int got;
    if (font_read_file("HANZI.FNZ", hdr, FNZ_HDR) != FNZ_HDR) return 0;
    magic = (u32)hdr[0] | ((u32)hdr[1] << 8) | ((u32)hdr[2] << 16)
          | ((u32)hdr[3] << 24);
    raw   = (u32)hdr[4] | ((u32)hdr[5] << 8) | ((u32)hdr[6] << 16)
          | ((u32)hdr[7] << 24);
    comp  = (u32)hdr[8] | ((u32)hdr[9] << 8) | ((u32)hdr[10] << 16)
          | ((u32)hdr[11] << 24);
    if (magic != FNZ_MAGIC || raw != HANZI_CNT * 32 ||
        comp == 0 || comp > sizeof(g_zipbuf)) return 0;
    /* font_read_file 每次都从头读，因此把「头+压缩数据」整块读进缓冲后
       跳过前 16 字节交给解压器。 */
    got = font_read_file("HANZI.FNZ", g_zipbuf, FNZ_HDR + comp);
    if (got < (int)(FNZ_HDR + comp)) return 0;
    if (fnt_inflate(g_zipbuf + FNZ_HDR, comp, g_hanzi, HANZI_CNT * 32)
        != (int)(HANZI_CNT * 32)) return 0;
    return 1;
}

/* 载入 UNICODE.FNT：32 字节头 + 6768 项 (u16 码点, u16 GB2312 索引)，
   按码点升序。UTF-8 解码后二分查它得到点阵索引。 */
static int font_load_unimap(void)
{
    u8 hdr[FNT_HDR];
    u32 magic, cnt;
    int got;
    if (font_read_file("UNICODE.FNT", hdr, FNT_HDR) != FNT_HDR) return 0;
    magic = (u32)hdr[0] | ((u32)hdr[1] << 8) | ((u32)hdr[2] << 16)
          | ((u32)hdr[3] << 24);
    cnt   = (u32)hdr[8] | ((u32)hdr[9] << 8) | ((u32)hdr[10] << 16)
          | ((u32)hdr[11] << 24);
    if (magic != UNI_MAGIC || cnt != HANZI_CNT) return 0;
    got = font_read_file("UNICODE.FNT", g_unimap, sizeof(g_unimap));
    return got == (int)sizeof(g_unimap) ? 1 : 0;
}

/* 二分查 Unicode 码点，返回 GB2312 点阵索引（0..6767），找不到返回 -1 */
static int uni_lookup(u32 cp)
{
    int lo = 0, hi = HANZI_CNT - 1;
    if (!g_unimap_loaded || cp > 0xFFFFu) return -1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        const u8* e = g_unimap + FNT_HDR + mid * 4;
        u32 c = (u32)e[0] | ((u32)e[1] << 8);
        if (c == cp) {
            u32 gi = (u32)e[2] | ((u32)e[3] << 8);
            return (gi == 0xFFFFu) ? -1 : (int)gi;
        }
        if (c < cp) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

/* 把一个宽字符写入相邻两个 cell：把 GB2312 索引还原成 lead/trail，
   渲染层 gop_draw_hanzi 继续用原来的 (lead-0xB0)*94+(trail-0xA1) 公式。 */
static void put_wide_by_index(int gi)
{
    u8 lead = (u8)(0xB0u + (u32)gi / 94u);
    u8 trail = (u8)(0xA1u + (u32)gi % 94u);
    int idx;
    if (g_col + 2 > VGA_TEXT_COLS) newline();
    idx = g_row * VGA_TEXT_COLS + g_col;
    g_screen[idx]     = (u16)((VGA_ATTR << 8) | lead);
    g_screen[idx + 1] = (u16)((VGA_ATTR << 8) | trail);
    g_wide[idx]   = 'L';
    g_wide[idx + 1] = 'T';
    g_col += 2;
    mark_dirty_row(g_row);
    if (g_col >= VGA_TEXT_COLS) newline();
}

/* 切换 ASCII 字体。
   7 套字体合并压缩在 C:\FONTS\ASCII.ALL（一次 DEFLATE 省约 21 KiB），
   这里把它整体读入临时缓冲、解压出 7*4128 字节，再取第 idx 套的点阵。
   解压目标复用 g_zipbuf（启动期之后不再需要压缩字库数据）。 */
#define ASZ_MAGIC   0x315A5341u
#define ASZ_HDR     16
#define ASZ_ONE     (FNT_HDR + 256 * 16)
#define ASZ_SPLIT   (32 * 1024)       /* 压缩数据放在缓冲后半，解压输出到前半，
                                          两段不重叠，DEFLATE 回拷贝才安全 */

static int font_set(int idx)
{
    u8 hdr[ASZ_HDR];
    u32 magic, raw, comp, count;
    int got;
    if (idx < 0 || idx >= FONT_CNT) return 0;
    if (font_read_file("ASCII.ALL", hdr, ASZ_HDR) != ASZ_HDR) return 0;
    magic = (u32)hdr[0] | ((u32)hdr[1] << 8) | ((u32)hdr[2] << 16)
          | ((u32)hdr[3] << 24);
    raw   = (u32)hdr[4] | ((u32)hdr[5] << 8) | ((u32)hdr[6] << 16)
          | ((u32)hdr[7] << 24);
    comp  = (u32)hdr[8] | ((u32)hdr[9] << 8) | ((u32)hdr[10] << 16)
          | ((u32)hdr[11] << 24);
    count = (u32)hdr[12] | ((u32)hdr[13] << 8) | ((u32)hdr[14] << 16)
          | ((u32)hdr[15] << 24);
    if (magic != ASZ_MAGIC || raw != FONT_CNT * ASZ_ONE ||
        count != FONT_CNT || comp == 0 ||
        comp > sizeof(g_zipbuf) - ASZ_SPLIT - ASZ_HDR || raw > ASZ_SPLIT)
        return 0;
    got = font_read_file("ASCII.ALL", g_zipbuf + ASZ_SPLIT, ASZ_HDR + comp);
    if (got < (int)(ASZ_HDR + comp)) return 0;
    if (fnt_inflate(g_zipbuf + ASZ_SPLIT + ASZ_HDR, comp,
                    g_zipbuf, ASZ_SPLIT) != (int)raw) return 0;
    {
        const u8* one = g_zipbuf + (u32)idx * ASZ_ONE;
        if (font_header_ok(one, 0, 256, 1, 8) < 0) return 0;
        memcpy(g_ascii, one + FNT_HDR, 256 * 16);
    }
    strncpy(g_font_short, FONT_NAMES[idx], FONT_SHORT);
    g_font_short[FONT_SHORT] = 0;
    return 1;
}

/* 可用字体列表："SHORT|Label\n" ... 末尾 NUL，供 shell 的 FONT 命令显示 */
static int font_list(u8* dst, u32 cap)
{
    u32 used = 0;
    int i;
    for (i = 0; i < FONT_CNT; ++i) {
        const char* s = FONT_NAMES[i];
        const char* l = FONT_LABELS[i];
        while (*s && used + 1 < cap) dst[used++] = (u8)*s++;
        if (used + 1 < cap) dst[used++] = '|';
        while (*l && used + 1 < cap) dst[used++] = (u8)*l++;
        if (used + 1 < cap) dst[used++] = '\n';
    }
    if (used < cap) dst[used] = 0;
    return (int)used;
}

/* ---------------- 历史视图映射 ----------------
   g_view_back==0：显示实时 g_screen。
   g_view_back>0 ：向上翻了 N 行。逻辑屏幕是 [历史缓冲尾部 | 当前屏幕]，
   把 log 行 r 映射到来源 cell。总逻辑行数 = g_hist_lines + VGA_TEXT_ROWS，
   视口底部对齐逻辑底部，向上平移 g_view_back 行。 */
static void view_map(int idx, u16* cell, u8* wide)
{
    if (g_view_back <= 0) {
        *cell = g_screen[idx];
        *wide = g_wide[idx];
        return;
    }
    {
        int total = g_hist_lines + VGA_TEXT_ROWS;
        int vr = idx / VGA_TEXT_COLS;           /* 视口行 0..24 */
        int vc = idx % VGA_TEXT_COLS;
        /* 视口第 vr 行对应的逻辑行（视口底 = 逻辑底 - g_view_back） */
        int logical = (total - VGA_TEXT_ROWS - g_view_back) + vr;
        if (logical < 0) {
            *cell = (u16)((VGA_ATTR << 8) | ' ');
            *wide = 0;
        } else if (logical < g_hist_lines) {
            int h;
            /* 历史环形：logical=0 是最老的有效行。
               起始物理槽 = (g_hist_head - g_hist_lines + HIST_LINES) % HIST_LINES */
            h = (g_hist_head - g_hist_lines + logical) % HIST_LINES;
            if (h < 0) h += HIST_LINES;
            *cell = g_scrhist[h][vc];
            *wide = g_scrhist_wide[h][vc];
        } else {
            int sr = logical - g_hist_lines;   /* 当前屏幕行 */
            if (sr >= 0 && sr < VGA_TEXT_ROWS) {
                int si = sr * VGA_TEXT_COLS + vc;
                *cell = g_screen[si];
                *wide = g_wide[si];
            } else {
                *cell = (u16)((VGA_ATTR << 8) | ' ');
                *wide = 0;
            }
        }
    }
}

/* 滚轮滚动历史视图：dz>0 上滚看更早的行，dz<0 下滚回实时屏幕。
   返回是否真正改变了视图。 */
static int view_scroll(i8 dz)
{
    int old = g_view_back;
    int maxback = g_hist_lines;
    if (dz == 0) return 0;
    g_view_back += (dz > 0) ? 3 : -3;
    if (g_view_back < 0) g_view_back = 0;
    if (g_view_back > maxback) g_view_back = maxback;
    if (g_view_back != old) {
        g_sel_active = 0;
        mark_dirty_all();
        serial_event("wheel view", g_view_back);
    }
    return g_view_back != old;
}

/* 中键翻页：向历史方向翻一整屏；已到顶则回到实时屏幕。 */
static void view_page(void)
{
    if (g_hist_lines == 0) return;
    if (g_view_back >= g_hist_lines) {
        g_view_back = 0;                       /* 已在最老处 → 回到底部 */
    } else {
        g_view_back += VGA_TEXT_ROWS - 1;
        if (g_view_back > g_hist_lines) g_view_back = g_hist_lines;
    }
    g_sel_active = 0;
    mark_dirty_all();
    serial_event("middle page", g_view_back);
}

/* ---------------- GOP 像素层 ---------------- */
static u32 spread_mask(u32 mask, u8 v)
{
    u32 m = mask;
    int shift = 0;
    if (!m) return 0;
    while (!(m & 1)) { m >>= 1; ++shift; }
    return (u32)(((u32)(((u64)v * (u64)m) / 255u) << shift) & mask);
}

/* UEFI: 0=RGBX(内存 R,G,B,X)、1=BGRX(内存 B,G,R,X)、2=PixelBitMask */
static u32 make_color(u8 r, u8 g, u8 b)
{
    if (g_gop.format == 0)
        return (u32)r | ((u32)g << 8) | ((u32)b << 16);
    if (g_gop.format == 2)
        return spread_mask(g_gop.red_mask, r)
             | spread_mask(g_gop.green_mask, g)
             | spread_mask(g_gop.blue_mask, b);
    return (u32)b | ((u32)g << 8) | ((u32)r << 16);
}

static void px(u32 x, u32 y, u32 c)
{
    volatile u8* p;
    if (x >= g_gop.stride || x >= g_gop.width || y >= g_gop.height) return;
    p = g_fb + ((u64)y * (u64)g_gop.stride + x) * 4;
    p[0] = (u8)c;
    p[1] = (u8)(c >> 8);
    p[2] = (u8)(c >> 16);
    p[3] = (u8)(c >> 24);
}

/* 文本像素：按整数倍 g_txt_scale 放大，让 80x25 终端铺满整屏。
   鼠标/菜单用的是物理像素坐标，仍走 px()，不受缩放影响。 */
static int  g_txt_scale = 1;

/* 帧率统计：主循环每处理一条消息算一帧，PIT 100Hz 下理论上限 100 帧/秒。
   每累计 100 个 tick 结算一次，shell 用 fps 命令查询。 */
static u32  g_fps_frames;
static u32  g_fps_ticks;
static u32  g_fps_value;
static void tpx(u32 x, u32 y, u32 c)
{
    u32 sx, sy, px0 = x * (u32)g_txt_scale, py0 = y * (u32)g_txt_scale;
    for (sy = 0; sy < (u32)g_txt_scale; ++sy)
        for (sx = 0; sx < (u32)g_txt_scale; ++sx)
            px(px0 + sx, py0 + sy, c);
}

static void gop_clear_screen(void)
{
    u32 y;
    if (!g_use_gop) return;
    /* 纯黑底：不要渐变背景。整屏按 32 位字直接写帧缓冲（一次一行），
       比逐像素 px() 快几十倍——缩放/切分辨率时不再卡顿。 */
    for (y = 0; y < g_gop.height; ++y) {
        volatile u32* row = (volatile u32*)(g_fb + (u64)y * g_gop.stride * 4);
        u32 x;
        for (x = 0; x < g_gop.stride; ++x) row[x] = 0xFF000000u;
    }
}

/* 画一个 16x16 汉字：lead 字节在 idx，trail 在 idx+1，占两个 cell 宽。
   gbk 索引 = (lead-0xB0)*94 + (trail-0xA1)。 */
static void gop_draw_hanzi(int idx, int rev, u8 lead, u8 trail)
{
    int r, c, x, y;
    int gi;
    const u8* bits16;
    u32 fg, bg;
    if (!g_use_gop || !g_hanzi_loaded) return;
    r = idx / VGA_TEXT_COLS;
    c = idx % VGA_TEXT_COLS;
    if (c + 1 >= VGA_TEXT_COLS) return;
    if ((u32)(g_txt_ox + (c + 2) * FONT_W) > g_gop.width ||
        (u32)(g_txt_oy + (r + 1) * FONT_H) > g_gop.height) return;
    if (lead < 0xB0 || lead > 0xF7 || trail < 0xA1 || trail > 0xFE) return;
    gi = (lead - 0xB0) * 94 + (trail - 0xA1);
    if (gi < 0 || gi >= HANZI_CNT) return;
    fg = rev ? g_dark : g_light;
    bg = rev ? g_light : g_dark;
    bits16 = g_hanzi + (u64)gi * 32;
    for (y = 0; y < 16; ++y) {
        u8 hi = bits16[y * 2], lo = bits16[y * 2 + 1];
        for (x = 0; x < 16; ++x) {
            u8 b = (x < 8) ? hi : lo;
            tpx((u32)(g_txt_ox + c * FONT_W + x),
                (u32)(g_txt_oy + r * FONT_H + y),
                (b & (0x80u >> (x & 7))) ? fg : bg);
        }
    }
}

/* rev = 反色选区；caret = 竖线插入光标。
   光标两个闪烁相位都画：亮相位纯白，灭相位灰色，截图任意时刻可见。 */
static void gop_draw_cell(int idx, int rev, int caret)
{
    int r, c, x, y, bx;
    u16 cell, cell2;
    u8 ch, wide;
    u32 fg, bg, cc;
    const u8* glyph;
    if (!g_use_gop) return;
    view_map(idx, &cell, &wide);
    /* CJK 尾字节格由首字节格一并绘制，这里跳过 */
    if (wide == 'T') return;
    if (wide == 'L') {
        view_map(idx + 1, &cell2, &wide);
        gop_draw_hanzi(idx, rev, (u8)cell, (u8)cell2);
        if (caret) {
            cc = g_cursor_on ? g_white : g_shadow;
            r = idx / VGA_TEXT_COLS; c = idx % VGA_TEXT_COLS;
            for (y = 1; y < FONT_H - 1; ++y)
                tpx((u32)(g_txt_ox + c * FONT_W),
                    (u32)(g_txt_oy + r * FONT_H + y), cc);
        }
        return;
    }
    r = idx / VGA_TEXT_COLS;
    c = idx % VGA_TEXT_COLS;
    if ((u32)(g_txt_ox + (c + 1) * FONT_W) > g_gop.width ||
        (u32)(g_txt_oy + (r + 1) * FONT_H) > g_gop.height) return;
    ch = (u8)cell;
    fg = rev ? g_dark : g_light;
    bg = rev ? g_light : g_dark;
    /* 字体点阵来自当前加载的 ASCII .FNT；未加载时 g_ascii 全 0，
       main() 会保证开机即加载默认字体。 */
    glyph = g_ascii + (u64)ch * FONT_H;
    for (y = 0; y < FONT_H; ++y) {
        u8 bits = glyph[y];
        for (x = 0; x < FONT_W; ++x)
            tpx((u32)(g_txt_ox + c * FONT_W + x),
                (u32)(g_txt_oy + r * FONT_H + y),
                (bits & (0x80u >> x)) ? fg : bg);
    }
    if (!caret) return;
    cc = g_cursor_on ? g_white : g_shadow;
    /* 竖线落在字符格最左列（第 0 列）—— 字体此列几乎总是空白，
       于是光标正好卡在当前字符与左边字符之间的缝隙，不压任何笔画。 */
    bx = 0;
    for (y = 1; y < FONT_H - 1; ++y)
        tpx((u32)(g_txt_ox + c * FONT_W + bx),
            (u32)(g_txt_oy + r * FONT_H + y), cc);
}

static int gop_init(void)
{
    struct gop_info gi;
    u32 i;
    u8* p = (u8*)&gi;
    for (i = 0; i < sizeof(gi); ++i) p[i] = 0;
    if (sys_call1(SYS_GOPINFO, (u64)&gi) != 0) return 0;
    if (gi.format == 3 || !gi.fb_phys || !gi.fb_size ||
        gi.width < 640 || gi.height < 400 || gi.stride < gi.width) return 0;
    g_gop = gi;
    g_fb = (volatile u8*)(GOP_IO_BASE + gi.map_offset);
    /* 界面按 os_20261120_2023 版：CMD 文本从屏幕左上角 (0,0) 开始，
       整屏纯黑底，鼠标指针可自由移动到任何位置。
       整数倍放大字符，让 80x25 终端铺满屏幕（QEMU 2560x1600 -> 4 倍）。 */
    g_txt_ox = 0;
    g_txt_oy = 0;
    {
        int sx = (int)gi.width / (VGA_TEXT_COLS * FONT_W);
        int sy = (int)gi.height / (VGA_TEXT_ROWS * FONT_H);
        g_txt_scale = sx < sy ? sx : sy;
        if (g_txt_scale < 1) g_txt_scale = 1;
    }
    /* 诊断：打印实际拿到的帧缓冲参数（BIOS VBE 与 UEFI GOP 都要核对） */
    serial_puts("\r\n[gop] fb=");
    serial_dec((int)(u32)(gi.fb_phys >> 32)); serial_putc(':');
    serial_dec((int)(u32)gi.fb_phys);
    serial_puts(" size="); serial_dec((int)(u32)gi.fb_size);
    serial_puts(" wh="); serial_dec((int)gi.width); serial_putc('x');
    serial_dec((int)gi.height);
    serial_puts(" stride="); serial_dec((int)gi.stride);
    serial_puts(" fmt="); serial_dec((int)gi.format);
    serial_puts(" off="); serial_dec((int)(u32)gi.map_offset);
    serial_puts("\r\n");
    g_light  = make_color(0xD0, 0xD0, 0xD0);
    g_dark   = make_color(0x00, 0x00, 0x00);
    g_white  = make_color(0xFF, 0xFF, 0xFF);
    g_shadow = make_color(0x70, 0x70, 0x70);
    g_use_gop = 1;
    gop_clear_screen();
    return 1;
}

/* ---------------- 屏幕模型 / 渲染 ---------------- */
static void mark_dirty_row(int r)
{
    if (r < 0) r = 0;
    if (r >= VGA_TEXT_ROWS) r = VGA_TEXT_ROWS - 1;
    if (r < g_dirty_r0) g_dirty_r0 = r;
    if (r > g_dirty_r1) g_dirty_r1 = r;
    /* 该行的重绘会盖住鼠标箭头，之后必须把指针重新画上 */
    if (g_mdraw_shown && r >= g_mdraw_y / (FONT_H * g_txt_scale) - 1 &&
        r <= (g_mdraw_y + ARROW_H * g_txt_scale) / (FONT_H * g_txt_scale) + 1)
        g_mouse_dirty = 1;
}

static void mark_dirty_all(void)
{
    g_dirty_r0 = 0;
    g_dirty_r1 = VGA_TEXT_ROWS - 1;
    g_mouse_dirty = 1;
}

/* 由 shell 在 VFS 就绪后触发：加载 C:\FONTS 中的点阵字库并重绘全屏。
   不能在 console 启动时同步调用 —— 那时 VFS 还没开始处理 IPC。 */
static void font_init(void)
{
    memcpy(g_ascii, font8x16, 256 * 16);
    g_hanzi_loaded = 0;
    g_unimap_loaded = 0;
    if (font_load_hanzi()) g_hanzi_loaded = 1;
    if (font_load_unimap()) g_unimap_loaded = 1;
    if (!font_set(6)) {              /* 默认 SimSun */
        memcpy(g_ascii, font8x16, 256 * 16);
        strncpy(g_font_short, "BUILTIN", FONT_SHORT);
        g_font_short[FONT_SHORT] = 0;
    }
    mark_dirty_all();
}

/* CMD 插入光标优先：编辑输入行时光标跟着插入点走，而不是输出位置。 */
static int cursor_index(void)
{
    int r, c;
    if (g_edit_active) {
        int idx = g_edit_base + g_caret;
        return clamp_int(idx, 0, VGA_CELLS - 1);
    }
    r = g_row < 0 ? 0 : (g_row >= VGA_TEXT_ROWS ? VGA_TEXT_ROWS - 1 : g_row);
    c = g_col < 0 ? 0 : (g_col >= VGA_TEXT_COLS ? VGA_TEXT_COLS - 1 : g_col);
    return r * VGA_TEXT_COLS + c;
}

static int selected(int idx)
{
    int a, b;
    if (!g_sel_active) return 0;
    a = g_sel_anchor < g_sel_caret ? g_sel_anchor : g_sel_caret;
    b = g_sel_anchor < g_sel_caret ? g_sel_caret : g_sel_anchor;
    return idx >= a && idx <= b;
}

static void redraw_cell(int idx)
{
    u16 cell;
    u8 wide;
    int is_cur, rev;
    u8 ch;
    u8 attr;
    view_map(idx, &cell, &wide);
    /* 历史视图下不显示光标与选区：它们属于实时输入行 */
    is_cur = (g_view_back <= 0 && idx == cursor_index());
    rev = (g_view_back <= 0 && selected(idx));
    ch = (u8)cell;
    attr = rev ? (u8)ATTR_REV : (u8)VGA_ATTR;
    /* 文本模式下 CJK 用两个 '▒' 近似；图形模式由 gop_draw_cell 画 16x16 */
    if (wide == 'L' || wide == 'T') {
        g_vga[idx] = (u16)(((u16)VGA_ATTR << 8) | 0xB2);
        gop_draw_cell(idx, rev, is_cur && wide == 'L');
        return;
    }
    /* 竖线光标：文本模式用 CP437 的 '│'(0xB3)，亮/灭相位分别用
       亮白和浅灰，仍是竖线而不是反色方块。 */
    if (is_cur) {
        ch = 0xB3;
        attr = g_cursor_on ? (u8)ATTR_CARET : (u8)VGA_ATTR;
    }
    g_vga[idx] = (u16)(((u16)attr << 8) | (u8)(ch ? ch : ' '));
    gop_draw_cell(idx, rev, is_cur);
}

static void flush_dirty(void)
{
    int r, c;
    if (g_dirty_r1 < g_dirty_r0) return;
    for (r = g_dirty_r0; r <= g_dirty_r1; ++r)
        for (c = 0; c < VGA_TEXT_COLS; ++c)
            redraw_cell(r * VGA_TEXT_COLS + c);
    g_dirty_r0 = VGA_TEXT_ROWS;
    g_dirty_r1 = -1;
}

/* 硬件文本光标：BIOS 链可见；GOP 链额外有软件反色方块 */
static void update_cursor(void)
{
    u16 pos = (u16)cursor_index();
    sys_call2(SYS_PORT_OUT, 0x3D4, 14);
    sys_call2(SYS_PORT_OUT, 0x3D5, (u64)((pos >> 8) & 0xFF));
    sys_call2(SYS_PORT_OUT, 0x3D4, 15);
    sys_call2(SYS_PORT_OUT, 0x3D5, (u64)(pos & 0xFF));
}

static void scroll_up(void)
{
    int i;
    /* 顶行被挤掉前存进历史环形缓冲，供滚轮/中键翻页查看 */
    for (i = 0; i < VGA_TEXT_COLS; ++i) {
        g_scrhist[g_hist_head][i] = g_screen[i];
        g_scrhist_wide[g_hist_head][i] = g_wide[i];
    }
    g_hist_head = (g_hist_head + 1) % HIST_LINES;
    if (g_hist_lines < HIST_LINES) ++g_hist_lines;
    /* 若正在看历史，回滚后视口跟随：保持 g_view_back 不变即可让
       历史逐渐“长出来”，用户也能继续往下滚回实时屏幕。 */
    for (i = 0; i < VGA_CELLS - VGA_TEXT_COLS; ++i) {
        g_screen[i] = g_screen[i + VGA_TEXT_COLS];
        g_wide[i]   = g_wide[i + VGA_TEXT_COLS];
    }
    for (i = VGA_CELLS - VGA_TEXT_COLS; i < VGA_CELLS; ++i) {
        g_screen[i] = (u16)((VGA_ATTR << 8) | ' ');
        g_wide[i]   = 0;
    }
    g_line_start -= VGA_TEXT_COLS;
    if (g_line_start < 0) g_line_start = 0;
    if (g_edit_active) {
        g_edit_base -= VGA_TEXT_COLS;
        if (g_edit_base < 0) g_edit_base = 0;
    }
    g_sel_active = 0;
    /* GOP 下用帧缓冲 blit 把整屏内容上移一行字符高，只重绘最底行：
       整屏重绘 4M+ 像素太慢，help 这类长输出会卡十几秒。 */
    if (g_use_gop) {
        u64 rh = (u64)FONT_H * (u64)g_txt_scale;       /* 物理行高 */
        u64 sh = g_gop.height - rh;
        volatile u64* dst = (volatile u64*)(void*)g_fb;
        volatile u64* src = (volatile u64*)(void*)(g_fb + rh * g_gop.stride * 4);
        u64 n = sh * g_gop.stride * 4 / 8;             /* 64 位字数 */
        u64 i;
        for (i = 0; i < n; ++i) dst[i] = src[i];
        g_dirty_r0 = VGA_TEXT_ROWS - 1;                /* 只重绘最底行 */
        g_dirty_r1 = VGA_TEXT_ROWS - 1;
        g_mouse_dirty = 1;
        return;
    }
    mark_dirty_all();
}

static void newline(void)
{
    mark_dirty_row(g_row);
    g_col = 0;
    ++g_row;
    if (g_row >= VGA_TEXT_ROWS) { scroll_up(); g_row = VGA_TEXT_ROWS - 1; }
    g_line_start = g_row * VGA_TEXT_COLS;
    mark_dirty_row(g_row);
}

/* UTF-8 解码：把多字节序列累积成码点，成功后查 Unicode -> GB2312 表。
   非法序列/无字形一律显示 U+FFFD 风格的 '?'，绝不破坏屏幕状态机。 */
static void utf8_byte(u8 b)
{
    if (g_u8_need) {
        if ((b & 0xC0u) != 0x80u) {         /* 不是续字节：重置 */
            g_u8_need = 0;
            g_u8_cp = 0;
        } else {
            g_u8_cp = (g_u8_cp << 6) | (u32)(b & 0x3Fu);
            if (--g_u8_need == 0) {
                int gi;
                if (g_u8_cp < g_u8_min || (g_u8_cp >= 0xD800u && g_u8_cp <= 0xDFFFu)) {
                    put_char('?');
                } else {
                    gi = uni_lookup(g_u8_cp);
                    if (gi >= 0) put_wide_by_index(gi);
                    else         put_char('?');
                }
                g_u8_cp = 0;
                return;
            }
            return;
        }
    }
    if (b < 0x80u) { put_char((char)b); return; }
    if ((b & 0xE0u) == 0xC0u) {          /* 2 字节 */
        g_u8_cp = b & 0x1Fu;  g_u8_need = 1; g_u8_min = 0x80u;   return;
    }
    if ((b & 0xF0u) == 0xE0u) {          /* 3 字节（汉字） */
        g_u8_cp = b & 0x0Fu;  g_u8_need = 2; g_u8_min = 0x800u;  return;
    }
    if ((b & 0xF8u) == 0xF0u) {          /* 4 字节 */
        g_u8_cp = b & 0x07u;  g_u8_need = 3; g_u8_min = 0x10000u; return;
    }
    put_char('?');                        /* 孤立续字节 / 非法前缀 */
}


/* ============================================================
 * ANSI 转义序列（ESC [ ... 终符）
 *   texte / st++ 这类全屏程序靠它定位光标、清屏、清行。
 *   只实现最常用的一小部分，其它序列安全忽略。
 * ============================================================ */
static int g_ansi_state;        /* 0=普通 1=收到 ESC 2=收到 '[' 3=参数中 */
static int g_ansi_p[4];
static int g_ansi_np;
static int g_ansi_priv;

static void con_goto(int r, int c)
{
    if (r < 0) r = 0;
    if (r > VGA_TEXT_ROWS - 1) r = VGA_TEXT_ROWS - 1;
    if (c < 0) c = 0;
    if (c > VGA_TEXT_COLS - 1) c = VGA_TEXT_COLS - 1;
    g_row = r;
    g_col = c;
    g_line_start = r * VGA_TEXT_COLS;
    mark_dirty_row(r);
    update_cursor();
}

static void con_erase_line(int mode)
{
    int i, s, e;
    if (mode == 2) { s = g_row * VGA_TEXT_COLS; e = s + VGA_TEXT_COLS; }
    else if (mode == 1) { s = g_row * VGA_TEXT_COLS; e = s + g_col + 1; }
    else { s = g_row * VGA_TEXT_COLS + g_col; e = g_row * VGA_TEXT_COLS + VGA_TEXT_COLS; }
    for (i = s; i < e && i < VGA_CELLS; ++i) {
        g_screen[i] = (u16)((VGA_ATTR << 8) | ' ');
        g_wide[i] = 0;
    }
    mark_dirty_row(g_row);
}

static void con_erase_screen(int mode)
{
    int i;
    if (mode == 2 || mode == 3) {
        for (i = 0; i < VGA_CELLS; ++i) {
            g_screen[i] = (u16)((VGA_ATTR << 8) | ' ');
            g_wide[i] = 0;
        }
        g_hist_lines = 0;
        g_hist_head = 0;
        g_view_back = 0;
        g_edit_active = 0;
        g_row = 0; g_col = 0; g_line_start = 0;
        if (g_use_gop) gop_clear_screen();
        mark_dirty_all();
        update_cursor();
    } else {
        int s = g_row * VGA_TEXT_COLS + g_col;
        for (i = s; i < VGA_CELLS; ++i) {
            g_screen[i] = (u16)((VGA_ATTR << 8) | ' ');
            g_wide[i] = 0;
        }
        mark_dirty_all();
    }
}

static void ansi_exec(u8 c)
{
    int a = g_ansi_p[0];
    int b = g_ansi_p[1];
    switch (c) {
    case 'H': case 'f': con_goto((a ? a : 1) - 1, (b ? b : 1) - 1); break;
    case 'A': con_goto(g_row - (a ? a : 1), g_col); break;
    case 'B': con_goto(g_row + (a ? a : 1), g_col); break;
    case 'C': con_goto(g_row, g_col + (a ? a : 1)); break;
    case 'D': con_goto(g_row, g_col - (a ? a : 1)); break;
    case 'J': con_erase_screen(a); break;
    case 'K': con_erase_line(a); break;
    case 'm': break;                 /* 颜色：当前只有单色属性 */
    case 'h': case 'l': break;       /* ?25h/?25l 光标显隐 */
    default: break;
    }
}

static void ansi_feed(u8 c)
{
    if (g_ansi_state == 1) {
        if (c == '[') { g_ansi_state = 2; return; }
        g_ansi_state = 0;
        return;
    }
    if (c == '?') { g_ansi_priv = 1; g_ansi_state = 3; return; }
    if (c >= '0' && c <= '9') {
        if (g_ansi_np < 4)
            g_ansi_p[g_ansi_np] = g_ansi_p[g_ansi_np] * 10 + (int)(c - '0');
        g_ansi_state = 3;
        return;
    }
    if (c == ';') {
        if (g_ansi_np < 3) ++g_ansi_np;
        g_ansi_p[g_ansi_np] = 0;
        g_ansi_state = 3;
        return;
    }
    ansi_exec(c);
    g_ansi_state = 0;
    g_ansi_priv = 0;
}

static void text_byte(char c)
{
    u8 uc = (u8)c;
    if (g_ansi_state) { ansi_feed(uc); return; }
    if (uc == 0x1B) {                /* ESC：开始一个转义序列 */
        g_ansi_state = 1;
        g_ansi_np = 0;
        g_ansi_priv = 0;
        g_ansi_p[0] = g_ansi_p[1] = g_ansi_p[2] = g_ansi_p[3] = 0;
        return;
    }
    if (g_codepage == CODEPAGE_UTF8) { utf8_byte(uc); return; }
    /* GBK 兼容模式（CHCP 936）：首字节 0x81..0xFE 后跟一个字节，占 2 cell */
    if (g_gbk_lead) {
        u8 lead = g_gbk_lead;
        u8 trail = uc;
        int idx;
        g_gbk_lead = 0;
        if (g_col + 2 > VGA_TEXT_COLS) { newline(); }
        idx = g_row * VGA_TEXT_COLS + g_col;
        g_screen[idx]     = (u16)((VGA_ATTR << 8) | lead);
        g_screen[idx + 1] = (u16)((VGA_ATTR << 8) | trail);
        g_wide[idx]   = 'L';
        g_wide[idx + 1] = 'T';
        g_col += 2;
        mark_dirty_row(g_row);
        if (g_col >= VGA_TEXT_COLS) newline();
        return;
    }
    if (uc >= 0x81) { g_gbk_lead = uc; return; }
    put_char(c);
}

static void put_char(char c)
{
    u8 uc = (u8)c;
    if (uc == '\r') { mark_dirty_row(g_row); g_col = 0; return; }
    if (uc == '\n') {
        serial_putc('\r'); serial_putc('\n');
        newline();
        return;
    }
    if (uc == '\b') {
        if (g_col > 0) {
            int idx;
            --g_col;
            idx = g_row * VGA_TEXT_COLS + g_col;
            g_screen[idx] = (u16)((VGA_ATTR << 8) | ' ');
            g_wide[idx] = 0;
        }
        mark_dirty_row(g_row);
        return;
    }
    if (uc == '\t') {
        int n = 8 - (g_col % 8);
        while (n--) put_char(' ');
        return;
    }
    serial_putc(c);
    {
        int idx = g_row * VGA_TEXT_COLS + g_col;
        g_screen[idx] = (u16)((VGA_ATTR << 8) | uc);
        g_wide[idx] = 0;
    }
    ++g_col;
    mark_dirty_row(g_row);
    if (g_col >= VGA_TEXT_COLS) newline();
}

static void console_clear(void)
{
    int i;
    for (i = 0; i < VGA_CELLS; ++i) {
        g_screen[i] = (u16)((VGA_ATTR << 8) | ' ');
        g_wide[i] = 0;
    }
    g_gbk_lead = 0;
    g_row = 0; g_col = 0; g_line_start = 0;
    g_edit_active = 0;
    g_sel_active = 0;
    /* CLS 清屏＝同时丢弃历史回滚，回到实时视图 */
    g_hist_lines = 0;
    g_hist_head = 0;
    g_view_back = 0;
    gop_clear_screen();
    mark_dirty_all();
    update_cursor();
}

static i64 console_write(const u8* data, u32 len)
{
    u32 i;
    if (len > IPC_DATA_MAX) len = IPC_DATA_MAX;
    /* 有新输出就自动回到实时屏幕（Windows CMD 滚动缓冲区行为） */
    if (g_view_back > 0) { g_view_back = 0; mark_dirty_all(); }
    for (i = 0; i < len; ++i) text_byte((char)data[i]);
    update_cursor();
    return (i64)len;
}

/* ---------------- CMD 行编辑器 ---------------- */
static int edit_capacity(void)
{
    int cap = VGA_TEXT_COLS - (g_edit_base % VGA_TEXT_COLS) - 1;
    if (cap > EDIT_MAX - 1) cap = EDIT_MAX - 1;
    if (cap < 0) cap = 0;
    return cap;
}

/* ---- 输入法核心 ---- */
static void edit_insert(char c);   /* 定义在下方编辑区 */

/* 根据当前拼音缓冲查候选字（精确匹配优先，再试前缀） */
static void ime_lookup(void)
{
    int i, j;
    g_ime_candn = 0;
    for (i = 0; i < IME_TBL_N && g_ime_candn < 9; ++i) {
        const char* py = IME_TABLE[i].py;
        if (strcmp(py, g_ime_py) == 0) {          /* 精确匹配：全部候选 */
            for (j = 0; j < IME_TABLE[i].n && g_ime_candn < 9; ++j)
                g_ime_cands[g_ime_candn++] = IME_TABLE[i].cps[j];
            return;
        }
    }
    /* 前缀匹配：拼音还没打完，先给出以它为前缀的音节首字 */
    for (i = 0; i < IME_TBL_N && g_ime_candn < 9; ++i) {
        if (strncmp(IME_TABLE[i].py, g_ime_py, (u32)g_ime_pylen) == 0) {
            g_ime_cands[g_ime_candn++] = IME_TABLE[i].cps[0];
        }
    }
}

/* 在屏幕最后一行画候选条：「拼音 1:字 2:字 ...」 */
/* 恢复候选条覆盖的那一行（取消/选字后把原内容还回去） */
static void ime_restore_row(void)
{
    int i;
    if (g_ime_row < 0) return;
    for (i = 0; i < VGA_TEXT_COLS; ++i) {
        g_screen[g_ime_row * VGA_TEXT_COLS + i] = g_ime_row_save[i];
        g_wide[g_ime_row * VGA_TEXT_COLS + i] = g_ime_row_wide[i];
    }
    mark_dirty_row(g_ime_row);
    g_ime_row = -1;
}

static void ime_render(void)
{
    int i, r, c = 0;
    const char* p;
    if (!g_use_gop) return;
    /* 候选条画在输入行的下一行（跟手）；输入行已在最底行就贴底。
       不再画在屏幕最底行——离输入行太远，用户根本看不见。 */
    r = g_edit_base / VGA_TEXT_COLS + 1;
    if (r >= VGA_TEXT_ROWS) r = VGA_TEXT_ROWS - 1;
    if (g_ime_row != r) {
        ime_restore_row();
        g_ime_row = r;
        for (i = 0; i < VGA_TEXT_COLS; ++i) {
            g_ime_row_save[i] = g_screen[r * VGA_TEXT_COLS + i];
            g_ime_row_wide[i] = g_wide[r * VGA_TEXT_COLS + i];
        }
    }
    /* 整行清空 */
    for (i = 0; i < VGA_TEXT_COLS; ++i) {
        g_screen[r * VGA_TEXT_COLS + i] = (u16)((VGA_ATTR << 8) | ' ');
        g_wide[r * VGA_TEXT_COLS + i] = 0;
    }
    /* 拼音串 */
    p = g_ime_py;
    while (*p && c < VGA_TEXT_COLS - 2)
        g_screen[r * VGA_TEXT_COLS + c++] = (u16)((VGA_ATTR << 8) | (u8)*p++);
    if (c < VGA_TEXT_COLS - 2)
        g_screen[r * VGA_TEXT_COLS + c++] = (u16)((VGA_ATTR << 8) | ' ');
    /* 每个候选：'1' + 汉字点阵(2 cell) + 空格 */
    for (i = 0; i < g_ime_candn && c + 4 < VGA_TEXT_COLS; ++i) {
        int gi;
        g_screen[r * VGA_TEXT_COLS + c++] = (u16)((VGA_ATTR << 8) | (u8)('1' + i));
        gi = uni_lookup(g_ime_cands[i]);
        if (gi >= 0) {
            u8 lead = (u8)(0xB0u + (u32)gi / 94u);
            u8 trail = (u8)(0xA1u + (u32)gi % 94u);
            int idx = r * VGA_TEXT_COLS + c;
            g_screen[idx]     = (u16)((VGA_ATTR << 8) | lead);
            g_screen[idx + 1] = (u16)((VGA_ATTR << 8) | trail);
            g_wide[idx] = 'L'; g_wide[idx + 1] = 'T';
            c += 2;
        } else {
            g_screen[r * VGA_TEXT_COLS + c++] = (u16)((VGA_ATTR << 8) | '?');
        }
        g_screen[r * VGA_TEXT_COLS + c++] = (u16)((VGA_ATTR << 8) | ' ');
    }
    mark_dirty_row(r);
}

/* 清空拼音输入状态并恢复候选条那一行 */
static void ime_cancel(void)
{
    g_ime_py[0] = 0; g_ime_pylen = 0; g_ime_candn = 0;
    if (!g_use_gop) return;
    ime_restore_row();
}

/* 选第 sel 个候选字上屏（UTF-8 三字节送进编辑缓冲） */
static void ime_select(int sel)
{
    u32 cp;
    u8 utf[4];
    int n;
    if (sel < 0 || sel >= g_ime_candn) return;
    cp = g_ime_cands[sel];
    n = 0;
    if (cp < 0x80)  { utf[n++] = (u8)cp; }
    else if (cp < 0x800) { utf[n++] = (u8)(0xC0 | (cp >> 6));
                           utf[n++] = (u8)(0x80 | (cp & 0x3F)); }
    else { utf[n++] = (u8)(0xE0 | (cp >> 12));
           utf[n++] = (u8)(0x80 | ((cp >> 6) & 0x3F));
           utf[n++] = (u8)(0x80 | (cp & 0x3F)); }
    ime_cancel();
    {
        int i;
        for (i = 0; i < n; ++i) edit_insert((char)utf[i]);
    }
}

/* 中文状态下处理一个字母键：进拼音缓冲 */
static void ime_letter(char ch)
{
    if (g_ime_pylen >= (int)sizeof(g_ime_py) - 1) return;
    g_ime_py[g_ime_pylen++] = ch;
    g_ime_py[g_ime_pylen] = 0;
    ime_lookup();
    ime_render();
}

/* Shift 单按切换中英文 */
static void ime_toggle(void)
{
    g_ime_on = !g_ime_on;
    ime_cancel();
    serial_event("ime", g_ime_on);
}

static void edit_render(void)
{
    int i = 0, c = 0, cap = edit_capacity();
    /* 先清空整行残存的 CJK 标记 */
    int k;
    for (k = 0; k < cap; ++k) {
        int idx = g_edit_base + k;
        g_screen[idx] = (u16)((VGA_ATTR << 8) | ' ');
        g_wide[idx] = 0;
    }
    /* 按 UTF-8 解码输入行：ASCII 1 cell，汉字 2 cell */
    while (i < g_edit_len && c < cap) {
        u8 b = (u8)g_edit[i];
        int idx = g_edit_base + c;
        if (b < 0x80) {
            g_screen[idx] = (u16)((VGA_ATTR << 8) | b);
            g_wide[idx] = 0;
            ++i; ++c;
        } else {
            u32 cp = 0;
            int need = 0, j, gi;
            if ((b & 0xE0) == 0xC0) { cp = b & 0x1F; need = 1; }
            else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; need = 2; }
            else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; need = 3; }
            else { ++i; ++c; continue; }
            for (j = 1; j <= need && i + j < g_edit_len; ++j)
                cp = (cp << 6) | ((u8)g_edit[i + j] & 0x3F);
            gi = uni_lookup(cp);
            if (gi >= 0 && c + 1 < cap) {
                u8 lead = (u8)(0xB0u + (u32)gi / 94u);
                u8 trail = (u8)(0xA1u + (u32)gi % 94u);
                g_screen[idx]     = (u16)((VGA_ATTR << 8) | lead);
                g_screen[idx + 1] = (u16)((VGA_ATTR << 8) | trail);
                g_wide[idx] = 'L'; g_wide[idx + 1] = 'T';
                c += 2;
            } else {
                g_screen[idx] = (u16)((VGA_ATTR << 8) | '?');
                g_wide[idx] = 0; ++c;
            }
            i += need + 1;
        }
    }
    mark_dirty_row(g_edit_base / VGA_TEXT_COLS);
    update_cursor();
}

static void edit_begin(void)
{
    int idx;
    if (g_edit_active) return;
    /* 行尾空间不够就先换行，保证输入行不会跨行 */
    if (VGA_TEXT_COLS - g_col < 16) newline();
    idx = g_row * VGA_TEXT_COLS + g_col;
    g_edit_active = 1;
    g_edit_base = clamp_int(idx, 0, VGA_CELLS - 1);
    g_edit_len = 0;
    g_caret = 0;
    g_hist_pos = g_hist_count;
    g_sel_active = 0;
    edit_render();
    serial_edit_base(g_edit_base);
}

static void hist_push(void)
{
    int i, n;
    if (g_edit_len == 0) return;
    if (g_hist_count > 0 &&
        strcmp(g_hist[g_hist_count - 1], g_edit) == 0) {
        g_hist_pos = g_hist_count;
        return;                       /* 不记录连续重复命令 */
    }
    if (g_hist_count == HIST_MAX) {
        for (i = 1; i < HIST_MAX; ++i)
            memcpy(g_hist[i - 1], g_hist[i], EDIT_MAX);
        g_hist_count = HIST_MAX - 1;
    }
    n = g_edit_len;
    for (i = 0; i < n; ++i) g_hist[g_hist_count][i] = g_edit[i];
    g_hist[g_hist_count][n] = 0;
    ++g_hist_count;
    g_hist_pos = g_hist_count;
}

static void edit_submit(void)
{
    int i;
    if (!g_edit_active) { kb_put('\n'); return; }
    g_edit[g_edit_len] = 0;
    /* 串口镜像是按键流，插入编辑后的最终行单独报一次，
       便于直接核验插入光标落在哪个字符上。 */
    serial_puts("\r\n[cmdline] ");
    for (i = 0; i < g_edit_len; ++i) serial_putc(g_edit[i]);
    serial_puts("\r\n");
    hist_push();
    for (i = 0; i < g_edit_len; ++i) kb_put((u8)g_edit[i]);
    kb_put('\n');
    g_edit_active = 0;
    g_sel_active = 0;
    mark_dirty_row(g_edit_base / VGA_TEXT_COLS);
    /* 换行由 shell 输出的 '\n' 走 put_char 完成，串口也由它负责 */
}

static void edit_insert(char c)
{
    int i, cap;
    /* 允许 >=0x80 的 UTF-8 字节（输入法上屏的汉字是多字节序列）。
       char 有符号：0xE4 等是负数，必须先转 u8 再比较。 */
    if ((u8)c < ' ' && c != '\t') return;
    if ((u8)c == 0x7F) return;
    if (!g_edit_active) edit_begin();
    cap = edit_capacity();
    if (g_overwrite && g_caret < g_edit_len) {
        g_edit[g_caret] = c;
        ++g_caret;
    } else {
        if (g_edit_len >= cap) return;
        for (i = g_edit_len; i > g_caret; --i) g_edit[i] = g_edit[i - 1];
        ++g_edit_len;
        g_edit[g_caret++] = c;
    }
    serial_putc(c);
    edit_render();
}

static void edit_backspace(void)
{
    int i, del = 1;
    if (!g_edit_active || g_caret == 0) return;
    /* UTF-8 感知：一次退格删掉整个多字节字符。从光标前最后一个字节
       往前数：连续字节 (10xxxxxx) 计入并继续，遇到首字节 (11xxxxxx)
       计入后停止。只删 1 字节会留下半个字符，屏幕上显示问号乱码。 */
    if (((u8)g_edit[g_caret - 1] & 0x80) != 0) {
        while (del < g_caret) {
            u8 b = (u8)g_edit[g_caret - 1 - del];
            ++del;
            if ((b & 0xC0) != 0x80) break;   /* 首字节/ASCII：计完即停 */
        }
    }
    g_caret -= del;
    for (i = g_caret; i + del < g_edit_len; ++i) g_edit[i] = g_edit[i + del];
    g_edit_len -= del;
    serial_puts("\b \b");
    edit_render();
}

static void edit_delete(void)
{
    int i, del = 1;
    if (!g_edit_active || g_caret >= g_edit_len) return;
    /* UTF-8 感知：删光标后的整个字符（首字节 + 后续连续字节） */
    if ((u8)g_edit[g_caret] >= 0x80) {
        while (g_caret + del < g_edit_len) {
            u8 n = (u8)g_edit[g_caret + del];
            if ((n & 0xC0) != 0x80) break;
            ++del;
        }
    }
    for (i = g_caret; i + del < g_edit_len; ++i) g_edit[i] = g_edit[i + del];
    g_edit_len -= del;
    edit_render();
}

/* 输入行字符格列号 -> 编辑缓冲字节偏移（UTF-8 感知：汉字占 2 cell/3 字节） */
static int edit_cell_to_byte(int cell)
{
    int target = cell - g_edit_base;
    int i = 0, c = 0;
    if (target <= 0) return 0;
    while (i < g_edit_len && c < target) {
        u8 b = (u8)g_edit[i];
        if (b < 0x80) { ++i; ++c; }
        else {
            int need = ((b & 0xE0) == 0xC0) ? 1 :
                       ((b & 0xF0) == 0xE0) ? 2 :
                       ((b & 0xF8) == 0xF0) ? 3 : 0;
            int adv = (need > 0 && i + need < g_edit_len) ? need + 1 : 1;
            i += adv;
            c += (adv > 1) ? 2 : 1;
        }
    }
    return i;
}

static void edit_set_caret(int pos)
{
    if (!g_edit_active) return;
    g_caret = clamp_int(pos, 0, g_edit_len);
    edit_render();
}

static void edit_move(int d)
{
    edit_set_caret(g_caret + d);
}

/* Ctrl+Left / Ctrl+Right：按词移动插入点 */
static void edit_word(int dir)
{
    int p;
    if (!g_edit_active) return;
    p = g_caret;
    if (dir < 0) {
        while (p > 0 && g_edit[p - 1] == ' ') --p;
        while (p > 0 && g_edit[p - 1] != ' ') --p;
    } else {
        while (p < g_edit_len && g_edit[p] != ' ') ++p;
        while (p < g_edit_len && g_edit[p] == ' ') ++p;
    }
    edit_set_caret(p);
}

static void edit_history(int dir)
{
    int p, i, n, cap;
    if (!g_edit_active || g_hist_count == 0) return;
    p = clamp_int(g_hist_pos + dir, 0, g_hist_count);
    g_hist_pos = p;
    if (p == g_hist_count) {
        g_edit_len = 0;
    } else {
        n = (int)strlen(g_hist[p]);
        cap = edit_capacity();
        if (n > cap) n = cap;
        for (i = 0; i < n; ++i) g_edit[i] = g_hist[p][i];
        g_edit_len = n;
    }
    g_caret = g_edit_len;
    edit_render();
}

/* ---------------- 剪贴板 ---------------- */
static void clip_set(const u8* s, u32 n)
{
    u32 i;
    if (n > CLIP_MAX) n = CLIP_MAX;
    for (i = 0; i < n; ++i) g_clip[i] = s[i];
    g_clip_len = n;
}

/* 把屏幕 [a,b) 的文本按行复制进剪贴板，去掉行尾空格 */
static void clip_from_screen(int a, int b)
{
    u8 tmp[CLIP_MAX];
    u32 n = 0;
    int first_row, last_row, r, t;
    if (a > b) { t = a; a = b; b = t; }   /* 允许从下往上框选 */
    if (a < 0) a = 0;
    if (b > VGA_CELLS) b = VGA_CELLS;
    if (b <= a) { clip_set((const u8*)"", 0); serial_note("copied", 0); return; }
    first_row = a / VGA_TEXT_COLS;
    last_row  = (b - 1) / VGA_TEXT_COLS;
    for (r = first_row; r <= last_row; ++r) {
        int c0 = (r == first_row) ? a % VGA_TEXT_COLS : 0;
        int c1 = (r == last_row) ? b % VGA_TEXT_COLS : VGA_TEXT_COLS;
        int last = c1, c;
        if (r == last_row && b % VGA_TEXT_COLS == 0) last = VGA_TEXT_COLS;
        while (last > c0 && (u8)g_screen[r * VGA_TEXT_COLS + last - 1] == ' ')
            --last;
        for (c = c0; c < last && n + 1 < CLIP_MAX; ++c)
            tmp[n++] = (u8)g_screen[r * VGA_TEXT_COLS + c];
        if (n + 2 < CLIP_MAX) { tmp[n++] = '\r'; tmp[n++] = '\n'; }
        if (r == last_row) break;
    }
    if (n >= 2) n -= 2;                 /* 去掉末尾换行 */
    clip_set(tmp, n);
    serial_note("copied", g_clip_len);
}

static void clip_current_line(void)
{
    if (g_edit_active) {
        clip_set((const u8*)g_edit, (u32)g_edit_len);
        serial_note("copied", g_clip_len);
        return;
    }
    {
        int end = g_row * VGA_TEXT_COLS + g_col;
        int start = g_line_start;
        int i;
        if (start < 0 || start >= VGA_CELLS) start = 0;
        if (end > VGA_CELLS) end = VGA_CELLS;
        /* 跳过 "C:\> " / "D:\DATA> " 这类提示符：取最后一个 '>' 之后 */
        for (i = start; i < end; ++i)
            if ((u8)g_screen[i] == '>') start = i + 1;
        while (start < end && (u8)g_screen[start] == ' ') ++start;
        clip_from_screen(start, end);
    }
}

static void clip_all_screen(void)
{
    int last = VGA_CELLS;
    int r, c;
    while (last > 0) {
        int any = 0;
        r = (last - 1) / VGA_TEXT_COLS;
        for (c = 0; c < VGA_TEXT_COLS; ++c)
            if ((u8)g_screen[r * VGA_TEXT_COLS + c] != ' ') { any = 1; break; }
        if (any) break;
        last -= VGA_TEXT_COLS;
    }
    clip_from_screen(0, last);
}

static void clip_copy(void)
{
    if (g_sel_active) {
        int a = g_sel_anchor, b = g_sel_caret, t;
        if (a > b) { t = a; a = b; b = t; }
        clip_from_screen(a, b + 1);
    } else {
        clip_current_line();
    }
}

/* 剪切 = 复制选区/当前行，随后从屏幕与输入缓冲中删掉它。
   屏幕输出区是历史文本，不能真删；只在输入行内做删除，
   对输出区的选区则退化为复制（Windows CMD 行为）。 */
static void clip_cut(void)
{
    clip_copy();
    if (g_sel_active && g_edit_active) {
        int a = g_sel_anchor, b = g_sel_caret, t, i;
        if (a > b) { t = a; a = b; b = t; }
        /* 只处理完整落在输入行内的选区 */
        if (a >= g_edit_base && b < g_edit_base + g_edit_len) {
            int from = a - g_edit_base;
            int count = b - a + 1;
            for (i = from; i + count <= g_edit_len; ++i)
                g_edit[i] = g_edit[i + count];
            g_edit_len -= count;
            g_caret = from;
            if (g_caret > g_edit_len) g_caret = g_edit_len;
            g_sel_active = 0;
            edit_render();
            serial_note("cut", (u32)count);
            return;
        }
    }
    /* 无输入行选区：若正在编辑且未选中，清空整行输入（相当于剪切整行） */
    if (g_edit_active && !g_sel_active && g_edit_len > 0) {
        serial_note("cut", (u32)g_edit_len);
        g_edit_len = 0;
        g_caret = 0;
        edit_render();
    }
}

static void clip_paste(void)
{
    u32 i, n = 0;
    for (i = 0; i < g_clip_len && n < 512; ++i) {
        u8 c = g_clip[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c >= ' ' && c < 0x7F) {
            if (g_edit_active) edit_insert((char)c);
            else               kb_put(c);
            ++n;
        }
    }
    serial_note("pasted", n);
}

static void sel_move(int dr, int dc)
{
    if (!g_sel_active) {
        g_sel_active = 1;
        g_sel_row = g_row;
        g_sel_col = g_col;
        if (g_sel_col >= VGA_TEXT_COLS) g_sel_col = VGA_TEXT_COLS - 1;
        g_sel_anchor = g_sel_row * VGA_TEXT_COLS + g_sel_col;
    }
    g_sel_row += dr;
    g_sel_col += dc;
    if (g_sel_row < 0) g_sel_row = 0;
    if (g_sel_row >= VGA_TEXT_ROWS) g_sel_row = VGA_TEXT_ROWS - 1;
    if (g_sel_col < 0) g_sel_col = 0;
    if (g_sel_col >= VGA_TEXT_COLS) g_sel_col = VGA_TEXT_COLS - 1;
    g_sel_caret = g_sel_row * VGA_TEXT_COLS + g_sel_col;
    mark_dirty_all();
}

/* ---------------- 鼠标指针绘制 ---------------- */
/* 鼠标像素：箭头每个逻辑像素按字符缩放倍率画成方块，
   让指针尺寸跟随字符大小（英文格 8x16 的倍数）。 */
static void mpxx(u32 x, u32 y, u32 c)
{
    u32 sx, sy;
    for (sy = 0; sy < (u32)g_txt_scale; ++sy)
        for (sx = 0; sx < (u32)g_txt_scale; ++sx)
            px(x + sx, y + sy, c);
}

static u32 arrow_pixel(int x, int y)
{
    u8 b = aero_arrow_pixels[y * (ARROW_W / 4) + (x / 4)];
    return (u32)((b >> (6 - 2 * (x % 4))) & 3);
}

/* 0=透明, 1=箭头本体, 2=描边。
   描边 = 本体 8 邻域里原本透明的点，画成纯黑。这样白色箭头落在
   框选反色后的浅灰底 (g_light) 上仍有一圈黑色轮廓，不会「消失」。 */
static int arrow_plane(int x, int y)
{
    int dx, dy, xx, yy;
    if (x >= 0 && x < ARROW_W && y >= 0 && y < ARROW_H &&
        arrow_pixel(x, y) != AERO_TRANS)
        return 1;
    for (dy = -1; dy <= 1; ++dy)
        for (dx = -1; dx <= 1; ++dx) {
            xx = x + dx; yy = y + dy;
            if (xx >= 0 && xx < ARROW_W && yy >= 0 && yy < ARROW_H &&
                arrow_pixel(xx, yy) != AERO_TRANS)
                return 2;
        }
    return 0;
}

static int mouse_cell(void)
{
    int r = (g_my - g_txt_oy) / (FONT_H * g_txt_scale);
    int c = (g_mx - g_txt_ox) / (FONT_W * g_txt_scale);
    r = clamp_int(r, 0, VGA_TEXT_ROWS - 1);
    c = clamp_int(c, 0, VGA_TEXT_COLS - 1);
    return r * VGA_TEXT_COLS + c;
}

/* 用上次绘制的位置擦除：GOP 重绘被箭头覆盖的若干 cell，
   VGA 文本模式只需重绘那一个 cell。 */
static void mouse_erase(void)
{
    int r0, r1, c0, c1, r, c, x, y;
    if (!g_mdraw_shown) return;
    if (g_use_gop) {
        /* 先把箭头本体+描边逐像素涂回背景色。箭头可能伸出 80x25 文本区
           （例如指针停在最底行时），那一带没有 cell 可重绘，只能这样
           清除，否则会在屏幕上留下永久的白色残影。范围含描边一圈。 */
        for (y = -1; y <= ARROW_H; ++y)
            for (x = -1; x <= ARROW_W; ++x)
                if (arrow_plane(x, y))
                    mpxx((u32)(g_mdraw_x + x * g_txt_scale),
                         (u32)(g_mdraw_y + y * g_txt_scale), g_dark);
        /* 再重绘被覆盖的 cells，恢复文字 / 光标 / 选区 */
        r0 = g_mdraw_y / (FONT_H * g_txt_scale) - 1;
        r1 = (g_mdraw_y + ARROW_H * g_txt_scale) / (FONT_H * g_txt_scale) + 1;
        c0 = g_mdraw_x / (FONT_W * g_txt_scale) - 1;
        c1 = (g_mdraw_x + ARROW_W * g_txt_scale) / (FONT_W * g_txt_scale) + 1;
        r0 = clamp_int(r0, 0, VGA_TEXT_ROWS - 1);
        r1 = clamp_int(r1, 0, VGA_TEXT_ROWS - 1);
        c0 = clamp_int(c0, 0, VGA_TEXT_COLS - 1);
        c1 = clamp_int(c1, 0, VGA_TEXT_COLS - 1);
        for (r = r0; r <= r1; ++r)
            for (c = c0; c <= c1; ++c)
                redraw_cell(r * VGA_TEXT_COLS + c);
    } else {
        int i;
        for (i = 0; i < ARROW_TEXT_COLS * ARROW_TEXT_ROWS; ++i)
            if (g_mdraw_cells[i] >= 0) redraw_cell(g_mdraw_cells[i]);
    }
    g_mdraw_shown = 0;
}

static void mouse_draw(void)
{
    int x, y, dy, dx, r0, c0;
    int idx = mouse_cell();
    if (g_use_gop) {
        /* 先画本体，再画一圈纯黑描边（8 邻域中透明的边缘点）。
           描边让箭头在黑底、浅灰选区底、白字上都保持清晰。 */
        for (y = 0; y < ARROW_H; ++y) {
            for (x = 0; x < ARROW_W; ++x) {
                u32 v = arrow_pixel(x, y);
                u32 c;
                if (v == AERO_TRANS) continue;
                c = (v == AERO_DARK) ? g_dark :
                    (v == AERO_LIGHT ? g_white : g_shadow);
                mpxx((u32)(g_mx + x * g_txt_scale),
                     (u32)(g_my + y * g_txt_scale), c);
            }
        }
        for (y = -1; y <= ARROW_H; ++y) {
            for (x = -1; x <= ARROW_W; ++x) {
                if (arrow_plane(x, y) == 2)
                    mpxx((u32)(g_mx + x * g_txt_scale),
                         (u32)(g_my + y * g_txt_scale), g_dark);
            }
        }
    } else {
        /* VGA 文本模式：用 CP437 半块字符拼出 Aero 箭头的 3x2 近似形状 */
        static const u8 arrow_cells[ARROW_TEXT_COLS * ARROW_TEXT_ROWS] = {
            0xDF, 0x20, 0x20,       /* 上半：三角尖端 */
            0xDB, 0xDF, 0x20        /* 下半：箭身 + 尾巴 */
        };
        r0 = (g_my - g_txt_oy) / FONT_H;
        c0 = (g_mx - g_txt_ox) / FONT_W;
        for (dy = 0; dy < ARROW_TEXT_ROWS; ++dy) {
            for (dx = 0; dx < ARROW_TEXT_COLS; ++dx) {
                int r = r0 + dy, c = c0 + dx;
                int cell = -1;
                if (r >= 0 && r < VGA_TEXT_ROWS && c >= 0 && c < VGA_TEXT_COLS) {
                    cell = r * VGA_TEXT_COLS + c;
                    g_vga[cell] = (u16)((ATTR_MOUSE << 8) |
                                        arrow_cells[dy * ARROW_TEXT_COLS + dx]);
                }
                g_mdraw_cells[dy * ARROW_TEXT_COLS + dx] = cell;
            }
        }
    }
    g_mdraw_shown = 1;
    g_mdraw_x = g_mx;
    g_mdraw_y = g_my;
    g_mdraw_cell = idx;
}

/* ---------------- 右键菜单绘制（GOP 图形叠加层） ----------------
   Win10 风格：浅色面板、1px 灰边框、蓝色悬停高亮、分组分隔线。
   菜单画在帧缓冲上、鼠标箭头之外。打开/关闭/移动时先重绘被覆盖的
   cell，再画菜单，最后画箭头，保证菜单和文字都不留残影。 */

static void zoom_step(int delta);      /* 前向声明：菜单项「放大/缩小」要用 */

/* 菜单项行高（逻辑像素）：字符高 + 上下各 1 像素留白 */
static int menu_item_h(void) { return FONT_H + 2; }
/* 分隔线行高（逻辑像素） */
static int menu_sep_h(void)  { return 1; }

/* 菜单总逻辑高度 */
static int menu_total_h(void)
{
    int i, h = 0;
    for (i = 0; i < MENU_ITEMS; ++i)
        h += MENU_IT[i].sep ? menu_sep_h() : menu_item_h();
    return h;
}

/* 在逻辑坐标 (x0,y0) 按当前缩放画一个 ASCII 字形（只画前景） */
static void menu_putc(int x0, int y0, char ch, u32 fg)
{
    const u8* glyph = g_ascii + (u64)(u8)ch * FONT_H;
    int x, y;
    for (y = 0; y < FONT_H; ++y) {
        u8 bits = glyph[y];
        for (x = 0; x < FONT_W; ++x)
            if (bits & (0x80u >> x))
                tpx((u32)(x0 + x), (u32)(y0 + y), fg);
    }
}

/* 在逻辑坐标 (x0,y0) 按当前缩放画一个 16x16 汉字（GB2312 索引） */
static void menu_putz(int x0, int y0, int gi, u32 fg)
{
    const u8* bits16;
    int x, y;
    if (!g_hanzi_loaded || gi < 0 || gi >= HANZI_CNT) return;
    bits16 = g_hanzi + (u64)gi * 32;
    for (y = 0; y < 16; ++y) {
        u8 hi = bits16[y * 2], lo = bits16[y * 2 + 1];
        for (x = 0; x < 16; ++x) {
            u8 b = (x < 8) ? hi : lo;
            if (b & (0x80u >> (x & 7)))
                tpx((u32)(x0 + x), (u32)(y0 + y), fg);
        }
    }
}

/* 在逻辑坐标 (x0,y0) 画一行 UTF-8 标签（ASCII/汉字自动识别） */
static void menu_putstr(int x0, int y0, const char* s, u32 fg)
{
    int cx = x0;
    while (*s) {
        u8 b = (u8)*s;
        if (b < 0x80) {
            menu_putc(cx, y0, (char)b, fg);
            cx += FONT_W;
            ++s;
        } else {
            u32 cp = 0; int need = 0, j;
            if ((b & 0xE0) == 0xC0) { cp = b & 0x1F; need = 1; }
            else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; need = 2; }
            else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; need = 3; }
            else { ++s; continue; }
            for (j = 1; j <= need && s[j]; ++j)
                cp = (cp << 6) | ((u8)s[j] & 0x3F);
            s += need + 1;
            menu_putz(cx, y0, uni_lookup(cp), fg);
            cx += FONT_W * 2;      /* 汉字占两个字符格 */
        }
    }
}

/* 命中的菜单项下标（物理鼠标坐标），分隔线/菜单外返回 -1 */
static int menu_item_at(int px, int py)
{
    int s = g_txt_scale;
    int lx = (px - g_menu_px * s) / (FONT_W * s);
    int ly = py - g_menu_py * s;
    int i, y = 0;
    if (lx < 0 || lx >= MENU_W_CH || ly < 0) return -1;
    for (i = 0; i < MENU_ITEMS; ++i) {
        int h = (MENU_IT[i].sep ? menu_sep_h() : menu_item_h()) * s;
        if (ly < y + h) return MENU_IT[i].sep ? -1 : i;
        y += h;
    }
    return -1;
}

static void menu_draw(void)
{
    int s = g_txt_scale;
    int i, yl = 0;                         /* yl 用逻辑像素累加 */
    int mw = MENU_W_CH * FONT_W * s;       /* 物理宽 */
    int mh = menu_total_h() * s;           /* 物理高 */
    int x0 = g_menu_px * s, y0 = g_menu_py * s;
    u32 c_bg  = make_color(0xFD, 0xFD, 0xFD);   /* 面板：近白 */
    u32 c_bd  = make_color(0xB8, 0xB8, 0xB8);   /* 边框：灰 */
    u32 c_hv  = make_color(0xD9, 0xE4, 0xF3);   /* 悬停：浅蓝 */
    u32 c_fg  = make_color(0x1A, 0x1A, 0x1A);   /* 文字：近黑 */
    u32 c_sep = make_color(0xE1, 0xE1, 0xE1);   /* 分隔线：浅灰 */
    int x, y;
    if (!g_use_gop || !g_menu_open) return;

    g_menu_rx0 = x0; g_menu_ry0 = y0;
    g_menu_rx1 = x0 + mw - 1; g_menu_ry1 = y0 + mh - 1;

    /* 面板底色 */
    for (y = 1; y < mh - 1; ++y)
        for (x = 1; x < mw - 1; ++x)
            px((u32)(x0 + x), (u32)(y0 + y), c_bg);
    /* 1 物理像素灰边框 */
    for (x = 0; x < mw; ++x) {
        px((u32)(x0 + x), (u32)y0, c_bd);
        px((u32)(x0 + x), (u32)(y0 + mh - 1), c_bd);
    }
    for (y = 0; y < mh; ++y) {
        px((u32)x0, (u32)(y0 + y), c_bd);
        px((u32)(x0 + mw - 1), (u32)(y0 + y), c_bd);
    }

    for (i = 0; i < MENU_ITEMS; ++i) {
        int hl = MENU_IT[i].sep ? menu_sep_h() : menu_item_h();  /* 逻辑高 */
        if (MENU_IT[i].sep) {
            /* 分隔线：1 物理像素，左右各留 1 逻辑字符格边距 */
            int yy = y0 + yl * s + hl * s / 2;
            for (x = x0 + FONT_W * s; x < x0 + mw - FONT_W * s; ++x)
                px((u32)x, (u32)yy, c_sep);
        } else {
            const char* lab = g_ui_lang ? MENU_IT[i].en : MENU_IT[i].zh;
            int hover = (i == g_menu_sel);
            if (hover) {                       /* 悬停高亮铺满整行 */
                for (y = y0 + yl * s + 1; y < y0 + (yl + hl) * s - 1; ++y)
                    for (x = x0 + 1; x < x0 + mw - 1; ++x)
                        px((u32)x, (u32)y, c_hv);
            }
            menu_putstr(g_menu_px + 2, g_menu_py + yl + 1, lab, c_fg);
        }
        yl += hl;
    }
    g_menu_drawn = 1;
}

/* 擦除菜单：把覆盖的 cell 标记为脏，主循环下一帧重绘背景文字 */
static void menu_erase(void)
{
    int r, c, r0, r1, c0, c1;
    int sh = FONT_H * g_txt_scale, sw = FONT_W * g_txt_scale;
    if (!g_menu_drawn) return;
    r0 = g_menu_ry0 / sh;
    r1 = g_menu_ry1 / sh;
    c0 = g_menu_rx0 / sw;
    c1 = g_menu_rx1 / sw;
    r0 = clamp_int(r0, 0, VGA_TEXT_ROWS - 1);
    r1 = clamp_int(r1, 0, VGA_TEXT_ROWS - 1);
    c0 = clamp_int(c0, 0, VGA_TEXT_COLS - 1);
    c1 = clamp_int(c1, 0, VGA_TEXT_COLS - 1);
    for (r = r0; r <= r1; ++r)
        for (c = c0; c <= c1; ++c)
            redraw_cell(r * VGA_TEXT_COLS + c);
    g_menu_drawn = 0;
}

/* 打开菜单：定位在指针右下方，且不超出屏幕。 */
static void menu_open(void)
{
    int s = g_txt_scale;
    int mw = MENU_W_CH * FONT_W;          /* 逻辑宽 */
    int mh = menu_total_h();              /* 逻辑高 */
    int maxx = g_mw / s - mw, maxy = g_mh / s - mh;
    if (maxx < 0) maxx = 0;
    if (maxy < 0) maxy = 0;
    g_menu_px = clamp_int(g_mx / s + 1, 0, maxx);
    g_menu_py = clamp_int(g_my / s + 1, 0, maxy);
    g_menu_sel = -1;
    g_menu_open = 1;
    g_menu_changed = 1;
    g_menu_repaint = 1;
    g_mouse_dirty = 1;
    serial_event("menu open", 1);
}

static void menu_close(void)
{
    g_menu_open = 0;
    g_menu_changed = 1;
    g_mouse_dirty = 1;
}

/* 全选：屏幕左上角到最后一个非空字符，选中并复制到剪贴板 */
static void menu_select_all(void)
{
    int last = VGA_TEXT_ROWS * VGA_TEXT_COLS - 1;
    while (last >= 0 && (g_screen[last] & 0xFF) == ' ') --last;
    if (last < 0) { serial_note("selall", 0); return; }
    g_sel_active = 1;
    g_sel_anchor = 0;
    g_sel_caret = last;
    clip_copy();
    mark_dirty_all();
    serial_note("selall", (u32)(last + 1));
}

/* 执行当前高亮菜单项 */
static void menu_activate(void)
{
    int item = g_menu_sel;
    menu_close();
    if (item == 0)      clip_copy();        /* Copy */
    else if (item == 1) clip_paste();       /* Paste */
    else if (item == 2) clip_cut();         /* Cut */
    else if (item == 4) menu_select_all();  /* Select All（下标 3 是分隔线） */
    else if (item == 5) zoom_step(1);       /* Zoom In */
    else if (item == 6) zoom_step(-1);      /* Zoom Out */
    if (item >= 0) serial_event("menu", item);
}

/* 内核 IRQ12 转发的鼠标包：累加成绝对坐标，处理按键边沿。
   支持左/右/中键与滚轮（IntelliMouse 4 字节包，第 4 字节为 Z 轴）。 */
/* 缩放字符：delta=+1 放大 / -1 缩小，保证 25 行完整落在屏幕内 */
static void zoom_step(int delta)
{
    int ns = g_txt_scale + delta;
    if (ns < 1) ns = 1;
    if (ns > 8) ns = 8;
    {
        int maxs = (int)g_gop.height / (VGA_TEXT_ROWS * FONT_H);
        if (maxs < 1) maxs = 1;
        if (ns > maxs) ns = maxs;
    }
    if (ns == g_txt_scale) return;
    g_txt_scale = ns;
    if (g_menu_open) menu_close();
    gop_clear_screen();
    mark_dirty_all();
    flush_dirty();
    serial_event("scale", ns);
}

static void mouse_packet(u8 btn, i8 dx, i8 dy, i8 dz)
{
    int old = g_mprev;
    int cell, same_row, hit;
    s_mouse_dz = dz;
    if (dx || dy || dz || btn != old) g_mouse_dirty = 1;
    g_mx = clamp_int(g_mx + (int)dx, 0, g_mw - 1);
    g_my = clamp_int(g_my + (int)dy, 0, g_mh - 1);

    /* Ctrl+滚轮：动态缩放字符（上滚放大、下滚缩小）；普通滚轮仍翻历史 */
    if (dz) {
        if (g_ctrl) {
            zoom_step(dz > 0 ? 1 : -1);
        } else {
            if (g_menu_open) menu_close();
            if (g_view_back == 0 && dz > 0 && g_hist_lines > 0)
                g_view_back = 1;
            view_scroll(dz);
        }
    }

    /* 中键：整屏翻页 */
    if ((btn & 4) && !(old & 4)) {
        if (g_menu_open) menu_close();
        view_page();
    }

    /* 右键：打开菜单（已开着则忽略，避免重复包把菜单立刻关掉）。
       关闭用左键点菜单外或 Esc。 */
    if ((btn & 2) && !(old & 2) && !g_menu_open)
        menu_open();

    cell = mouse_cell();

    /* 菜单打开时：移动高亮，左键点击选中项或点菜单外关闭 */
    if (g_menu_open) {
        hit = menu_item_at(g_mx, g_my);
        if (hit >= 0 && hit != g_menu_sel) {
            g_menu_sel = hit;
            g_menu_repaint = 1;          /* 悬停变化 → 重画高亮 */
            g_mouse_dirty = 1;
        }
        if ((btn & 1) && !(old & 1)) {
            if (hit >= 0) { g_menu_sel = hit; menu_activate(); }
            else          menu_close();
        }
        g_mprev = btn;
        serial_mouse_pos(btn);
        return;
    }

    if ((btn & 1) && !(old & 1)) {           /* 左键按下 */
        g_mdown_cell = cell;
        same_row = (cell / VGA_TEXT_COLS == g_edit_base / VGA_TEXT_COLS);
        g_mdown_is_input = (g_edit_active && same_row &&
                            cell >= g_edit_base &&
                            cell <= g_edit_base + g_edit_len);
        g_mdrag = 0;
        g_sel_active = 0;
        mark_dirty_all();
    } else if ((btn & 1) && (old & 1)) {     /* 左键拖拽 */
        if (cell != g_mdown_cell) {
            if (!g_mdrag) {
                g_sel_active = 1;
                g_sel_anchor = g_mdown_cell;
                g_mdrag = 1;
            }
            g_sel_caret = cell;
            mark_dirty_all();
        }
    } else if (!(btn & 1) && (old & 1)) {   /* 左键释放 */
        if (g_mdrag) {
            clip_copy();                    /* 框选结束即复制到剪贴板 */
            serial_event("mouse drag copied", (int)g_clip_len);
        } else if (g_mdown_is_input) {
            edit_set_caret(edit_cell_to_byte(cell));
            serial_event("mouse caret", g_caret);
        } else {
            g_sel_active = 0;
            mark_dirty_all();
        }
        g_mdrag = 0;
    }

    g_mprev = btn;
    /* 每个数据包都报一次位置：自动化验证脚本据此把相对位移精确
       校正到目标字符单元；真实使用时这只是 COM1 镜像日志。 */
    serial_mouse_pos(btn);
}

/* ---------------- 键盘 ---------------- */

/* 往 i8042 写字节前的等待：0x64 bit1=1 表示输入缓冲满，要等它清空 */
static void kbd_wait_in(void)
{
    int i;
    for (i = 0; i < 20000; ++i)
        if (!(sys_call1(SYS_PORT_IN, 0x64) & 0x02)) return;
}

/* 读字节前的等待：0x64 bit0=1 表示输出缓冲有数据 */
static void kbd_wait_out(void)
{
    int i;
    for (i = 0; i < 20000; ++i)
        if (sys_call1(SYS_PORT_IN, 0x64) & 0x01) return;
}

/* 把 CapsLock/NumLock/ScrollLock 的三个 LED 灯同步到真实键盘。
   0xED 后面跟一个位图（bit0=Scroll, bit1=Num, bit2=Caps）。 */
static void kbd_set_leds(void)
{
    u8 v = (u8)((g_scroll ? 1 : 0) | (g_numlock ? 2 : 0) | (g_caps ? 4 : 0));
    kbd_wait_in();
    sys_call2(SYS_PORT_OUT, 0x60, 0xED);
    kbd_wait_out(); (void)sys_call1(SYS_PORT_IN, 0x60);   /* ACK 0xFA */
    kbd_wait_in();
    sys_call2(SYS_PORT_OUT, 0x60, v);
    kbd_wait_out(); (void)sys_call1(SYS_PORT_IN, 0x60);
}

/* 可打印字符统一入口：回到实时视图后进编辑器（或直送 shell） */
static void input_char(char ch)
{
    if (g_view_back > 0) { g_view_back = 0; mark_dirty_all(); }
    if (g_edit_active) edit_insert(ch);
    else               kb_put((u8)ch);
}

static void input_enter(void)
{
    if (g_view_back > 0) { g_view_back = 0; mark_dirty_all(); }
    if (g_edit_active) edit_submit();
    else               kb_put('\n');
}

/* 方向键 / Home / End / PgUp / PgDn / Insert / Delete 的公共实现。
   主键盘编辑键区（带 0xE0）和 NumLock 关闭时的数字小键盘（不带 0xE0）
   都是同一套扫描码，因此共用这一段。 */
static void keyboard_nav(u8 sc)
{
    if (g_shift) {                                          /* Shift 框选 */
        switch (sc) {
        case 0x48: sel_move(-1, 0); break;                  /* Shift+Up */
        case 0x50: sel_move( 1, 0); break;                  /* Shift+Down */
        case 0x4B: sel_move( 0,-1); break;                  /* Shift+Left */
        case 0x4D: sel_move( 0, 1); break;                  /* Shift+Right */
        default: break;
        }
        return;
    }
    if (g_ctrl) {
        if (sc == 0x4B) edit_word(-1);                      /* Ctrl+Left */
        else if (sc == 0x4D) edit_word(1);                  /* Ctrl+Right */
        return;
    }
    switch (sc) {
    case 0x4B: edit_move(-1); break;                        /* Left */
    case 0x4D: edit_move( 1); break;                        /* Right */
    case 0x48: edit_history(-1); break;                     /* Up: 历史 */
    case 0x50: edit_history( 1); break;                     /* Down */
    case 0x47: edit_set_caret(0); break;                    /* Home */
    case 0x4F: edit_set_caret(g_edit_len); break;            /* End */
    case 0x53: edit_delete(); break;                         /* Delete */
    case 0x52: g_overwrite = !g_overwrite; break;            /* Insert */
    default: break;
    }
}

/* 0xE0 扩展扫描码 */
static void keyboard_ext(u8 sc)
{
    if (sc == 0x35) { input_char('/'); return; }             /* 小键盘 / */
    if (sc == 0x1C) { input_enter();  return; }              /* 小键盘 Enter */
    if (sc == 0x52 && g_shift) { clip_paste(); return; }     /* Shift+Ins */
    keyboard_nav(sc);
}

/* 数字小键盘 0-9 与小数点（受 NumLock 影响的那一组） */
static int kp_digit_sc(u8 sc)
{
    switch (sc) {
    case 0x47: case 0x48: case 0x49:
    case 0x4B: case 0x4C: case 0x4D:
    case 0x4F: case 0x50: case 0x51:
    case 0x52: case 0x53:
        return 1;
    default:
        return 0;
    }
}

static char kp_digit_char(u8 sc)
{
    switch (sc) {
    case 0x47: return '7'; case 0x48: return '8'; case 0x49: return '9';
    case 0x4B: return '4'; case 0x4C: return '5'; case 0x4D: return '6';
    case 0x4F: return '1'; case 0x50: return '2'; case 0x51: return '3';
    case 0x52: return '0'; case 0x53: return '.';
    default:   return 0;
    }
}


/* ---------------- 原始按键模式（全屏程序） ----------------
   全屏程序（texte / st++ 的交互界面）需要"按键流"而不是控制台的
   行编辑回显：普通字符直送，方向键转成 ANSI 序列，Ctrl 组合保持
   为控制字节（这样 Ctrl+S / Ctrl+Q 之类才能到应用手里）。 */
static void kb_put_str(const char* t)
{
    while (*t) kb_put((u8)*t++);
}

static void raw_ext(u8 sc)
{
    switch (sc) {
    case 0x48: kb_put_str("\x1b[A"); break;   /* Up */
    case 0x50: kb_put_str("\x1b[B"); break;   /* Down */
    case 0x4D: kb_put_str("\x1b[C"); break;   /* Right */
    case 0x4B: kb_put_str("\x1b[D"); break;   /* Left */
    case 0x47: kb_put_str("\x1b[H"); break;   /* Home */
    case 0x4F: kb_put_str("\x1b[F"); break;   /* End */
    case 0x53: kb_put_str("\x1b[3~"); break;  /* Delete */
    case 0x52: kb_put_str("\x1b[2~"); break;  /* Insert */
    case 0x49: kb_put_str("\x1b[5~"); break;  /* PgUp */
    case 0x51: kb_put_str("\x1b[6~"); break;  /* PgDn */
    default: break;
    }
}

static void raw_key(u8 sc)
{
    u8 ch;
    if (sc == 0x3A) { g_caps ^= 1;    kbd_set_leds(); return; }
    if (sc == 0x45) { g_numlock ^= 1; kbd_set_leds(); return; }
    if (sc == 0x46) { g_scroll ^= 1;  kbd_set_leds(); return; }
    if (sc & 0x80) return;
    if (kp_digit_sc(sc)) {
        if (g_numlock) kb_put((u8)kp_digit_char(sc));
        else           raw_ext(sc);
        return;
    }
    if (sc == 0x4A) { kb_put('-'); return; }
    if (sc == 0x4E) { kb_put('+'); return; }
    if (sc == 0x37) { kb_put('*'); return; }
    ch = g_kmap[sc];
    if (ch >= 'a' && ch <= 'z') {
        if (g_shift ^ g_caps) ch = (u8)(ch - 32);
    } else if (g_shift) {
        ch = g_kmap_shift[sc];
    }
    if (!ch) return;
    if (g_ctrl) {
        if (ch >= 'a' && ch <= 'z') ch = (u8)(ch - 'a' + 1);
        else if (ch >= 'A' && ch <= 'Z') ch = (u8)(ch - 'A' + 1);
    }
    kb_put(ch);
}

/* 处理一个扫描码：把可打印字符送进行编辑器，控制键执行编辑动作 */
static void keyboard_byte(u8 sc)
{
    u8 ch;
    if (sc == 0xE0) { g_skip_ext = 1; return; }
    if (g_skip_ext) {
        g_skip_ext = 0;
        if (g_raw_mode) raw_ext(sc); else keyboard_ext(sc);
        return;
    }
    if (sc == 0x2A || sc == 0x36) {  /* Shift 按下 */
        g_shift = 1;
        g_shift_pressed = 1;
        g_shift_used = 0;
        return;
    }
    if (sc == 0xAA || sc == 0xB6) {  /* Shift 松开：单按则切换中英文 */
        g_shift = 0;
        if (g_shift_pressed && !g_shift_used) ime_toggle();
        g_shift_pressed = 0;
        return;
    }
    if (sc == 0x1D) { g_ctrl = 1; return; }
    if (sc == 0x9D) { g_ctrl = 0; return; }
    if (sc == 0x38) { g_alt = 1; return; }
    if (sc == 0xB8) { g_alt = 0; return; }
    if (sc & 0x80) return;                    /* 其它释放码 */
    if (sc >= 128) return;

    /* 三个锁定键：翻转状态并同步 LED */
    if (sc == 0x3A) { g_caps ^= 1;    kbd_set_leds(); return; }   /* CapsLock */
    if (sc == 0x45) { g_numlock ^= 1; kbd_set_leds(); return; }   /* NumLock */
    if (sc == 0x46) { g_scroll ^= 1;  kbd_set_leds(); return; }   /* ScrollLock */

    if (g_raw_mode) { raw_key(sc); return; }

    if (sc == 0x01) {                        /* Esc：关右键菜单 / 回实时视图 */
        if (g_ime_on && g_ime_pylen > 0) { ime_cancel(); return; }
        if (g_menu_open) menu_close();
        else if (g_view_back > 0) { g_view_back = 0; mark_dirty_all(); }
        return;
    }

    if (g_ctrl) {
        switch (sc) {
        case 0x2E: clip_copy(); break;        /* Ctrl+C 复制 */
        case 0x2F: clip_paste(); break;       /* Ctrl+V 粘贴 */
        case 0x1E: clip_all_screen(); break;  /* Ctrl+A 复制整屏 */
        case 0x2D: clip_cut();   break;       /* Ctrl+X 剪切 */
        case 0x0D: zoom_step(1); break;       /* Ctrl++ 放大（等同滚轮上） */
        case 0x0A: zoom_step(-1); break;      /* Ctrl+- 缩小（等同滚轮下） */
        case 0x4E: zoom_step(1); break;       /* 小键盘 + */
        case 0x4A: zoom_step(-1); break;      /* 小键盘 - */
        default: break;                       /* 其余 Ctrl 组合不产生字符 */
        }
        return;
    }
    if (g_alt) return;

    /* 数字小键盘：这一组扫描码和编辑键区完全重合，靠 NumLock 区分。
       NumLock 亮 -> 出数字；灭 -> 当方向键（和真实键盘行为一致）。 */
    if (kp_digit_sc(sc)) {
        if (g_numlock) input_char(kp_digit_char(sc));
        else           keyboard_nav(sc);
        return;
    }
    if (sc == 0x4A) { input_char('-'); return; }   /* 小键盘 - */
    if (sc == 0x4E) { input_char('+'); return; }   /* 小键盘 + */
    if (sc == 0x37) { input_char('*'); return; }   /* 小键盘 * */

    ch = g_kmap[sc];
    if (ch >= 'a' && ch <= 'z') {
        /* 字母大小写 = Shift 与 CapsLock 异或 */
        if (g_shift ^ g_caps) ch = (u8)(ch - 32);
    } else if (g_shift) {
        ch = g_kmap_shift[sc];
    }
    if (!ch) return;
    /* 按住 Shift 期间打了别的键：这次 Shift 不按"单按切换"处理 */
    if (g_shift_pressed) g_shift_used = 1;

    /* 中文输入法：数字键选候选字 */
    if (g_ime_on && g_ime_pylen > 0 && ch >= '1' && ch <= '9') {
        ime_select(ch - '1');
        return;
    }
    /* 中文输入法：字母进拼音缓冲，不直接上屏 */
    if (g_ime_on && ch >= 'a' && ch <= 'z' && !g_ctrl) {
        ime_letter(ch);
        return;
    }
    if (ch == '\n') { input_enter(); return; }
    if (ch == '\b') {
        /* 拼音输入中：退格删一个拼音字母 */
        if (g_ime_on && g_ime_pylen > 0) {
            g_ime_py[--g_ime_pylen] = 0;
            if (g_ime_pylen) { ime_lookup(); ime_render(); }
            else             ime_cancel();
            return;
        }
        if (g_view_back > 0) { g_view_back = 0; mark_dirty_all(); }
        if (g_edit_active) edit_backspace();
        else               kb_put('\b');
        return;
    }
    if (ch == '\t') { input_char(' '); return; }
    if (g_ime_on && g_ime_pylen > 0 && ch == ' ') {
        if (g_ime_candn > 0) ime_select(0);
        return;
    }
    input_char((char)ch);
}

/* ============================================================
 * 主服务循环
 * ============================================================ */
int main(void)
{
    struct ipc_msg m;

    /* VGA 文本缓冲：0xB8000 本身 4KB 对齐，映射 4 页（UEFI 下写它无害） */
    sys_call2(SYS_MAP_IO, VGA_PHYS, 4);
    g_vga = (volatile u16*)USER_IO_BASE;

    keyboard_init_maps();
    g_khead = g_ktail = 0;
    g_shift = g_ctrl = g_alt = g_skip_ext = 0;
    /* NumLock 默认点亮：开机就能用小键盘输数字（与多数 PC 出厂状态一致），
       同时把三个 LED 灯同步到真正按下的状态，避免灯与实际状态不符。 */
    g_caps = 0; g_numlock = 1; g_scroll = 0;
    kbd_set_leds();
    g_clip_len = 0;
    g_sel_active = 0;
    g_edit_active = 0;
    g_hist_count = g_hist_pos = 0;
    g_overwrite = 0;
    g_mprev = g_mdrag = g_mdraw_shown = 0;
    g_gbk_lead = 0;
    g_hist_lines = 0;
    g_hist_head = 0;
    g_view_back = 0;
    g_menu_open = 0;
    g_menu_drawn = 0;
    g_menu_changed = 0;
    g_menu_repaint = 0;
    memset(g_wide, 0, sizeof(g_wide));
    g_font_short[0] = 0;

    gop_init();                  /* 有 GOP 就启用图形文本渲染 */

    /* 字体：先用内置点阵兜底。真正的 .FNT 加载推迟到 shell 发
       MSG_FONT_INIT 时进行 —— 启动阶段 VFS 服务可能还没就绪，
       在这里同步 SYS_OPEN 会和 VFS 互相等待导致整屏黑。 */
    memcpy(g_ascii, font8x16, 256 * 16);
    g_hanzi_loaded = 0;
    strncpy(g_font_short, "BUILTIN", FONT_SHORT);
    g_font_short[FONT_SHORT] = 0;
    /* 鼠标覆盖整块帧缓冲：图形桌面要用全屏指针；CMD 的文本命中
       测试再减掉居中偏移，落在面板外时由 clamp 兜住。 */
    g_mw = g_use_gop ? (int)g_gop.width  : VGA_TEXT_COLS * FONT_W;
    g_mh = g_use_gop ? (int)g_gop.height : VGA_TEXT_ROWS * FONT_H;
    g_mx = g_mw / 2;
    g_my = g_mh / 2;

    console_clear();
    flush_dirty();
    update_cursor();

    for (;;) {
        sys_call2(SYS_IPC_RECV, EP_CONSOLE, (u64)&m);
        switch (m.code) {
        case MSG_CONSOLE_SETRES: {
            i64 rr = console_apply_res((u32)m.a0, (u32)m.a1);
            reply_ok(&m, m.from, rr);
            break;
        }
        case MSG_CONSOLE_LANG: {
            u32 q;
            g_ui_lang = (int)m.a0 ? 1 : 0;
            g_ui_lang_user[0] = 0;
            for (q = 0; q < m.len && q + 1 < sizeof(g_ui_lang_user); ++q)
                g_ui_lang_user[q] = (char)m.data[q];
            g_ui_lang_user[q] = 0;
            mark_dirty_all();       /* 语言切换后 CMD 文本按新语言重绘 */
            reply_ok(&m, m.from, 0);
            break;
        }
        case MSG_IRQ_KEYBOARD: {
            u8 sc = m.data[0];
            if (sc == 0) sc = (u8)sys_call1(SYS_PORT_IN, 0x60);
            if (sc) keyboard_byte(sc);
            /* 输入队列已更新：唤醒阻塞在 SYS_WAIT_INPUT 上的 shell，
               避免它靠 yield 轮询把 CPU 占满、让 PID 0 永远选不上。 */
            sys_call0(SYS_NOTIFY_INPUT);
            break;
        }
        /* 全屏程序进入/退出原始按键模式（texte / st++） */
        case MSG_CONSOLE_RAW:
            g_raw_mode = (int)m.a0;
            if (g_raw_mode) {
                g_edit_active = 0;
                g_menu_open = 0;
                g_sel_active = 0;
                g_khead = g_ktail = 0;
            } else {
                g_khead = g_ktail = 0;
                g_ansi_state = 0;
            }
            break;

        case MSG_IRQ_MOUSE: {
            mouse_packet(m.data[0], (i8)m.data[1], (i8)m.data[2],
                         (i8)m.data[3]);
            break;
        }
        case MSG_IRQ_TIMER: {
            /* 内核每 50 tick 投递一次（2Hz）：每条消息翻转一次光标
               （1Hz 闪烁，与历史一致），帧率按 100 tick 窗口结算。 */
            g_fps_frames += 50;
            g_fps_ticks += 50;
            g_cursor_on = !g_cursor_on;
            mark_dirty_row(cursor_index() / VGA_TEXT_COLS);
            if (g_fps_ticks >= 100) {
                g_fps_value = g_fps_frames;
                g_fps_frames = 0;
                g_fps_ticks = 0;
            }
            break;
        }
        case MSG_CONSOLE_FPS:
            reply_ok(&m, m.from, (i64)g_fps_value);
            break;
        case SYS_WRITE: {
            i64 n = console_write(m.data, m.len);
            reply_ok(&m, m.from, n);
            break;
        }
        case SYS_READ: {
            u8 ch = 0;
            /* shell 打印完提示符后开始轮询：把当前位置记为输入行起点。
               键盘缓冲里还有整行未取完时不要重新开一行。 */
            if (!g_edit_active && g_khead == g_ktail) edit_begin();
            if (kb_get(&ch)) {
                m.data[0] = ch;
                m.len = 1;
                reply_ok(&m, m.from, 1);
            } else {
                m.len = 0;
                reply_ok(&m, m.from, 0);   /* 缓冲空，不阻塞服务 */
            }
            break;
        }
        case MSG_CLS: {
            console_clear();
            reply_ok(&m, m.from, 0);
            break;
        }
        case MSG_CLIP_GET: {
            u32 off = (u32)m.a2;
            u32 n = 0, k;
            if (off < g_clip_len) {
                n = g_clip_len - off;
                if (n > IPC_DATA_MAX - 1) n = IPC_DATA_MAX - 1;
                for (k = 0; k < n; ++k) m.data[k] = g_clip[off + k];
            }
            m.data[n] = 0;
            m.len = n;
            m.a2 = (off + n < g_clip_len) ? 1 : 0;
            m.a3 = off + n;
            reply_ok(&m, m.from, (i64)n);
            break;
        }
        case MSG_CLIP_SET: {
            u32 n = m.len;
            if (n > IPC_DATA_MAX) n = IPC_DATA_MAX;
            clip_set(m.data, n);
            m.a2 = 0;
            m.a3 = g_clip_len;
            reply_ok(&m, m.from, (i64)g_clip_len);
            break;
        }
        case MSG_FONT_LIST: {
            int n = font_list(m.data, IPC_DATA_MAX - 1);
            m.len = (u32)n;
            m.a2 = FONT_CNT;
            reply_ok(&m, m.from, (i64)n);
            break;
        }
        case MSG_FONT_INIT: {
            font_init();
            m.len = 0;
            reply_ok(&m, m.from, g_hanzi_loaded ? 1 : 0);
            break;
        }
        case MSG_CODEPAGE: {
            /* CHCP 查询/切换：65001=UTF-8（默认），936=GBK 兼容 */
            char cp[16];
            int i, n = 0;
            for (i = 0; i < (int)m.len && i < 8; ++i) cp[n++] = (char)m.data[i];
            cp[n] = 0;
            if (n > 0) {
                u32 v = 0;
                for (i = 0; i < n; ++i)
                    if (cp[i] >= '0' && cp[i] <= '9') v = v * 10 + (u32)(cp[i] - '0');
                if (v == CODEPAGE_UTF8) g_codepage = CODEPAGE_UTF8;
                else if (v == CODEPAGE_GBK) g_codepage = CODEPAGE_GBK;
            }
            g_gbk_lead = 0;
            g_u8_need = 0;
            g_u8_cp = 0;
            m.len = 0;
            if (g_codepage == CODEPAGE_UTF8) {
                const char* s = "65001 (UTF-8)";
                m.len = (u32)strlen(s);
                memcpy(m.data, s, m.len);
            } else {
                const char* s = "936 (GBK)";
                m.len = (u32)strlen(s);
                memcpy(m.data, s, m.len);
            }
            m.data[m.len] = 0;
            reply_ok(&m, m.from, (i64)g_codepage);
            break;
        }
        case MSG_FONT_SET: {
            char name[FONT_SHORT + 1];
            u32 n = m.len;
            int i, ok = 0;
            if (n > FONT_SHORT) n = FONT_SHORT;
            for (i = 0; i < (int)n; ++i) name[i] = (char)m.data[i];
            name[n] = 0;
            /* 短名大小写不敏感 */
            for (i = 0; name[i]; ++i)
                if (name[i] >= 'a' && name[i] <= 'z') name[i] = (char)(name[i] - 32);
            for (i = 0; i < FONT_CNT; ++i) {
                if (!strcmp(name, FONT_NAMES[i])) { ok = font_set(i); break; }
            }
            if (ok) mark_dirty_all();   /* 换字体后整屏用新点阵重绘 */
            m.len = 0;
            reply_ok(&m, m.from, ok ? 1 : 0);
            break;
        }
        default:
            reply_ok(&m, m.from, -1);
            break;
        }
        /* 叠加层顺序：擦菜单 → 擦指针 → 刷新文字 → 画菜单 → 画指针。
           菜单只在开关/换位/悬停变化或与本次重绘行重叠时才重画，
           绝不每 tick 整片重绘（100Hz 风暴会饿死鼠标消息队列）。 */
        if (g_mouse_dirty || g_menu_changed || (g_menu_drawn && !g_menu_open)) {
            int ovr = 0;
            if (g_menu_changed || (g_menu_drawn && !g_menu_open))
                menu_erase();
            mouse_erase();
            if (g_menu_open) {
                int mr0 = g_menu_ry0 / (FONT_H * g_txt_scale);
                int mr1 = g_menu_ry1 / (FONT_H * g_txt_scale);
                ovr = (g_dirty_r0 <= mr1 && g_dirty_r1 >= mr0);
            }
            flush_dirty();
            /* 本分支只在鼠标/菜单真正变化时进入（不是每 tick）。mouse_erase
               把旧箭头逐像素涂黑，若箭头压在菜单面板上，黑块就落在菜单里，
               必须无条件重画菜单把黑块盖掉——否则黑块残留、跟着鼠标走。 */
            if (g_menu_open) menu_draw();
            mouse_draw();
            g_mouse_dirty = 0;
            g_menu_changed = 0;
            g_menu_repaint = 0;
        } else {
            int ovr = 0;
            if (g_menu_open) {
                int mr0 = g_menu_ry0 / (FONT_H * g_txt_scale);
                int mr1 = g_menu_ry1 / (FONT_H * g_txt_scale);
                ovr = (g_dirty_r0 <= mr1 && g_dirty_r1 >= mr0);
            }
            flush_dirty();
            /* 光标闪烁等零星重绘若与菜单重叠，只补画菜单本体 */
            if (g_menu_open && ovr) menu_draw();
        }
    }
    return 0;   /* 永不返回 */
}

/* setres：运行时切换分辨率。原先实现在全屏桌面的 desktop.h 末尾，
   桌面移除后留在 console —— SYS_SETRES 必须重映射调用者(console)的页表。 */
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
    g_txt_ox = 0;                   /* 与开机一致：文本固定在左上角 */
    g_txt_oy = 0;
    {
        int sx = (int)gi.width / (VGA_TEXT_COLS * FONT_W);
        int sy = (int)gi.height / (VGA_TEXT_ROWS * FONT_H);
        g_txt_scale = sx < sy ? sx : sy;
        if (g_txt_scale < 1) g_txt_scale = 1;
    }
    g_mw = (int)gi.width;
    g_mh = (int)gi.height;
    if (g_mx >= g_mw) g_mx = g_mw - 1;
    if (g_my >= g_mh) g_my = g_mh - 1;
    gop_clear_screen();
    mark_dirty_all();
    flush_dirty();
    return 0;
}
