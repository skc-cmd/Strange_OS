/*
 * osdefs.h - StrangeOS 微内核公共 ABI
 *
 * 本文件是内核（ring0）与所有用户态服务 / 应用程序（ring3）之间
 * 唯一权威的接口定义。内核与用户态都使用 int 0x80 进入系统调用。
 *
 * 架构原则（微内核）：
 *   内核只提供：物理内存管理、地址空间、线程调度、同步 IPC、
 *               中断投递、PE32+ 映像加载。
 *   文件系统、控制台、键盘驱动、命令行、POSIX 语义全部在用户态服务中。
 *   POSIX 系统调用由内核原样打包成 IPC 消息转发给 VFS 服务，
 *   内核本身不解析文件描述符、路径或 FAT。
 */
#ifndef OSDEFS_H
#define OSDEFS_H

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef signed char        i8;
typedef short              i16;
typedef int                i32;
typedef long long          i64;

#ifndef NULL
#define NULL ((void*)0)
#endif

/* ============================================================
 * 一、系统调用号
 *    低区 = POSIX 兼容编号（与 x86-64 Linux 对齐，便于阅读）
 *    高区 = 微内核原生调用
 * ============================================================ */
#define SYS_READ          0
#define SYS_WRITE         1
#define SYS_OPEN          2
#define SYS_CLOSE         3
#define SYS_LSEEK         8
#define SYS_GETPID       39
#define SYS_EXECVE       59
#define SYS_EXIT         60
#define SYS_READDIR      78   /* 扩展：枚举目录（dir 命令） */
#define SYS_CHDIR        79   /* 扩展：切换当前目录（cd 命令） */
#define SYS_STAT         80   /* 扩展：查询文件信息 */

/* SYS_OPEN 的打开标志（与 POSIX 数值一致）。只读是 0。 */
#define O_RDONLY   0
#define O_WRONLY   1
#define O_RDWR     2
#define O_CREAT    0x40
#define O_TRUNC    0x200

/* --- 微内核原生系统调用 --- */
#define SYS_IPC_CALL    0x100 /* 发送消息并阻塞等待回复 */
#define SYS_IPC_RECV    0x101 /* 阻塞接收某 endpoint 的消息 */
#define SYS_IPC_REPLY   0x102 /* 回复指定线程并唤醒 */
#define SYS_IPC_SEND    0x103 /* 异步通知，不等待 */
#define SYS_IRQ_WAIT    0x104 /* 驱动等待硬件中断（用户态驱动） */
#define SYS_PORT_IN     0x105 /* 用户态驱动读 I/O 端口 */
#define SYS_PORT_OUT    0x106 /* 用户态驱动写 I/O 端口 */
#define SYS_MAP_IO      0x107 /* 把物理页映射到进程 0x600000 起的窗口 */
#define SYS_SPAWN       0x108 /* 启动期：按 boot module 名创建系统服务 */
#define SYS_BOOTINFO    0x109 /* 取回 boot_info 结构 */
#define SYS_MEMINFO     0x10A /* 物理内存统计 */
#define SYS_PSLIST      0x10B /* 进程列表（ps 命令），含 CPU tick 记账 */
#define SYS_YIELD       0x10C /* 主动让出 CPU */
#define SYS_GETTID      0x10D
#define SYS_SPAWN_IMAGE 0x10E /* 从调用者地址空间的 PE32+ 映像创建进程；
                                 a0=映像用户地址 a1=字节数 a2=程序名
                                 a3=命令行字符串用户地址（可为 0） */
