/*
 * Copyright 2026, Ian Dumych.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_syscall_dispatch_test: syscall user dispatch on x86_64
	(THREAD_SET_SYSCALL_DISPATCH), Linux's PR_SET_SYSCALL_USER_DISPATCH.

	While a thread has it on, a syscall it makes from outside the allowed
	range raises SIGSYS instead of running, unless the selector byte allows
	it. Programs that run foreign code natively, as Neo98 runs Windows 98
	code, need that to emulate that code's system calls while their own code
	keeps making syscalls. Here, as in Neo98, the allowed range is everything
	above 4 GB, where the test and libroot are, and the "foreign" code is
	copied to a page below 4 GB.

	Run without arguments. "x86_64_syscall_dispatch_test --exec-child" is the
	half of the exec() test that runs in the new image.
*/


#include <OS.h>

#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <arch_thread_defs.h>
#include <libroot_private.h>
#include <syscalls.h>


#define USER_CODE_SELECTOR		0x2b
#define USER32_CODE_SELECTOR	0x1b
#define SYSCALL_VECTOR			99
	// the trap number of a syscall's signal context
#define GP_FAULT				13
#define INVALID_OPCODE			6
#define LOW_LIMIT				0x100000000ull
#define HANDLER_RAX				0x5a5a5a5a
#define XMM_PATTERN				0x1122334455667788ull
#define STACK_SIZE				(64 * 1024)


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


// Code copied below 4 GB. raw_syscall(number, xmm): loads XMM1 from *xmm,
// makes the syscall with the number, stores XMM1 back to *xmm and returns
// RAX. compat_run(stackTop): runs 32-bit code on the given stack that
// executes int $0x80, SYSENTER and SYSCALL, then returns.
__asm__(
	".pushsection .rodata\n"
	".hidden low_code_start, low_code_end, low_raw_syscall_end\n"
	".hidden low_compat_start, low_compat_int, low_compat_sysenter\n"
	".hidden low_compat_syscall, low_compat_done\n"
	".code64\n"
"low_code_start:\n"
	"	movdqu (%rsi), %xmm1\n"
	"	movq %rdi, %rax\n"
	"	syscall\n"
"low_raw_syscall_end:\n"
	"	movdqu %xmm1, (%rsi)\n"
	"	ret\n"
"low_compat_start:\n"
	"	pushq %rbx\n"
	"	pushq %rbp\n"
	"	pushq %r12\n"
	"	pushq %r13\n"
	"	pushq %r14\n"
	"	pushq %r15\n"
	"	movq %rsp, %rax\n"
	"	movl %edi, %esp\n"
	"	pushq %rax\n"
	"	pushq $0x1b\n"
	"	leaq 1f(%rip), %rax\n"
	"	pushq %rax\n"
	"	lretq\n"
	".code32\n"
"1:\n"
"low_compat_int:\n"
	"	int $0x80\n"
	"	movl $0x7777, %eax\n"
	"	movl %esp, %ecx\n"
"low_compat_sysenter:\n"
	"	sysenter\n"
"low_compat_syscall:\n"
	"	syscall\n"
"low_compat_done:\n"
	"	call 7f\n"
"7:\n"
	"	popl %eax\n"
	"	addl $(8f - 7b), %eax\n"
	"	pushl $0x2b\n"
	"	pushl %eax\n"
	"	lret\n"
	".code64\n"
"8:\n"
	"	movl %esp, %esp\n"
	"	popq %rsp\n"
	"	popq %r15\n"
	"	popq %r14\n"
	"	popq %r13\n"
	"	popq %r12\n"
	"	popq %rbp\n"
	"	popq %rbx\n"
	"	ret\n"
"low_code_end:\n"
	".popsection\n"
);

extern const uint8 low_code_start[], low_code_end[], low_raw_syscall_end[];
extern const uint8 low_compat_start[], low_compat_int[],
	low_compat_sysenter[], low_compat_syscall[], low_compat_done[];

typedef uint64 (*raw_syscall_function)(uint64 number, uint64* xmm);
typedef void (*compat_function)(uint32 stackTop);

