/*
 * proc.c - EFI (PE32+) 可执行文件加载与进程创建
 *
 * 所有用户态组件（控制台驱动、文件系统服务、shell、系统空闲进程，
 * 以及从 FAT 文件系统加载的应用程序）都是 PE32+ EFI_APPLICATION，
 * 由这里映射到各自独立的 ring3 地址空间。
 * 因为每个进程都有自己的页表、且映像基址统一为 0x400000，
 * 不需要处理 PE 基址重定位。
 */
#include "kernel.h"

struct boot_info* g_boot;
struct thread g_threads[MAX_THREADS];
struct thread* g_current;
struct thread* g_idle;
u32 g_endpoint_owner[EP_MAX];
static u32 g_next_tid = 1;

void proc_init(void)
{
    memset(g_threads, 0, sizeof(g_threads));
    memset(g_endpoint_owner, 0, sizeof(g_endpoint_owner));
    g_current = (struct thread*)0;
    g_idle = (struct thread*)0;
    g_next_tid = 1;
}

struct thread* proc_find(u32 tid)
{
    u32 i;
    /* tid 0 是合法的：System Idle Process */
    if (tid > MAX_THREADS) return (struct thread*)0;
    for (i = 0; i < MAX_THREADS; ++i)
        if (g_threads[i].state && g_threads[i].tid == tid)
            return &g_threads[i];
    return (struct thread*)0;
}

const u8* boot_module_data(const char* name, u64* size)
{
    u32 i;
    char up[MOD_NAME_MAX];
    if (!g_boot || !name) return (const u8*)0;
    memset(up, 0, sizeof(up));
    strncpy(up, name, MOD_NAME_MAX - 1);
    str_toupper(up);
    for (i = 0; i < g_boot->module_count && i < MODULE_MAX; ++i) {
        if (strcmp(up, g_boot->modules[i].name) == 0) {
            if (size) *size = g_boot->modules[i].size;
            return (const u8*)(g_boot->phys_base + g_boot->modules[i].offset);
        }
    }
    return (const u8*)0;
}

/*
 * 读取映像的一个字节区间。
 * src == NULL : img 是内核 identity 映射里的 boot module 指针；
 * src != NULL : 从 src 进程地址空间的 uva 处读（用户程序由 VFS 从
 *               FAT 读出后传进来），内核仍然不接触文件系统。
 */
static int img_read(struct thread* src, u64 uva, const u8* img,
                    u64 off, void* dst, u64 len)
{
    if (!len) return 0;
    if (src) return copy_from_user(src, uva + off, dst, len);
    memcpy(dst, img + off, len);
    return 0;
}

/* 用户栈 + 参数页：两种映像格式共用 */
#define ELF_IMAGE_END   0x500000ull      /* 用户栈底：映像不得越过 */
static int stack_and_args(struct thread* t)
{
    u32 i;
    for (i = 0; i < USER_STACK_PAGES; ++i) {
        u64 phys = pmm_alloc();
        if (!phys) return -1;
        vmm_map_user(t->cr3, 0x500000ull + (u64)i * 4096, phys);
    }

    /* 参数页：命令行由调用者拷进来，内核只负责给一页干净的内存 */
    t->args_phys = pmm_alloc();
    if (!t->args_phys) return -1;
    memset((void*)t->args_phys, 0, 4096);
    vmm_map_user(t->cr3, USER_ARGS_BASE, t->args_phys);
    return 0;
}

/* 未解析符号的通用桩：mov eax,0 ; ret
 * 兼容层没实现的导出（Windows CRT 里的一堆内部符号）都指向它，
 * 程序调用到会拿到 0，而不是跳到空地址直接崩。 */
#define PE_STUB_VA  0x1C0010000ull  /* 6 GiB 以上：内核页表在那里才可扩展 */
static const u8 g_pe_stub[] = { 0xB8, 0x00, 0x00, 0x00, 0x00, 0xC3 };

static int pe_setup_stub(struct thread* t)
{
    u64 phys = pmm_alloc();
    if (!phys) return -1;
    memcpy((void*)phys, g_pe_stub, sizeof(g_pe_stub));
    vmm_map_user(t->cr3, PE_STUB_VA, phys);
    return 0;
}

/* ============================================================
 * Win32 兼容层：TEB / PEB
 *
 * Windows 的 CRT 启动代码用 gs 段寄存器访问线程环境块（TEB），
 * 从 gs:0x30 拿到 PEB，再从 PEB 里读 ImageBaseAddress 与
 * ProcessParameters（命令行）。这里给 PE 进程建一份最小的
 * TEB/PEB，并把 IA32_GS_BASE 指到它。
 *
 * 内存布局（一页之内）：
 *   +0x000  TEB
 *   +0x100  RTL_USER_PROCESS_PARAMETERS
 *   +0x200  PEB
 *   +0x400  命令行的 UTF-16 版本
 *   +0x600  程序路径的 UTF-16 版本
 * ============================================================ */
#define TEB_VA       0x1D0000000ull  /* 6 GiB 以上，和 DLL/堆不冲突 */
#define TEB_PARM_OFF 0x100
#define TEB_PEB_OFF  0x200
#define TEB_CMD_OFF  0x400
#define TEB_PATH_OFF 0x600

