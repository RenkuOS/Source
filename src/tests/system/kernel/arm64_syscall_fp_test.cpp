/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	arm64_syscall_fp_test [rounds]: the vector registers userland gets back
	from a syscall, with FPCR 0 (the kernel's light syscall path) and with
	FPCR != 0 (the full path).

	- read(): a file with known content is read through the libroot stub. The
	  kernel copies it with its SIMD memcpy(), so the file data passes through
	  v0-v7. Afterwards every caller-saved register (v0-v7, v16-v31, the upper
	  halves of v8-v15) must hold the caller's value or 0, never file data or
	  any other kernel value. d8-d15 and FPCR must be unchanged, and no FPSR
	  flag may be cleared (ISO C 7.6p3).
	- a signal during a blocking acquire_sem(), with and without SA_RESTART
	  (the syscall is restarted, or returns B_INTERRUPTED): the handler
	  loads other values into every register and FPCR, alternating 0 and
	  not 0, so that _kern_restore_signal_frame() takes both kernel paths.
	  The same rules apply when the call returns.

	Exit status 0 means passed.
*/


#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>


extern "C" {
	ssize_t _kern_read(int fd, off_t pos, void* buffer, size_t bufferSize);
	status_t _kern_acquire_sem(sem_id id);

	// Loads *in into every vector register, FPSR and FPCR, calls function
	// with the four arguments, stores the registers to *out and returns the
	// result. The caller gets its d8-d15 and FPCR back.
	intptr_t fp_call(const struct fp_state* in, struct fp_state* out,
		const void* function, const uintptr_t* arguments);
	// Loads *in, d8-d15 included.
	void fp_load(const struct fp_state* in);
}


// v0-v31, low half first
struct fp_state {
	uint64	v[64];
	uint64	fpsr;
	uint64	fpcr;
};

#define FP_REGISTERS(op, base) \
	"	" op " {v0.2d-v3.2d}, [" base "], #64\n" \
	"	" op " {v4.2d-v7.2d}, [" base "], #64\n" \
	"	" op " {v8.2d-v11.2d}, [" base "], #64\n" \
	"	" op " {v12.2d-v15.2d}, [" base "], #64\n" \
	"	" op " {v16.2d-v19.2d}, [" base "], #64\n" \
	"	" op " {v20.2d-v23.2d}, [" base "], #64\n" \
	"	" op " {v24.2d-v27.2d}, [" base "], #64\n" \
	"	" op " {v28.2d-v31.2d}, [" base "], #64\n"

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
	FP_REGISTERS("ld1", "x0")
	"	ldp x9, x10, [x0]\n"
	"	msr fpsr, x9\n"
	"	msr fpcr, x10\n"
	"	ldp x0, x1, [x17]\n"
	"	ldp x2, x3, [x17, #16]\n"
	"	blr x16\n"
	FP_REGISTERS("st1", "x19")
	"	mrs x9, fpsr\n"
	"	mrs x10, fpcr\n"
	"	stp x9, x10, [x19]\n"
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
	FP_REGISTERS("ld1", "x0")
	"	ldp x9, x10, [x0]\n"
	"	msr fpsr, x9\n"
	"	msr fpcr, x10\n"
	"	ret\n"
);


static const uint64 kFileWord = 0xc3c3c3c3c3c3c3c3ULL;
static const uint64 kJunkWord = 0x7f7f7f7f7f7f7f7fULL;
static const uint64 kRoundTowardZero = 3 << 22;
	// FPCR.RMode
static const uint64 kStatusFlags = 0x08000091;
	// QC, IXC, IOC

static int sFailures;
static int32 sSignals;
static uint64 sZeroWords;
static uint64 sKeptWords;


static void
make_state(fp_state& state, uint64 seed, uint64 fpcr)
{
	for (int i = 0; i < 64; i++)
		state.v[i] = 0x5100000000000000ULL | (seed << 8) | i;
	state.fpsr = kStatusFlags;
	state.fpcr = fpcr;
}


static void
check(const char* what, const fp_state& in, const fp_state& out)
{
	for (int i = 0; i < 64; i++) {
		// AAPCS64: a callee preserves the low halves of v8-v15
		bool calleeSaved = i >= 16 && i < 32 && i % 2 == 0;
		if (out.v[i] == in.v[i]) {
			sKeptWords += calleeSaved ? 0 : 1;
			continue;
		}
		if (!calleeSaved && out.v[i] == 0) {
			sZeroWords++;
			continue;
		}
		if (sFailures++ < 20) {
			printf("FAIL %s: v%d.d[%d] = %#llx, expected %#llx%s%s\n", what,
				i / 2, i % 2, (unsigned long long)out.v[i],
				(unsigned long long)in.v[i], calleeSaved ? "" : " or 0",
				out.v[i] == kFileWord ? " (file data)" : "");
		}
	}
	if (out.fpcr != in.fpcr || (out.fpsr & in.fpsr) != in.fpsr) {
		if (sFailures++ < 20) {
			printf("FAIL %s: FPCR %#llx FPSR %#llx, expected FPCR %#llx and "
				"the FPSR flags %#llx set\n", what,
				(unsigned long long)out.fpcr, (unsigned long long)out.fpsr,
				(unsigned long long)in.fpcr, (unsigned long long)in.fpsr);
		}
	}
}


