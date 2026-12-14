/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	mlock_truncate_race_test: two threads mlock() and munlock() the pages of a
	file mapping while a third shrinks and grows the file. mlock() of a
	MAP_SHARED file mapping fails with EINVAL, but a kernel that wires the
	range before checking that frees a page that is still wired when the
	truncate runs in between, and panics with "ASSERT page->WiredCount() == 0"
	in VMCache::_FreePageRange() (stress-ng --mmaptorture does the same).

	The test passes if the machine is still up when it ends. "private" maps
	the file MAP_PRIVATE instead: mlock() then succeeds, and a kernel that
	wires the pages of the file's cache below the private mapping's anonymous
	cache (instead of copying them into it first) panics the same way.

	usage: mlock_truncate_race_test [seconds] [shared|private]
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>


#define PAGE_COUNT 64


static long sPageSize;
static int sFile;
static char* sMapping;
static volatile int sStop;
static unsigned long sLocks[2];
static unsigned long sInvalid[2];
static unsigned long sOtherErrors[2];
static unsigned long sTruncates;


static void*
locker_thread(void* data)
{
	int index = (int)(long)data;
	int i;

	while (!sStop) {
		for (i = 0; i < PAGE_COUNT && !sStop; i++) {
			char* page = sMapping + i * sPageSize;
			if (mlock(page, sPageSize) == 0) {
				sLocks[index]++;
				munlock(page, sPageSize);
			} else if (errno == EINVAL)
				sInvalid[index]++;
			else
				sOtherErrors[index]++;
		}
	}
	return NULL;
}


static void*
truncate_thread(void* data)
{
	(void)data;

	while (!sStop) {
		ftruncate(sFile, (rand() % PAGE_COUNT) * sPageSize);
		ftruncate(sFile, PAGE_COUNT * sPageSize);
		sTruncates++;
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	int shared = argc <= 2 || strcmp(argv[2], "private") != 0;
	char path[64];
	pthread_t threads[3];
	int i;

	sPageSize = sysconf(_SC_PAGESIZE);

	snprintf(path, sizeof(path), "mlock_truncate_race_test.%d",
		(int)getpid());
	sFile = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (sFile < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 1;
	}
	unlink(path);
	if (ftruncate(sFile, PAGE_COUNT * sPageSize) != 0) {
		fprintf(stderr, "ftruncate: %s\n", strerror(errno));
		return 1;
	}

	sMapping = (char*)mmap(NULL, PAGE_COUNT * sPageSize,
		PROT_READ | PROT_WRITE, shared ? MAP_SHARED : MAP_PRIVATE, sFile, 0);
	if (sMapping == MAP_FAILED) {
		fprintf(stderr, "mmap: %s\n", strerror(errno));
		return 1;
	}

	pthread_create(&threads[0], NULL, locker_thread, (void*)0L);
	pthread_create(&threads[1], NULL, locker_thread, (void*)1L);
	pthread_create(&threads[2], NULL, truncate_thread, NULL);
	sleep(seconds);
	sStop = 1;
	for (i = 0; i < 3; i++)
		pthread_join(threads[i], NULL);

	printf("mlock_truncate_race_test: %s mapping, %d s: mlock() succeeded "
		"%lu, EINVAL %lu, other errors %lu; %lu truncate rounds; no panic\n",
		shared ? "MAP_SHARED" : "MAP_PRIVATE", seconds,
		sLocks[0] + sLocks[1], sInvalid[0] + sInvalid[1],
		sOtherErrors[0] + sOtherErrors[1], sTruncates);
	return 0;
}
