/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _COMPAT_WINDOWS_FCNTL_H
#define _COMPAT_WINDOWS_FCNTL_H

#include_next <fcntl.h>

// Files are opened in text mode by default on Windows, which corrupts binary output.
// The profiler never needs newline translation.
#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR
#define O_RDONLY  (_O_RDONLY | _O_BINARY)
#define O_WRONLY  (_O_WRONLY | _O_BINARY)
#define O_RDWR    (_O_RDWR | _O_BINARY)

#ifndef F_SETFL
#  define F_GETFL     3
#  define F_SETFL     4
#endif
#ifndef O_NONBLOCK
#  define O_NONBLOCK  0x4000
#endif

// File status flags cannot be changed on Windows
static inline int fcntl(int fd, int cmd, ...) {
    return -1;
}

#endif // _COMPAT_WINDOWS_FCNTL_H
