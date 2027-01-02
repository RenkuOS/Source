/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_ldt_test: 16- and 32-bit code with segments of the team's
	local descriptor table in every segment register, as an emulator such as
	Neo98 needs to run Windows code natively.

	- a SIGSEGV handler sees the CS, SS, DS, ES, FS and GS of the 32-bit code
	  it interrupted, and returns to it with its segments and their bases,
	  or to 64-bit code instead
	- sigreturn refuses selectors userland cannot hold
	- GS selectors of the LDT survive context switches

	While a thread runs with segments of the LDT, it uses no libroot function
	that could reach the TLS: only raw syscalls.
*/


#include <OS.h>

#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arch_thread_defs.h>
#include <signal_defs.h>
#include <syscalls.h>


#define USER32_CODE_SELECTOR	0x1b
#define USER_CODE_SELECTOR		0x2b
#define USER_DATA_SELECTOR		0x23
#define KERNEL_DATA_SELECTOR	0x10

#define LDT_SELECTOR(index)	((uint16)(((index) << 3) | 7))

// the LDT entries the tests use
#define E_FLAT			14	// flat, writable
#define E_FLAT2			15	// flat, writable
#define E_FSDATA		19	// base: marker(1), writable
#define E_GSDATA		23	// base: marker(0), writable
#define E_GS(i)			(32 + (i))
#define E_UNSET			101

#define MAX_THREADS		32
#define STACK_SIZE		(64 * 1024)
#define GS_ROUNDS		20000

// an unmapped address
#define FAULT_ADDRESS	0x1000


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


//	#pragma mark - code copied below 4 GB


/*!	The code is copied below 4 GB, where 32-bit code can run, and called
	there as

		uint32 enter(uint32 stackTop, const struct far_pointer* target,
			uint32 a, uint32 b, uint32 c, uint32 d)

	which switches to the stack below stackTop and calls target far with
	EAX = a, EBX = b, ECX = c, EDX = d. The code there returns EAX with a
	32-bit far return to USER_CODE_SELECTOR. A signal handler can redirect
	the 32-bit code to "back64" with RSP 8 above its ESP at entry.
*/
#define LOW_SYMBOLS "low_start, low_end, low_back64, low_fault32, " \
	"low_fault32_load"
__asm__(
	".pushsection .text\n"
	".globl " LOW_SYMBOLS "\n"
	".hidden " LOW_SYMBOLS "\n"
	".code64\n"
"low_start:\n"
	"	pushq %rbx\n"
	"	pushq %rbp\n"
	"	pushq %r12\n"
	"	pushq %r13\n"
	"	pushq %r14\n"
	"	pushq %r15\n"
	"	movq %rsp, %rax\n"
	"	movl %edi, %esp\n"
	"	pushq %rax\n"
	"	movq %rsi, %r10\n"
	"	movl %edx, %eax\n"
	"	movl %ecx, %ebx\n"
	"	movl %r8d, %ecx\n"
	"	movl %r9d, %edx\n"
	"	lcall *(%r10)\n"
"low_back64:\n"
		// 64-bit registers do not survive 32-bit code
	"	movl %esp, %esp\n"
	"	popq %rsp\n"
	"	popq %r15\n"
	"	popq %r14\n"
	"	popq %r13\n"
	"	popq %r12\n"
	"	popq %rbp\n"
	"	popq %rbx\n"
	"	ret\n"
	".code32\n"
	// SS = a & 0xffff, DS = a >> 16, ES = b & 0xffff, FS = b >> 16,
	// GS = c; reads FAULT_ADDRESS, which a handler skips, then stores at d
	// (through DS): EAX, SS, DS, ES, FS, GS, CS, %gs:0, %fs:0
"low_fault32:\n"
	"	movw %ax, %ss\n"
	"	shrl $16, %eax\n"
	"	movw %ax, %ds\n"
	"	movw %bx, %es\n"
	"	shrl $16, %ebx\n"
	"	movw %bx, %fs\n"
	"	movw %cx, %gs\n"
	"	xorl %eax, %eax\n"
"low_fault32_load:\n"
	"	movl 0x1000, %eax\n"
	"	movl %eax, 0(%edx)\n"
	"	movw %ss, 4(%edx)\n"
	"	movw %ds, 6(%edx)\n"
	"	movw %es, 8(%edx)\n"
	"	movw %fs, 10(%edx)\n"
	"	movw %gs, 12(%edx)\n"
	"	movw %cs, 14(%edx)\n"
	"	movl %gs:0, %eax\n"
	"	movl %eax, 16(%edx)\n"
	"	movl %fs:0, %eax\n"
	"	movl %eax, 20(%edx)\n"
	"	lret\n"
	".code64\n"
"low_end:\n"
	".popsection\n"
);

