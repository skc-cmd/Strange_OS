/*
 * kernel.h - 微内核内部接口
 *
 * 内核（ring0）只实现五件事：
 *   1. 物理页帧分配         pmm.c
 *   2. 地址空间 / 页表      vmm.c
 *   3. 线程与上下文切换      sched.c + start.S
 *   4. 同步 IPC             ipc.c
 *   5. 中断投递与系统调用   irq.c / syscall.c（POSIX 调用只做转发）
 *
 * 文件系统、控制台、键盘驱动、shell 全部是 ring3 服务，见 ../user/。
 */
#ifndef KERNEL_H
#define KERNEL_H

#include "osdefs.h"

/* 与 start.S 中 isr_common 的 push 顺序严格一致（22 个 u64 = 176 字节） */
struct trap_frame {
    u64 rax, rbx, rcx, rdx, rsi, rdi, rbp;
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 vector;
    u64 error;
    /* 以下 5 项由 CPU 在 ring3 -> ring0 时压栈 */
    u64 rip, cs, rflags, rsp, ss;
};

#define MAX_THREADS     16
#define KSTACK_SIZE     4096
/* 栈顶是 0x580000：必须把 0x500000..0x580000 整段 512 KiB 映射完，
   否则 iretq 之后第一条压栈指令就在未映射页上触发 #PF。 */
#define USER_STACK_PAGES 128
#define IRQ_TIMER       0x20
#define IRQ_KEYBOARD    0x21
#define IRQ_MOUSE       0x2C    /* 从片 IRQ12 -> 0x20 + 12 */
#define VEC_SYSCALL     0x80

/* 阻塞唤醒时，内核如何把回复写回目标线程 */
#define COPY_NONE       0   /* 只写 tf->rax */
#define COPY_MSG        1   /* 把整个 ipc_msg 拷到 user_buf */
#define COPY_DATA       2   /* 把 msg.data[0..len) 拷到 user_buf */

/* Win32 兼容层：一个 PE 映像依赖的动态库与它的 IAT 位置 */
#define MAX_PE_DLLS 8
struct pe_dll_ref {
    char dll[16];        /* 依赖的 DLL 名（大写） */
    u32  iat_rva;        /* IAT 在主映像里的 RVA */
    u32  oft_rva;        /* 导入名表 RVA（0 表示只按序号导入） */
};

struct thread {
    u32 tid;
    u32 state;
    char name[MOD_NAME_MAX];
    u64 entry;
    u64 cr3;                    /* 进程页表（物理地址） */
    u64 kstack_phys;            /* 内核栈物理基址 */
    u64 kstack_top;             /* TSS.rsp0 */
    struct trap_frame* tf;      /* 该线程内核栈上的陷阱帧 */
    u64 user_buf;               /* 阻塞时用户态接收缓冲 */
    u32 user_len;
    u32 copy_mode;              /* COPY_* */
    u32 wait_ep;                /* SYS_IPC_RECV 等待的 endpoint */
    u32 wait_tid;               /* SYS_IPC_CALL 等待的回复方 */
    u32 wait_irq;               /* SYS_IRQ_WAIT */
    u32 wait_input;             /* SYS_WAIT_INPUT：等 console 有输入 */
    u32 timeslice;
    u64 cpu_ticks;              /* 该进程累计占用的时钟 tick */
    u32 is_idle;                /* 1 = System Idle Process (PID 0) */
    u32 uid;                    /* 属主用户 id：0 = 管理员，其余为普通用户 */
    u32 sess_uid;               /* 当前登录身份：登录后由 shell 设置，子进程继承 */
    u32 out_fd;                  /* stdout 重定向到的 VFS 文件句柄（0 = 不重定向） */
    u64 pe_base;                 /* PE 映像基址（Win32 兼容层用） */
    u64 heap_ptr;                /* 用户堆的下一个可用地址 */
    u32 pe_suspended;            /* 1 = 等待 DLL 装好再启动 */
    u32 is_pe;                   /* 1 = Windows PE 映像（走 MS ABI 入口） */
    u32 is_pe32;                 /* 1 = PE32（32 位兼容模式），系统调用走 i386 ABI */
    struct pe_dll_ref pe_dlls[MAX_PE_DLLS];
    u32 pe_ndlls;
    u64 gs_base;               /* IA32_GS_BASE 指向的 TEB（Win32 兼容层） */
    u32 in_fd;                   /* stdin 重定向来源的 VFS 文件句柄（0 = 不重定向） */
    u64 args_phys;              /* 命令行参数页物理地址（0x580000 处） */
    struct ipc_msg inbox;
    int  has_inbox;
    struct thread* qnext;       /* 就绪队列 */
};

