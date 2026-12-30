/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	fpu_state_test [seconds] [threads]: the kernel must keep each thread's
	vector and FP registers intact (arm64: v0-v31, FPSR, FPCR; x86_64:
	xmm0-xmm15, MXCSR, the x87 control word).

	Each worker loads a pattern unique to the thread and step into every
	register, takes one step that does not touch them, and checks them:
	- a loop, then a write to each of several fresh pages, both using
	  general purpose registers only (timer interrupts, preemption, page
	  faults): every register must be unchanged;
	- a syscall, called through its libroot stub directly: get_thread_info,
	  file read, pipe write and read (the kernel's memcpy), snooze (a
	  context switch), a signal to itself (handled on the way out), fork
	  (the child checks too) and spawn_thread. A syscall is a function call:
	  a register the ABI lets a callee change must hold the pattern or 0,
	  the others (arm64: the low halves of v8-v15) and the control
	  registers must be unchanged;
	- the thread spawn_thread created stores its registers first thing:
	  they must be in the initial state.
	Meanwhile the main thread sends the workers SIGUSR1. The handler loads
	other values into every register, with the rounding mode alternating
	between 0 and non-zero, so only the kernel's signal frame can bring them
	back.

	On x86_64 the syscall steps, fork() and a signal handled on the way out
	of a syscall keep MXCSR and the x87 control word: both are callee-saved.
	A program started by exec() starts with the defaults (0x37f and 0x1f80),
	even when the program that called exec() had changed them: the child of
	fork() sets non-default values and exec()s this program with
	--exec-check, which checks them.
*/


#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <signal_defs.h>
#include <syscalls.h>
#include <thread_defs.h>


extern "C" {
	// Loads *in into every vector/FP register, calls function with the four
	// arguments, stores the registers to *out and returns the result. The
	// caller gets its callee-saved FP state back.
	intptr_t fp_call(const struct fp_state* in, struct fp_state* out,
		const void* function, const uintptr_t* arguments);
	// Loads *in, the registers a function must preserve included.
	void fp_load(const struct fp_state* in);
	// Thread entry: stores the registers to *out and exits the thread.
	int32 new_thread_entry(void* out, void*);
	// Counts spins down to 0, then writes to each of count pages.
	void spin_and_touch(uintptr_t spins, void* pages, uintptr_t count);
}


#if defined(__aarch64__)

// v0-v31, low half first
struct fp_state {
	uint64	v[64];
	uint64	fpsr;
	uint64	fpcr;
};

static const int kVectorWords = 64;

#define FP_REGISTERS(op, base) \
	"	" op " {v0.2d-v3.2d}, [" base "], #64\n" \
	"	" op " {v4.2d-v7.2d}, [" base "], #64\n" \
	"	" op " {v8.2d-v11.2d}, [" base "], #64\n" \
	"	" op " {v12.2d-v15.2d}, [" base "], #64\n" \
	"	" op " {v16.2d-v19.2d}, [" base "], #64\n" \
	"	" op " {v20.2d-v23.2d}, [" base "], #64\n" \
	"	" op " {v24.2d-v27.2d}, [" base "], #64\n" \
	"	" op " {v28.2d-v31.2d}, [" base "], #64\n"
#define FP_LOAD(base) FP_REGISTERS("ld1", base) \
	"	ldp x9, x10, [" base "]\n" \
	"	msr fpsr, x9\n" \
	"	msr fpcr, x10\n"
#define FP_STORE(base) FP_REGISTERS("st1", base) \
	"	mrs x9, fpsr\n" \
	"	mrs x10, fpcr\n" \
	"	stp x9, x10, [" base "]\n"

