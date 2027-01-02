/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the arm64 userland debugger support: a BRK stops a debugged thread
	with the pc left at the BRK, the debugger can change the thread's CPU
	state (but not the mode bits of SPSR), single-steps advance one
	instruction each, and without a debugger a BRK raises SIGTRAP with
	TRAP_BRKPT. Breakpoints the debugger sets are hit every time, can be
	continued and stepped from, also when they are on a syscall's SVC or when
	several threads run into them, and are not visible to the debugger. Every
	case runs in a forked child. Exits 0 when every case
	passes.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>
#include <debugger.h>
#include <syscalls.h>


// Returns 4 when the BRK is skipped with x0 left alone. The debugger sets x0
// to kStartValue at the BRK, so the result is then kStartValue + 4.
extern "C" uint64 brk_sequence();
extern "C" char brk_site[];

asm(
	".text\n"
	".global brk_sequence\n"
	".type brk_sequence, %function\n"
	"brk_sequence:\n"
	"	mov x0, #0\n"
	".global brk_site\n"
	"brk_site:\n"
	"	brk #0\n"
	"	add x0, x0, #1\n"
	"	add x0, x0, #1\n"
	"	add x0, x0, #1\n"
	"	add x0, x0, #1\n"
	"	ret\n"
	".size brk_sequence, . - brk_sequence\n"
	// Returns its argument + 2.
	".global add_two\n"
	".type add_two, %function\n"
	"add_two:\n"
	"	add x0, x0, #1\n"
	"	add x0, x0, #1\n"
	"	ret\n"
	".size add_two, . - add_two\n");

extern "C" uint64 add_two(uint64 value);


static const uint64 kStartValue = 100;
static const int kSteps = 4;
static const uint32 kSpsrModeMask = 0xf;
static const uint32 kAddOne = 0x91000400;	// add x0, x0, #1
static const uint32 kAddTwo = 0x91000800;	// add x0, x0, #2
static const uint32 kSvcMask = 0xffe0001f;
static const uint32 kSvc = 0xd4000001;
static const int kCalls = 5;
static const int kThreads = 4;
static const int kThreadCalls = 500;
static int sFailures;
static int sPipe;


#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			printf("    FAILED: %s (line %d, errno %s)\n", #condition, \
				__LINE__, strerror(errno)); \
			fflush(stdout); \
			return false; \
		} \
	} while (false)


static void
report(const char* name, bool passed)
{
	printf("%s: %s\n", name, passed ? "passed" : "FAILED");
	fflush(stdout);
	if (!passed)
		sFailures++;
}


// #pragma mark - debugger


/*!	Reads debugger messages until one with \a code arrives. Other messages
	(e.g. the team's deletion) are skipped.
*/
static bool
wait_for_message(port_id port, int32 code, debug_debugger_message_data& data)
{
	while (true) {
		int32 messageCode;
		ssize_t size = read_port_etc(port, &messageCode, &data, sizeof(data),
			B_RELATIVE_TIMEOUT, 10000000);
		if (size < 0) {
			printf("    no debugger message %" B_PRId32 ": %s\n", code,
				strerror((status_t)size));
			return false;
		}
		if (messageCode == code)
			return true;
		printf("    skipping debugger message %" B_PRId32 "\n", messageCode);
	}
}


static bool
get_cpu_state(port_id nubPort, thread_id thread, debug_cpu_state& state)
{
	port_id replyPort = create_port(1, "arm64_debugger_test reply");
	CHECK(replyPort >= 0);

	debug_nub_get_cpu_state message;
	message.reply_port = replyPort;
	message.thread = thread;
	CHECK(write_port(nubPort, B_DEBUG_MESSAGE_GET_CPU_STATE, &message,
		sizeof(message)) == B_OK);

	debug_nub_get_cpu_state_reply reply;
	int32 code;
	ssize_t size = read_port(replyPort, &code, &reply, sizeof(reply));
	delete_port(replyPort);
	CHECK(size == sizeof(reply));
	CHECK(reply.error == B_OK);
	state = reply.cpu_state;
	return true;
}


static bool
continue_thread(port_id nubPort, thread_id thread, bool singleStep)
{
	debug_nub_continue_thread message;
	message.thread = thread;
	message.handle_event = B_THREAD_DEBUG_HANDLE_EVENT;
	message.single_step = singleStep;
	CHECK(write_port(nubPort, B_DEBUG_MESSAGE_CONTINUE_THREAD, &message,
		sizeof(message)) == B_OK);
	return true;
}


