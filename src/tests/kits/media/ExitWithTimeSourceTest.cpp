/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test: calling exit() while the application still holds a time
	source deadlocked in libmedia's static MediaRosterUndertaker.

	The undertaker held the roster init lock while it waited for the roster
	thread to quit; the roster's destructor releases the remaining time
	sources, and BMediaNode::Release() calls BMediaRoster::Roster(), which
	takes the same lock. SDL 1.2 games (airstrike, HaikuPorts #8862) run
	BApplication in a second thread, play sound through BSoundPlayer and quit
	with exit(), so they hung on quit.

	The test runs that scenario in a child team and fails if the child has not
	exited within ten seconds. Needs a running media_server.
*/


#include <Application.h>
#include <MediaRoster.h>
#include <TimeSource.h>

#include <OS.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const bigtime_t kTimeout = 10000000;


static status_t
run_application(void*)
{
	BApplication* application
		= new BApplication("application/x-vnd.RenkuOS-ExitWithTimeSourceTest");
	application->Run();
	return B_OK;
}


static int
child()
{
	// Like SDL 1.2: the BApplication runs in its own thread.
	thread_id appThread = spawn_thread(run_application, "application",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(appThread);
	while (be_app == NULL || be_app->IsLaunching())
		snooze(10000);

	status_t status;
	BMediaRoster* roster = BMediaRoster::Roster(&status);
	if (roster == NULL || status != B_OK) {
		fprintf(stderr, "child: no media roster: %s\n", strerror(status));
		return 2;
	}

	media_node timeSourceNode;
	status = roster->GetSystemTimeSource(&timeSourceNode);
	if (status != B_OK) {
		fprintf(stderr, "child: no system time source: %s\n",
			strerror(status));
		return 2;
	}

	// Keeps a BTimeSource in the TimeSourceObjectManager until the roster
	// goes away, as a BSoundPlayer does.
	BTimeSource* timeSource = roster->MakeTimeSourceFor(timeSourceNode);
	if (timeSource == NULL) {
		fprintf(stderr, "child: MakeTimeSourceFor() failed\n");
		return 2;
	}

	printf("child: holding time source %" B_PRId32 ", calling exit()\n",
		timeSource->ID());
	fflush(stdout);
	exit(0);
}


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "--child") == 0)
		return child();

	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (pid == 0) {
		execl(argv[0], argv[0], "--child", (char*)NULL);
		_exit(127);
	}

	bigtime_t deadline = system_time() + kTimeout;
	int childStatus = 0;
	while (true) {
		pid_t result = waitpid(pid, &childStatus, WNOHANG);
		if (result == pid)
			break;
		if (result < 0) {
			perror("waitpid");
			return 1;
		}
		if (system_time() > deadline) {
			kill(pid, SIGKILL);
			waitpid(pid, &childStatus, 0);
			printf("FAIL: the child did not exit within %d s (exit() "
				"deadlocked in libmedia)\n", (int)(kTimeout / 1000000));
			return 1;
		}
		snooze(100000);
	}

	if (!WIFEXITED(childStatus) || WEXITSTATUS(childStatus) != 0) {
		if (WIFEXITED(childStatus) && WEXITSTATUS(childStatus) == 2) {
			printf("SKIP: media_server not usable\n");
			return 0;
		}
		printf("FAIL: the child ended abnormally (status %#x)\n",
			childStatus);
		return 1;
	}

	printf("PASS: exit() with a time source returned in %.1f s\n",
		(system_time() - (deadline - kTimeout)) / 1000000.0);
	return 0;
}
