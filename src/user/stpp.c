/*
 * stpp.c -> C:\WINDOWS\SYSTEM32\STPP.ELF
 *
 * st++ —— Strange OS 自带的 C++ 子集编译器（用法对标 g++）。
 *
 *     STPP <源文件> [-o <输出>] [-S] [--efi]
 *
 * 默认产物是 ELF64 静态可执行文件（x86-64 / ET_EXEC / ImageBase 0x400000）：
 *  * 拷到 Linux 上，chmod +x 就能直接跑（系统调用走 Linux ABI 的
 *    syscall 指令：rax=号，rdi/rsi/rdx/r10/r8/r9=参数）；
 *  * 在 Strange OS 里也能 RUN（内核的 ELF 装载器按同样的布局装它）。
 * 加 --efi 则输出 PE32+ / EFI_APPLICATION 映像（UEFI 规范格式），
 * 只在 Strange OS 里用。
 *
 * 它把源码直接编译成 x86-64 机器码，再按上述容器打包；代码全部
 * RIP 相对寻址，与加载基址无关，因此两种容器都不用重定位。
 *
 * 支持的语言子集（够写真实的小程序）：
 *   类型      int / long / bool（都是 64 位）、char（1 字节）、void、T*、T[N]
 *   语句      { }  if/else  while  do-while  for  return  break  continue
 *            声明与初始化、表达式语句
 *   运算符    = += -= *= /= %=   ?: (无)   || && | ^ &  == != < <= > >=
 *             << >>  + - * / %  一元 + - ! ~   ++ --   下标 []   函数调用
 *   其它      C++ 单行/块注释、字符与字符串字面量、# 开头的行忽略
 *
 * 不支持的：类/模板/引用/异常/重载/new-delete/浮点/结构体。
 * 这些在解析到时会给出明确错误，而不是悄悄生成错误代码。
 *
 * 运行时：本文件内嵌一段用 st++ 自己写的运行时源码（print/println/putint/
 * putchar/getchar/exit + __syscall 内建），编译用户源码之前先编译它，
 * 因此生成的程序天然带 printf 级别的最小输出能力。
 *
 * 与主机的可移植性：所有操作系统交互都收在 st_read_file / st_write_file /
 * st_exit 三个函数里。定义 STPP_HOST 时用标准 C 库实现，
 * 让同一份编译器代码可以在开发机上跑单元测试（见 tools/hosttest）。
 */
#ifdef STPP_HOST
#include "stpp_host.h"
#else
#include "ulib.h"
#endif

/* ============================================================
 * 一、容量与全局状态
 * ============================================================ */
#define CODE_MAX    (36 * 1024)
#define DATA_MAX    (10 * 1024)
#define SRC_MAX     (14 * 1024)

#define SYM_NAME    24
#define MAX_FUNCS   64
#define MAX_GLOBS   96
#define MAX_LOCALS  40
#define FIX_MAX     512

#define IMAGE_BASE  0x400000ull
#define SECT_RVA    0x1000u

/* 目标格式 */
#define TGT_ELF     0       /* 默认：Linux x86-64 静态可执行（ELF64），syscall 指令 */
#define TGT_PE      1       /* --efi：Strange OS 内的 PE32+ EFI 应用，int 0x80 */

static int g_target = TGT_ELF;

/* 类型宽度 */
#define ES_CHAR     1
#define ES_INT      8

/* 符号种类 */
#define SK_FREE     0
#define SK_FUNC     1
#define SK_GLOBAL   2
#define SK_LOCAL    3

struct sym {
    char name[SYM_NAME];
    u8   kind;
    u8   is_char;       /* 1 = 元素宽度 1 字节（char 变量 / char 指针 / char 数组） */
    u8   is_ptr;        /* 1 = 指针：元素宽度按 is_char 定，但自身是 8 字节 */
    u8   is_void;       /* 函数返回 void */
    u8   defined;
    u16  count;         /* 数组元素个数，0 = 标量 */
    i32  off;           /* 局部：负的 rbp 偏移；全局：数据区偏移；函数：代码偏移 */
};

/* 值本身是不是单字节（char 标量）。char* 是指针，按 8 字节读写。 */
static int sym_byte(const struct sym* s)
{
    return (s->is_char && !s->is_ptr) ? 1 : 0;
}

/* 下标运算的元素宽度 */
static int sym_es(const struct sym* s)
{
    return s->is_char ? 1 : 8;
}

static struct sym g_funcs[MAX_FUNCS];
static struct sym g_globs[MAX_GLOBS];
static struct sym g_locs[MAX_LOCALS];
static int g_nfuncs, g_nglobs, g_nlocs;

static u8  g_code[CODE_MAX];
static u32 g_cn;

static u8  g_data[DATA_MAX];
static u32 g_dn;

static char g_src[SRC_MAX];
static char* g_p;

static u8  g_tok;
static i64 g_ival;
static char g_id[SYM_NAME + 1];
static char g_punct[4];
static int g_line;
static u8  g_tok_char;      /* 上一个字符字面量：1 = 来自 'x' */

#define TK_EOF   0
#define TK_NUM   1
#define TK_ID    2
#define TK_STR   3
#define TK_PUNCT 4

static int g_frame;         /* 当前函数已分配的栈字节 */
static int g_ret_void;
static u32 g_ret_at[64];
static int g_ret_n;

/* 循环上下文：break / continue 的待补丁位置 */
#define LOOP_DEPTH 16
#define BRK_MAX    32
static u32 g_brk_at[LOOP_DEPTH][BRK_MAX];
static int g_brk_n[LOOP_DEPTH];
static u32 g_cnt_at[LOOP_DEPTH][BRK_MAX];
static int g_cnt_n[LOOP_DEPTH];
static u32 g_cnt_target[LOOP_DEPTH];
static int g_depth;

/* 外部地址补丁：把 imm64 的占位填成最终地址 */
#define FIX_DATA 0
#define FIX_FUNC 1
struct fixent { u32 at; u32 kind; u32 val; };
static struct fixent g_fix[FIX_MAX];
static int g_nfix;

/* 参数寄存器表：我们自己的调用约定，最多 6 个参数 */
#define RAX 0
#define RCX 1
#define RDX 2
#define RBX 3
#define RSP 4
#define RBP 5
#define RSI 6
#define RDI 7
#define R8  8
#define R9  9
#define R10 10
#define R11 11
static const int PARAM_REG[6] = { RDI, RSI, RDX, RCX, R8, R9 };

/* ============================================================
 * 二、错误与退出
 * ============================================================ */
static void st_exit(int code);
static void st_write_file(const char* path, const u8* buf, u32 n);
static int  st_read_file(const char* path, char* buf, u32 cap);
static void st_print(const char* s);

#ifdef STPP_HOST
/* ---- 开发机版本：标准 C 库实现，供 tools/hosttest 回归测试 ---- */
static void st_print(const char* s) { fputs(s, stdout); }

static int st_read_file(const char* path, char* buf, u32 cap)
{
    FILE* f = fopen(path, "rb");
    size_t n;
    if (!f) return -1;
    n = fread(buf, 1, cap, f);
    fclose(f);
    return (int)n;
}

static void st_write_file(const char* path, const u8* buf, u32 n)
{
    FILE* f = fopen(path, "wb");
    if (!f) {
        st_print("st++: cannot create ");
        st_print(path);
        st_print("\n");
        exit(1);
    }
    fwrite(buf, 1, n, f);
    fclose(f);
}

static void st_exit(int code) { exit(code); }
#else
static void st_print(const char* s) { write_all(1, s, strlen(s)); }

/* ---- 运行时文件 I/O（唯一的操作系统依赖） ---- */
static int st_read_file(const char* path, char* buf, u32 cap)
{
    int fd = (int)sys_open(path, O_RDONLY);
    i64 total = 0;
    if (fd < 0) return -1;
    for (;;) {
        i64 n;
        if (total >= (i64)cap) break;
        n = sys_read(fd, buf + total, cap - (u32)total);
        if (n <= 0) break;
        total += n;
    }
    sys_close(fd);
    return (int)total;
}

static void st_write_file(const char* path, const u8* buf, u32 n)
{
    int fd = (int)sys_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        st_print("st++: cannot create ");
        st_print(path);
        st_print(" (only 8.3 names, C: or D:)\n");
        sys_exit(1);
    }
    sys_write(fd, buf, n);
    sys_close(fd);
}

static void st_exit(int code)
{
    sys_exit(code);
    for (;;) { }
}

static int st_argc(void) { return cmd_argc(); }
static const char* st_argv(int i) { return cmd_argv(i); }
#endif