/*!	Lets the child call its function. */
static bool
start_child()
{
	CHECK(write(sPipe, "g", 1) == 1);
	return true;
}


static bool
debug_brk_sequence(port_id port, port_id nubPort)
{
	CHECK(start_child());

	// the pc is left at the BRK
	debug_debugger_message_data data;
	CHECK(wait_for_message(port, B_DEBUGGER_MESSAGE_BREAKPOINT_HIT, data));
	thread_id thread = data.origin.thread;
	debug_cpu_state state = data.breakpoint_hit.cpu_state;
	CHECK(state.elr == (addr_t)brk_site);
	CHECK(state.x[0] == 0);

	// skip the BRK and change x0; the mode bits of SPSR (EL0t) are kept
	state.elr += 4;
	state.x[0] = kStartValue;
	uint32 spsr = state.spsr;
	state.spsr = (spsr & ~kSpsrModeMask) | 0x5;	// EL1h
	debug_nub_set_cpu_state setState;
	setState.thread = thread;
	setState.cpu_state = state;
	CHECK(write_port(nubPort, B_DEBUG_MESSAGE_SET_CPU_STATE, &setState,
		sizeof(setState)) == B_OK);

	CHECK(get_cpu_state(nubPort, thread, state));
	CHECK(state.elr == (addr_t)brk_site + 4);
	CHECK(state.x[0] == kStartValue);
	CHECK((state.spsr & kSpsrModeMask) == (spsr & kSpsrModeMask));

	// each step runs exactly one "add x0, x0, #1"
	for (int i = 1; i <= kSteps; i++) {
		CHECK(continue_thread(nubPort, thread, true));
		CHECK(wait_for_message(port, B_DEBUGGER_MESSAGE_SINGLE_STEP, data));
		CHECK(data.origin.thread == thread);
		CHECK(data.single_step.cpu_state.elr == (addr_t)brk_site + 4 + 4 * i);
		CHECK(data.single_step.cpu_state.x[0] == kStartValue + i);
	}

	CHECK(continue_thread(nubPort, thread, false));
	return true;
}


static status_t
set_breakpoint(port_id nubPort, void* address)
{
	port_id replyPort = create_port(1, "arm64_debugger_test reply");
	if (replyPort < 0)
		return replyPort;

	debug_nub_set_breakpoint message;
	message.reply_port = replyPort;
	message.address = address;
	status_t error = write_port(nubPort, B_DEBUG_MESSAGE_SET_BREAKPOINT,
		&message, sizeof(message));

	debug_nub_set_breakpoint_reply reply;
	int32 code;
	if (error == B_OK) {
		ssize_t size = read_port(replyPort, &code, &reply, sizeof(reply));
		error = size < 0 ? (status_t)size : reply.error;
	}
	delete_port(replyPort);
	return error;
}


static status_t
clear_breakpoint(port_id nubPort, void* address)
{
	debug_nub_clear_breakpoint message;
	message.address = address;
	return write_port(nubPort, B_DEBUG_MESSAGE_CLEAR_BREAKPOINT, &message,
		sizeof(message));
}


/*!	Reads one instruction of the debugged team. */
static uint32
read_instruction(port_id nubPort, void* address)
{
	port_id replyPort = create_port(1, "arm64_debugger_test reply");
	debug_nub_read_memory message;
	message.reply_port = replyPort;
	message.address = address;
	message.size = sizeof(uint32);
	write_port(nubPort, B_DEBUG_MESSAGE_READ_MEMORY, &message,
		sizeof(message));

	debug_nub_read_memory_reply reply;
	memset(&reply, 0, sizeof(reply));
	int32 code;
	read_port(replyPort, &code, &reply, sizeof(reply));
	delete_port(replyPort);

	uint32 instruction;
	memcpy(&instruction, reply.data, sizeof(instruction));
	return reply.error == B_OK ? instruction : 0;
}


static status_t
write_instruction(port_id nubPort, void* address, uint32 instruction)
{
	port_id replyPort = create_port(1, "arm64_debugger_test reply");
	debug_nub_write_memory message;
	message.reply_port = replyPort;
	message.address = address;
	message.size = sizeof(instruction);
	memcpy(message.data, &instruction, sizeof(instruction));
	write_port(nubPort, B_DEBUG_MESSAGE_WRITE_MEMORY, &message,
		sizeof(message));

	debug_nub_write_memory_reply reply;
	int32 code;
	ssize_t size = read_port(replyPort, &code, &reply, sizeof(reply));
	delete_port(replyPort);
	return size < 0 ? (status_t)size : reply.error;
}


