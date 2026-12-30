/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Checks ParseDateWithTimeZone(), which the mail daemon uses to set the
 * "When" attribute of a received mail from its Date header (ticket #20440:
 * the obsolete RFC 2822 zone "UT" made the parse fail, and the mail got the
 * time of its download instead).
 */


#include <stdio.h>
#include <time.h>

#include <mail_util.h>


struct TestCase {
	const char*	date;
	time_t		expected;
};


// Fri, 12 Dec 2025 11:46:16 UTC
static const time_t kTime = 1765539976;

static const TestCase kTestCases[] = {
	{ "Fri, 12 Dec 2025 12:46:16 +0100", kTime },
	{ "Fri, 12 Dec 2025 11:46:16 +0000", kTime },
	{ "Fri, 12 Dec 2025 06:46:16 -0500 (EST)", kTime },
	{ "Fri, 12 Dec 2025 11:46:16 GMT", kTime },
	{ "Fri, 12 Dec 2025 11:46:16 UTC", kTime },
	{ "Fri, 12 Dec 2025 06:46:16 EST", kTime },
	// RFC 2822 4.3 obsolete zones
	{ "Fri, 12 Dec 2025 11:46:16 UT", kTime },
	{ "Fri, 12 Dec 2025 11:46:16 ut", kTime },
	{ "Fri, 12 Dec 2025 11:46:16 UT  ", kTime },
	{ "12 Dec 2025 11:46:16 UT", kTime },
	{ "Fri, 12 Dec 2025 11:46:16 UT (Universal Time)", kTime },
};


int
main()
{
	int failures = 0;
	for (size_t i = 0; i < sizeof(kTestCases) / sizeof(kTestCases[0]); i++) {
		const TestCase& test = kTestCases[i];
		time_t result = ParseDateWithTimeZone(test.date);
		bool ok = result == test.expected;
		printf("%s \"%s\": %ld (expected %ld)\n", ok ? "ok  " : "FAIL",
			test.date, (long)result, (long)test.expected);
		if (!ok)
			failures++;
	}

	printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
}
