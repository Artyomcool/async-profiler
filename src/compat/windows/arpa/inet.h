/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

// Byte order conversion without pulling in Winsock. Windows targets are little endian.

#ifndef _COMPAT_WINDOWS_ARPA_INET_H
#define _COMPAT_WINDOWS_ARPA_INET_H

#define htons(x) __builtin_bswap16((unsigned short)(x))
#define ntohs(x) __builtin_bswap16((unsigned short)(x))
#define htonl(x) __builtin_bswap32((unsigned int)(x))
#define ntohl(x) __builtin_bswap32((unsigned int)(x))

#endif // _COMPAT_WINDOWS_ARPA_INET_H