// #pragma mark - breakpoints set by the debugger


static int
call_add_two()
{
	for (int i = 0; i < kCalls; i++) {
		if (add_two(i) != (uint64)i + 2)
			return 1;
	}
	// The debugger changes the first instruction before the next call and
	// clears the breakpoint afterwards.
	return add_two(10) == 13 && *(uint32*)&add_two == kAddTwo ? 0 : 3;
}


static bool
debug_add_two(port_id port, port_id nubPort)
{
	void* address = (void*)&add_two;
	CHECK(set_breakpoint(nubPort, address) == B_OK);
	CHECK(set_breakpoint(nubPort, address) != B_OK);
	CHECK(read_instruction(nubPort, address) == kAddOne);
	CHECK(start_child());

	debug_debugger_message_data data;
	for (int i = 0; i < kCalls; i++) {
		CHECK(wait_for_message(port, B_DEBUGGER_MESSAGE_BREAKPOINT_HIT, data));
		CHECK(data.breakpoint_hit.cpu_state.elr == (addr_t)address);
		CHECK(data.breakpoint_hit.cpu_state.x[0] == (uint64)i);

		// every other time step from the breakpoint
		if (i % 2 == 1) {
			CHECK(continue_thread(nubPort, data.origin.thread, true));
			CHECK(wait_for_message(port, B_DEBUGGER_MESSAGE_SINGLE_STEP,
				data));
			CHECK(data.single_step.cpu_state.elr == (addr_t)address + 4);
			CHECK(data.single_step.cpu_state.x[0] == (uint64)i + 1);
		}
		CHECK(continue_thread(nubPort, data.origin.thread, false));
	}

	CHECK(wait_for_message(port, B_DEBUGGER_MESSAGE_BREAKPOINT_HIT, data));
	CHECK(write_instruction(nubPort, address, kAddTwo) == B_OK);
	CHECK(read_instruction(nubPort, address) == kAddTwo);
	CHECK(clear_breakpoint(nubPort, address) == B_OK);
	CHECK(continue_thread(nubPort, data.origin.thread, false));
	return true;
}


static uint32*
syscall_instruction()
{
	uint32* code = (uint32*)&_kern_snooze_etc;
	for (int i = 0; i < 8; i++) {
		if ((code[i] & kSvcMask) == kSvc)
			return code + i;
	}
	return NULL;
}


static status_t
snooze_thread(void*)
{
	for (int i = 0; i < kCalls; i++) {
		if (_kern_snooze_etc(20000, B_SYSTEM_TIMEBASE, B_RELATIVE_TIMEOUT,
				NULL) != B_OK) {
			return 1;
		}
	}
	return 0;
}


