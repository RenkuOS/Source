/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that BDateTime::CurrentDateTime() reads the clock once.

	This program defines its own time() and gettimeofday(), which libbe
	uses instead of libroot's. The clock they show stands at
	2026-12-31 23:59:59.999999 UTC for the first read and has moved on to
	the next day for every later one, as at midnight. A date and time
	taken from two reads are then a day off.
*/


#include <stdio.h>
#include <sys/time.h>
#include <time.h>

#include <DateTime.h>


static const time_t kLastSecond = 1798761599;
	// 2026-12-31 23:59:59 UTC
static int32 sReads = 0;


static time_t
read_clock(suseconds_t* _microseconds)
{
	bool first = sReads++ == 0;
	if (_microseconds != NULL)
		*_microseconds = first ? 999999 : 0;
	return first ? kLastSecond : kLastSecond + 1;
}


extern "C" time_t
time(time_t* _time)
{
	time_t now = read_clock(NULL);
	if (_time != NULL)
		*_time = now;
	return now;
}


extern "C" int
gettimeofday(struct timeval* tv, void* /*timezone*/)
{
	tv->tv_sec = read_clock(&tv->tv_usec);
	return 0;
}


int
main()
{
	sReads = 0;
	BDateTime now = BDateTime::CurrentDateTime(B_GMT_TIME);
	int32 reads = sReads;

	const BDate& date = now.Date();
	const BTime& time = now.Time();
	printf("CurrentDateTime: %04" B_PRId32 "-%02" B_PRId32 "-%02" B_PRId32
		" %02" B_PRId32 ":%02" B_PRId32 ":%02" B_PRId32 ".%06" B_PRId32
		" (%" B_PRId32 " clock reads)\n", date.Year(), date.Month(), date.Day(),
		time.Hour(), time.Minute(), time.Second(), time.Microsecond(), reads);

	BDateTime expected(BDate(2026, 12, 31), BTime(23, 59, 59, 999999));
	if (now != expected) {
		printf("FAILED: expected 2026-12-31 23:59:59.999999\n");
		return 1;
	}

	printf("PASSED\n");
	return 0;
}
