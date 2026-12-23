/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * suspend_thread() followed by wait_for_thread() must not hang: Terminal
 * (its PtyReader), Expander, Tracker, ScreenSaverRunner, DHCPClient and
 * WindowScreen stop a thread this way when they quit. wait_for_thread()
 * resumes the thread it waits for if it is suspended, and must also do so
 * when the thread hasn't got around to suspending yet: the stop signal of
 * suspend_thread() is usually still pending, or the thread is on its way to
 * suspend, when wait_for_thread() looks. Before the fix, it only resumed
 * threads that were suspended already, and the thread then suspended for
 * good.
 *
 * Each round starts a thread that is blocked in read() on a pipe, running,
 * or sleeping, suspends it, unblocks it (closes the pipe, sets a flag) and
 * waits for it with a timeout.
 *
 * The waits also mustn't get the thread interrupted where it isn't about to
 * suspend. pthread_join_no_eintr_test checks that for a thread nobody has
 * suspended; here the thread writes a large block to a pipe and is waited for
 * after
 * - it has been suspended and resumed again,
 * - it has got a stop signal that it blocks,
 * - it has got a stop signal that was discarded, because its process group is
 *   orphaned.
 *
 * Last, a team with several threads is stopped with SIGSTOP and continued with
 * SIGCONT at once. All of its threads must go on, also one that has handled
 * the stop signal, but hasn't suspended yet.
 *
 * usage: suspend_wait_for_thread_test [rounds [rounds of the last part]]
 */


#include <OS.h>

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>


#define ROUNDS			300
#define WAIT_TIMEOUT	5000000

#define WRITE_ROUNDS	30
#define BLOCK_SIZE		(1024 * 1024)

#define TEAM_ROUNDS		3000
#define TEAM_THREADS	4
#define TEAM_TIMEOUT	5000000


enum {
	MODE_READ,
	MODE_RUN,
	MODE_SNOOZE,
	MODE_COUNT
};

static const char* kModeNames[] = { "blocked in read()", "running",
	"in snooze()" };

static int sPipe[2];
static volatile int sStop;


static status_t
target(void* cookie)
{
	int mode = (int)(addr_t)cookie;
	switch (mode) {
		case MODE_READ:
		{
			char buffer[16];
			while (read(sPipe[0], buffer, sizeof(buffer)) > 0)
				;
			break;
		}
		case MODE_RUN:
			while (!sStop)
				;
			break;
		case MODE_SNOOZE:
			while (!sStop)
				snooze(100);
			break;
	}
	return 42;
}


// #pragma mark - waiting for a thread that isn't about to suspend


enum {
	STOP_RESUMED,
	STOP_BLOCKED,
	STOP_ORPHANED,
	STOP_COUNT
};

static const char* kStopNames[] = { "that was resumed",
	"that blocks a pending stop signal",
	"whose stop signal was discarded" };

static volatile int sReady;
static volatile int sGo;
static char sBlock[BLOCK_SIZE];


static void*
write_block(void* cookie)
{
	int stop = (int)(addr_t)cookie;
	if (stop == STOP_BLOCKED) {
		sigset_t mask;
		sigemptyset(&mask);
		sigaddset(&mask, SIGTSTP);
		pthread_sigmask(SIG_BLOCK, &mask, NULL);
	}

	sReady = 1;
	while (!sGo)
		;

	ssize_t written = write(sPipe[1], sBlock, BLOCK_SIZE);
	close(sPipe[1]);
	return (void*)(addr_t)(written == BLOCK_SIZE ? 0 : 1);
}


static void*
read_block(void* cookie)
{
	// give the main thread time to block in pthread_join()
	usleep(20000);

	char buffer[4096];
	ssize_t bytesRead;
	do {
		bytesRead = read(sPipe[0], buffer, sizeof(buffer));
	} while (bytesRead > 0 || (bytesRead < 0 && errno == EINTR));
	return NULL;
}


static int
test_write(int stop, int rounds)
{
	int failures = 0;
	for (int round = 0; round < rounds; round++) {
		if (pipe(sPipe) != 0) {
			perror("pipe");
			return 1;
		}
		sReady = 0;
		sGo = 0;

		pthread_t writer;
		pthread_t reader;
		if (pthread_create(&writer, NULL, write_block,
				(void*)(addr_t)stop) != 0
			|| pthread_create(&reader, NULL, read_block, NULL) != 0) {
			printf("FAIL: pthread_create()\n");
			exit(1);
		}
		while (!sReady)
			snooze(100);

		if (stop == STOP_RESUMED) {
			thread_id thread = get_pthread_thread_id(writer);
			suspend_thread(thread);
			resume_thread(thread);
		} else
			pthread_kill(writer, SIGTSTP);

		// let the thread handle the signals before it writes
		snooze(2000);
		sGo = 1;

		void* result;
		pthread_join(writer, &result);
		if (result != NULL)
			failures++;
		pthread_join(reader, NULL);
		close(sPipe[0]);
	}

	if (failures > 0) {
		printf("FAIL: waiting for a thread %s interrupted its write() in %d "
			"of %d rounds\n", kStopNames[stop], failures, rounds);
	}
	return failures > 0 ? 1 : 0;
}


