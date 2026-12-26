/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_ldt_test: 16- and 32-bit code with segments of the team's
	local descriptor table in every segment register, as an emulator such as
	Neo98 needs to run Windows code natively.

	- the descriptors THREAD_SET_LDT_ENTRY accepts and refuses
	- 32-bit code entered from 64-bit code with a far call and a far jump,
	  returning with a far return to the 64-bit user code segment
	- 16-bit code
	- read-only, expand-down and 16-bit read-only data segments
	- a SIGSEGV handler sees the CS, SS, DS, ES, FS and GS of the 32-bit code
	  it interrupted, and returns to it with its segments and their bases,
	  or to 64-bit code instead
	- sigreturn refuses selectors userland cannot hold
	- a cleared entry is all zeros, as on Linux: LSL, LAR, VERR and VERW
	  fail on it, and a thread that holds its selector in DS, ES, FS and GS
	  gets the null selector at a context switch or sigreturn
	- GS selectors of the LDT survive context switches
	- entries rewritten to other kinds while threads on all CPUs hold them in
	  CS, SS, DS, ES, FS and GS: the kernel must not panic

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
#define E_CODE32		10	// flat, readable
#define E_CODE32_XO		11	// flat, execute-only
#define E_CODE16		12	// base: the 16-bit code
#define E_STACK			13	// flat, writable
#define E_FLAT			14	// flat, writable
#define E_FLAT2			15	// flat, writable
#define E_RODATA		16	// base: marker(0), read-only
#define E_EXPDOWN		17	// expand-down, reaches marker(0) at 0x1000
#define E_RO16			18	// 16-bit, base: marker(0), read-only
#define E_FSDATA		19	// base: marker(1), writable
#define E_RACE_CODE		20
#define E_RACE_DATA		21
#define E_RACE_STACK	22
#define E_GSDATA		23	// base: marker(0), writable
#define E_HELD			24	// set and cleared while a thread holds it
#define E_GS(i)			(32 + (i))
#define E_TEST			100
#define E_UNSET			101

#define MAX_THREADS		32
#define STACK_SIZE		(64 * 1024)
#define GS_ROUNDS		20000
#define RACE_SECONDS	10
#define RACE_SPIN		200000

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
	32-bit far return to USER_CODE_SELECTOR. enter_jump() is the same, but
	jumps far with ESI = the 64-bit code to return to. A signal handler can
	redirect the 32-bit code to "back64" with RSP 8 above its ESP at entry.
*/
#define LOW_SYMBOLS "low_start, low_end, low_back64, low_fault32, " \
	"low_fault32_load, low_enter_jump, low_call32, low_jump32, low_code16, " \
	"low_read32, low_write32, low_race32, low_race32_spin, " \
	"low_race32_spin_end"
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
	"	jmp low_back64\n"
"low_enter_jump:\n"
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
	"	leaq low_back64(%rip), %rsi\n"
	"	ljmp *(%r10)\n"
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
	// (a * 3) & 0xffff | CS << 16
"low_call32:\n"
	"	leal (%eax,%eax,2), %eax\n"
	"	movzwl %ax, %eax\n"
	"	movw %cs, %bx\n"
	"	movzwl %bx, %ebx\n"
	"	shll $16, %ebx\n"
	"	orl %ebx, %eax\n"
	"	lret\n"
	// a + 0x3232 | CS << 16, back through ESI
"low_jump32:\n"
	"	addl $0x3232, %eax\n"
	"	movzwl %ax, %eax\n"
	"	movw %cs, %bx\n"
	"	movzwl %bx, %ebx\n"
	"	shll $16, %ebx\n"
	"	orl %ebx, %eax\n"
	"	pushl $0x2b\n"
	"	pushl %esi\n"
	"	lret\n"
	// 16-bit code, its segment based here: AX = 0x1600 + the offset of 1:
	// in the segment, which a 16-bit near call pushes
	".code16\n"
"low_code16:\n"
	"	call 1f\n"