#define SYS_IDLE        0x10F /* 系统空闲进程专用：让出 CPU 并计入 idle 时间 */
#define SYS_CPUINFO     0x110 /* CPU tick 统计，返回 {total, idle, busy} */
#define SYS_GOPINFO     0x111 /* 取回 UEFI GOP 帧缓冲信息，并映射进本进程地址空间 */
#define SYS_PORT_IN32   0x112 /* 用户态驱动读 32 位 I/O 端口（PCI 配置空间） */
#define SYS_PORT_OUT32  0x113 /* 用户态驱动写 32 位 I/O 端口 */
#define SYS_DMA_ALLOC   0x114 /* 分配物理连续页，返回物理基址（网卡 DMA 环） */
#define SYS_VTOP        0x115 /* 用户态虚拟地址 -> 物理地址 */
#define SYS_IRQ_BIND    0x116 /* 把指定 IRQ 线开放并转发到本进程 endpoint */
#define SYS_GETTIME     0x117 /* 取当前墙上时钟：返回 Unix 秒 */
#define SYS_SETTIME     0x118 /* 设置墙上时钟：a0 = Unix 秒 */
#define SYS_GETUID      0x119 /* 取当前用户 id（0 = 管理员） */
#define SYS_SETUID      0x11A /* 降级到指定 uid（只允许变小） */
#define SYS_MKDIR       0x11B /* 创建目录（转发给 VFS） */
#define SYS_USER_AUTH   0x11C /* 账户认证：a0=用户名 a1=口令 -> uid 或 -1 */
#define SYS_USER_ADD    0x11D /* 新增账户：a0=名 a1=口令 a2=home -> uid */
#define SYS_USER_DEL    0x11E /* 删除账户：a0=用户名 */
#define SYS_USER_LIST   0x11F /* 把账户表写进用户缓冲区（每行 name:uid:home） */
#define SYS_USER_LOGIN  0x120 /* 声明本进程的会话身份：a0 = uid（0 表示恢复管理员） */
#define SYS_SETOUT      0x121 /* 重定向本进程的 stdout：a0 = VFS 文件句柄（0 = 恢复） */
#define SYS_SETIN       0x122 /* 重定向本进程的 stdin：a0 = VFS 文件句柄（0 = 恢复） */
#define SYS_SHUTDOWN    0x123 /* 关机 */
#define SYS_REBOOT      0x124 /* 重启 */
#define SYS_LOAD_DLL    0x125 /* 把一个 PE 动态库装进指定进程并填好 IAT */
#define SYS_RESUME      0x126 /* 放行一个被挂起的进程（Win32 兼容层用） */
#define SYS_HEAPALLOC   0x127 /* 用户态堆：a0=字节数，返回用户虚拟地址 */
#define SYS_KLOG        0x128 /* 读内核环形日志：a0=用户缓冲 a1=容量 */
#define SYS_KLOGCLEAR   0x129 /* 清空内核环形日志 */
#define SYS_CRASHINFO   0x12A /* 读最近一次崩溃现场：a0=用户缓冲 a1=容量 */
#define SYS_LOAD_DLL32  0x12B /* 给 32 位进程装 PE32 动态库并填 4 字节 IAT */
#define SYS_REG_GET     0x12C /* 注册表：a0=键 a1=值名 a2=缓冲 a3=容量 */
#define SYS_REG_SET     0x12D /* 注册表：a0=键 a1=值名 a2=数据 */
#define SYS_REG_DEL     0x12E /* 注册表：a0=键 a1=值名 */
#define SYS_REG_LIST    0x12F /* 注册表：a0=缓冲 a1=容量，列出全部项 */

/* ---- FS 进阶（VFS 侧） ---- */
#define SYS_SYMLINK     0x130 /* 建符号链接：a0=链接路径 a1=目标路径 */
#define SYS_READLINK    0x131 /* 读链接目标：a0=路径 a1=缓冲 a2=容量 */
#define SYS_LINK        0x132 /* 建硬链接：a0=已有路径 a1=新路径 */
#define SYS_UNLINK      0x133 /* 删除目录项：a0=路径（共享簇链时只删项） */
#define SYS_LOCKFILE    0x134 /* 文件锁：a0=路径 a1=模式(0解锁 1共享 2独占) */
#define SYS_LOCKLIST    0x135 /* 列出当前文件锁：a0=缓冲 a1=容量 */
#define SYS_FSCK        0x136 /* 文件系统检查：a0=缓冲 a1=容量 */

/* ---- 设备框架（内核侧） ---- */
#define SYS_DEV_LIST    0x137 /* 列出设备：a0=缓冲 a1=容量 */
#define SYS_DEV_INFO    0x138 /* 设备详情：a0=名字 a1=缓冲 a2=容量 */
#define SYS_DEV_EVENT   0x139 /* a0=0 读事件日志(a1=缓冲 a2=容量)；a0=1 上报(a1=文本) */
#define SYS_DEV_REG     0x13A /* 驱动注册/注销：a0=名字 a1=类别 a2=驱动 a3=1注册/0注销 */
#define SYS_DEV_IRQ     0x13B /* IRQ 路由：a0=线路 a1=endpoint a2=设备名 a3=1绑定/0解绑 */
#define SYS_DEV_IRQLIST 0x13C /* IRQ 路由表：a0=缓冲 a1=容量 */

/* ---- 阻塞式输入等待（替代 shell 的 yield 轮询，让 PID 0 真正空闲） ---- */
#define SYS_WAIT_INPUT  0x13D /* 阻塞当前线程，直到 console 报告有按键 */
#define SYS_NOTIFY_INPUT 0x13E /* console 处理完按键后唤醒等待者 */
#define SYS_SETRES      0x13F /* 调整显示分辨率：a0=宽 a1=高，32bpp 线性帧缓冲 */
#define SYS_PCI_LIST    0x140 /* PCI 总线扫描结果：a0=缓冲 a1=容量 a2=起始索引 */
#define SYS_NOTICE_PUSH 0x141 /* 服务上报通知（不直接上屏）：a0=文本 a1=长度 */
#define SYS_NOTICE_LIST 0x142 /* 读取通知列表：a0=缓冲 a1=容量 */