extern const uint8 low_start[], low_end[], low_back64[], low_fault32[],
	low_fault32_load[];

struct far_pointer {
	uint32	offset;
	uint16	selector;
} __attribute__((packed));

typedef uint32 (*enter_function)(uint32 stackTop,
	const struct far_pointer* target, uint32 a, uint32 b, uint32 c, uint32 d);

static uint8* sCode;
	// where low_start is copied
static uint8* sLow;
	// markers in the first page, then a stack for each thread
static enter_function sEnter;


//!	The address of \a symbol in the copy below 4 GB.
static uint32
low(const uint8* symbol)
{
	return (uint32)(addr_t)(sCode + (symbol - low_start));
}


static uint32*
marker(int slot)
{
	return (uint32*)(sLow + slot * 64);
}


static uint32
stack_top(int thread)
{
	return (uint32)(addr_t)(sLow + B_PAGE_SIZE + (thread + 1) * STACK_SIZE);
}


static struct far_pointer
far_pointer(const uint8* symbol, uint16 selector)
{
	struct far_pointer pointer = { low(symbol), selector };
	return pointer;
}


//	#pragma mark - helpers


static uint64
make_descriptor(uint32 base, uint32 limit, int pages, int type, int s,
	int dpl, int present, int longMode, int big)
{
	return (limit & 0xffff) | ((uint64)(base & 0xffffff) << 16)
		| ((uint64)type << 40) | ((uint64)s << 44) | ((uint64)dpl << 45)
		| ((uint64)present << 47) | ((uint64)((limit >> 16) & 0xf) << 48)
		| ((uint64)longMode << 53) | ((uint64)big << 54)
		| ((uint64)pages << 55) | ((uint64)(base >> 24) << 56);
}


//!	A segment of DPL 3 of \a type: 2 writable data, 0xa readable code...
static uint64
segment(uint32 base, uint32 limit, int pages, int type, int big)
{
	return make_descriptor(base, limit, pages, type, 1, 3, 1, 0, big);
}


