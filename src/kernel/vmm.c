/*
 * vmm.c - 每进程独立地址空间（x86-64 四级页表）
 *
 * 内核页表：低 4 GiB 用 2 MiB 大页 identity 映射，U/S=0。
 *           因为虚拟地址 == 物理地址，内核可以直接用物理地址访问
 *           任意页框、页表与用户缓冲区，不需要临时映射窗口。
 *
 * 进程页表：PML4 独立；PDPT[1..3] 复用内核的大页映射（U/S=0，
 *           ring3 不可访问）；PDPT[0] 指向该进程私有的 PD，
 *           其中 0..2 MiB / 2..4 MiB 仍是内核大页，
 *           4..6 MiB 用私有 PT 映射 PE 映像与用户栈（U/S=1），
 *           6..8 MiB 用私有 PT 作为 SYS_MAP_IO 窗口（U/S=1）。
 *           内核代码本身位于 1 MiB 处，在所有进程页表里都是
 *           U/S=0 的同一物理页，因此切换 CR3 后内核仍能执行。
 */
#include "kernel.h"

#define PTE_P   0x001
#define PTE_RW  0x002
#define PTE_US  0x004
#define PTE_PS  0x080
#define PAGE    4096ull
#define MASK    (~0xFFFull)

static u64 k_pml4[512] __attribute__((aligned(4096)));
static u64 k_pdpt[512] __attribute__((aligned(4096)));
static u64 k_pd[4][512] __attribute__((aligned(4096)));

u64 g_kernel_pml4_phys;

void vmm_init(void)
{
    u32 i, j;
    memset(k_pml4, 0, sizeof(k_pml4));
    memset(k_pdpt, 0, sizeof(k_pdpt));
    memset(k_pd,   0, sizeof(k_pd));

    k_pml4[0] = ((u64)k_pdpt & MASK) | PTE_P | PTE_RW;
    for (i = 0; i < 4; ++i)
        k_pdpt[i] = ((u64)&k_pd[i][0] & MASK) | PTE_P | PTE_RW;

    for (i = 0; i < 4; ++i)
        for (j = 0; j < 512; ++j)
            k_pd[i][j] = (((u64)i << 30) + ((u64)j << 21))
                       | (PTE_P | PTE_RW | PTE_PS);

    g_kernel_pml4_phys = (u64)k_pml4 & MASK;
    write_cr3(g_kernel_pml4_phys);
}

u64 vmm_new_space(void)
{
    u64 pml4  = pmm_alloc();
    u64 pdpt  = pmm_alloc();
    u64 pd0   = pmm_alloc();
    u64 pd4   = pmm_alloc();   /* 4..5 GiB 的私有 PD，给 FAT32 卷组用 2MiB 大页 */
    u64 pd5   = pmm_alloc();   /* 5..6 GiB 的私有 PD，给 GOP 帧缓冲用 2MiB 大页 */
    u64 pt_u  = pmm_alloc();
    u64 pt_io = pmm_alloc();
    u64* P;
    u64* D;
    u64* d0;
    u32 i;

    if (!pml4 || !pdpt || !pd0 || !pd4 || !pd5 || !pt_u || !pt_io)
        kpanic("vmm: out of memory while creating address space");

    P = (u64*)pml4;
    D = (u64*)pdpt;
    d0 = (u64*)pd0;

    /* U/S 必须在页表路径的每一级都为 1，ring3 才能访问用户窗口；
       内核大页 PDE 仍保留 U/S=0，隔离不受影响。 */
    P[0] = (pdpt & MASK) | PTE_P | PTE_RW | PTE_US;
    D[0] = (pd0  & MASK) | PTE_P | PTE_RW | PTE_US;
    D[1] = ((u64)&k_pd[1][0] & MASK) | PTE_P | PTE_RW;
    D[2] = ((u64)&k_pd[2][0] & MASK) | PTE_P | PTE_RW;
    D[3] = ((u64)&k_pd[3][0] & MASK) | PTE_P | PTE_RW;
    D[4] = (pd4  & MASK) | PTE_P | PTE_RW | PTE_US;
    D[5] = (pd5  & MASK) | PTE_P | PTE_RW | PTE_US;

    for (i = 0; i < 512; ++i) d0[i] = k_pd[0][i];   /* U/S=0 内核大页 */

    d0[2] = (pt_u  & MASK) | PTE_P | PTE_RW | PTE_US;  /* 4..6 MiB */
    d0[3] = (pt_io & MASK) | PTE_P | PTE_RW | PTE_US;  /* 6..8 MiB */

    memset((void*)pt_u,  0, PAGE);
    memset((void*)pt_io, 0, PAGE);
    memset((void*)pd4,   0, PAGE);   /* 默认不映射；VFS 进程单独整卷映射 */
    memset((void*)pd5,   0, PAGE);   /* 默认不映射；console 进程单独映射 GOP */
    return pml4;
}

