/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that read() and write() through the file cache never fail or
	lose data when a page of the user buffer is busy at the moment the file
	cache copies into or out of it.

	The file cache does not let page faults wait for busy pages while it
	works (the page might be one of its own), so such a fault fails. The
	file cache has to wait for the buffer itself and retry, instead of
	returning the error to the caller.

	Without arguments, the test runs two cases that make such a fault
	happen every time, without memory pressure: reading a file into a
	private mapping of the same file and writing a file from one, with the
	file's pages evicted first (they are busy in the file cache while the
	copy faults on the mapping). It also checks that a really bad buffer
	still fails with B_BAD_ADDRESS. It must run on a file system that uses
	the file cache (BFS): pass a directory as the first argument, the
	current directory is the default.

	"file_cache_busy_test DIR stress SECONDS [HOG_MIB [nocache]]" instead
	reads and writes files with known content from several threads, while
	a child process keeps writing HOG_MIB (default 1024) MiB of memory, and
	checks every result, the written files and that the source buffers are
	left alone. Run it with swap enabled on a machine with less memory than
	HOG_MIB: user buffer pages are then busy while they move to and from
	swap, and in the low memory state large requests bypass the cache and
	lock the user buffer, which fails with B_BUSY on such a page. With
	"nocache", the files are opened with O_NOCACHE, so that all I/O goes
	directly between the disk and the (locked) user buffers.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static const size_t kFileSize = 4 * 1024 * 1024;
static const int kIterations = 50;

static const int kStressThreads = 4;
static const size_t kStressFileSize = 32 * 1024 * 1024;
static const size_t kStressChunk = 2 * 1024 * 1024;

static char sDirectory[B_PATH_NAME_LENGTH / 2];
static bigtime_t sStopTime;
static int32 sErrors;
static int32 sOperations;
static bool sNoCache;


static uint32
pattern(uint32 seed, off_t offset)
{
	return (uint32)(offset / 4) * 2654435761u + seed;
}


static void
fill(void* buffer, size_t size, uint32 seed, off_t offset)
{
	uint32* words = (uint32*)buffer;
	for (size_t i = 0; i < size / 4; i++)
		words[i] = pattern(seed, offset + i * 4);
}


//! Returns the offset of the first wrong byte, or -1.
static ssize_t
check(const void* buffer, size_t size, uint32 seed, off_t offset)
{
	const uint32* words = (const uint32*)buffer;
	for (size_t i = 0; i < size / 4; i++) {
		if (words[i] != pattern(seed, offset + i * 4))
			return i * 4;
	}
	return -1;
}


static void
failure(const char* format, ...)
{
	// one write per line, the threads report at the same time
	char line[256];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	fprintf(stderr, "FAIL: %s\n", line);
	atomic_add(&sErrors, 1);
}


//! Setup failures, out of memory included, end the test instead of a check.
static void*
xmalloc(size_t size)
{
	void* buffer = malloc(size);
	if (buffer == NULL) {
		fprintf(stderr, "cannot allocate %zu bytes\n", size);
		exit(2);
	}
	return buffer;
}


static int
create_file(const char* name, size_t size, uint32 seed)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/%s", sDirectory, name);

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
		exit(2);
	}

	void* buffer = xmalloc(kStressChunk);
	for (size_t offset = 0; offset < size; offset += kStressChunk) {
		size_t length = size - offset < kStressChunk
			? size - offset : kStressChunk;
		fill(buffer, length, seed, offset);
		if (pwrite(fd, buffer, length, offset) != (ssize_t)length) {
			fprintf(stderr, "cannot write %s: %s\n", path, strerror(errno));
			exit(2);
		}
	}
	free(buffer);
	fsync(fd);
	return fd;
}


//! Opening a file with O_NOCACHE writes back and drops its cached pages.
static void
evict(const char* name)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/%s", sDirectory, name);
	int fd = open(path, O_RDONLY | O_NOCACHE);
	if (fd < 0) {
		fprintf(stderr, "cannot reopen %s: %s\n", path, strerror(errno));
		exit(2);
	}
	close(fd);
}


static void
remove_file(const char* name)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/%s", sDirectory, name);
	unlink(path);
}


