/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// POSIX signal declarations missing on Windows.
// There are no asynchronous signals on Windows: these definitions only keep
// the platform-independent interfaces compilable.

#ifndef _COMPAT_WINDOWS_SIGNAL_H
#define _COMPAT_WINDOWS_SIGNAL_H

#include_next <signal.h>

#ifndef SIGTRAP
#  define SIGTRAP    5
#endif
#ifndef SIGBUS
#  define SIGBUS     7
#endif
#ifndef SIGKILL
#  define SIGKILL    9
#endif
#ifndef SIGUSR1
#  define SIGUSR1    10
#endif
#ifndef SIGUSR2
#  define SIGUSR2    12
#endif
#ifndef SIGALRM
#  define SIGALRM    14
#endif
#ifndef SIGVTALRM
#  define SIGVTALRM  26
#endif
#ifndef SIGPROF
#  define SIGPROF    27
#endif
#ifndef SIGIO
#  define SIGIO      29
#endif

#ifndef SI_TIMER
#  define SI_TIMER   (-2)
#endif

typedef struct {
    int si_signo;
    int si_code;
    int si_errno;
    void* si_addr;
    int si_fd;
    int si_overrun;
} siginfo_t;

#endif // _COMPAT_WINDOWS_SIGNAL_H
