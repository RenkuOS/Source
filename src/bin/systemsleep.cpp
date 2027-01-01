/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Puts the machine to sleep (suspend to idle) until something wakes it,
	or for a while.

	Based on air/OS's systemsleep (commits 8701ac4702 and c8ccdb982b), on
	the architecture neutral interface of system_suspend_defs.h.
*/


#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <stdint.h>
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
	fprintf(stderr, "usage: %s [--daemon [--mode <auto|s3|s2idle>]] "
			"[-t <seconds> | -u <time>] [-f <flags>] [-v]\n"
		"       %s -q\n"
		"       %s --trace\n"
		"Puts the machine to sleep until something wakes it (the power "
			"button).\n"
		"  --daemon      orchestrate sleep via power_daemon (S3 -> s2idle)\n"
		"  --mode <m>    sleep mode for --daemon: auto, s3, or s2idle\n"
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


static const char*
mode_name(uint32 mode)
{
	switch (mode) {
		case POWER_SLEEP_MODE_S3:
			return "s3";
		case POWER_SLEEP_MODE_S2IDLE:
			return "s2idle";
		case POWER_SLEEP_MODE_AUTO:
		default:
			return "auto";
	}
}


static bool
parse_daemon_mode(const char* str, uint32* _mode)
{
	if (str == NULL || _mode == NULL)
		return false;
	if (strcasecmp(str, "auto") == 0) {
		*_mode = POWER_SLEEP_MODE_AUTO;
		return true;
	}
	if (strcasecmp(str, "s3") == 0) {
		*_mode = POWER_SLEEP_MODE_S3;
		return true;
	}
	if (strcasecmp(str, "s2idle") == 0) {
		*_mode = POWER_SLEEP_MODE_S2IDLE;
		return true;
	}
	return false;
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
sleep_in_kernel(uint32 seconds, uint32 flags, bool verbose)
{
	system_suspend_s2idle_args args = {};
	args.flags = flags;
	args.timeout_ms = seconds * 1000;
	status_t status = _kern_generic_syscall(SYSTEM_SUSPEND_SYSCALLS,
		SYSTEM_SUSPEND_ENTER_S2IDLE, &args, sizeof(args));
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


static int
sleep_via_daemon(uint32 seconds, uint32 mode)
{
	uint32 maxSeconds = (POWER_DAEMON_MAX_SLEEP_TIMEOUT_MS - 1) / 1000;
	if (seconds > maxSeconds) {
		fprintf(stderr, "timeout too large (max %" B_PRIu32 " s)\n",
			maxSeconds);
		return 1;
	}

	port_id daemonPort = find_port(POWER_DAEMON_SLEEP_PORT_NAME);
	if (daemonPort < B_OK) {
		fprintf(stderr, "power_daemon is not running\n");
		return 1;
	}

	port_info portInfo;
	team_info ownerInfo;
	if (get_port_info(daemonPort, &portInfo) != B_OK
		|| get_team_info(portInfo.team, &ownerInfo) != B_OK
		|| ownerInfo.uid != 0) {
		fprintf(stderr, "refusing untrusted power_daemon port\n");
		return 1;
	}

	port_id replyPort = create_port(1, "systemsleep_reply");
	if (replyPort < B_OK) {
		fprintf(stderr, "cannot create reply port: %s\n",
			strerror(replyPort));
		return 1;
	}

	power_daemon_sleep_request req = {};
	req.reply_port = replyPort;
	req.mode = mode;
	req.timeout_ms = seconds * 1000;

	status_t writeStatus = write_port_etc(daemonPort, POWER_DAEMON_MSG_SLEEP,
		&req, sizeof(req), B_RELATIVE_TIMEOUT, 5000000);
	if (writeStatus != B_OK) {
		fprintf(stderr, "failed to contact power_daemon: %s\n",
			strerror(writeStatus));
		delete_port(replyPort);
		return 1;
	}

	int32 replyCode = 0;
	power_daemon_sleep_reply reply = {};
	bigtime_t readTimeout = seconds > 0
		? ((bigtime_t)seconds + 60) * 1000000LL : B_INFINITE_TIMEOUT;
	ssize_t bytesRead = read_port_etc(replyPort, &replyCode, &reply,
		sizeof(reply), B_RELATIVE_TIMEOUT, readTimeout);
	delete_port(replyPort);
	if (bytesRead != (ssize_t)sizeof(reply)
		|| replyCode != POWER_DAEMON_MSG_SLEEP_REPLY) {
		fprintf(stderr, "failed to receive power_daemon reply: %s\n",
			bytesRead < 0 ? strerror((status_t)bytesRead) : "invalid reply");
		return 1;
	}

	printf("daemon sleep: mode=%s status=%s used_s3=%d fallback_s2idle=%d "
		"progress_shown=%d\n", mode_name(reply.effective_mode),
		strerror(reply.status), reply.used_s3 ? 1 : 0,
		reply.fallback_s2idle ? 1 : 0, reply.progress_shown ? 1 : 0);
	return reply.status == B_OK ? 0 : 1;
}


int
main(int argc, char** argv)
{
	bool verbose = false;
	bool useDaemon = false;
	const char* modeStr = NULL;
	uint32 seconds = 0;
	uint32 flags = 0;

	static struct option kLongOptions[] = {
		{ "daemon", no_argument, NULL, 'D' },
		{ "mode", required_argument, NULL, 'M' },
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
			{
				if (!isdigit((unsigned char)*optarg)) {
					fprintf(stderr, "%s: invalid timeout\n", optarg);
					return 1;
				}
				errno = 0;
				char* end = NULL;
				unsigned long val = strtoul(optarg, &end, 10);
				if (errno != 0 || end == NULL || *end != '\0'
					|| val > UINT32_MAX / 1000) {
					fprintf(stderr, "%s: invalid timeout\n", optarg);
					return 1;
				}
				seconds = (uint32)val;
				break;
			}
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
				flags = strtoul(optarg, NULL, 0);
				break;
			case 'D':
				useDaemon = true;
				break;
			case 'M':
				modeStr = optarg;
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

	if (useDaemon) {
		if (flags != 0 || verbose) {
			fprintf(stderr, "warning: -f/-v are ignored with --daemon\n");
		}
		uint32 mode = POWER_SLEEP_MODE_AUTO;
		if (modeStr != NULL && !parse_daemon_mode(modeStr, &mode)) {
			fprintf(stderr, "%s: invalid mode (expected auto, s3, or s2idle)\n",
				modeStr);
			return 1;
		}
		return sleep_via_daemon(seconds, mode);
	}
	return sleep_in_kernel(seconds, flags, verbose);
}
