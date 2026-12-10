/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Tests MADV_DONTNEED, MADV_WILLNEED and MADV_FREE.
	"--bench" prints a first-touch microbenchmark with and without
	MADV_WILLNEED instead, "--stress <seconds>" runs a randomized stress test.
*/

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>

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


static uint64
free_memory()
{
	system_info info;
	get_system_info(&info);
	return info.free_memory;
}


/*!	Makes commitments show in the free memory. With swap, that is the smaller
	of the RAM and the RAM plus swap pools, and only the latter counts
	commitments: a committed ballast as large as the swap makes it the smaller
	one.
	\return the ballast area to delete, 0 without swap, or an error if
		commitments don't show.
*/
static area_id
show_commitments()
{
	system_info info;
	get_system_info(&info);
	area_id ballast = 0;
	if (info.max_swap_pages > 0) {
		void* address;
		ballast = create_area("madvise ballast", &address, B_ANY_ADDRESS,
			info.max_swap_pages * B_PAGE_SIZE, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA);
		if (ballast < 0)
			return ballast;
	}

	// probe that committing 1 MB shows
	const size_t kProbeSize = 256 * B_PAGE_SIZE;
	const int64 before = free_memory();
	void* address;
	area_id probe = create_area("madvise probe", &address, B_ANY_ADDRESS,
		kProbeSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	const int64 change = before - (int64)free_memory();
	delete_area(probe);
	if (probe < 0 || change < (int64)kProbeSize / 2
		|| change > (int64)kProbeSize * 2) {
		if (ballast > 0)
			delete_area(ballast);
		return B_ERROR;
	}
	return ballast;
}


/*!	Checks that the free memory changed by less than \a limit since
	\a before, if show_commitments() made commitments show.
*/
static void
check_commitment_kept(const char* test, area_id ballast, int64 before,
	int64 limit)
{
	if (ballast < 0) {
		printf("%s: commitments don't show in the free memory, unchecked\n",
			test);
		return;
	}
	const int64 change = (int64)free_memory() - before;
	if (change >= limit || change <= -limit) {
		fprintf(stderr, "%s: free memory changed by %lld\n", test,
			(long long)change);
	}
	CHECK(change < limit && change > -limit);
	if (ballast > 0)
		delete_area(ballast);
}


/*!	Creates an unlinked temporary file of \a pages pages; page i is filled with
	the byte file_byte(seed, i).
*/
static uint8
file_byte(int seed, size_t page)
{
	return (uint8)(page * 13 + seed * 31 + 1) | 1;
}


static int
create_file(size_t pages, int seed)
{
	char path[] = "/tmp/madvise_test.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) {
		fprintf(stderr, "mkstemp failed: %s\n", strerror(errno));
		exit(1);
	}
	unlink(path);

	uint8 page[B_PAGE_SIZE];
	for (size_t i = 0; i < pages; i++) {
		memset(page, file_byte(seed, i), sizeof(page));
		if (write(fd, page, sizeof(page)) != (ssize_t)sizeof(page)) {
			fprintf(stderr, "write failed: %s\n", strerror(errno));
			exit(1);
		}
	}
	return fd;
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

	// only the POSIX advice values are accepted: 6 is MADV_FREE
	CHECK(posix_madvise(address, kSize, 6) == EINVAL);
	CHECK(all_bytes(address, kSize / 2, 0));
	CHECK(all_bytes((uint8*)address + kSize / 2, kSize / 2, 0xcd));

	// POSIX_MADV_DONTNEED checks the arguments like the other values
	CHECK(posix_madvise((char*)address + 1, B_PAGE_SIZE, POSIX_MADV_DONTNEED)
		== EINVAL);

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
		bool advised = madvise(address, kSize, MADV_DONTNEED) == 0;
		bool zeroed = all_bytes(address, kSize, 0);
		write(toParent[1], "x", 1);
		_exit(intact && advised && zeroed ? 0 : 1);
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

	for (int i = 0; i < 2; i++) {
		close(toChild[i]);
		close(toParent[i]);
	}
	munmap(address, kSize);
}