/*	Only the terminal stop signals are discarded in an orphaned process group,
	and that of a new session is one.
*/
static int
test_write_orphaned(int rounds)
{
	pid_t child = fork();
	if (child == 0) {
		setsid();
		exit(test_write(STOP_ORPHANED, rounds));
	}

	int status;
	if (child < 0 || waitpid(child, &status, 0) != child || status != 0) {
		printf("FAIL: orphaned process group\n");
		return 1;
	}
	return 0;
}


// #pragma mark - SIGSTOP and SIGCONT


static int32* sCounters;


static void*
count(void* cookie)
{
	int32* counter = (int32*)cookie;
	while (1)
		atomic_add(counter, 1);
	return NULL;
}


static int
test_stop_and_continue_team(int rounds)
{
	sCounters = (int32*)mmap(NULL, B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sCounters == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sCounters, 0, B_PAGE_SIZE);

	pid_t child = fork();
	if (child == 0) {
		for (int i = 1; i < TEAM_THREADS; i++) {
			pthread_t thread;
			pthread_create(&thread, NULL, count, &sCounters[i]);
		}
		count(&sCounters[0]);
	}
	if (child < 0) {
		perror("fork");
		return 1;
	}

	int failures = 0;
	for (int round = 0; round < rounds && failures == 0; round++) {
		int32 before[TEAM_THREADS];
		if (round > 0) {
			kill(child, SIGSTOP);
			// SIGCONT shall arrive at different points of the way to suspend
			bigtime_t end = system_time() + round % 50;
			while (system_time() < end)
				;
			kill(child, SIGCONT);
		}

		for (int i = 0; i < TEAM_THREADS; i++)
			before[i] = atomic_get(&sCounters[i]);
		bigtime_t timeout = system_time() + TEAM_TIMEOUT;
		for (int i = 0; i < TEAM_THREADS; i++) {
			while (atomic_get(&sCounters[i]) == before[i]
				&& system_time() < timeout) {
				snooze(100);
			}
			if (atomic_get(&sCounters[i]) == before[i]) {
				printf("FAIL: thread %d of the team is still stopped after "
					"SIGCONT (round %d)\n", i, round);
				failures++;
			}
		}
	}

	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
	munmap(sCounters, B_PAGE_SIZE);
	return failures > 0 ? 1 : 0;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int rounds = argc > 1 ? atoi(argv[1]) : ROUNDS;
	int teamRounds = argc > 2 ? atoi(argv[2]) : TEAM_ROUNDS;
	int failures = 0;

	for (int mode = 0; mode < MODE_COUNT; mode++) {
		int hangs = 0;
		for (int round = 0; round < rounds; round++) {
			if (mode == MODE_READ && pipe(sPipe) != 0) {
				perror("pipe");
				return 1;
			}
			sStop = 0;

			thread_id thread = spawn_thread(target, "target",
				B_NORMAL_PRIORITY, (void*)(addr_t)mode);
			resume_thread(thread);
			// let it get into its loop, most of the time
			if (round % 2 == 0)
				snooze(200);

			suspend_thread(thread);
			if (mode == MODE_READ) {
				close(sPipe[1]);
					// read() returns 0 once the thread runs again
			} else
				sStop = 1;

			status_t returnValue = -1;
			status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
				WAIT_TIMEOUT, &returnValue);
			if (status != B_OK || returnValue != 42) {
				// Unblock it for good before printing anything: it may be
				// suspended with a lock held that printf() needs.
				status_t dummy;
				resume_thread(thread);
				wait_for_thread(thread, &dummy);

				if (hangs++ == 0) {
					printf("FAIL: thread %s: wait_for_thread() returned "
						"%s, thread result %d (round %d)\n", kModeNames[mode],
						strerror(status), (int)returnValue, round);
				}
			}

			if (mode == MODE_READ)
				close(sPipe[0]);
		}
		if (hangs > 0) {
			printf("FAIL: thread %s: %d of %d waits timed out\n",
				kModeNames[mode], hangs, rounds);
			failures++;
		}
	}

	if (failures == 0) {
		printf("suspend_thread() and wait_for_thread(), %d rounds each with "
			"the thread blocked, running and sleeping: ok\n", rounds);
	}

	int result = test_write(STOP_RESUMED, WRITE_ROUNDS)
		+ test_write(STOP_BLOCKED, WRITE_ROUNDS)
		+ test_write_orphaned(WRITE_ROUNDS);
	if (result == 0)
		printf("waiting for a thread that is not about to suspend: ok\n");
	failures += result;

	result = test_stop_and_continue_team(teamRounds);
	if (result == 0)
		printf("SIGSTOP and SIGCONT to a team, %d rounds: ok\n", teamRounds);
	failures += result;

	printf(failures == 0 ? "PASS\n" : "FAILED\n");
	return failures == 0 ? 0 : 1;
}