static uint64
flat(int type)
{
	return segment(0, 0xfffff, 1, type, 1);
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
thread_call(uint32 function, uint64 value)
{
	return _kern_generic_syscall(THREAD_SYSCALLS, function, &value,
		sizeof(value));
}


#define READ_SEGMENT(name) \
	static inline uint16 \
	read_##name(void) \
	{ \
		uint16 selector; \
		__asm__ volatile("movw %%" #name ", %0" : "=r" (selector)); \
		return selector; \
	}
READ_SEGMENT(ds)
READ_SEGMENT(fs)
READ_SEGMENT(gs)
READ_SEGMENT(ss)


static inline uint32
read_gs_dword(void)
{
	uint32 value;
	__asm__ volatile("movl %%gs:0, %0" : "=r" (value));
	return value;
}


/*!	Gives 64-bit code its segment state back after code that loaded others:
	DS and ES 0, FS the TLS, GS 0 with base 0. Only raw syscalls before the
	TLS works again.
*/
static inline void
restore_segments(void)
{
	__asm__ volatile("movw %0, %%ds; movw %0, %%es" : : "r" ((uint16)0));
	thread_call(THREAD_SET_FS_BASE, 0);
	thread_call(THREAD_SET_GS_BASE, 0);
}


//	#pragma mark - signals


enum {
	FAULT_RESUME = 1,		// skip the load in low_fault32
	FAULT_REDIRECT,			// return to 64-bit code instead
};
static int32 sFaultMode;

// what the handler saw of low_fault32
static ucontext_t sFaultContext;
static int32 sFaultSignal;


static void
fault_handler(int number, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	struct fpu_state* state = &context->uc_mcontext.fpu.fp_fxsave;

	if (sFaultMode == 0) {
		printf("  FAIL: signal %d at rip %#lx, cs %#x\n", number,
			context->uc_mcontext.rip, state->cs);
		_exit(4);
	}

	sFaultSignal = number;
	sFaultContext = *context;
	if (sFaultMode == FAULT_RESUME) {
		context->uc_mcontext.rip += 5;
		context->uc_mcontext.rax = 0x600d;
	} else {
		context->uc_mcontext.rip = low(low_back64);
		context->uc_mcontext.rsp += 8;
		context->uc_mcontext.rax = 0xbac4;
		state->cs = USER_CODE_SELECTOR;
		state->ss = USER_DATA_SELECTOR;
		state->ds = state->es = state->fs = state->gs = 0;
	}
	sFaultMode = 0;
}


static void
install_handlers(void)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = fault_handler;
	action.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
}


//	#pragma mark - tests


static void
setup_entries(void)
{
	*marker(0) = 0x5e600001;
	*marker(1) = 0x5e600002;
	CHECK(set_ldt(E_FLAT, flat(0x2)) == B_OK
		&& set_ldt(E_FLAT2, flat(0x2)) == B_OK
		&& set_ldt(E_FSDATA, segment((uint32)(addr_t)marker(1), 63, 0, 0x2,
			1)) == B_OK
		&& set_ldt(E_GSDATA, segment((uint32)(addr_t)marker(0), 63, 0, 0x2,
			1)) == B_OK, "setting the entries");
}


struct fault_results {
	uint32	eax;
	uint16	ss, ds, es, fs, gs, cs;
	uint32	gsValue;
	uint32	fsValue;
} __attribute__((packed));


/*!	Runs low_fault32 in code segment \a cs with stack segment \a ss, DS and
	ES flat segments of the LDT, FS one based at marker(1), and \a gs, which
	must be based at marker(0).
*/
static void
test_signals(uint16 cs, uint16 ss, uint16 gs)
{
	printf("signals: the context holds the segments of 32-bit code (CS %#x,"
		" SS %#x)\n", cs, ss);

	struct fault_results* results
		= (struct fault_results*)(sLow + B_PAGE_SIZE - 64);
	memset(results, 0, sizeof(*results));
	struct far_pointer target = far_pointer(low_fault32, cs);
	const uint16 ds = LDT_SELECTOR(E_FLAT), es = LDT_SELECTOR(E_FLAT2),
		fs = LDT_SELECTOR(E_FSDATA);

	sFaultMode = FAULT_RESUME;
	uint32 result = sEnter(stack_top(0), &target, ((uint32)ds << 16) | ss,
		((uint32)fs << 16) | es, gs, (uint32)(addr_t)results);
	uint16 ssAfter = read_ss();
	restore_segments();

	struct fpu_state* state = &sFaultContext.uc_mcontext.fpu.fp_fxsave;
	CHECK(sFaultMode == 0 && sFaultSignal == SIGSEGV, "signal %" B_PRId32,
		sFaultSignal);
	CHECK(state->cs == cs && state->ss == ss && state->ds == ds
		&& state->es == es && state->fs == fs && state->gs == gs,
		"the context holds CS %#x, SS %#x, DS %#x, ES %#x, FS %#x, GS %#x",
		state->cs, state->ss, state->ds, state->es, state->fs, state->gs);
	CHECK(state->trap_number == 14 && state->fault_address == FAULT_ADDRESS
		&& sFaultContext.uc_mcontext.rip == low(low_fault32_load),
		"trap %d at %#lx, address %#lx", state->trap_number,
		sFaultContext.uc_mcontext.rip, state->fault_address);

	printf("sigreturn: back into 32-bit code with its segments\n");
	CHECK(results->eax == 0x600d && result == *marker(1), "the code went on"
		" with EAX %#" B_PRIx32 ", returned %#" B_PRIx32, results->eax,
		result);
	CHECK(results->cs == cs && results->ss == ss && results->ds == ds
		&& results->es == es && results->fs == fs && results->gs == gs,
		"after the handler CS %#x, SS %#x, DS %#x, ES %#x, FS %#x, GS %#x",
		results->cs, results->ss, results->ds, results->es, results->fs,
		results->gs);
	CHECK(results->gsValue == *marker(0) && results->fsValue == *marker(1),
		"%%gs:0 %#" B_PRIx32 ", %%fs:0 %#" B_PRIx32 " after the handler",
		results->gsValue, results->fsValue);
	CHECK(ssAfter == ss, "64-bit code came back with SS %#x", ssAfter);

	printf("sigreturn: from 32-bit code to 64-bit code\n");
	memset(results, 0, sizeof(*results));
	sFaultMode = FAULT_REDIRECT;
	result = sEnter(stack_top(0), &target, ((uint32)ds << 16) | ss,
		((uint32)fs << 16) | es, gs, (uint32)(addr_t)results);
	uint16 dsAfter = read_ds(), fsAfter = read_fs(), gsAfter = read_gs();
	ssAfter = read_ss();
	restore_segments();
	CHECK(sFaultMode == 0 && result == 0xbac4 && results->eax == 0,
		"returned %#" B_PRIx32, result);
	// The context's DS, ES and GS of 0 keep the handler's: its DS is the one
	// of the 32-bit code, its GS 0.
	CHECK(dsAfter == ds && fsAfter == 0 && gsAfter == 0
		&& ssAfter == USER_DATA_SELECTOR, "64-bit code got DS %#x, FS %#x,"
		" GS %#x, SS %#x", dsAfter, fsAfter, gsAfter, ssAfter);
}


// A context sigreturn must refuse: sBad->selector at sBad->offset in
// fpu_state, and RIP sBad->rip unless 0.
struct bad_context {
	const char*	what;
	size_t		offset;
	uint16		selector;
	uint64		rip;
};
static const struct bad_context* sBad;
static volatile int32 sBadHandled;

#define AT(field)	offsetof(struct fpu_state, field)


static void
bad_context_handler(int number, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	*(uint16*)((uint8*)&context->uc_mcontext.fpu.fp_fxsave + sBad->offset)
		= sBad->selector;
	if (sBad->rip != 0)
		context->uc_mcontext.rip = sBad->rip;
	sBadHandled++;
}


static status_t
bad_context_worker(void* data)
{
	_kern_send_signal(find_thread(NULL), SIGUSR1, NULL,
		SIGNAL_FLAG_SEND_TO_THREAD);
	*(volatile bool*)data = true;
	return B_OK;
}


static void
test_bad_contexts(const struct bad_context* bad, size_t count)
{
	printf("sigreturn refuses segments userland cannot hold\n");

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = bad_context_handler;
	action.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &action, NULL);

	for (size_t i = 0; i < count; i++) {
		sBad = &bad[i];
		sBadHandled = 0;
		volatile bool returned = false;
		thread_id thread = spawn_thread(bad_context_worker, "ldt bad context",
			B_NORMAL_PRIORITY, (void*)&returned);
		resume_thread(thread);
		status_t result;
		wait_for_thread(thread, &result);
		CHECK(sBadHandled == 1 && !returned, "%s was accepted", bad[i].what);
	}

	signal(SIGUSR1, SIG_DFL);
}


