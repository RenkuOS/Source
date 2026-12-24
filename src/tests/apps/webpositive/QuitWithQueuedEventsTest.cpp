/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Quits WebPositive while its browser window still has mouse wheel and key
	events queued.

	When the application quits, BrowserApp::QuitRequested() calls each
	browser window's QuitRequested(), which drops the current web view, and
	then Quit(), which only posts _QUIT_ to the window. Events that are already
	in the window's queue are dispatched before that, and
	BrowserWindow::DispatchMessage() used CurrentWebView() without checking it
	(ticket #20105: a crash in BView::GetMouse() on quit).

	Usage: QuitWithQueuedEventsTest [<WebPositive binary> [<rounds>]]

	Each round starts the binary as a child, waits for its browser window,
	sends B_QUIT_REQUESTED to the application while another thread keeps
	filling the window's queue, and checks that the child exits normally.
	Run it with the debug_server default_action set to "report" or "kill",
	so a crash ends the child instead of waiting in an alert.
*/


#include <Application.h>
#include <InterfaceDefs.h>
#include <Messenger.h>
#include <OS.h>
#include <String.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const char* kDefaultBinary = "/boot/system/apps/WebPositive";
static volatile bool sStopFlood;


static bool
find_browser_window(BMessenger& app, BMessenger& window)
{
	for (int32 index = 0; index < 32; index++) {
		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Title");
		request.AddSpecifier("Window", index);
		BMessage reply;
		if (app.SendMessage(&request, &reply, 1000000, 1000000) != B_OK)
			continue;
		const char* title;
		if (reply.FindString("result", &title) != B_OK) {
			int32 error;
			if (reply.FindInt32("error", &error) == B_OK
				&& error == B_BAD_INDEX) {
				break;
			}
			continue;
		}
		// Browser windows are named after the page, followed by the
		// application name; the other windows ("Downloads", "Settings", ...)
		// are not.
		BString string(title);
		if (string.FindFirst("WebPositive") < 0 || string == "WebPositive")
			continue;

		request.MakeEmpty();
		request.what = B_GET_PROPERTY;
		request.AddSpecifier("Messenger");
		request.AddSpecifier("Window", index);
		reply.MakeEmpty();
		if (app.SendMessage(&request, &reply, 1000000, 1000000) == B_OK
			&& reply.FindMessenger("result", &window) == B_OK) {
			return true;
		}
	}
	return false;
}


static status_t
flood_thread(void* data)
{
	BMessenger window = *(BMessenger*)data;
	int32 sent = 0;
	while (!sStopFlood) {
		BMessage wheel(B_MOUSE_WHEEL_CHANGED);
		wheel.AddInt64("when", system_time());
		wheel.AddFloat("be:wheel_delta_x", 0.0f);
		wheel.AddFloat("be:wheel_delta_y", 1.0f);
		status_t status = window.SendMessage(&wheel, (BHandler*)NULL, 0);

		BMessage key(B_KEY_DOWN);
		key.AddInt64("when", system_time());
		key.AddInt32("modifiers", 0);
		key.AddInt32("key", 0x01);
		key.AddString("bytes", "\x1b");
		key.AddInt32("raw_char", B_ESCAPE);
		if (status == B_OK)
			status = window.SendMessage(&key, (BHandler*)NULL, 0);

		if (status == B_OK)
			sent++;
		else if (status == B_WOULD_BLOCK || status == B_TIMED_OUT)
			snooze(100);
		else
			break;
	}
	return sent;
}


// Returns 0 when the child exited normally, 1 when it crashed or hung.
static int
run_round(const char* binary, int round)
{
	pid_t child = fork();
	if (child < 0) {
		perror("fork");
		return 1;
	}
	if (child == 0) {
		int devNull = open("/dev/null", O_WRONLY);
		if (devNull >= 0) {
			dup2(devNull, STDOUT_FILENO);
			dup2(devNull, STDERR_FILENO);
		}
		execl(binary, binary, "about:blank", (char*)NULL);
		_exit(127);
	}

	// The child is the team; wait for its browser window.
	BMessenger app(NULL, (team_id)child);
	BMessenger window;
	bigtime_t deadline = system_time() + 30000000;
	while (!find_browser_window(app, window)) {
		if (system_time() > deadline) {
			printf("round %d: no browser window after 30 s\n", round);
			kill(child, SIGKILL);
			waitpid(child, NULL, 0);
			return 1;
		}
		app = BMessenger(NULL, (team_id)child);
		snooze(200000);
	}
	snooze(500000);

	sStopFlood = false;
	thread_id flooder = spawn_thread(flood_thread, "flood", B_NORMAL_PRIORITY,
		&window);
	resume_thread(flooder);
	snooze(20000);

	app.SendMessage(B_QUIT_REQUESTED);

	int status = 0;
	pid_t result = 0;
	deadline = system_time() + 30000000;
	while ((result = waitpid(child, &status, WNOHANG)) == 0
		&& system_time() < deadline) {
		snooze(50000);
	}
	sStopFlood = true;
	status_t sent;
	wait_for_thread(flooder, &sent);

	if (result == 0) {
		printf("round %d: FAIL, still running 30 s after quit (crashed into "
			"the debugger or hung), %" B_PRId32 " event pairs sent\n", round,
			sent);
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
		return 1;
	}
	if (WIFSIGNALED(status)) {
		printf("round %d: FAIL, killed by signal %d (crash), %" B_PRId32
			" event pairs sent\n", round, WTERMSIG(status), sent);
		return 1;
	}
	printf("round %d: exited with status %d, %" B_PRId32 " event pairs sent\n",
		round, WEXITSTATUS(status), sent);
	return WEXITSTATUS(status) == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	const char* binary = argc > 1 ? argv[1] : kDefaultBinary;
	int rounds = argc > 2 ? atoi(argv[2]) : 10;

	BApplication application(
		"application/x-vnd.RenkuOS-QuitWithQueuedEventsTest");

	int failures = 0;
	for (int round = 1; round <= rounds; round++)
		failures += run_round(binary, round);

	printf("%d of %d rounds failed\n", failures, rounds);
	return failures == 0 ? 0 : 1;
}