static void err(const char* msg)
{
    char n[16];
#ifdef STPP_HOST
    if (getenv("STPP_TRACE")) {
        int k;
        fprintf(stderr, "[stpp] line %d tok %d id '%s' punct '%s' next=", 
                g_line, (int)g_tok, g_id, g_punct);
        for (k = 0; k < 32 && g_p && g_p[k]; ++k) fputc(g_p[k], stderr);
        fputc('\n', stderr);
    }
#endif
    itoa10(g_line, n);
    st_print("st++: line ");
    st_print(n);
    st_print(": error: ");
    st_print(msg);
    st_print("\n");
    st_exit(1);
}

/* ============================================================
 * 三、机器码发射器
 *
 * 所有编码都按「一条指令一组字节」手写，避免引入汇编器。
 * 约定：只使用 64 位操作数（REX.W），内存寻址只用 [base+disp32]，
 * base 只取 rbp / rax / rcx，永远不需要 SIB 字节。
 * ============================================================ */
static void c1(u8 b)
{
    if (g_cn < CODE_MAX) g_code[g_cn++] = b;
}

static void c4(u32 v)
{
    c1((u8)(v & 0xFF)); c1((u8)((v >> 8) & 0xFF));
    c1((u8)((v >> 16) & 0xFF)); c1((u8)((v >> 24) & 0xFF));
}

static void c8(u64 v)
{
    c4((u32)(v & 0xFFFFFFFFu));
    c4((u32)((v >> 32) & 0xFFFFFFFFu));
}

/* REX：w=1 表示 64 位操作数；reg/rm 传完整寄存器号 */
static void rex(int w, int reg, int rm)
{
    u8 v = (u8)(0x40 | (w ? 0x08 : 0) | ((reg & 8) ? 0x04 : 0)
                | ((rm & 8) ? 0x01 : 0));
    if (v != 0x40) c1(v);
}

