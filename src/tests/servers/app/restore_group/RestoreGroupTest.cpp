/*
 * Copyright 2026 RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Regression test: app_server must check the tab counts of an archived
	Stack & Tile group before it creates the tabs. It did so for any count,
	with all windows locked, in a time that grows with the square of the count.
	Also, bad messages must get a reply if, and only if, the sender waits.

	Usage: RestoreGroupTest [--vm] [count]

	The desktop stands still for a moment for each of the first two cases if
	the fix is missing. "count" (default 20000) sets for how long; the times
	are printed.

	--vm adds a case that leaves a window in two places of a group if the fix
	is missing. app_server may then use a deleted window, so run it only where
	it may crash.

	It needs a running desktop and shows two windows for a moment. It exits
	with 0 on success and 1 on failure.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Message.h>
#include <Window.h>

#include <DesktopLink.h>
#include <ServerProtocol.h>
#include <StackAndTilePrivate.h>
#include <WindowStack.h>


using namespace BPrivate;


static const bigtime_t kReplyTimeout = 120 * 1000000LL;

static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	fflush(stdout);
	if (!ok)
		sFailures++;
}


/*!	Flushes the link and waits for the reply's code. Leaves the program if there
	is none, as nothing that follows could be trusted.
*/
static status_t
wait_for_reply(DesktopLink& link)
{
	int32 code = B_ERROR;
	status_t status = link.Flush(kReplyTimeout, true);
	if (status == B_OK)
		status = link.GetNextMessage(code, kReplyTimeout);
	if (status != B_OK) {
		printf("FAIL: no reply from app_server: %s\n", strerror(status));
		exit(1);
	}
	return code;
}


static void
start_message(DesktopLink& link, int32 what)
{
	link.StartMessage(AS_TALK_TO_DESKTOP_LISTENER);
	link.Attach<port_id>(link.ReceiverPort());
	link.Attach<int32>(kMagicSATIdentifier);
	link.Attach<int32>(what);
}


static status_t
restore_group(const BMessage& archive)
{
	ssize_t size = archive.FlattenedSize();
	char* buffer = (char*)malloc(size);
	if (buffer == NULL || archive.Flatten(buffer, size) != B_OK) {
		printf("FAIL: could not flatten the archive\n");
		exit(1);
	}

	DesktopLink link;
	start_message(link, kRestoreGroup);
	link.Attach<int32>(size);
	link.Attach(buffer, size);
	free(buffer);

	bigtime_t start = system_time();
	status_t status = wait_for_reply(link);
	printf("      %s after %lld ms\n", strerror(status),
		(long long)(system_time() - start) / 1000);
	return status;
}


/*!	Gets the archive of the group that \a id is in. Single windows are not
	archived.
*/
static bool
save_group(int64 id, BMessage& group)
{
	DesktopLink link;
	start_message(link, kSaveAllGroups);
	int32 size;
	if (wait_for_reply(link) != B_OK || link.Read<int32>(&size) != B_OK
		|| size <= 0)
		return false;

	char* buffer = (char*)malloc(size);
	BMessage groups;
	bool ok = buffer != NULL && link.Read(buffer, size) == B_OK
		&& groups.Unflatten(buffer) == B_OK;
	free(buffer);
	if (!ok)
		return false;

	for (int32 i = 0; groups.FindMessage("group", i, &group) == B_OK; i++) {
		BMessage area;
		for (int32 j = 0; group.FindMessage("area", j, &area) == B_OK; j++) {
			int64 window;
			for (int32 k = 0; area.FindInt64("window", k, &window) == B_OK;
				k++) {
				if (window == id)
					return true;
			}
		}
	}
	return false;
}


static BMessage
make_group(int32 hTabs, int32 vTabs)
{
	BMessage group;
	group.AddInt32("htab_count", hTabs);
	group.AddInt32("vtab_count", vTabs);
	return group;
}


static void
add_area(BMessage& group, int32 left, int32 right, int64 window1 = 0,
	int64 window2 = 0)
{
	BMessage area;
	area.AddInt32("left_tab", left);
	area.AddInt32("right_tab", right);
	area.AddInt32("top_tab", 0);
	area.AddInt32("bottom_tab", 1);
	if (window1 != 0)
		area.AddInt64("window", window1);
	if (window2 != 0)
		area.AddInt64("window", window2);
	group.AddMessage("area", &area);
}


static int32
count_areas(const BMessage& group)
{
	type_code type;
	int32 count = 0;
	group.GetInfo("area", &type, &count);
	return count;
}


