/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Minimal check/report helpers for the userspace tests. */
#ifndef TESTUTIL_H
#define TESTUTIL_H

#include <stdio.h>

static unsigned int test_checks, test_failures;

#define CHECK(cond, ...) do {						\
		test_checks++;						\
		if (!(cond)) {						\
			test_failures++;				\
			printf("  FAIL %s:%d: ", __FILE__, __LINE__);	\
			printf(__VA_ARGS__);				\
			printf("\n");					\
		}							\
	} while (0)

static inline int test_report(const char *name)
{
	printf("%s: %u checks, %u failures -> %s\n", name, test_checks,
	       test_failures, test_failures ? "FAIL" : "PASS");
	return test_failures ? 1 : 0;
}

#endif