/* 单个可执行映像上限。内核按页从调用者地址空间读取，不解析文件路径。
   mbedTLS 链接进 GET.ELF 后约 220 KB，上限放宽到 512 KB。 */
#define MAX_EXEC_IMAGE  (512u * 1024u)

/* ============================================================
 * 二、IPC
 * ============================================================ */
#define EP_KERNEL       0
#define EP_CONSOLE      1  /* 控制台 / 键盘驱动服务 */
#define EP_VFS          2  /* 文件系统 + POSIX 服务 */
#define EP_SHELL        3
#define EP_NET          4  /* 网卡驱动 + TCP/IP 协议栈服务（NETD.ELF） */
#define EP_MAX          16

/* 576 字节定长消息：单次可携带 512 字节负载。长目录清单另由
   READDIR 的游标分页保证「任意长度都不截断」，见 §6。 */
#define IPC_MSG_SIZE    576
#define IPC_DATA_MAX    512

/*
 * 定长消息。POSIX 请求的参数放在 a0..a3，字符串/数据放在 data[]。
 * 注意：该结构会由内核在用户态与内核态之间整块拷贝，
 *       因此大小固定为 IPC_MSG_SIZE。
 */
struct ipc_msg {
    u32 from;                 /* 发送者 tid，由内核填写 */
    u32 code;                 /* 请求码（一般是系统调用号） */
    u64 a0, a1, a2, a3;      /* POSIX 参数 */
    i64 ret;                  /* 返回值，由服务填写 */
    u32 len;                  /* data[] 有效长度 */
    u8  data[IPC_DATA_MAX];  /* 内联负载（字符串 / 读写的字节） */
    u8  pad[12];             /* 补齐到 256 字节 */
};

/* ============================================================
 * 三、引导信息 / PAYLOAD.BIN 布局
 *
 *  BIOS 引导扇区与 UEFI 加载器都做同一件事：
 *    把 PAYLOAD.BIN 原样放到物理地址 0x100000，
 *    然后 RDI = 0x100000，跳转到 boot_info.kernel_entry。
 *
 *  PAYLOAD.BIN:
 *    +0x0000  struct boot_info (= 头部，512 字节)
 *    +0x1000  kernel.bin (flat binary, 入口在首字节)
 *    +...     CONSOLE.ELF / VFS.ELF / SHELL.ELF / IDLE.ELF /
 *             RAMDSK.SPZ 等 boot modules，4KB 对齐。ramdisk 是稀疏包，
 *             由内核在长模式展开；完整卷组镜像另存于 ISO 根目录。
 *
 *  boot module 只放操作系统自带的服务与 ramdisk；用户程序是 FAT
 *  文件系统里的 EFI 文件，由 VFS 读出后经 SYS_SPAWN_IMAGE 装入。
 * ============================================================ */
#define PAYLOAD_MAGIC      0x53544F53u /* "STOS" */
#define PAYLOAD_VERSION    2
#define PAYLOAD_PHYS_BASE  0x100000ull
#define PAYLOAD_HDR_SIZE   0x1000
#define MODULE_MAX         8
#define MOD_NAME_MAX       16

#define MOD_TYPE_MODULE    1   /* 引导期 ring3 服务（CONSOLE/VFS/SHELL/IDLE/NETD），
                                 现在都是 ELF64 映像；内核按魔数自动分流装载 */
#define MOD_TYPE_RAMDISK   2   /* 稀疏 FAT32 卷组包，由内核在启动期展开 */
#define MOD_TYPE_DATA      3

/* 标准 FAT32 卷（68 MiB）里未分配簇与空闲 FAT 项几乎全是 0，
   所以 PAYLOAD.BIN 只需携带「非零 512 字节扇区」；开机时内核把
   稀疏包展开到 RAMDISK_PHYS_BASE，得到与 ISO 内镜像逐字节一致的卷组。
   格式：struct sparse_hdr + count * (u32 lba + 512 字节扇区数据)。 */
#define SPARSE_MAGIC       0x53505253u /* "SPRS" */
#define SPARSE_SECTOR      512u
struct sparse_hdr {
    u32 magic;
    u32 sector_size;
    u64 image_size;      /* 展开后的总字节数 */
    u32 count;           /* 非零扇区数 */
    u32 reserved;
};

#define BOOT_MODE_BIOS     1
#define BOOT_MODE_UEFI     2

