/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	exec() with arguments the kernel refuses.

	exec() hands the kernel a flat buffer (two NULL terminated pointer
	arrays followed by the strings), its size and the two counts. The
	kernel copies and checks that buffer and refuses it in several places:
	before it allocates anything (a negative count, a size beyond the limit,
	counts that need more pointers than the buffer holds), when the buffer
	cannot be read, and after the copy (an array that is not terminated, a
	string that begins outside the strings or does not end in the buffer).

	The caller of that check freed its pointer to the copy in every case,
	although the pointer is only set when the check succeeds: it freed
	whatever its stack held. What that is depends on what the thread did in
	the kernel before, so every refused exec() here is run after nothing in
	particular, after a load_image() the kernel refuses after it has copied
	the buffer, and after a load_image() that succeeds.

	Every exec() must return the expected error, the test must still be
	running afterwards, and a program must still start. On a kernel with
	the defect this may pass, or stop the system in the kernel debugger.
	The first argument is the number of rounds (default 100).
	Prints PASS or FAIL, exits 0 on PASS.
*/


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <OS.h>
#include <image.h>

#include <syscalls.h>
#include <user_runtime.h>


static const char* const kProgram = "/bin/true";
static const int kRefusalCount = 11;
static const int kBeforeCount = 3;

static int sChecks = 0;
static int sFailures = 0;

static char* sBuffer[64];
static void* sUnreadable;


static void
check(const char* what, const char* after, status_t result, status_t expected)
{
	sChecks++;
	if (result == expected)
		return;

	// each kind of failure is reported a few times only
	if (++sFailures <= 20) {
		printf("FAIL: exec, %s, after %s: got %" B_PRId32 " (%s), expected %"
			B_PRId32 " (%s)\n", what, after, result, strerror(result),
			expected, strerror(expected));
	}
}


/*!	A buffer for one argument, the program's path, and no environment, laid
	out as the kernel expects it. Returns its size.
*/
static size_t
init_flat_args()
{
	memset(sBuffer, 0, sizeof(sBuffer));
	char* strings = (char*)(sBuffer + 3);
	strcpy(strings, kProgram);
	sBuffer[0] = strings;
	sBuffer[1] = NULL;
	sBuffer[2] = NULL;
	return (strings + strlen(strings) + 1) - (char*)sBuffer;
}


/*!	One exec() the kernel has to refuse. */
static void
refused_exec(int index, const char* after)
{
	size_t size = init_flat_args();
	char* strings = (char*)(sBuffer + 3);
	const char* const* buffer = (const char* const*)sBuffer;
	int32 argCount = 1;
	int32 envCount = 0;
	status_t expected = B_BAD_VALUE;
	const char* what;

	switch (index) {
		// refused before anything is allocated
		case 0:
			what = "negative argument count";
			argCount = -1;
			break;
		case 1:
			what = "negative environment count";
			envCount = -1;
			break;
		case 2:
			what = "size beyond the limit";
			size = MAX_PROCESS_ARGS_SIZE + 1;
			expected = B_TOO_MANY_ARGS;
			break;
		case 3:
			what = "more pointers than the buffer holds";
			argCount = 8;
			envCount = 8;
			break;
		case 4:
			what = "size 0";
			size = 0;
			break;

		// refused when the buffer is copied
		case 5:
			what = "buffer that cannot be read";
			buffer = (const char* const*)sUnreadable;
			size = B_PAGE_SIZE;
			expected = B_BAD_ADDRESS;
			break;

		// refused after the copy
		case 6:
			what = "argument array not terminated";
			sBuffer[1] = strings;
			break;
		case 7:
			what = "environment array not terminated";
			sBuffer[2] = strings;
			break;
		case 8:
			what = "string in front of the strings";
			sBuffer[0] = (char*)sBuffer;
			break;
		case 9:
			what = "string behind the buffer";
			sBuffer[0] = (char*)sBuffer + size;
			break;
		case 10:
			what = "string that does not end in the buffer";
			size--;
			break;

		default:
			return;
	}

	check(what, after, _kern_exec(kProgram, buffer, size, argCount, envCount,
		022), expected);
}


/*!	Starts the program and waits for it. */
static void
run_program(const char* when)
{
	const char* args[] = { kProgram, NULL };

	sChecks++;
	thread_id thread = load_image(1, args, (const char**)environ);
	if (thread < 0) {
		if (++sFailures <= 20) {
			printf("FAIL: load_image(%s), %s: %s\n", kProgram, when,
				strerror(thread));
		}
		return;
	}

	status_t result = -1;
	resume_thread(thread);
	wait_for_thread(thread, &result);
	if (result != 0) {
		if (++sFailures <= 20) {
			printf("FAIL: %s returned %" B_PRId32 ", %s\n", kProgram, result,
				when);
		}
	}
}


/*!	What the thread does in the kernel before the exec(). Returns the
	description.
*/
static const char*
before_exec(int index)
{
	switch (index) {
		case 0:
			return "nothing";

		case 1:
		{
			// the kernel copies this buffer, refuses it and frees the copy
			size_t size = init_flat_args();
			sBuffer[1] = (char*)(sBuffer + 3);
			sChecks++;
			status_t result = _kern_load_image(sBuffer, size, 1, 0,
				B_NORMAL_PRIORITY, 0, -1, 0);
			if (result != B_BAD_VALUE) {
				if (result >= 0)
					kill_thread(result);
				if (++sFailures <= 20) {
					printf("FAIL: load_image, argument array not terminated: "
						"got %" B_PRId32 " (%s)\n", result, strerror(result));
				}
			}
			return "a refused load_image()";
		}

		case 2:
			run_program("before an exec()");
			return "a load_image()";

		default:
			return "?";
	}
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 100;
	if (rounds < 1)
		rounds = 1;

	// a page of userland that the kernel cannot read
	sUnreadable = mmap(NULL, B_PAGE_SIZE, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sUnreadable == MAP_FAILED) {
		printf("FAIL: mmap(): %s\n", strerror(errno));
		return 1;
	}

	for (int round = 0; round < rounds; round++) {
		for (int before = 0; before < kBeforeCount; before++) {
			for (int index = 0; index < kRefusalCount; index++)
				refused_exec(index, before_exec(before));
		}
	}

	// what is correct still works
	run_program("at the end");

	printf("%d rounds, %d checks, %d failed\n", rounds, sChecks, sFailures);
	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}