static uint8* sLowCode;
static uint8* sLowStack;
static uint64 sGetTeamSyscall;

#define LOW(symbol)	(sLowCode + ((symbol) - low_code_start))


// What the handler saw, and what it shall do.
static struct {
	int			count;
	int			signo;
	int			code;
	void*		addr;
	uint64		rip;
	uint64		rax;
	uint64		rcx;
	uint16		cs;
	uint8		trap;
	uint64		error;
	uint64		xmm1;
} sSeen;


static void
handler(int signal, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	mcontext_t* m = &context->uc_mcontext;
	sSeen.count++;
	sSeen.signo = info->si_signo;
	sSeen.code = info->si_code;
	sSeen.addr = info->si_addr;
	sSeen.rip = m->rip;
	sSeen.rax = m->rax;
	sSeen.rcx = m->rcx;
	sSeen.cs = m->fpu.fp_fxsave.cs;
	sSeen.trap = m->fpu.fp_fxsave.trap_number;
	sSeen.error = m->fpu.fp_fxsave.error_code;
	memcpy(&sSeen.xmm1, m->fpu.fp_fxsave.xmm[1].value, sizeof(sSeen.xmm1));

	if (signal == SIGSYS) {
		// Emulate the syscall: give it a result, go on after it. After
		// SYSENTER, the context has the commpage address the kernel returns
		// to instead of one after the instruction.
		m->rax = HANDLER_RAX;
		if (m->fpu.fp_fxsave.cs == USER32_CODE_SELECTOR)
			m->rip = (uint64)LOW(low_compat_syscall);
	} else if (signal == SIGILL) {
		// int $0x80 (#GP) or SYSCALL (#UD) in 32-bit code: skip it
		m->rip += 2;
	}
}


static void
install_handler(int signal)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = handler;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(signal, &action, NULL);
}


static status_t
set_dispatch(uint32 mode, uint64 start, uint64 length, const void* selector)
{
	struct thread_syscall_dispatch dispatch;
	memset(&dispatch, 0, sizeof(dispatch));
	dispatch.mode = mode;
	dispatch.allowed_start = start;
	dispatch.allowed_length = length;
	dispatch.selector = (uint64)(addr_t)selector;
	return _kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_SYSCALL_DISPATCH,
		&dispatch, sizeof(dispatch));
}


//! As Neo98: everything at and above 4 GB may make syscalls.
static status_t
dispatch_above_4gb(const void* selector)
{
	return set_dispatch(THREAD_SYSCALL_DISPATCH_ON, LOW_LIMIT,
		~0ull - LOW_LIMIT, selector);
}


static status_t
dispatch_off(void)
{
	return set_dispatch(THREAD_SYSCALL_DISPATCH_OFF, 0, 0, NULL);
}


static uint64
low_syscall(uint64* xmm)
{
	uint64 dummy[2] = { 0, 0 };
	return ((raw_syscall_function)sLowCode)(sGetTeamSyscall,
		xmm != NULL ? xmm : dummy);
}


static void*
create_low_area(const char* name, size_t size)
{
	for (addr_t base = 0x40000000; base + size <= LOW_LIMIT;
			base += 0x10000000) {
		void* address = (void*)base;
		if (create_area(name, &address, B_EXACT_ADDRESS, size, B_NO_LOCK,
				B_READ_AREA | B_WRITE_AREA) >= 0) {
			return address;
		}
	}
	return NULL;
}


