/*
 * Copyright 2026, Renku OS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Round-trip gmtime()/timegm() and known values before and after 1970,
	including 1969-12-31 23:59:59 = -1, 1900, and leap days. Also check
	that mktime() still converts a couple of UTC dates when TZ is GMT.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


static int sFailures;


static void
fail(const char* msg)
{
	fprintf(stderr, "FAIL: %s\n", msg);
	sFailures++;
}


static void
expect_timegm(int year, int mon, int mday, int hour, int min, int sec,
	time_t expected)
{
	struct tm tm;
	time_t got;
	memset(&tm, 0, sizeof(tm));
	tm.tm_year = year - 1900;
	tm.tm_mon = mon - 1;
	tm.tm_mday = mday;
	tm.tm_hour = hour;
	tm.tm_min = min;
	tm.tm_sec = sec;
	tm.tm_isdst = 0;
	got = timegm(&tm);
	if (got != expected) {
		char buf[160];
		snprintf(buf, sizeof(buf),
			"timegm(%04d-%02d-%02d %02d:%02d:%02d) = %lld, expected %lld",
			year, mon, mday, hour, min, sec, (long long)got,
			(long long)expected);
		fail(buf);
	} else {
		printf("  timegm(%04d-%02d-%02d %02d:%02d:%02d) = %lld\n",
			year, mon, mday, hour, min, sec, (long long)got);
	}
}


static void
round_trip(time_t value)
{
	struct tm tm;
	time_t back;
	struct tm copy;
	if (gmtime_r(&value, &tm) == NULL) {
		char buf[80];
		snprintf(buf, sizeof(buf), "gmtime_r(%lld) failed", (long long)value);
		fail(buf);
		return;
	}

	copy = tm;
	back = timegm(&copy);
	if (back != value) {
		char buf[160];
		snprintf(buf, sizeof(buf),
			"round-trip %lld -> %04d-%02d-%02d %02d:%02d:%02d -> %lld",
			(long long)value, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			tm.tm_hour, tm.tm_min, tm.tm_sec, (long long)back);
		fail(buf);
	}
}


int
main(void)
{
	const long long samples[] = {
		0, 1, -1, -2, -86400, 86400, -2208988800LL, -58060800LL,
		68169600LL, 951825600LL, 1234567890, -1234567890
	};
	unsigned i;
	int before;
	struct tm tm;
	time_t mk;

	setenv("TZ", "GMT", 1);
	tzset();

	printf("known values:\n");
	expect_timegm(1970, 1, 1, 0, 0, 0, 0);
	expect_timegm(1969, 12, 31, 23, 59, 59, -1);
	expect_timegm(1969, 12, 31, 23, 59, 58, -2);
	expect_timegm(1969, 12, 31, 0, 0, 0, -86400);
	if (sizeof(time_t) > 4)
		expect_timegm(1900, 1, 1, 0, 0, 0, -2208988800LL);
	/* 1900 is not a leap year; 1968, 1972 and 2000 are. */
	expect_timegm(1968, 2, 29, 0, 0, 0, -58060800LL);
	expect_timegm(1972, 2, 29, 0, 0, 0, 68169600LL);
	expect_timegm(2000, 2, 29, 12, 0, 0, 951825600LL);
	if (sizeof(time_t) > 4)
		expect_timegm(1900, 3, 1, 0, 0, 0, -2203891200LL);

	printf("round-trip:\n");
	before = sFailures;
	for (i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
		/* 1900-01-01 does not fit a 32-bit time_t. */
		if (sizeof(time_t) <= 4 && samples[i] < -2147483647 - 1)
			continue;
		round_trip((time_t)samples[i]);
	}
	if (sFailures == before)
		printf("  %u samples ok\n",
			(unsigned)(sizeof(samples) / sizeof(samples[0])));

	printf("mktime GMT:\n");
	memset(&tm, 0, sizeof(tm));
	tm.tm_year = 69;
	tm.tm_mon = 11;
	tm.tm_mday = 31;
	tm.tm_hour = 23;
	tm.tm_min = 59;
	tm.tm_sec = 59;
	tm.tm_isdst = 0;
	mk = mktime(&tm);
	if (mk != -1) {
		char buf[80];
		snprintf(buf, sizeof(buf), "mktime(1969-12-31 23:59:59 GMT) = %lld, "
			"expected -1", (long long)mk);
		fail(buf);
	} else {
		printf("  mktime(1969-12-31 23:59:59 GMT) = -1\n");
	}

	memset(&tm, 0, sizeof(tm));
	tm.tm_year = 70;
	tm.tm_mday = 1;
	tm.tm_isdst = 0;
	mk = mktime(&tm);
	if (mk != 0) {
		char buf[80];
		snprintf(buf, sizeof(buf), "mktime(1970-01-01 GMT) = %lld, expected 0",
			(long long)mk);
		fail(buf);
	} else {
		printf("  mktime(1970-01-01 GMT) = 0\n");
	}

	if (sFailures != 0) {
		printf("timegm_pre1970_test: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("timegm_pre1970_test: all tests passed\n");
	return 0;
}