/* ---------------- 全局 ---------------- */
extern struct boot_info* g_boot;
extern struct thread g_threads[MAX_THREADS];
extern struct thread* g_current;
extern struct thread* g_idle;
extern u64 g_cpu_ticks;         /* 时钟中断总 tick 数 */
extern u64 g_idle_ticks;        /* 其中落在 System Idle Process 上的 tick */
extern u64 g_kernel_pml4_phys;
extern u32 g_endpoint_owner[EP_MAX];
extern u64 g_gdt[10];
extern u64 g_tss_rsp0;
extern u8  g_tss[];
extern u8  isr_stub_base[];

/* ---------------- util.c ---------------- */
void*  memset(void* d, int c, u64 n);
void*  memcpy(void* d, const void* s, u64 n);
int    memcmp(const void* a, const void* b, u64 n);
u64    strlen(const char* s);
int    strcmp(const char* a, const char* b);
int    strncmp(const char* a, const char* b, u64 n);
char*  strncpy(char* d, const char* s, u64 n);
void   str_toupper(char* s);
void   kprintf(const char* fmt, ...);
void   kpanic(const char* why);

/* ---------------- start.S 导出的底层例程 ---------------- */
void   gdt_load(void* gdtr);
void   idt_load(void* idtr);
void   tss_load(u16 sel);
void   write_cr3(u64 val);
u64    read_cr3(void);
void   invlpg(u64 va);
u8     port_in(u16 port);
void   port_out(u16 port, u8 val);
u32    port_in32(u16 port);
void   port_out32(u16 port, u32 val);
void   enter_ring3(struct trap_frame* tf);
extern void isr_syscall(void);
extern void isr_default(void);
extern void syscall_entry(void);      /* syscall 指令入口（ELF 程序） */

/* ---------------- klog.c（环形日志 + 崩溃转储） ---------------- */
void   klog_put(const char* s, u32 len);
u32    klog_read(char* dst, u32 cap);
void   klog_clear(void);
int    notice_push(const char* s, u32 len);
u32    notice_read(char* dst, u32 cap);
void   notice_clear(void);
u32    notice_count(void);
void   crash_record(struct trap_frame* tf, u32 vec, const char* why);
u32    crash_copy(char* dst, u32 cap);
u32    crash_valid(void);
void   crash_clear(void);

/* ---------------- dev.c（统一设备框架） ---------------- */
void   dev_init(void);
int    dev_register(const char* name, const char* cls, const char* driver,
                    u8 irq, u8 hotplug, u64 io_base, u64 mmio_base);
int    dev_unregister(const char* name);
void   dev_event(const char* kind, const char* name);
u32    dev_list_text(char* dst, u32 cap, u32 start, u32* next_out);
u32    dev_info_text(const char* name, char* dst, u32 cap);
u32    dev_events_text(char* dst, u32 cap);
int    dev_count(void);
int    dev_irq_bind(u8 line, u8 ep, const char* dev, u32 owner);
int    dev_irq_unbind(u8 line);
void   dev_irq_count(u8 line);
void   dev_irq_notify(u8 line);
u32    dev_irq_text(char* dst, u32 cap);
void   dev_pci_scan(void);
u32    dev_pci_text(char* dst, u32 cap, u32 start, u32* next_out);

/* ---------------- clock.c ---------------- */
void   clock_init(struct boot_info* bi);
u64    kernel_now_unix(void);       /* 当前墙上时钟（Unix 秒） */
u64    rtc_read_unix(void);
void   rtc_write_unix(u64 t);
void   clock_set_unix(u64 t);
extern u64 g_unix_at_boot;

/* ---------------- MSR（IA32_GS_BASE 等） ---------------- */
#define MSR_GS_BASE 0xC0000101ull

static inline void wrmsr(u32 msr, u64 v)
{
    __asm__ volatile("wrmsr" ::
                     "c"(msr), "a"((u32)v), "d"((u32)(v >> 32)));
}

static inline u64 rdmsr(u32 msr)
{
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | (u64)lo;
}

/* ---------------- pmm.c ---------------- */
void   pmm_init(void);
u64    pmm_alloc(void);          /* 返回已清零的物理页，失败返回 0 */
u64    pmm_alloc_contig(u32 pages); /* 物理连续页块（网卡 DMA 描述符环） */
void   pmm_free(u64 phys);
void   pmm_stats(u64* total, u64* free);

