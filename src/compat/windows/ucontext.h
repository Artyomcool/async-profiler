/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// On Windows, the machine context of an interrupted thread is described by CONTEXT.

#ifndef _COMPAT_WINDOWS_UCONTEXT_H
#define _COMPAT_WINDOWS_UCONTEXT_H

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>

typedef CONTEXT ucontext_t;

// Map Linux register names to CONTEXT fields
#define CONTEXT_REG_RIP  Rip
#define CONTEXT_REG_RSP  Rsp
#define CONTEXT_REG_RBP  Rbp
#define CONTEXT_REG_RAX  Rax
#define CONTEXT_REG_RBX  Rbx
#define CONTEXT_REG_RCX  Rcx
#define CONTEXT_REG_RDX  Rdx
#define CONTEXT_REG_RSI  Rsi
#define CONTEXT_REG_RDI  Rdi
#define CONTEXT_REG_R8   R8
#define CONTEXT_REG_R9   R9
#define CONTEXT_REG_R10  R10
#define CONTEXT_REG_R13  R13
#define CONTEXT_REG_EFL  EFlags

#endif // _COMPAT_WINDOWS_UCONTEXT_H