static void put_u16(u8* p, u16 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8);
}
static void put_u32(u8* p, u32 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static void put_u64(u8* p, u64 v)
{
    put_u32(p, (u32)v); put_u32(p + 4, (u32)(v >> 32));
}

/* ASCII -> UTF-16LE，返回字符数（不含结尾的 NUL） */
static u32 utf16_from_ascii(u16* dst, const char* src, u32 cap)
{
    u32 n = 0;
    if (src) while (src[n] && n + 1 < cap) { dst[n] = (u16)(u8)src[n]; ++n; }
    dst[n] = 0;
    return n;
}

/* 给 PE 进程建 TEB/PEB，并设置线程的 GS 基址 */
static int pe_setup_teb(struct thread* t, u64 image_base, const char* cmdline)
{
    u64 phys = pmm_alloc();
    u8* p;
    u64 peb_va = TEB_VA + TEB_PEB_OFF;
    u64 parm_va = TEB_VA + TEB_PARM_OFF;
    u16* cmd16;
    u16* path16;
    u32 clen, plen;

    if (!phys) return -1;
    memset((void*)phys, 0, 4096);
    p = (u8*)phys;

    cmd16 = (u16*)(phys + TEB_CMD_OFF);
    path16 = (u16*)(phys + TEB_PATH_OFF);
    clen = utf16_from_ascii(cmd16, cmdline, 400);
    plen = utf16_from_ascii(path16, cmdline, 400);

    /* ---- TEB（x64 布局）---- */
    put_u64(p + 0x00, TEB_VA);            /* ExceptionList = 自身 */
    put_u64(p + 0x08, USER_STACK_TOP);    /* StackBase */
    put_u64(p + 0x10, 0x500000ull);       /* StackLimit */
    put_u64(p + 0x18, 0);                 /* SubSystemTib */
    put_u64(p + 0x20, peb_va);            /* 旧位置的 PEB */
    put_u32(p + 0x24, 0);                 /* LastErrorValue */
    put_u64(p + 0x30, peb_va);            /* PEB（gs:0x30，x64 标准位置） */
    put_u32(p + 0x38, (u32)t->tid);       /* ClientId.ProcessId */
    put_u32(p + 0x3C, (u32)t->tid);       /* ClientId.ThreadId */
    put_u64(p + 0x60, peb_va);            /* PEB（gs:0x60，老代码用） */

    /* ---- PEB ---- */
    {
        u8* peb = p + TEB_PEB_OFF;
        peb[0] = 0;                       /* InheritedAddressSpace */
        peb[2] = 0;                       /* BeingDebugged */
        put_u64(peb + 0x08, image_base);  /* ImageBaseAddress */
        put_u64(peb + 0x0C, 0);           /* LdrData */
        put_u64(peb + 0x10, parm_va);     /* ProcessParameters */
        put_u64(peb + 0x18, 0);           /* ProcessHeap */
        put_u32(peb + 0x20, 1);           /* NumberOfProcessors */
    }

    /* ---- RTL_USER_PROCESS_PARAMETERS ---- */
    {
        u8* pp = p + TEB_PARM_OFF;
        put_u32(pp + 0x00, 0x100);        /* MaximumLength */
        put_u32(pp + 0x04, 0x100);        /* Length */
        put_u32(pp + 0x08, 0);            /* Flags */
        put_u64(pp + 0x20, (u64)0);       /* StandardInput */
        put_u64(pp + 0x28, (u64)1);       /* StandardOutput */
        put_u64(pp + 0x30, (u64)2);       /* StandardError */
        /* ImagePathName（UNICODE_STRING）在 +0x60 */
        put_u16(pp + 0x60, (u16)(plen * 2));
        put_u16(pp + 0x62, (u16)((plen + 1) * 2));
        put_u64(pp + 0x68, TEB_VA + TEB_PATH_OFF);
        /* CommandLine（UNICODE_STRING）在 +0x70 */
        put_u16(pp + 0x70, (u16)(clen * 2));
        put_u16(pp + 0x72, (u16)((clen + 1) * 2));
        put_u64(pp + 0x78, TEB_VA + TEB_CMD_OFF);
    }

    if (vmm_map_user(t->cr3, TEB_VA, phys)) return -1;
    t->gs_base = TEB_VA;
    return 0;
}

/* Win32 兼容：程序返回时的退出跳板。
 * 机器码 = mov eax,60 / mov edi,0 / syscall / hlt
 * （60 是 Linux x86-64 的 exit 号，内核的 syscall 入口一样认） */
#define PE_TRAMPOLINE_VA  0x1C0000000ull
static const u8 g_pe_trampoline[] = {
    0xB8, 0x3C, 0x00, 0x00, 0x00,   /* mov eax, 60 */
    0xBF, 0x00, 0x00, 0x00, 0x00,   /* mov edi, 0 */
    0x0F, 0x05,                     /* syscall */
    0xF4                            /* hlt */
};

static int pe_setup_trampoline(struct thread* t)
{
    u64 phys = pmm_alloc();
    if (!phys) return -1;
    memcpy((void*)phys, g_pe_trampoline, sizeof(g_pe_trampoline));
    vmm_map_user(t->cr3, PE_TRAMPOLINE_VA, phys);
    return 0;
}

/* Win32 x64 调用约定的入口栈：
 *   rcx = argc, rdx = argv, r8 = envp
 *   [rsp] = 返回地址（退出跳板），进入函数时 rsp 必须是 8 (mod 16)
 * 参数页里放 argv 指针数组（头部）和命令行字符串（+512 起）。 */
static void pe_setup_entry(struct thread* t, struct trap_frame* tf,
                           const char* cmdline)
{
    /* 参数页布局（Windows 风格，兼容层与 CRT 都读这里）：
     *   +0x000  argc（u32）
     *   +0x008  argv[0..59] 指针数组，末尾 NULL
     *   +0x200  命令行字符串（以 NUL 结尾）
     *   +0x300  envp[0..31] 指针数组，末尾 NULL
     */
    u32* ac = (u32*)t->args_phys;
    u64* argv = (u64*)t->args_phys + 1;          /* +0x008 */
    char* strs = (char*)t->args_phys + 0x200;    /* +0x200 */
    u64* envp = (u64*)t->args_phys + 96;         /* +0x300 */
    u32 n = 0, na = 0;

    if (cmdline && cmdline[0]) {
        while (cmdline[n] && n + 1 < 0x200) { strs[n] = cmdline[n]; ++n; }
    }
    strs[n] = 0;
    {
        char* q = strs;
        while (*q && na < 60) {
            while (*q == ' ') ++q;
            if (!*q) break;
            argv[na++] = (u64)(q - (char*)t->args_phys) + USER_ARGS_BASE + 0x200;
            while (*q && *q != ' ') ++q;
            if (*q) *q++ = 0;
        }
    }
    argv[na] = 0;
    ac[0] = na;
    envp[0] = 0;

    if (pe_setup_trampoline(t) != 0) {
        tf->rsp = USER_STACK_TOP;
        return;
    }
    tf->rsp    = USER_STACK_TOP - 8;      /* 8 (mod 16) */
    {
        u64 tramp = PE_TRAMPOLINE_VA;
        /* 栈在用户空间，必须用 copy_to_user 写，不能直接解引用 */
        (void)copy_to_user(t, USER_STACK_TOP - 8, &tramp, sizeof(tramp));
    }
    tf->rcx    = na;                     /* argc */
    tf->rdx    = USER_ARGS_BASE + 0x008; /* argv */
    tf->r8     = USER_ARGS_BASE + 0x300; /* envp */
}


/* ============================================================
 * Win32 兼容层（类似 Wine）的内核侧支持
 *
 * 做的事情：
 *   1) PE 映像按它自己的 ImageBase 映射（Windows 程序的基址通常
 *      是 0x140000000，不是我们 ELF 用的 0x400000）；
 *   2) 解析导入表，记下每个依赖 DLL 与它在 IAT 里的位置；
 *   3) VFS 把 DLL 内容读进来后，内核把 DLL 装进同一个地址空间，
 *      解析 DLL 的导出表，按名字把函数地址填进主程序的 IAT；
 *   4) 入口按 Windows x64 调用约定准备：rcx=argc, rdx=argv，
 *      栈顶放一个退出跳板，程序返回即退出进程。
 *
 * 不支持：GUI、注册表、异常处理、多线程、SEH。
 * ============================================================ */

/* 内核里没有 ctype，用一个小工具把字母转大写 */
static char up_char(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/* 大小写不敏感的字符串比较（内核里没有 strcasecmp） */
static int pe_strcasecmp(const char* a, const char* b)
{
    while (*a && *b) {
        char x = up_char(*a), y = up_char(*b);
        if (x != y) return (int)x - (int)y;
        ++a; ++b;
    }
    return (int)(unsigned char)up_char(*a) - (int)(unsigned char)up_char(*b);
}

/* PE 数据目录项序号 */
#define DD_EXPORT 0
#define DD_IMPORT 1

/* 从用户进程的映像里读一段数据（内核不能直接解引用用户地址，
   必须走 copy_from_user）。 */
static u64 pe_rva_read(struct thread* t, u64 base, u32 rva, void* dst, u32 len)
{
    if (!rva) return (u64)-1;
    if (copy_from_user(t, base + rva, dst, len)) return (u64)-1;
    return 0;
}

/* 在用户进程的映像里找一段以 NUL 结尾的字符串 */
static int pe_str(struct thread* t, u64 base, u32 rva, char* out, u32 cap)
{
    u32 i;
    if (!rva) return -1;
    for (i = 0; i + 1 < cap; ++i) {
        char c;
        if (copy_from_user(t, base + rva + i, &c, 1)) {
            return -1;
        }
        out[i] = c;
        if (!c) return 0;
    }
    return -1;
}

/* 解析主程序的导入表，把「依赖哪个 DLL、IAT 在哪」记进线程 */
static int pe_parse_imports(struct thread* t, u64 base, u32 import_rva)
{
    u32 desc_rva = import_rva;
    u32 n = 0;

    t->pe_ndlls = 0;
    while (desc_rva && n < MAX_PE_DLLS) {
        u8 desc[20];
        u32 oft, name_rva, ft;
        char dll[16];

        if (pe_rva_read(t, base, desc_rva, desc, sizeof(desc))) {
            return -1;
        }
        oft = *(const u32*)(desc + 0);
        name_rva = *(const u32*)(desc + 12);   /* Name RVA 在 +12 */
        ft = *(const u32*)(desc + 16);
        if (!oft && !name_rva && !ft) break;      /* 结束标志 */

        if (pe_str(t, base, name_rva, dll, sizeof(dll)) != 0) return -1;
        {
            u32 i;
            for (i = 0; i < sizeof(dll); ++i)
                dll[i] = up_char(dll[i]);
        }
        strncpy(t->pe_dlls[n].dll, dll, sizeof(t->pe_dlls[0].dll) - 1);
        t->pe_dlls[n].dll[sizeof(t->pe_dlls[0].dll) - 1] = 0;
        t->pe_dlls[n].iat_rva = ft;
        t->pe_dlls[n].oft_rva = oft;
        ++n;
        desc_rva += 20;
    }
    t->pe_ndlls = n;
    return 0;
}

/* 在 DLL 的导出表里按名字找函数，返回它相对 DLL 基址的 RVA（找不到返回 0） */
static u32 pe_find_export(struct thread* t, u64 base, const char* want)
{
    u8 dos[512];
    u32 pe, optsize, exp_rva;
    const u8* opt;
    u8 exp[40];
    u32 n_names, names_rva, ords_rva, funcs_rva;

    if (copy_from_user(t, base, dos, sizeof(dos))) {
        return 0;
    }
    pe = *(const u32*)(dos + 0x3C);
    if (dos[pe] != 'P') {
        return 0;
    }
    optsize = *(const u16*)(dos + pe + 20);
    opt = dos + pe + 24;
    exp_rva = *(const u32*)(opt + 112 + DD_EXPORT * 8);   /* 数据目录 */
    if (!exp_rva) {
        return 0;
    }

    pe_rva_read(t, base, exp_rva, exp, sizeof(exp));
    n_names  = *(const u32*)(exp + 24);
    funcs_rva = *(const u32*)(exp + 28);
    names_rva = *(const u32*)(exp + 32);
    ords_rva  = *(const u32*)(exp + 36);
    if (!n_names || !names_rva || !funcs_rva) return 0;

    {
        u32 i;
        for (i = 0; i < n_names; ++i) {
            u32 nrva = 0, ord = 0, frva = 0;
            char nm[128];
            if (copy_from_user(t, base + names_rva + i * 4, &nrva, 4)) continue;
            if (pe_str(t, base, nrva, nm, sizeof(nm)) != 0) continue;
            if (strcmp(nm, want) != 0) continue;
            if (copy_from_user(t, base + ords_rva + i * 2, &ord, 2)) return 0;
            if (copy_from_user(t, base + funcs_rva + ord * 4, &frva, 4)) return 0;
            return frva;
        }
    }
    return 0;
}

/* 按序号在 DLL 的导出表里找函数 */
static u32 pe_find_export_by_ordinal(struct thread* t, u64 base, u16 ord)
{
    u8 dos[512];
    u32 pe, optsize, exp_rva;
    const u8* opt;
    u8 exp[40];
    u32 n_funcs, funcs_rva, base_ord, idx, frva;

    if (copy_from_user(t, base, dos, sizeof(dos))) {
        return 0;
    }
    pe = *(const u32*)(dos + 0x3C);
    if (dos[pe] != 'P') {
        return 0;
    }
    optsize = *(const u16*)(dos + pe + 20);
    opt = dos + pe + 24;
    exp_rva = *(const u32*)(opt + 112 + DD_EXPORT * 8);
    if (!exp_rva) return 0;
    pe_rva_read(t, base, exp_rva, exp, sizeof(exp));
    n_funcs  = *(const u32*)(exp + 20);
    funcs_rva = *(const u32*)(exp + 28);
    base_ord  = *(const u32*)(exp + 16);
    if (!n_funcs || !funcs_rva) return 0;
    if (ord < base_ord) return 0;
    idx = ord - base_ord;
    if (idx >= n_funcs) return 0;
    if (copy_from_user(t, base + funcs_rva + idx * 4, &frva, 4)) return 0;
    return frva;
}

/* 用刚装好的 DLL 填主程序 IAT 里属于这个 DLL 的项 */
static int pe_fill_iat(struct thread* t, u64 dll_base, const char* dll_name)
{
    u32 i;
    u32 target = 0;

    /* DLL 名大小写不敏感：导入表里写的是 "KERNEL32.dll"，
       而解析时统一转成了大写。 */
    for (i = 0; i < t->pe_ndlls; ++i)
        if (pe_strcasecmp(t->pe_dlls[i].dll, dll_name) == 0) { target = i; break; }
    if (i == t->pe_ndlls) return 0;

    {
        u32 iat_rva = t->pe_dlls[target].iat_rva;
        u32 oft_rva = t->pe_dlls[target].oft_rva;
        u64 iat[128];
        u64 oft[128];
        u32 k = 0;

        if (!iat_rva) return 0;
        if (copy_from_user(t, t->pe_base + iat_rva, iat, sizeof(iat))) return -1;
        if (oft_rva)
            (void)copy_from_user(t, t->pe_base + oft_rva, oft, sizeof(oft));

        for (k = 0; k < 128 && iat[k]; ++k) {
            u32 hint_rva, frva = 0;
            char nm[128];
            hint_rva = oft_rva ? (u32)oft[k] : (u32)iat[k];
            if (iat[k] & 0x80000000ULL) {
                /* 按序号导入 */
                frva = pe_find_export_by_ordinal(t, dll_base,
                                                  (u16)(iat[k] & 0xFFFF));
            } else if (pe_str(t, t->pe_base, hint_rva + 2, nm,
                               sizeof(nm)) == 0) {
                /* 导入名在主程序的 .idata 里，导出表才在 DLL 里 */
                frva = pe_find_export(t, dll_base, nm);
            }
            /* 找不到的导出指向通用桩（返回 0）：比跳到空地址稳，
               和 Wine 对未实现 API 的处理思路一致。 */
            iat[k] = frva ? (dll_base + frva) : PE_STUB_VA;
        }
        if (copy_to_user(t, t->pe_base + iat_rva, iat, sizeof(iat))) return -1;
    }
    return 0;
}

/* ============================================================
 * WOW64：32 位 PE 的导入表 / 导出表 / DLL 装载
 *
 * 与 64 位版本的区别：
 *   - PE32 的 ImageBase 是 4 字节（opt+28），数据目录从 opt+96 开始；
 *   - IAT / OFT / 导出地址表的表项都是 4 字节；
 *   - 所有地址必须在 4 GiB 以下：主程序 0x400000，DLL 0x420000，
 *     通用桩 0x4F1000，退出跳板 0x4F0000，栈 0x500000..0x580000。
 * ============================================================ */
#define PE32_STUB_VA  0x4F1000ull

/* 32 位通用桩：mov eax,0 ; ret */
static const u8 g_pe32_stub[] = { 0xB8, 0x00, 0x00, 0x00, 0x00, 0xC3 };

static int pe32_setup_stub(struct thread* t)
{
    u64 phys = pmm_alloc();
    if (!phys) return -1;
    memcpy((void*)phys, g_pe32_stub, sizeof(g_pe32_stub));
    return vmm_map_user(t->cr3, PE32_STUB_VA, phys);
}

/* 解析 PE32 主程序导入表，记下依赖的 DLL 与 IAT 位置 */
static int pe32_parse_imports(struct thread* t, u32 base, u32 import_rva)
{
    u32 desc = import_rva, n = 0;
    t->pe_ndlls = 0;
    while (desc && n < MAX_PE_DLLS) {
        u8 d[20];
        u32 oft, name_rva, ft;
        char dll[16];
        if (copy_from_user(t, base + desc, d, sizeof(d))) return -1;
        oft      = *(const u32*)(d + 0);
        name_rva = *(const u32*)(d + 12);
        ft       = *(const u32*)(d + 16);
        if (!oft && !name_rva && !ft) break;
        if (pe_str(t, base, name_rva, dll, sizeof(dll)) != 0) return -1;
        {
            u32 i;
            for (i = 0; i < sizeof(dll); ++i) dll[i] = up_char(dll[i]);
        }
        strncpy(t->pe_dlls[n].dll, dll, sizeof(t->pe_dlls[0].dll) - 1);
        t->pe_dlls[n].dll[sizeof(t->pe_dlls[0].dll) - 1] = 0;
        t->pe_dlls[n].iat_rva = ft;
        t->pe_dlls[n].oft_rva = oft;
        ++n;
        desc += 20;
    }
    t->pe_ndlls = n;
    return 0;
}

/* 在 32 位 DLL 的导出表里按名字找函数，返回 RVA */
static u32 pe32_find_export(struct thread* t, u32 base, const char* want)
{
    u8 hdr[512], exp[40];
    u32 pe, exp_rva, n_names, names_rva, ords_rva, funcs_rva, i;
    const u8* opt;

    if (copy_from_user(t, base, hdr, sizeof(hdr))) return 0;
    pe = *(const u32*)(hdr + 0x3C);
    if (hdr[pe] != 'P') return 0;
    opt = hdr + pe + 24;
    if (*(const u16*)(opt + 0) != 0x10B) return 0;   /* PE32 */
    exp_rva = *(const u32*)(opt + 96);                /* 数据目录[0] */
    if (!exp_rva) return 0;
    if (copy_from_user(t, base + exp_rva, exp, sizeof(exp))) return 0;
    n_names   = *(const u32*)(exp + 24);
    funcs_rva = *(const u32*)(exp + 28);
    names_rva = *(const u32*)(exp + 32);
    ords_rva  = *(const u32*)(exp + 36);
    if (!n_names || !names_rva || !funcs_rva) return 0;

    for (i = 0; i < n_names; ++i) {
        u32 nrva = 0, frva = 0;
        u16 ord = 0;
        char nm[128];
        if (copy_from_user(t, base + (u64)names_rva + i * 4, &nrva, 4))
            continue;
        if (pe_str(t, base, nrva, nm, sizeof(nm)) != 0) continue;
        if (strcmp(nm, want) != 0) continue;
        if (copy_from_user(t, base + (u64)ords_rva + i * 2, &ord, 2)) return 0;
        if (copy_from_user(t, base + (u64)funcs_rva + (u32)ord * 4,
                           &frva, 4)) return 0;
        return frva;
    }
    return 0;
}

/* 用刚装好的 32 位 DLL 填主程序的 IAT（4 字节表项） */
static int pe32_fill_iat(struct thread* t, u32 dll_base, const char* dll_name)
{
    u32 i, target = 0;
    u32 iat[128], oft[128];
    u32 iat_rva, oft_rva, k;

    for (i = 0; i < t->pe_ndlls; ++i)
        if (pe_strcasecmp(t->pe_dlls[i].dll, dll_name) == 0) {
            target = i; break;
        }
    if (i == t->pe_ndlls) return 0;

    iat_rva = t->pe_dlls[target].iat_rva;
    oft_rva = t->pe_dlls[target].oft_rva;
    if (!iat_rva) return 0;
    if (copy_from_user(t, t->pe_base + iat_rva, iat, sizeof(iat))) return -1;
    memset(oft, 0, sizeof(oft));
    if (oft_rva &&
        copy_from_user(t, t->pe_base + oft_rva, oft, sizeof(oft))) return -1;

    for (k = 0; k < 128 && iat[k]; ++k) {
        u32 hint, frva = 0;
        char nm[128];
        hint = oft_rva ? oft[k] : iat[k];
        if (iat[k] & 0x80000000u) {
            frva = 0;                       /* 按序号导入暂不支持 */
        } else if (pe_str(t, t->pe_base, hint + 2, nm, sizeof(nm)) == 0) {
            frva = pe32_find_export(t, dll_base, nm);
        }
        /* 找不到的导出指向通用桩（返回 0），不跳空地址 */
        iat[k] = frva ? (u32)(dll_base + frva) : (u32)PE32_STUB_VA;
    }
    if (copy_to_user(t, t->pe_base + iat_rva, iat, sizeof(iat))) return -1;
    return 0;
}

/* 把一个 32 位 PE DLL 装进目标进程（低 4 GiB），并填好 IAT */
int pe32_load_dll(struct thread* t, struct thread* src, u64 uva, u64 size,
                  const char* dll_name)
{
    u8 hdr[1024];
    u32 pe, machine, nsec, optsize, i;
    u32 image_base, sec_align, size_of_headers;
    const u8* opt;
    const u8* sec;
    char up[16];
    u32 k;

    if (!t || size < 0x400 || size > MAX_EXEC_IMAGE) return -1;
    if (img_read(src, uva, (const u8*)0, 0, hdr, sizeof(hdr))) return -1;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return -1;
    pe = *(const u32*)(hdr + 0x3C);
    if (hdr[pe] != 'P') return -1;
    machine = *(const u16*)(hdr + pe + 4);
    nsec    = *(const u16*)(hdr + pe + 6);
    optsize = *(const u16*)(hdr + pe + 20);
    if (machine != 0x14C || nsec == 0 || nsec > 16) return -1;
    if (pe + 24 + optsize + (u32)nsec * 40 > sizeof(hdr)) return -1;
    opt = hdr + pe + 24;
    if (*(const u16*)(opt + 0) != 0x10B) return -1;
    image_base      = *(const u32*)(opt + 28);
    sec_align       = *(const u32*)(opt + 32);
    size_of_headers = *(const u32*)(opt + 60);
    if (sec_align < 4096 || !image_base) return -1;
    if ((u64)image_base + size_of_headers > 0xFFFFFFFFull) return -1;
    if (size_of_headers > size) return -1;

    {
        u32 hp = (size_of_headers + 4095) / 4096;
        for (k = 0; k < hp; ++k) {
            u64 phys = pmm_alloc();
            u64 left = size_of_headers - (u64)k * 4096;
            u64 n = left > 4096 ? 4096 : left;
            if (!phys) return -1;
            if (img_read(src, uva, (const u8*)0, (u64)k * 4096,
                         (void*)phys, n)) return -1;
            if (vmm_map_user(t->cr3, (u64)image_base + (u64)k * 4096, phys))
                return -1;
        }
    }

    sec = opt + optsize;
    for (i = 0; i < nsec; ++i) {
        const u8* s = sec + (u64)i * 40;
        u32 vsize = *(const u32*)(s + 8);
        u32 vaddr = *(const u32*)(s + 12);
        u32 rawsz = *(const u32*)(s + 16);
        u32 rawptr = *(const u32*)(s + 20);
        u32 need = vsize > rawsz ? vsize : rawsz;
        u32 npages = (need + 4095) / 4096;
        if ((u64)rawptr + rawsz > size) return -1;
        for (k = 0; k < npages; ++k) {
            u64 phys = pmm_alloc();
            u64 off = (u64)k * 4096;
            if (!phys) return -1;
            /* .bss（vsize > rawsz 的部分）必须是干净的 0：
               32 位 CRT 的 malloc 状态、静态指针都指望这个初值 */
            memset((void*)phys, 0, 4096);
            if (off < rawsz) {
                u64 n = rawsz - off;
                if (n > 4096) n = 4096;
                if (img_read(src, uva, (const u8*)0, rawptr + off,
                             (void*)phys, n)) return -1;
            }
            if (vmm_map_user(t->cr3, (u64)image_base + vaddr + off, phys))
                return -1;
        }
    }

    for (k = 0; dll_name[k] && k + 1 < sizeof(up); ++k)
        up[k] = up_char(dll_name[k]);
    up[k] = 0;
    return pe32_fill_iat(t, image_base, up);
}

/* ============================================================
 * WOW64 地基：PE32（32 位 Windows 程序）在 IA-32e 兼容模式里运行
 *
 * long mode 下用 iretq 跳到 L=0 的 32 位代码段，CPU 自动进入
 * compat mode：指令按 32 位解码、指针/栈都只有 32 位。所以
 *   - 映像必须装在 4 GiB 以下（默认 ImageBase 0x400000 正好）；
 *   - 栈也在低地址（用户栈 0x500000..0x580000）；
 *   - 系统调用走 int 0x80（IDT 门在 IA-32e 下会自动切回 64 位
 *     内核并压 64 位帧），参数用 i386 ABI：eax=号，
 *     ebx/ecx/edx/esi/edi/ebp=参数；
 *   - 返回跳板也得在 4 GiB 以下，用 0x4F0000。
 *
 * 目前支持不含导入表的 PE32（自包含的 32 位程序）。带 DLL 的
 * 32 位程序需要 32 位版本的 kernel32.dll/msvcrt.dll，后续再加。
 * ============================================================ */
#define PE32_TRAMP_VA  0x4F0000ull

/* 32 位退出跳板：mov eax,60 / mov ebx,0 / int 0x80 / hlt */
static const u8 g_pe32_tramp[] = {
    0xB8, 0x3C, 0x00, 0x00, 0x00,
    0xBB, 0x00, 0x00, 0x00, 0x00,
    0xCD, 0x80,
    0xF4
};

static int pe32_setup_trampoline(struct thread* t)
{
    u64 phys = pmm_alloc();
    if (!phys) return -1;
    memcpy((void*)phys, g_pe32_tramp, sizeof(g_pe32_tramp));
    return vmm_map_user(t->cr3, PE32_TRAMP_VA, phys);
}

static int pe32_load(struct thread* t, struct thread* src, u64 uva,
                     const u8* img, u64 size, u64* out_entry)
{
    u8 hdr[1024];
    u32 pe, machine, nsec, optsize, i;
    u32 entry, image_base, sec_align, size_of_headers;
    const u8* opt;
    const u8* sec;

    if (size < 0x400 || size > MAX_EXEC_IMAGE) return -1;
    if (img_read(src, uva, img, 0, hdr, sizeof(hdr))) return -1;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return -1;
    pe = *(const u32*)(hdr + 0x3C);
    if (pe + 24 + 224 > sizeof(hdr)) return -1;
    if (hdr[pe] != 'P' || hdr[pe+1] != 'E' || hdr[pe+2] || hdr[pe+3])
        return -1;

    machine = *(const u16*)(hdr + pe + 4);
    nsec    = *(const u16*)(hdr + pe + 6);
    optsize = *(const u16*)(hdr + pe + 20);
    if (machine != 0x14C || nsec == 0 || nsec > 16) return -1;  /* i386 */
    if (pe + 24 + optsize + (u32)nsec * 40 > sizeof(hdr)) return -1;

    opt = hdr + pe + 24;
    if (*(const u16*)(opt + 0) != 0x10B) return -1;             /* PE32 */
    entry            = *(const u32*)(opt + 16);
    image_base       = *(const u32*)(opt + 28);                  /* 4 字节 */
    sec_align        = *(const u32*)(opt + 32);
    size_of_headers  = *(const u32*)(opt + 60);
    if (sec_align < 4096 || !image_base) return -1;
    if (image_base + size_of_headers > 0xFFFFFFFFull) return -1;
    if (size_of_headers > size) return -1;

    /* 映射 PE 头 */
    {
        u32 hp = (size_of_headers + 4095) / 4096;
        u32 k;
        for (k = 0; k < hp; ++k) {
            u64 phys = pmm_alloc();
            u64 left = size_of_headers - (u64)k * 4096;
            u64 n = left > 4096 ? 4096 : left;
            if (!phys) return -1;
            if (img_read(src, uva, img, (u64)k * 4096, (void*)phys, n))
                return -1;
            if (vmm_map_user(t->cr3, image_base + (u64)k * 4096, phys))
                return -1;
        }
    }

    /* 映射各节（节头布局与 PE32+ 完全相同） */
    sec = opt + optsize;
    for (i = 0; i < nsec; ++i) {
        const u8* s = sec + (u64)i * 40;
        u32 vsize = *(const u32*)(s + 8);
        u32 vaddr = *(const u32*)(s + 12);
        u32 rawsz = *(const u32*)(s + 16);
        u32 rawptr = *(const u32*)(s + 20);
        u32 need = vsize > rawsz ? vsize : rawsz;
        u32 npages = (need + 4095) / 4096;
        u32 k;
        if ((u64)rawptr + rawsz > size) return -1;
        for (k = 0; k < npages; ++k) {
            u64 phys = pmm_alloc();
            u64 off = (u64)k * 4096;
            if (!phys) return -1;
            if (off < rawsz) {
                u64 n = rawsz - off;
                if (n > 4096) n = 4096;
                if (img_read(src, uva, img, rawptr + off, (void*)phys, n))
                    return -1;
            }
            if (vmm_map_user(t->cr3, image_base + vaddr + off, phys))
                return -1;
        }
    }

    t->pe_base  = image_base;
    t->is_pe32  = 1;
    t->is_pe    = 1;
    if (pe32_setup_stub(t) != 0) return -1;
    /* 32 位导入表（PE32 数据目录从 opt+96 开始，[1] = 导入表） */
    {
        u32 import_rva = *(const u32*)(opt + 96 + 8);
        if (import_rva) pe32_parse_imports(t, image_base, import_rva);
        else t->pe_ndlls = 0;
    }
    if (pe32_setup_trampoline(t) != 0) return -1;
    *out_entry = image_base + entry;
    return stack_and_args(t);
}

/* 解析 PE32+ 并把各 section 映射到新进程的地址空间 */
static int pe_load(struct thread* t, struct thread* src, u64 uva,
                   const u8* img, u64 size, u64* out_entry)
{
    u8 hdr[1024];
    u32 pe, machine, nsec, optsize, entry, i;
    u16 magic;
    u64 image_base, sec_align, size_of_headers;
    const u8* opt;
    const u8* sec;

    if (size < 0x400 || size > MAX_EXEC_IMAGE) return -1;
    if (img_read(src, uva, img, 0, hdr, sizeof(hdr))) return -1;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return -1;
    pe = *(const u32*)(hdr + 0x3C);
    if (pe + 24 + 240 > sizeof(hdr)) return -1;
    if (hdr[pe] != 'P' || hdr[pe+1] != 'E' || hdr[pe+2] || hdr[pe+3]) return -1;

    /* PE32（32 位）走兼容模式装载器。必须放在 machine 检查之前——
       PE32 的 Machine 是 0x14C，不是 0x8664。 */
    {
        const u8* opt0 = hdr + pe + 24;
        u16 magic0 = *(const u16*)(opt0 + 0);
        if (magic0 == 0x10B)
            return pe32_load(t, src, uva, img, size, out_entry);
    }

    machine = *(const u16*)(hdr + pe + 4);
    nsec    = *(const u16*)(hdr + pe + 6);
    optsize = *(const u16*)(hdr + pe + 20);
    if (machine != 0x8664 || nsec == 0 || nsec > 16) return -1;
    if (pe + 24 + optsize + (u32)nsec * 40 > sizeof(hdr)) return -1;

    opt = hdr + pe + 24;
    magic = *(const u16*)(opt + 0);
    /* 只支持 PE32+（x86-64）。PE32 上面已经分流到 pe32_load。 */
    if (magic != 0x20B) return -1;                 /* 其它格式 */
    entry       = *(const u32*)(opt + 16);
    image_base  = *(const u64*)(opt + 24);
    sec_align   = *(const u32*)(opt + 32);
    size_of_headers = *(const u32*)(opt + 60);
    /* Win32 兼容：映像按它自己的 ImageBase 映射。Windows 程序的基址
       通常是 0x140000000，和 ELF 用的 0x400000 不同，但两者不会同时
       出现在一个进程里，因此不冲突，也不需要做重定位。 */
    if (image_base < 0x10000 || image_base + size_of_headers > 0x0000800000000000ULL)
        return -1;
    if (sec_align < 4096) return -1;
    if (size_of_headers > size) return -1;

    /* PE 头也映射进去，方便程序读取自己的映像信息 */
    {
        u32 hp = (size_of_headers + 4095) / 4096;
        u32 k;
        for (k = 0; k < hp; ++k) {
            u64 phys = pmm_alloc();
            u64 left = size_of_headers - (u64)k * 4096;
            u64 n = left > 4096 ? 4096 : left;
            if (!phys) return -1;
            if (img_read(src, uva, img, (u64)k * 4096, (void*)phys, n))
                return -1;
            /* PE 头要映射到程序自己的 ImageBase，不能用固定的
               USER_IMAGE_BASE——Windows 程序的基址通常是 0x140000000。 */
            vmm_map_user(t->cr3, image_base + (u64)k * 4096, phys);
        }
    }

    sec = opt + optsize;
    for (i = 0; i < nsec; ++i) {
        const u8* s = sec + (u64)i * 40;
        u32 vsize = *(const u32*)(s + 8);
        u32 vaddr = *(const u32*)(s + 12);
        u32 rawsz = *(const u32*)(s + 16);
        u32 rawptr = *(const u32*)(s + 20);
        u32 need = vsize > rawsz ? vsize : rawsz;
        u32 npages = (need + 4095) / 4096;
        u32 k;
        if (rawptr + rawsz > size) return -1;
        for (k = 0; k < npages; ++k) {
            u64 phys = pmm_alloc();
            u64 off = (u64)k * 4096;
            if (!phys) return -1;
            if (off < rawsz) {
                u64 n = rawsz - off;
                if (n > 4096) n = 4096;
                if (img_read(src, uva, img, rawptr + off, (void*)phys, n))
                    return -1;
            }
            vmm_map_user(t->cr3, image_base + vaddr + off, phys);
        }
    }

    /* 用户栈 0x500000..0x580000，RSP 从 0x580000 向下 */
    for (i = 0; i < USER_STACK_PAGES; ++i) {
        u64 phys = pmm_alloc();
        if (!phys) return -1;
        vmm_map_user(t->cr3, 0x500000ull + (u64)i * 4096, phys);
    }

    /* 参数页：命令行由调用者拷进来，内核只负责给一页干净的内存 */
    t->args_phys = pmm_alloc();
    if (!t->args_phys) return -1;
    memset((void*)t->args_phys, 0, 4096);
    vmm_map_user(t->cr3, USER_ARGS_BASE, t->args_phys);

    t->pe_base = image_base;
    if (pe_setup_stub(t) != 0) return -1;
    if (pe_setup_trampoline(t) != 0) return -1;

    /* 导入表：记下依赖的 DLL 与 IAT 位置，等 VFS 把 DLL 读进来再填 */
    {
        u32 import_rva = *(const u32*)(opt + 112 + DD_IMPORT * 8);
        if (import_rva) pe_parse_imports(t, image_base, import_rva);
    }

    *out_entry = image_base + entry;
    return stack_and_args(t);
}

/* 把一个 PE 动态库装进指定线程的地址空间，并填好主程序的 IAT。
 * 返回 0 成功，-1 失败。 */
int pe_load_dll(struct thread* t, struct thread* src, u64 uva, u64 size,
                const char* dll_name)
{
    u8 hdr[1024];
    u32 pe, machine, nsec, optsize, i;
    u64 image_base, sec_align, size_of_headers;
    const u8* opt;
    const u8* sec;
    u32 name_rva;

    if (!t || size < 0x400 || size > MAX_EXEC_IMAGE) return -1;
    if (img_read(src, uva, (const u8*)0, 0, hdr, sizeof(hdr))) return -1;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return -1;
    pe = *(const u32*)(hdr + 0x3C);
    if (hdr[pe] != 'P') return -1;
    machine = *(const u16*)(hdr + pe + 4);
    nsec    = *(const u16*)(hdr + pe + 6);
    optsize = *(const u16*)(hdr + pe + 20);
    if (machine != 0x8664 || nsec == 0 || nsec > 16) return -1;
    opt = hdr + pe + 24;
    if (*(const u16*)(opt + 0) != 0x20B) return -1;
    image_base = *(const u64*)(opt + 24);
    sec_align = *(const u32*)(opt + 32);
    size_of_headers = *(const u32*)(opt + 60);
    if (sec_align < 4096) return -1;

    /* 映射头部 */
    {
        u32 hp = (size_of_headers + 4095) / 4096;
        u32 k;
        for (k = 0; k < hp; ++k) {
            u64 phys = pmm_alloc();
            u64 left = size_of_headers - (u64)k * 4096;
            u64 n = left > 4096 ? 4096 : left;
            if (!phys) return -1;
            if (img_read(src, uva, (const u8*)0, (u64)k * 4096,
                         (void*)phys, n)) return -1;
            vmm_map_user(t->cr3, image_base + (u64)k * 4096, phys);
        }
    }

    /* 映射各节 */
    sec = opt + optsize;
    for (i = 0; i < nsec; ++i) {
        const u8* s = sec + (u64)i * 40;
        u32 vsize = *(const u32*)(s + 8);
        u32 vaddr = *(const u32*)(s + 12);
        u32 rawsz = *(const u32*)(s + 16);
        u32 rawptr = *(const u32*)(s + 20);
        u32 need = vsize > rawsz ? vsize : rawsz;
        u32 npages = (need + 4095) / 4096;
        u32 k;
        if (rawptr + rawsz > size) return -1;
        for (k = 0; k < npages; ++k) {
            u64 phys = pmm_alloc();
            u64 off = (u64)k * 4096;
            if (!phys) return -1;
            if (off < rawsz) {
                u64 n = rawsz - off;
                if (n > 4096) n = 4096;
                if (img_read(src, uva, (const u8*)0, rawptr + off,
                             (void*)phys, n)) return -1;
            }
            if (vmm_map_user(t->cr3, image_base + vaddr + off, phys)) {
                return -1;
            }
        }
    }

    /* DLL 自己也可能依赖别的 DLL：把它的导入表也记下来 */
    name_rva = *(const u32*)(opt + 112 + DD_IMPORT * 8);
    if (name_rva) {
        /* 依赖信息记在主程序线程上；同名 DLL 的 IAT 稍后由 VFS 统一填 */
        (void)dll_name;
    }

    /* 用这个 DLL 填主程序 IAT 里匹配的名字 */
    {
        char up[16];
        u32 k;
        for (k = 0; dll_name[k] && k + 1 < sizeof(up); ++k)
            up[k] = up_char(dll_name[k]);
        up[k] = 0;
        if (pe_fill_iat(t, image_base, up) != 0) return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------
 * ELF64 装载器：st++ 的默认输出就是这种格式，同一份文件在 Linux 上
 * 直接 ./a.out 跑，在 Strange OS 里 RUN 也能跑。
 * 只认 ET_EXEC + 页对齐的 PT_LOAD，不做重定位（编译器生成的代码
 * 全部 RIP 相对，本来就不需要）。
 * --------------------------------------------------------------- */
static int elf_load(struct thread* t, struct thread* src, u64 uva,
                    const u8* img, u64 size, u64* out_entry)
{
    u8 hdr[1024];
    u64 entry, phoff;
    u32 phesz, phnum, i, loads = 0;

    if (size < 64) return -1;
    if (img_read(src, uva, img, 0, hdr, 64)) return -1;
    if (hdr[0] != 0x7F || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F')
        return -1;
    if (hdr[4] != 2 || hdr[5] != 1) return -1;        /* ELFCLASS64 / LSB */
    if (*(const u16*)(hdr + 0x10) != 2) return -1;    /* ET_EXEC */
    if (*(const u16*)(hdr + 0x12) != 62) return -1;   /* EM_X86_64 */

    entry = *(const u64*)(hdr + 0x18);
    phoff = *(const u64*)(hdr + 0x20);
    phesz = *(const u16*)(hdr + 0x36);
    phnum = *(const u16*)(hdr + 0x38);
    if (phesz != 56 || phnum == 0 || phnum > 16) return -1;
    if (phoff < 64 || phoff + (u64)phnum * 56 > sizeof(hdr)) return -1;
    if (img_read(src, uva, img, phoff, hdr + phoff, (u64)phnum * 56))
        return -1;

    if (entry < USER_IMAGE_BASE || entry >= ELF_IMAGE_END) return -1;

    for (i = 0; i < phnum; ++i) {
        const u8* p = hdr + phoff + (u64)i * 56;
        u32 type = *(const u32*)(p + 0x00);
        u64 off, va, fsz, msz, npages, k;

        if (type != 1) continue;                      /* PT_LOAD */
        off = *(const u64*)(p + 0x08);
        va  = *(const u64*)(p + 0x10);
        fsz = *(const u64*)(p + 0x20);
        msz = *(const u64*)(p + 0x28);
        if (fsz > msz) return -1;
        if (va & 0xFFF) return -1;                    /* 段必须页对齐 */
        if (va < USER_IMAGE_BASE || va + msz > ELF_IMAGE_END) return -1;
        if (off + fsz > size) return -1;

        npages = (msz + 4095) / 4096;
        for (k = 0; k < npages; ++k) {
            u64 phys = pmm_alloc();                   /* 已清零 */
            u64 o = k * 4096;
            if (!phys) return -1;
            if (o < fsz) {
                u64 n = fsz - o;
                if (n > 4096) n = 4096;
                if (img_read(src, uva, img, off + o, (void*)phys, n))
                    return -1;
            }
            vmm_map_user(t->cr3, va + o, phys);
        }
        ++loads;
    }
    if (!loads) return -1;

    *out_entry = entry;
    return stack_and_args(t);
}

/* 按魔数分流：\x7FELF -> ELF64，MZ -> PE32+ */
static int image_load(struct thread* t, struct thread* src, u64 uva,
                      const u8* img, u64 size, u64* out_entry)
{
    u8 m[4];

    if (size < 4 || size > MAX_EXEC_IMAGE) return -1;
    if (img_read(src, uva, img, 0, m, sizeof(m))) return -1;

    t->cr3 = vmm_new_space();
    if (!t->cr3) return -1;

    if (m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F')
        return elf_load(t, src, uva, img, size, out_entry);
    t->is_pe = 1;
    return pe_load(t, src, uva, img, size, out_entry);
}

static int proc_create_ex(const char* name, struct thread* src, u64 uva,
                          const u8* image, u64 size, const char* cmdline,
                          u32 sess_uid, u32 out_fd, u32 in_fd)
{
    u32 i;
    struct thread* t = (struct thread*)0;
    u64 entry = 0, kstack;
    struct trap_frame* tf;
    char up[MOD_NAME_MAX];

    /* 复用已退出进程的槽位，使 RUN 可以反复启动程序 */
    for (i = 0; i < MAX_THREADS; ++i)
        if (g_threads[i].state == 0 ||
            g_threads[i].state == PROC_STATE_DEAD) {
            t = &g_threads[i]; break;
        }
    if (!t) return -1;

    memset(up, 0, sizeof(up));
    strncpy(up, name, MOD_NAME_MAX - 1);
    str_toupper(up);
    memset(t, 0, sizeof(*t));

    {
        /* 错误码要一路传出去：-2 = 32 位 Windows 程序（只支持 64 位） */
        int rc = image_load(t, src, uva, image, size, &entry);
        if (rc != 0) return rc;
    }

    /* 命令行写进参数页。内核 CR3 里 8 MiB 以上是同一组 identity 大页，
       所以这里按物理地址直接写，不需要临时切 CR3。 */
    if (t->args_phys && cmdline && cmdline[0]) {
        char* dst = (char*)t->args_phys;
        u32 n = 0;
        while (cmdline[n] && n + 1 < USER_ARGS_MAX) ++n;
        memcpy(dst, cmdline, n);
        dst[n] = 0;
    }

    kstack = pmm_alloc();
    if (!kstack) return -1;
    t->kstack_phys = kstack;
    t->kstack_top  = kstack + 4096;

    /* trap_frame 恰好位于内核栈顶下方，与真实中断的压栈位置重合 */
    tf = (struct trap_frame*)(t->kstack_top - sizeof(struct trap_frame));
    memset(tf, 0, sizeof(*tf));
    tf->rip    = entry;
    tf->cs     = SEL_UCODE;             /* 0x1B, ring3 64-bit code */
    tf->rflags = 0x202;                /* IF=1 */
    tf->rsp    = USER_STACK_TOP;
    tf->ss     = SEL_UDATA;             /* 0x23, ring3 data */
    t->tf      = tf;

    /* Windows 映像按 MS 调用约定准备入口，并在 DLL 装好之前先挂起。
       32 位 PE32 例外：它跑在兼容模式，段选择子、栈宽、返回跳板全不同。 */
    if (t->is_pe32) {
        u32 tramp = (u32)PE32_TRAMP_VA;
        tf->cs  = SEL_UCODE32;            /* L=0, D=1 -> compat mode */
        tf->ss  = SEL_UDATA;
        tf->rsp = USER_STACK_TOP - 4;    /* 32 位 ret 弹 4 字节 */
        (void)copy_to_user(t, USER_STACK_TOP - 4, &tramp, sizeof(tramp));
        /* 32 位程序不用 MS x64 入口约定，也不用 64 位 TEB/PEB。
           但只要导入了 DLL，就得等 VFS 把 32 位 DLL 装好再放行。 */
        if (t->pe_ndlls) {
            t->pe_suspended = 1;
            t->state = PROC_STATE_BLOCKED;
        }
    } else if (t->is_pe) {
        pe_setup_entry(t, tf, cmdline);
        (void)pe_setup_teb(t, t->pe_base, cmdline);
        if (t->pe_ndlls) {
            t->pe_suspended = 1;
            t->state = PROC_STATE_BLOCKED;
        }
    }

    t->entry     = entry;
    t->uid       = src ? src->uid : 0;   /* 子进程继承发起者的用户身份 */
    /* 登录身份由「真正的发起者」决定：程序通常是 VFS 代 shell 发起
       spawn 的，src 是 VFS 而不是用户，所以这里单独传进来。 */
    t->sess_uid  = sess_uid;
    t->out_fd    = out_fd;      /* 继承发起者的重定向句柄 */
    t->in_fd     = in_fd;
    t->state     = PROC_STATE_READY;
    t->timeslice = 5;
    t->copy_mode = COPY_NONE;

    /* PID 0 = System Idle Process：不占普通 tid、不进就绪队列，
       只在没有其它就绪线程时由 sched_pick 兜底选中。 */
    if (strcmp(up, "IDLE.ELF") == 0) {
        t->tid     = 0;
        t->is_idle = 1;
        strncpy(t->name, "IDLE.SYS", MOD_NAME_MAX - 1);
        g_idle = t;
    } else {
        t->tid = g_next_tid++;
        strncpy(t->name, up, MOD_NAME_MAX - 1);
        if (strcmp(up, "CONSOLE.ELF") == 0) g_endpoint_owner[EP_CONSOLE] = t->tid;
        if (strcmp(up, "VFS.ELF") == 0) {
            g_endpoint_owner[EP_VFS] = t->tid;
            /* 只有 VFS 需要整卷映射 68 MiB 的 FAT32 卷组 */
            if (vmm_map_ramdisk(t->cr3, RAMDISK_PHYS_BASE,
                                (u64)VOLUME_COUNT * VOLUME_SIZE_BYTES) != 0)
                kpanic("vmm: cannot map FAT32 volume group for VFS");
        }
        if (strcmp(up, "SHELL.ELF") == 0)   g_endpoint_owner[EP_SHELL]   = t->tid;
        if (strcmp(up, "NETD.ELF") == 0)    g_endpoint_owner[EP_NET]     = t->tid;
        if (!t->pe_suspended) sched_ready(t);
    }
    return (int)t->tid;
}

int proc_create(const char* name, const u8* image, u64 size)
{
    return proc_create_ex(name, (struct thread*)0, 0, image, size,
                          (const char*)0, 0, 0, 0);
}

/* 用户态服务（VFS）把文件系统里的 PE32+ 映像交给内核装载。
   内核不解析路径、不认识 FAT，只按页从调用者地址空间读入。 */
int proc_create_from_user(const char* name, struct thread* src,
                          u64 uva, u64 size, const char* cmdline,
                          u32 sess_uid, u32 out_fd, u32 in_fd)
{
    if (!src || !uva || !size || size > MAX_EXEC_IMAGE) {
        return -1;
    }
    return proc_create_ex(name, src, uva, (const u8*)0, size, cmdline,
                          sess_uid, out_fd, in_fd);
}

int proc_spawn_by_name(const char* name)
{
    u64 size = 0;
    const u8* data = boot_module_data(name, &size);
    if (!data || !size) return -1;
    return proc_create(name, data, size);
}