/*!	Runs \a check in a fork()ed child, which is still alive while the parent
	calls \a parentAction. The child calls \a check again after that. Returns
	whether both checks in the child succeeded.
*/
static bool
with_child(bool (*check)(void*), void* data, void (*parentAction)(void*))
{
	int toChild[2], toParent[2];
	if (pipe(toChild) != 0 || pipe(toParent) != 0)
		return false;

	pid_t child = fork();
	if (child == 0) {
		bool ok = check(data);
		write(toParent[1], "x", 1);
		char c;
		read(toChild[0], &c, 1);
		_exit(ok && check(data) ? 0 : 1);
	}

	char c;
	read(toParent[0], &c, 1);
	parentAction(data);
	write(toChild[1], "x", 1);

	int status;
	bool ok = waitpid(child, &status, 0) == child && WIFEXITED(status)
		&& WEXITSTATUS(status) == 0;
	for (int i = 0; i < 2; i++) {
		close(toChild[i]);
		close(toParent[i]);
	}
	return ok;
}


static const size_t kForkTestSize = 8 * B_PAGE_SIZE;


static bool
all_0x99(void* address)
{
	return all_bytes(address, kForkTestSize, 0x99);
}


static bool
all_0xab(void* address)
{
	return all_bytes(address, kForkTestSize, 0xab);
}


static int sForkTestFile;


/*!	Parent side of test_dontneed_private_file_after_fork(): the file cache
	keeps the first half of the file, the second half must be read again.
*/
static void
file_dontneed(void* address)
{
	const size_t half = kForkTestSize / 2;
	CHECK(ftruncate(sForkTestFile, half) == 0);
	CHECK(ftruncate(sForkTestFile, kForkTestSize) == 0);

	CHECK(madvise(address, kForkTestSize, MADV_DONTNEED) == 0);
	for (size_t i = 0; i < half / B_PAGE_SIZE; i++) {
		CHECK(all_bytes((uint8*)address + i * B_PAGE_SIZE, B_PAGE_SIZE,
			file_byte(0, i)));
	}
	// the truncated part of the file reads back as zeroes
	CHECK(all_bytes((uint8*)address + half, half, 0));
}


/*!	After fork() the private writes to a file mapping live in a cache shared
	with the child. DONTNEED in the parent must show the file again, not the
	shared private data, and must leave the child's copy alone.
*/
static void
test_dontneed_private_file_after_fork()
{
	sForkTestFile = create_file(kForkTestSize / B_PAGE_SIZE, 0);
	void* address = mmap(NULL, kForkTestSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE, sForkTestFile, 0);
	CHECK(address != MAP_FAILED);
	memset(address, 0x99, kForkTestSize);

	CHECK(with_child(all_0x99, address, file_dontneed));

	munmap(address, kForkTestSize);
	close(sForkTestFile);
}


static void
readonly_dontneed(void* address)
{
	CHECK(madvise(address, kForkTestSize, MADV_DONTNEED) == 0);
	CHECK(all_bytes(address, kForkTestSize, 0));
}


