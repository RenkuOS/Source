/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Stresses the write fault paths that make a clean page writable while
	other CPUs hold read-only translations of it in their TLBs.

	Each round maps a fresh region (anonymous, or a MAP_SHARED file), and
	the worker threads (one per CPU) read every page, so their TLBs hold
	the clean, read-only entries. Then each page's owner writes to it,
	and then every thread writes its own word in every page: the threads
	that did not make the page writable still have the read-only entry
	cached and must recover from the write fault. Every third round the
	region is write-protected and every write has to fault; every fourth
	round the main thread forks while the workers write, and the child's
	writes must not show in the parent nor the parent's in the child.

	A worker that cannot make progress (a fault that never resolves)
	stops the rounds; the watchdog then fails the test. Exits 0 on
	success. Usage: vm_fault_stress_test [seconds] [file]
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>


#define MAX_WORKERS 16
#define WORDS_PER_PAGE (B_PAGE_SIZE / sizeof(uint64_t))

static int sWorkers;
static int32 sBarrierCount;
static int32 sBarrierGeneration;
static uint64_t* volatile sRegion;
static volatile size_t sPages;
static volatile int sWriteProtected;
static volatile uint64_t sRound;
static volatile int sQuit;
static int32 sFailures;

static __thread sigjmp_buf tFaultJump;
static __thread volatile int tExpectFault;


/*!	Spinning barrier for the workers and the main thread: a sleeping one
	would leave the CPUs idle, and their TLBs undisturbed, between phases.
*/
static void
barrier_wait()
{
	int32 generation = atomic_get(&sBarrierGeneration);
	if (atomic_add(&sBarrierCount, 1) == sWorkers) {
		atomic_set(&sBarrierCount, 0);
		atomic_add(&sBarrierGeneration, 1);
		return;
	}
	while (atomic_get(&sBarrierGeneration) == generation)
		sched_yield();
}


static uint64_t
word_value(uint64_t round, size_t page, int slot)
{
	return (round << 32) ^ (page << 8) ^ (uint64_t)slot ^ 0x5a5a000000000000ULL;
}


static void
fail(const char* what, size_t page, int slot, uint64_t got, uint64_t want)
{
	fprintf(stderr, "round %llu page %zu slot %d: %s (got %#llx want %#llx)\n",
		(unsigned long long)sRound, page, slot, what, (unsigned long long)got,
		(unsigned long long)want);
	atomic_add(&sFailures, 1);
}


static void
watchdog(int signal)
{
	fprintf(stderr, "round %llu: workers stuck for 20 s\n",
		(unsigned long long)sRound);
	_exit(2);
}


static void
fault_handler(int signal)
{
	if (!tExpectFault) {
		fprintf(stderr, "unexpected signal %d\n", signal);
		_exit(1);
	}
	siglongjmp(tFaultJump, 1);
}


static void*
worker(void* cookie)
{
	int self = (int)(addr_t)cookie;

	while (true) {
		barrier_wait();
		if (sQuit)
			return NULL;

		uint64_t round = sRound;
		uint64_t* region = sRegion;
		size_t pages = sPages;

		// Read every page: the TLB caches the clean, read-only entries.
		volatile uint64_t sum = 0;
		for (size_t i = 0; i < pages; i++)
			sum += region[i * WORDS_PER_PAGE + 1 + self];
		barrier_wait();
		// the main thread write-protects the region here
		barrier_wait();

		if (sWriteProtected) {
			for (size_t i = self; i < pages; i += sWorkers) {
				tExpectFault = 1;
				if (sigsetjmp(tFaultJump, 1) == 0) {
					region[i * WORDS_PER_PAGE] = 1;
					fail("write to read-only page did not fault", i, self, 0, 0);
				}
				tExpectFault = 0;
			}
			barrier_wait();
			continue;
		}

		// The owner makes its pages writable (the main thread may fork
		// meanwhile)...
		for (size_t i = self; i < pages; i += sWorkers)
			region[i * WORDS_PER_PAGE] = word_value(round, i, 0);
		barrier_wait();

		// ...then everyone writes through its stale read-only entry.
		for (size_t i = 0; i < pages; i++)
			region[i * WORDS_PER_PAGE + 1 + self] = word_value(round, i, 1 + self);
		barrier_wait();

		for (size_t i = self; i < pages; i += sWorkers) {
			for (int slot = 0; slot <= sWorkers; slot++) {
				uint64_t want = word_value(round, i, slot);
				uint64_t got = region[i * WORDS_PER_PAGE + slot];
				if (got != want)
					fail("lost write", i, slot, got, want);
			}
		}
		barrier_wait();
	}
}


