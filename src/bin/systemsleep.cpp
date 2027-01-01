/*
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Puts the machine to sleep (suspend to idle) until something wakes it,
	or for a while.

	Based on air/OS's systemsleep (commits 8701ac4702 and c8ccdb982b), on
	the architecture neutral interface of system_suspend_defs.h.
*/


#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <OS.h>

#include <system_suspend_defs.h>


extern "C" status_t _kern_generic_syscall(const char* subsystem,
	uint32 function, void* buffer, size_t bufferSize);


static void
usage(const char* program)
{
	fprintf(stderr, "usage: %s [--s3] [-t <seconds> | -u <time>] [-f <flags>] [-v]\n"
		"       %s -q\n"
		"       %s --trace\n"
		"Puts the machine to sleep until something wakes it (the power "
			"button).\n"
		"  --s3          enter ACPI S3 suspend-to-RAM (default: s2idle)\n"
		"  -t <seconds>  wake up after so many seconds at the latest\n"
		"  -u <time>     wake up at this time at the latest: HH:MM[:SS] "
			"(local,\n"
		"                the next one), +<seconds>, or seconds since 1970\n"
		"  -f <flags>    the kernel's flags (system_suspend_defs.h)\n"
		"  -v            print the kernel's trace afterwards\n"
		"  -q            only say whether something can wake this machine\n"
		"  --trace       print the kernel's trace of the last sleep\n",
		program, program, program);
	exit(1);
}


static void
print_trace()
{
	size_t size = 16384;
	char* trace = (char*)malloc(size);
	if (trace == NULL)
		return;
	status_t status = _kern_generic_syscall(SYSTEM_SUSPEND_SYSCALLS,
		SYSTEM_SUSPEND_GET_TRACE, trace, size);
	if (status == B_OK)
		fputs(trace, stdout);
	else
		fprintf(stderr, "no trace: %s\n", strerror(status));
	free(trace);
}


/*!	The seconds from now until \a when: "HH:MM[:SS]" (local time, today or
	tomorrow), "+<seconds>" or a Unix time. 0 if it cannot be read or is not
	in the future. (The sleep's timeout counts on the CPU's timer, which runs
	on in a sleep: there is no alarm of a clock chip to set.)
*/
static uint32
seconds_until(const char* when)
{
	time_t now = time(NULL);
	if (when[0] == '+')
		return strtoul(when + 1, NULL, 10);

	unsigned hour, minute, second = 0;
	if (strchr(when, ':') != NULL) {
		int fields = sscanf(when, "%u:%u:%u", &hour, &minute, &second);
		if (fields < 2 || hour > 23 || minute > 59 || second > 59)
			return 0;
		struct tm local;
		localtime_r(&now, &local);
		local.tm_hour = hour;
		local.tm_min = minute;
		local.tm_sec = second;
		local.tm_isdst = -1;
		time_t at = mktime(&local);
		if (at <= now)
			at += 24 * 60 * 60;
		return (uint32)(at - now);
	}

	char* end;
	unsigned long long at = strtoull(when, &end, 10);
	if (*end != '\0' || (time_t)at <= now)
		return 0;
	return (uint32)((time_t)at - now);
}


static int
query()
{
	system_suspend_info info = {};
	status_t status = _kern_generic_syscall(SYSTEM_SUSPEND_SYSCALLS,
		SYSTEM_SUSPEND_GET_INFO, &info, sizeof(info));
	if (status != B_OK) {
		printf("this system cannot sleep: %s\n", strerror(status));
		return 1;
	}
	if (info.can_sleep)
		printf("something can wake this machine from a sleep\n");
	else
		printf("nothing can wake this machine: a sleep needs -t or -u\n");
	if (info.platform[0] != '\0')
		printf("platform: %s\n", info.platform);
	return info.can_sleep ? 0 : 1;
}


static int
sleep_in_kernel(uint32 seconds, uint32 flags, bool verbose, bool useS3)
{
	if (seconds > UINT32_MAX / 1000) {
		fprintf(stderr, "timeout too large\n");
		return 1;
	}
	system_suspend_s2idle_args args = {};
	args.flags = flags;
	args.timeout_ms = seconds * 1000;
	status_t status = _kern_generic_syscall(SYSTEM_SUSPEND_SYSCALLS,
		useS3 ? SYSTEM_SUSPEND_ENTER_S3 : SYSTEM_SUSPEND_ENTER_S2IDLE,
		&args, sizeof(args));
	if (status != B_OK) {
		fprintf(stderr, "cannot sleep: %s\n", strerror(status));
		return 1;
	}
	printf("slept %" B_PRIu64 ".%03" B_PRIu64 " s, woken by %s\n",
		args.slept_us / 1000000, args.slept_us / 1000 % 1000,
		args.wake_reason == SYSTEM_S2IDLE_WAKE_TIMEOUT
			? "the timeout" : args.wake_source);
	printf("going to sleep %" B_PRIu64 " ms, waking up %" B_PRIu64 " ms; %"
		B_PRIu32 " wake-ups of the boot CPU, %" B_PRIu32 " looks at the wake "
		"sources\n", args.entry_us / 1000, args.exit_us / 1000,
		args.idle_rounds, args.wake_polls);
	if (verbose)
		print_trace();
	return 0;
}


int
main(int argc, char** argv)
{
	bool verbose = false;
	bool useS3 = false;
	uint32 seconds = 0;
	uint32 flags = 0;

	static struct option kLongOptions[] = {
		{ "s3", no_argument, NULL, 'S' },
		{ "trace", no_argument, NULL, 'T' },
		{ "until", required_argument, NULL, 'u' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	int c;
	while ((c = getopt_long(argc, argv, "qvt:u:f:h", kLongOptions, NULL))
			!= -1) {
		switch (c) {
			case 'q':
				return query();
			case 'v':
				verbose = true;
				break;
			case 't':
				seconds = strtoul(optarg, NULL, 0);
				break;
			case 'u':
				seconds = seconds_until(optarg);
				if (seconds == 0) {
					fprintf(stderr, "%s: not a time to come\n", optarg);
					return 1;
				}
				printf("waking up in %" B_PRIu32 " s at the latest\n",
					seconds);
				break;
			case 'f':
				flags |= strtoul(optarg, NULL, 0);
				break;
			case 'S':
				useS3 = true;
				break;
			case 'T':
				print_trace();
				return 0;
			default:
				usage(argv[0]);
		}
	}
	if (optind != argc)
		usage(argv[0]);

	return sleep_in_kernel(seconds, flags, verbose, useS3);
}
