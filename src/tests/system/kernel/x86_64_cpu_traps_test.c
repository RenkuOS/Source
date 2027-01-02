/*
 * Copyright 2026, Ian Dumych.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_cpu_traps_test: RDTSC and CPUID faulting per thread on x86_64.

	THREAD_SET_TSC_TRAP makes RDTSC and RDTSCP of the calling thread fault,
	THREAD_SET_CPUID_FAULTING does the same for CPUID where the CPU can. The
	handler of the signal sees trap 13 and the instruction pointer at the
	instruction, and can emulate it. Other threads are not affected, fork()
	keeps the setting, exec() resets it. A program that runs code of another
	machine natively, an emulator like Neo98, needs this to give that code the
	clock and processor it expects.

	A general protection fault in userland raises SIGILL on Renku (SIGSEGV on
	Linux).

	Run without arguments. "x86_64_cpu_traps_test --exec-child" is the half of
	the exec() test that runs in the new image.
*/


#include <OS.h>

#include <cpuid.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <arch_thread_defs.h>
#include <syscalls.h>


#define TSC		0
#define CPUID	1

#define TSC_LOW			0x12345678u
#define TSC_HIGH		0x9abcdef0u
#define TSC_AUX			0x55u
#define CPUID_LEAF		0
#define SWITCH_ROUNDS	20000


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


// What the signal handler saw in this thread
static __thread volatile int tTraps;
static __thread volatile int tSignal;
static __thread volatile int tTrapNumber;
static __thread volatile uint64 tIP;

// Faults where none was expected, in any thread
static volatile int32 sUnexpected;

extern const uint8 rdtsc_ip[], rdtscp_ip[], cpuid_ip[];


static status_t
set_trap(int kind, uint32 enable)
{
	return _kern_generic_syscall(THREAD_SYSCALLS,
		kind == TSC ? THREAD_SET_TSC_TRAP : THREAD_SET_CPUID_FAULTING,
		&enable, sizeof(enable));
}


static __attribute__((noinline)) uint64
trapped_rdtsc(void)
{
	uint32 low, high;
	__asm__ volatile(".globl rdtsc_ip\nrdtsc_ip: rdtsc"
		: "=a" (low), "=d" (high) : : "memory");
	return ((uint64)high << 32) | low;
}


static __attribute__((noinline)) uint64
trapped_rdtscp(uint32* aux)
{
	uint32 low, high;
	__asm__ volatile(".globl rdtscp_ip\nrdtscp_ip: rdtscp"
		: "=a" (low), "=d" (high), "=c" (*aux) : : "memory");
	return ((uint64)high << 32) | low;
}


static __attribute__((noinline)) uint32
trapped_cpuid(uint32 leaf, uint32 regs[4])
{
	__asm__ volatile(".globl cpuid_ip\ncpuid_ip: cpuid"
		: "=a" (regs[0]), "=b" (regs[1]), "=c" (regs[2]), "=d" (regs[3])
		: "a" (leaf), "c" (0) : "memory");
	return regs[0];
}


static inline uint64
plain_rdtsc(void)
{
	uint32 low, high;
	__asm__ volatile("rdtsc" : "=a" (low), "=d" (high));
	return ((uint64)high << 32) | low;
}


static inline uint32
plain_cpuid(uint32 leaf)
{
	uint32 a, b, c, d;
	__cpuid_count(leaf, 0, a, b, c, d);
	return a + b + c + d;
}


static void
fault_handler(int signal, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	struct vregs* regs = &context->uc_mcontext;
	const uint8* code = (const uint8*)regs->rip;

	bool expected = code == rdtsc_ip || code == rdtscp_ip || code == cpuid_ip;
	if (expected) {
		tTraps++;
		tSignal = signal;
		tTrapNumber = regs->fpu.fp_fxsave.trap_number;
		tIP = regs->rip;
	} else
		atomic_add((int32*)&sUnexpected, 1);

	// Emulate the instruction.
	if (code[0] == 0x0f && code[1] == 0x31) {
		regs->rax = TSC_LOW;
		regs->rdx = TSC_HIGH;
		regs->rip += 2;
	} else if (code[0] == 0x0f && code[1] == 0x01 && code[2] == 0xf9) {
		regs->rax = TSC_LOW;
		regs->rdx = TSC_HIGH;
		regs->rcx = TSC_AUX;
		regs->rip += 3;
	} else if (code[0] == 0x0f && code[1] == 0xa2) {
		uint32 leaf = (uint32)regs->rax;
		regs->rax = leaf + 1;
		regs->rbx = leaf + 2;
		regs->rcx = leaf + 3;
		regs->rdx = leaf + 4;
		regs->rip += 2;
	} else {
		static const char message[] = "unexpected fault, not RDTSC/CPUID\n";
		write(STDOUT_FILENO, message, sizeof(message) - 1);
		_exit(2);
	}
}


