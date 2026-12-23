/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// Memory protection constants; see OS::mprotect() in os_windows.cpp.

#ifndef _COMPAT_WINDOWS_SYS_MMAN_H
#define _COMPAT_WINDOWS_SYS_MMAN_H

#define PROT_NONE   0
#define PROT_READ   1
#define PROT_WRITE  2
#define PROT_EXEC   4

#endif // _COMPAT_WINDOWS_SYS_MMAN_H
