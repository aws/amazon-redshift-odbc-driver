/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _RS_SECURE_ZERO_H_
#define _RS_SECURE_ZERO_H_

#include <stddef.h>

#ifdef _WIN32
#include <windows.h>
#endif

/*
 * Shared by connection cleanup and the platform-neutral cache components.
 * A small dependency-free header lets both C and C++ callers clear sensitive
 * buffers without importing the driver's large internal headers.
 */

/** Clears exactly len bytes through a primitive the compiler cannot remove. */
static inline void rs_secure_zero(void *ptr, size_t len) {
#ifdef _WIN32
    SecureZeroMemory(ptr, len);
#else
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) {
        *p++ = 0;
    }
#endif
}

#endif
