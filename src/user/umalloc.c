/* ============================================================
 * ring3 简单堆分配器
 *
 * SYS_HEAPALLOC 只有 bump 语义（不释放），mbedTLS 等库需要
 * malloc/free 循环，所以在这里做一层 first-fit 空闲链表。
 * 大块 256 KiB 起从内核堆拿，内部按 8 字节对齐切块。
 * ============================================================ */
#include "umalloc.h"
#include "ulib.h"

#define CHUNK_BYTES     (256u * 1024u)
#define HDR_ALIGN       16u
#define HDR_BYTES       16u              /* 头：size + next，16 字节对齐 */
#define MIN_SPLIT       32u              /* 剩余小于它就不分裂 */

typedef struct blk {
    u64          size;                   /* 含头，8 字节对齐 */
    struct blk*  next;
} blk;

static blk* g_free;                      /* 空闲链表头 */
static u64  g_heap_left;                 /* 当前大块剩余字节 */
static u8*  g_heap_ptr;

/* 从内核再要一块内存，切碎后全部挂进空闲链表 */
static int grow_heap(void)
{
    blk* b = (blk*)sys_call1(SYS_HEAPALLOC, CHUNK_BYTES);
    u64 used;
    if (!b || (u64)b == (u64)-1) return 0;
    used = 0;
    while (used + HDR_BYTES + MIN_SPLIT <= CHUNK_BYTES) {
        blk* nb = (blk*)((u8*)b + used);
        nb->size = CHUNK_BYTES - used;
        nb->next = g_free;
        g_free = nb;
        used = CHUNK_BYTES;
    }
    return 1;
}

void* u_malloc(u64 size)
{
    blk *p, *prev;
    u64 need;
    if (!size) return 0;
    need = (size + HDR_ALIGN - 1) & ~(u64)(HDR_ALIGN - 1);
    need += HDR_BYTES;
    prev = 0;
    p = g_free;
    while (p) {
        if (p->size >= need) {
            /* 分裂：剩余够一个头 + 最小块就拆 */
            if (p->size - need >= HDR_BYTES + MIN_SPLIT) {
                blk* r = (blk*)((u8*)p + need);
                r->size = p->size - need;
                r->next = p->next;
                if (prev) prev->next = r;
                else      g_free = r;
                p->size = need;
            } else {
                if (prev) prev->next = p->next;
                else      g_free = p->next;
            }
            return (u8*)p + HDR_BYTES;
        }
        prev = p;
        p = p->next;
    }
    if (!grow_heap()) return 0;
    return u_malloc(size);
}

void u_free(void* p)
{
    blk* b;
    if (!p) return;
    b = (blk*)((u8*)p - HDR_BYTES);
    b->next = g_free;
    g_free = b;
}

void* u_calloc(u64 n, u64 size)
{
    void* p;
    u64 total = n * size;
    if (size && total / size != n) return 0;      /* 溢出 */
    p = u_malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void* u_realloc(void* p, u64 size)
{
    void* q;
    u64 old = 0;
    if (!p) return u_malloc(size);
    old = ((blk*)((u8*)p - HDR_BYTES))->size - HDR_BYTES;
    q = u_malloc(size);
    if (!q) return 0;
    memcpy(q, p, old < size ? old : size);
    u_free(p);
    return q;
}
