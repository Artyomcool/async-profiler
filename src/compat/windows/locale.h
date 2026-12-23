/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// POSIX per-thread locale API is not available on Windows.
// A JVM process keeps the default "C" numeric locale, so these are no-ops.

#ifndef _COMPAT_WINDOWS_LOCALE_H
#define _COMPAT_WINDOWS_LOCALE_H

#include_next <locale.h>

typedef void* locale_t;

#define LC_NUMERIC_MASK (1 << LC_NUMERIC)

static inline locale_t newlocale(int category_mask, const char* locale, locale_t base) {
    return (locale_t)0;
}

static inline locale_t uselocale(locale_t newloc) {
    return (locale_t)0;
}

static inline void freelocale(locale_t locobj) {
}

#endif // _COMPAT_WINDOWS_LOCALE_H
