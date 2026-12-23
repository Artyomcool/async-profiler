/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _COMPAT_WINDOWS_SYS_TIME_H
#define _COMPAT_WINDOWS_SYS_TIME_H

#include_next <sys/time.h>

typedef long suseconds_t;

#define ITIMER_REAL     0
#define ITIMER_VIRTUAL  1
#define ITIMER_PROF     2

struct itimerval {
    struct {
        time_t tv_sec;
        suseconds_t tv_usec;
    } it_interval, it_value;
};

// Interval timers do not exist on Windows
static inline int setitimer(int which, const struct itimerval* new_value, struct itimerval* old_value) {
    return -1;
}

#endif // _COMPAT_WINDOWS_SYS_TIME_H
