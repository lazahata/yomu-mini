#pragma once

#include <stddef.h>
#include <stdlib.h>

#define MALLOC_CAP_8BIT 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_INTERNAL 4

inline void* heap_caps_malloc(const size_t size, int) { return malloc(size); }
inline void heap_caps_free(void* p) { free(p); }
inline size_t heap_caps_get_free_size(int) { return static_cast<size_t>(64) * 1024 * 1024; }
inline size_t heap_caps_get_largest_free_block(int) { return static_cast<size_t>(64) * 1024 * 1024; }