struct boot_module {
    char name[MOD_NAME_MAX]; /* 8.3 大写名，例如 "CONSOLE.ELF" */
    u64  offset;             /* 相对 payload 起始的字节偏移 */
    u64  size;               /* 字节数 */
    u32  type;               /* MOD_TYPE_* */
    u32  flags;
};

/* UEFI 图形输出协议（GOP）帧缓冲。由 UEFI 加载器在 ExitBootServices
   之前通过 LocateProtocol 取得并写入 boot_info；BIOS 链全字段为 0。
   ring3 console 用 SYS_GOPINFO 取回本结构，内核同时把帧缓冲以 2 MiB
   大页映射到 GOP_IO_BASE 起始的私有窗口，用户态据此直接绘制文字。 */
struct gop_info {
    u64 fb_phys;             /* 帧缓冲物理地址（可能不是 2 MiB 对齐） */
    u64 fb_size;             /* 帧缓冲字节数 */
    u32 width;               /* 水平分辨率（像素） */
    u32 height;              /* 垂直分辨率（像素） */
    u32 stride;              /* 每行像素数 PixelsPerScanLine */
    u32 format;              /* 0=RGBX 1=BGRX 2=BitMask 3=BltOnly(不可用) */
    u32 red_mask;            /* PixelBitMask 模式下的 RGB 掩码 */
    u32 green_mask;
    u32 blue_mask;
    u32 reserved_mask;
    u64 map_offset;          /* fb_phys & 0x1FFFFF，用户态需加到 GOP_IO_BASE */
};

struct boot_info {
    u32 magic;               /* +0   PAYLOAD_MAGIC */
    u32 version;             /* +4 */
    u64 phys_base;           /* +8   payload 加载的物理地址 */
    u64 total_size;          /* +16 */
    u64 kernel_offset;       /* +24  相对偏移，固定 0x1000 */
    u64 kernel_size;         /* +32 */
    u64 kernel_entry;        /* +40  绝对地址（identity 映射） */
    u32 boot_mode;           /* +48  BOOT_MODE_* */
    u32 module_count;        /* +52 */
    u64 ramdisk_phys;        /* +56 */
    u64 ramdisk_size;        /* +64 */
    u64 mem_upper_kb;        /* +72  可用高端内存 KB */
    struct boot_module modules[MODULE_MAX]; /* +80 .. +400 */
    u64 ramdisk_sparse_phys; /* +400  稀疏包在内存中的物理地址 */
    u64 ramdisk_sparse_size; /* +408  稀疏包字节数 */
    struct gop_info gop;     /* +416 .. +472  UEFI GOP 帧缓冲（BIOS 链全 0） */
    u64 boot_unix_time;      /* +472  启动瞬间的 Unix 秒（引导链填，BIOS 链由内核补） */
    u8  reserved[32];        /* +480 .. +512 */
};

/* 展开后的卷组放在 128 MiB（紧接 PMM_HEAP_END 之后）；ring3 通过
   4 GiB 以上的 2 MiB 大页窗口整卷映射，不占用 6..8 MiB 的小 I/O 窗口。 */
#define RAMDISK_PHYS_BASE  0x08000000ull
#define RAMDISK_IO_BASE    0x100000000ull
/* GOP 帧缓冲窗口：PDPT[5] -> 5..6 GiB，用 2 MiB 大页映射，
   只有调用 SYS_GOPINFO 的 console 进程会建立该映射。 */
#define GOP_IO_BASE        0x140000000ull
#define GOP_BYTES_PER_PIXEL 4

/* ------------------------------------------------------------
 * 三之二、磁盘卷（Windows 风格盘符）
 *
 *  RAMDSK.IMG 是一个「卷组」：VOLUME_COUNT 个等长的标准 FAT32 卷首尾
 *  拼接（各 34 MiB / 68528 簇，>= 微软 FAT32 的 65525 簇下限）。内核
 *  启动期把稀疏包展开到 RAMDISK_PHYS_BASE，并只为 VFS 进程建立 4 GiB
 *  以上的 2 MiB 大页窗口；第 n 个卷的基址 = RAMDISK_IO_BASE +
 *  n * VOLUME_SIZE_BYTES。完整卷组镜像同时以 RAMDSK.IMG;1 放在 ISO
 *  根目录，可直接挂载验证，且与开机展开结果逐字节一致。
 *
 *    C:  系统卷（WINDOWS\SYSTEM32\SYSINFO.ELF ...）
 *    D:  数据卷（DATA\、USERS\、TOOLS\ ...）
 *
 *  路径规则与 CMD 一致：
 *    - 盘符大小写不敏感，C:\... 与 c:/... 等价；
 *    - '\' 与 '/' 都作为分隔符，VFS 统一规范化成 '\'；
 *    - 每个驱动器有独立的当前目录；输入 "D:" 切换当前驱动器，
 *      "CD D:\DATA" 只改 D: 的当前目录（与 CMD 行为相同）；
 *    - 不带盘符的路径按当前驱动器的当前目录解析。
 * ------------------------------------------------------------ */
