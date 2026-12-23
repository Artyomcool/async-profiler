/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _COMPAT_WINDOWS_STDLIB_H
#define _COMPAT_WINDOWS_STDLIB_H

#include_next <stdlib.h>

// Memory returned by these functions is released with free(),
// so they cannot be mapped to _aligned_malloc(). Alignment is not honored.
static inline void* compat_aligned_alloc(size_t alignment, size_t size) {
    return malloc(size);
}

static inline int compat_posix_memalign(void** memptr, size_t alignment, size_t size) {
    return (*memptr = malloc(size)) != 0 ? 0 : 12;
}

#define aligned_alloc   compat_aligned_alloc
#define posix_memalign  compat_posix_memalign

#endif // _COMPAT_WINDOWS_STDLIB_H