asm(
	".text\n"
	".global fp_call\n"
	"fp_call:\n"
	"	stp x29, x30, [sp, #-96]!\n"
	"	mov x29, sp\n"
	"	stp x19, x20, [sp, #16]\n"
	"	stp d8, d9, [sp, #32]\n"
	"	stp d10, d11, [sp, #48]\n"
	"	stp d12, d13, [sp, #64]\n"
	"	stp d14, d15, [sp, #80]\n"
	"	mov x19, x1\n"
	"	mrs x20, fpcr\n"
	"	mov x16, x2\n"
	"	mov x17, x3\n"
	FP_LOAD("x0")
	"	ldp x0, x1, [x17]\n"
	"	ldp x2, x3, [x17, #16]\n"
	"	blr x16\n"
	FP_STORE("x19")
	"	msr fpcr, x20\n"
	"	ldp d8, d9, [sp, #32]\n"
	"	ldp d10, d11, [sp, #48]\n"
	"	ldp d12, d13, [sp, #64]\n"
	"	ldp d14, d15, [sp, #80]\n"
	"	ldp x19, x20, [sp, #16]\n"
	"	ldp x29, x30, [sp], #96\n"
	"	ret\n"
	".global fp_load\n"
	"fp_load:\n"
	FP_LOAD("x0")
	"	ret\n"
	".global new_thread_entry\n"
	"new_thread_entry:\n"
	FP_STORE("x0")
	"	mov x0, #0\n"
	"	b _kern_exit_thread\n"
	".global spin_and_touch\n"
	"spin_and_touch:\n"
	"1:	subs x0, x0, #1\n"
	"	b.ne 1b\n"
	"2:	strb wzr, [x1]\n"
	"	add x1, x1, #4096\n"
	"	subs x2, x2, #1\n"
	"	b.ne 2b\n"
	"	ret\n"
);


// AAPCS64: a callee preserves the low halves of v8-v15.
static bool
callee_saved(int word)
{
	return word >= 16 && word < 32 && word % 2 == 0;
}


static uint64 status(const fp_state& state) { return state.fpsr; }
static uint64 control(const fp_state& state) { return state.fpcr; }


static void
set_status_control(fp_state& state, uint32 flags, uint32 rounding)
{
	state.fpsr = flags & 0x0800009f;
		// QC and the cumulative exception flags
	state.fpcr = (uint64)rounding << 22;
		// RMode
}

#elif defined(__x86_64__)

struct fp_state {
	uint64	v[32];
	uint32	mxcsr;
	uint16	fcw;
	uint16	pad;
};

static const int kVectorWords = 32;

#define FP_LOAD(base) \
	".irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n" \
	"	movdqu \\n*16(" base "), %xmm\\n\n" \
	".endr\n" \
	"	ldmxcsr 256(" base ")\n" \
	"	fldcw 260(" base ")\n"
#define FP_STORE(base) \
	".irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n" \
	"	movdqu %xmm\\n, \\n*16(" base ")\n" \
	".endr\n" \
	"	stmxcsr 256(" base ")\n" \
	"	fnstcw 260(" base ")\n"

asm(
	".text\n"
	".global fp_call\n"
	"fp_call:\n"
	"	push %rbp\n"
	"	mov %rsp, %rbp\n"
	"	push %rbx\n"
	"	sub $8, %rsp\n"
	"	stmxcsr (%rsp)\n"
	"	fnstcw 4(%rsp)\n"
	"	mov %rsi, %rbx\n"
	"	mov %rdx, %rax\n"
	"	mov %rcx, %r11\n"
	FP_LOAD("%rdi")
	"	mov (%r11), %rdi\n"
	"	mov 8(%r11), %rsi\n"
	"	mov 16(%r11), %rdx\n"
	"	mov 24(%r11), %rcx\n"
	"	call *%rax\n"
	FP_STORE("%rbx")
	"	ldmxcsr (%rsp)\n"
	"	fldcw 4(%rsp)\n"
	"	add $8, %rsp\n"
	"	pop %rbx\n"
	"	pop %rbp\n"
	"	ret\n"
	".global fp_load\n"
	"fp_load:\n"
	FP_LOAD("%rdi")
	"	ret\n"
	".global new_thread_entry\n"
	"new_thread_entry:\n"
	FP_STORE("%rdi")
	"	xor %edi, %edi\n"
	"	jmp _kern_exit_thread@PLT\n"
	".global spin_and_touch\n"
	"spin_and_touch:\n"
	"1:	dec %rdi\n"
	"	jnz 1b\n"
	"2:	movb $0, (%rsi)\n"
	"	add $4096, %rsi\n"
	"	dec %rdx\n"
	"	jnz 2b\n"
	"	ret\n"
);


// The SysV ABI has no callee-saved xmm registers.
static bool callee_saved(int word) { return false; }
static uint64 status(const fp_state& state) { return state.mxcsr & 0x3f; }