#define VOLUME_COUNT       2
#define VOLUME_FIRST_LETTER 'C'   /* 卷 0 = C:, 卷 1 = D: */
#define VOLUME_SIZE_KB     34816        /* 34 MiB/卷，68528 簇 >= FAT32 下限 65525 */
#define VOLUME_SIZE_BYTES  ((u64)VOLUME_SIZE_KB * 1024ull)

/* ============================================================
 * 四、地址空间布局（每个 ring3 进程拥有独立 PML4）
 * ============================================================ */
#define KERNEL_LOAD_BASE   0x100000ull /* payload / 内核镜像 */
#define KERNEL_STACK_TOP   0x300000ull /* 内核初始化与 idle 用栈 */
/*
 * 页帧池必须从 8 MiB 起：进程页表的 4..6 MiB / 6..8 MiB 被用户映像与
 * SYS_MAP_IO 窗口占用了，若内核在这些地址上做 identity 访问会看错页。
 * 8 MiB 以上在内核 CR3 与所有进程 CR3 中都是同一组 U/S=0 的 2 MiB 大页。
 */
#define PMM_HEAP_START     0x800000ull
#define PMM_HEAP_END       0x08000000ull /* 128 MiB */
#define USER_IMAGE_BASE    0x400000ull /* PE32+ 映像基址（无需重定位） */
#define USER_STACK_TOP     0x580000ull /* 用户栈向下生长 */
/*
 * 命令行参数页：每个进程在 0x580000 处额外映射一页只读数据，内核在
 * 创建进程时把启动者给出的命令行原样拷进去（NUL 结尾，最多
 * USER_ARGS_MAX-1 字节）。没有参数时整页为 0，用户程序读到空串。
 * 放在栈顶之上、I/O 窗口之下，不占用栈空间，也不需要压栈/argv 摆布。
 */
/* 用户堆区：Win32 兼容层的 malloc/VirtualAlloc 落在这里 */
#define USER_HEAP_BASE  0x1E0000000ull  /* 6 GiB 以上，避开内核已占的页表项 */
#define USER_ARGS_BASE     0x580000ull
#define USER_ARGS_MAX      1024u
#define USER_IO_BASE       0x600000ull /* SYS_MAP_IO 映射窗口 */
#define USER_IO_PAGES      128         /* 512 KiB 小窗口：VGA / 用户态驱动用；
                                          68 MiB FAT32 卷组走 4 GiB 以上大页窗口 */
#define VGA_PHYS           0xB8000ull
#define VGA_TEXT_ROWS      25
#define VGA_TEXT_COLS      80

/* ============================================================
 * 五、用户态系统调用内联封装
 *    Linux 风格寄存器：rax=号, rdi/rsi/rdx/r10/r8/r9=参数
 *
 *    走 syscall 指令（0F 05），与 Linux x86-64 ABI 完全一致：
 *    同一个二进制拿到 Linux 上能直接跑，内核这边由
 *    start.S 的 syscall_entry 接管（EFER.SCE + LSTAR）。
 *    系统调用号也刻意对齐 Linux：0=read 1=write 60=exit。
 * ============================================================ */
static inline i64 sys_call6(i64 num, i64 a1, i64 a2, i64 a3,
                            i64 a4, i64 a5, i64 a6)
{
    i64 ret;
    register i64 p4 __asm__("r10") = a4;
    register i64 p5 __asm__("r8")  = a5;
    register i64 p6 __asm__("r9")  = a6;
    __asm__ volatile("syscall"
        : "=a"(ret)
        : "a"(num), "D"(a1), "S"(a2), "d"(a3),
          "r"(p4), "r"(p5), "r"(p6)
        : "memory", "rcx", "r11");
    return ret;
}
#define sys_call0(n)                    sys_call6((n),0,0,0,0,0,0)
#define sys_call1(n,a)                  sys_call6((n),(i64)(a),0,0,0,0,0)
#define sys_call2(n,a,b)                sys_call6((n),(i64)(a),(i64)(b),0,0,0,0)
#define sys_call3(n,a,b,c)              sys_call6((n),(i64)(a),(i64)(b),(i64)(c),0,0,0)

/* POSIX 兼容包装。
 * 消息负载是定长的，因此 read/write 在用户态自动分片，
 * 让 printf / type 等长输出也能完整穿过 IPC 转发层。 */
