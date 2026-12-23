/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that set_area_protection() between two writable protections
	(e.g. RW -> RWX) keeps the pages of lower caches mapped read-only, so that
	writes through the area still copy them (copy-on-write) instead of
	modifying the lower cache:
	- a private file mapping must not write to the file (here opened
	  read-only),
	- after fork(), the parent must not write into the child's memory.
	It also checks that the non-write part of such a change still applies to
	those pages: after RWX -> RW, code in them must no longer run.
*/


#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static const uint32 kRW = B_READ_AREA | B_WRITE_AREA;
static const uint32 kRWX = B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA;

static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("  %s: %s\n", what, ok ? "ok" : "FAILED");
	if (!ok)
		sFailures++;
}


/*!	Maps two pages of a file privately, faults both in by reading (the file
	cache's pages get mapped read-only), copies page 1 into the area's own
	cache by writing it, changes the protection, and writes both pages.
	The file must be unchanged.
*/
static void
test_private_file(uint32 from, uint32 to, const char* name)
{
	printf("private file mapping, %s:\n", name);

	char path[64];
	snprintf(path, sizeof(path), "/tmp/private_protection_cow_%d", getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		check(false, "open()");
		return;
	}
	// A private mapping may be writable even if the file is opened read-only.
	int readOnlyFD = open(path, O_RDONLY);
	unlink(path);
	if (readOnlyFD < 0) {
		check(false, "open(O_RDONLY)");
		close(fd);
		return;
	}

	char page[B_PAGE_SIZE];
	memset(page, 'A', sizeof(page));
	if (write(fd, page, sizeof(page)) != B_PAGE_SIZE
		|| write(fd, page, sizeof(page)) != B_PAGE_SIZE) {
		check(false, "write()");
		close(readOnlyFD);
		close(fd);
		return;
	}

	int prot = PROT_READ | PROT_WRITE
		| ((from & B_EXECUTE_AREA) != 0 ? PROT_EXEC : 0);
	volatile char* map = (volatile char*)mmap(NULL, 2 * B_PAGE_SIZE, prot,
		MAP_PRIVATE, readOnlyFD, 0);
	close(readOnlyFD);
	if (map == MAP_FAILED) {
		check(false, "mmap()");
		close(fd);
		return;
	}

	bool readOk = map[0] == 'A' && map[B_PAGE_SIZE] == 'A';
	map[B_PAGE_SIZE] = 'b';

	status_t status = set_area_protection(area_for((void*)map), to);
	check(status == B_OK, "set_area_protection()");

	map[0] = 'B';
	map[B_PAGE_SIZE] = 'C';
	check(readOk && map[0] == 'B' && map[B_PAGE_SIZE] == 'C',
		"the mapping sees its writes");

	char fileBytes[2] = { 0, 0 };
	bool fileOk = pread(fd, &fileBytes[0], 1, 0) == 1
		&& pread(fd, &fileBytes[1], 1, B_PAGE_SIZE) == 1
		&& fileBytes[0] == 'A' && fileBytes[1] == 'A';
	if (!fileOk) {
		printf("  file contains '%c' '%c', expected 'A' 'A'\n", fileBytes[0],
			fileBytes[1]);
	}
	check(fileOk, "the file is unchanged");

	munmap((void*)map, 2 * B_PAGE_SIZE);
	close(fd);
}


/*!	After fork(), the parent's pages are in the cache it shares with the
	child, mapped read-only. The parent changes its area from RW to RWX and
	writes; the child must still see the old contents.
*/
static void
test_fork()
{
	printf("fork(), parent RW -> RWX:\n");

	volatile char* address;
	area_id area = create_area("private protection cow", (void**)&address,
		B_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK, kRW);
	if (area < 0) {
		check(false, "create_area()");
		return;
	}
	address[0] = 'A';

	int toChild[2];
	int toParent[2];
	if (pipe(toChild) != 0 || pipe(toParent) != 0) {
		check(false, "pipe()");
		delete_area(area);
		return;
	}

	pid_t child = fork();
	if (child < 0) {
		check(false, "fork()");
		delete_area(area);
		return;
	}
	if (child == 0) {
		// wait until the parent has written, then report what we see
		char c;
		read(toChild[0], &c, 1);
		c = address[0];
		write(toParent[1], &c, 1);
		_exit(0);
	}

	status_t status = set_area_protection(area, kRWX);
	check(status == B_OK, "set_area_protection()");
	address[0] = 'B';

	char c = 0;
	write(toChild[1], &c, 1);
	bool readOk = read(toParent[0], &c, 1) == 1;
	if (readOk && c != 'A')
		printf("  child sees '%c', expected 'A'\n", c);
	check(readOk && c == 'A', "the child keeps its contents");
	check(address[0] == 'B', "the parent sees its write");

	int childStatus;
	waitpid(child, &childStatus, 0);
	close(toChild[0]);
	close(toChild[1]);
	close(toParent[0]);
	close(toParent[1]);
	delete_area(area);
}


#if defined(__x86_64__) || defined(__aarch64__)

static sigjmp_buf sJumpBuffer;


static void
fault_handler(int signal)
{
	siglongjmp(sJumpBuffer, 1);
}


/*!	Maps a file page with code privately RWX, runs it (the file cache's page
	gets mapped read-only and executable), changes the area to RW, and runs
	it again: that must fault.
*/
static void
test_execute_removed()
{
	printf("private file mapping, RWX -> RW, execute:\n");

#if defined(__x86_64__)
	// mov $42, %eax; ret
	static const uint8 kCode[] = { 0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3 };
#else
	// mov w0, #42; ret
	static const uint32 kCode[] = { 0x52800540, 0xd65f03c0 };
#endif

	char path[64];
	snprintf(path, sizeof(path), "/tmp/private_protection_cow_x_%d",
		getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		check(false, "open()");
		return;
	}
	unlink(path);

	char page[B_PAGE_SIZE];
	memset(page, 0, sizeof(page));
	memcpy(page, kCode, sizeof(kCode));
	if (write(fd, page, sizeof(page)) != B_PAGE_SIZE) {
		check(false, "write()");
		close(fd);
		return;
	}

	void* map = mmap(NULL, B_PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
		MAP_PRIVATE, fd, 0);
	if (map == MAP_FAILED) {
		check(false, "mmap()");
		close(fd);
		return;
	}

	typedef int (*function)();
	function code = (function)map;
	check(code() == 42, "the code runs while executable");

	status_t status = set_area_protection(area_for(map), kRW);
	check(status == B_OK, "set_area_protection()");

	struct sigaction action = {};
	struct sigaction oldSegv;
	struct sigaction oldBus;
	action.sa_handler = fault_handler;
	sigaction(SIGSEGV, &action, &oldSegv);
	sigaction(SIGBUS, &action, &oldBus);

	volatile bool faulted = false;
	if (sigsetjmp(sJumpBuffer, 1) == 0)
		code();
	else
		faulted = true;

	sigaction(SIGSEGV, &oldSegv, NULL);
	sigaction(SIGBUS, &oldBus, NULL);
	check(faulted, "the code faults after RWX -> RW");

	munmap(map, B_PAGE_SIZE);
	close(fd);
}

#endif


int
main()
{
	test_private_file(kRW, kRWX, "RW -> RWX");
	test_private_file(kRWX, kRW, "RWX -> RW");
	test_fork();
#if defined(__x86_64__) || defined(__aarch64__)
	test_execute_removed();
#else
	printf("private file mapping, RWX -> RW, execute: skipped (no code for "
		"this architecture)\n");
#endif

	if (sFailures != 0) {
		printf("%d check(s) FAILED\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
