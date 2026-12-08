/* Copyright (c) Advanced Micro Devices, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * test_fmt.h - format what a test acts on, failing if it doesn't fit
 */

#ifndef TEST_FMT_H
#define TEST_FMT_H

#include <stddef.h>

#include "ernic_attributes.h"

/**
 * test_fmt() - snprintf() into @p buf, aborting if the result is cut short
 *
 * For a string the test acts on, such as a path, a request, an option
 * string, or an expected value, where a truncated one would test
 * something else. A failure message, which may be cut short, is formatted
 * with snprintf() cast to void.
 *
 * It's defined in test_fmt.c rather than inline: GCC's
 * -Wformat-truncation=2 checks an inlined or specialised copy against the
 * full range of each argument's type, and reports a buffer sized for the
 * values the test passes.
 *
 * @param buf where to write the result
 * @param len the size of @p buf
 * @param fmt the printf() format
 */
ERNIC_PRINTF_FORMAT(3, 4)
void test_fmt(char *buf, size_t len, const char *fmt, ...);

#endif /* TEST_FMT_H */