static bool
setup(void)
{
	// The syscall number of _kern_get_current_team(), from its stub:
	// movq $n, %rax (48 c7 c0 n).
	const uint8* stub = (const uint8*)dlsym(RTLD_DEFAULT,
		"_kern_get_current_team");
	if (stub == NULL || stub[0] != 0x48 || stub[1] != 0xc7 || stub[2] != 0xc0)
		return false;
	memcpy(&sGetTeamSyscall, stub + 3, 4);
	sGetTeamSyscall &= 0xffffffff;

	CHECK((addr_t)stub >= LOW_LIMIT && (addr_t)&setup >= LOW_LIMIT,
		"libroot (%p) or the test (%p) is below 4 GB", stub, &setup);

	sLowCode = (uint8*)create_low_area("dispatch test code", B_PAGE_SIZE);
	sLowStack = (uint8*)create_low_area("dispatch test stack", STACK_SIZE);
	if (sLowCode == NULL || sLowStack == NULL)
		return false;
	memcpy(sLowCode, low_code_start, low_code_end - low_code_start);
	set_area_protection(area_for(sLowCode), B_READ_AREA | B_EXECUTE_AREA);

	// Signals are handled on a stack of their own, also when they interrupt
	// 32-bit code.
	stack_t stack;
	stack.ss_sp = malloc(STACK_SIZE);
	stack.ss_size = STACK_SIZE;
	stack.ss_flags = 0;
	sigaltstack(&stack, NULL);
	install_handler(SIGSYS);
	return true;
}


static void
test_calls(void)
{
	printf("calls: bad arguments are refused\n");
	struct thread_syscall_dispatch dispatch;
	memset(&dispatch, 0, sizeof(dispatch));
	dispatch.mode = THREAD_SYSCALL_DISPATCH_ON;
	dispatch.reserved = 1;
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_SYSCALL_DISPATCH,
			&dispatch, sizeof(dispatch)) == B_BAD_VALUE, "reserved set");
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_SYSCALL_DISPATCH,
			&dispatch, sizeof(dispatch) - 1) == B_BAD_VALUE, "short buffer");
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_SYSCALL_DISPATCH,
			(void*)0xffffffff80000000ull, sizeof(dispatch)) == B_BAD_ADDRESS,
		"kernel buffer");
	CHECK(set_dispatch(2, 0, 0, NULL) == B_BAD_VALUE, "mode 2");
	CHECK(set_dispatch(THREAD_SYSCALL_DISPATCH_OFF, 1, 0, NULL)
		== B_BAD_VALUE, "off with a range");
	CHECK(set_dispatch(THREAD_SYSCALL_DISPATCH_ON, 0x1000, ~0ull - 0xfff,
		NULL) == B_BAD_VALUE, "range past the end");
	CHECK(set_dispatch(THREAD_SYSCALL_DISPATCH_ON, 0x1000, 0, NULL)
		== B_BAD_VALUE, "empty range");
	CHECK(set_dispatch(THREAD_SYSCALL_DISPATCH_ON, LOW_LIMIT, 1,
		(void*)0xffffffff80000000ull) == B_BAD_ADDRESS, "kernel selector");

	// Nothing was turned on.
	memset(&sSeen, 0, sizeof(sSeen));
	CHECK(low_syscall(NULL) == (uint64)getpid() && sSeen.count == 0,
		"a refused call changed something");
}


