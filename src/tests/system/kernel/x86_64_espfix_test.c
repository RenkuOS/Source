/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_espfix_test: 32-bit code with a 16-bit stack segment of the LDT.

	IRET to a 16-bit stack segment loads only bits 0-15 of ESP, and the kernel
	must not leave bits of its own stack pointer in the others. 32-bit code
	that runs with such a segment in SS and a stack pointer whose bits 16-31
	are not 0 checks ESP all the time, while it is preempted (twice as many
	threads as CPUs) and gets signals. A signal handler checks the SS and ESP
	of the interrupted code. Sigreturn accepts a stack segment of the LDT, and
	refuses one that IRET could not load. Should another thread change the
	entry in SS into one that IRET refuses, the thread gets SIGILL (#GP), the
	kernel goes on: that needs code segments in the LDT, and is skipped while the
	kernel refuses them.

	Run without arguments.
*/


#include <OS.h>

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arch_thread_defs.h>
#include <signal_defs.h>
#include <syscalls.h>


// GDT selectors, from headers/private/kernel/arch/x86/64/descriptors.h
#define USER32_CODE_SELECTOR	0x1b
#define USER_DATA_SELECTOR		0x23

#define MAX_THREADS			32
#define RUNS				20
#define ROUNDS				20000000
#define FAULT_ROUNDS		100000000

// LDT entries: per thread a 16-bit stack segment, another one to switch to,
// and a 32-bit one
#define LDT_STACK(i)		(10 + (i))
#define LDT_OTHER(i)		(50 + (i))
#define LDT_STACK32			100
#define LDT_UNSET			200
#define LDT_SELECTOR(index)	((uint16)(((index) << 3) | 7))

// Where the 16-bit stack pointer starts, in the stack segment
#define SP_START			0x0ff0


static int sFailures;

#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			printf("  FAIL line %d: ", __LINE__); \
			printf(__VA_ARGS__); \
			printf("\n"); \
			sFailures++; \
		} \
	} while (0)


/*!	32-bit code, copied below 4 GB to run. Called in 64-bit mode as
		uint32 run(uint32 ss, uint32 esp, uint32 rounds, uint32 slot)
	it switches to the 32-bit user code segment, loads SS and ESP, and pushes,
	pops and checks ESP rounds times. It returns how many times ESP was not
	what it had loaded. slot is 128 bytes below 4 GB: the 64-bit RSP is kept
	at its start, and its end is the stack on the way back.
*/
__asm__(
	".pushsection .text\n"
	".globl espfix_code_start, espfix_code_end\n"
	".hidden espfix_code_start, espfix_code_end\n"
	".code64\n"
"espfix_code_start:\n"
	"	pushq %rbx\n"
	"	pushq %rbp\n"
	"	pushq %r12\n"
	"	pushq %r13\n"
	"	pushq %r14\n"
	"	pushq %r15\n"
	"	movq %rsp, (%rcx)\n"
	"	movl %ecx, %ebx\n"
	"	pushq $0x1b\n"
	"	leaq 1f(%rip), %rax\n"
	"	pushq %rax\n"
	"	lretq\n"
	".code32\n"
"1:\n"
	"	movw %di, %ss\n"
	"	movl %esi, %esp\n"
	"	xorl %eax, %eax\n"
	"	movl %edx, %ecx\n"
"2:\n"
	"	pushl %ecx\n"
	"	popl %ecx\n"
	"	cmpl %esi, %esp\n"
	"	je 3f\n"
	"	incl %eax\n"
	"	movl %esi, %esp\n"
"3:\n"
	"	decl %ecx\n"
	"	jnz 2b\n"
	"	movw $0x23, %dx\n"
	"	movw %dx, %ss\n"
	"	leal 128(%ebx), %esp\n"
	"	call 4f\n"
"4:\n"
	"	popl %edx\n"
	"	addl $(5f - 4b), %edx\n"
	"	pushl $0x2b\n"
	"	pushl %edx\n"
	"	lret\n"
	".code64\n"
"5:\n"
	"	movl %ebx, %ebx\n"
	"	movq (%rbx), %rsp\n"
	"	popq %r15\n"
	"	popq %r14\n"
	"	popq %r13\n"
	"	popq %r12\n"
	"	popq %rbp\n"
	"	popq %rbx\n"
	"	ret\n"
"espfix_code_end:\n"
	".popsection\n"
);

extern const uint8 espfix_code_start[];
extern const uint8 espfix_code_end[];