static const struct bad_context kBadDataSelectors[] = {
	{ "DS of an entry never set", AT(ds), LDT_SELECTOR(E_UNSET), 0 },
	{ "ES of the kernel's data segment", AT(es), KERNEL_DATA_SELECTOR, 0 },
	{ "GS of an entry never set", AT(gs), LDT_SELECTOR(E_UNSET), 0 },
	{ "GS of the kernel's data segment", AT(gs), KERNEL_DATA_SELECTOR, 0 },
};


struct gs_args {
	int		index;
	int32	mismatches;
};


static status_t
gs_worker(void* data)
{
	struct gs_args* args = (struct gs_args*)data;
	uint16 selector = LDT_SELECTOR(E_GS(args->index));
	uint32 expected = *marker(2 + args->index);
	int32 mismatches = 0;

	__asm__ volatile("movw %0, %%gs" : : "r" (selector));
	for (int i = 0; i < GS_ROUNDS; i++) {
		_kern_thread_yield();
		if (read_gs() != selector || read_gs_dword() != expected)
			mismatches++;
	}

	// THREAD_SET_GS_BASE sets the selector to 0.
	thread_call(THREAD_SET_GS_BASE, 0x12340000);
	uint64 base = 0;
	_kern_generic_syscall(THREAD_SYSCALLS, THREAD_GET_GS_BASE, &base,
		sizeof(base));
	if (read_gs() != 0 || base != 0x12340000)
		mismatches += 1000000;
	thread_call(THREAD_SET_GS_BASE, 0);

	args->mismatches = mismatches;
	return B_OK;
}


