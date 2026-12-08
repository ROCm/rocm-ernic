/* Copyright (c) Advanced Micro Devices, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * test_fmt.c - format what a test acts on, failing if it doesn't fit
 */

#include "test_fmt.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

void test_fmt(char *buf, size_t len, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= len) {
        fprintf(stderr, "test_fmt: \"%s\" doesn't fit in %zu bytes\n", fmt,
                len);
        abort();
    }
}