static void modrm_rr(int reg, int rm)
{
    c1((u8)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

static void modrm_mem(int reg, int base)
{
    c1((u8)(0x80 | ((reg & 7) << 3) | (base & 7)));   /* mod = 10 */
}

static void cg_mov_rr(int d, int s)
{
    rex(1, s, d);
    c1(0x89);
    modrm_rr(s, d);
}

static u32 cg_mov_ri(int d, u64 v)
{
    u32 at;
    rex(1, 0, d);
    c1((u8)(0xB8 | (d & 7)));
    at = g_cn;
    c8(v);
    return at;
}

static void cg_mov_rm(int d, int base, i32 disp)
{
    rex(1, d, base);
    c1(0x8B);
    modrm_mem(d, base);
    c4((u32)disp);
}

static void cg_mov_mr(int base, i32 disp, int s)
{
    rex(1, s, base);
    c1(0x89);
    modrm_mem(s, base);
    c4((u32)disp);
}

/* 字节写：[base+disp] = 8 位寄存器 s（只用 al/cl/dl，故不需要 REX） */
static void cg_mov_mr8(int base, i32 disp, int s)
{
    rex(0, s, base);
    c1(0x88);
    modrm_mem(s, base);
    c4((u32)disp);
}

static void cg_movzx8(int d, int base, i32 disp)
{
    rex(1, d, base);
    c1(0x0F);
    c1(0xB6);
    modrm_mem(d, base);
    c4((u32)disp);
}

static void cg_lea(int d, int base, i32 disp)
{
    rex(1, d, base);
    c1(0x8D);
    modrm_mem(d, base);
    c4((u32)disp);
}

/* opc: 0x01 add, 0x29 sub, 0x21 and, 0x09 or, 0x31 xor, 0x39 cmp */
static void cg_alu(u8 opc, int d, int s)
{
    rex(1, s, d);
    c1(opc);
    modrm_rr(s, d);
}

static void cg_imul(int d, int s)
{
    rex(1, d, s);
    c1(0x0F);
    c1(0xAF);
    modrm_rr(d, s);
}

static void cg_idiv(int s)
{
    rex(1, 0, s);
    c1(0xF7);
    modrm_rr(7, s);
}

static void cg_div(int s)
{
    rex(1, 0, s);
    c1(0xF7);
    modrm_rr(6, s);
}

static void cg_cqo(void) { c1(0x48); c1(0x99); }

static void cg_neg(int r) { rex(1, 0, r); c1(0xF7); modrm_rr(3, r); }
static void cg_not(int r) { rex(1, 0, r); c1(0xF7); modrm_rr(2, r); }

static void cg_shl_cl(int r) { rex(1, 0, r); c1(0xD3); modrm_rr(4, r); }
static void cg_sar_cl(int r) { rex(1, 0, r); c1(0xD3); modrm_rr(7, r); }
static void cg_mov_cl(u8 v) { c1(0xB1); c1(v); }

static void cg_test(int a, int b)
{
    rex(1, b, a);
    c1(0x85);
    modrm_rr(b, a);
}

static void cg_inc(int r) { rex(1, 0, r); c1(0xFF); modrm_rr(0, r); }
static void cg_dec(int r) { rex(1, 0, r); c1(0xFF); modrm_rr(1, r); }

static void cg_push(int r)
{
    if (r & 8) c1(0x41);
    c1((u8)(0x50 | (r & 7)));
}

static void cg_pop(int r)
{
    if (r & 8) c1(0x41);
    c1((u8)(0x58 | (r & 7)));
}

/* setcc al；cc 用 0x4=Z 0x5=NZ 0xC=L 0xD=GE 0xE=LE 0xF=G */
static void cg_setcc(int cc)
{
    c1(0x0F);
    c1((u8)(0x90 | cc));
    c1(0xC0);
}

static void cg_movzx_rax_al(void)
{
    c1(0x48); c1(0x0F); c1(0xB6); c1(0xC0);
}

static u32 cg_jcc(int cc)
{
    u32 at;
    c1(0x0F);
    c1((u8)(0x80 | cc));
    at = g_cn;
    c4(0);
    return at;
}

static u32 cg_jmp(void)
{
    u32 at;
    c1(0xE9);
    at = g_cn;
    c4(0);
    return at;
}

static void cg_patch(u32 at, u32 target)
{
    i64 rel = (i64)target - (i64)(at + 4);
    g_code[at + 0] = (u8)(rel & 0xFF);
    g_code[at + 1] = (u8)((rel >> 8) & 0xFF);
    g_code[at + 2] = (u8)((rel >> 16) & 0xFF);
    g_code[at + 3] = (u8)((rel >> 24) & 0xFF);
}

static void cg_call_rax(void)
{
    c1(0xFF);
    modrm_rr(2, RAX);
}

/* 系统调用指令。
 *   TGT_ELF（默认）：syscall（0F 05），Linux x86-64 ABI，rax=号 rdi/rsi/rdx/r10/r8/r9
 *   TGT_PE（--efi） ：int 0x80，Strange OS 内核的入口，寄存器布局与 Linux 相同
 * 主机回归测试用 ud2 代替，因为 Windows 用户态执行 int 0x80 / syscall 都进内核门，
 * 捕获不到；ud2 抛 #UD，可以被进程内异常处理器接住并模拟。 */
static int g_ud2_syscall;
static void cg_syscall(void)
{
    if (g_ud2_syscall)      { c1(0x0F); c1(0x0B); }   /* ud2  */
    else if (g_target == TGT_ELF) { c1(0x0F); c1(0x05); }   /* syscall */
    else                    { c1(0xCD); c1(0x80); }   /* int 0x80 */
}
static void cg_leave(void) { c1(0xC9); }
static void cg_ret(void)   { c1(0xC3); }

/* sub rsp, imm32；返回 imm32 的位置供事后回填 */
static u32 cg_sub_rsp(u32 n)
{
    u32 at;
    c1(0x48);
    c1(0x81);
    c1(0xEC);
    at = g_cn;
    c4(n);
    return at;
}

static void cg_patch32(u32 at, u32 v)
{
    g_code[at + 0] = (u8)(v & 0xFF);
    g_code[at + 1] = (u8)((v >> 8) & 0xFF);
    g_code[at + 2] = (u8)((v >> 16) & 0xFF);
    g_code[at + 3] = (u8)((v >> 24) & 0xFF);
}

/* lea rax, [rip+disp32]：disp 先写 0，登记一条补丁。
   用 RIP 相对寻址而不是立即数绝对地址，生成的映像就与加载基址无关，
   主机侧测试可以把同一份代码装到任意地址执行。 */
static void cg_addr_of_data(u32 data_off)
{
    u32 at;
    rex(1, RAX, 0);
    c1(0x8D);
    c1(0x05);                       /* mod=00, reg=000(rax), rm=101(RIP) */
    at = g_cn;
    c4(0);
    if (g_nfix < FIX_MAX) {
        g_fix[g_nfix].at = at;
        g_fix[g_nfix].kind = FIX_DATA;
        g_fix[g_nfix].val = data_off;
        ++g_nfix;
    }
}

/* call rel32：目标函数地址在全部函数发完后才知道，先占位 */
static void cg_call_rel(u32 func_index)
{
    u32 at;
    c1(0xE8);
    at = g_cn;
    c4(0);
    if (g_nfix < FIX_MAX) {
        g_fix[g_nfix].at = at;
        g_fix[g_nfix].kind = FIX_FUNC;
        g_fix[g_nfix].val = func_index;
        ++g_nfix;
    }
}

/* ============================================================
 * 四、数据区：字符串与全局变量
 * ============================================================ */
static u32 data_alloc(u32 n)
{
    u32 off = g_dn;
    u32 i;
    if (g_dn + n + 8 > DATA_MAX) err("data segment overflow");
    for (i = 0; i < n; ++i) g_data[g_dn++] = 0;
    return off;
}

static u32 data_add_string(const char* s, u32 len)
{
    u32 off = g_dn;
    u32 i;
    if (g_dn + len + 1 > DATA_MAX) err("string table overflow");
    for (i = 0; i < len; ++i) g_data[g_dn++] = (u8)s[i];
    g_data[g_dn++] = 0;
    return off;
}

/* ============================================================
 * 五、词法分析
 * ============================================================ */
static void lex_init(const char* s, int line0)
{
    g_p = (char*)s;
    g_line = line0;
}

static int kw(const char* s)
{
    return strcmp(g_id, s) == 0;
}

static void lex_next(void);

static void lex_string(void)
{
    char tmp[256];
    u32 n = 0;
    ++g_p;                                  /* 跳过引号 */
    while (*g_p && *g_p != '"') {
        char c = *g_p++;
        if (c == '\\' && *g_p) {
            char e = *g_p++;
            if      (e == 'n')  c = '\n';
            else if (e == 't')  c = '\t';
            else if (e == 'r')  c = '\r';
            else if (e == '0')  c = '\0';
            else if (e == '\\') c = '\\';
            else if (e == '"')  c = '"';
            else if (e == '\'') c = '\'';
            else                c = e;
        }
        if (n + 1 < sizeof(tmp)) tmp[n++] = c;
    }
    if (*g_p == '"') ++g_p;
    g_tok = TK_STR;
    g_ival = (i64)data_add_string(tmp, n);
}

static void lex_char(void)
{
    int c = 0;
    ++g_p;
    if (*g_p == '\\' && g_p[1]) {
        char e = g_p[1];
        g_p += 2;
        if      (e == 'n')  c = '\n';
        else if (e == 't')  c = '\t';
        else if (e == 'r')  c = '\r';
        else if (e == '0')  c = 0;
        else if (e == '\\') c = '\\';
        else if (e == '\'') c = '\'';
        else                c = e;
    } else if (*g_p) {
        c = (u8)*g_p++;
    }
    if (*g_p == '\'') ++g_p;
    g_tok = TK_NUM;
    g_ival = c;
    g_tok_char = 1;
}

static void lex_next(void)
{
    for (;;) {
        /* 跳过空白与注释 */
        while (*g_p == ' ' || *g_p == '\t' || *g_p == '\r' || *g_p == '\n') {
            if (*g_p == '\n') ++g_line;
            ++g_p;
        }
        if (g_p[0] == '/' && g_p[1] == '/') {
            while (*g_p && *g_p != '\n') ++g_p;
            continue;
        }
        if (g_p[0] == '/' && g_p[1] == '*') {
            g_p += 2;
            while (*g_p && !(g_p[0] == '*' && g_p[1] == '/')) {
                if (*g_p == '\n') ++g_line;
                ++g_p;
            }
            if (*g_p) g_p += 2;
            continue;
        }
        if (*g_p == '#') {                   /* 预处理指令：整行忽略 */
            while (*g_p && *g_p != '\n') ++g_p;
            continue;
        }
        break;
    }

    g_tok_char = 0;
    if (!*g_p) { g_tok = TK_EOF; return; }

    /* 标识符 / 关键字 */
    if ((*g_p >= 'a' && *g_p <= 'z') || (*g_p >= 'A' && *g_p <= 'Z')
        || *g_p == '_') {
        int n = 0;
        while ((*g_p >= 'a' && *g_p <= 'z') || (*g_p >= 'A' && *g_p <= 'Z')
               || (*g_p >= '0' && *g_p <= '9') || *g_p == '_') {
            if (n < SYM_NAME) g_id[n++] = *g_p;
            ++g_p;
        }
        g_id[n] = 0;
        g_tok = TK_ID;
        return;
    }

    /* 数字 */
    if (*g_p >= '0' && *g_p <= '9') {
        i64 v = 0;
        if (g_p[0] == '0' && (g_p[1] == 'x' || g_p[1] == 'X')) {
            g_p += 2;
            while (1) {
                char c = *g_p;
                int d;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
                else break;
                v = v * 16 + d;
                ++g_p;
            }
        } else {
            while (*g_p >= '0' && *g_p <= '9') {
                v = v * 10 + (*g_p - '0');
                ++g_p;
            }
        }
        while (*g_p == 'u' || *g_p == 'U' || *g_p == 'l' || *g_p == 'L') ++g_p;
        g_tok = TK_NUM;
        g_ival = v;
        return;
    }

    if (*g_p == '"') { lex_string(); return; }
    if (*g_p == '\'') { lex_char(); return; }

    /* 运算符：先长后短 */
    {
        static const char* two[] = {
            "==", "!=", "<=", ">=", "&&", "||", "++", "--",
            "+=", "-=", "*=", "/=", "%=", "<<", ">>", "->", "::"
        };
        int i;
        for (i = 0; i < (int)(sizeof(two) / sizeof(two[0])); ++i) {
            if (g_p[0] == two[i][0] && g_p[1] == two[i][1]) {
                g_punct[0] = g_p[0];
                g_punct[1] = g_p[1];
                g_punct[2] = 0;
                g_p += 2;
                g_tok = TK_PUNCT;
                return;
            }
        }
    }
    g_punct[0] = *g_p++;
    g_punct[1] = 0;
    g_tok = TK_PUNCT;
}

/* 注意：必须同时检查 token 类型。标识符/数字阶段 g_punct 里是上一次
   的运算符残值，只看字符串会误判（这是最初踩到的坑）。 */
static int punct(const char* s)
{
    return g_tok == TK_PUNCT && strcmp(g_punct, s) == 0;
}

static void next(void)
{
    if (g_tok != TK_EOF) lex_next();
}

static void expect(const char* s)
{
    if (!punct(s)) {
        char b[48];
        snprintf(b, sizeof(b), "expected '%s'", s);
        err(b);
    }
    next();
}

/* ============================================================
 * 六、符号表
 * ============================================================ */
static struct sym* func_find(const char* n)
{
    int i;
    for (i = 0; i < g_nfuncs; ++i)
        if (strcmp(g_funcs[i].name, n) == 0) return &g_funcs[i];
    return (struct sym*)0;
}

static struct sym* func_get(const char* n)
{
    struct sym* s = func_find(n);
    if (s) return s;
    if (g_nfuncs >= MAX_FUNCS) err("too many functions");
    s = &g_funcs[g_nfuncs++];
    memset(s, 0, sizeof(*s));
    strncpy(s->name, n, SYM_NAME - 1);
    s->kind = SK_FUNC;
    s->off = -1;
    return s;
}

static struct sym* glob_find(const char* n)
{
    int i;
    for (i = 0; i < g_nglobs; ++i)
        if (strcmp(g_globs[i].name, n) == 0) return &g_globs[i];
    return (struct sym*)0;
}

static struct sym* loc_find(const char* n)
{
    int i;
    for (i = 0; i < g_nlocs; ++i)
        if (strcmp(g_locs[i].name, n) == 0) return &g_locs[i];
    return (struct sym*)0;
}

/* ============================================================
 * 七、表达式代码生成
 * ============================================================ */

/* 简单左值：解析到赋值/自增时会返回地址而不是值 */
static int g_lv;            /* 0 = RAX 里是值；1 = RAX 里是该左值的地址 */
static int g_lv_char;       /* 1 = 字节宽度 */
static int g_es;            /* 当前表达式的元素宽度（只有下标在用） */

static void expr(void);
static void assign_expr(void);

static void load_value(int is_char)
{
    if (is_char) cg_movzx8(RAX, RAX, 0);
    else         cg_mov_rm(RAX, RAX, 0);
}

static void store_value(int is_char)
{
    /* [RCX] = RAX */
    if (is_char) cg_mov_mr8(RCX, 0, RAX);
    else         cg_mov_mr(RCX, 0, RAX);
}

static void gen_local_addr(i32 off)
{
    cg_lea(RAX, RBP, off);
}

static int is_assign_op(void)
{
    return punct("=") || punct("+=") || punct("-=") || punct("*=")
        || punct("/=") || punct("%=");
}

static void primary(void)
{
    g_lv = 0;
    g_es = ES_INT;

    if (g_tok == TK_NUM) {
        cg_mov_ri(RAX, (u64)g_ival);
        next();
        return;
    }
    if (g_tok == TK_STR) {
        cg_addr_of_data((u32)g_ival);
        g_es = ES_CHAR;
        next();
        return;
    }
    if (punct("(")) {
        next();
        expr();
        expect(")");
        return;
    }
    if (g_tok == TK_ID) {
        struct sym* sv;
        char nm[SYM_NAME + 1];
        strncpy(nm, g_id, SYM_NAME);
        nm[SYM_NAME] = 0;

        if (kw("true"))  { cg_mov_ri(RAX, 1); next(); return; }
        if (kw("false")) { cg_mov_ri(RAX, 0); next(); return; }

        next();
        if (punct("(")) {
            /* ---- 函数调用 ---- */
            int nargs = 0;
            struct sym* fn;

            if (strcmp(nm, "__syscall") == 0) {
                int n = 0, i;
                next();
                if (!punct(")")) {
                    for (;;) {
                        if (n >= 4) err("__syscall takes 4 arguments");
                        expr();
                        cg_push(RAX);
                        ++n;
                        if (punct(",")) { next(); continue; }
                        break;
                    }
                }
                expect(")");
                /* 逆序弹出：a3->rdx a2->rsi a1->rdi a0->rax */
                for (i = n - 1; i >= 0; --i) {
                    int reg = (i == 0) ? RAX
                            : (i == 1) ? RDI
                            : (i == 2) ? RSI : RDX;
                    cg_pop(reg);
                }
                cg_syscall();
                return;
            }

            fn = func_get(nm);
            next();
            if (!punct(")")) {
                for (;;) {
                    if (nargs >= 6) err("too many arguments (max 6)");
                    expr();
                    cg_push(RAX);
                    ++nargs;
                    if (punct(",")) { next(); continue; }
                    break;
                }
            }
            expect(")");
            {
                int k;
                for (k = nargs - 1; k >= 0; --k) cg_pop(PARAM_REG[k]);
            }
            cg_call_rel((u32)(fn - g_funcs));
            return;
        }

        /* ---- 变量 ---- */
        sv = loc_find(nm);
        if (!sv) sv = glob_find(nm);
        if (sv) {
            if (sv->count) {            /* 数组名：值就是首地址 */
                if (sv->kind == SK_LOCAL) gen_local_addr(sv->off);
                else                      cg_addr_of_data((u32)sv->off);
                g_es = sym_es(sv);
                return;
            }
            if (sv->kind == SK_LOCAL) gen_local_addr(sv->off);
            else                      cg_addr_of_data((u32)sv->off);
            g_es = sym_es(sv);
            if (is_assign_op() || punct("++") || punct("--")) {
                g_lv = 1;
                g_lv_char = (u8)sym_byte(sv);
                return;
            }
            load_value(sym_byte(sv));
            return;
        }
        if (func_find(nm)) err("function used without parentheses");
        {
            char b[64];
            snprintf(b, sizeof(b), "unknown identifier '%s'", nm);
            err(b);
        }
    }
    err("unexpected token in expression");
}

/* 后缀：下标、后置 ++/-- */
static void postfix(void)
{
    primary();

    while (punct("[")) {
        /* 元素宽度必须在求值下标之前抓下来：下标表达式自己会改写 g_es
           （例如 s[n] 里的 n 是 int，会把 g_es 变成 8）。 */
        int es = g_es;
        next();
        cg_push(RAX);                   /* 基地址 */
        expr();
        expect("]");
        if (es != 1) {
            cg_mov_ri(RCX, (u64)es);
            cg_imul(RAX, RCX);
        }
        cg_pop(RCX);
        cg_alu(0x01, RAX, RCX);         /* rax = base + index*es */
        g_es = es;
        g_lv = 0;
        if (is_assign_op() || punct("++") || punct("--")) {
            g_lv = 1;
            g_lv_char = (es == ES_CHAR);
        } else {
            load_value(es == ES_CHAR);
        }
    }

    if (punct("++") || punct("--")) {
        int up = punct("++");
        int ch = g_lv_char;
        if (!g_lv) err("++/-- needs a variable");
        next();
        cg_mov_rr(RCX, RAX);            /* RCX = 地址 */
        if (ch) cg_movzx8(RAX, RCX, 0);
        else    cg_mov_rm(RAX, RCX, 0);
        cg_push(RAX);                   /* 旧值作后置结果 */
        cg_mov_ri(RDX, 1);
        if (up) cg_alu(0x01, RAX, RDX);
        else    cg_alu(0x29, RAX, RDX);
        if (ch) cg_mov_mr8(RCX, 0, RAX);
        else    cg_mov_mr(RCX, 0, RAX);
        cg_pop(RAX);
        g_lv = 0;
    }
}

static void unary(void)
{
    if (punct("-")) {
        next();
        unary();
        cg_neg(RAX);
        return;
    }
    if (punct("+")) { next(); unary(); return; }
    if (punct("!")) {
        next();
        unary();
        cg_test(RAX, RAX);
        cg_setcc(0x4);
        cg_movzx_rax_al();
        return;
    }
    if (punct("~")) {
        next();
        unary();
        cg_not(RAX);
        return;
    }
    if (punct("&")) {
        next();
        unary();
        if (!g_lv) err("'&' needs a variable");
        g_lv = 0;
        return;                          /* 地址已经在 RAX 里 */
    }
    if (punct("*")) err("pointer dereference is not supported (use p[i])");
    if (punct("++") || punct("--")) {
        int up = punct("++");
        int ch;
        next();
        unary();
        if (!g_lv) err("++/-- needs a variable");
        ch = g_lv_char;
        cg_mov_rr(RCX, RAX);
        if (ch) cg_movzx8(RAX, RCX, 0);
        else    cg_mov_rm(RAX, RCX, 0);
        cg_mov_ri(RDX, 1);
        if (up) cg_alu(0x01, RAX, RDX);
        else    cg_alu(0x29, RAX, RDX);
        if (ch) cg_mov_mr8(RCX, 0, RAX);
        else    cg_mov_mr(RCX, 0, RAX);
        g_lv = 0;
        return;
    }
    postfix();
}

static void mul_expr(void)
{
    unary();
    for (;;) {
        if (punct("*")) {
            next();
            cg_push(RAX);
            unary();
            cg_mov_rr(RSI, RAX);
            cg_pop(RAX);
            cg_imul(RAX, RSI);
        } else if (punct("/") || punct("%")) {
            int is_mod = punct("%");
            next();
            cg_push(RAX);
            unary();
            cg_mov_rr(RSI, RAX);
            cg_pop(RAX);
            cg_cqo();
            cg_idiv(RSI);
            if (is_mod) cg_mov_rr(RAX, RDX);
        } else return;
        g_lv = 0;
    }
}

static void add_expr(void)
{
    mul_expr();
    for (;;) {
        if (punct("+")) {
            next();
            cg_push(RAX);
            mul_expr();
            cg_mov_rr(RSI, RAX);
            cg_pop(RAX);
            cg_alu(0x01, RAX, RSI);
        } else if (punct("-")) {
            next();
            cg_push(RAX);
            mul_expr();
            cg_mov_rr(RSI, RAX);
            cg_pop(RAX);
            cg_alu(0x29, RAX, RSI);
        } else return;
        g_lv = 0;
    }
}

static void shift_expr(void)
{
    add_expr();
    for (;;) {
        int left;
        if (punct("<<")) left = 1;
        else if (punct(">>")) left = 0;
        else return;
        next();
        cg_push(RAX);
        add_expr();
        cg_mov_rr(RCX, RAX);
        cg_pop(RAX);
        if (left) cg_shl_cl(RAX);
        else      cg_sar_cl(RAX);
        g_lv = 0;
    }
}

static void rel_expr(void)
{
    shift_expr();
    for (;;) {
        int cc;
        if      (punct("<"))  cc = 0xC;
        else if (punct(">"))  cc = 0xF;
        else if (punct("<=")) cc = 0xE;
        else if (punct(">=")) cc = 0xD;
        else return;
        next();
        cg_push(RAX);
        shift_expr();
        cg_mov_rr(RCX, RAX);
        cg_pop(RAX);
        cg_alu(0x39, RAX, RCX);         /* cmp rax, rcx */
        cg_setcc(cc);
        cg_movzx_rax_al();
        g_lv = 0;
    }
}

static void eq_expr(void)
{
    rel_expr();
    for (;;) {
        int cc;
        if      (punct("==")) cc = 0x4;
        else if (punct("!=")) cc = 0x5;
        else return;
        next();
        cg_push(RAX);
        rel_expr();
        cg_mov_rr(RCX, RAX);
        cg_pop(RAX);
        cg_alu(0x39, RAX, RCX);
        cg_setcc(cc);
        cg_movzx_rax_al();
        g_lv = 0;
    }
}

static void band_expr(void)
{
    eq_expr();
    while (punct("&")) {
        next();
        cg_push(RAX);
        eq_expr();
        cg_mov_rr(RSI, RAX);
        cg_pop(RAX);
        cg_alu(0x21, RAX, RSI);
        g_lv = 0;
    }
}

static void bxor_expr(void)
{
    band_expr();
    while (punct("^")) {
        next();
        cg_push(RAX);
        band_expr();
        cg_mov_rr(RSI, RAX);
        cg_pop(RAX);
        cg_alu(0x31, RAX, RSI);
        g_lv = 0;
    }
}

static void bor_expr(void)
{
    bxor_expr();
    while (punct("|")) {
        next();
        cg_push(RAX);
        bxor_expr();
        cg_mov_rr(RSI, RAX);
        cg_pop(RAX);
        cg_alu(0x09, RAX, RSI);
        g_lv = 0;
    }
}

/* && ：两侧都为真才是 1，任一侧为假直接跳到最后写 0 */
static void land_expr(void)
{
    bor_expr();
    while (punct("&&")) {
        u32 jf1, jf2, jdone;
        next();
        cg_test(RAX, RAX);
        jf1 = cg_jcc(0x4);
        bor_expr();
        cg_test(RAX, RAX);
        jf2 = cg_jcc(0x4);
        cg_mov_ri(RAX, 1);
        jdone = cg_jmp();
        cg_patch(jf1, g_cn);
        cg_patch(jf2, g_cn);
        cg_mov_ri(RAX, 0);
        cg_patch(jdone, g_cn);
        g_lv = 0;
    }
}

/* || ：任一侧为真就是 1 */
static void lor_expr(void)
{
    land_expr();
    while (punct("||")) {
        u32 jt1, jt2, jdone;
        next();
        cg_test(RAX, RAX);
        jt1 = cg_jcc(0x5);
        land_expr();
        cg_test(RAX, RAX);
        jt2 = cg_jcc(0x5);
        cg_mov_ri(RAX, 0);
        jdone = cg_jmp();
        cg_patch(jt1, g_cn);
        cg_patch(jt2, g_cn);
        cg_mov_ri(RAX, 1);
        cg_patch(jdone, g_cn);
        g_lv = 0;
    }
}

/* 赋值：右结合 */
static void assign_expr(void)
{
    int lv, lvch;
    int op = 0;                         /* 0 '=' 1 '+=' 2 '-=' 3 '*=' 4 '/=' 5 '%=' */

    lor_expr();
    if (!is_assign_op()) return;

    lv = g_lv;
    lvch = g_lv_char;
    if (!lv) err("left side of '=' is not assignable");

    if (punct("+=")) op = 1;
    else if (punct("-=")) op = 2;
    else if (punct("*=")) op = 3;
    else if (punct("/=")) op = 4;
    else if (punct("%=")) op = 5;

    cg_push(RAX);                       /* 保存左值地址 */
    if (op) {
        cg_mov_rr(RCX, RAX);
        if (lvch) cg_movzx8(RAX, RCX, 0);
        else      cg_mov_rm(RAX, RCX, 0);
        cg_push(RAX);                   /* 旧值 */
    }
    next();
    assign_expr();                      /* 右结合递归 */

    if (op) {
        cg_mov_rr(RSI, RAX);
        cg_pop(RAX);
        switch (op) {
        case 1: cg_alu(0x01, RAX, RSI); break;
        case 2: cg_alu(0x29, RAX, RSI); break;
        case 3: cg_imul(RAX, RSI); break;
        case 4: cg_cqo(); cg_idiv(RSI); break;
        case 5: cg_cqo(); cg_idiv(RSI); cg_mov_rr(RAX, RDX); break;
        default: break;
        }
    }
    cg_pop(RCX);                        /* 左值地址 */
    if (lvch) cg_mov_mr8(RCX, 0, RAX);  /* char 元素：只写 1 字节 */
    else      cg_mov_mr(RCX, 0, RAX);
    g_lv = 0;
}

static void expr(void)
{
    assign_expr();
}

/* ============================================================
 * 八、语句代码生成
 * ============================================================ */
static int is_type_tok(void)
{
    if (g_tok != TK_ID) return 0;
    return kw("int") || kw("long") || kw("char") || kw("void") || kw("bool")
        || kw("unsigned") || kw("signed");
}

/* 解析类型，返回 {is_char, is_ptr, is_void} */
static void parse_type(int* pchar, int* pptr, int* pvoid)
{
    *pchar = 0; *pptr = 0; *pvoid = 0;
    if (kw("char")) *pchar = 1;
    else if (kw("void")) *pvoid = 1;
    else if (kw("int") || kw("long") || kw("bool")
             || kw("unsigned") || kw("signed")) { }
    else err("expected a type name");
    next();
    if (kw("int") || kw("long")) next();        /* unsigned int 之类 */
    if (punct("*")) { *pptr = 1; next(); }
    if (punct("*")) {
        char b[80];
        snprintf(b, sizeof(b), "only one level of pointer is supported (after '%s')",
                 g_id);
        err(b);
    }
}

static void local_decl(int is_char, int is_ptr, int is_void)
{
    for (;;) {
        struct sym* sv;
        char nm[SYM_NAME + 1];
        int count = 0;

        if (g_tok != TK_ID) err("expected a variable name");
        strncpy(nm, g_id, SYM_NAME);
        nm[SYM_NAME] = 0;
        next();

        if (punct("[")) {
            next();
            if (g_tok != TK_NUM) err("array size must be a constant");
            count = (int)g_ival;
            next();
            expect("]");
        }
        if (loc_find(nm)) {
            char b[64];
            snprintf(b, sizeof(b), "'%s' redeclared", nm);
            err(b);
        }
        if (g_nlocs >= MAX_LOCALS) err("too many local variables");
        if (is_void) err("cannot declare a void variable");

        sv = &g_locs[g_nlocs++];
        memset(sv, 0, sizeof(*sv));
        strncpy(sv->name, nm, SYM_NAME - 1);
        sv->kind = SK_LOCAL;
        sv->is_char = (u8)(is_char ? 1 : 0);
        sv->is_ptr = (u8)(is_ptr ? 1 : 0);
        sv->count = (u16)count;

        {
            int es = sv->is_char ? 1 : 8;
            int bytes;
            if (count <= 0) bytes = 8;
            else bytes = (count * es + 7) & ~7;
            g_frame += bytes;
            sv->off = -g_frame;
        }

        if (punct("=")) {
            next();
            expr();
            if (sv->count) err("array cannot be initialized here");
            cg_lea(RCX, RBP, sv->off);
            cg_mov_mr(RCX, 0, RAX);
        }
        if (punct(",")) { next(); continue; }
        break;
    }
    expect(";");
}

static void push_loop(void)
{
    if (g_depth >= LOOP_DEPTH) err("loops nested too deeply");
    ++g_depth;
    g_brk_n[g_depth - 1] = 0;
    g_cnt_n[g_depth - 1] = 0;
    g_cnt_target[g_depth - 1] = 0;
}

static void pop_loop(void)
{
    int i, d = g_depth - 1;
    for (i = 0; i < g_brk_n[d]; ++i) cg_patch(g_brk_at[d][i], g_cn);
    for (i = 0; i < g_cnt_n[d]; ++i) cg_patch(g_cnt_at[d][i], g_cnt_target[d]);
    --g_depth;
}

static void add_break(u32 at)
{
    int d = g_depth - 1;
    if (d < 0) err("break outside a loop");
    if (g_brk_n[d] < BRK_MAX) g_brk_at[d][g_brk_n[d]++] = at;
}

static void add_continue(u32 at)
{
    int d = g_depth - 1;
    if (d < 0) err("continue outside a loop");
    if (g_cnt_n[d] < BRK_MAX) g_cnt_at[d][g_cnt_n[d]++] = at;
}

static void stmt(void);
static void block(void);

static void block(void)
{
    expect("{");
    while (!punct("}")) {
        if (g_tok == TK_EOF) err("unexpected end of file in block");
        stmt();
    }
    next();
}

static void stmt(void)
{
    if (punct("{")) { block(); return; }
    if (punct(";")) { next(); return; }

    if (g_tok == TK_ID) {
        if (kw("if")) {
            u32 jf, je = 0;
            next();
            expect("(");
            expr();
            expect(")");
            cg_test(RAX, RAX);
            jf = cg_jcc(0x4);
            stmt();
            if (kw("else")) {
                next();
                je = cg_jmp();
                cg_patch(jf, g_cn);
                stmt();
                cg_patch(je, g_cn);
            } else {
                cg_patch(jf, g_cn);
            }
            return;
        }
        if (kw("while")) {
            u32 lcond, jf;
            next();
            expect("(");
            lcond = g_cn;
            expr();
            expect(")");
            cg_test(RAX, RAX);
            jf = cg_jcc(0x4);
            push_loop();
            g_cnt_target[g_depth - 1] = lcond;
            stmt();
            cg_patch(cg_jmp(), lcond);
            cg_patch(jf, g_cn);
            pop_loop();
            return;
        }
        if (kw("do")) {
            u32 lbody, jt;
            next();
            lbody = g_cn;
            push_loop();
            g_cnt_target[g_depth - 1] = g_cn;   /* continue 跳到条件处 */
            stmt();
            if (!kw("while")) err("expected 'while' after do-body");
            next();
            expect("(");
            g_cnt_target[g_depth - 1] = g_cn;
            expr();
            expect(")");
            expect(";");
            cg_test(RAX, RAX);
            jt = cg_jcc(0x5);
            cg_patch(jt, lbody);
            pop_loop();
            return;
        }
        if (kw("for")) {
            u32 lcond, lstep, lbody, jf = 0, skip;
            next();
            expect("(");
            if (punct(";")) {
                next();
            } else if (is_type_tok()) {
                int c, p, v;
                parse_type(&c, &p, &v);
                local_decl(c, p, v);        /* 自己吃掉 ';' */
            } else {
                expr();
                expect(";");
            }
            /* 布局：
             *   Lcond: <cond> jz Lend ; jmp Lbody
             *   Lstep: <step> ; jmp Lcond
             *   Lbody: <body> ; jmp Lstep
             *   Lend:
             * 这样即使 step 在源码里写在条件之后，也只需先发射、
             * 再用一条跳过它的 jmp 把执行流引到循环体。 */
            lcond = g_cn;
            if (punct(";")) {
                next();
            } else {
                expr();
                expect(";");
                cg_test(RAX, RAX);
                jf = cg_jcc(0x4);
            }
            skip = cg_jmp();
            lstep = g_cn;
            push_loop();
            g_cnt_target[g_depth - 1] = lstep;
            if (!punct(")")) expr();
            expect(")");
            cg_patch(cg_jmp(), lcond);
            lbody = g_cn;
            cg_patch(skip, lbody);
            stmt();
            cg_patch(cg_jmp(), lstep);
            if (jf) cg_patch(jf, g_cn);
            pop_loop();
            return;
        }
        if (kw("return")) {
            next();
            if (!punct(";")) {
                if (g_ret_void) err("void function cannot return a value");
                expr();
            } else if (!g_ret_void) {
                cg_mov_ri(RAX, 0);
            }
            expect(";");
            if (g_ret_n < 64) g_ret_at[g_ret_n++] = cg_jmp();
            return;
        }
        if (kw("break")) {
            next();
            expect(";");
            add_break(cg_jmp());
            return;
        }
        if (kw("continue")) {
            next();
            expect(";");
            add_continue(cg_jmp());
            return;
        }
        if (is_type_tok()) {
            int c, p, v;
            parse_type(&c, &p, &v);
            local_decl(c, p, v);
            return;
        }
    }

    expr();
    expect(";");
}

/* ============================================================
 * 九、函数
 * ============================================================ */
static void func_def(struct sym* fn, int is_char, int is_ptr, int is_void)
{
    u32 frame_at, start;

    /* 原型（`int f(void);`）不产生任何代码：先照常生成，遇到 ';' 再回滚 */
    start = g_cn;
    if (!fn->defined) {          /* 已定义的函数不能被后来的原型覆盖地址 */
        fn->is_void = (u8)is_void;
        fn->is_char = (u8)is_char;
        fn->off = (i32)start;
    }

    g_nlocs = 0;
    g_frame = 0;
    g_ret_void = is_void;
    g_ret_n = 0;

    c1(0x55);                               /* push rbp */
    cg_mov_rr(RBP, RSP);                    /* mov rbp, rsp */
    frame_at = cg_sub_rsp(0);               /* sub rsp, <稍后回填> */

    /* 形参 */
    next();                                 /* 吃掉 '(' */
    if (punct(")")) {
        /* 无形参 */
    } else if (kw("void") && 1) {
        next();                             /* (void) */
    } else {
        int np = 0;
        for (;;) {
            int c, p, v;
            struct sym* sv;
            char nm[SYM_NAME + 1];
            int count = 0;

            if (!is_type_tok()) err("expected a parameter type");
            parse_type(&c, &p, &v);
            if (g_tok != TK_ID) err("expected a parameter name");
            strncpy(nm, g_id, SYM_NAME);
            nm[SYM_NAME] = 0;
            next();
            if (punct("[")) {               /* int a[] 当指针处理 */
                next();
                expect("]");
                count = 1;
            }
            if (np >= 6) err("more than 6 parameters");
            if (g_nlocs >= MAX_LOCALS) err("too many locals");
            sv = &g_locs[g_nlocs++];
            memset(sv, 0, sizeof(*sv));
            strncpy(sv->name, nm, SYM_NAME - 1);
            sv->kind = SK_LOCAL;
            sv->is_char = (u8)(c ? 1 : 0);
            sv->is_ptr = (u8)((p || count) ? 1 : 0);
            sv->count = 0;
            g_frame += 8;
            sv->off = -g_frame;
            cg_mov_mr(RBP, sv->off, PARAM_REG[np]);
            ++np;
            if (punct(",")) { next(); continue; }
            break;
        }
    }
    expect(")");

    if (punct(";")) {                       /* 原型：回到调用前的代码位置 */
        next();
        g_cn = start;
        g_nlocs = 0;
        if (!fn->defined) fn->off = -1;
        return;
    }

    if (fn->defined) {
        char b[64];
        snprintf(b, sizeof(b), "'%s' redefined", fn->name);
        err(b);
    }
    fn->defined = 1;

    block();

    /* 收尾 */
    start = g_cn;
    {
        int i;
        for (i = 0; i < g_ret_n; ++i) cg_patch(g_ret_at[i], start);
    }
    cg_leave();
    cg_ret();

    {
        u32 fsz = (u32)((g_frame + 15) & ~15);
        if (fsz == 0) fsz = 16;
        cg_patch32(frame_at, fsz);
    }
}

/* ============================================================
 * 十、顶层
 * ============================================================ */
static void global_decl(int is_char, int is_ptr, int is_void)
{
    for (;;) {
        struct sym* sv;
        char nm[SYM_NAME + 1];
        int count = 0;

        if (g_tok != TK_ID) err("expected a name");
        strncpy(nm, g_id, SYM_NAME);
        nm[SYM_NAME] = 0;
        next();

        if (punct("[")) {
            next();
            if (g_tok != TK_NUM) err("array size must be a constant");
            count = (int)g_ival;
            next();
            expect("]");
        }
        if (glob_find(nm)) {
            char b[64];
            snprintf(b, sizeof(b), "global '%s' redefined", nm);
            err(b);
        }
        if (g_nglobs >= MAX_GLOBS) err("too many globals");
        if (is_void) err("cannot declare a void variable");

        sv = &g_globs[g_nglobs++];
        memset(sv, 0, sizeof(*sv));
        strncpy(sv->name, nm, SYM_NAME - 1);
        sv->kind = SK_GLOBAL;
        sv->is_char = (u8)(is_char ? 1 : 0);
        sv->is_ptr = (u8)(is_ptr ? 1 : 0);
        sv->count = (u16)count;
        {
            int es = sv->is_char ? 1 : 8;
            u32 bytes = count > 0 ? (u32)(count * es) : 8u;
            sv->off = (i32)data_alloc(bytes);
        }
        if (punct("=")) {
            if (count) err("global array cannot be initialized");
            next();
            if (g_tok != TK_NUM) err("global initializer must be a constant");
            {
                u64 v = (u64)g_ival;
                u32 k;
                for (k = 0; k < 8; ++k)
                    g_data[(u32)sv->off + k] = (u8)((v >> (k * 8)) & 0xFF);
            }
            next();
        }
        if (punct(",")) { next(); continue; }
        break;
    }
    expect(";");
}

static void top_level(void)
{
    lex_next();
    while (g_tok != TK_EOF) {
        int is_char, is_ptr, is_void;
        char nm[SYM_NAME + 1];

        if (punct(";")) { next(); continue; }
        if (!is_type_tok()) {
            char b[96];
            snprintf(b, sizeof(b), "expected a declaration, got tok=%d '%s' punct='%s'",
                     (int)g_tok, g_id, g_punct);
            err(b);
        }

        parse_type(&is_char, &is_ptr, &is_void);
        if (g_tok != TK_ID) err("expected a name");
        strncpy(nm, g_id, SYM_NAME);
        nm[SYM_NAME] = 0;
        next();

        if (punct("(")) {
            func_def(func_get(nm), is_char, is_ptr, is_void);
        } else {
            /* 全局变量：把名字放回词法器上下文不方便，这里直接处理首个名字 */
            struct sym* sv;
            int count = 0;
            if (punct("[")) {
                next();
                if (g_tok != TK_NUM) err("array size must be a constant");
                count = (int)g_ival;
                next();
                expect("]");
            }
            if (glob_find(nm)) {
                char b[64];
                snprintf(b, sizeof(b), "global '%s' redefined", nm);
                err(b);
            }
            if (g_nglobs >= MAX_GLOBS) err("too many globals");
            if (is_void) err("cannot declare a void variable");
            sv = &g_globs[g_nglobs++];
            memset(sv, 0, sizeof(*sv));
            strncpy(sv->name, nm, SYM_NAME - 1);
            sv->kind = SK_GLOBAL;
            sv->is_char = (u8)(is_char ? 1 : 0);
            sv->count = (u16)count;
            {
                int es = sv->is_char ? 1 : 8;
                u32 bytes = count > 0 ? (u32)(count * es) : 8u;
                sv->off = (i32)data_alloc(bytes);
            }
            if (punct("=")) {
                if (count) err("global array cannot be initialized");
                next();
                if (g_tok != TK_NUM) err("global initializer must be a constant");
                {
                    u64 v = (u64)g_ival;
                    u32 k;
                    for (k = 0; k < 8; ++k)
                        g_data[(u32)sv->off + k] = (u8)((v >> (k * 8)) & 0xFF);
                }
                next();
            }
            if (punct(",")) { next(); global_decl(is_char, 0, 0); }
            else expect(";");
        }
    }
}

/* ============================================================
 * 十一、PE32+ 打包
 * ============================================================ */
static void put32(u8* p, u32 v)
{
    p[0] = (u8)(v & 0xFF); p[1] = (u8)((v >> 8) & 0xFF);
    p[2] = (u8)((v >> 16) & 0xFF); p[3] = (u8)((v >> 24) & 0xFF);
}

static void put16(u8* p, u16 v)
{
    p[0] = (u8)(v & 0xFF); p[1] = (u8)((v >> 8) & 0xFF);
}

static void put64(u8* p, u64 v)
{
    put32(p, (u32)(v & 0xFFFFFFFFu));
    put32(p + 4, (u32)((v >> 32) & 0xFFFFFFFFu));
}

static u32 build_pe(u8* out, const u8* sect, u32 sectsz, u32 entry_rva)
{
    u32 hdr = 0x200;
    u32 rawsz = (sectsz + 0x1FF) & ~0x1FFu;
    u32 imgsz = (SECT_RVA + ((sectsz + 0xFFF) & ~0xFFFu));
    u8* opt;

    memset(out, 0, hdr + rawsz);
    out[0] = 'M'; out[1] = 'Z';
    put32(out + 0x3C, 0x80);

    out[0x80] = 'P'; out[0x81] = 'E';
    put16(out + 0x84, 0x8664);            /* Machine = x86-64 */
    put16(out + 0x86, 1);                 /* NumberOfSections */
    put16(out + 0x94, 0xF0);              /* SizeOfOptionalHeader (PE32+ = 240) */
    put16(out + 0x96, 0x0022);            /* EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE */

    opt = out + 0x98;
    put16(opt + 0, 0x20B);                /* PE32+ */
    put32(opt + 4, rawsz);                /* SizeOfCode */
    put32(opt + 16, entry_rva);           /* AddressOfEntryPoint */
    put32(opt + 20, SECT_RVA);            /* BaseOfCode */
    put64(opt + 24, IMAGE_BASE);          /* ImageBase */
    put32(opt + 32, 0x1000);              /* SectionAlignment */
    put32(opt + 36, 0x200);               /* FileAlignment */
    put16(opt + 40, 6);                   /* MajorOperatingSystemVersion */
    put16(opt + 48, 6);                   /* MajorSubsystemVersion */
    put32(opt + 56, imgsz);               /* SizeOfImage */
    put32(opt + 60, hdr);                 /* SizeOfHeaders */
    put16(opt + 68, 10);                  /* Subsystem = EFI_APPLICATION */
    put64(opt + 72, 0x100000);            /* SizeOfStackReserve */
    put64(opt + 80, 0x1000);              /* SizeOfStackCommit */
    put64(opt + 88, 0x100000);            /* SizeOfHeapReserve */
    put64(opt + 96, 0x1000);              /* SizeOfHeapCommit */
    put32(opt + 108, 0);                  /* NumberOfRvaAndSizes = 0 */

    {
        u8* s = out + 0x98 + 0xF0;
        s[0] = '.'; s[1] = 't'; s[2] = 'e'; s[3] = 'x'; s[4] = 't';
        put32(s + 8, sectsz);             /* VirtualSize */
        put32(s + 12, SECT_RVA);          /* VirtualAddress */
        put32(s + 16, rawsz);             /* SizeOfRawData */
        put32(s + 20, hdr);               /* PointerToRawData */
        put32(s + 36, 0xE0000020);        /* CODE | EXECUTE | READ | WRITE */
    }

    memcpy(out + hdr, sect, sectsz);
    return hdr + rawsz;
}

/* ELF64 静态可执行：Linux 下 ./a.out 直接跑。
 * 文件头 + 2 个 PT_LOAD（代码 R|X、数据 R|W），虚拟地址连续，
 * 所以代码里那些 rip 相对寻址（lea rax,[rip+disp32]）不用改。 */
static u32 build_elf64(u8* out, const u8* sect, u32 code_sz, u32 data_sz, u32 entry_rva)
{
    u32 hdr = 0x1000;
    u32 nph = data_sz ? 2 : 1;
    u8* ph;

    memset(out, 0, hdr);
    out[0] = 0x7F; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
    out[4] = 2;                    /* ELFCLASS64 */
    out[5] = 1;                    /* ELFDATA2LSB */
    out[6] = 1;                    /* EV_CURRENT */
    put16(out + 0x10, 2);          /* ET_EXEC */
    put16(out + 0x12, 62);         /* EM_X86_64 */
    put32(out + 0x14, 1);          /* e_version */
    put64(out + 0x18, IMAGE_BASE + (u64)entry_rva);   /* e_entry */
    put64(out + 0x20, 64);         /* e_phoff */
    put16(out + 0x34, 64);         /* e_ehsize */
    put16(out + 0x36, 56);         /* e_phentsize */
    put16(out + 0x38, (u16)nph);

    ph = out + 64;
    put32(ph + 0x00, 1);           /* PT_LOAD */
    put32(ph + 0x04, 5);           /* PF_R | PF_X */
    put64(ph + 0x08, (u64)hdr);    /* p_offset */
    put64(ph + 0x10, IMAGE_BASE + SECT_RVA);            /* p_vaddr */
    put64(ph + 0x18, IMAGE_BASE + SECT_RVA);            /* p_paddr */
    put64(ph + 0x20, (u64)code_sz);                    /* p_filesz */
    put64(ph + 0x28, (u64)code_sz);                    /* p_memsz */
    put64(ph + 0x30, 0x1000);                          /* p_align */

    if (nph == 2) {
        ph += 56;
        put32(ph + 0x00, 1);       /* PT_LOAD */
        put32(ph + 0x04, 6);       /* PF_R | PF_W */
        put64(ph + 0x08, (u64)hdr + (u64)code_sz);
        put64(ph + 0x10, IMAGE_BASE + SECT_RVA + (u64)code_sz);
        put64(ph + 0x18, IMAGE_BASE + SECT_RVA + (u64)code_sz);
        put64(ph + 0x20, (u64)data_sz);
        put64(ph + 0x28, (u64)data_sz);
        put64(ph + 0x30, 0x1000);
    }

    memcpy(out + hdr, sect, code_sz + data_sz);
    return hdr + code_sz + data_sz;
}

/* ============================================================
 * 十二、编译驱动
 * ============================================================ */
/*
 * 内嵌运行时：用 st++ 自己编译，所以只要编译器能编译真实程序，
 * 运行时就不会是「手写机器码」那种高风险代码。
 * __syscall(n,a,b,c) 是编译器内建：rax=n, rdi=a, rsi=b, rdx=c, int 0x80。
 */
static const char* RUNTIME_SRC =
    "int  __len(char* s) { int n = 0; while (s[n] != 0) n = n + 1; return n; }\n"
    "char __ch[1];\n"
    "void putchar(int c) { __ch[0] = c; __syscall(1, 1, __ch, 1); }\n"
    "void print(char* s) { __syscall(1, 1, s, __len(s)); }\n"
    "void println(char* s) { print(s); putchar('\\n'); }\n"
    "void putint(int v) {\n"
    "  if (v < 0) { putchar('-'); v = 0 - v; }\n"
    "  if (v == 0) { putchar('0'); return; }\n"
    "  int d = 1;\n"
    "  while (d <= v / 10) d = d * 10;\n"
    "  while (d > 0) { putchar(v / d + '0'); v = v - (v / d) * d; d = d / 10; }\n"
    "}\n"
    "int  getchar(void) { __syscall(0, 0, __ch, 1); return __ch[0]; }\n"
    "void exit(int c) { __syscall(60, c, 0, 0); }\n"
    "int  main(void);\n"
    "void __start(void) { exit(main()); }\n";

/* 回填 RIP 相对位移。因为 site 与 target 都在同一个节内，
   只要写「节内偏移差」就够了，与映像加载基址无关。 */
static void resolve_fixups(u32 data_base)
{
    int i;
    for (i = 0; i < g_nfix; ++i) {
        i64 target;
        i64 rel;
        u32 at = g_fix[i].at;
        if (g_fix[i].kind == FIX_DATA) {
            target = (i64)data_base + (i64)g_fix[i].val;
        } else {
            struct sym* fn = &g_funcs[g_fix[i].val];
            if (fn->off < 0) {
                char b[80];
                snprintf(b, sizeof(b), "function '%s' is declared but never defined",
                         fn->name);
                err(b);
            }
            target = (i64)fn->off;
        }
        rel = target - (i64)(at + 4);
        g_code[at + 0] = (u8)(rel & 0xFF);
        g_code[at + 1] = (u8)((rel >> 8) & 0xFF);
        g_code[at + 2] = (u8)((rel >> 16) & 0xFF);
        g_code[at + 3] = (u8)((rel >> 24) & 0xFF);
    }
}

/* 默认输出名：把源文件的扩展名换掉。
 * ELF 目标干脆不要扩展名（Linux 习惯，直接 ./hello），PE 目标换成 .EFI。 */
static void out_name_from(const char* src, char* out, u32 cap, int want_efi)
{
    u32 i = 0, dot = 0xFFFFFFFFu, slash = 0xFFFFFFFFu;
    while (src[i] && i + 1 < cap) {
        out[i] = src[i];
        if (src[i] == '.') dot = i;
        if (src[i] == '\\' || src[i] == '/') slash = i;
        ++i;
    }
    if (dot == 0xFFFFFFFFu || dot < slash) dot = i;
    out[dot] = 0;
    if (want_efi) {
        u32 k = 0;
        while (k < 4 && dot + k < cap - 1) { out[dot + k] = ".EFI"[k]; ++k; }
        out[dot + k] = 0;
    }
}

#ifdef STPP_HOST
int stpp_main(void)
#else
int main(void)
#endif
{
    static u8 g_pe[120 * 1024];
    char srcpath[64];
    char outpath[64];
    int have_src = 0;
    int argi;
    int show_asm = 0;
    u32 data_base, sectsz, entry_rva, pe_len;
    struct sym* entry_fn;
    char num[24];

    memset(g_code, 0, sizeof(g_code));
    memset(g_data, 0, sizeof(g_data));
    memset(g_funcs, 0, sizeof(g_funcs));
    memset(g_globs, 0, sizeof(g_globs));

    /* ---- 命令行 ---- */
    srcpath[0] = 0;
    outpath[0] = 0;
    for (argi = 0; argi < st_argc(); ++argi) {
        const char* a = st_argv(argi);
        if (strcmp(a, "-o") == 0 && argi + 1 < st_argc()) {
            const char* o = st_argv(++argi);
            u32 k = 0;
            while (o[k] && k + 1 < sizeof(outpath)) { outpath[k] = o[k]; ++k; }
            outpath[k] = 0;
        } else if (strcmp(a, "-S") == 0) {
            show_asm = 1;
        } else if (strcmp(a, "--efi") == 0) {
            g_target = TGT_PE;
        } else if (strcmp(a, "--elf") == 0) {
            g_target = TGT_ELF;
        } else if (strcmp(a, "--host-ud2") == 0) {
            g_ud2_syscall = 1;
        } else if (a[0] == '-') {
            st_print("st++: unknown option ");
            st_print(a);
            st_print("\n");
        } else if (!have_src) {
            u32 k = 0;
            while (a[k] && k + 1 < sizeof(srcpath)) { srcpath[k] = a[k]; ++k; }
            srcpath[k] = 0;
            have_src = 1;
        }
    }

    if (!have_src) {
        st_print("st++ - C++ compiler (subset), x86-64\n");
        st_print("usage: STPP <source.cpp> [-o <out>] [-S] [--efi]\n");
        st_print("  default: ELF64 static executable, runs directly on Linux\n");
        st_print("  --efi  : PE32+ EFI application for Strange OS (int 0x80)\n");
        return 1;
    }
    if (!outpath[0]) out_name_from(srcpath, outpath, sizeof(outpath),
                                   g_target == TGT_PE);

    {
        int n = st_read_file(srcpath, g_src, SRC_MAX - 1);
        if (n <= 0) {
            st_print("st++: cannot open ");
            st_print(srcpath);
            st_print("\n");
            return 1;
        }
        g_src[n] = 0;
#ifdef STPP_HOST
        if (getenv("STPP_TRACE"))
            fprintf(stderr, "[stpp] read '%s' n=%d head=%.16s\n", srcpath, n, g_src);
#endif
    }

    /* ---- 先编译内嵌运行时，再编译用户源码 ---- */
    lex_init(RUNTIME_SRC, 1);
    top_level();

    lex_init(g_src, 1);
    top_level();

    /* ---- 回填地址 ----
     * 数据段起点对齐到 4 KiB：ELF 的 PT_LOAD 要按页映射，
     * 代码段和数据段各占整数页，内核加载器就不用处理跨段共享页。 */
    data_base = (g_cn + 0xFFF) & ~0xFFFu;
    resolve_fixups(data_base);

    if (g_nfix >= FIX_MAX) st_print("st++: warning: fixup table full\n");

    /* ---- 拼节内容 ---- */
    {
        static u8 sect[CODE_MAX + DATA_MAX + 0x2000];   /* + 页对齐余量 */
        memset(sect, 0, sizeof(sect));
        memcpy(sect, g_code, g_cn);
        memcpy(sect + data_base, g_data, g_dn);
        sectsz = data_base + g_dn;
        if (sectsz == 0) sectsz = 1;

        entry_fn = func_find("__start");
        if (!entry_fn || entry_fn->off < 0) err("internal: runtime entry missing");
        entry_rva = SECT_RVA + (u32)entry_fn->off;

        if (g_target == TGT_PE)
            pe_len = build_pe(g_pe, sect, sectsz, entry_rva);
        else
            pe_len = build_elf64(g_pe, sect, data_base, g_dn, entry_rva);
    }

    st_write_file(outpath, g_pe, pe_len);

    if (show_asm) {
        st_print("st++: entry RVA 0x");
        st_print(utoa16(entry_rva, num, 0));
        st_print(", code ");
        st_print(utoa10(g_cn, num));
        st_print(" bytes, data ");
        st_print(utoa10(g_dn, num));
        st_print(" bytes\n");
    }
    st_print("st++: ");
    st_print(srcpath);
    st_print(" -> ");
    st_print(outpath);
    st_print("  (");
    st_print(utoa10(pe_len, num));
    st_print(" bytes, ");
    st_print(utoa10(g_nfuncs, num));
    st_print(" functions)\n");
    return 0;
}
