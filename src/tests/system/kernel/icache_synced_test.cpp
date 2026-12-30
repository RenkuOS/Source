/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that code in a file runs as last written, whichever way its page in
	the file cache was changed.

	The arm64 kernel skips the instruction cache maintenance when it maps a
	file cache page that it already made coherent and that hasn't changed since
	(VMSAv8TranslationMap::Map()). Each round runs a file's code page, so that
	the instruction cache holds it, changes the page in one of the ways the
	kernel has to notice, and runs it again from a new mapping at the same
	address on the same CPU. A missed change shows up as the old value.

	icache_synced_test [rounds] [directory]
*/


#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>
#include <image.h>


#if defined(__aarch64__) || defined(__i386__) || defined(__x86_64__)


static const int kPageSize = B_PAGE_SIZE;
static const int kFunctionSize = 8;
static const int kFunctionsPerPage = kPageSize / kFunctionSize;
static const int kLineFunctions = 64 / kFunctionSize;
	// one call per (64 byte) cache line
static const int kFilePages = 64;
static const int kRoundsPerFile = 8;
	// Many cached pages and few faults keep _vm_map_file() from pre-mapping
	// the code page read-only, so that it gets mapped executable by Map().
static const uint32_t kMarker = 0x5ab3;

enum {
	WRITE, TRUNCATE, SHARED_MAPPING, FORMER_SHARED_MAPPING, MPROTECT_SHARED,
	PAGE_REUSE
};
static const char* const kCaseNames[] = {
	"write()", "ftruncate()", "shared mapping", "former shared mapping",
	"mprotect() of a shared mapping", "page of a deleted file"
};

extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);

static sigjmp_buf sJump;
static volatile int sSignal;
static int sReported;
	// failures printed in the current case


static void
on_signal(int signal)
{
	sSignal = signal;
	siglongjmp(sJump, 1);
}


static void
fail(const char* what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	exit(1);
}


static uint32_t
value_for(int round, int function)
{
	return (uint32_t)((round * 131 + function * 7 + 1) & 0xffff);
}


// ARM64: movz w0, #value; ret - x86: mov eax, value; ret; padding
static void
write_function(uint8_t* code, uint32_t value)
{
#if defined(__aarch64__)
	uint32_t instructions[2] = { 0x52800000 | (value << 5), 0xd65f03c0 };
	memcpy(code, instructions, sizeof(instructions));
#else
	code[0] = 0xb8;
	memcpy(code + 1, &value, 4);
	code[5] = 0xc3;
	code[6] = code[7] = 0xcc;
#endif
}


static void
fill_code(uint8_t* page, int round)
{
	for (int f = 0; f < kFunctionsPerPage; f++)
		write_function(page + f * kFunctionSize, value_for(round, f));
}


static void
write_code(int fd, int round)
{
	uint8_t page[kPageSize];
	fill_code(page, round);
	if (pwrite(fd, page, kPageSize, 0) != kPageSize)
		fail("pwrite()");
}


/*!	Creates the file with the code of \a round in the first of \a pages
	cached pages.
*/
static int
create_code_file(const char* path, int round, int pages)
{
	unlink(path);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		fail(path);
	uint8_t page[kPageSize];
	memset(page, 0, sizeof(page));
	for (int p = 1; p < pages; p++) {
		if (pwrite(fd, page, kPageSize, (off_t)p * kPageSize) != kPageSize)
			fail("pwrite()");
	}
	write_code(fd, round);
	return fd;
}


static uint8_t*
map_code(int fd, uint8_t* address, int protection, int flags)
{
	void* code = mmap(address, kPageSize, protection,
		flags | (address != NULL ? MAP_FIXED : 0), fd, 0);
	if (code == MAP_FAILED)
		fail("mmap()");
	return (uint8_t*)code;
}


/*!	Calls the first function of each cache line in [first, end) and counts
	those that don't return the value of \a round, or don't trap with
	\a expectTrap.
*/
static int
run_code(const uint8_t* code, int round, const char* what, int first = 0,
	int end = kFunctionsPerPage, bool expectTrap = false)
{
	volatile int failures = 0;
	for (volatile int f = first; f < end; f += kLineFunctions) {
		uint32_t (*function)() = (uint32_t (*)())(code + f * kFunctionSize);
		if (sigsetjmp(sJump, 1) != 0) {
			if (!expectTrap) {
				failures++;
				if (sReported++ < 10)
					printf("%s, round %d: signal %d\n", what, round, sSignal);
			}
			continue;
		}
		uint32_t value = function();
		if (!expectTrap && value == value_for(round, f))
			continue;
		failures++;
		if (sReported++ < 10) {
			printf("%s, round %d, function %d: %#" B_PRIx32 ", expected %s%#"
				B_PRIx32 "\n", what, round, (int)f, value,
				expectTrap ? "a trap, not " : "", value_for(round, f));
		}
	}
	return failures;
}