static BWindow*
create_window(float left, const char* title, int64* _id)
{
	BWindow* window = new BWindow(BRect(left, 100, left + 200, 250), title,
		B_TITLED_WINDOW, B_AVOID_FOCUS);
	window->Show();
	window->Sync();

	BMessage settings;
	if (window->GetDecoratorSettings(&settings) != B_OK
		|| settings.FindInt64("window_id", _id) != B_OK) {
		printf("FAIL: no Stack & Tile id for a window\n");
		exit(1);
	}
	return window;
}


static bool
is_stacked(BWindow* window, BWindow* other)
{
	window->Lock();
	bool stacked = BWindowStack(window).HasWindow(other);
	window->Unlock();
	return stacked;
}


static bool
unstack(BWindow* window)
{
	window->Lock();
	status_t status = BWindowStack(window).RemoveWindowAt(1);
	window->Unlock();
	return status == B_OK;
}


static void
test_bad_counts(int32 count)
{
	printf("counts of %d without an area:\n", (int)count);
	check(restore_group(make_group(count, 0)) != B_OK,
		"too many horizontal tabs are refused");
	check(restore_group(make_group(0, count)) != B_OK,
		"too many vertical tabs are refused");

	BMessage group = make_group(-1, 2);
	add_area(group, 0, 1);
	check(restore_group(group) == B_BAD_VALUE, "a negative count is refused");

	group = make_group(2, 3);
	add_area(group, 0, 1);
	check(restore_group(group) == B_BAD_VALUE,
		"one tab more than the area can have is refused");

	group = make_group(2, 2);
	add_area(group, 0, 2);
	check(restore_group(group) == B_BAD_VALUE,
		"an area with a tab that does not exist is refused");

	group = make_group(2, 2);
	add_area(group, 0, 1);
	check(restore_group(group) == B_OK,
		"an area whose windows are gone is accepted");
}


static void
test_windows(bool vm)
{
	int64 id1;
	int64 id2;
	BWindow* window1 = create_window(100, "Restore group 1", &id1);
	BWindow* window2 = create_window(400, "Restore group 2", &id2);
	if (id1 == id2) {
		printf("FAIL: both windows have the same id, run the test again\n");
		exit(1);
	}

	BMessage group = make_group(2, 2);
	add_area(group, 0, 1, id1, id2);
	check(restore_group(group) == B_OK && is_stacked(window1, window2),
		"two stacked windows are restored");

	BMessage saved;
	bool ok = save_group(id1, saved);
	check(ok && unstack(window1) && !is_stacked(window1, window2)
			&& restore_group(saved) == B_OK && is_stacked(window1, window2),
		"a group saved by app_server is restored");
	check(unstack(window1), "the windows are separated again");

	if (vm) {
		group = make_group(2, 3);
		add_area(group, 0, 1, id1);
		add_area(group, 1, 2, id1);
		check(restore_group(group) == B_OK && !save_group(id1, saved),
			"a window named twice is added once");
	}

	// Side by side: the areas share three of their edges.
	group = make_group(2, 3);
	add_area(group, 0, 1, id1);
	add_area(group, 1, 2, id2);
	check(restore_group(group) == B_OK && save_group(id1, saved)
			&& count_areas(saved) == 2 && saved.FindInt32("htab_count") == 2
			&& saved.FindInt32("vtab_count") == 3,
		"two tiled windows are restored");

	window1->Lock();
	window1->Quit();
	window2->Lock();
	window2->Quit();
}


static void
test_replies()
{
	// The message ends before the archive that it announces.
	DesktopLink link;
	start_message(link, kRestoreGroup);
	link.Attach<int32>(100);
	int32 code = B_OK;
	status_t status = link.Flush(kReplyTimeout, true);
	if (status == B_OK)
		status = link.GetNextMessage(code, 5000000);
	check(status == B_OK && code != B_OK,
		"a group without an archive gets an error");

	int64 id;
	BWindow* window = create_window(100, "Replies", &id);
	window->Lock();
	{
		BWindowStack stack(window);
		stack.RemoveWindow(BMessenger());
		check(stack.CountWindows() == 1,
			"removing an unknown window does not leave a reply behind");
	}
	window->Quit();
}


int
main(int argc, char** argv)
{
	bool vm = false;
	int32 count = 20000;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--vm") == 0)
			vm = true;
		else
			count = atoi(argv[i]);
	}
	if (count < 1 || count > 100000) {
		fprintf(stderr, "count must be from 1 to 100000\n");
		return 1;
	}

	BApplication app("application/x-vnd.RenkuOS-RestoreGroupTest");

	test_bad_counts(count);
	test_windows(vm);
	test_replies();

	printf("%s\n", sFailures == 0 ? "all passed" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