static void
test_gs(int cpuCount)
{
	int count = 2 * cpuCount;
	if (count > MAX_THREADS)
		count = MAX_THREADS;
	printf("context switches: GS of the LDT in %d threads\n", count);

	struct gs_args args[MAX_THREADS];
	thread_id threads[MAX_THREADS];
	for (int i = 0; i < count; i++) {
		*marker(2 + i) = 0x65000000 + i;
		CHECK(set_ldt(E_GS(i), segment((uint32)(addr_t)marker(2 + i), 63, 0,
			0x2, 1)) == B_OK, "entry %d", i);
		args[i].index = i;
		args[i].mismatches = -1;
		threads[i] = spawn_thread(gs_worker, "ldt gs", B_NORMAL_PRIORITY,
			&args[i]);
	}
	for (int i = 0; i < count; i++)
		resume_thread(threads[i]);
	for (int i = 0; i < count; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
		CHECK(args[i].mismatches == 0, "thread %d: %" B_PRId32 " mismatches"
			" (1000000: THREAD_SET_GS_BASE)", i, args[i].mismatches);
	}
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


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	sLow = (uint8*)create_low_area("ldt test data",
		B_PAGE_SIZE + (MAX_THREADS + 1) * STACK_SIZE);
	sCode = (uint8*)create_low_area("ldt test code", B_PAGE_SIZE);
	if (sLow == NULL || sCode == NULL) {
		printf("no free addresses below 4 GB\n");
		return 1;
	}
	memcpy(sCode, low_start, low_end - low_start);
	set_area_protection(area_for(sCode), B_READ_AREA | B_EXECUTE_AREA);
	sEnter = (enter_function)sCode;

	system_info info;
	get_system_info(&info);
	install_handlers();

	setup_entries();
	test_signals(USER32_CODE_SELECTOR, USER_DATA_SELECTOR,
		LDT_SELECTOR(E_GSDATA));
	test_bad_contexts(kBadDataSelectors,
		sizeof(kBadDataSelectors) / sizeof(kBadDataSelectors[0]));
	test_gs(info.cpu_count);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
