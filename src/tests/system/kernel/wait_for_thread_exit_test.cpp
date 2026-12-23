/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests that wait_for_thread() finds threads that are exiting while it
	looks for them. Each round starts more threads than there are CPUs,
	which exit at once with a known code, and waits for each of them in
	turn, so the waits often meet a thread in the middle of thread_exit().
	Every wait must succeed and return the thread's code; pthread_join()
	depends on that. Before the fix, one wait in 10000 to 100000 failed
	with B_BAD_THREAD_ID (QEMU, Raspberry Pi 4).

	"wait_for_thread_exit_test [<rounds>]" exits 0 when every wait passes.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>


static const int kDefaultRounds = 20000;
static const int kMaxThreads = 64;
static const int kMaxReported = 5;
static const bigtime_t kTimeLimit = 60000000;
	// stop early on slow machines


static status_t
exit_at_once(void* data)
{
	return (status_t)(addr_t)data;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : kDefaultRounds;
	if (rounds <= 0) {
		fprintf(stderr, "usage: %s [<rounds>]\n", argv[0]);
		return 2;
	}

	system_info info;
	get_system_info(&info);
	int threadCount = (int)info.cpu_count + 1;
	if (threadCount > kMaxThreads)
		threadCount = kMaxThreads;

	bigtime_t start = system_time();
	int waits = 0;
	int failures = 0;
	int round;
	for (round = 0; round < rounds; round++) {
		if (system_time() - start > kTimeLimit)
			break;

		thread_id threads[kMaxThreads];
		for (int i = 0; i < threadCount; i++) {
			threads[i] = spawn_thread(exit_at_once, "exit at once",
				B_NORMAL_PRIORITY, (void*)(addr_t)(round * kMaxThreads + i));
			if (threads[i] < 0) {
				fprintf(stderr, "FAIL: spawn_thread(): %s\n",
					strerror(threads[i]));
				return 1;
			}
			resume_thread(threads[i]);
		}

		for (int i = 0; i < threadCount; i++) {
			status_t code = -1;
			status_t status = wait_for_thread(threads[i], &code);
			waits++;
			if (status == B_OK && code == round * kMaxThreads + i)
				continue;

			if (++failures <= kMaxReported) {
				fprintf(stderr, "round %d, thread %" B_PRId32 ": "
					"wait_for_thread(): %s, code %" B_PRId32 "\n", round,
					threads[i], strerror(status), code);
			}
			if (status != B_OK) {
				// don't leave it behind
				wait_for_thread(threads[i], &code);
			}
		}
	}

	printf("%s: %d failed of %d waits (%d rounds, %d threads each)\n",
		failures == 0 ? "PASS" : "FAIL", failures, waits, round, threadCount);
	return failures == 0 ? 0 : 1;
}
