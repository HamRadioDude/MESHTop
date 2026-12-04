// MESHtop on Linux: one kind of memory. The numbers main.cpp logs report the process's free memory.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_8BIT 4
#define MALLOC_CAP_DMA 8

size_t heap_caps_get_free_size(unsigned caps);
inline size_t heap_caps_get_minimum_free_size(unsigned caps) { return heap_caps_get_free_size(caps); }
inline size_t heap_caps_get_largest_free_block(unsigned caps) { return heap_caps_get_free_size(caps); }
inline void *heap_caps_malloc(size_t n, unsigned) { return malloc(n); }
inline void *heap_caps_calloc(size_t n, size_t sz, unsigned) { return calloc(n, sz); }
inline void heap_caps_free(void *p) { free(p); }

// main.cpp registers a hook that logs failed allocations. malloc has no such hook, so it never fires here.
typedef void (*esp_alloc_failed_hook_t)(size_t size, uint32_t caps, const char *function_name);
inline int heap_caps_register_failed_alloc_callback(esp_alloc_failed_hook_t) { return 0; }
