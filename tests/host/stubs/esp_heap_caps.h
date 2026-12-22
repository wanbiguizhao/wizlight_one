/* host 单测替身：PSRAM 分配退化为 malloc，并统计存活块数用于泄漏检查。 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#define MALLOC_CAP_SPIRAM (1 << 0)
#define MALLOC_CAP_8BIT   (1 << 1)

extern size_t g_host_heap_live;      /* 当前未释放的 heap_caps_malloc 块数 */
void *heap_caps_malloc(size_t size, uint32_t caps);
void  heap_caps_free(void *p);