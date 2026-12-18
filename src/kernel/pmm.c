/*
 * pmm.c - 物理页帧分配器
 *
 * 管理 4 MiB .. 128 MiB 之间的 4 KiB 页帧，位图放在内核 BSS。
 * 1 MiB..4 MiB 留给内核镜像、boot payload 与初始化栈，
 * 因此不会与引导器放置的数据冲突。
 */
#include "kernel.h"

#define PAGE_SIZE   4096ull
#define PMM_PAGES   ((PMM_HEAP_END - PMM_HEAP_START) / PAGE_SIZE)

static u8  g_bitmap[PMM_PAGES];
static u64 g_hint;
static u64 g_used;

void pmm_init(void)
{
    memset(g_bitmap, 0, sizeof(g_bitmap));
    g_hint = 0;
    g_used = 0;
}

u64 pmm_alloc(void)
{
    u64 i;
    for (i = 0; i < PMM_PAGES; ++i) {
        u64 idx = (g_hint + i) % PMM_PAGES;
        if (g_bitmap[idx] == 0) {
            u64 phys = PMM_HEAP_START + idx * PAGE_SIZE;
            g_bitmap[idx] = 1;
            g_hint = idx + 1;
            ++g_used;
            /* identity 映射下可以直接清空该物理页 */
            memset((void*)phys, 0, PAGE_SIZE);
            return phys;
        }
    }
    return 0;
}

/* 分配 pages 个物理上连续的页。启动时堆是空的，顺序扫描即可找到连续块。
   页帧在 identity 映射下直接清零，供网卡 DMA 描述符环 / 收发缓冲使用。 */
u64 pmm_alloc_contig(u32 pages)
{
    u64 i, k, start;
    if (!pages || pages > 256) return 0;
    for (i = 0; i < PMM_PAGES; ++i) {
        u64 idx = (g_hint + i) % PMM_PAGES;
        if (g_bitmap[idx]) continue;
        if (idx + pages > PMM_PAGES) continue;
        for (k = 0; k < pages; ++k)
            if (g_bitmap[idx + k]) break;
        if (k != pages) continue;
        start = PMM_HEAP_START + idx * PAGE_SIZE;
        for (k = 0; k < pages; ++k) {
            g_bitmap[idx + k] = 1;
            ++g_used;
            memset((void*)(start + k * PAGE_SIZE), 0, PAGE_SIZE);
        }
        g_hint = idx + pages;
        return start;
    }
    return 0;
}

void pmm_free(u64 phys)
{
    u64 idx;
    if (phys < PMM_HEAP_START || phys >= PMM_HEAP_END) return;
    idx = (phys - PMM_HEAP_START) / PAGE_SIZE;
    if (g_bitmap[idx]) {
        g_bitmap[idx] = 0;
        --g_used;
    }
}

void pmm_stats(u64* total, u64* free_pages)
{
    if (total) *total = PMM_PAGES;
    if (free_pages) *free_pages = PMM_PAGES - g_used;
}