typedef uint32 (*espfix_function)(uint32 ss, uint32 esp, uint32 rounds,
	uint32 slot);


// Memory below 4 GB: page 0 holds a 128-byte slot per thread, then each
// thread has a page as its stack segment.
static uint8* sLow;
static espfix_function sCode;

#define LOW_SIZE	((1 + MAX_THREADS) * B_PAGE_SIZE)


static uint32
slot(int index)
{
	return (uint32)(addr_t)(sLow + index * 128);
}


static uint32
stack_base(int index)
{
	return (uint32)(addr_t)(sLow + (1 + index) * B_PAGE_SIZE);
}


static uint64
make_descriptor(uint32 base, uint32 limit, int type, int big)
{
	// byte granular, S = 1, DPL 3, present, not 64-bit
	return (limit & 0xffff) | ((uint64)(base & 0xffffff) << 16)
		| ((uint64)type << 40) | (1ull << 44) | (3ull << 45) | (1ull << 47)
		| ((uint64)((limit >> 16) & 0xf) << 48) | ((uint64)big << 54)
		| ((uint64)(base >> 24) << 56);
}


static status_t
set_ldt(uint32 index, uint64 descriptor)
{
	struct thread_ldt_entry entry = { index,
		{ (uint32)descriptor, (uint32)(descriptor >> 32) } };
	return _kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_LDT_ENTRY, &entry,
		sizeof(entry));
}


static status_t
set_stack_segment(uint32 index, int thread, int big)
{
	// a writable data segment of 64 KB on the thread's stack page; only the
	// page below SP_START is ever touched
	return set_ldt(index, make_descriptor(stack_base(thread), 0xffff, 2, big));
}


static void*
create_low_area(const char* name, size_t size)
{
	for (addr_t base = 0x40000000; base + size <= 0x100000000ull;
			base += 0x10000000) {
		void* address = (void*)base;
		if (create_area(name, &address, B_EXACT_ADDRESS, size, B_NO_LOCK,
				B_READ_AREA | B_WRITE_AREA) >= 0) {
			return address;
		}
	}
	return NULL;
}


static inline uint16
read_ss(void)
{
	uint16 selector;
	__asm__ volatile("movw %%ss, %0" : "=r" (selector));
	return selector;
}


static inline void
load_ss(uint16 selector)
{
	__asm__ volatile("movw %0, %%ss" : : "r" (selector));
}


static void
use_signal_stack(void)
{
	// The interrupted stack is no flat one: handlers run on their own.
	stack_t stack;
	stack.ss_sp = malloc(65536);
	stack.ss_size = 65536;
	stack.ss_flags = 0;
	sigaltstack(&stack, NULL);
}


static void
set_handler(int signal, void (*handler)(int, siginfo_t*, void*))
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = handler;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(signal, &action, NULL);
}


//	#pragma mark - preemption and signals


struct spin_args {
	int			index;
	thread_id	thread;
	uint16		ss;
	uint32		esp;
	uint32		mismatches;
	bool		done;
};

static struct spin_args sSpinArgs[MAX_THREADS];
static int32 sSignals16;
static int32 sSignalMismatches;
static uint32 sHighBits;
static __thread struct spin_args* tSpin;


/*!	Checks the SS and ESP of the interrupted 32-bit code: SS its 16-bit stack
	segment, bits 16-31 of ESP what it loaded. The handler uses its own stack
	and the TLS, which 32-bit code leaves alone.
*/
static void
spin_signal_handler(int number, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	struct spin_args* args = tSpin;
	if (args == NULL
		|| context->uc_mcontext.fpu.fp_fxsave.cs != USER32_CODE_SELECTOR
		|| context->uc_mcontext.fpu.fp_fxsave.ss != args->ss) {
		// 64-bit code, or 32-bit code before it loaded SS or after
		return;
	}

	atomic_add(&sSignals16, 1);
	uint64 rsp = context->uc_mcontext.rsp;
	if (((rsp ^ args->esp) & 0xffff0000) != 0)
		atomic_add(&sSignalMismatches, 1);
	sHighBits = (uint32)(rsp >> 32);
}


static status_t
spin_worker(void* data)
{
	struct spin_args* args = (struct spin_args*)data;
	tSpin = args;
	use_signal_stack();

	for (int run = 0; run < RUNS; run++) {
		// another value of bits 16-31 each run, 0 included
		args->esp = ((uint32)((args->index * 0x9e37 + run * 0x0731) & 0xffff)
			<< 16) | SP_START;
		args->mismatches += sCode(args->ss, args->esp, ROUNDS,
			slot(args->index));
	}
	args->done = true;
	return B_OK;
}