/* 返回进程页表中 4 KiB 页表的物理地址；va 必须落在用户窗口内 */
static u64* user_pt(u64 cr3, u64 va, u64* base)
{
    u64* P = (u64*)cr3;
    u64* D = (u64*)(P[0] & MASK);
    u64* d0 = (u64*)(D[0] & MASK);

    if (va >= 0x400000ull && va < 0x600000ull) {
        *base = 0x400000ull;
        return (u64*)(d0[2] & MASK);
    }
    if (va >= 0x600000ull && va < 0x800000ull) {
        *base = 0x600000ull;
        return (u64*)(d0[3] & MASK);
    }
    /* 其余地址（Win32 兼容层的 DLL 装在 0x180000000、用户堆在
       0x1E000000 等）按需动态分配页目录与页表。
       硬件的四级走法是：PML4[0] -> PDPT[idx] -> PD[idx2] -> PT[idx3]，
       这里必须严格按这个层级填，不能错位：
         idx  = va >> 30   (PDPT 下标)
         idx2 = va >> 21   (PD 下标)
         idx3 = va >> 12   (PT 下标)
       PDPT[0] 是用户窗口、PDPT[1..3] 是内核大页、PDPT[4]/[5] 是
       卷组与帧缓冲，都不能挪用，所以只从 6 开始分配。 */
    {
        u64 idx = va >> 30;                 /* PDPT 下标 */
        u64* pd;
        u64 idx2;
        u64* pt;
        if (idx < 6 || idx > 511) return (u64*)0;
        pd = (u64*)(D[idx] & MASK);         /* PDPT[idx] = 页目录 */
        if (!pd) {
            u64 phys = pmm_alloc();
            if (!phys) return (u64*)0;
            memset((void*)phys, 0, 4096);
            D[idx] = phys | PTE_P | PTE_RW | PTE_US;
            pd = (u64*)phys;
        }
        idx2 = (va >> 21) & 0x1FF;         /* PD 下标 */
        pt = (u64*)(pd[idx2] & MASK);      /* PD[idx2] = 页表 */
        if (!pt) {
            u64 phys = pmm_alloc();
            if (!phys) return (u64*)0;
            memset((void*)phys, 0, 4096);
            pd[idx2] = phys | PTE_P | PTE_RW | PTE_US;
            pt = (u64*)phys;
        }
        *base = va & ~0x1FFFFFull;         /* 2 MiB 对齐（= PD 覆盖的起点） */
        return pt;
    }
}

int vmm_map_user(u64 cr3, u64 va, u64 phys)
{
    u64 base = 0;
    u64* pt = user_pt(cr3, va, &base);
    if (!pt) return -1;
    pt[(va - base) / PAGE] = (phys & MASK) | PTE_P | PTE_RW | PTE_US;
    invlpg(va);
    return 0;
}

int vmm_map_io(u64 cr3, u64 va, u64 phys, u32 pages)
{
    u32 i;
    /* 先整体校验范围，避免「写了前 128 项才发现越界」留下半套映射。
       FAT32 卷组有 68 MiB，必须走 vmm_map_ramdisk 的 2 MiB 大页窗口。 */
    if (!pages || pages > USER_IO_PAGES)
        return -1;
    if (va < USER_IO_BASE
        || va + (u64)pages * PAGE > USER_IO_BASE + (u64)USER_IO_PAGES * PAGE)
        return -1;
    for (i = 0; i < pages; ++i) {
        u64 v = va + (u64)i * PAGE;
        u64 base = 0;
        u64* pt = user_pt(cr3, v, &base);
        if (!pt) return -1;
        /* I/O 窗口一律 PWT|PCD：PCI MMIO 寄存器不能被缓存/写合并，
           否则网卡 CMD/STATUS 会读到过期值。VGA 文本区同样安全。 */
        pt[(v - base) / PAGE] =
            ((phys + (u64)i * PAGE) & MASK)
            | PTE_P | PTE_RW | PTE_US | 0x018;
        invlpg(v);
    }
    return 0;
}

