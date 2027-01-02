/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file failed_window_creation_test.cpp
	\brief Tests that app_server survives a window it cannot create.

	app_server needs a port for each window. The only way for a client to make
	that fail is to use up all ports of the system, so this is what the test
	does, for as short as possible: it first takes all but a few of them, and
	then the rest, asks for a window, and gives the last ones back as soon as
	the answer is there, or after some 50 ms. It talks to app_server directly,
	since creating a BWindow needs ports in the client, too.

	Whoever else needs a port in that moment doesn't get one: an application
	that starts, or opens a window, may fail. Don't run this on a machine that
	is in use. The kernel frees the ports if the test dies.

	The window is never shown.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>
#include <Window.h>

#include <AppServerLink.h>
#include <PortLink.h>
#include <ServerProtocol.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const char* const kSignature
	= "application/x-vnd.Renku-FailedWindowCreation";

// The number of ports left to the others until the last moment.
static const int32 kReserve = 100;
// app_server usually answers within a millisecond.
static const bigtime_t kHoldTime = 50000;
// Somebody else may free a port in time for the window.
static const int32 kAttempts = 10;

// The test takes less than a second. The rest is for a slow machine under load.
static const bigtime_t kReplyTimeout = 10 * 1000000LL;
static const bigtime_t kTimeout = 40 * 1000000LL;

static team_id sServer = -1;
static int32 sFailResult = kCannotRun;
	// what it means if app_server crashes or hangs now
static int32 sFinished;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* format, ...)
{
	// The watchdog and the main thread may both get here.
	if (atomic_add(&sFinished, 1) != 0) {
		while (true)
			snooze(1000000);
	}

	printf("%s: ", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN");
	va_list args;
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	fflush(stdout);
	_exit(result);
}


static void
check_server()
{
	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(atomic_get(&sFailResult), "app_server is gone");
	if (info.debugger_nub_thread >= 0)
		finish(atomic_get(&sFailResult), "app_server is in the debugger");
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		if (sServer >= 0)
			check_server();
	}
	finish(atomic_get(&sFailResult), "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
}


static void
prepare_request(BPrivate::PortLink& link, port_id looperPort)
{
	link.StartMessage(AS_CREATE_WINDOW);
	link.Attach<BRect>(BRect(100, 100, 120, 120));
	link.Attach<uint32>((uint32)B_TITLED_WINDOW_LOOK);
	link.Attach<uint32>((uint32)B_NORMAL_WINDOW_FEEL);
	link.Attach<uint32>(B_NOT_CLOSABLE | B_AVOID_FOCUS);
	link.Attach<uint32>(B_CURRENT_WORKSPACE);
	link.Attach<int32>(-1);
		// no handler
	link.Attach<port_id>(link.ReceiverPort());
	link.Attach<port_id>(looperPort);
	if (link.AttachString("failed window test") != B_OK)
		finish(kCannotRun, "cannot build the request");
}


//!	Deletes the window whose creation \a link has just been told about.
static void
delete_window(BPrivate::PortLink& link)
{
	port_id windowPort;
	if (link.Read<port_id>(&windowPort) != B_OK)
		finish(kCannotRun, "app_server sent no port for the window");

	BPrivate::PortLink windowLink(windowPort, link.ReceiverPort());
	windowLink.StartMessage(AS_DELETE_WINDOW);
	int32 code;
	if (windowLink.Flush(kReplyTimeout) != B_OK
		|| windowLink.GetNextMessage(code, kReplyTimeout) != B_OK) {
		check_server();
		finish(atomic_get(&sFailResult), "cannot delete the window");
	}
}


//!	Creates a window while there are enough ports.
static void
check_creation(BPrivate::PortLink& link, port_id looperPort)
{
	prepare_request(link, looperPort);
	int32 code = B_ERROR;
	status_t status = link.Flush(kReplyTimeout);
	if (status == B_OK)
		status = link.GetNextMessage(code, kReplyTimeout);
	check_server();
	if (status != B_OK || code != B_OK) {
		finish(atomic_get(&sFailResult), "cannot create a window with free "
			"ports: %s", strerror(status != B_OK ? status : code));
	}
	delete_window(link);
}


static void
delete_ports(const port_id* ports, int32 count)
{
	for (int32 i = 0; i < count; i++)
		delete_port(ports[i]);
}


int
main()
{
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app(kSignature, &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	port_id serverPort;
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
		serverPort = link.SenderPort();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	const port_id replyPort = create_port(10, "failed window reply");
	const port_id looperPort = create_port(10, "failed window looper");
	if (replyPort < 0 || looperPort < 0)
		finish(kCannotRun, "cannot create the ports of the window");
	BPrivate::PortLink link(serverPort, replyPort);
	check_creation(link, looperPort);

	system_info info;
	if (get_system_info(&info) != B_OK)
		finish(kCannotRun, "cannot get the number of ports");
	port_id* ports = (port_id*)malloc(info.max_ports * sizeof(port_id));
	if (ports == NULL)
		finish(kCannotRun, "no memory");

	// Don't get interrupted while there are no ports.
	set_thread_priority(find_thread(NULL), B_URGENT_DISPLAY_PRIORITY);

	int32 count = 0;
	while (info.used_ports + kReserve < info.max_ports) {
		const port_id port = create_port(1, "failed window filler");
		if (port < 0)
			finish(kCannotRun, "cannot create a port: %s", strerror(port));
		ports[count++] = port;
		get_system_info(&info);
	}
	printf("%d of %d ports in use, %d of them taken by this test\n",
		(int)info.used_ports, (int)info.max_ports, (int)count);
	fflush(stdout);

	bool refused = false;
	for (int32 attempt = 1; attempt <= kAttempts && !refused; attempt++) {
		prepare_request(link, looperPort);
		atomic_set(&sFailResult, kFailed);

		int32 last = count;
		port_id port = B_OK;
		const bigtime_t start = system_time();
		while (last < (int32)info.max_ports
			&& (port = create_port(1, "failed window filler")) >= 0) {
			ports[last++] = port;
		}

		int32 code = B_ERROR;
		status = link.Flush(kHoldTime);
		if (status == B_OK)
			status = link.GetNextMessage(code, kHoldTime);
		delete_ports(ports + count, last - count);
		const bigtime_t held = system_time() - start;

		if (port != B_NO_MORE_PORTS)
			finish(kCannotRun, "the ports did not run out");
		if (status == B_TIMED_OUT) {
			check_server();
			status = link.GetNextMessage(code, kReplyTimeout);
		}
		check_server();
		if (status != B_OK) {
			finish(kFailed, "no answer from app_server: %s",
				strerror(status));
		}

		printf("attempt %d: no free ports for %.1f ms, creating the window: "
			"%s\n", (int)attempt, held / 1000.0, strerror(code));
		fflush(stdout);
		if (code == B_OK)
			delete_window(link);
		else if (code == B_NO_MORE_PORTS)
			refused = true;
		else
			finish(kCannotRun, "the window failed for another reason");
	}
	delete_ports(ports, count);

	if (!refused) {
		finish(kCannotRun, "app_server always got a port, the machine is too "
			"busy");
	}

	check_creation(link, looperPort);
	finish(kPassed, "app_server refused the window, and creates others");
	return kCannotRun;
}