static void
install_handler(int signal)
{
	struct sigaction action = {};
	action.sa_sigaction = &fault_handler;
	action.sa_flags = SA_SIGINFO;
	sigemptyset(&action.sa_mask);
	sigaction(signal, &action, NULL);
}


/*!	Runs the trapped instruction of \a kind once and checks that it faulted
	at the instruction with trap 13 and was emulated. Returns whether it did.
*/
static bool
check_trapped(int kind, bool report)
{
	int traps = tTraps;
	bool ok;
	const void* ip;
	if (kind == TSC) {
		ok = trapped_rdtsc() == (((uint64)TSC_HIGH << 32) | TSC_LOW);
		ip = rdtsc_ip;
	} else {
		uint32 regs[4];
		trapped_cpuid(CPUID_LEAF, regs);
		ok = regs[0] == CPUID_LEAF + 1 && regs[1] == CPUID_LEAF + 2
			&& regs[2] == CPUID_LEAF + 3 && regs[3] == CPUID_LEAF + 4;
		ip = cpuid_ip;
	}
	ok = ok && tTraps == traps + 1 && tTrapNumber == 13
		&& tIP == (uint64)ip && tSignal == SIGILL;
	if (!ok && report) {
		CHECK(false, "%s: emulated value, traps %d -> %d, trap %d, signal %d, "
			"ip %#" B_PRIx64 " (want %p)", kind == TSC ? "RDTSC" : "CPUID",
			traps, tTraps, tTrapNumber, tSignal, tIP, ip);
	}
	return ok;
}


/*!	Runs the instruction of \a kind once without expecting a fault. */
static bool
check_untrapped(int kind)
{
	int traps = tTraps;
	int32 unexpected = sUnexpected;
	if (kind == TSC) {
		uint64 first = trapped_rdtsc();
		uint64 second = trapped_rdtsc();
		return tTraps == traps && sUnexpected == unexpected
			&& second > first
			&& first != (((uint64)TSC_HIGH << 32) | TSC_LOW);
	}

	uint32 regs[4];
	trapped_cpuid(CPUID_LEAF, regs);
	return tTraps == traps && sUnexpected == unexpected
		&& regs[0] != CPUID_LEAF + 1;
}


static void
test_arguments(void)
{
	printf("argument checks\n");
	uint32 value = 2;
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_TSC_TRAP, &value,
		sizeof(value)) == B_BAD_VALUE, "value 2 accepted");
	uint64 big = 1;
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_TSC_TRAP, &big,
		sizeof(big)) == B_BAD_VALUE, "8-byte buffer accepted");
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_TSC_TRAP, NULL,
		sizeof(value)) == B_BAD_ADDRESS, "NULL buffer accepted");
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_TSC_TRAP,
		(void*)0xffffffff80000000ull, sizeof(value)) == B_BAD_ADDRESS,
		"kernel buffer accepted");
	CHECK(_kern_generic_syscall(THREAD_SYSCALLS, THREAD_SET_CPUID_FAULTING,
		&value, sizeof(value)) == B_BAD_VALUE, "CPUID value 2 accepted");
}


static void
test_basic(int kind)
{
	const char* name = kind == TSC ? "RDTSC" : "CPUID";
	printf("%s: off, on, off\n", name);
	CHECK(check_untrapped(kind), "%s faulted while off", name);

	CHECK(set_trap(kind, 1) == B_OK, "enabling failed");
	check_trapped(kind, true);
	check_trapped(kind, true);
	if (kind == TSC) {
		uint32 a, b, c, d;
		__cpuid(0x80000001, a, b, c, d);
		if ((d & (1 << 27)) != 0) {
			uint32 aux = 0;
			int traps = tTraps;
			uint64 value = trapped_rdtscp(&aux);
			CHECK(value == (((uint64)TSC_HIGH << 32) | TSC_LOW)
				&& aux == TSC_AUX && tTraps == traps + 1 && tTrapNumber == 13
				&& tIP == (uint64)rdtscp_ip,
				"RDTSCP: value %#" B_PRIx64 ", aux %#" B_PRIx32 ", traps %d, "
				"trap %d", value, aux, tTraps - traps, tTrapNumber);
		} else
			printf("  (no RDTSCP)\n");
	}
	// Enabling it again changes nothing.
	CHECK(set_trap(kind, 1) == B_OK, "enabling again failed");
	check_trapped(kind, true);

	CHECK(set_trap(kind, 0) == B_OK, "disabling failed");
	CHECK(check_untrapped(kind), "%s faulted after disabling", name);
}


struct thread_args {
	int		kind;
	int		toggling;
	int32	failures;
	int		traps;
};