/* 把 4 GiB 以上的 2 MiB 大页窗口映射整个 FAT32 卷组。
   只为 VFS 调用；其它进程的 PDPT[4] 保持全 0，天然隔离。 */
int vmm_map_ramdisk(u64 cr3, u64 phys, u64 size)
{
    u64* P = (u64*)cr3;
    u64* D;
    u64* pd4;
    u64 n;
    u32 i;

    if (!(P[0] & PTE_P)) return -1;
    D = (u64*)(P[0] & MASK);
    if (!(D[4] & PTE_P)) return -1;
    pd4 = (u64*)(D[4] & MASK);
    if (phys & 0x1FFFFFull) return -1;
    n = (size + 0x1FFFFFull) / 0x200000ull;
    if (n > 512) return -1;
    for (i = 0; i < (u32)n; ++i)
        pd4[i] = (phys + (u64)i * 0x200000ull)
               | (PTE_P | PTE_RW | PTE_US | PTE_PS);
    return 0;
}

/* 把 UEFI GOP 线性帧缓冲以 2 MiB 大页映射到 5..6 GiB 的私有窗口。
   phys 不要求 2 MiB 对齐：向下对齐后映射，用户态再加上 map_offset。
   帧缓冲是 MMIO，显式关缓存（PWT|PCD），避免写合并把像素留在 cache 里。
   只为调用 SYS_GOPINFO 的 console 建立，其它进程天然隔离。 */
int vmm_map_framebuffer(u64 cr3, u64 phys, u64 size)
{
    u64* P = (u64*)cr3;
    u64* D;
    u64* pd5;
    u64 base = phys & ~0x1FFFFFull;
    u64 n;
    u32 i;

    if (!phys || !size || !(P[0] & PTE_P)) return -1;
    D = (u64*)(P[0] & MASK);
    if (!(D[5] & PTE_P)) return -1;
    pd5 = (u64*)(D[5] & MASK);
    n = ((phys & 0x1FFFFFull) + size + 0x1FFFFFull) / 0x200000ull;
    if (n > 512) return -1;
    for (i = 0; i < (u32)n; ++i)
        pd5[i] = (base + (u64)i * 0x200000ull)
               | (PTE_P | PTE_RW | PTE_US | PTE_PS | 0x018);
    return 0;
}

u64 user_va_to_phys(u64 cr3, u64 va)
{
    u64 base = 0;
    u64* pt = user_pt(cr3, va, &base);
    u64 pte;
    if (!pt) {
        /* FAT32 卷组窗口：PDPT[4] -> PD -> 2 MiB 大页 PDE */
        u64 end = RAMDISK_IO_BASE + (u64)VOLUME_COUNT * VOLUME_SIZE_BYTES;
        u64* P;
        u64* D;
        u64 pde;
        if (va < RAMDISK_IO_BASE || va >= end) return 0;
        P = (u64*)cr3;
        if (!(P[0] & PTE_P)) return 0;
        D = (u64*)(P[0] & MASK);
        if (!(D[4] & PTE_P)) return 0;
        pde = ((u64*)(D[4] & MASK))[(va - RAMDISK_IO_BASE) >> 21];
        if (!(pde & PTE_PS)) return 0;
        return (pde & ~0x1FFFFFull) | (va & 0x1FFFFFull);
    }
    pte = pt[(va - base) / PAGE];
    if (!(pte & PTE_P)) return 0;
    return (pte & MASK) | (va & 0xFFFull);
}

int copy_from_user(struct thread* t, u64 uva, void* dst, u64 len)
{
    u8* d = (u8*)dst;
    while (len) {
        u64 phys = user_va_to_phys(t->cr3, uva);
        u64 chunk = PAGE - (uva & 0xFFFull);
        if (!phys) return -1;
        if (chunk > len) chunk = len;
        memcpy(d, (const void*)phys, chunk);
        uva += chunk; d += chunk; len -= chunk;
    }
    return 0;
}

int copy_to_user(struct thread* t, u64 uva, const void* src, u64 len)
{
    const u8* s = (const u8*)src;
    while (len) {
        u64 phys = user_va_to_phys(t->cr3, uva);
        u64 chunk = PAGE - (uva & 0xFFFull);
        if (!phys) return -1;
        if (chunk > len) chunk = len;
        memcpy((void*)phys, s, chunk);
        uva += chunk; s += chunk; len -= chunk;
    }
    return 0;
}