static inline i64 sys_write(int fd, const void* buf, u64 len)
{
    const u8* p = (const u8*)buf;
    u64 done = 0;
    while (done < len) {
        u64 n = len - done;
        i64 r;
        if (n > IPC_DATA_MAX) n = IPC_DATA_MAX;
        r = sys_call3(SYS_WRITE, fd, (i64)(u64)(p + done), (i64)n);
        if (r < 0) return r;
        if (r == 0) break;
        done += (u64)r;
    }
    return (i64)done;
}

static inline i64 sys_read(int fd, void* buf, u64 len)
{
    u8* p = (u8*)buf;
    u64 done = 0;
    while (done < len) {
        u64 n = len - done;
        i64 r;
        if (n > IPC_DATA_MAX) n = IPC_DATA_MAX;
        r = sys_call3(SYS_READ, fd, (i64)(u64)(p + done), (i64)n);
        if (r < 0) return r;
        if (r == 0) break;                 /* 暂无输入 / EOF */
        done += (u64)r;
        if (fd == 0) break;                /* 键盘一次只取一个字符 */
    }
    return (i64)done;
}

/* READDIR / STAT / CHDIR 的回复里带文本负载。内核按 a0=路径、
 * a1=buf、a2=cap 用 COPY_DATA 把 VFS 回复的 data 回写；a1=0 时只拿
 * ret（旧行为）。这里把容量夹到 IPC_DATA_MAX 并强制 NUL 结尾，
 * 避免回写被截断后字符串没有终止符。 */
static inline i64 posix_query(u32 num, const char* path, char* buf, u32 cap)
{
    i64 r;
    if (!buf || cap == 0) return -1;
    if (cap > IPC_DATA_MAX) cap = IPC_DATA_MAX;
    buf[0] = 0;
    r = sys_call3(num, (i64)(u64)path, (i64)(u64)buf, (i64)cap);
    buf[cap - 1] = 0;
    return r;
}
#define sys_readdir(path,buf,cap)     posix_query(SYS_READDIR,(path),(buf),(cap))
#define sys_stat(path,buf,cap)        posix_query(SYS_STAT,(path),(buf),(cap))
#define sys_chdir_query(path,buf,cap) posix_query(SYS_CHDIR,(path),(buf),(cap))

#define sys_open(path,flags)   sys_call2(SYS_OPEN,(path),(flags))
#define sys_close(fd)          sys_call1(SYS_CLOSE,(fd))
#define sys_exit(code)         sys_call1(SYS_EXIT,(code))
#define sys_getpid()           sys_call0(SYS_GETPID)

/* ============================================================
 * 六、服务间约定（VFS server 与 CONSOLE server 的消息语义）
 *
 *  POSIX 请求（内核 -> VFS, endpoint EP_VFS）
 *    a0/a1/a2/a3 原样保存用户态 syscall 参数；注意 a1 常常是
 *    **用户态 buffer 虚拟地址**，服务端绝不能把它当长度使用！
 *    内核已把用户数据拷进 data[]，m.len 才是有效/请求字节数。
 *    code = SYS_WRITE : a0=fd, m.len=有效长度, data=字节串
 *    code = SYS_READ  : a0=fd, m.len=请求长度, 回复 data=读到的字节
 *    code = SYS_OPEN  : data=路径(以 0 结尾)；回复 ret=fd 句柄
 *    code = SYS_CLOSE : a0=fd
 *    code = SYS_READDIR: data=路径；回复 data=格式化目录清单文本
 *    code = SYS_CHDIR : data=路径；回复 data=当前工作目录。
 *          路径为 "X:" 时表示切换当前驱动器（CMD 的 C:/D: 命令），
 *          空路径表示查询；带盘符的 CD 只改该盘的当前目录。
 *    code = SYS_STAT  : data=路径；回复 data="size=<n> attr=<x>"
 *    code = SYS_EXECVE: data=路径；VFS 从 FAT 读出 PE32+ 映像，
 *          调用 SYS_SPAWN_IMAGE 创建进程，回复 ret=新 tid
 *
 *    带回复负载的调用（READDIR / STAT / CHDIR）走 int 0x80 时，内核按
 *    a0=路径、a1=用户态接收 buffer、a2=buffer 容量，把回复 data 回写
 *    （COPY_DATA，最多 IPC_DATA_MAX 字节）；a1=0 时退化为「只取 ret」，
 *    与旧行为一致。用户态封装见 sys_readdir / sys_stat。
 *    另一种方式是 SYS_IPC_CALL(EP_VFS,&m) 自己收发整条消息，
 *    SHELL 的 DIR / TYPE / CD 用的就是这条直接 IPC 路径。
 *
 *    路径参数（见「三之二」）：支持 C:\DIR\FILE、c:/dir/file、
 *    \WINDOWS、相对路径与 . / ..；'\' 与 '/' 等价，盘符大小写不敏感，
 *    不存在的盘符一律返回 -1。每个盘的当前目录互相独立。
 *
 *    SYS_GETPID / SYS_EXIT 由内核原生处理（返回 tid / 标记线程退出），
 *    **不转发给 VFS**；VFS 里保留同名 case 只是兼容直接 IPC 客户端。
 *
 *  VFS -> CONSOLE（fd 0/1/2 转发）
 *    code = SYS_WRITE : data=要显示的字节
 *    code = SYS_READ  : 需要键盘字符；回复 data[0]=ASCII
 *    code = SYS_CLS   (=0x200) : 清屏
 *
 *  键盘：内核收到 IRQ1 后向 EP_CONSOLE 投递 code=0x201 的通知，
 *        扫描码放在 data[0]；console 优先使用 data[0]，
 *        SYS_PORT_IN(0x60) 仅在 data[0]==0 时作为兜底。
 *  鼠标：内核收到 IRQ12 后向 EP_CONSOLE 投递 code=0x206 的 3 字节包；
 *        console 维护绝对指针位置，绘制软件鼠标指针，并支持
 *        左键点击定位输入插入点 / 拖拽框选 / 右键粘贴。
 * ============================================================ */