static void
test_preemption_and_signals(int count)
{
	printf("16-bit SS: ESP in %d threads of 32-bit code, preempted and"
		" signalled\n", count);

	set_handler(SIGUSR1, spin_signal_handler);
	for (int i = 0; i < count; i++) {
		sSpinArgs[i] = (struct spin_args){ i, -1, LDT_SELECTOR(LDT_STACK(i)),
			0, 0, false };
		CHECK(set_stack_segment(LDT_STACK(i), i, 0) == B_OK,
			"a 16-bit stack segment is refused");
		sSpinArgs[i].thread = spawn_thread(spin_worker, "espfix spinner",
			B_NORMAL_PRIORITY, &sSpinArgs[i]);
	}
	for (int i = 0; i < count; i++)
		resume_thread(sSpinArgs[i].thread);

	// Signal them all while they run.
	int32 sent = 0;
	for (bool running = true; running; ) {
		running = false;
		for (int i = 0; i < count; i++) {
			if (sSpinArgs[i].done)
				continue;
			running = true;
			if (send_signal(sSpinArgs[i].thread, SIGUSR1) == B_OK)
				sent++;
		}
		snooze(500);
	}

	uint32 mismatches = 0;
	for (int i = 0; i < count; i++) {
		status_t result;
		wait_for_thread(sSpinArgs[i].thread, &result);
		mismatches += sSpinArgs[i].mismatches;
	}
	signal(SIGUSR1, SIG_DFL);

	printf("  %" B_PRId32 " signals sent, %" B_PRId32 " interrupted 16-bit"
		" code; bits 32-63 of its RSP: %#" B_PRIx32 "\n", sent, sSignals16,
		sHighBits);
	CHECK(mismatches == 0, "the 32-bit code saw another ESP %" B_PRIu32
		" times", mismatches);
	CHECK(sSignalMismatches == 0, "%" B_PRId32 " signal contexts had another"
		" ESP", sSignalMismatches);
	CHECK(sSignals16 >= 100, "only %" B_PRId32 " signals came in 16-bit code",
		sSignals16);
}


//	#pragma mark - sigreturn


static volatile uint16 sNewSS;
static volatile int32 sHandled;


static void
ss_handler(int number, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	context->uc_mcontext.fpu.fp_fxsave.ss = sNewSS;
	sHandled++;
}


struct ss_args {
	uint16	ssAfter;
	bool	returned;
};


static status_t
ss_worker(void* data)
{
	struct ss_args* args = (struct ss_args*)data;
	use_signal_stack();
	send_signal(find_thread(NULL), SIGUSR1);
	// 64-bit code ignores the stack segment, but keeps it
	args->ssAfter = read_ss();
	load_ss(USER_DATA_SELECTOR);
	args->returned = true;
	return B_OK;
}


static struct ss_args
run_ss_worker(uint16 newSS)
{
	struct ss_args args = { 0, false };
	sNewSS = newSS;
	sHandled = 0;
	thread_id thread = spawn_thread(ss_worker, "espfix sigreturn",
		B_NORMAL_PRIORITY, &args);
	resume_thread(thread);
	status_t result;
	wait_for_thread(thread, &result);
	return args;
}


static void
test_sigreturn(void)
{
	printf("sigreturn: SS from the signal context\n");
	set_handler(SIGUSR1, ss_handler);

	CHECK(set_stack_segment(LDT_STACK32, 0, 1) == B_OK, "a 32-bit stack"
		" segment");
	const uint16 accepted[] = { LDT_SELECTOR(LDT_STACK(0)),
		LDT_SELECTOR(LDT_STACK32), USER_DATA_SELECTOR };
	for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
		struct ss_args args = run_ss_worker(accepted[i]);
		CHECK(args.returned && args.ssAfter == accepted[i], "SS %#x set by the"
			" handler became %#x", accepted[i], args.ssAfter);
	}

	// IRET would fault on these: the thread is killed.
	const uint16 refused[] = { LDT_SELECTOR(LDT_UNSET),
		LDT_SELECTOR(LDT_STACK(0)) & ~3, 0x10 /* kernel data */, 0 };
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		struct ss_args args = run_ss_worker(refused[i]);
		CHECK(sHandled == 1 && !args.returned, "SS %#x from the signal context"
			" was accepted", refused[i]);
	}

	signal(SIGUSR1, SIG_DFL);
}


