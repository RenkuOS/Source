/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Tests MADV_DONTNEED, MADV_WILLNEED and MADV_FREE, and prints a first-touch
	microbenchmark with and without MADV_WILLNEED.
*/

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static int sFailures = 0;

#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
				#condition); \
			sFailures++; \
		} \
	} while (false)


static size_t
ram_size(void* address)
{
	area_info info;
	if (get_area_info(area_for(address), &info) != B_OK)
		return (size_t)-1;
	return info.ram_size;
}


static bool
all_bytes(const void* address, size_t size, uint8 value)
{
	const uint8* bytes = (const uint8*)address;
	for (size_t i = 0; i < size; i++) {
		if (bytes[i] != value)
			return false;
	}
	return true;
}


static void*
map_anonymous(size_t size, int protection, int flags)
{
	void* address = mmap(NULL, size, protection, flags | MAP_ANONYMOUS, -1, 0);
	if (address == MAP_FAILED) {
		fprintf(stderr, "mmap failed: %s\n", strerror(errno));
		exit(1);
	}
	return address;
}


static void
test_dontneed_private_anonymous()
{
	const size_t kSize = 64 * B_PAGE_SIZE;
	void* address = map_anonymous(kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	memset(address, 0xab, kSize);
	CHECK(ram_size(address) == kSize);

	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	CHECK(ram_size(address) == 0);
	CHECK(all_bytes(address, kSize, 0));

	// POSIX_MADV_DONTNEED is only a hint and keeps the data
	memset(address, 0xcd, kSize);
	CHECK(posix_madvise(address, kSize, POSIX_MADV_DONTNEED) == 0);
	CHECK(ram_size(address) == kSize);
	CHECK(all_bytes(address, kSize, 0xcd));

	// ... while MADV_DONTNEED still zeroes
	CHECK(madvise(address, kSize / 2, MADV_DONTNEED) == 0);
	CHECK(ram_size(address) == kSize / 2);
	CHECK(all_bytes(address, kSize / 2, 0));
	CHECK(all_bytes((uint8*)address + kSize / 2, kSize / 2, 0xcd));

	// posix_madvise() returns error numbers instead of setting errno
	CHECK(posix_madvise((char*)address + 1, B_PAGE_SIZE, POSIX_MADV_WILLNEED)
		== EINVAL);
	CHECK(posix_madvise(address, B_PAGE_SIZE, 1000) == EINVAL);

	munmap(address, kSize);
}


/*!	After fork() the pages live in a cache shared copy-on-write with the child.
	DONTNEED in the parent must still read back zeroes, and must not affect the
	child's copy.
*/
static void
test_dontneed_after_fork()
{
	const size_t kSize = 16 * B_PAGE_SIZE;
	void* address = map_anonymous(kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	memset(address, 0xab, kSize);

	int toChild[2], toParent[2];
	CHECK(pipe(toChild) == 0 && pipe(toParent) == 0);

	pid_t child = fork();
	if (child == 0) {
		char c;
		read(toChild[0], &c, 1);
		bool intact = all_bytes(address, kSize, 0xab);
		CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
		bool zeroed = all_bytes(address, kSize, 0);
		write(toParent[1], "x", 1);
		_exit(intact && zeroed && sFailures == 0 ? 0 : 1);
	}

	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	CHECK(all_bytes(address, kSize, 0));
	memset(address, 0x11, B_PAGE_SIZE);
	write(toChild[1], "x", 1);

	char c;
	read(toParent[0], &c, 1);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(all_bytes(address, B_PAGE_SIZE, 0x11));

	munmap(address, kSize);
}


static void
test_dontneed_shared()
{
	const size_t kSize = 8 * B_PAGE_SIZE;

	// shared anonymous memory keeps its content
	void* address = map_anonymous(kSize, PROT_READ | PROT_WRITE, MAP_SHARED);
	memset(address, 0x5a, kSize);
	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	CHECK(madvise(address, kSize, MADV_FREE) == 0);
	CHECK(all_bytes(address, kSize, 0x5a));
	munmap(address, kSize);

	// file mappings
	const char* fileName = "/tmp/madvise-test-file";
	int fd = open(fileName, O_CREAT | O_RDWR | O_TRUNC, 0644);
	CHECK(fd >= 0);
	char page[B_PAGE_SIZE];
	memset(page, 0x77, sizeof(page));
	for (size_t i = 0; i < kSize / B_PAGE_SIZE; i++)
		CHECK(write(fd, page, sizeof(page)) == (ssize_t)sizeof(page));

	// shared: modifications are kept
	address = mmap(NULL, kSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(address != MAP_FAILED);
	memset(address, 0x66, kSize);
	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	CHECK(all_bytes(address, kSize, 0x66));
	munmap(address, kSize);

	// private: private modifications are dropped, the file shows again
	address = mmap(NULL, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	CHECK(address != MAP_FAILED);
	CHECK(all_bytes(address, kSize, 0x66));
	memset(address, 0x99, kSize);
	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	CHECK(all_bytes(address, kSize, 0x66));
	munmap(address, kSize);

	close(fd);
	unlink(fileName);
}


static void
test_free()
{
	const size_t kSize = 32 * B_PAGE_SIZE;
	void* address = map_anonymous(kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	memset(address, 0xab, kSize);
	CHECK(madvise(address, kSize, MADV_FREE) == 0);
	CHECK(ram_size(address) == 0);
	CHECK(all_bytes(address, kSize, 0));
	munmap(address, kSize);
}


static void
test_willneed()
{
	const size_t kSize = 64 * B_PAGE_SIZE;
	void* address = map_anonymous(kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	memset(address, 0xab, B_PAGE_SIZE);

	// populates the rest, keeps the existing page
	CHECK(madvise(address, kSize, MADV_WILLNEED) == 0);
	CHECK(ram_size(address) == kSize);
	CHECK(all_bytes(address, B_PAGE_SIZE, 0xab));
	CHECK(all_bytes((uint8*)address + B_PAGE_SIZE, kSize - B_PAGE_SIZE, 0));
	memset(address, 0x42, kSize);
	CHECK(all_bytes(address, kSize, 0x42));

	// DONTNEED then WILLNEED gives zeroes
	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	CHECK(madvise(address, kSize, MADV_WILLNEED) == 0);
	CHECK(ram_size(address) == kSize);
	CHECK(all_bytes(address, kSize, 0));

	// inaccessible pages stay unpopulated
	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	CHECK(mprotect((uint8*)address + kSize / 2, kSize / 2, PROT_NONE) == 0);
	CHECK(madvise(address, kSize, MADV_WILLNEED) == 0);
	CHECK(ram_size(address) == kSize / 2);
	munmap(address, kSize);

	address = map_anonymous(kSize, PROT_NONE, MAP_PRIVATE);
	CHECK(madvise(address, kSize, MADV_WILLNEED) == 0);
	CHECK(ram_size(address) == 0);
	munmap(address, kSize);

	// a range spanning two areas and a hole
	uint8* range = (uint8*)map_anonymous(3 * kSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	CHECK(munmap(range + kSize, kSize) == 0);
	CHECK(madvise(range, 3 * kSize, MADV_WILLNEED) == 0);
	CHECK(ram_size(range) == kSize);
	CHECK(ram_size(range + 2 * kSize) == kSize);
	CHECK(madvise(range, 3 * kSize, MADV_DONTNEED) == 0);
	CHECK(ram_size(range) == 0);
	CHECK(ram_size(range + 2 * kSize) == 0);
	munmap(range, kSize);
	munmap(range + 2 * kSize, kSize);

	// shared anonymous memory can be populated as well
	address = map_anonymous(kSize, PROT_READ | PROT_WRITE, MAP_SHARED);
	CHECK(madvise(address, kSize, MADV_WILLNEED) == 0);
	CHECK(ram_size(address) == kSize);
	CHECK(all_bytes(address, kSize, 0));
	munmap(address, kSize);
}


static void
test_invalid()
{
	char* address = (char*)map_anonymous(B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	const int advices[] = { MADV_NORMAL, MADV_WILLNEED, MADV_DONTNEED,
		MADV_FREE };
	for (size_t i = 0; i < sizeof(advices) / sizeof(advices[0]); i++) {
		errno = 0;
		CHECK(madvise(address + 1, B_PAGE_SIZE, advices[i]) == -1
			&& errno == EINVAL);
		errno = 0;
		CHECK(madvise((void*)(~(addr_t)0 & ~(B_PAGE_SIZE - 1)), B_PAGE_SIZE,
			advices[i]) == -1 && errno == ENOMEM);
		// unmapped holes are ignored, as before
		CHECK(madvise(address + B_PAGE_SIZE * 1024, B_PAGE_SIZE, advices[i])
			== 0);
	}
	errno = 0;
	CHECK(madvise(address, B_PAGE_SIZE, 1000) == -1 && errno == EINVAL);
	munmap(address, B_PAGE_SIZE);
}


/*!	Time to first-touch (write) every page of a fresh mapping, with and without
	a preceding MADV_WILLNEED, which is included in the measured time.
*/
static void
benchmark_willneed()
{
	const size_t kPages = 16384;
	const size_t kSize = kPages * B_PAGE_SIZE;
	for (int run = 0; run < 3; run++) {
		for (int willNeed = 0; willNeed < 2; willNeed++) {
			uint8* address = (uint8*)map_anonymous(kSize,
				PROT_READ | PROT_WRITE, MAP_PRIVATE);
			bigtime_t start = system_time();
			if (willNeed)
				madvise(address, kSize, MADV_WILLNEED);
			bigtime_t advised = system_time();
			for (size_t i = 0; i < kSize; i += B_PAGE_SIZE)
				address[i] = 1;
			bigtime_t end = system_time();
			printf("first touch %s: %.3f us/page (madvise %.3f, touch %.3f)\n",
				willNeed ? "with WILLNEED   " : "without WILLNEED",
				(double)(end - start) / kPages,
				(double)(advised - start) / kPages,
				(double)(end - advised) / kPages);
			munmap(address, kSize);
		}
	}
}


int
main()
{
	test_dontneed_private_anonymous();
	test_dontneed_after_fork();
	test_dontneed_shared();
	test_free();
	test_willneed();
	test_invalid();

	benchmark_willneed();

	if (sFailures != 0) {
		printf("madvise_test: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("madvise_test: all tests passed\n");
	return 0;
}
