/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Distributed under the terms of the MIT License.
 *
 * mlock_race_test: several threads mlock() and munlock() the same pages while
 * another thread drops them with madvise(MADV_FREE), so that mlock() has to
 * fault pages in while another thread's munlock() of the same range runs.
 * A kernel whose unlock_memory_etc() can take a wired range that another
 * thread's lock_memory_etc() is still using panics in
 * vm_area_get_locked_cache() (stress-ng --madvise does the same thing).
 *
 * usage: mlock_race_test [seconds] [threads] [pages]
 */

#include <OS.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>


static char* sRegion;
static size_t sSize;
static volatile int sStop;
static int32 sLocks, sFrees, sErrors;


static void*
locker_thread(void* arg)
{
	long locks = 0, errors = 0;
	(void)arg;
	while (!sStop) {
		if (mlock(sRegion, sSize) != 0) {
			errors++;
			continue;
		}
		sRegion[(locks * 4096) % sSize] = 1;
		if (munlock(sRegion, sSize) != 0)
			errors++;
		locks++;
	}
	atomic_add(&sLocks, (int32)locks);
	atomic_add(&sErrors, (int32)errors);
	return NULL;
}


static void*
free_thread(void* arg)
{
	long frees = 0;
	(void)arg;
	while (!sStop) {
		if (madvise(sRegion, sSize, MADV_FREE) == 0)
			frees++;
		memset(sRegion, 2, sSize / 2);
	}
	atomic_add(&sFrees, (int32)frees);
	return NULL;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	int threads = argc > 2 ? atoi(argv[2]) : 4;
	int pages = argc > 3 ? atoi(argv[3]) : 16;
	pthread_t thread[65];
	int i;

	if (threads < 1 || threads > 64 || pages < 1)
		return 2;
	sSize = (size_t)pages * 4096;
	sRegion = mmap(NULL, sSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sRegion == MAP_FAILED) {
		printf("mmap: %s\n", strerror(errno));
		return 1;
	}

	for (i = 0; i < threads; i++)
		pthread_create(&thread[i], NULL, locker_thread, NULL);
	pthread_create(&thread[threads], NULL, free_thread, NULL);
	sleep(seconds);
	sStop = 1;
	for (i = 0; i <= threads; i++)
		pthread_join(thread[i], NULL);

	printf("mlock_race_test: %d s, %d threads, %d pages: %ld mlock/munlock "
		"pairs, %ld MADV_FREE, %ld errors\n", seconds, threads, pages,
		(long)sLocks, (long)sFrees, (long)sErrors);
	return sErrors != 0;
}