static uint64
control(const fp_state& state)
{
	return (state.mxcsr & ~(uint64)0x3f) | (uint64)state.fcw << 32;
}


static void
set_status_control(fp_state& state, uint32 flags, uint32 rounding)
{
	state.mxcsr = 0x1f80 | (flags & 0x3f) | rounding << 13;
		// all exceptions masked
	state.fcw = 0x037f | rounding << 10;
	state.pad = 0;
}

#else
#	error "fpu_state_test has no register back end for this architecture"
#endif


enum {
	STEP_SPIN, STEP_THREAD_INFO, STEP_FILE_READ, STEP_PIPE_WRITE,
	STEP_PIPE_READ, STEP_SNOOZE, STEP_SIGNAL, STEP_FORK, STEP_SPAWN,
	kStepCount
};

static const char* const kStepNames[kStepCount] = {
	"spin and page faults", "get_thread_info", "file read", "pipe write",
	"pipe read", "snooze", "signal to itself", "fork", "spawn_thread"
};

static const int kPages = 8;
static const size_t kBufferSize = 16 * 1024;

static int sFile;
static volatile bool sQuit;
static int32 sFailed;
static int32 sReports;
static int64 sStepCounts[kStepCount];
static int64 sSignals;


static void
fail(const char* format, ...)
{
	atomic_set(&sFailed, 1);
	if (atomic_add(&sReports, 1) >= 20)
		return;

	// no stdio: the fork child must not use its locks
	char buffer[256];
	va_list args;
	va_start(args, format);
	int length = vsnprintf(buffer, sizeof(buffer) - 1, format, args);
	va_end(args);
	if (length > (int)sizeof(buffer) - 2)
		length = sizeof(buffer) - 2;
	buffer[length++] = '\n';
	write(STDERR_FILENO, buffer, length);
}


static void
make_pattern(fp_state& state, int32 thread, uint32 counter)
{
	for (int i = 0; i < kVectorWords; i++)
		state.v[i] = (uint64)(thread + 1) << 56 | (uint64)counter << 8 | i;

	uint32 rounding = 0;
	if (thread % 2 == 1)
		rounding = 1 + counter % 3;
	set_status_control(state, counter * 0x9e3779b9, rounding);
}


static bool
check(const char* step, int32 thread, const fp_state& expected,
	const fp_state& got, bool strict)
{
	bool ok = true;
	for (int i = 0; i < kVectorWords; i++) {
		if (got.v[i] != expected.v[i]
			&& (strict || callee_saved(i) || got.v[i] != 0)) {
			fail("thread %" B_PRId32 ", %s: register %d %s half is %#" B_PRIx64
				", expected %#" B_PRIx64, thread, step, i / 2,
				i % 2 == 0 ? "low" : "high", got.v[i], expected.v[i]);
			ok = false;
		}
	}
	if (status(got) != status(expected) && (strict || status(got) != 0)) {
		fail("thread %" B_PRId32 ", %s: FP status %#" B_PRIx64 ", expected %#"
			B_PRIx64, thread, step, status(got), status(expected));
		ok = false;
	}
	if (control(got) != control(expected)) {
		fail("thread %" B_PRId32 ", %s: FP control %#" B_PRIx64 ", expected %#"
			B_PRIx64, thread, step, control(got), control(expected));
		ok = false;
	}
	return ok;
}


static void
signal_handler(int signal)
{
	int64 count = atomic_add64(&sSignals, 1);

	fp_state junk;
	fp_state out;
	make_pattern(junk, 0x7e, (uint32)system_time());
	// Rounding 0 every other time: on arm64 the return from the handler is
	// then a syscall entered with FPCR 0, for which the kernel may save and
	// restore less, yet it must restore the whole signal frame.
	set_status_control(junk, 0x1f, count % 2 == 0 ? 3 : 0);
	thread_info info;
	uintptr_t args[4] = { (uintptr_t)find_thread(NULL), (uintptr_t)&info };
	fp_call(&junk, &out, (const void*)&_kern_get_thread_info, args);

	// Left in all registers on return, also in those a function must
	// preserve: only the signal frame gives the interrupted code its own.
	fp_load(&junk);
}


