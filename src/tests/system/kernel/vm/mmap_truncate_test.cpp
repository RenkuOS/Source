/*
 * Copyright 2027, Alan Shearer, sakison@gmail.com.
 * Distributed under the terms of the MIT License.
 */


/*!	Reads a file through a mapping while it is truncated.

	A page fault that reads a page of a file needs a lock of the file system,
	which the file system may hold while it truncates the file. If truncating
	waits for the page in turn, neither gets anywhere, and the threads can't be
	killed anymore.

	usage: mmap_truncate_test [<seconds> [<file>]]
		Truncates and extends the file over and over.
	usage: mmap_truncate_test -c <file>
		Creates a file for -s.
	usage: mmap_truncate_test -s <file>
		Only makes the file smaller, step by step, and checks what the mapping
		shows. This needs a file that is not cached: restart the system, or
		mount the volume again, after -c.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <OS.h>


static const int kReaderCount = 6;
static const int kTruncaterCount = 2;
static const int kPageCount = 256;
static const int kShrinkPageCount = 32768;
static const int kHangSeconds = 20;

static size_t sPageSize;
static int sFile;
static unsigned char* sMapping;
static int sMappedPages;
static bool sShrinkOnly;
static pthread_key_t sJumpBuffer;
static sigjmp_buf sJumpBuffers[kReaderCount];

static volatile bool sQuit;
static volatile int sCurrentPages;
static int32 sFinished;
static volatile unsigned sTruncated[kTruncaterCount];
static volatile unsigned sReads[kReaderCount];
static volatile unsigned sFaults[kReaderCount];
static volatile unsigned sWrong[kReaderCount];


static void
fault_handler(int)
{
	// the page is beyond the end of the file
	siglongjmp(*(sigjmp_buf*)pthread_getspecific(sJumpBuffer), 1);
}


static void*
reader(void* data)
{
	const int index = (int)(long)data;
	unsigned seed = index * 7919 + 1;

	pthread_setspecific(sJumpBuffer, &sJumpBuffers[index]);

	while (!sQuit) {
		int page = rand_r(&seed) % sMappedPages;
		if (sShrinkOnly) {
			// stay close to the end of the file
			page = sCurrentPages - 1 - page % 64;
			if (page < 0)
				continue;
		}

		if (sigsetjmp(sJumpBuffers[index], 1) != 0) {
			sFaults[index]++;
			continue;
		}

		unsigned value = *(volatile unsigned*)(sMapping + page * sPageSize);
		sReads[index]++;
		if (sShrinkOnly && value != (unsigned)page + 1) {
			sWrong[index]++;
			fprintf(stderr, "page %d has %u\n", page, value);
		}
	}

	atomic_add(&sFinished, 1);
	return NULL;
}


static void*
truncater(void* data)
{
	const int index = (int)(long)data;
	unsigned seed = index * 104729 + 1;

	while (!sQuit) {
		int pages;
		if (sShrinkOnly) {
			pages = sCurrentPages - 1 - rand_r(&seed) % 128;
			if (pages <= 0)
				break;
			sCurrentPages = pages;
		} else
			pages = rand_r(&seed) % 2 == 0 ? 0 : sMappedPages;

		if (ftruncate(sFile, (off_t)pages * sPageSize) != 0) {
			fprintf(stderr, "ftruncate() failed: %s\n", strerror(errno));
			exit(1);
		}
		sTruncated[index]++;
	}

	if (sShrinkOnly)
		sQuit = true;
	atomic_add(&sFinished, 1);
	return NULL;
}


static int
create_file(const char* path)
{
	int file = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	unsigned* buffer = (unsigned*)calloc(1, sPageSize);
	if (file < 0 || buffer == NULL) {
		perror(path);
		return 1;
	}

	for (int i = 0; i < kShrinkPageCount; i++) {
		buffer[0] = i + 1;
		if (write(file, buffer, sPageSize) != (ssize_t)sPageSize) {
			perror("write");
			return 1;
		}
	}

	return fsync(file) == 0 && close(file) == 0 ? 0 : 1;
}


static unsigned
sum(volatile unsigned* values, int count)
{
	unsigned result = 0;
	for (int i = 0; i < count; i++)
		result += values[i];
	return result;
}


int
main(int argc, char** argv)
{
	sPageSize = sysconf(_SC_PAGESIZE);
	const char* path = "/tmp/mmap_truncate_test_file";
	int seconds = 30;

	if (argc == 3 && strcmp(argv[1], "-c") == 0)
		return create_file(argv[2]);
	if (argc == 3 && strcmp(argv[1], "-s") == 0) {
		sShrinkOnly = true;
		path = argv[2];
		seconds = 3600;
	} else {
		if (argc > 1)
			seconds = atoi(argv[1]);
		if (argc > 2)
			path = argv[2];
	}

	sMappedPages = sShrinkOnly ? kShrinkPageCount : kPageCount;
	sCurrentPages = sMappedPages;
	const int truncaterCount = sShrinkOnly ? 1 : kTruncaterCount;

	sFile = open(path, sShrinkOnly ? O_RDWR : O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (sFile < 0) {
		perror(path);
		return 1;
	}

	// an empty file can't be mapped
	if (!sShrinkOnly && ftruncate(sFile, sMappedPages * sPageSize) != 0) {
		perror("ftruncate");
		return 1;
	}

	sMapping = (unsigned char*)mmap(NULL, sMappedPages * sPageSize, PROT_READ,
		MAP_SHARED, sFile, 0);
	if (sMapping == MAP_FAILED) {
		perror("mmap");
		return 1;
	}

	pthread_key_create(&sJumpBuffer, NULL);

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = fault_handler;
	sigaction(SIGBUS, &action, NULL);
	sigaction(SIGSEGV, &action, NULL);

	pthread_t threads[kReaderCount + kTruncaterCount];
	int threadCount = 0;
	for (int i = 0; i < kReaderCount + truncaterCount; i++) {
		const bool isReader = i < kReaderCount;
		if (pthread_create(&threads[i], NULL, isReader ? reader : truncater,
				(void*)(long)(isReader ? i : i - kReaderCount)) != 0) {
			fprintf(stderr, "could not create a thread\n");
			return 1;
		}
		threadCount++;
	}

	unsigned last = 0;
	int idle = 0;
	for (int i = 0; i < seconds && !sQuit; i++) {
		sleep(1);

		unsigned truncated = sum(sTruncated, kTruncaterCount);
		idle = truncated == last ? idle + 1 : 0;
		last = truncated;
		if (idle >= kHangSeconds && !sQuit) {
			printf("FAILED: no progress for %d seconds after %u truncations\n",
				idle, truncated);
			fflush(stdout);
			_exit(1);
		}
	}

	// A thread that hangs can't be joined.
	sQuit = true;
	for (int i = 0; atomic_get(&sFinished) < threadCount; i++) {
		if (i == kHangSeconds) {
			printf("FAILED: threads still busy %d seconds after the end\n", i);
			fflush(stdout);
			_exit(1);
		}
		sleep(1);
	}
	for (int i = 0; i < threadCount; i++)
		pthread_join(threads[i], NULL);

	const unsigned wrong = sum(sWrong, kReaderCount);
	printf("%s: %u truncations, %u reads, %u beyond the end, %u wrong\n",
		wrong == 0 ? "ok" : "FAILED", sum(sTruncated, kTruncaterCount),
		sum(sReads, kReaderCount), sum(sFaults, kReaderCount), wrong);

	close(sFile);
	if (!sShrinkOnly)
		unlink(path);
	return wrong == 0 ? 0 : 1;
}