/*!	Like test_dontneed_after_fork(), but for read-only memory, which can't be
	zeroed by writing to it.
*/
static void
test_dontneed_readonly_after_fork()
{
	void* address = map_anonymous(kForkTestSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	memset(address, 0xab, kForkTestSize);
	CHECK(mprotect(address, kForkTestSize, PROT_READ) == 0);

	CHECK(with_child(all_0xab, address, readonly_dontneed));

	munmap(address, kForkTestSize);
}


struct Writer {
	uint8*			base;
	size_t			pages;
	volatile bool	stop;
	volatile bool	running;
};


static void*
writer_thread(void* data)
{
	Writer& writer = *(Writer*)data;
	while (!writer.stop) {
		for (size_t i = 0; i < writer.pages; i++)
			writer.base[i * B_PAGE_SIZE] = 0x5a;
		writer.running = true;
	}
	return NULL;
}


static bool
child_waits(void*)
{
	return true;
}


static Writer sWriter;


/*!	Parent side of test_dontneed_concurrent_writes(): DONTNEED while another
	thread writes the first byte of every page.
*/
static void
dontneed_while_writing(void*)
{
	sWriter.stop = false;
	sWriter.running = false;
	pthread_t thread;
	CHECK(pthread_create(&thread, NULL, writer_thread, &sWriter) == 0);
	while (!sWriter.running)
		;
	for (int i = 0; i < 20; i++) {
		CHECK(madvise(sWriter.base, sWriter.pages * B_PAGE_SIZE,
			MADV_DONTNEED) == 0);
	}
	sWriter.stop = true;
	pthread_join(thread, NULL);
}


/*!	A write racing with DONTNEED must not copy the old page of a fork()ed
	source in: every page reads back as zeroes, except maybe the written byte.
*/
static void
test_dontneed_concurrent_writes()
{
	const size_t kPages = 1024;
	sWriter.pages = kPages;
	sWriter.base = (uint8*)map_anonymous(kPages * B_PAGE_SIZE,
		PROT_READ | PROT_WRITE, MAP_PRIVATE);

	bool clean = true;
	for (int run = 0; run < 5 && clean; run++) {
		memset(sWriter.base, 0xab, kPages * B_PAGE_SIZE);
		CHECK(with_child(child_waits, NULL, dontneed_while_writing));
		for (size_t i = 0; i < kPages && clean; i++) {
			clean = all_bytes(sWriter.base + i * B_PAGE_SIZE + 1,
				B_PAGE_SIZE - 1, 0);
		}
	}
	CHECK(clean);

	munmap(sWriter.base, kPages * B_PAGE_SIZE);
}


/*!	Memory that doesn't overcommit commits the present pages of read-only
	offsets. DONTNEED replacing such pages of a fork()ed source must keep them
	committed.
*/
static void
test_dontneed_commitment()
{
	const size_t kPages = 4096;
	const size_t kSize = kPages * B_PAGE_SIZE;
	uint8* address = (uint8*)map_anonymous(kSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	memset(address, 0xab, kSize);

	int toChild[2];
	CHECK(pipe(toChild) == 0);
	pid_t child = fork();
	if (child == 0) {
		char c;
		read(toChild[0], &c, 1);
		_exit(0);
	}

	// pages of our own in front of those shared with the child
	memset(address, 0xcd, kSize);
	CHECK(mprotect(address + B_PAGE_SIZE, kSize - B_PAGE_SIZE, PROT_READ)
		== 0);

	const area_id ballast = show_commitments();
	const int64 before = free_memory();
	CHECK(madvise(address, kSize, MADV_DONTNEED) == 0);
	check_commitment_kept("test_dontneed_commitment", ballast, before,
		kSize / 2);
	CHECK(all_bytes(address, kSize, 0));

	// the pages can be written again
	CHECK(mprotect(address, kSize, PROT_READ | PROT_WRITE) == 0);
	memset(address, 0x11, kSize);
	CHECK(all_bytes(address, kSize, 0x11));

	write(toChild[1], "x", 1);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	close(toChild[0]);
	close(toChild[1]);
	munmap(address, kSize);
}


/*!	Without a source, memory that doesn't overcommit commits all readable
	offsets: DONTNEED on a read-only page must not take its commitment back.
	A kernel with assertions panics once the commitment drops below the
	cache's page count.
*/
static void
test_dontneed_commitment_unforked()
{
	const size_t kPages = 1025;
	const size_t kSize = kPages * B_PAGE_SIZE;
	const size_t kReadOnlySize = kSize - B_PAGE_SIZE;
	uint8* address = (uint8*)map_anonymous(kSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	memset(address, 0xab, B_PAGE_SIZE);
	CHECK(mprotect(address + B_PAGE_SIZE, kReadOnlySize, PROT_READ) == 0);

	const area_id ballast = show_commitments();
	const int64 before = free_memory();
	for (int i = 0; i < 8; i++) {
		// read faults put the pages into the cache
		CHECK(all_bytes(address + B_PAGE_SIZE, kReadOnlySize, 0));
		CHECK(madvise(address + B_PAGE_SIZE, kReadOnlySize, MADV_DONTNEED)
			== 0);
	}
	check_commitment_kept("test_dontneed_commitment_unforked", ballast,
		before, 2 * kReadOnlySize);
	CHECK(all_bytes(address, B_PAGE_SIZE, 0xab));

	munmap(address, kSize);
}


/*!	fork() gives the parent's new top cache the old commitment, which also
	counts the read-only pages its source holds now. DONTNEED replacing them,
	untouched since fork(), must not commit them once more: that grew the
	commitment past the cache's size with every fork() and DONTNEED.
*/
static void
test_dontneed_fork_commitment()
{
	const size_t kReadOnlySize = 4096 * B_PAGE_SIZE;
	const size_t kSize = kReadOnlySize + B_PAGE_SIZE;
	uint8* address = (uint8*)map_anonymous(kSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	memset(address, 0xab, kSize);
	CHECK(mprotect(address, kReadOnlySize, PROT_READ) == 0);

	int toChildren[2];
	CHECK(pipe(toChildren) == 0);
	const int kForks = 4;
	pid_t children[kForks];
	for (int i = 0; i < kForks; i++) {
		children[i] = fork();
		if (children[i] == 0) {
			close(toChildren[1]);
			char c;
			read(toChildren[0], &c, 1);
			_exit(0);
		}

		// after fork(), which would copy the ballast
		const area_id ballast = show_commitments();
		const int64 before = free_memory();
		CHECK(madvise(address, kReadOnlySize, MADV_DONTNEED) == 0);
		check_commitment_kept("test_dontneed_fork_commitment", ballast,
			before, kReadOnlySize / 2);
	}
	CHECK(all_bytes(address, kReadOnlySize, 0));
	CHECK(all_bytes(address + kReadOnlySize, B_PAGE_SIZE, 0xab));

	// the children exit when the pipe is closed
	close(toChildren[1]);
	for (int i = 0; i < kForks; i++)
		CHECK(waitpid(children[i], NULL, 0) == children[i]);
	close(toChildren[0]);
	munmap(address, kSize);
}


/*!	Locked memory can't be discarded: DONTNEED fails, FREE keeps it. */
static void
test_dontneed_locked()
{
	const size_t kSize = 4 * B_PAGE_SIZE;
	void* address;
	area_id area = create_area("madvise locked", &address, B_ANY_ADDRESS,
		kSize, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
	CHECK(area >= 0);
	if (area < 0)
		return;
	memset(address, 0xab, kSize);

	CHECK(madvise(address, kSize, MADV_DONTNEED) == -1 && errno == EINVAL);
	CHECK(madvise(address, kSize, MADV_FREE) == 0);
	CHECK(all_bytes(address, kSize, 0xab));

	delete_area(area);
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
	int fd = create_file(kSize / B_PAGE_SIZE, 0);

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


static volatile bool sSignalHandled;


static void
signal_handler(int)
{
	sSignalHandled = true;
}


/*!	The team's user area and the commpage are kernel areas: FREE must leave
	them alone. The kernel reads the user area when it handles a signal,
	which panicked once its page was freed.
*/
static void
test_free_kernel_areas()
{
	const char* const kNames[] = { "user area", "commpage" };
	for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
		area_info info;
		ssize_t cookie = 0;
		bool found = false;
		while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
			if (strcmp(info.name, kNames[i]) == 0) {
				found = true;
				break;
			}
		}
		if (!found) {
			printf("test_free_kernel_areas: no %s\n", kNames[i]);
			continue;
		}

		madvise(info.address, B_PAGE_SIZE, MADV_FREE);
		CHECK(ram_size(info.address) == info.ram_size);
	}

	sSignalHandled = false;
	signal(SIGUSR1, signal_handler);
	CHECK(kill(getpid(), SIGUSR1) == 0);
	CHECK(sSignalHandled);
	signal(SIGUSR1, SIG_DFL);
}


/*!	Locked areas keep their pages. */
static void
test_free_locked()
{
	const size_t kSize = 4 * B_PAGE_SIZE;
	void* address;
	area_id area = create_area("madvise locked", &address, B_ANY_ADDRESS,
		kSize, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
	CHECK(area >= 0);
	if (area < 0)
		return;
	memset(address, 0xab, kSize);

	CHECK(madvise(address, kSize, MADV_FREE) == 0);
	CHECK(ram_size(address) == kSize);
	CHECK(all_bytes(address, kSize, 0xab));

	delete_area(area);
}


/*!	Without a source, memory that doesn't overcommit commits all readable
	offsets: FREE on read-only pages must not take their commitment back, as
	a read puts the pages there again. A kernel with assertions panics once
	the commitment drops below the cache's page count.
*/
static void
test_free_readonly_commitment()
{
	const size_t kReadOnlySize = 1024 * B_PAGE_SIZE;
	const size_t kSize = kReadOnlySize + B_PAGE_SIZE;
	uint8* address = (uint8*)map_anonymous(kSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	memset(address, 0xab, kSize);
	CHECK(mprotect(address, kReadOnlySize, PROT_READ) == 0);

	const area_id ballast = show_commitments();
	const int64 before = free_memory();
	for (int i = 0; i < 8; i++) {
		CHECK(madvise(address, kReadOnlySize, MADV_FREE) == 0);
		// read faults put the pages into the cache again
		CHECK(all_bytes(address, kReadOnlySize, 0));
	}
	// each round used to free the pages' commitment once more
	check_commitment_kept("test_free_readonly_commitment", ballast, before,
		2 * kReadOnlySize);
	CHECK(all_bytes(address + kReadOnlySize, B_PAGE_SIZE, 0xab));

	munmap(address, kSize);
}


static void
test_willneed()
{
	// MADV_WILLNEED is a hint that gives up when memory is short
	if (free_memory() < 256 * 1024 * 1024) {
		printf("test_willneed: skipped, little free memory\n");
		return;
	}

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

	// only a window at the start of a large range is populated
	const size_t kWindow = 256 * B_PAGE_SIZE;
	const size_t kLargeSize = 4096 * B_PAGE_SIZE;
	address = map_anonymous(kLargeSize, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	CHECK(madvise(address, kLargeSize, MADV_WILLNEED) == 0);
	CHECK(ram_size(address) > 0 && ram_size(address) <= kWindow);
	munmap(address, kLargeSize);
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


// #pragma mark - stress test


enum {
	kPrivateAnonymous,
	kSharedAnonymous,
	kPrivateFile,
	kRegionKinds
};

static const size_t kStressPages = 64;
static const int kStressThreads = 4;
static const int16 kUnknown = -1;

struct StressRegion {
	uint8*	base;
	int16	expected[kStressPages];
		// byte every page is filled with, or kUnknown after MADV_FREE
};

struct StressThread {
	int				index;
	uint32			random;
	StressRegion	regions[kRegionKinds];
	uint64			operations;
	uint64			forks;
	pid_t			child;
};

static bigtime_t sStressEnd;
static int32 sStressFailed;


static uint32
next_random(uint32& state)
{
	// xorshift32
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}


/*!	Returns whether the pages [first, first + count) of the region match the
	expected content. Prints the first mismatch.
*/
static bool
verify_pages(StressThread& thread, int kind, size_t first, size_t count)
{
	StressRegion& region = thread.regions[kind];
	for (size_t i = first; i < first + count; i++) {
		if (region.expected[i] == kUnknown)
			continue;
		const uint8* page = region.base + i * B_PAGE_SIZE;
		if (!all_bytes(page, B_PAGE_SIZE, (uint8)region.expected[i])) {
			char message[160];
			int length = snprintf(message, sizeof(message),
				"stress: pid %d thread %d region %d page %zu: expected %#x, "
				"found %#x\n", (int)getpid(), thread.index, kind, i,
				region.expected[i], page[0]);
			write(STDERR_FILENO, message, length);
			return false;
		}
	}
	return true;
}


/*!	One random operation on the thread's own regions, verified right away.
	Returns false on a mismatch.
*/
static bool
stress_operation(StressThread& thread, bool inChild)
{
	uint32 random = next_random(thread.random);
	// The forking parent keeps modifying the shared region; a child must not
	// check it.
	const int kind = inChild ? (random % 2 == 0 ? kPrivateAnonymous
		: kPrivateFile) : random % kRegionKinds;
	StressRegion& region = thread.regions[kind];
	const size_t first = next_random(thread.random) % kStressPages;
	const size_t count = 1 + next_random(thread.random)
		% std::min<size_t>(16, kStressPages - first);
	uint8* start = region.base + first * B_PAGE_SIZE;
	const size_t size = count * B_PAGE_SIZE;

	switch (next_random(thread.random) % 5) {
		case 0:
		case 1:
		{
			const uint8 value = (uint8)next_random(thread.random) | 1;
			memset(start, value, size);
			for (size_t i = first; i < first + count; i++)
				region.expected[i] = value;
			break;
		}
		case 2:
			if (madvise(start, size, MADV_DONTNEED) != 0)
				return false;
			for (size_t i = first; i < first + count; i++) {
				if (kind == kPrivateAnonymous)
					region.expected[i] = 0;
				else if (kind == kPrivateFile)
					region.expected[i] = file_byte(thread.index, i);
			}
			break;
		case 3:
			if (madvise(start, size, MADV_FREE) != 0)
				return false;
			// zeroes or old data until written to again
			for (size_t i = first; kind != kSharedAnonymous
					&& i < first + count; i++) {
				region.expected[i] = kUnknown;
			}
			break;
		case 4:
			if (madvise(start, size, MADV_WILLNEED) != 0)
				return false;
			break;
	}

	thread.operations++;
	return verify_pages(thread, kind, first, count);
}


/*!	Child side of a fork: checks its copy of the private regions, works on
	them for a while, and exits.
*/
static void
stress_child(StressThread& thread)
{
	bool ok = verify_pages(thread, kPrivateAnonymous, 0, kStressPages)
		&& verify_pages(thread, kPrivateFile, 0, kStressPages);
	for (int i = 0; ok && i < 200; i++)
		ok = stress_operation(thread, true);
	ok = ok && verify_pages(thread, kPrivateAnonymous, 0, kStressPages)
		&& verify_pages(thread, kPrivateFile, 0, kStressPages);
	_exit(ok ? 0 : 1);
}


static bool
reap_child(StressThread& thread)
{
	if (thread.child <= 0)
		return true;

	int status;
	pid_t result = waitpid(thread.child, &status, 0);
	thread.child = -1;
	if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "stress: thread %d: child failed\n", thread.index);
		return false;
	}
	return true;
}


static void*
stress_thread(void* data)
{
	StressThread& thread = *(StressThread*)data;
	bool ok = true;
	while (ok && sStressFailed == 0 && system_time() < sStressEnd) {
		ok = stress_operation(thread, false);
		if (ok && thread.operations % 1000 == 0) {
			// The child stays alive while this thread goes on, so that the
			// regions are shared copy-on-write meanwhile.
			ok = reap_child(thread);
			thread.child = fork();
			if (thread.child == 0)
				stress_child(thread);
			if (thread.child < 0)
				ok = false;
			thread.forks++;
		}
	}
	ok = reap_child(thread) && ok;
	for (int kind = 0; ok && kind < kRegionKinds; kind++)
		ok = verify_pages(thread, kind, 0, kStressPages);
	if (!ok)
		atomic_add(&sStressFailed, 1);
	return NULL;
}


/*!	Each thread works on its own private anonymous, shared anonymous and
	private file mapping with random writes, MADV_DONTNEED, MADV_FREE and
	MADV_WILLNEED, and checks the content after each step. It regularly forks a
	child that checks and works on its copy while the parent goes on.
*/
static void
stress(int seconds)
{
	StressThread threads[kStressThreads];
	pthread_t pthreads[kStressThreads];
	const size_t size = kStressPages * B_PAGE_SIZE;

	for (int t = 0; t < kStressThreads; t++) {
		StressThread& thread = threads[t];
		memset(&thread, 0, sizeof(thread));
		thread.index = t;
		thread.random = 0x9e3779b9 + t;
		thread.child = -1;

		thread.regions[kPrivateAnonymous].base = (uint8*)map_anonymous(size,
			PROT_READ | PROT_WRITE, MAP_PRIVATE);
		thread.regions[kSharedAnonymous].base = (uint8*)map_anonymous(size,
			PROT_READ | PROT_WRITE, MAP_SHARED);
		int fd = create_file(kStressPages, t);
		thread.regions[kPrivateFile].base = (uint8*)mmap(NULL, size,
			PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		CHECK(thread.regions[kPrivateFile].base != MAP_FAILED);
		close(fd);

		for (size_t i = 0; i < kStressPages; i++) {
			thread.regions[kPrivateAnonymous].expected[i] = 0;
			thread.regions[kSharedAnonymous].expected[i] = 0;
			thread.regions[kPrivateFile].expected[i] = file_byte(t, i);
		}
	}
	if (sFailures != 0)
		return;

	sStressEnd = system_time() + seconds * 1000000LL;
	for (int t = 0; t < kStressThreads; t++)
		pthread_create(&pthreads[t], NULL, stress_thread, &threads[t]);

	uint64 operations = 0, forks = 0;
	for (int t = 0; t < kStressThreads; t++) {
		pthread_join(pthreads[t], NULL);
		operations += threads[t].operations;
		forks += threads[t].forks;
		for (int kind = 0; kind < kRegionKinds; kind++)
			munmap(threads[t].regions[kind].base, size);
	}

	printf("stress: %d s, %d threads, %" B_PRIu64 " operations, %" B_PRIu64
		" forks\n", seconds, kStressThreads, operations, forks);
	CHECK(sStressFailed == 0);
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "--bench") == 0) {
		benchmark_willneed();
		return 0;
	}

	if (argc == 3 && strcmp(argv[1], "--stress") == 0)
		stress(atoi(argv[2]));
	else if (argc == 1) {
		test_dontneed_private_anonymous();
		test_dontneed_after_fork();
		test_dontneed_private_file_after_fork();
		test_dontneed_readonly_after_fork();
		test_dontneed_concurrent_writes();
		test_dontneed_commitment();
		test_dontneed_commitment_unforked();
		test_dontneed_fork_commitment();
		test_dontneed_locked();
		test_dontneed_shared();
		test_free();
		test_free_kernel_areas();
		test_free_locked();
		test_free_readonly_commitment();
		test_willneed();
		test_invalid();
	} else {
		fprintf(stderr, "usage: %s [--bench | --stress <seconds>]\n",
			argv[0]);
		return 2;
	}

	if (sFailures != 0) {
		printf("madvise_test: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("madvise_test: all tests passed\n");
	return 0;
}
