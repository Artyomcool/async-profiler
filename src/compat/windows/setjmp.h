/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// The C runtime longjmp() on Windows unwinds the stack with SEH, which is not
// appropriate for crash recovery. Compiler builtins just save and restore registers.

#ifndef _COMPAT_WINDOWS_SETJMP_H
#define _COMPAT_WINDOWS_SETJMP_H

#include_next <setjmp.h>

typedef void* sigjmp_buf[5];

#ifdef __cplusplus
extern "C"
#endif
void compat_siglongjmp(void** buf);

#define sigsetjmp(buf, savemask)  __builtin_setjmp(buf)
#define siglongjmp(buf, val)      compat_siglongjmp(buf)

#endif // _COMPAT_WINDOWS_SETJMP_H
