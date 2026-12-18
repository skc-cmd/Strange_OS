/*
 * run_pe.c - 开发机侧的试跑器（ELF64 / PE32+）
 *
 * 把 st++ 产出的映像原样映射到 0x400000（与内核一致），切到独立栈后
 * 跳到入口执行。生成代码里的 syscall / int 0x80 在 Windows 用户态会
 * 触发异常，这里用向量化异常处理捕获并模拟三个系统调用：
 *   rax=1  write(fd, buf, len)  -> 写到 stdout
 *   rax=0  read                 -> 立即返回 0（EOF）
 *   rax=60 exit(code)           -> 恢复到宿主栈、返回 main
 * 于是「在 Linux 上跑」「在 Strange OS 里跑」「在开发机上跑」得到同一份输出，
 * 编译器回归测试不用每轮都启动 QEMU。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <setjmp.h>

static jmp_buf g_jmp;
static int g_exitcode = -12345;

extern uint64_t g_host_rsp;         /* guest_call 进入时的宿主 RSP */
extern void guest_landing(void);    /* 一条 ret：把控制权交回 main */

static LONG CALLBACK veh(EXCEPTION_POINTERS* ep)
{
    CONTEXT* c = ep->ContextRecord;
    uint8_t* p = (uint8_t*)(uintptr_t)c->Rip;
    if (getenv("RUNPE_VERBOSE")) {
        fprintf(stderr, "[veh] code=%08lx rip=%p\n",
                (unsigned long)ep->ExceptionRecord->ExceptionCode, (void*)p);
        fflush(stderr);
    }

    /* #UD 是"故障型"异常：RIP 指向出错指令本身，
       所以系统调用指令就在 RIP 处，模拟完要手动跳过 2 字节。
       patch_traps 已把 syscall / int 0x80 全部换成 ud2(0F 0B)。 */
    if (p[0] == 0x0F && p[1] == 0x0B) {
        uint64_t num = c->Rax, a0 = c->Rdi, a1 = c->Rsi, a2 = c->Rdx;
        if (num == 1) {
            fwrite((void*)(uintptr_t)a1, 1, (size_t)a2, stdout);
            fflush(stdout);
            c->Rax = a2;
        } else if (num == 0) {
            c->Rax = 0;
        } else if (num == 60) {
            /* exit：直接从异常上下文里结束宿主进程。
               试跑器只关心输出和退出码，不需要优雅回到 main，
               少一次「恢复栈 + 汇编 ret」就少一处会崩的地方。 */
            fflush(stdout);
            ExitProcess((UINT)a0);
        } else {
            c->Rax = (uint64_t)-1;
        }
        c->Rip += 2;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    fprintf(stderr, "\n[run_pe] fault %08lx at rip=%p rsp=%p bytes=%02x %02x %02x\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode, (void*)p,
            (void*)(uintptr_t)c->Rsp, p[-2], p[-1], p[0]);
    return EXCEPTION_CONTINUE_SEARCH;
}

/*
 * 切栈并调用入口（MinGW = Microsoft x64 ABI：rcx, rdx）。
 * g_host_rsp 记录进入时的宿主栈指针（此时栈顶是返回地址），
 * 模拟 exit 时把 RSP 换回它并跳到一条 ret，就能干净地回到 main。
 *
 * 注意：guest 栈必须是「当前线程真实栈」里的一块。内核分发异常时会检查
 * 栈指针是否落在 TEB 的 StackLimit..StackBase 之间，跑到 VirtualAlloc
 * 的内存里会报 STATUS_BAD_STACK —— 这正是之前「三次只成功一次」的根因。
 */
uint64_t g_host_rsp;
static void* g_guest_sp;            /* guest 入口栈指针（线程栈内） */
extern void guest_call(void* sp, void* entry);
extern void guest_landing(void);
__asm__(
    ".text\n"
    ".globl guest_call\n"
    "guest_call:\n"
    "\tmovq %rsp, g_host_rsp(%rip)\n"
    "\tmovq %rcx, %rsp\n"
    "\tandq $-16, %rsp\n"
    "\tcall *%rdx\n"
    "\tud2\n"
    ".globl guest_landing\n"
    "guest_landing:\n"
    "\tret\n"
);

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint64_t rd64(const uint8_t* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int is_elf(const uint8_t* f) {
    return f[0] == 0x7F && f[1] == 'E' && f[2] == 'L' && f[3] == 'F';
}

/* 把系统调用指令就地换成 ud2（长度都是 2 字节），交给 VEH 模拟。
   只扫可执行段，避免误改字符串数据。 */
static void patch_traps(uint8_t* p, size_t n)
{
    size_t k;
    for (k = 0; k + 1 < n; ++k) {
        if (p[k] == 0x0F && (p[k + 1] == 0x05 || p[k + 1] == 0x0B)) {
            p[k] = 0x0F; p[k + 1] = 0x0B;       /* syscall / ud2 -> ud2 */
        } else if (p[k] == 0xCD && p[k + 1] == 0x80) {
            p[k] = 0x0F; p[k + 1] = 0x0B;       /* int 0x80 -> ud2 */
        }
    }
}

int main(int argc, char** argv)
{
    FILE* f;
    long sz;
    uint8_t* file;
    uint32_t entry_off;
    uint8_t* img;
    volatile uint8_t stack[0x10000];
    int i;

    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stderr, "[run_pe] start argc=%d\n", argc);
    if (argc < 2) { fprintf(stderr, "usage: run_pe <image>\n"); return 2; }
    f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    file = (uint8_t*)malloc((size_t)sz);
    if (fread(file, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return 2; }
    fclose(f);

    fprintf(stderr, "[run_pe] loaded %ld bytes\n", sz);

    img = (uint8_t*)VirtualAlloc(NULL, 0x200000,
                                 MEM_RESERVE | MEM_COMMIT,
                                 PAGE_EXECUTE_READWRITE);
    if (!img) {
        fprintf(stderr, "VirtualAlloc failed (err %lu)\n",
                (unsigned long)GetLastError());
        return 2;
    }
    memset(img, 0xCC, 0x1000);      /* 头区先填 int3，便于发现跑飞 */

    if (is_elf(file)) {
        const uint64_t BASE = 0x400000ull;
        uint64_t e_entry = rd64(file + 0x18);
        uint64_t phoff   = rd64(file + 0x20);
        uint16_t phesz   = rd16(file + 0x36);
        uint16_t phnum   = rd16(file + 0x38);
        fprintf(stderr, "[run_pe] ELF64 entry=%llx phoff=%llx phnum=%u\n",
                (unsigned long long)e_entry, (unsigned long long)phoff, phnum);
        if (e_entry < BASE) { fprintf(stderr, "entry below base\n"); return 2; }
        entry_off = (uint32_t)(e_entry - BASE);
        for (i = 0; i < (int)phnum; ++i) {
            const uint8_t* p = file + phoff + (uint64_t)i * phesz;
            uint32_t type = rd32(p + 0x00);
            uint32_t flags = rd32(p + 0x04);
            uint64_t off = rd64(p + 0x08), va = rd64(p + 0x10);
            uint64_t fsz = rd64(p + 0x20), msz = rd64(p + 0x28);
            if (type != 1) continue;            /* 只要 PT_LOAD */
            if (va < BASE || va - BASE + msz > 0x200000) {
                fprintf(stderr, "segment out of range va=%llx msz=%llx\n",
                        (unsigned long long)va, (unsigned long long)msz);
                return 2;
            }
            fprintf(stderr, "[run_pe] LOAD va=%llx fsz=%llx msz=%llx fl=%x\n",
                    (unsigned long long)va, (unsigned long long)fsz,
                    (unsigned long long)msz, flags);
            memcpy(img + (va - BASE), file + off, (size_t)fsz);
            if (msz > fsz) memset(img + (va - BASE) + fsz, 0, (size_t)(msz - fsz));
            if (flags & 1) patch_traps(img + (va - BASE), (size_t)fsz);
        }
    } else if (file[0] == 'M' && file[1] == 'Z') {
        uint32_t pe = rd32(file + 0x3C);
        uint32_t nsec, optsz;
        if (file[pe] != 'P' || file[pe + 1] != 'E') {
            fprintf(stderr, "no PE sig\n"); return 2;
        }
        nsec = rd16(file + pe + 6);
        optsz = rd16(file + pe + 20);
        entry_off = rd32(file + pe + 24 + 16);
        memcpy(img, file, 0x200);       /* 只拷头部 */
        for (i = 0; i < (int)nsec; ++i) {
            const uint8_t* s = file + pe + 24 + optsz + i * 40;
            uint32_t vsz = rd32(s + 8), va = rd32(s + 12);
            uint32_t rsz = rd32(s + 16), rp = rd32(s + 20);
            if (va + vsz > 0x200000) { fprintf(stderr, "section too big\n"); return 2; }
            fprintf(stderr, "[run_pe] sect va=%x rsz=%x rp=%x vsz=%x\n", va, rsz, rp, vsz);
            memcpy(img + va, file + rp, rsz);
            if (vsz > rsz) memset(img + va + rsz, 0, vsz - rsz);
            patch_traps(img + va, rsz);
        }
    } else {
        fprintf(stderr, "unknown image format (need ELF64 or PE32+)\n");
        return 2;
    }

    /* guest 栈必须是当前线程真实栈里的一块：内核分发异常时校验
       StackLimit..StackBase，跑到 VirtualAlloc 的区域会报 BAD_STACK。 */
    memset((void*)stack, 0, sizeof(stack));
    {
        void* sp = (void*)((uint8_t*)stack + sizeof(stack) - 64);
        fprintf(stderr, "[run_pe] stack=%p..%p sp=%p\n", (void*)stack,
                (void*)((uint8_t*)stack + sizeof(stack)), sp);
        g_guest_sp = sp;
    }

    {
        PVOID h = AddVectoredExceptionHandler(1, veh);
        fprintf(stderr, "[run_pe] veh=%p entry=%p\n", h, (void*)(img + entry_off));
    }

    if (setjmp(g_jmp) == 0) {
        if (getenv("RUNPE_STUB")) {
            uint8_t* stub = (uint8_t*)VirtualAlloc(NULL, 0x1000,
                                MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            stub[0] = 0x0F; stub[1] = 0x0B;      /* ud2 */
            fprintf(stderr, "[run_pe] stub=%p, jumping\n", (void*)stub);
            guest_call(g_guest_sp, stub);
            fprintf(stderr, "[run_pe] stub returned?\n");
        }
        if (getenv("RUNPE_UD2")) {
            fprintf(stderr, "[run_pe] self ud2\n");
            __asm__ __volatile__("ud2");
            fprintf(stderr, "[run_pe] survived ud2\n");
        }
        if (getenv("RUNPE_SELFTEST")) {
            volatile int* q = (volatile int*)0;
            *q = 1;                 /* 故意触发 #PF，验证 VEH 链路 */
        }
        if (getenv("RUNPE_ENTRYUD2")) { img[entry_off] = 0x0F; img[entry_off+1] = 0x0B; }
        fprintf(stderr, "[run_pe] jumping to %p, sp=%p, bytes=%02x %02x %02x %02x\n",
                (void*)(img + entry_off), g_guest_sp,
                img[entry_off], img[entry_off+1], img[entry_off+2], img[entry_off+3]);
        guest_call(g_guest_sp, img + entry_off);
        fprintf(stderr, "[run_pe] guest returned without exit()\n");
        return 3;
    }
    fflush(stdout);
    if (g_exitcode != 0)
        fprintf(stderr, "[run_pe] exit code %d\n", g_exitcode);
    return g_exitcode == 0 ? 0 : 1;
}