//	#pragma mark - a fault of IRET


static int32 sIretFaults;
static int32 sOtherFaults;


/*!	SS no longer holds a data segment, so IRET could not return to the code:
	switch it to the thread's other stack segment, and the register the code
	loads SS from as well, in case the code had not loaded it yet.
*/
static void
fault_handler(int number, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	struct spin_args* args = tSpin;
	if (args == NULL || context->uc_mcontext.fpu.fp_fxsave.trap_number != 13) {
		static const char message[] = "  FAIL: an unexpected SIGILL\n";
		write(1, message, sizeof(message) - 1);
		_exit(4);
	}

	uint16 other = LDT_SELECTOR(LDT_OTHER(args->index));
	if (context->uc_mcontext.fpu.fp_fxsave.ss == args->ss) {
		atomic_add(&sIretFaults, 1);
		context->uc_mcontext.fpu.fp_fxsave.ss = other;
	} else
		atomic_add(&sOtherFaults, 1);
	context->uc_mcontext.rdi = other;
}


static status_t
fault_worker(void* data)
{
	struct spin_args* args = (struct spin_args*)data;
	tSpin = args;
	use_signal_stack();
	args->esp = ((uint32)(0x4321 + args->index) << 16) | SP_START;
	args->mismatches = sCode(args->ss, args->esp, FAULT_ROUNDS,
		slot(args->index));
	args->done = true;
	return B_OK;
}


static void
test_iret_fault(int count)
{
	printf("16-bit SS: the entry becomes a code segment while %d threads run"
		" with it\n", count);

	uint64 code = make_descriptor(stack_base(0), 0xffff, 0xa, 1);
	if (set_ldt(LDT_UNSET, code) != B_OK) {
		printf("  skipped: the kernel refuses code segments in the LDT\n");
		return;
	}
	set_ldt(LDT_UNSET, 0);

	set_handler(SIGILL, fault_handler);
	for (int i = 0; i < count; i++) {
		sSpinArgs[i] = (struct spin_args){ i, -1, LDT_SELECTOR(LDT_STACK(i)),
			0, 0, false };
		set_stack_segment(LDT_STACK(i), i, 0);
		set_stack_segment(LDT_OTHER(i), i, 0);
		sSpinArgs[i].thread = spawn_thread(fault_worker, "espfix fault",
			B_NORMAL_PRIORITY, &sSpinArgs[i]);
	}
	for (int i = 0; i < count; i++)
		resume_thread(sSpinArgs[i].thread);

	snooze(50000);
	for (int i = 0; i < count; i++)
		set_ldt(LDT_STACK(i), make_descriptor(stack_base(i), 0xffff, 0xa, 1));

	uint32 mismatches = 0;
	for (int i = 0; i < count; i++) {
		status_t result;
		wait_for_thread(sSpinArgs[i].thread, &result);
		CHECK(sSpinArgs[i].done, "thread %d did not finish", i);
		mismatches += sSpinArgs[i].mismatches;
		set_stack_segment(LDT_STACK(i), i, 0);
	}
	signal(SIGILL, SIG_DFL);

	printf("  %" B_PRId32 " faults of IRET, %" B_PRId32 " of loading SS\n",
		sIretFaults, sOtherFaults);
	CHECK(mismatches == 0, "the 32-bit code saw another ESP %" B_PRIu32
		" times", mismatches);
	CHECK(sIretFaults > 0, "IRET never faulted");
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	system_info info;
	get_system_info(&info);
	int count = 2 * info.cpu_count;
	if (count > MAX_THREADS)
		count = MAX_THREADS;

	sLow = (uint8*)create_low_area("espfix test data", LOW_SIZE);
	void* code = create_low_area("espfix test code", B_PAGE_SIZE);
	if (sLow == NULL || code == NULL) {
		printf("no free addresses below 4 GB\n");
		return 1;
	}
	memcpy(code, espfix_code_start, espfix_code_end - espfix_code_start);
	set_area_protection(area_for(code), B_READ_AREA | B_EXECUTE_AREA);
	sCode = (espfix_function)code;

	if (set_stack_segment(LDT_STACK(0), 0, 0) != B_OK) {
		printf("This kernel refuses 16-bit stack segments; nothing to test.\n");
		return 1;
	}

	test_preemption_and_signals(count);
	test_sigreturn();
	test_iret_fault(count);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