static void
test_block(void)
{
	printf("block: a syscall from below 4 GB raises SIGSYS, the handler"
		" emulates it\n");
	uint8 selector = THREAD_SYSCALL_DISPATCH_BLOCK;
	CHECK(dispatch_above_4gb(&selector) == B_OK, "turning it on failed");

	memset(&sSeen, 0, sizeof(sSeen));
	uint64 xmm[2] = { XMM_PATTERN, ~XMM_PATTERN };
	uint64 result = low_syscall(xmm);
	uint8* after = LOW(low_raw_syscall_end);
	CHECK(result == HANDLER_RAX, "result %#" B_PRIx64, result);
	CHECK(sSeen.count == 1, "%d signals", sSeen.count);
	CHECK(sSeen.signo == SIGSYS && sSeen.code == SYS_USER_DISPATCH,
		"signal %d, code %d", sSeen.signo, sSeen.code);
	CHECK(sSeen.addr == after && sSeen.rip == (uint64)after,
		"si_addr %p, rip %#" B_PRIx64 ", expected %p", sSeen.addr, sSeen.rip,
		after);
	CHECK(sSeen.rcx == (uint64)after, "rcx %#" B_PRIx64, sSeen.rcx);
	CHECK(sSeen.rax == sGetTeamSyscall, "rax %#" B_PRIx64 ", expected %#"
		B_PRIx64, sSeen.rax, sGetTeamSyscall);
	CHECK(sSeen.cs == USER_CODE_SELECTOR && sSeen.trap == SYSCALL_VECTOR,
		"cs %#x, trap %u", sSeen.cs, sSeen.trap);
	CHECK(sSeen.xmm1 == XMM_PATTERN, "the handler saw XMM1 %#" B_PRIx64,
		sSeen.xmm1);
	CHECK(xmm[0] == XMM_PATTERN && xmm[1] == ~XMM_PATTERN,
		"XMM1 after the handler %#" B_PRIx64 " %#" B_PRIx64, xmm[0], xmm[1]);

	// Many in a row, and the thread's own syscalls in between still work.
	int failures = 0;
	for (int i = 0; i < 10000; i++) {
		if (low_syscall(NULL) != HANDLER_RAX || find_thread(NULL) <= 0)
			failures++;
	}
	CHECK(failures == 0 && sSeen.count == 10001, "%d failures, %d signals",
		failures, sSeen.count);

	printf("allow: the selector byte lets it run\n");
	selector = THREAD_SYSCALL_DISPATCH_ALLOW;
	memset(&sSeen, 0, sizeof(sSeen));
	result = low_syscall(NULL);
	CHECK(result == (uint64)getpid() && sSeen.count == 0,
		"result %#" B_PRIx64 ", %d signals", result, sSeen.count);

	printf("no selector: always blocked\n");
	CHECK(dispatch_above_4gb(NULL) == B_OK, "turning it on failed");
	CHECK(low_syscall(NULL) == HANDLER_RAX && sSeen.count == 1,
		"%d signals", sSeen.count);

	// In the next two, this thread's libroot calls are outside the range:
	// the selector allows them again before the next one.
	printf("range: code inside it runs the syscall\n");
	memset(&sSeen, 0, sizeof(sSeen));
	status_t status = set_dispatch(THREAD_SYSCALL_DISPATCH_ON,
		(addr_t)sLowCode, B_PAGE_SIZE, &selector);
	selector = THREAD_SYSCALL_DISPATCH_BLOCK;
	result = low_syscall(NULL);
	selector = THREAD_SYSCALL_DISPATCH_ALLOW;
	CHECK(status == B_OK && result == (uint64)getpid() && sSeen.count == 0,
		"status %#" B_PRIx32 ", result %#" B_PRIx64 ", %d signals", status,
		result, sSeen.count);

	printf("commpage: the signal handler returns through it, outside the"
		" range\n");
	status = set_dispatch(THREAD_SYSCALL_DISPATCH_ON, (addr_t)sLowStack,
		B_PAGE_SIZE, &selector);
	selector = THREAD_SYSCALL_DISPATCH_BLOCK;
	result = low_syscall(NULL);
	selector = THREAD_SYSCALL_DISPATCH_ALLOW;
	CHECK(status == B_OK && result == HANDLER_RAX && sSeen.count == 1,
		"status %#" B_PRIx32 ", result %#" B_PRIx64 ", %d signals", status,
		result, sSeen.count);

	printf("off: syscalls run again\n");
	CHECK(dispatch_off() == B_OK, "turning it off failed");
	memset(&sSeen, 0, sizeof(sSeen));
	CHECK(low_syscall(NULL) == (uint64)getpid() && sSeen.count == 0,
		"%d signals", sSeen.count);
}


static status_t
other_thread(void* data)
{
	return low_syscall(NULL) == (uint64)getpid() ? B_OK : B_ERROR;
}


static status_t
dispatching_thread(void* data)
{
	uint8 selector = THREAD_SYSCALL_DISPATCH_BLOCK;
	if (dispatch_above_4gb(&selector) != B_OK)
		return 1;
	// A thread it starts has dispatch off, as on Linux.
	thread_id thread = spawn_thread(other_thread, "other", B_NORMAL_PRIORITY,
		NULL);
	resume_thread(thread);
	status_t status = 1;
	wait_for_thread(thread, &status);
	if (status != B_OK)
		return 2;
	int count = 0;
	for (int i = 0; i < 1000; i++) {
		if (low_syscall(NULL) == HANDLER_RAX)
			count++;
	}
	return count == 1000 ? B_OK : 3;
}


