/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file window_stack_errors_test.cpp
	\brief Tests that BWindowStack reports what app_server refuses.

	This tests libbe, not app_server. It shows three windows for a moment.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Messenger.h>
#include <Window.h>

#include <WindowStack.h>


static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
check(const char* name, status_t status, status_t expected)
{
	const bool ok = status == expected;
	printf("%s: %s: %s\n", ok ? "PASS" : "FAIL", name, strerror(status));
	fflush(stdout);
	if (!ok)
		sFailures++;
}


static BWindow*
open_window(float left, const char* title)
{
	BWindow* window = new BWindow(BRect(left, 100, left + 150, 200), title,
		B_TITLED_WINDOW, B_AVOID_FOCUS);
	window->Show();
	window->Sync();
	return window;
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-WindowStackErrors", &status);
	if (status != B_OK) {
		printf("CANNOT RUN: cannot connect to app_server\n");
		return 2;
	}

	BWindow* first = open_window(50, "first");
	BWindow* second = open_window(250, "second");
	BWindow* third = open_window(450, "third");

	first->Lock();
	{
		BWindowStack stack(first);
		check("add a window", stack.AddWindow(second), B_OK);
		if (stack.CountWindows() != 2 || !stack.HasWindow(second)) {
			printf("CANNOT RUN: the windows can't be stacked\n");
			_exit(2);
		}

		check("add it again", stack.AddWindow(second), B_MISMATCHED_VALUES);
		check("add a window at a position that doesn't exist",
			stack.AddWindowAt(third, 7), B_BAD_VALUE);
		check("add something that isn't a window",
			stack.AddWindow(be_app_messenger), B_BAD_VALUE);
		check("remove a window that doesn't exist", stack.RemoveWindowAt(7),
			B_BAD_VALUE);
		BMessenger messenger;
		check("the same, with a messenger",
			stack.RemoveWindowAt(7, &messenger), B_BAD_VALUE);
		check("the stack has not changed",
			stack.CountWindows() == 2 && !stack.HasWindow(third)
				? B_OK : B_ERROR, B_OK);

		check("remove a window", stack.RemoveWindowAt(1, &messenger), B_OK);
		check("it was the right one", messenger == BMessenger(second)
			&& stack.CountWindows() == 1 ? B_OK : B_ERROR, B_OK);
		check("add another one", stack.AddWindowAt(third, 0), B_OK);
		check("remove it", stack.RemoveWindowAt(1), B_OK);
	}
	first->Quit();
	second->Lock();
	second->Quit();
	third->Lock();
	third->Quit();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
