/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Runs programs (fork() and exec()) while memory is short, so that loading
 * them has to read from disk and swap: what sshd does for every connection.
 * exec() loads the program on the kernel stack of the calling thread, and
 * reading the image from a package through the file cache, packagefs, the
 * block device and the swap code, plus an interrupt on top, used to overflow
 * the kernel stack (a double fault in an "sshd-session" thread).
 *
 * A child process allocates and touches more anonymous memory than is free,
 * and keeps touching it, while a number of processes fork and exec /bin/true
 * (or the program given) in a loop. The test passes if all the programs run
 * and the system survives.
 *
 * Usage: exec_under_memory_pressure_test [seconds [workers [hog MB]]]
 * The default hog is 1.5 times the memory that is free. Without swap, the
 * hog only uses the free memory, and the test still runs.
 */


#include <OS.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>


#define CHUNK_SIZE	(16 * 1024 * 1024)


static void
hog(size_t megabytes)
{
	size_t chunkCount = megabytes / (CHUNK_SIZE / (1024 * 1024));
	char** chunks = calloc(chunkCount, sizeof(char*));
	size_t mapped = 0;
	if (chunks == NULL)
		_exit(1);

	for (; mapped < chunkCount; mapped++) {
		chunks[mapped] = mmap(NULL, CHUNK_SIZE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (chunks[mapped] == MAP_FAILED)
			break;
		memset(chunks[mapped], (int)mapped, CHUNK_SIZE);
	}
	printf("hog: %zu MB\n", mapped * (CHUNK_SIZE / (1024 * 1024)));
	fflush(stdout);
	if (mapped == 0)
		_exit(1);

	// keep the pages moving between memory and swap
	for (uint32 round = 0;; round++) {
		for (size_t i = 0; i < mapped; i++) {
			for (size_t offset = 0; offset < CHUNK_SIZE; offset += B_PAGE_SIZE)
				chunks[i][offset] = (char)round;
		}
	}
}


static int
run_programs(const char* program, bigtime_t endTime, int* _runs)
{
	int runs = 0;
	while (system_time() < endTime) {
		pid_t child = fork();
		if (child < 0) {
			if (errno == EAGAIN || errno == ENOMEM) {
				snooze(10000);
				continue;
			}
			perror("fork");
			return 1;
		}
		if (child == 0) {
			execl(program, program, (char*)NULL);
			_exit(127);
		}

		int status;
		if (waitpid(child, &status, 0) != child) {
			perror("waitpid");
			return 1;
		}
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			fprintf(stderr, "%s failed: status %#x\n", program, status);
			return 1;
		}
		runs++;
	}
	*_runs = runs;
	return 0;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 60;
	int workers = argc > 2 ? atoi(argv[2]) : 8;
	const char* program = "/bin/true";
	setvbuf(stdout, NULL, _IOLBF, 0);

	system_info info;
	get_system_info(&info);
	size_t freeMB = (size_t)((info.max_pages - info.used_pages)
		* (B_PAGE_SIZE / 1024) / 1024);
	size_t hogMB = argc > 3 ? (size_t)atol(argv[3]) : freeMB * 3 / 2;
	printf("free %zu MB, swap %lld MB free, hog %zu MB, %d workers, %d s\n",
		freeMB, (long long)(info.free_swap_pages * (B_PAGE_SIZE / 1024)
			/ 1024), hogMB, workers, seconds);

	pid_t hogPid = fork();
	if (hogPid < 0) {
		perror("fork");
		return 1;
	}
	if (hogPid == 0)
		hog(hogMB);

	// let the hog take the memory first
	sleep(seconds / 6 < 10 ? seconds / 6 : 10);

	bigtime_t endTime = system_time() + (bigtime_t)seconds * 1000000;
	int pipes[workers][2];
	pid_t pids[workers];
	for (int i = 0; i < workers; i++) {
		if (pipe(pipes[i]) != 0) {
			perror("pipe");
			return 1;
		}
		pids[i] = fork();
		if (pids[i] == 0) {
			close(pipes[i][0]);
			int runs = 0;
			int result = run_programs(program, endTime, &runs);
			write(pipes[i][1], &runs, sizeof(runs));
			_exit(result);
		}
		close(pipes[i][1]);
	}

	int failures = 0;
	long totalRuns = 0;
	for (int i = 0; i < workers; i++) {
		int runs = 0;
		if (read(pipes[i][0], &runs, sizeof(runs)) == sizeof(runs))
			totalRuns += runs;
		int status;
		waitpid(pids[i], &status, 0);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
			failures++;
	}

	kill(hogPid, SIGKILL);
	int hogStatus;
	waitpid(hogPid, &hogStatus, 0);

	if (failures != 0) {
		printf("FAIL: %d of %d workers failed (%ld programs ran)\n", failures,
			workers, totalRuns);
		return 1;
	}
	printf("PASS: %ld programs ran in %d s under memory pressure\n", totalRuns,
		seconds);
	return 0;
}
