/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// POSIX I/O functions missing in the Windows C runtime.
// Implemented in os_windows.cpp.

#ifndef _COMPAT_WINDOWS_UNISTD_H
#define _COMPAT_WINDOWS_UNISTD_H

#include_next <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset);
int pipe(int fds[2]);

#ifdef __cplusplus
}
#endif

#endif // _COMPAT_WINDOWS_UNISTD_H