static status_t
switch_thread(void* data)
{
	struct thread_args* args = (struct thread_args*)data;
	for (int i = 0; i < SWITCH_ROUNDS; i++) {
		if (args->toggling) {
			// on, a fault; off, none
			if (set_trap(args->kind, 1) != B_OK || !check_trapped(args->kind,
					false)) {
				args->failures++;
			}
			if (set_trap(args->kind, 0) != B_OK || !check_untrapped(args->kind))
				args->failures++;
		} else if (args->kind == TSC) {
			// the TSC and the clock that reads it work
			bigtime_t before = system_time();
			uint64 first = plain_rdtsc();
			if (plain_rdtsc() <= first || system_time() < before)
				args->failures++;
		} else
			plain_cpuid(i & 1);
	}
	args->traps = tTraps;
	return B_OK;
}


static void
test_threads(int kind)
{
	system_info info;
	get_system_info(&info);
	int count = (int)info.cpu_count;
	if (count > 16)
		count = 16;
	printf("%s: %d threads toggling it and %d without it, on %d CPUs\n",
		kind == TSC ? "RDTSC" : "CPUID", count, count, (int)info.cpu_count);

	struct thread_args args[32];
	thread_id threads[32];
	int32 unexpected = sUnexpected;
	for (int i = 0; i < 2 * count; i++) {
		args[i].kind = kind;
		args[i].toggling = i % 2 == 0;
		args[i].failures = 0;
		args[i].traps = 0;
		threads[i] = spawn_thread(&switch_thread, "switch", B_NORMAL_PRIORITY,
			&args[i]);
	}
	for (int i = 0; i < 2 * count; i++)
		resume_thread(threads[i]);

	int traps = 0;
	int32 failures = 0;
	for (int i = 0; i < 2 * count; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
		failures += args[i].failures;
		if (args[i].toggling) {
			CHECK(args[i].traps == SWITCH_ROUNDS, "thread %d: %d faults, "
				"want %d", i, args[i].traps, SWITCH_ROUNDS);
			traps += args[i].traps;
		} else
			CHECK(args[i].traps == 0, "thread %d without it: %d faults", i,
				args[i].traps);
	}
	CHECK(failures == 0, "%" B_PRId32 " wrong results", failures);
	CHECK(sUnexpected == unexpected, "%" B_PRId32 " unexpected faults",
		sUnexpected - unexpected);
	printf("  %d faults emulated, %" B_PRId32 " wrong results, %" B_PRId32
		" unexpected\n", traps, failures, sUnexpected - unexpected);
}


static void
test_fork_exec(int kind, const char* self)
{
	printf("%s: fork() keeps it, exec() resets it\n",
		kind == TSC ? "RDTSC" : "CPUID");
	CHECK(set_trap(kind, 1) == B_OK, "enabling failed");
	pid_t child = fork();
	if (child == 0) {
		if (!check_trapped(kind, false))
			_exit(3);
		execl(self, self, "--exec-child", (char*)NULL);
		_exit(4);
	}
	CHECK(set_trap(kind, 0) == B_OK, "disabling failed");
	CHECK(child > 0, "fork() failed");

	int status = 0;
	CHECK(waitpid(child, &status, 0) == child, "waitpid() failed");
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"child: %s %d (3: not inherited, 4: exec failed, SIGILL: not reset)",
		WIFEXITED(status) ? "exit" : "signal",
		WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "--exec-child") == 0) {
		// No handler here: a fault would kill this process.
		plain_rdtsc();
		plain_cpuid(0);
		return 0;
	}

	setvbuf(stdout, NULL, _IONBF, 0);
	install_handler(SIGILL);
	install_handler(SIGSEGV);

	test_arguments();
	test_basic(TSC);
	test_threads(TSC);
	test_fork_exec(TSC, argv[0]);

	status_t status = set_trap(CPUID, 1);
	if (status == B_NOT_SUPPORTED) {
		printf("CPUID faulting: not supported by this CPU\n");
		CHECK(set_trap(CPUID, 0) == B_NOT_SUPPORTED, "disabling: %s",
			strerror(set_trap(CPUID, 0)));
		CHECK(check_untrapped(CPUID), "CPUID faulted");
	} else {
		CHECK(status == B_OK, "CPUID faulting: %s", strerror(status));
		set_trap(CPUID, 0);
		test_basic(CPUID);
		test_threads(CPUID);
		test_fork_exec(CPUID, argv[0]);
	}

	CHECK(sUnexpected == 0, "%" B_PRId32 " unexpected faults", sUnexpected);
	if (sFailures != 0) {
		printf("%d FAILURES\n", sFailures);
		return 1;
	}
	printf("all tests passed\n");
	return 0;
}
