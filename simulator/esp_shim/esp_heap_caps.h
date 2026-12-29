#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define MALLOC_CAP_EXEC         (1<<0)
#define MALLOC_CAP_32BIT        (1<<1)
#define MALLOC_CAP_8BIT         (1<<2)
#define MALLOC_CAP_DMA          (1<<3)
#define MALLOC_CAP_SPIRAM       (1<<10)
#define MALLOC_CAP_INTERNAL     (1<<11)
#define MALLOC_CAP_DEFAULT      (1<<12)

static inline void *heap_caps_malloc(size_t sz, uint32_t caps) { (void)caps; return malloc(sz ? sz : 1); }
static inline void *heap_caps_aligned_alloc(size_t align, size_t sz, uint32_t caps) {
    (void)caps; void *p = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    if (posix_memalign(&p, align, sz ? sz : 1) != 0) return NULL;
    return p;
}
static inline void *heap_caps_calloc(size_t n, size_t sz, uint32_t caps) { (void)caps; return calloc(n ? n : 1, sz ? sz : 1); }
static inline void *heap_caps_realloc(void *p, size_t sz, uint32_t caps) { (void)caps; return realloc(p, sz); }
static inline void  heap_caps_free(void *p) { free(p); }
size_t heap_caps_get_free_size(uint32_t caps);
size_t heap_caps_get_total_size(uint32_t caps);
size_t heap_caps_get_largest_free_block(uint32_t caps);
size_t heap_caps_get_minimum_free_size(uint32_t caps);
