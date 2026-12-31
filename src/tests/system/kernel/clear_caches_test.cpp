/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	clear_caches() with ranges that aren't (all) mapped user memory must
	return, not crash the caller or panic the kernel (arm64 cleans the range
	line by line in the kernel), and must still make new code runnable.

	Each case runs in its own child, so a crash fails only that case; a kernel
	panic stops the whole run. Cache maintenance at EL0 on a read-only page
	that isn't mapped yet must not fault either.

	clear_caches_test [case]
*/


#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>
#include <image.h>


static const size_t kPages = 16;
static char sBuffer[B_PAGE_SIZE];
static sigjmp_buf sFaultJump;
static volatile bool sExpectFault;


static void
fault_handler(int signal)
{
	if (sExpectFault)
		siglongjmp(sFaultJump, 1);
	_exit(100 + signal);
}


static void
call(void* address, size_t length)
{
	clear_caches(address, length, B_FLUSH_DCACHE | B_INVALIDATE_ICACHE);
}


//! Returns the start of a hole of \a pages pages in the address space.
static uint8_t*
hole(size_t pages)
{
	void* address = NULL;
	area_id area = create_area("clear_caches hole", &address, B_ANY_ADDRESS,
		pages * B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA);
	if (area < 0 || delete_area(area) != B_OK)
		_exit(2);
	return (uint8_t*)address;
}


static uint8_t*
read_only_area()
{
	void* address = NULL;
	if (create_area("clear_caches ro", &address, B_ANY_ADDRESS,
			kPages * B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA) < 0)
		_exit(2);
	return (uint8_t*)address;
}


//! Read-only and zero filled, as created.
static bool
check_read_only(uint8_t* address)
{
	for (size_t i = 0; i < kPages * B_PAGE_SIZE; i++) {
		if (((volatile uint8_t*)address)[i] != 0)
			return false;
	}
	sExpectFault = true;
	if (sigsetjmp(sFaultJump, 1) == 0) {
		*(volatile uint8_t*)address = 1;
		return false;
	}
	sExpectFault = false;
	return true;
}


//! Rewrites a function in place and runs it after each clear_caches().
static bool
jit()
{
#if defined(__aarch64__) || defined(__x86_64__) || defined(__i386__)
	void* address = NULL;
	if (create_area("clear_caches jit", &address, B_ANY_ADDRESS, B_PAGE_SIZE,
			B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA) < 0)
		return false;
	for (uint32_t value = 1; value <= 1000; value++) {
#if defined(__aarch64__)
		uint32_t* code = (uint32_t*)address;
		code[0] = 0x52800000 | (value << 5);	// movz w0, #value
		code[1] = 0xd65f03c0;					// ret
#else
		uint8_t* code = (uint8_t*)address;
		code[0] = 0xb8;							// mov eax, value
		memcpy(code + 1, &value, 4);
		code[5] = 0xc3;							// ret
#endif
		call(address, 8);
		if (((uint32_t (*)())address)() != value)
			return false;
	}
#else
	printf("(no code for this architecture) ");
	fflush(stdout);
#endif
	return true;
}


static bool
run_case(const char* name)
{
	uint8_t* address;
	if (strcmp(name, "ok") == 0)
		call(sBuffer, sizeof(sBuffer));
	else if (strcmp(name, "null") == 0)
		call(NULL, B_PAGE_SIZE);
	else if (strcmp(name, "zero-length") == 0)
		call((void*)0x1000, 0);
	else if (strcmp(name, "kernel") == 0) {
		// mapped kernel text, mapped RAM, nothing (arm64 addresses; any
		// kernel address on the others)
		call((void*)(uintptr_t)0xffff000000000000ULL, 64);
		call((void*)(uintptr_t)0xffffff0040000000ULL, B_PAGE_SIZE);
		call((void*)(uintptr_t)0xffff007000000000ULL, 64);
		call((void*)(uintptr_t)0xfffffffff0000000ULL, B_PAGE_SIZE);
	} else if (strcmp(name, "non-canonical") == 0)
		call((void*)(uintptr_t)0x0001000000000000ULL, 64);
	else if (strcmp(name, "unmapped") == 0)
		call(hole(kPages), 64);
	else if (strcmp(name, "wrap") == 0) {
		call(sBuffer, (size_t)0 - (uintptr_t)sBuffer + 64);
		call((void*)(uintptr_t)-B_PAGE_SIZE, 2 * B_PAGE_SIZE);
	} else if (strcmp(name, "past-end") == 0) {
		// an area followed by a hole
		address = hole(kPages);
		if (create_area("clear_caches past-end", (void**)&address,
				B_EXACT_ADDRESS, 4 * B_PAGE_SIZE, B_FULL_LOCK,
				B_READ_AREA | B_WRITE_AREA) < 0)
			return false;
		call(address, kPages * B_PAGE_SIZE);
	} else if (strcmp(name, "huge") == 0) {
		// all user addresses, runs past the end of the data segment
		call(sBuffer, (size_t)1 << 30);
	} else if (strcmp(name, "read-only") == 0) {
		address = read_only_area();
		call(address, kPages * B_PAGE_SIZE);
		return check_read_only(address);
	} else if (strcmp(name, "read-only-touched") == 0) {
		address = read_only_area();
		for (size_t i = 0; i < kPages; i++)
			(void)((volatile uint8_t*)address)[i * B_PAGE_SIZE];
		call(address, kPages * B_PAGE_SIZE);
		return check_read_only(address);
	} else if (strcmp(name, "user-read-only") == 0) {
		// maintenance at EL0, no syscall
		address = read_only_area();
		__builtin___clear_cache((char*)address,
			(char*)address + kPages * B_PAGE_SIZE);
		return check_read_only(address);
	} else if (strcmp(name, "jit") == 0)
		return jit();
	else {
		fprintf(stderr, "unknown case %s\n", name);
		_exit(2);
	}
	return true;
}


int
main(int argc, char** argv)
{
	static const char* kCases[] = { "ok", "null", "zero-length", "kernel",
		"non-canonical", "unmapped", "wrap", "past-end", "huge", "read-only",
		"read-only-touched", "user-read-only", "jit" };
	int failures = 0;
	for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
		if (argc > 1 && strcmp(argv[1], kCases[i]) != 0)
			continue;
		printf("%s: ", kCases[i]);
		fflush(stdout);
		sync();
			// what's printed must survive a panic

		pid_t child = fork();
		if (child == 0) {
			signal(SIGSEGV, fault_handler);
			signal(SIGBUS, fault_handler);
			signal(SIGILL, fault_handler);
			_exit(run_case(kCases[i]) ? 0 : 1);
		}
		int status;
		if (child < 0 || waitpid(child, &status, 0) != child) {
			printf("FAILED (fork/wait)\n");
			failures++;
		} else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			printf("FAILED (status %#x)\n", status);
			failures++;
		} else
			printf("ok\n");
	}
	printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
}
