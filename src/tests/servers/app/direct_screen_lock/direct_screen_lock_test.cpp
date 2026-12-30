/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_screen_lock_test.cpp
	\brief Tests that app_server takes the screen back from an application that
	crashed or was killed.

	A BWindowScreen locks the screen while it is active: app_server doesn't draw
	to it then, and no other BWindowScreen gets it. This program lets another
	instance of itself lock the screen, with the message BWindowScreen sends, but
	without a window, or a change of the display mode or workspace. Then:

	- crashed: debug_server's message that it crashed is sent. The user has to
	  see the debugger's window now, although the application still exists.
	- killed: the application is killed.
	- killed, locked twice: the same, as with two BWindowScreens.

	Each time, this program must get the screen, and still have it when the other
	application is gone. app_server doesn't update the screen for about a second
	each time, while the test makes sure that the lock works.

	If "killed" fails, the screen stays locked, and app_server has to be
	restarted. Nothing else can unlock it.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>
#include <image.h>

#include <AppServerLink.h>
#include <RosterPrivate.h>
#include <ServerProtocol.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const char* const kSignature
	= "application/x-vnd.Renku-DirectScreenLock";

// app_server waits for the lock for one second at a time. It takes the screen
// back within milliseconds, the rest is for a slow machine under load.
static const bigtime_t kUnlockTimeout = 8 * 1000000LL;
static const bigtime_t kStartTimeout = 10 * 1000000LL;
static const bigtime_t kTimeout = 55 * 1000000LL;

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


//!	Does the same as BWindowScreen::_LockScreen().
static status_t
lock_screen(bool lock)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_DIRECT_SCREEN_LOCK);
	link.Attach<bool>(lock);

	int32 result;
	const status_t status = link.FlushWithReply(result);
	return status != B_OK ? status : result;
}


/*!	The other application: locks the screen \a count times, writes the result to
	\a port, and keeps the screen until the port is gone.
*/
static int
run_child(port_id port, int32 count)
{
	alarm(60);
		// in case app_server doesn't answer anymore

	status_t status;
	BApplication app(kSignature, &status);
	for (int32 i = 0; i < count && status == B_OK; i++)
		status = lock_screen(true);
	write_port(port, status, NULL, 0);

	port_info info;
	while (get_port_info(port, &info) == B_OK)
		snooze(20000);

	for (int32 i = 0; i < count; i++)
		lock_screen(false);
	return 0;
}


static bool
check(const char* path, const char* name, bool killed, int32 count)
{
	const port_id port = create_port(1, "direct screen lock test");
	char portString[16];
	char countString[16];
	snprintf(portString, sizeof(portString), "%d", (int)port);
	snprintf(countString, sizeof(countString), "%d", (int)count);
	const char* args[] = { path, portString, countString, NULL };
	const thread_id child = load_image(3, args, (const char**)environ);
		// also the ID of the team
	if (port < 0 || child < 0 || resume_thread(child) != B_OK)
		finish(kCannotRun, "%s: cannot start %s again", name, path);

	int32 locked = B_ERROR;
	ssize_t bytes = read_port_etc(port, &locked, NULL, 0, B_RELATIVE_TIMEOUT,
		kStartTimeout);
	if (bytes < 0 || locked != B_OK) {
		finish(kCannotRun, "%s: the application cannot lock the screen: %s. "
			"If another one has it, or an earlier test failed, restart "
			"app_server", name, strerror(bytes < 0 ? bytes : locked));
	}

	status_t status = lock_screen(true);
	if (status != B_TIMED_OUT) {
		finish(kCannotRun, "%s: locking the locked screen: %s, expected a "
			"timeout", name, strerror(status));
	}

	atomic_set(&sFailResult, kFailed);
	if (killed)
		kill_team(child);
	else
		BRoster::Private().ApplicationCrashed(child);

	const bigtime_t start = system_time();
	do {
		status = lock_screen(true);
	} while (status == B_TIMED_OUT && system_time() - start < kUnlockTimeout);
	printf("%s: locking the screen afterwards: %s after %.1f ms\n", name,
		strerror(status), (system_time() - start) / 1000.0);
	fflush(stdout);

	// Lets the child quit, if it still exists.
	delete_port(port);
	status_t exitValue;
	while (wait_for_thread(child, &exitValue) == B_INTERRUPTED)
		;
	if (status != B_OK)
		return false;

	// app_server must not take the screen from us when it cleans up.
	snooze(300000);
	status = lock_screen(false);
	if (status != B_OK) {
		printf("%s: unlocking the screen: %s\n", name, strerror(status));
		return false;
	}
	return true;
}


int
main(int argc, char** argv)
{
	if (argc == 3)
		return run_child(atoi(argv[1]), atoi(argv[2]));
	if (argc != 1)
		finish(kCannotRun, "usage: %s", argv[0]);

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app(kSignature, &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	// If this fails, the application itself still unlocks the screen, so the
	// others can run.
	const bool crashed = check(argv[0], "crashed", false, 1);

	if (!check(argv[0], "killed", true, 1)
		|| !check(argv[0], "killed, locked twice", true, 2)) {
		finish(kFailed, "a killed application keeps the screen; restart "
			"app_server");
	}
	if (!crashed)
		finish(kFailed, "a crashed application keeps the screen");
	finish(kPassed, "app_server takes the screen back");
	return kCannotRun;
}