#define MSG_CLS            0x200
#define MSG_IRQ_KEYBOARD   0x201
#define MSG_VOLUME         0x202 /* VFS：返回当前卷的卷标与序列号文本 */
#define MSG_IRQ_TIMER      0x203 /* 内核 PIT 每 50 tick 投递：光标闪烁+帧率统计（勿改每 tick，会塞爆全局 IPC 队列） */
#define MSG_CLIP_GET       0x204 /* console：分页读取系统剪贴板 */
#define MSG_CLIP_SET       0x205 /* console：写入系统剪贴板 / 清空 */
#define MSG_IRQ_MOUSE      0x206 /* 内核 IRQ12 -> console：PS/2 鼠标数据包 */
#define MSG_IRQ_DEVICE     0x220 /* 内核 -> 驱动服务：已登记 IRQ 线触发（data[0]=线路，后跟设备名） */
#define MSG_FONT_LIST      0x207 /* shell -> console：列出可用字体 */
#define MSG_FONT_SET       0x208 /* shell -> console：切换字体（data=短名） */
#define MSG_FONT_INIT      0x209 /* shell -> console：VFS 就绪后加载 C:\FONTS 字库 */
#define MSG_IRQ_NET        0x20A /* 内核 -> NETD：网卡中断 */
#define MSG_NET_TICK       0x20B /* 内核 -> NETD：PIT 定时（重传 / ARP 老化） */

/* ---- NETD.ELF 提供的网络服务（shell -> EP_NET，同步 IPC_CALL） ----
 * 所有回复都把可读文本放在 data[]（<=512 字节），超长用 a2=more/a3=游标分页。
 * 网络配置、ARP、路由、socket 状态全部由 ring3 协议栈维护，内核不解析包。 */
#define MSG_NET_INFO       0x210 /* IPCONFIG：IPv4/IPv6/MAC/网关/DNS/收发统计 */
#define MSG_NET_PING       0x211 /* PING <host> / PING6 <host>：data=目标 */
#define MSG_NET_ARP        0x212 /* ARP -A：邻居缓存 */
#define MSG_NET_ROUTE      0x213 /* ROUTE PRINT：路由表 */
#define MSG_NET_STAT       0x214 /* NETSTAT：socket / TCP 连接表 */
#define MSG_NET_DNS        0x215 /* NSLOOKUP <name>：DNS A / AAAA 查询 */
#define MSG_NET_SOCKET     0x216 /* SOCKET <tcp|udp> <port>：创建端点 */
#define MSG_NET_CONNECT    0x217 /* CONNECT <fd> <host> <port>：建连 */
#define MSG_NET_SEND       0x218 /* SEND <fd> <text>：发数据 */
#define MSG_NET_RECV       0x219 /* RECV <fd>：取已收到的数据 */
#define MSG_NET_CLOSE      0x21A /* CLOSE <fd> */
#define MSG_NET_HTTP       0x21B /* HTTPGET <host> <path>：TCP 上的 HTTP/1.0 */
#define MSG_NET_DHCP       0x21C /* IP /RENEW：重新发起 DHCP */
#define MSG_NET_SETIP      0x21D /* IPCONFIG /SET <ip> <mask> <gw>：静态配置 */
#define MSG_NET_NTP        0x21E /* NTP：查询校时状态（开机自动同步 time.baidu.com） */
#define MSG_CODEPAGE       0x21F /* CHCP：查询/切换系统文本编码（65001=UTF-8, 936=GBK） */
#define MSG_CONSOLE_RAW    0x20F /* texte 等全屏程序：a0=1 原始按键模式，0 恢复；
                                    原始模式下方向键转成 ANSI 序列，字符不回显 */