static void
test_read(int fd, void* buffer, size_t size, int rounds, uint64 fpcr)
{
	for (int round = 0; round < rounds; round++) {
		fp_state in, out;
		make_state(in, round, fpcr);
		uintptr_t arguments[4] = { (uintptr_t)fd, 0, (uintptr_t)buffer, size };
		intptr_t result = fp_call(&in, &out, (const void*)&_kern_read,
			arguments);
		if (result != (intptr_t)size) {
			printf("FAIL read: %ld\n", (long)result);
			sFailures++;
			return;
		}
		check("read", in, out);
	}
}


static void
junk_handler(int)
{
	int32 count = atomic_add(&sSignals, 1);
	fp_state junk;
	for (int i = 0; i < 64; i++)
		junk.v[i] = kJunkWord;
	junk.fpsr = 0;
	junk.fpcr = (count & 1) != 0 ? kRoundTowardZero : 0;
	fp_load(&junk);
}


struct waiter {
	sem_id		sem;
	int32		ready;
	status_t	result;
	fp_state	in;
	fp_state	out;
};


static void*
wait_thread(void* data)
{
	waiter* w = (waiter*)data;
	uintptr_t arguments[4] = { (uintptr_t)w->sem, 0, 0, 0 };
	atomic_set(&w->ready, 1);
	w->result = fp_call(&w->in, &w->out, (const void*)&_kern_acquire_sem,
		arguments);
	return NULL;
}


static void
test_signal(int rounds, bool restart, uint64 fpcr)
{
	struct sigaction action = {};
	action.sa_handler = junk_handler;
	action.sa_flags = restart ? SA_RESTART : 0;
	sigaction(SIGUSR1, &action, NULL);

	int interrupted = 0;
	for (int round = 0; round < rounds; round++) {
		waiter w = {};
		w.sem = create_sem(0, "arm64_syscall_fp_test");
		make_state(w.in, round, fpcr);
		pthread_t thread;
		pthread_create(&thread, NULL, wait_thread, &w);
		while (atomic_get(&w.ready) == 0)
			snooze(100);
		snooze(1000);
		int32 signals = atomic_get(&sSignals);
		pthread_kill(thread, SIGUSR1);
		while (atomic_get(&sSignals) == signals)
			snooze(100);
		snooze(1000);
		release_sem(w.sem);
		pthread_join(thread, NULL);
		delete_sem(w.sem);

		if (w.result == B_INTERRUPTED)
			interrupted++;
		else if (w.result != B_OK) {
			printf("FAIL acquire_sem: %#x\n", (unsigned)w.result);
			sFailures++;
		}
		check(restart ? "signal, SA_RESTART" : "signal", w.in, w.out);
	}
	printf("signal, %s, FPCR %#llx: %d rounds, %d returned B_INTERRUPTED\n",
		restart ? "SA_RESTART" : "no SA_RESTART", (unsigned long long)fpcr,
		rounds, interrupted);
	if ((restart && interrupted != 0) || (!restart && interrupted != rounds)) {
		printf("FAIL: unexpected number of B_INTERRUPTED\n");
		sFailures++;
	}
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 200;

	const size_t size = 64 * 1024;
	uint8* data = (uint8*)malloc(size);
	memset(data, (int)(kFileWord & 0xff), size);
	char path[] = "/tmp/arm64_syscall_fp_test.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0 || write(fd, data, size) != (ssize_t)size) {
		printf("cannot create %s\n", path);
		return 1;
	}
	unlink(path);

	const uint64 fpcrs[2] = { 0, kRoundTowardZero };
	for (int i = 0; i < 2; i++) {
		sZeroWords = sKeptWords = 0;
		test_read(fd, data, size, rounds * 50, fpcrs[i]);
		printf("read, FPCR %#llx: %d calls, caller-saved words zeroed %llu, "
			"kept %llu\n", (unsigned long long)fpcrs[i], rounds * 50,
			(unsigned long long)sZeroWords, (unsigned long long)sKeptWords);
	}
	close(fd);

	for (int i = 0; i < 2; i++) {
		test_signal(rounds, false, fpcrs[i]);
		test_signal(rounds, true, fpcrs[i]);
	}

	printf("arm64_syscall_fp_test: %s (%d failures, %d signals)\n",
		sFailures == 0 ? "PASSED" : "FAILED", sFailures, (int)sSignals);
	return sFailures == 0 ? 0 : 1;
}