"1:\n"
	"	popw %bx\n"
	"	movw $0x1600, %ax\n"
	"	addw %bx, %ax\n"
	"	lretl\n"
"low_code16_end:\n"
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
	// %es:b with ES = a
"low_read32:\n"
	"	movw %ax, %es\n"
	"	movl %es:(%ebx), %eax\n"
	"	lret\n"
	// %es:b = c with ES = a
"low_write32:\n"
	"	movw %ax, %es\n"
	"	movl %ecx, %es:(%ebx)\n"
	"	xorl %eax, %eax\n"
	"	lret\n"
	// SS = a & 0xffff, DS = ES = FS = GS = a >> 16, then spins d times
"low_race32:\n"
	"	movw %ax, %ss\n"
	"	shrl $16, %eax\n"
	"	movw %ax, %ds\n"
	"	movw %ax, %es\n"
	"	movw %ax, %fs\n"
	"	movw %ax, %gs\n"
"low_race32_spin:\n"
	"	decl %edx\n"
	"	jnz low_race32_spin\n"
"low_race32_spin_end:\n"
	"	lret\n"
	".code64\n"
"low_end:\n"
	".popsection\n"
);

extern const uint8 low_start[], low_end[], low_back64[], low_fault32[],
	low_fault32_load[], low_enter_jump[], low_call32[], low_jump32[],
	low_code16[], low_read32[], low_write32[], low_race32[],
	low_race32_spin[], low_race32_spin_end[];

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
static enter_function sEnterJump;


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
READ_SEGMENT(es)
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


// A fault in a thread with tCatch set returns there.
static __thread sigjmp_buf* tCatch;

static int32 sBadIrets;
	// faults at the spin loop of low_race32, which only IRET can raise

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

	if (tCatch != NULL) {
		if (state->trap_number == 13
			&& context->uc_mcontext.rip >= low(low_race32_spin)
			&& context->uc_mcontext.rip < low(low_race32_spin_end)) {
			atomic_add(&sBadIrets, 1);
		}
		siglongjmp(*tCatch, 1);
	}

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


//!	Calls \a target with tCatch set. Returns false if it faulted.
static bool
try_enter(const struct far_pointer* target, uint32 a, uint32 b, uint32 c,
	uint32* _result)
{
	sigjmp_buf catcher;
	if (sigsetjmp(catcher, 1) != 0) {
		restore_segments();
		tCatch = NULL;
		return false;
	}
	tCatch = &catcher;
	uint32 result = sEnter(stack_top(0), target, a, b, c, 0);
	restore_segments();
	tCatch = NULL;
	if (_result != NULL)
		*_result = result;
	return true;
}


//	#pragma mark - tests


static void
test_calls(void)
{
	printf("THREAD_SET_LDT_ENTRY accepts and refuses\n");

	uint32 base = (uint32)(addr_t)marker(0);
	static const struct {
		const char*	what;
		int			type, s, dpl, present, longMode, big;
		bool		accepted;
	} kDescriptors[] = {
		{ "32-bit readable code", 0xa, 1, 3, 1, 0, 1, true },
		{ "32-bit execute-only code", 0x8, 1, 3, 1, 0, 1, true },
		{ "16-bit readable code", 0xa, 1, 3, 1, 0, 0, true },
		{ "16-bit execute-only code, accessed", 0x9, 1, 3, 1, 0, 0, true },
		{ "32-bit read-only data", 0x0, 1, 3, 1, 0, 1, true },
		{ "32-bit expand-down data", 0x6, 1, 3, 1, 0, 1, true },
		{ "32-bit expand-down read-only data", 0x4, 1, 3, 1, 0, 1, true },
		{ "16-bit read-only data", 0x0, 1, 3, 1, 0, 0, true },
		{ "16-bit expand-down read-only data", 0x5, 1, 3, 1, 0, 0, true },
		{ "16-bit writable data", 0x2, 1, 3, 1, 0, 0, false },
		{ "16-bit expand-down writable data", 0x6, 1, 3, 1, 0, 0, false },
		{ "DPL 0 code", 0xa, 1, 0, 1, 0, 1, false },
		{ "DPL 1 data", 0x2, 1, 1, 1, 0, 1, false },
		{ "conforming code", 0xe, 1, 3, 1, 0, 1, false },
		{ "conforming execute-only code", 0xc, 1, 3, 1, 0, 1, false },
		{ "64-bit code", 0xa, 1, 3, 1, 1, 0, false },
		{ "code not present", 0xa, 1, 3, 0, 0, 1, false },
		{ "a call gate", 0xc, 0, 3, 1, 0, 0, false },
	};
	for (size_t i = 0; i < sizeof(kDescriptors) / sizeof(kDescriptors[0]);
			i++) {
		uint64 descriptor = make_descriptor(base, 63, 0, kDescriptors[i].type,
			kDescriptors[i].s, kDescriptors[i].dpl, kDescriptors[i].present,
			kDescriptors[i].longMode, kDescriptors[i].big);
		status_t status = set_ldt(E_TEST, descriptor);
		CHECK(status == (kDescriptors[i].accepted ? B_OK : B_BAD_VALUE),
			"%s: %s", kDescriptors[i].what, strerror(status));
	}

	// A base and limit reaching up to 4 GB.
	CHECK(set_ldt(E_TEST, segment(0xfffff000, 0xfffff, 1, 0xa, 1)) == B_OK,
		"code up to 4 GB");
	CHECK(set_ldt(E_TEST, 0) == B_OK, "clearing");
}


