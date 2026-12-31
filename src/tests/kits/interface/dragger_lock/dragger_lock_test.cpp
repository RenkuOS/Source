/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	\file dragger_lock_test.cpp
	\brief BDragger::ShowAllDraggers() must not wait for AreDraggersDrawn()
	while that waits for the link to app_server.

	One thread calls each of them, while the main thread holds the link, so
	that they get it in the order that made them wait for each other. The
	setting is only set to what it is already.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Dragger.h>
#include <OS.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


static bool sVisible;


static status_t
set_draggers(void*)
{
	return sVisible ? BDragger::ShowAllDraggers() : BDragger::HideAllDraggers();
}


static status_t
get_draggers(void*)
{
	return BDragger::AreDraggersDrawn() == sVisible ? B_OK : B_ERROR;
}


static status_t
watchdog(void*)
{
	snooze(10000000);
	printf("FAIL: the threads wait for each other\n");
	fflush(stdout);
	_exit(1);
	return B_OK;
}


int
main()
{
	status_t status;
	BApplication app("application/x-vnd.RenkuOS-dragger-lock-test", &status);
	if (status != B_OK) {
		printf("CANNOT RUN: no connection to app_server\n");
		return 2;
	}

	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));
	thread_id setter = spawn_thread(set_draggers, "setter", B_NORMAL_PRIORITY,
		NULL);
	thread_id getter = spawn_thread(get_draggers, "getter", B_NORMAL_PRIORITY,
		NULL);

	{
		BPrivate::AppServerLink link;
		link.StartMessage(AS_GET_SHOW_ALL_DRAGGERS);
		int32 code;
		if (link.FlushWithReply(code) != B_OK || code != B_OK
			|| link.Read<bool>(&sVisible) != B_OK) {
			printf("CANNOT RUN: the setting can't be read\n");
			return 2;
		}

		// The setter is the first in line for the link. The getter comes after
		// it, and holds the lock of the draggers meanwhile.
		resume_thread(setter);
		snooze(500000);
		resume_thread(getter);
		snooze(500000);
	}

	status_t setStatus = B_ERROR;
	status_t getStatus = B_ERROR;
	wait_for_thread(setter, &setStatus);
	wait_for_thread(getter, &getStatus);

	bool ok = setStatus == B_OK && getStatus == B_OK;
	printf("%s: both threads are done\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
