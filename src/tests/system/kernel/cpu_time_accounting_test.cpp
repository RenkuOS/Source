/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that the kernel splits a thread's CPU time correctly into user and
	kernel time.

	- Phase 1 spins in user mode for about one second without making any
	  syscalls (system_time() reads the CPU counter directly). Almost all of
	  that CPU time must be booked as user time, both in thread_info and in
	  getrusage(). This failed on arm64 when only syscalls, and not timer
	  interrupts or faults, called thread_at_kernel_entry(): the whole spin
	  was booked as kernel time.
	- Phase 2 makes many cheap syscalls; kernel time must grow.

	usage: cpu_time_accounting_test
	Exits with 0 on success and 1 on failure.
*/


#include <stdio.h>
#include <sys/resource.h>

#include <OS.h>


static const bigtime_t kSpinTime = 1000000;
static const int kSyscallCount = 200000;

// Loose thresholds: interrupts taken while spinning are kernel time, and
// emulators add noise.
static const double kMinUserShare = 0.8;
static const double kMinSyscallKernelShare = 0.05;


struct cpu_times {
	bigtime_t	threadUser;
	bigtime_t	threadKernel;
	bigtime_t	teamUser;
	bigtime_t	teamKernel;
};


static bigtime_t
timeval_to_bigtime(const struct timeval& value)
{
	return (bigtime_t)value.tv_sec * 1000000 + value.tv_usec;
}


static bool
get_cpu_times(cpu_times& times)
{
	thread_info info;
	if (get_thread_info(find_thread(NULL), &info) != B_OK) {
		fprintf(stderr, "get_thread_info() failed\n");
		return false;
	}

	struct rusage usage;
	if (getrusage(RUSAGE_SELF, &usage) != 0) {
		perror("getrusage()");
		return false;
	}

	times.threadUser = info.user_time;
	times.threadKernel = info.kernel_time;
	times.teamUser = timeval_to_bigtime(usage.ru_utime);
	times.teamKernel = timeval_to_bigtime(usage.ru_stime);
	return true;
}


/*!	Checks that \a user is at least kMinUserShare of \a user + \a kernel. */
static bool
check_user_share(const char* source, bigtime_t user, bigtime_t kernel)
{
	bigtime_t total = user + kernel;
	double share = total > 0 ? (double)user / total : 0;

	printf("  %-11s user %8.3f s  kernel %8.3f s  user share %5.1f %%\n",
		source, user / 1e6, kernel / 1e6, share * 100);

	if (total <= 0 || share < kMinUserShare) {
		fprintf(stderr, "FAIL: %s: user-mode spin booked as kernel time "
			"(user share %.1f %%, expected at least %.0f %%)\n", source,
			share * 100, kMinUserShare * 100);
		return false;
	}
	return true;
}


int
main()
{
	bool success = true;
	cpu_times before, afterSpin, afterSyscalls;

	if (!get_cpu_times(before))
		return 1;

	// Phase 1: user-mode spin without syscalls
	volatile uint64 sink = 0;
	bigtime_t start = system_time();
	while (system_time() - start < kSpinTime) {
		for (uint32 i = 0; i < 10000; i++)
			sink += i;
	}
	bigtime_t spinWallTime = system_time() - start;

	if (!get_cpu_times(afterSpin))
		return 1;

	printf("user-mode spin: %.3f s wall\n", spinWallTime / 1e6);
	bigtime_t spinThreadCPU = afterSpin.threadUser - before.threadUser
		+ afterSpin.threadKernel - before.threadKernel;
	if (spinThreadCPU < spinWallTime / 2) {
		// Not a failure of the accounting, but the check below would not
		// mean much.
		printf("  note: thread got only %.3f s CPU time (system busy?)\n",
			spinThreadCPU / 1e6);
	}

	success &= check_user_share("thread_info",
		afterSpin.threadUser - before.threadUser,
		afterSpin.threadKernel - before.threadKernel);
	success &= check_user_share("getrusage",
		afterSpin.teamUser - before.teamUser,
		afterSpin.teamKernel - before.teamKernel);

	// Phase 2: cheap syscalls
	start = system_time();
	for (int i = 0; i < kSyscallCount; i++)
		is_computer_on();
	bigtime_t syscallWallTime = system_time() - start;

	if (!get_cpu_times(afterSyscalls))
		return 1;

	bigtime_t syscallUser = afterSyscalls.threadUser - afterSpin.threadUser;
	bigtime_t syscallKernel
		= afterSyscalls.threadKernel - afterSpin.threadKernel;
	bigtime_t syscallTotal = syscallUser + syscallKernel;
	double kernelShare
		= syscallTotal > 0 ? (double)syscallKernel / syscallTotal : 0;

	printf("%d syscalls: %.3f s wall\n", kSyscallCount,
		syscallWallTime / 1e6);
	printf("  %-11s user %8.3f s  kernel %8.3f s  kernel share %5.1f %%\n",
		"thread_info", syscallUser / 1e6, syscallKernel / 1e6,
		kernelShare * 100);

	if (syscallKernel <= 0 || kernelShare < kMinSyscallKernelShare) {
		fprintf(stderr, "FAIL: syscalls did not add kernel time (kernel "
			"share %.1f %%, expected at least %.0f %%)\n", kernelShare * 100,
			kMinSyscallKernelShare * 100);
		success = false;
	}

	if (!success)
		return 1;

	printf("PASS\n");
	return 0;
}
