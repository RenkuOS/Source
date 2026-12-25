/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the stack traces the profiler records (arch_get_stack_trace()).

	A child team runs two threads: "hot" spins in outer() -> mid() -> hot(),
	"syscall" loops on a syscall. The test profiles both with kernel frames
	and a fixed stack depth and checks that
	- most "hot" ticks contain the return addresses into mid() and outer()
	  next to each other (user frames are walked through the user iframe),
	- some "syscall" ticks start with kernel addresses and continue with
	  user addresses (the walk crosses from the kernel stack into userland),
	  and no tick has a kernel address after a user one.
	The return addresses are taken in this team before fork(), so they are
	the child's as well. On arm64 the stack trace was a stub, so every
	sample was 0. Prints PASS or FAIL, exits 0 on PASS.
*/


#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>
#include <debugger.h>


static const int32 kStackDepth = 16;
static const bigtime_t kInterval = 1000;
static const bigtime_t kProfileTime = 1000000;
static const bigtime_t kReplyTimeout = 2000000;
static const size_t kSampleAreaSize = 1024 * 1024;
static const int32 kMinTicks = 50;

static volatile bool sProbe;
static volatile uint32 sCounter;
static addr_t sReturnIntoMid;
static addr_t sReturnIntoOuter;


static void
work()
{
	sCounter++;
}


// called through a volatile pointer, so that hot() is not a leaf function
static void (* volatile sWork)() = work;


static __attribute__((noinline)) void
hot()
{
	if (sProbe) {
		sReturnIntoMid = (addr_t)__builtin_return_address(0);
		return;
	}

	while (true)
		sWork();
}


static __attribute__((noinline)) void
mid()
{
	hot();
	sReturnIntoOuter = (addr_t)__builtin_return_address(0);
}


static __attribute__((noinline)) void
outer()
{
	mid();
	sCounter++;
}


static status_t
hot_thread(void*)
{
	outer();
	return B_OK;
}


static status_t
syscall_thread(void*)
{
	thread_id self = find_thread(NULL);
	while (true) {
		thread_info info;
		get_thread_info(self, &info);
	}
	return B_OK;
}


static void
run_child()
{
	// The parent resumes the threads once it has started their profilers:
	// the profiling timer is only armed when a thread is scheduled.
	if (spawn_thread(hot_thread, "hot", B_NORMAL_PRIORITY, NULL) < 0
		|| spawn_thread(syscall_thread, "syscall", B_NORMAL_PRIORITY,
			NULL) < 0) {
		_exit(1);
	}

	while (true)
		snooze(1000000);
}


static void
fail(pid_t child, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("FAIL: profiler_stack_trace: ");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	fflush(stdout);

	if (child > 0) {
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
	}
	exit(1);
}


static bool
is_kernel_address(addr_t address)
{
	// the kernel occupies the upper half of the address space on all
	// supported architectures
	return (intptr_t)address < 0;
}


static thread_id
find_child_thread(pid_t child, const char* name)
{
	int32 cookie = 0;
	thread_info info;
	while (get_next_thread_info(child, &cookie, &info) == B_OK) {
		if (strcmp(info.name, name) == 0)
			return info.thread;
	}
	return -1;
}


static void
start_profiler(pid_t child, port_id nubPort, port_id replyPort,
	thread_id thread, area_id area)
{
	debug_nub_start_profiler message;
	memset(&message, 0, sizeof(message));
	message.reply_port = replyPort;
	message.thread = thread;
	message.interval = kInterval;
	message.sample_area = area;
	message.stack_depth = kStackDepth;
	message.variable_stack_depth = false;
	message.profile_kernel = true;
	status_t error = write_port(nubPort, B_DEBUG_MESSAGE_START_PROFILER,
		&message, sizeof(message));
	if (error != B_OK)
		fail(child, "write to the nub port: %s", strerror(error));

	debug_nub_start_profiler_reply reply;
	int32 code;
	ssize_t size = read_port_etc(replyPort, &code, &reply, sizeof(reply),
		B_RELATIVE_TIMEOUT, kReplyTimeout);
	if (size < 0)
		fail(child, "no B_DEBUG_START_PROFILER reply: %s", strerror(size));
	if (reply.error != B_OK) {
		fail(child, "thread %" B_PRId32 " could not be profiled: %s", thread,
			strerror(reply.error));
	}
}