static void
setup_entries(void)
{
	*marker(0) = 0x5e600001;
	*marker(1) = 0x5e600002;
	uint32 base = (uint32)(addr_t)marker(0);
	CHECK(set_ldt(E_CODE32, flat(0xa)) == B_OK
		&& set_ldt(E_CODE32_XO, flat(0x8)) == B_OK
		&& set_ldt(E_CODE16, segment(low(low_code16), 0xffff, 0, 0xa, 0))
			== B_OK
		&& set_ldt(E_STACK, flat(0x2)) == B_OK
		&& set_ldt(E_RODATA, segment(base, 63, 0, 0x0, 1)) == B_OK
		&& set_ldt(E_EXPDOWN, segment(base - 0x1000, 0xfff, 0, 0x6, 1))
			== B_OK
		&& set_ldt(E_RO16, segment(base, 63, 0, 0x0, 0)) == B_OK
		&& set_ldt(E_FLAT, flat(0x2)) == B_OK
		&& set_ldt(E_FLAT2, flat(0x2)) == B_OK
		&& set_ldt(E_FSDATA, segment((uint32)(addr_t)marker(1), 63, 0, 0x2,
			1)) == B_OK
		&& set_ldt(E_GSDATA, segment((uint32)(addr_t)marker(0), 63, 0, 0x2,
			1)) == B_OK, "setting the entries");
}


static void
test_far_calls(void)
{
	printf("32-bit code: far call and far jump from 64-bit code, far return"
		" to it\n");

	struct far_pointer target = far_pointer(low_call32, LDT_SELECTOR(E_CODE32));
	uint32 result = sEnter(stack_top(0), &target, 0x1111, 0, 0, 0);
	CHECK(result == (0x3333 | ((uint32)LDT_SELECTOR(E_CODE32) << 16)),
		"far call gave %#" B_PRIx32, result);

	target = far_pointer(low_jump32, LDT_SELECTOR(E_CODE32_XO));
	result = sEnterJump(stack_top(0), &target, 0x10, 0, 0, 0);
	CHECK(result == (0x3242 | ((uint32)LDT_SELECTOR(E_CODE32_XO) << 16)),
		"far jump to execute-only code gave %#" B_PRIx32, result);

	printf("16-bit code\n");
	target.offset = 0;
	target.selector = LDT_SELECTOR(E_CODE16);
	result = sEnter(stack_top(0), &target, 0, 0, 0, 0);
	CHECK((result & 0xffff) == 0x1603, "16-bit code gave %#" B_PRIx32,
		result);
}