static void
test_threads(void)
{
	printf("threads: dispatch is per thread, and new threads start without"
		" it\n");
	memset(&sSeen, 0, sizeof(sSeen));
	thread_id thread = spawn_thread(dispatching_thread, "dispatching",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(thread);
	// Meanwhile, this thread's syscalls run.
	int wrong = 0;
	for (int i = 0; i < 1000; i++) {
		if (low_syscall(NULL) != (uint64)getpid())
			wrong++;
	}
	status_t status = -1;
	wait_for_thread(thread, &status);
	CHECK(status == B_OK, "the dispatching thread reported %" B_PRId32,
		status);
	CHECK(wrong == 0, "%d syscalls of the main thread did not run", wrong);
}


static int
wait_child(pid_t child, int* signal)
{
	int status = 0;
	waitpid(child, &status, 0);
	*signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}


static void
test_fork(void)
{
	printf("fork: the child starts without dispatch\n");
	uint8 selector = THREAD_SYSCALL_DISPATCH_BLOCK;
	CHECK(dispatch_above_4gb(&selector) == B_OK, "turning it on failed");
	pid_t child = fork();
	if (child == 0)
		_exit(low_syscall(NULL) == (uint64)getpid() ? 0 : 1);
	CHECK(dispatch_off() == B_OK, "turning it off failed");
	int signal;
	int code = wait_child(child, &signal);
	CHECK(code == 0, "child exit %d, signal %d", code, signal);
}


static void
test_fatal(void)
{
	printf("fatal: a bad selector byte, an unreadable selector and a"
		" blocked SIGSYS kill the team\n");
	install_handler(SIGSEGV);

	for (int kind = 0; kind < 3; kind++) {
		pid_t child = fork();
		if (child == 0) {
			static uint8 selector = 2;
			uint8* address = &selector;
			if (kind == 1) {
				address = (uint8*)create_low_area("selector", B_PAGE_SIZE);
				*address = THREAD_SYSCALL_DISPATCH_BLOCK;
			} else if (kind == 2) {
				selector = THREAD_SYSCALL_DISPATCH_BLOCK;
				sigset_t set;
				sigemptyset(&set);
				sigaddset(&set, SIGSYS);
				sigprocmask(SIG_BLOCK, &set, NULL);
			}
			if (dispatch_above_4gb(address) != B_OK)
				_exit(10);
			if (kind == 1)
				delete_area(area_for(address));
			low_syscall(NULL);
			_exit(11);
		}
		int signal;
		int code = wait_child(child, &signal);
		int expected = kind == 1 ? SIGSEGV : SIGSYS;
		CHECK(code == -1 && signal == expected, "case %d: exit %d, signal %d"
			", expected signal %d", kind, code, signal, expected);
	}
	signal(SIGSEGV, SIG_DFL);
}


static void
test_filter(void)
{
	printf("filter: works together with restrict_syscalls()\n");
	pid_t child = fork();
	if (child == 0) {
		if (restrict_syscalls(B_SYSCALL_GROUP_ALL & ~B_SYSCALL_GROUP_PROCESS)
				!= B_OK) {
			_exit(10);
		}
		static uint8 selector = THREAD_SYSCALL_DISPATCH_BLOCK;
		if (dispatch_above_4gb(&selector) != B_OK)
			_exit(11);
		memset(&sSeen, 0, sizeof(sSeen));
		if (low_syscall(NULL) != HANDLER_RAX || sSeen.count != 1)
			_exit(12);
		selector = THREAD_SYSCALL_DISPATCH_ALLOW;
		if (low_syscall(NULL) != (uint64)getpid())
			_exit(13);
		// libroot's fork() is allowed by dispatch, refused by the filter.
		if (fork() >= 0)
			_exit(14);
		_exit(0);
	}
	int signal;
	int code = wait_child(child, &signal);
	CHECK(code == 0, "child exit %d, signal %d", code, signal);
}


static void
test_compat(void)
{
	printf("compat: int $0x80, SYSENTER and SYSCALL in 32-bit code\n");
	char vendor[13];
	cpuid_info info;
	get_cpuid(&info, 0, 0);
	memcpy(vendor, info.eax_0.vendor_id, 12);
	vendor[12] = '\0';
	bool intel = strcmp(vendor, "GenuineIntel") == 0;
	bool amd = strcmp(vendor, "AuthenticAMD") == 0
		|| strcmp(vendor, "HygonGenuine") == 0;
	printf("  CPU vendor %s\n", vendor);
	if (!intel && !amd) {
		// Other vendors' SYSENTER and 32-bit SYSCALL are not known here.
		printf("  skipped: neither an Intel nor an AMD CPU\n");
		return;
	}

	install_handler(SIGILL);
	uint8 selector = THREAD_SYSCALL_DISPATCH_BLOCK;
	CHECK(dispatch_above_4gb(&selector) == B_OK, "turning it on failed");

	// All three at once; the handler records the last signal. Then
	// SYSENTER and int $0x80 alone.
	memset(&sSeen, 0, sizeof(sSeen));
	((compat_function)LOW(low_compat_start))(
		(uint32)(addr_t)(sLowStack + STACK_SIZE));
	int expectedCount = intel ? 3 : 2;
	CHECK(sSeen.count == expectedCount, "%d signals, expected %d",
		sSeen.count, expectedCount);
	if (intel) {
		// SYSCALL in 32-bit code is an invalid opcode on Intel CPUs.
		CHECK(sSeen.signo == SIGILL && sSeen.rip
				== (uint64)LOW(low_compat_syscall),
			"last signal %d at %#" B_PRIx64, sSeen.signo, sSeen.rip);
	} else {
		// On AMD CPUs it returns at once without running a syscall, and
		// SYSENTER is an invalid opcode in long mode: the last signal is
		// its SIGILL.
		CHECK(sSeen.signo == SIGILL && sSeen.rip
				== (uint64)LOW(low_compat_sysenter),
			"last signal %d at %#" B_PRIx64, sSeen.signo, sSeen.rip);
	}

	// SYSENTER alone: change int $0x80 and SYSCALL into NOPs on a copy.
	set_area_protection(area_for(sLowCode), B_READ_AREA | B_WRITE_AREA);
	uint8 saveInt[2];
	memcpy(saveInt, LOW(low_compat_int), 2);
	memset(LOW(low_compat_int), 0x90, 2);
	memset(LOW(low_compat_syscall), 0x90, 2);
	set_area_protection(area_for(sLowCode), B_READ_AREA | B_EXECUTE_AREA);
	memset(&sSeen, 0, sizeof(sSeen));
	((compat_function)LOW(low_compat_start))(
		(uint32)(addr_t)(sLowStack + STACK_SIZE));
	// AMD CPUs have no SYSENTER in long mode: an invalid opcode. On Intel,
	// a kernel without ia32 support (_COMPAT_MODE, which RenkuOS does not
	// build) leaves SYSENTER off: a general protection fault. One with it
	// has a SYSENTER entry, which gives the SIGSYS.
	if (sSeen.signo == SIGILL) {
		printf("  SYSENTER is off in this kernel\n");
		CHECK(sSeen.count == 1
				&& sSeen.trap == (intel ? GP_FAULT : INVALID_OPCODE)
				&& sSeen.rip == (uint64)LOW(low_compat_sysenter),
			"SYSENTER: %d signals, trap %u, rip %#" B_PRIx64 " (SYSENTER at"
			" %p)", sSeen.count, sSeen.trap, sSeen.rip,
			LOW(low_compat_sysenter));
	} else {
		CHECK(sSeen.count == 1 && sSeen.signo == SIGSYS
				&& sSeen.code == SYS_USER_DISPATCH && sSeen.rax == 0x7777
				&& sSeen.cs == USER32_CODE_SELECTOR
				&& sSeen.trap == SYSCALL_VECTOR,
			"SYSENTER: %d signals, signal %d, code %d, rax %#" B_PRIx64
			", cs %#x, trap %u", sSeen.count, sSeen.signo, sSeen.code,
			sSeen.rax, sSeen.cs, sSeen.trap);
	}

	// int $0x80 alone: a general protection fault (SIGILL, ILL_PRVOPC), as
	// without dispatch: no IDT gate of that vector is open to userland.
	set_area_protection(area_for(sLowCode), B_READ_AREA | B_WRITE_AREA);
	memcpy(LOW(low_compat_int), saveInt, 2);
	// jump from SYSENTER's place straight to the end
	LOW(low_compat_sysenter)[0] = 0xeb;
	LOW(low_compat_sysenter)[1] = low_compat_done - low_compat_sysenter - 2;
	set_area_protection(area_for(sLowCode), B_READ_AREA | B_EXECUTE_AREA);
	CHECK(dispatch_off() == B_OK, "turning it off failed");
	memset(&sSeen, 0, sizeof(sSeen));
	((compat_function)LOW(low_compat_start))(
		(uint32)(addr_t)(sLowStack + STACK_SIZE));
	CHECK(sSeen.count == 1 && sSeen.signo == SIGILL
			&& sSeen.trap == GP_FAULT && sSeen.error == (0x80 << 3 | 2)
			&& sSeen.rip == (uint64)LOW(low_compat_int),
		"int $0x80 without dispatch: %d signals, signal %d, trap %u, error"
		" %#" B_PRIx64, sSeen.count, sSeen.signo, sSeen.trap, sSeen.error);
	CHECK(dispatch_above_4gb(&selector) == B_OK, "turning it on failed");
	memset(&sSeen, 0, sizeof(sSeen));
	((compat_function)LOW(low_compat_start))(
		(uint32)(addr_t)(sLowStack + STACK_SIZE));
	CHECK(sSeen.count == 1 && sSeen.signo == SIGILL
			&& sSeen.trap == GP_FAULT,
		"int $0x80 with dispatch: %d signals, signal %d, trap %u",
		sSeen.count, sSeen.signo, sSeen.trap);
	CHECK(dispatch_off() == B_OK, "turning it off failed");

	// Restore the code for anyone after.
	set_area_protection(area_for(sLowCode), B_READ_AREA | B_WRITE_AREA);
	memcpy(sLowCode, low_code_start, low_code_end - low_code_start);
	set_area_protection(area_for(sLowCode), B_READ_AREA | B_EXECUTE_AREA);
	signal(SIGILL, SIG_DFL);
}


static void
test_exec(const char* self)
{
	printf("exec: the new image starts without dispatch\n");
	pid_t child = fork();
	if (child == 0) {
		uint8 selector = THREAD_SYSCALL_DISPATCH_BLOCK;
		if (dispatch_above_4gb(&selector) != B_OK)
			_exit(10);
		execl(self, self, "--exec-child", (char*)NULL);
		_exit(11);
	}
	int signal;
	int code = wait_child(child, &signal);
	CHECK(code == 0, "the new image reported %d, signal %d", code, signal);
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	if (!setup()) {
		printf("setup failed (no memory below 4 GB, or an unknown syscall"
			" stub)\n");
		return 1;
	}

	if (argc > 1 && strcmp(argv[1], "--exec-child") == 0) {
		// A blocked syscall would raise SIGSYS, whose handler returns
		// HANDLER_RAX.
		uint64 result = low_syscall(NULL);
		if (result != (uint64)getpid()) {
			printf("  FAIL after exec(): result %#" B_PRIx64 "\n", result);
			return 1;
		}
		return 0;
	}

	uint8 selector = THREAD_SYSCALL_DISPATCH_ALLOW;
	if (dispatch_above_4gb(&selector) != B_OK) {
		printf("This kernel lacks THREAD_SET_SYSCALL_DISPATCH; nothing to"
			" test.\n");
		return 1;
	}
	dispatch_off();

	test_calls();
	test_block();
	test_threads();
	test_fork();
	test_fatal();
	test_filter();
	test_compat();
	test_exec(argv[0]);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