static void
test_read_into_own_mapping()
{
	int fd = create_file("fcbusy-read", kFileSize, 1);
	int failed = 0;

	for (int i = 0; i < kIterations; i++) {
		evict("fcbusy-read");
		void* map = mmap(NULL, kFileSize, PROT_READ | PROT_WRITE, MAP_PRIVATE,
			fd, 0);
		if (map == MAP_FAILED) {
			fprintf(stderr, "mmap failed: %s\n", strerror(errno));
			exit(2);
		}

		ssize_t bytes = pread(fd, map, kFileSize, 0);
		if (bytes != (ssize_t)kFileSize) {
			if (failed++ == 0) {
				failure("read into own mapping: %zd bytes (%s)", bytes,
					bytes < 0 ? strerror(errno) : "short");
			}
		} else {
			ssize_t wrong = check(map, kFileSize, 1, 0);
			if (wrong >= 0 && failed++ == 0)
				failure("read into own mapping: wrong data at %zd", wrong);
		}
		munmap(map, kFileSize);
	}

	close(fd);
	remove_file("fcbusy-read");
	printf("read into own mapping: %d of %d failed\n", failed, kIterations);
}


static void
test_write_from_own_mapping()
{
	int fd = create_file("fcbusy-write", kFileSize, 2);
	int failed = 0;

	for (int i = 0; i < kIterations; i++) {
		evict("fcbusy-write");
		void* map = mmap(NULL, kFileSize, PROT_READ, MAP_PRIVATE, fd, 0);
		if (map == MAP_FAILED) {
			fprintf(stderr, "mmap failed: %s\n", strerror(errno));
			exit(2);
		}

		ssize_t bytes = pwrite(fd, map, kFileSize, 0);
		if (bytes != (ssize_t)kFileSize) {
			if (failed++ == 0) {
				failure("write from own mapping: %zd bytes (%s)", bytes,
					bytes < 0 ? strerror(errno) : "short");
			}
		}
		ssize_t wrong = check(map, kFileSize, 2, 0);
		if (wrong >= 0 && failed++ == 0)
			failure("write from own mapping: source changed at %zd", wrong);
		munmap(map, kFileSize);
	}

	// the file must still hold what it held
	evict("fcbusy-write");
	void* buffer = xmalloc(kFileSize);
	if (pread(fd, buffer, kFileSize, 0) != (ssize_t)kFileSize
		|| check(buffer, kFileSize, 2, 0) >= 0) {
		failed++;
		failure("write from own mapping: file content changed");
	}
	free(buffer);

	close(fd);
	remove_file("fcbusy-write");
	printf("write from own mapping: %d of %d failed\n", failed, kIterations);
}


