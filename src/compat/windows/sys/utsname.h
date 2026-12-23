/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// Implemented in os_windows.cpp.

#ifndef _COMPAT_WINDOWS_SYS_UTSNAME_H
#define _COMPAT_WINDOWS_SYS_UTSNAME_H

struct utsname {
    char sysname[32];
    char nodename[64];
    char release[32];
    char version[64];
    char machine[32];
};

#ifdef __cplusplus
extern "C"
#endif
int uname(struct utsname* buf);

#endif // _COMPAT_WINDOWS_SYS_UTSNAME_H
