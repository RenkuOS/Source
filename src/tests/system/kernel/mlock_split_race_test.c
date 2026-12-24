/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	mlock_split_race_test: one thread mlock()s and munlock()s a 64-page
	anonymous mapping while another keeps changing 8 pages in the middle of
	it: it unmaps them (a gap), maps a shared file there (not anonymous), then
	maps anonymous memory there again (the area is split in three).

	mlock() handles the range in two passes, and the address space is
	unlocked between them, so the second pass can find the areas changed.
	It must still visit every area of the range, report a gap or a file
	area, and not panic.

	The test passes if mlock()/munlock() return only 0, ENOMEM (a gap),
	EINVAL (the file area) or EFAULT, and a final mlock()/munlock() of the
	restored range works. Which result a call gets depends on timing, so the
	test cannot show that a part of the range was skipped; it checks that
	every shape of the range is handled safely.

	usage: mlock_split_race_test [seconds]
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
#define HOLE_START 24
#define HOLE_PAGES 8


static char* sBase;
static long sPageSize;
static int sFile;
static volatile int sStop;
static long sCalls, sOk, sNoMemory, sInvalid, sOther;
static int sFirstOther;


static void*
locker(void* cookie)
{
	while (!sStop) {
		int result = (sCalls & 1) == 0
			? mlock(sBase, PAGE_COUNT * sPageSize)
			: munlock(sBase, PAGE_COUNT * sPageSize);
		int error = result == 0 ? 0 : errno;

		sCalls++;
		if (error == 0)
			sOk++;
		else if (error == ENOMEM || error == EFAULT)
			sNoMemory++;
		else if (error == EINVAL)
			sInvalid++;
		else if (sOther++ == 0)
			sFirstOther = error;
	}
	return NULL;
}


static void*
changer(void* cookie)
{
	char* hole = sBase + HOLE_START * sPageSize;
	size_t size = HOLE_PAGES * sPageSize;
	long round = 0;

	while (!sStop) {
		munmap(hole, size);
		usleep(round % 7);
		if (mmap(hole, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
				sFile, 0) == MAP_FAILED) {
			perror("mmap file");
			exit(2);
		}
		usleep(round % 5);
		if (mmap(hole, size, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
			perror("mmap anonymous");
			exit(2);
		}
		memset(hole, 1, size);
		round++;
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	char path[] = "/tmp/mlock_split_raceXXXXXX";
	pthread_t lockThread, changeThread;
	int lockResult, unlockResult;

	sPageSize = sysconf(_SC_PAGESIZE);
	sFile = mkstemp(path);
	if (sFile < 0 || ftruncate(sFile, HOLE_PAGES * sPageSize) != 0) {
		perror("file");
		return 2;
	}
	unlink(path);

	sBase = (char*)mmap(NULL, PAGE_COUNT * sPageSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sBase == MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	memset(sBase, 1, PAGE_COUNT * sPageSize);

	pthread_create(&lockThread, NULL, locker, NULL);
	pthread_create(&changeThread, NULL, changer, NULL);
	sleep(seconds);
	sStop = 1;
	pthread_join(lockThread, NULL);
	pthread_join(changeThread, NULL);

	// the changer always leaves anonymous memory in the hole
	lockResult = mlock(sBase, PAGE_COUNT * sPageSize);
	unlockResult = munlock(sBase, PAGE_COUNT * sPageSize);

	printf("mlock_split_race_test: %ld calls: %ld ok, %ld ENOMEM/EFAULT, "
		"%ld EINVAL, %ld other", sCalls, sOk, sNoMemory, sInvalid, sOther);
	if (sOther > 0)
		printf(" (first: %s)", strerror(sFirstOther));
	printf("; final mlock %d, munlock %d\n", lockResult, unlockResult);

	return sOther == 0 && lockResult == 0 && unlockResult == 0 ? 0 : 1;
}