/*!	Maps the code executable at \a address (or anywhere, then sets
	\a address), runs it and unmaps it. With \a loaderStyle, maps it readable
	and makes it executable with mprotect() like the runtime loader does.
*/
static int
map_and_run(int fd, uint8_t*& address, int round, const char* what,
	bool loaderStyle = false)
{
	uint8_t* code = map_code(fd, address,
		loaderStyle ? PROT_READ | PROT_WRITE : PROT_READ | PROT_EXEC,
		MAP_PRIVATE);
	if (loaderStyle) {
		for (int i = 0; i < kPageSize; i += 64)
			(void)*(volatile uint8_t*)(code + i);
		if (mprotect(code, kPageSize, PROT_READ | PROT_EXEC) != 0)
			fail("mprotect()");
	}
	address = code;
	int failures = run_code(code, round, what);
	munmap(code, kPageSize);
	return failures;
}


/*!	Runs the code of \a round, then unmaps \a shared, which is read-only by
	now. Unmapping writes the page back, which can affect the caches, so it
	must not come between changing the code and running it.
*/
static int
run_and_unmap(int fd, uint8_t*& shared, uint8_t*& address, int round,
	const char* name)
{
	int failures = map_and_run(fd, address, round, name);
	munmap(shared, kPageSize);
	shared = NULL;
	return failures;
}


/*!	Each round runs the code of the round, then changes it to that of the
	next round in the way \a kind says.
*/
static int
test_change(int kind, const char* path, int rounds)
{
	const char* name = kCaseNames[kind];
	int filePages = kind == PAGE_REUSE || kind == TRUNCATE ? 1 : kFilePages;
	int failures = 0;
	int fd = -1;
	uint8_t* address = NULL;
	uint8_t* shared = NULL;
	for (int round = 0; round < rounds; round++) {
		if (fd < 0 || round % kRoundsPerFile == 0) {
			if (fd >= 0)
				close(fd);
			if (shared != NULL)
				munmap(shared, kPageSize);
			fd = create_code_file(path, round, filePages);
			if (kind == SHARED_MAPPING) {
				// stays mapped writable while the code is mapped executable
				shared = map_code(fd, NULL, PROT_READ | PROT_WRITE,
					MAP_SHARED);
			}
		}
		failures += map_and_run(fd, address, round, name,
			kind == WRITE && round % 2 != 0);

		switch (kind) {
			case WRITE:
				write_code(fd, round + 1);
				break;
			case TRUNCATE:
#if defined(__aarch64__)
			{
				// clears the second half to "udf #0", which must trap
				if (ftruncate(fd, kPageSize / 2) != 0)
					fail("ftruncate()");
				uint8_t* code = map_code(fd, address, PROT_READ | PROT_EXEC,
					MAP_PRIVATE);
				failures += run_code(code, round, name, 0,
					kFunctionsPerPage / 2);
				failures += run_code(code, round, name,
					kFunctionsPerPage / 2, kFunctionsPerPage, true);
				munmap(code, kPageSize);
			}
#endif
				write_code(fd, round + 1);
				break;
			case SHARED_MAPPING:
				fill_code(shared, round + 1);
				break;
			case FORMER_SHARED_MAPPING:
				// writable while it's written, read-only when the code runs
				shared = map_code(fd, NULL, PROT_READ | PROT_WRITE, MAP_SHARED);
				fill_code(shared, round + 1);
				if (mprotect(shared, kPageSize, PROT_READ) != 0)
					fail("mprotect()");
				failures += run_and_unmap(fd, shared, address, round + 1, name);
				break;
			case MPROTECT_SHARED:
				// mapped read-only first, then made writable
				shared = map_code(fd, NULL, PROT_READ, MAP_SHARED);
				(void)*(volatile uint8_t*)shared;
				if (mprotect(shared, kPageSize, PROT_READ | PROT_WRITE) != 0)
					fail("mprotect()");
				fill_code(shared, round + 1);
				if (mprotect(shared, kPageSize, PROT_READ) != 0)
					fail("mprotect()");
				failures += run_and_unmap(fd, shared, address, round + 1, name);
				break;
			case PAGE_REUSE:
				// the new file likely gets the freed page of the old one
				close(fd);
				unlink(path);
				fd = create_code_file(path, round + 1, 1);
				break;
		}
	}
	if (shared != NULL)
		munmap(shared, kPageSize);
	close(fd);
	unlink(path);
	return failures;
}


//	#pragma mark - patching a program file


extern "C" uint32_t __attribute__((noinline))
icache_synced_test_marker()
{
	return kMarker;
}