static uint64_t*
map_region(size_t pages, int fd)
{
	size_t size = pages * B_PAGE_SIZE;
	void* region;
	if (fd >= 0) {
		if (ftruncate(fd, 0) != 0 || ftruncate(fd, size) != 0) {
			perror("ftruncate");
			exit(1);
		}
		region = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	} else {
		region = mmap(NULL, size, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	}
	if (region == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	return (uint64_t*)region;
}


/*!	Forks while the workers write. The child overwrites the region and
	checks that the parent's later writes do not show; the parent checks
	the child's writes do not show. Returns the child's exit status.
*/
static int
fork_round(uint64_t* region, size_t pages)
{
	pid_t child = fork();
	if (child < 0) {
		perror("fork");
		exit(1);
	}
	if (child == 0) {
		for (size_t i = 0; i < pages; i++)
			region[i * WORDS_PER_PAGE + WORDS_PER_PAGE - 1] = ~(uint64_t)i;
		snooze(2000);
		for (size_t i = 0; i < pages; i++) {
			uint64_t got = region[i * WORDS_PER_PAGE + WORDS_PER_PAGE - 1];
			if (got != ~(uint64_t)i)
				_exit(3);
			if (region[i * WORDS_PER_PAGE + WORDS_PER_PAGE - 2] != 0)
				_exit(4);
		}
		_exit(0);
	}

	for (size_t i = 0; i < pages; i++)
		region[i * WORDS_PER_PAGE + WORDS_PER_PAGE - 2] = 1;
	int status;
	if (waitpid(child, &status, 0) != child) {
		perror("waitpid");
		exit(1);
	}
	for (size_t i = 0; i < pages; i++) {
		if (region[i * WORDS_PER_PAGE + WORDS_PER_PAGE - 1] != 0)
			fail("child write visible in parent", i, -1, 0, 0);
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 10;
	const char* path = argc > 2 ? argv[2] : "/tmp/vm_fault_stress_test.dat";

	system_info info;
	get_system_info(&info);
	sWorkers = info.cpu_count < 2 ? 2
		: (info.cpu_count > MAX_WORKERS ? MAX_WORKERS : (int)info.cpu_count);

	struct sigaction action = {};
	action.sa_handler = fault_handler;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	signal(SIGALRM, watchdog);

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		perror(path);
		return 1;
	}

	pthread_t threads[MAX_WORKERS];
	for (int i = 0; i < sWorkers; i++)
		pthread_create(&threads[i], NULL, worker, (void*)(addr_t)i);

	// below and above the translation map's batching threshold (64 pages)
	static const size_t kSizes[] = { 1, 17, 64, 200 };
	bigtime_t end = system_time() + (bigtime_t)seconds * 1000000;
	uint64_t round = 0;
	int forks = 0;
	while (system_time() < end && sFailures == 0) {
		round++;
		size_t pages = kSizes[round % B_COUNT_OF(kSizes)];
		bool file = (round / B_COUNT_OF(kSizes)) % 2 != 0;
		uint64_t* region = map_region(pages, file ? fd : -1);

		sRound = round;
		sRegion = region;
		sPages = pages;
		sWriteProtected = round % 3 == 0;

		// A worker stuck in a fault never reaches the next barrier.
		alarm(20);
		barrier_wait();
		barrier_wait();
		if (sWriteProtected
			&& mprotect(region, pages * B_PAGE_SIZE, PROT_READ) != 0) {
			perror("mprotect");
			return 1;
		}
		barrier_wait();
		if (!sWriteProtected) {
			// A shared file mapping is shared with the child, too.
			if (!file && round % 4 == 1) {
				int status = fork_round(region, pages);
				if (status != 0) {
					fprintf(stderr, "round %llu: child failed with %d\n",
						(unsigned long long)round, status);
					atomic_add(&sFailures, 1);
				}
				forks++;
			}
			barrier_wait();
			barrier_wait();
		}
		barrier_wait();
		alarm(0);
		munmap(region, pages * B_PAGE_SIZE);
	}

	sQuit = 1;
	barrier_wait();
	for (int i = 0; i < sWorkers; i++)
		pthread_join(threads[i], NULL);
	close(fd);
	unlink(path);

	printf("%d workers, %llu rounds, %d forks: %s\n", sWorkers,
		(unsigned long long)round, forks, sFailures == 0 ? "ok" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