#define MSG_CONSOLE_SETRES 0x231 /* 调整分辨率：a0=宽 a1=高，console 执行并回复 */
#define MSG_CONSOLE_LANG   0x232 /* 切换界面语言：a0=0 中文 / 1 英文，data=用户名 */
#define MSG_CONSOLE_FPS    0x233 /* 查询显示刷新帧率：回复 a0=最近一秒帧数 */

/* ---- 下载器/程序友好的二进制网络接口（参数在 a0..a2，负载在 data） ---- */
#define MSG_NET_SOCKBIN    0x234 /* a0=proto(6=TCP/17=UDP) a1=本地端口(0=自动)；回复 ret=fd */
#define MSG_NET_CONNBIN    0x235 /* a0=fd a1=IPv4(网络序4字节) a2=端口；阻塞到连上或超时，ret=0/-1 */
#define MSG_NET_SENDBIN    0x236 /* a0=fd，data=字节；ret=已发送字节数 */
#define MSG_NET_RECVBIN    0x237 /* a0=fd a1=期望字节数；data=收到的字节，ret=实际数（0=暂无） */
#define MSG_NET_CLOSEBIN   0x238 /* a0=fd */
#define MSG_NET_DNSBIN     0x239 /* data=域名；回复 data[0..3]=IPv4(网络序)，ret=0/-1 */

/* ---- 下载器段调度（状态放 netd，worker/主控都经 IPC 访问） ---- */
#define MSG_DL_INIT        0x23A /* a0=key；建调度槽，ret=0/-1 */
#define MSG_DL_NEXT        0x23B /* a0=key；领取下一段：ret=段号 / -1(全完成) / -2(探测总大小) / -3(无此槽) / -5(已有worker在探测，稍等) */
#define MSG_DL_REPORT      0x23C /* a0=key a1=段号 a2=1成功/0失败(失败段重新开放) */
#define MSG_DL_SETTOTAL    0x23D /* a0=key a1=总字节数 a2=段大小；建段表，ret=段数 */
#define MSG_DL_STATUS      0x23E /* a0=key；ret=done*0x10000+fail，data[0]=探测完成标志 */

/* 网卡 IRQ 线由驱动从 PCI 配置空间 0x3C 读出后经 SYS_IRQ_BIND 告知内核，
   内核不硬编码 IRQ 号；QEMU e1000 通常落在 PCI INTA -> IRQ 11。 */

/* 鼠标数据（MSG_IRQ_MOUSE，m.len=3）：
 *   data[0] = 按键位（bit0 左、bit1 右、bit2 中）
 *   data[1] = dx（8 位有符号，屏幕向右为正，内核已换算）
 *   data[2] = dy（8 位有符号，屏幕向下为正，内核已把 PS/2 的 Y 轴取反）
 * 内核只做字节打包与投递，绝对坐标、光标绘制、命中测试全部在
 * 用户态 console 服务里完成。 */

/* ---- 长文本分页约定 ----
 * READDIR（直接 IPC，a2 在 POSIX 转发路径里是 buffer 容量，不能占用）：
 *   请求 m.a3 = 起始行号（首包 0）；
 *   回复 m.a2 = 1 表示还有后续包，0 表示结束；m.a3 = 下一包起始行号。
 * CLIP（console 专属消息，不走 POSIX 转发）：
 *   请求 m.a2 = 起始字节偏移；回复 m.a2 = more，m.a3 = 下一偏移。
 * 每包只在整行/整块边界结束，绝不在半行处切断。
 * 这样即使 IPC 负载只有 IPC_DATA_MAX 字节，任意长输出也不会截断。 */

/* 进程状态（SYS_PSLIST 返回） */
#define PROC_STATE_RUNNING 1
#define PROC_STATE_READY   2
#define PROC_STATE_BLOCKED 3
#define PROC_STATE_DEAD    4

struct proc_info {
    u32 tid;
    u32 state;
    u64 entry;
    char name[MOD_NAME_MAX];
    u64 cpu_ticks;              /* 累计时钟 tick */
    u32 is_idle;                /* 1 = System Idle Process */
    u32 uid;                    /* 属主用户 id（0 = 管理员） */
    u32 sess_uid;               /* 当前登录身份（0 = 管理员会话） */
};

#endif /* OSDEFS_H */