/*!	Stops the profiler of \a thread and returns the number of ticks recorded
	into the sample area.
*/
static int32
stop_profiler(pid_t child, port_id nubPort, port_id replyPort,
	thread_id thread)
{
	debug_nub_stop_profiler message;
	message.reply_port = replyPort;
	message.thread = thread;
	status_t error = write_port(nubPort, B_DEBUG_MESSAGE_STOP_PROFILER,
		&message, sizeof(message));
	if (error != B_OK)
		fail(child, "write to the nub port: %s", strerror(error));

	debug_profiler_update reply;
	int32 code;
	ssize_t size = read_port_etc(replyPort, &code, &reply, sizeof(reply),
		B_RELATIVE_TIMEOUT, kReplyTimeout);
	if (size < 0)
		fail(child, "no B_DEBUG_STOP_PROFILER reply: %s", strerror(size));
	if (reply.origin.thread != thread) {
		fail(child, "thread %" B_PRId32 ": stopping the profiler failed: %s",
			thread, strerror(reply.origin.thread));
	}
	if (reply.stack_depth != kStackDepth || reply.variable_stack_depth)
		fail(child, "unexpected sample format");

	return reply.sample_count / kStackDepth;
}


int
main()
{
	// take the return addresses the stack traces must contain
	sProbe = true;
	outer();
	sProbe = false;
	if (sReturnIntoMid == 0 || sReturnIntoOuter == 0)
		fail(-1, "could not take the return addresses");

	pid_t child = fork();
	if (child < 0)
		fail(-1, "fork: %s", strerror(errno));
	if (child == 0)
		run_child();

	thread_id hotThread = -1;
	thread_id syscallThread = -1;
	bigtime_t deadline = system_time() + 5000000;
	while (hotThread < 0 || syscallThread < 0) {
		if (system_time() > deadline)
			fail(child, "the child's threads did not start");
		snooze(10000);
		hotThread = find_child_thread(child, "hot");
		syscallThread = find_child_thread(child, "syscall");
	}

	port_id debuggerPort = create_port(100, "profiler_stack_trace debugger");
	port_id replyPort = create_port(10, "profiler_stack_trace reply");
	if (debuggerPort < 0 || replyPort < 0)
		fail(child, "create_port failed");

	port_id nubPort = install_team_debugger(child, debuggerPort);
	if (nubPort < 0)
		fail(child, "install_team_debugger: %s", strerror(nubPort));

	addr_t* samples[2];
	area_id areas[2];
	for (int i = 0; i < 2; i++) {
		areas[i] = create_area("profiler_stack_trace samples",
			(void**)&samples[i], B_ANY_ADDRESS, kSampleAreaSize, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA);
		if (areas[i] < 0)
			fail(child, "create_area failed");
	}

	start_profiler(child, nubPort, replyPort, hotThread, areas[0]);
	start_profiler(child, nubPort, replyPort, syscallThread, areas[1]);
	if (resume_thread(hotThread) != B_OK
		|| resume_thread(syscallThread) != B_OK) {
		fail(child, "resume_thread failed");
	}
	snooze(kProfileTime);
	int32 hotTicks = stop_profiler(child, nubPort, replyPort, hotThread);
	int32 syscallTicks = stop_profiler(child, nubPort, replyPort,
		syscallThread);

	remove_team_debugger(child);
	kill(child, SIGKILL);
	waitpid(child, NULL, 0);

	// "hot": the user frames of outer() -> mid() -> hot()
	int32 callerTicks = 0;
	for (int32 tick = 0; tick < hotTicks; tick++) {
		addr_t* trace = samples[0] + tick * kStackDepth;
		for (int32 i = 0; i + 1 < kStackDepth; i++) {
			if (trace[i] == sReturnIntoMid
				&& trace[i + 1] == sReturnIntoOuter) {
				callerTicks++;
				break;
			}
		}
	}

	// "syscall": kernel frames followed by user frames
	int32 crossingTicks = 0;
	int32 badTicks = 0;
	for (int32 tick = 0; tick < syscallTicks; tick++) {
		addr_t* trace = samples[1] + tick * kStackDepth;
		bool kernel = false;
		bool user = false;
		bool bad = false;
		for (int32 i = 0; i < kStackDepth && trace[i] != 0; i++) {
			if (is_kernel_address(trace[i])) {
				bad |= user;
				kernel = true;
			} else
				user = true;
		}
		if (bad)
			badTicks++;
		else if (kernel && user)
			crossingTicks++;
	}

	printf("profiler_stack_trace: hot: %" B_PRId32 " of %" B_PRId32 " ticks "
		"with the callers, syscall: %" B_PRId32 " of %" B_PRId32 " ticks "
		"from the kernel into userland\n", callerTicks, hotTicks,
		crossingTicks, syscallTicks);

	if (hotTicks < kMinTicks || syscallTicks < kMinTicks)
		fail(-1, "too few ticks");
	if (callerTicks * 2 < hotTicks)
		fail(-1, "the callers of hot() are missing from most stack traces");
	if (crossingTicks == 0)
		fail(-1, "no stack trace went from the kernel into userland");
	if (badTicks != 0) {
		fail(-1, "%" B_PRId32 " stack traces had a kernel address after a "
			"user one", badTicks);
	}

	printf("PASS: profiler_stack_trace\n");
	return 0;
}
