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

#define sigsetjmp(buf, savemask)  __builtin_setjmp(buf)
#define siglongjmp(buf, val)      __builtin_longjmp(buf, 1)

#endif // _COMPAT_WINDOWS_SETJMP_H
