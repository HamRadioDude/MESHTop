// MESHtop on Linux: one kind of memory. The numbers main.cpp logs report the process's free memory.
#pragma once
#include <cstddef>
#include <cstdlib>

#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_8BIT 4

size_t heap_caps_get_free_size(unsigned caps);
inline size_t heap_caps_get_minimum_free_size(unsigned caps) { return heap_caps_get_free_size(caps); }
inline size_t heap_caps_get_largest_free_block(unsigned caps) { return heap_caps_get_free_size(caps); }
inline void *heap_caps_malloc(size_t n, unsigned) { return malloc(n); }
inline void *heap_caps_calloc(size_t n, size_t sz, unsigned) { return calloc(n, sz); }
inline void heap_caps_free(void *p) { free(p); }