static void
test_bad_address()
{
	int fd = create_file("fcbusy-bad", kFileSize, 3);
	evict("fcbusy-bad");

	void* map = mmap(NULL, kFileSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED) {
		fprintf(stderr, "mmap failed: %s\n", strerror(errno));
		exit(2);
	}
	munmap(map, kFileSize);

	ssize_t bytes = pread(fd, map, kFileSize, 0);
	if (bytes != -1 || errno != B_BAD_ADDRESS) {
		failure("read into unmapped memory: %zd (%s), wanted B_BAD_ADDRESS",
			bytes, strerror(errno));
	}
	bytes = pwrite(fd, map, kFileSize, 0);
	if (bytes != -1 || errno != B_BAD_ADDRESS) {
		failure("write from unmapped memory: %zd (%s), wanted B_BAD_ADDRESS",
			bytes, strerror(errno));
	}

	// memory that cannot be written to is a bad buffer for reading
	void* readOnly = mmap(NULL, kFileSize, PROT_READ,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (readOnly == MAP_FAILED) {
		fprintf(stderr, "mmap failed: %s\n", strerror(errno));
		exit(2);
	}
	bytes = pread(fd, readOnly, kFileSize, 0);
	if (bytes != -1 || errno != B_BAD_ADDRESS) {
		failure("read into read-only memory: %zd (%s), wanted B_BAD_ADDRESS",
			bytes, strerror(errno));
	}
	munmap(readOnly, kFileSize);

	close(fd);
	remove_file("fcbusy-bad");
	printf("bad address: done\n");
}


static void
hog(size_t mib)
{
	// keep writing all of it, so its pages go to swap and come back
	char* memory = (char*)malloc(mib * 1024 * 1024);
	if (memory == NULL)
		_exit(1);
	for (uint8 round = 1; ; round++) {
		for (size_t offset = 0; offset < mib * 1024 * 1024;
				offset += B_PAGE_SIZE) {
			memory[offset] = round;
		}
	}
}


static void*
stress_thread(void* _index)
{
	int index = (int)(addr_t)_index;
	char name[32];
	snprintf(name, sizeof(name), "fcbusy-stress-%d", index);
	uint32 seed = 100 + index;

	int fd = create_file(name, kStressFileSize, seed);
	if (sNoCache) {
		// the I/O goes straight between the device and the locked buffer
		close(fd);
		char path[B_PATH_NAME_LENGTH];
		snprintf(path, sizeof(path), "%s/%s", sDirectory, name);
		fd = open(path, O_RDWR | O_NOCACHE);
		if (fd < 0) {
			fprintf(stderr, "cannot reopen %s: %s\n", path, strerror(errno));
			exit(2);
		}
	}

	// One read buffer and one source buffer per chunk of the file, used in
	// random order: they are idle long enough for the page daemon to move
	// them to swap, and are often busy there when the I/O touches them.
	const int chunks = kStressFileSize / kStressChunk;
	char* buffers[chunks];
	char* sources[chunks];
	for (int i = 0; i < chunks; i++) {
		buffers[i] = (char*)xmalloc(kStressChunk);
		sources[i] = (char*)xmalloc(kStressChunk);
		memset(buffers[i], 0, kStressChunk);
		fill(sources[i], kStressChunk, seed, (off_t)i * kStressChunk);
	}
	unsigned int random = index;

	while (system_time() < sStopTime) {
		int chunk = rand_r(&random) % chunks;
		off_t offset = (off_t)chunk * kStressChunk;

		if (rand_r(&random) % 2 == 0) {
			char* buffer = buffers[rand_r(&random) % chunks];
			ssize_t bytes = pread(fd, buffer, kStressChunk, offset);
			if (bytes != (ssize_t)kStressChunk) {
				failure("%s: read at %lld: %zd (%s)", name, (long long)offset,
					bytes, bytes < 0 ? strerror(errno) : "short");
			} else {
				ssize_t wrong = check(buffer, kStressChunk, seed, offset);
				if (wrong >= 0) {
					failure("%s: read at %lld: wrong data at +%zd (%#" B_PRIx32
						" instead of %#" B_PRIx32 ")", name, (long long)offset,
						wrong, *(uint32*)(buffer + wrong),
						pattern(seed, offset + wrong));
				}
			}
		} else {
			// the same data again, from a buffer that may be in swap
			char* source = sources[chunk];
			ssize_t bytes = pwrite(fd, source, kStressChunk, offset);
			if (bytes != (ssize_t)kStressChunk) {
				failure("%s: write at %lld: %zd (%s)", name, (long long)offset,
					bytes, bytes < 0 ? strerror(errno) : "short");
			}
			ssize_t wrong = check(source, kStressChunk, seed, offset);
			if (wrong >= 0) {
				failure("%s: write at %lld: source changed at +%zd", name,
					(long long)offset, wrong);
			}
		}
		atomic_add(&sOperations, 1);
	}

	// everything written must be on disk as it was meant to be
	evict(name);
	for (off_t offset = 0; offset < (off_t)kStressFileSize;
			offset += kStressChunk) {
		ssize_t bytes = pread(fd, buffers[0], kStressChunk, offset);
		if (bytes != (ssize_t)kStressChunk
			|| check(buffers[0], kStressChunk, seed, offset) >= 0) {
			failure("%s: file content wrong at %lld", name, (long long)offset);
			break;
		}
	}

	// The buffers are not freed: freeing one can cut a heap area while
	// another thread pages in a part of it, which is a different problem
	// than the one this test is about. They go away with the team.
	close(fd);
	remove_file(name);
	return NULL;
}


static void
test_stress(int seconds, size_t hogMiB)
{
	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "cannot start the memory hog: %s\n", strerror(errno));
		exit(2);
	}
	if (child == 0)
		hog(hogMiB);

	sStopTime = system_time() + seconds * 1000000LL;
	pthread_t threads[kStressThreads];
	for (int i = 0; i < kStressThreads; i++)
		pthread_create(&threads[i], NULL, stress_thread, (void*)(addr_t)i);
	for (int i = 0; i < kStressThreads; i++)
		pthread_join(threads[i], NULL);

	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
	printf("stress: %" B_PRId32 " operations, %" B_PRId32 " failed\n",
		sOperations, sErrors);
}


int
main(int argc, char** argv)
{
	strlcpy(sDirectory, argc > 1 ? argv[1] : ".", sizeof(sDirectory));
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc > 3 && strcmp(argv[2], "stress") == 0) {
		sNoCache = argc > 5 && strcmp(argv[5], "nocache") == 0;
		test_stress(atoi(argv[3]), argc > 4 ? atoi(argv[4]) : 1024);
	} else {
		test_read_into_own_mapping();
		test_write_from_own_mapping();
		test_bad_address();
	}

	if (sErrors != 0) {
		printf("FAILED (%" B_PRId32 " errors)\n", sErrors);
		return 1;
	}
	printf("PASSED\n");
	return 0;
}