static void
test_data_segments(void)
{
	printf("read-only, expand-down and 16-bit read-only data\n");

	struct far_pointer read = far_pointer(low_read32, LDT_SELECTOR(E_CODE32));
	struct far_pointer write = far_pointer(low_write32, LDT_SELECTOR(E_CODE32));
	uint32 value = 0;

	CHECK(try_enter(&read, LDT_SELECTOR(E_RODATA), 0, 0, &value)
		&& value == *marker(0), "reading read-only data gave %#" B_PRIx32,
		value);
	CHECK(!try_enter(&write, LDT_SELECTOR(E_RODATA), 0, 1, NULL),
		"read-only data could be written");
	CHECK(!try_enter(&read, LDT_SELECTOR(E_RODATA), 64, 0, NULL),
		"read-only data could be read past its limit");

	value = 0;
	CHECK(try_enter(&read, LDT_SELECTOR(E_EXPDOWN), 0x1000, 0, &value)
		&& value == *marker(0), "expand-down data at its lowest offset gave"
		" %#" B_PRIx32, value);
	CHECK(!try_enter(&read, LDT_SELECTOR(E_EXPDOWN), 0xff0, 0, NULL),
		"expand-down data could be read below its lowest offset");
	CHECK(try_enter(&write, LDT_SELECTOR(E_EXPDOWN), 0x1004, 0x77, NULL)
		&& marker(0)[1] == 0x77, "expand-down data could not be written");

	value = 0;
	CHECK(try_enter(&read, LDT_SELECTOR(E_RO16), 0, 0, &value)
		&& value == *marker(0), "16-bit read-only data gave %#" B_PRIx32,
		value);
	CHECK(!try_enter(&write, LDT_SELECTOR(E_RO16), 0, 1, NULL),
		"16-bit read-only data could be written");

	// Execute-only code cannot be read, readable code can.
	CHECK(!try_enter(&read, LDT_SELECTOR(E_CODE32_XO), 0, 0, NULL),
		"execute-only code could be loaded into ES");
	value = 0;
	CHECK(try_enter(&read, LDT_SELECTOR(E_CODE32), low(low_call32), 0, &value)
		&& value == *(const uint32*)low_call32, "readable code gave %#"
		B_PRIx32, value);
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
	{ "ES of the kernel's data segment", AT(es), KERNEL_DATA_SELECTOR, 0 },
	{ "GS of the kernel's data segment", AT(gs), KERNEL_DATA_SELECTOR, 0 },
};

static const struct bad_context kBadSegments[] = {
	{ "CS of a data entry", AT(cs), LDT_SELECTOR(E_FLAT), 0 },
	{ "CS of a code entry with RPL 0", AT(cs), LDT_SELECTOR(E_CODE32) & ~3,
		0 },
	{ "RIP past the limit of 16-bit code", AT(cs), LDT_SELECTOR(E_CODE16),
		0x10000 },
	{ "SS of read-only data", AT(ss), LDT_SELECTOR(E_RODATA), 0 },
	{ "SS of code", AT(ss), LDT_SELECTOR(E_CODE32), 0 },
};


//!	Bits 0-3: whether LSL, LAR, VERR and VERW succeed on \a selector.
static int
selector_checks(uint16 selector, uint32* _limit)
{
	uint32 limit = 0, rights = 0;
	uint8 lsl, lar, verr, verw;
	__asm__ volatile("lsl %2, %0; setz %1" : "+r" (limit), "=q" (lsl)
		: "r" ((uint32)selector) : "cc");
	__asm__ volatile("lar %2, %0; setz %1" : "+r" (rights), "=q" (lar)
		: "r" ((uint32)selector) : "cc");
	__asm__ volatile("verr %w1; setz %0" : "=q" (verr) : "r" (selector)
		: "cc");
	__asm__ volatile("verw %w1; setz %0" : "=q" (verw) : "r" (selector)
		: "cc");
	if (_limit != NULL)
		*_limit = limit;
	return lsl | (lar << 1) | (verr << 2) | (verw << 3);
}