static status_t
worker(void* data)
{
	int32 index = (int32)(addr_t)data;
	int pipeFDs[2];
	char* buffer = (char*)malloc(kBufferSize);
	if (pipe(pipeFDs) != 0 || buffer == NULL) {
		fail("thread %" B_PRId32 ": no pipe or buffer", index);
		return B_ERROR;
	}
	fcntl(pipeFDs[0], F_SETFL, O_NONBLOCK);
	fcntl(pipeFDs[1], F_SETFL, O_NONBLOCK);

	fp_state in, out, entryState, initialState;
	memset(&initialState, 0, sizeof(initialState));
	set_status_control(initialState, 0, 0);
	thread_info info;
	thread_creation_attributes attributes;
	memset(&attributes, 0, sizeof(attributes));
	attributes.entry = new_thread_entry;
	attributes.name = "fpu_state_test entry";
	attributes.args1 = &entryState;
	attributes.priority = B_NORMAL_PRIORITY;

	// the syscall stubs and their arguments, per step
	const uintptr_t self = find_thread(NULL);
	const struct {
		const void*	function;
		uintptr_t	args[4];
	} steps[kStepCount] = {
		{ (const void*)&spin_and_touch, { 1 << 20, 0, kPages } },
		{ (const void*)&_kern_get_thread_info, { self, (uintptr_t)&info } },
		{ (const void*)&_kern_read,
			{ (uintptr_t)sFile, 0, (uintptr_t)buffer, kBufferSize } },
		{ (const void*)&_kern_write,
			{ (uintptr_t)pipeFDs[1], (uintptr_t)-1, (uintptr_t)buffer, 4096 } },
		{ (const void*)&_kern_read,
			{ (uintptr_t)pipeFDs[0], (uintptr_t)-1, (uintptr_t)buffer, 4096 } },
		{ (const void*)&_kern_snooze_etc,
			{ 100, B_SYSTEM_TIMEBASE, B_RELATIVE_TIMEOUT, 0 } },
		{ (const void*)&_kern_send_signal,
			{ self, SIGUSR1, 0, SIGNAL_FLAG_SEND_TO_THREAD } },
		{ (const void*)&_kern_fork, {} },
		{ (const void*)&_kern_spawn_thread, { (uintptr_t)&attributes } },
	};

	uint32 counter = 0;
	for (int step = 0; !sQuit && sFailed == 0; step = (step + 1) % kStepCount) {
		uintptr_t args[4];
		memcpy(args, steps[step].args, sizeof(args));
		void* pages = NULL;
		if (step == STEP_SPIN) {
			pages = mmap(NULL, kPages * B_PAGE_SIZE, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (pages == MAP_FAILED) {
				fail("thread %" B_PRId32 ": mmap: %s", index, strerror(errno));
				break;
			}
			args[1] = (uintptr_t)pages;
		}

		make_pattern(in, index, ++counter);
		memset(&out, 0, sizeof(out));
		intptr_t result = fp_call(&in, &out, steps[step].function, args);

		if (step == STEP_FORK && result == 0) {
			// the child, with this thread only
			_kern_exit_team(check("fork child", index, in, out, false) ? 0 : 1);
		}
		check(kStepNames[step], index, in, out, step == STEP_SPIN);

		if (step == STEP_SPIN)
			munmap(pages, kPages * B_PAGE_SIZE);
		if ((step == STEP_FORK || step == STEP_SPAWN) && result < 0) {
			fail("thread %" B_PRId32 ", %s: %s", index, kStepNames[step],
				strerror((int)result));
		} else if (step == STEP_FORK) {
			int status = 0;
			pid_t waited;
			do {
				waited = waitpid(result, &status, 0);
			} while (waited < 0 && errno == EINTR);
			if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
				fail("thread %" B_PRId32 ": the fork child failed (status %#x)",
					index, status);
			}
		} else if (step == STEP_SPAWN) {
			resume_thread(result);
			status_t exitValue;
			while (wait_for_thread(result, &exitValue) == B_INTERRUPTED)
				;
			check("new thread", index, initialState, entryState, true);
		}
		atomic_add64(&sStepCounts[step], 1);
	}

	free(buffer);
	close(pipeFDs[0]);
	close(pipeFDs[1]);
	return B_OK;
}


#if defined(__x86_64__)