static int
call_snooze()
{
	// The threads are in the syscall at the same time; none may take the
	// breakpoint away from the other.
	thread_id thread = spawn_thread(&snooze_thread, "snooze",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(thread);
	status_t result = snooze_thread(NULL);
	status_t threadResult = 1;
	wait_for_thread(thread, &threadResult);
	return result == 0 && threadResult == 0 ? 0 : 1;
}


static bool
debug_snooze(port_id port, port_id nubPort)
{
	void* address = syscall_instruction();
	CHECK(address != NULL);
	CHECK(set_breakpoint(nubPort, address) == B_OK);
	CHECK(start_child());

	debug_debugger_message_data data;
	for (int i = 0; i < 2 * kCalls; i++) {
		CHECK(wait_for_message(port, B_DEBUGGER_MESSAGE_BREAKPOINT_HIT, data));
		CHECK(data.breakpoint_hit.cpu_state.elr == (addr_t)address);
		CHECK(continue_thread(nubPort, data.origin.thread, false));
	}
	CHECK(clear_breakpoint(nubPort, address) == B_OK);
	return true;
}


static status_t
add_thread(void*)
{
	for (int i = 0; i < kThreadCalls; i++) {
		if (add_two(i) != (uint64)i + 2)
			return 1;
	}
	return 0;
}


static int
call_add_two_threads()
{
	thread_id threads[kThreads];
	for (int i = 0; i < kThreads; i++) {
		threads[i] = spawn_thread(&add_thread, "add", B_NORMAL_PRIORITY, NULL);
		resume_thread(threads[i]);
	}

	int result = 0;
	for (int i = 0; i < kThreads; i++) {
		status_t threadResult = 1;
		wait_for_thread(threads[i], &threadResult);
		if (threadResult != 0)
			result = 1;
	}
	return result;
}


static bool
debug_add_two_threads(port_id port, port_id nubPort)
{
	void* address = (void*)&add_two;
	CHECK(set_breakpoint(nubPort, address) == B_OK);
	CHECK(start_child());

	// A thread can miss the breakpoint while another one steps over it, so
	// only the upper limit is certain.
	int hits = 0;
	while (true) {
		debug_debugger_message_data data;
		int32 code;
		ssize_t size = read_port_etc(port, &code, &data, sizeof(data),
			B_RELATIVE_TIMEOUT, 10000000);
		CHECK(size >= 0);
		if (code == B_DEBUGGER_MESSAGE_TEAM_DELETED)
			break;
		CHECK(code == B_DEBUGGER_MESSAGE_BREAKPOINT_HIT);
		CHECK(data.breakpoint_hit.cpu_state.elr == (addr_t)address);
		hits++;
		CHECK(continue_thread(nubPort, data.origin.thread, false));
	}
	printf("    %d of %d calls hit the breakpoint\n", hits,
		kThreads * kThreadCalls);
	CHECK(hits >= kThreadCalls && hits <= kThreads * kThreadCalls);
	return true;
}


// #pragma mark -


static int
call_brk_sequence()
{
	return brk_sequence() == kStartValue + kSteps ? 0 : 1;
}


/*!	Runs \a function in a child, which \a debug controls as its debugger. */
static void
test_debugger(const char* name, int (*function)(),
	bool (*debug)(port_id port, port_id nubPort))
{
	int pipeFDs[2];
	if (pipe(pipeFDs) != 0) {
		printf("    cannot create pipe: %s\n", strerror(errno));
		report(name, false);
		return;
	}

	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		printf("    cannot fork: %s\n", strerror(errno));
		report(name, false);
		return;
	}
	if (child == 0) {
		close(pipeFDs[1]);
		char go;
		if (read(pipeFDs[0], &go, 1) != 1)
			_exit(2);
		_exit(function());
	}
	close(pipeFDs[0]);

	port_id port = create_port(10, "arm64_debugger_test");
	port_id nubPort = install_team_debugger(child, port);
	bool passed = nubPort >= 0;
	if (!passed)
		printf("    cannot debug the child: %s\n", strerror(nubPort));
	else {
		// The child waits, so the debugger can set its breakpoints first.
		sPipe = pipeFDs[1];
		passed = debug(port, nubPort);
	}
	close(pipeFDs[1]);
	if (!passed)
		kill(child, SIGKILL);

	int status;
	if (waitpid(child, &status, 0) != child) {
		printf("    waitpid failed: %s\n", strerror(errno));
		passed = false;
	} else if (passed && (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
		printf("    child status %#x\n", status);
		passed = false;
	}
	delete_port(port);
	report(name, passed);
}


// #pragma mark - no debugger


static void
sigtrap_handler(int signal, siginfo_t* info, void*)
{
	// the pc is still at the BRK, so returning would trap again
	_exit(signal == SIGTRAP && info->si_code == TRAP_BRKPT
		&& info->si_addr == brk_site ? 0 : 1);
}


static void
test_no_debugger()
{
	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		printf("    cannot fork: %s\n", strerror(errno));
		report("SIGTRAP without a debugger", false);
		return;
	}
	if (child == 0) {
		struct sigaction action;
		memset(&action, 0, sizeof(action));
		action.sa_sigaction = sigtrap_handler;
		action.sa_flags = SA_SIGINFO;
		sigemptyset(&action.sa_mask);
		sigaction(SIGTRAP, &action, NULL);
		brk_sequence();
		_exit(3);
	}

	int status = 0;
	bool passed = waitpid(child, &status, 0) == child && WIFEXITED(status)
		&& WEXITSTATUS(status) == 0;
	if (!passed)
		printf("    child status %#x\n", status);
	report("SIGTRAP without a debugger", passed);
}


// #pragma mark -


int
main()
{
	test_debugger("breakpoint, set cpu state, single step", &call_brk_sequence,
		&debug_brk_sequence);
	test_debugger("set breakpoint, continue and step from it", &call_add_two,
		&debug_add_two);
	test_debugger("breakpoint on a blocking syscall", &call_snooze,
		&debug_snooze);
	test_debugger("breakpoint hit by several threads", &call_add_two_threads,
		&debug_add_two_threads);
	test_no_debugger();

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
