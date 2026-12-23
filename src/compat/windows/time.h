/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _COMPAT_WINDOWS_TIME_H
#define _COMPAT_WINDOWS_TIME_H

#include_next <time.h>

#ifndef localtime_r
static inline struct tm* compat_localtime_r(const time_t* timep, struct tm* result) {
    return localtime_s(result, timep) == 0 ? result : (struct tm*)0;
}
#  define localtime_r compat_localtime_r
#endif

#endif // _COMPAT_WINDOWS_TIME_H