/* ---------------- vmm.c ---------------- */
void   vmm_init(void);           /* 建立内核 identity 页表并加载 CR3 */
u64    vmm_new_space(void);      /* 创建进程 PML4，返回物理地址 */
int    vmm_map_user(u64 cr3, u64 va, u64 phys);
int    vmm_map_io(u64 cr3, u64 va, u64 phys, u32 pages);
int    vmm_map_ramdisk(u64 cr3, u64 phys, u64 size);
int    vmm_map_framebuffer(u64 cr3, u64 phys, u64 size);
u64    user_va_to_phys(u64 cr3, u64 va);
int    copy_from_user(struct thread* t, u64 uva, void* dst, u64 len);
int    copy_to_user(struct thread* t, u64 uva, const void* src, u64 len);

/* ---------------- proc.c ---------------- */
void   proc_init(void);
int    proc_create(const char* name, const u8* image, u64 size);
int    proc_create_from_user(const char* name, struct thread* src,
                             u64 uva, u64 size, const char* cmdline,
                             u32 sess_uid, u32 out_fd, u32 in_fd);
int    proc_spawn_by_name(const char* name);
int    pe_load_dll(struct thread* t, struct thread* src, u64 uva, u64 size,
                   const char* dll_name);
int    pe32_load_dll(struct thread* t, struct thread* src, u64 uva, u64 size,
                     const char* dll_name);
struct thread* proc_find(u32 tid);
const u8* boot_module_data(const char* name, u64* size);

/* ---------------- ipc.c ---------------- */
void   ipc_init(void);
int    ipc_deliver(u32 ep, const struct ipc_msg* m);   /* 返回是否立即投递 */
int    ipc_try_recv(u32 ep, struct ipc_msg* m);        /* 非阻塞取一条排队消息 */
int    ipc_reply(u32 tid, struct ipc_msg* m, u32 sender_tid);
int    ipc_queued(u32 ep, u32 code);                   /* 队列里是否已有同 ep+code 消息 */
void   ipc_endpoint_bind(u32 ep, u32 tid);
void   wake_with_msg(struct thread* t, const struct ipc_msg* m);

/* ---------------- sched.c ---------------- */
void   sched_init(void);
void   sched_ready(struct thread* t);
struct trap_frame* sched_pick(struct trap_frame* cur_tf);
void   sched_block_current(u32 copy_mode, u64 user_buf, u32 user_len);

/* ---------------- irq.c ---------------- */
void   irq_init(void);
void   irq_eoi(u8 irq);
void   irq_keyboard(void);       /* IRQ1：把扫描码投递给 console 驱动 */
int    irq_take_key(u8* out);    /* 取一个待处理的键盘扫描码 */
void   irq_mouse(void);          /* IRQ12：把 PS/2 三字节包投递给 console 驱动 */
void   irq_bind_net(u8 line);    /* NETD 声明网卡 IRQ 线，开 PIC 并允许转发 */
void   irq_unmask_line(u8 line);/* 设备框架：开放/屏蔽一条 PIC IRQ 线 */
void   irq_mask_line(u8 line);
u8     irq_net_line(void);
void   irq_net(void);            /* 网卡 IRQ -> EP_NET 通知 */
void   irq_net_tick(void);       /* PIT：重置 IRQ 风暴计数 */

/* ---------------- syscall.c ---------------- */
void   syscall_handle(struct trap_frame* tf);

/* ---------------- main.c ---------------- */
void   kernel_main(struct boot_info* bi);
struct trap_frame* dispatch_trap(struct trap_frame* tf);

/* GDT / IDT / TSS 数据（main.c 引用 start.S 中定义的符号） */
#define GDT_NULL    0x00
#define GDT_KCODE   0x08
#define GDT_KDATA   0x10
#define GDT_UCODE   0x18
#define GDT_UDATA   0x20
#define GDT_TSS     0x28
#define SEL_UCODE   (GDT_UCODE | 3)
#define SEL_UDATA   (GDT_UDATA | 3)
/* GDT[7]：32 位兼容模式（L=0, D=1）的用户代码段。
   long mode 下用 iretq 跳到这个段，CPU 自动进入 IA-32e compat mode。 */
#define GDT_UCODE32 0x38
#define SEL_UCODE32 (GDT_UCODE32 | 3)

#endif /* KERNEL_H */