static inline uint64
read_fs_qword(void)
{
	uint64 value;
	__asm__ volatile("movq %%fs:0, %0" : "=r" (value));
	return value;
}


enum {
	HELD_SWITCH,		// the thread sleeps: a context switch
	HELD_SIGNAL,		// a signal, the handler returns the context as it is
	HELD_SIGNAL_UNSET,	// the handler puts an entry never set in the context
};

#define HELD_ROUNDS		20

struct held_args {
	int			mode;
	thread_id	thread;
	int32		reached;
		// rounds in which the thread still held the selector when it slept
		// or got the signal
	int32		notNull;
		// rounds after which a register was not the null selector
	int32		badFSBase;
		// rounds after which %fs:0 was not the TLS
	int32		handled;
	bool		returned;
};

static struct held_args* sHeld;
static volatile uint16 sHeldContext[4];


static void
held_handler(int number, siginfo_t* info, void* _context)
{
	struct fpu_state* state
		= &((ucontext_t*)_context)->uc_mcontext.fpu.fp_fxsave;
	sHeldContext[0] = state->ds;
	sHeldContext[1] = state->es;
	sHeldContext[2] = state->fs;
	sHeldContext[3] = state->gs;
	if (sHeld->mode == HELD_SIGNAL_UNSET)
		state->ds = state->es = state->fs = state->gs = LDT_SELECTOR(E_UNSET);
	sHeld->handled++;
}


/*!	Loads DS, ES, FS and GS with the selector of E_HELD, clears the entry,
	and then sleeps or raises a signal at itself. The kernel's loads of the
	selector must give the null selector, with the TLS in FS. Only raw
	syscalls while the selector is loaded.
*/
static status_t
held_worker(void* data)
{
	struct held_args* args = (struct held_args*)data;
	const uint16 selector = LDT_SELECTOR(E_HELD);
	const uint64 tls = read_fs_qword();

	for (int i = 0; i < HELD_ROUNDS; i++) {
		set_ldt(E_HELD, segment((uint32)(addr_t)marker(0), 63, 0, 0x2, 1));
		__asm__ volatile("movw %0, %%ds; movw %0, %%es; movw %0, %%fs;"
			" movw %0, %%gs" : : "r" (selector));
		set_ldt(E_HELD, 0);

		bool held = read_ds() == selector && read_es() == selector
			&& read_fs() == selector && read_gs() == selector;
		sHeldContext[0] = sHeldContext[1] = sHeldContext[2]
			= sHeldContext[3] = 0xffff;
		if (args->mode == HELD_SWITCH) {
			_kern_snooze_etc(1000, B_SYSTEM_TIMEBASE, B_RELATIVE_TIMEOUT,
				NULL);
		} else {
			_kern_send_signal(args->thread, SIGUSR1, NULL,
				SIGNAL_FLAG_SEND_TO_THREAD);
			if (args->mode == HELD_SIGNAL) {
				held = held && sHeldContext[0] == selector
					&& sHeldContext[1] == selector
					&& sHeldContext[2] == selector
					&& sHeldContext[3] == selector;
			}
		}

		uint16 fs = read_fs();
		if (read_ds() != 0 || read_es() != 0 || fs != 0 || read_gs() != 0)
			args->notNull++;
		if (fs == 0 && read_fs_qword() != tls)
			args->badFSBase++;
		restore_segments();
		if (held)
			args->reached++;
	}
	args->returned = true;
	return B_OK;
}


