/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _COMPAT_WINDOWS_SYS_PARAM_H
#define _COMPAT_WINDOWS_SYS_PARAM_H

#include_next <sys/param.h>

#ifndef MAX
#  define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef MIN
#  define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

#endif // _COMPAT_WINDOWS_SYS_PARAM_H
