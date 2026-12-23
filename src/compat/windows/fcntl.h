/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _COMPAT_WINDOWS_FCNTL_H
#define _COMPAT_WINDOWS_FCNTL_H

#include_next <fcntl.h>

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