static void
test_cleared(void)
{
	printf("a cleared entry: LSL, LAR, VERR and VERW fail on it\n");

	uint32 limit = 0;
	CHECK(set_ldt(E_TEST, segment((uint32)(addr_t)marker(0), 63, 0, 0x2, 1))
		== B_OK, "setting the entry");
	int checks = selector_checks(LDT_SELECTOR(E_TEST), &limit);
	CHECK(checks == 0xf && limit == 63, "on the entry set, LSL, LAR, VERR,"
		" VERW gave %#x, limit %#" B_PRIx32, checks, limit);
	CHECK(set_ldt(E_TEST, 0) == B_OK, "clearing the entry");
	checks = selector_checks(LDT_SELECTOR(E_TEST), NULL);
	CHECK(checks == 0, "on the cleared entry, LSL, LAR, VERR, VERW gave %#x",
		checks);
	checks = selector_checks(LDT_SELECTOR(E_UNSET), NULL);
	CHECK(checks == 0, "on an entry never set, LSL, LAR, VERR, VERW gave %#x",
		checks);
	CHECK(set_ldt(E_TEST, flat(0xa)) == B_OK && set_ldt(E_TEST, 0) == B_OK
		&& selector_checks(LDT_SELECTOR(E_TEST), NULL) == 0,
		"a cleared code entry still answers");

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = held_handler;
	action.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &action, NULL);

	static const char* const kModes[] = {
		"a context switch",
		"a signal and sigreturn",
		"sigreturn with an entry never set in the context",
	};
	for (int mode = HELD_SWITCH; mode <= HELD_SIGNAL_UNSET; mode++) {
		printf("a cleared entry in DS, ES, FS and GS over %s\n",
			kModes[mode]);
		struct held_args args = { mode, -1, 0, 0, 0, 0, false };
		sHeld = &args;
		args.thread = spawn_thread(held_worker, "ldt held", B_NORMAL_PRIORITY,
			&args);
		resume_thread(args.thread);
		status_t result;
		wait_for_thread(args.thread, &result);

		CHECK(args.returned, "the thread was killed");
		CHECK(mode == HELD_SWITCH || args.handled == HELD_ROUNDS,
			"%" B_PRId32 " of %d signals handled", args.handled, HELD_ROUNDS);
		CHECK(args.notNull == 0, "%" B_PRId32 " of %d times a register was not"
			" 0 after it", args.notNull, HELD_ROUNDS);
		CHECK(args.badFSBase == 0, "%" B_PRId32 " of %d times FS had no TLS"
			" after it", args.badFSBase, HELD_ROUNDS);
		CHECK(args.reached > 0, "the thread never held the cleared selector"
			" over it: the test did not reach the case");
		printf("  held over it %" B_PRId32 " of %d times\n", args.reached,
			HELD_ROUNDS);
	}

	signal(SIGUSR1, SIG_DFL);
}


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


static volatile int32 sRaceStop;

struct race_args {
	int		index;
	int32	rounds;
	int32	faults;
	int32	nullAfterSwitch;
};


/*!	Holds the race entries in its segment registers until told to stop:
	even threads in 32-bit code with CS, SS, DS, ES, FS and GS of them,
	odd ones in 64-bit code with DS, ES, FS and GS of them over a yield.
	Whatever faults returns to the loop.
*/
static status_t
race_worker(void* data)
{
	struct race_args* args = (struct race_args*)data;
	struct far_pointer target = far_pointer(low_race32, LDT_SELECTOR(E_RACE_CODE));
	const uint16 dataSelector = LDT_SELECTOR(E_RACE_DATA);
	const uint32 stackTop = stack_top(args->index);

	while (sRaceStop == 0) {
		sigjmp_buf catcher;
		if (sigsetjmp(catcher, 1) == 0) {
			tCatch = &catcher;
			if ((args->index & 1) == 0) {
				sEnter(stackTop, &target, ((uint32)dataSelector << 16)
					| LDT_SELECTOR(E_RACE_STACK), 0, 0, RACE_SPIN);
				restore_segments();
			} else {
				__asm__ volatile("movw %0, %%ds; movw %0, %%es; movw %0, %%fs;"
					" movw %0, %%gs" : : "r" (dataSelector));
				_kern_thread_yield();
				uint16 selector = read_ds();
				restore_segments();
				if (selector == 0)
					args->nullAfterSwitch++;
			}
		} else {
			restore_segments();
			args->faults++;
		}
		tCatch = NULL;
		args->rounds++;
	}
	return B_OK;
}


