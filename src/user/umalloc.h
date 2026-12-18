/* ring3 简单堆分配器：SYS_HEAPALLOC 大块 + first-fit 空闲链表。
   供下载器 / mbedTLS 等需要动态内存的程序使用。 */
#ifndef U_MALLOC_H
#define U_MALLOC_H

#include "osdefs.h"

void* u_malloc(u64 size);
void  u_free(void* p);
void* u_calloc(u64 n, u64 size);
void* u_realloc(void* p, u64 size);

#endif