static const char* sSelf;

/*!	The image started by exec(): it must see the default control words, not
	the ones the program that called exec() had set.
*/
static int
check_exec_defaults()
{
	uint32 mxcsr;
	uint16 fcw;
	asm volatile("stmxcsr %0" : "=m" (mxcsr));
	asm volatile("fnstcw %0" : "=m" (fcw));
	if (mxcsr != 0x1f80 || fcw != 0x037f) {
		fail("exec: MXCSR %#x, x87 control word %#x, expected "
			"0x1f80 and 0x37f", mxcsr, fcw);
		return 1;
	}
	return 0;
}


/*!	fork() and exec() this program with --exec-check. The child sets a
	non-default rounding mode and unmasks the divide-by-zero exception
	before exec(), so inheriting them would be visible.
*/
static bool
check_exec()
{
	if (strchr(sSelf, '/') == NULL) {
		printf("exec: skipped; start the test with a path to include this check\n");
		return false;
	}

	pid_t child = fork();
	if (child < 0) {
		fail("exec: fork: %s", strerror(errno));
		return false;
	}
	if (child == 0) {
		const uint32 mxcsr = (0x1f80 | 3 << 13) & ~(uint32)0x200;
			// round toward zero, divide-by-zero unmasked
		const uint16 fcw = (0x037f | 3 << 10) & ~(uint16)0x4;
		asm volatile("ldmxcsr %0" : : "m" (mxcsr));
		asm volatile("fldcw %0" : : "m" (fcw));

		char* const args[] = { (char*)sSelf, (char*)"--exec-check", NULL };
		execv(sSelf, args);
		fail("exec: execv %s: %s", sSelf, strerror(errno));
		_exit(2);
	}

	int status = 0;
	pid_t waited;
	do {
		waited = waitpid(child, &status, 0);
	} while (waited < 0 && errno == EINTR);
	if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fail("exec: the exec()ed child failed (status %#x)", status);
		return false;
	}
	return true;
}

#endif


int
main(int argc, char** argv)
{
#if defined(__x86_64__)
	sSelf = argv[0];
	if (argc > 1 && strcmp(argv[1], "--exec-check") == 0)
		return check_exec_defaults();
#endif

	int seconds = argc > 1 ? atoi(argv[1]) : 5;
	int threadCount = argc > 2 ? atoi(argv[2]) : 8;
	if (seconds <= 0 || threadCount <= 0 || threadCount > 64) {
		fprintf(stderr, "usage: %s [seconds] [threads (1-64)]\n", argv[0]);
		return 2;
	}

	FILE* file = tmpfile();
	char data[kBufferSize];
	memset(data, 0x5a, sizeof(data));
	if (file == NULL || fwrite(data, sizeof(data), 1, file) != 1
		|| fflush(file) != 0) {
		fprintf(stderr, "%s: no temporary file: %s\n", argv[0],
			strerror(errno));
		return 1;
	}
	sFile = fileno(file);

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = signal_handler;
	sigaction(SIGUSR1, &action, NULL);

	thread_id workers[64];
	for (int i = 0; i < threadCount; i++) {
		workers[i] = spawn_thread(worker, "fpu_state_test worker",
			B_NORMAL_PRIORITY, (void*)(addr_t)i);
		resume_thread(workers[i]);
	}

	bigtime_t end = system_time() + seconds * 1000000LL;
	while (system_time() < end && sFailed == 0) {
		for (int i = 0; i < threadCount; i++)
			send_signal(workers[i], SIGUSR1);
		snooze(200);
	}
	sQuit = true;
	for (int i = 0; i < threadCount; i++) {
		status_t exitValue;
		wait_for_thread(workers[i], &exitValue);
	}

#if defined(__x86_64__)
	if (sFailed == 0 && check_exec())
		printf("%-22s %8d\n", "fork and exec", 1);
#endif

	for (int i = 0; i < kStepCount; i++)
		printf("%-22s %8" B_PRId64 "\n", kStepNames[i], sStepCounts[i]);
	printf("%-22s %8" B_PRId64 "\n", "signals handled", sSignals);
	printf("fpu_state_test: %s\n", sFailed == 0 ? "PASSED" : "FAILED");
	return sFailed == 0 ? 0 : 1;
}