static void
test_race(int cpuCount)
{
	int count = 2 * cpuCount;
	if (count > MAX_THREADS)
		count = MAX_THREADS;
	printf("entries rewritten while %d threads hold them, %d s\n", count,
		RACE_SECONDS);

	const uint64 kCode[] = { flat(0xa), flat(0x2), flat(0x8), flat(0x0) };
	const uint64 kData[] = { flat(0x2), flat(0x8), flat(0xa), flat(0x0),
		0 };
	const uint64 kStack[] = { flat(0x2), flat(0x0), flat(0x8), flat(0x2),
		flat(0x6) };
	set_ldt(E_RACE_CODE, kCode[0]);
	set_ldt(E_RACE_DATA, kData[0]);
	set_ldt(E_RACE_STACK, kStack[0]);

	sRaceStop = 0;
	sBadIrets = 0;
	struct race_args args[MAX_THREADS];
	thread_id threads[MAX_THREADS];
	for (int i = 0; i < count; i++) {
		args[i] = (struct race_args){ i, 0, 0, 0 };
		threads[i] = spawn_thread(race_worker, "ldt race", B_NORMAL_PRIORITY,
			&args[i]);
		resume_thread(threads[i]);
	}

	// The entries change in bursts, with pauses for the threads to get
	// going with good ones again.
	int64 changes = 0;
	bigtime_t end = system_time() + RACE_SECONDS * 1000000LL;
	for (uint32 i = 0; system_time() < end; i++) {
		CHECK(set_ldt(E_RACE_CODE, kCode[i % 4]) == B_OK
			&& set_ldt(E_RACE_DATA, kData[(i / 3) % 5]) == B_OK
			&& set_ldt(E_RACE_STACK, kStack[(i / 7) % 5]) == B_OK,
			"rewriting the entries");
		changes += 3;
		if (i % 64 == 63) {
			set_ldt(E_RACE_CODE, kCode[0]);
			set_ldt(E_RACE_DATA, kData[0]);
			set_ldt(E_RACE_STACK, kStack[0]);
			snooze(2000);
		}
	}
	set_ldt(E_RACE_CODE, kCode[0]);
	set_ldt(E_RACE_DATA, kData[0]);
	set_ldt(E_RACE_STACK, kStack[0]);
	sRaceStop = 1;

	int64 rounds = 0, faults = 0, nulls = 0;
	for (int i = 0; i < count; i++) {
		status_t result = B_ERROR;
		CHECK(wait_for_thread(threads[i], &result) == B_OK && result == B_OK,
			"thread %d did not finish", i);
		rounds += args[i].rounds;
		faults += args[i].faults;
		nulls += args[i].nullAfterSwitch;
	}
	printf("  %" B_PRId64 " changes; %" B_PRId64 " rounds, %" B_PRId64
		" faults, %" B_PRId32 " of them IRET to 32-bit code; %" B_PRId64
		" selectors the kernel replaced with 0 at a context switch\n",
		changes, rounds, faults, sBadIrets, nulls);
	CHECK(sBadIrets > 0, "no IRET faulted: the test did not reach the case");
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
	sEnterJump = (enter_function)(addr_t)low(low_enter_jump);

	if (set_ldt(E_TEST, segment(0, 0xfffff, 1, 0xa, 1)) != B_OK) {
		printf("This kernel lacks LDT code segments; nothing to test.\n");
		return 1;
	}

	system_info info;
	get_system_info(&info);
	install_handlers();

	test_calls();
	setup_entries();
	test_far_calls();
	test_data_segments();
	test_signals(USER32_CODE_SELECTOR, USER_DATA_SELECTOR,
		LDT_SELECTOR(E_GSDATA));
	test_signals(LDT_SELECTOR(E_CODE32), LDT_SELECTOR(E_STACK),
		LDT_SELECTOR(E_RODATA));
	test_bad_contexts(kBadDataSelectors,
		sizeof(kBadDataSelectors) / sizeof(kBadDataSelectors[0]));
	test_bad_contexts(kBadSegments,
		sizeof(kBadSegments) / sizeof(kBadSegments[0]));
	test_cleared();
	test_gs(info.cpu_count);
	test_race(info.cpu_count);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