static pid_t
run_copy(const char* path, const char* mode, int stdinFD = -1)
{
	pid_t child = fork();
	if (child == 0) {
		if (stdinFD >= 0)
			dup2(stdinFD, 0);
		execl(path, path, mode, (char*)NULL);
		_exit(126);
	}
	return child;
}


static int
wait_for(pid_t child)
{
	int status;
	if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}


/*!	Copies this program, and while a copy runs, changes the value its marker
	function returns with write(). Copies started afterwards must return the
	new value.
*/
static int
test_program_file(const char* path, int rounds)
{
	const uint8_t* marker = (const uint8_t*)&icache_synced_test_marker;
#if defined(__aarch64__)
	const int valueOffset = 0;
	bool known = *(const uint32_t*)marker == (0x52800000 | (kMarker << 5));
#else
	const int valueOffset = 1;
	bool known = marker[0] == 0xb8 && *(const uint32_t*)(marker + 1) == kMarker;
#endif
	image_info info;
	int32 cookie = 0;
	bool found = false;
	while (!found
		&& get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		found = info.type == B_APP_IMAGE;
	}
	int source = found ? open(info.name, O_RDONLY) : -1;
	struct stat st;
	uint8_t* file = NULL;
	if (known && source >= 0 && fstat(source, &st) == 0) {
		file = (uint8_t*)malloc(st.st_size);
		if (file != NULL && read(source, file, st.st_size) != st.st_size) {
			free(file);
			file = NULL;
		}
	}
	close(source);

	// the marker function's bytes must be in the file exactly once
	off_t offset = -1;
	for (off_t i = 0; file != NULL && i + kFunctionSize <= st.st_size; i += 4) {
		if (memcmp(file + i, marker, kFunctionSize) == 0)
			offset = offset < 0 ? i : -2;
	}
	if (offset < 0) {
		printf("program file: skipped, can't find the marker function\n");
		free(file);
		return 0;
	}

	unlink(path);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0755);
	if (fd < 0 || write(fd, file, st.st_size) != st.st_size)
		fail(path);
	free(file);

	int failures = 0;
	for (int round = 0; round < rounds && failures < 3; round++) {
		int pipes[2];
		if (pipe(pipes) != 0)
			fail("pipe()");
		fcntl(pipes[1], F_SETFD, FD_CLOEXEC);
		pid_t user = run_copy(path, "--wait", pipes[0]);
		close(pipes[0]);

		uint32_t value = (kMarker & ~0x7fu) | (uint32_t)(round & 0x7f);
		uint8_t code[kFunctionSize];
		write_function(code, value);
		if (pwrite(fd, code + valueOffset, 4, offset + valueOffset) != 4)
			fail("pwrite()");

		int status = wait_for(run_copy(path, "--marker"));
		if (status != (int)(value & 0x7f)) {
			printf("program file, round %d: %d, expected %d\n", round, status,
				(int)(value & 0x7f));
			failures++;
		}
		close(pipes[1]);
		wait_for(user);
	}
	close(fd);
	unlink(path);
	return failures;
}


//	#pragma mark -


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "--marker") == 0) {
		// through a pointer, so that the compiler can't know the value
		uint32_t (* volatile marker)() = icache_synced_test_marker;
		return marker() & 0x7f;
	}
	if (argc > 1 && strcmp(argv[1], "--wait") == 0) {
		char buffer;
		while (read(0, &buffer, 1) > 0)
			;
		return 0;
	}

	setvbuf(stdout, NULL, _IOLBF, 0);
	int rounds = argc > 1 ? atoi(argv[1]) : 200;
	const char* directory = argc > 2 ? argv[2] : "/tmp";

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = on_signal;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGBUS, &action, NULL);

	// stale instructions are in the cache of the CPU that ran the code before
	uint32 mask[64];
		// more than any CPUSet: the kernel takes its size from the front
	memset(mask, 0, sizeof(mask));
	mask[0] = 1;
	if (_kern_set_thread_affinity(find_thread(NULL), mask, sizeof(mask))
			!= B_OK) {
		fprintf(stderr, "could not pin the thread to CPU 0\n");
	}

	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/icache_synced_test-%d", directory,
		(int)getpid());

	int failures = 0;
	for (int kind = WRITE; kind <= PAGE_REUSE; kind++) {
		sReported = 0;
		int caseFailures = test_change(kind, path, rounds);
		printf("%s: %d rounds, %d failures\n", kCaseNames[kind], rounds,
			caseFailures);
		failures += caseFailures;
	}
	int caseFailures = test_program_file(path, rounds);
	printf("program file: %d rounds, %d failures\n", rounds, caseFailures);
	failures += caseFailures;
	return failures > 0 ? 1 : 0;
}


#else


int
main()
{
	printf("icache_synced_test: no code to write for this architecture\n");
	return 0;
}


#endif
