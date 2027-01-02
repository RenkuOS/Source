/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file server_restart_test.cpp
	\brief Tests that programs keep working when app_server is restarted.

	Usage: server_restart_test --restart-app_server

	WARNING: this kills app_server several times. The desktop disappears and
	comes back each time, and programs with an unfixed libbe may hang for good.
	Save your work, and be ready to restart the machine.

	The test itself never talks to app_server. It starts these programs, which
	make requests all the time, then kills app_server and checks that each of
	their threads completes requests with the new one:
	- \c main: the main thread asks for string widths. Nobody but itself could
	  wake it up if the reply never comes.
	- \c window: a window thread waits for replies on the link of its window.
	- \c bitmaps: threads create and delete bitmaps, while the main thread
	  reconnects many others (order of the bitmap list lock and AppServerLink).
	- \c pictures: the same for the list of pictures.
	- \c loopers: many mostly idle windows reconnect, while the main thread
	  reconnects bitmaps (order of the looper list lock and AppServerLink).
	- \c mixed: all kinds of requests in several threads.
	- \c cursors: a small window follows the mouse pointer, and shows the cursor
	  of a view, that of the application, and one that is set again each time.
	  All of them were created before the first restart. If its requests fail,
	  the wrong cursor is shown, or one could not be created without app_server.
	  Leave the mouse alone, and make sure that no screen saver is running or
	  starts.

	In every second round, the new app_server is killed as well as soon as the
	first thread has reached it, while the others are still reconnecting.

	For a stuck thread, the output tells whether it is within a request, and
	whether app_server died in it. A request begun later can wait for a lock, or
	for a reply: the port for requests of the application outlives app_server. A
	window stuck outside of its requests hangs while it reconnects.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <image.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Cursor.h>
#include <Font.h>
#include <InterfaceDefs.h>
#include <Message.h>
#include <OS.h>
#include <Picture.h>
#include <View.h>
#include <Window.h>


static const char* kKinds[] = {"main", "window", "bitmaps", "pictures",
	"loopers", "mixed", "cursors"};
static const int32 kKindCount = sizeof(kKinds) / sizeof(kKinds[0]);
static const int32 kMaxSlots = 16;
static const int32 kMaxRounds = 8;
static const uint32 kMsgTick = 'tick';

// A thread needs milliseconds to go on. The rest is for a slow machine on which
// the whole desktop starts again at the same time.
static const bigtime_t kProgressTimeout = 15000000;
static const bigtime_t kServerTimeout = 10000000;
// No new round starts after this, so that everything ends within a minute.
static const bigtime_t kRoundsTimeout = 20000000;


//! What a thread of a child reports. Only that thread writes to it.
struct Slot {
	char	name[B_OS_NAME_LENGTH];
	int32	requests;
		// odd while the thread is within a request
	int32	successes;
};

struct Child {
	Slot	slots[kMaxSlots];
	int32	slotCount;
	int32	ready;
	int32	restarted;
		// set by the parent

	// used by the parent only
	team_id	team;
	bool	failed;
	int32	interrupted;
	int32	requestsBefore[kMaxSlots];
	int32	successesBefore[kMaxSlots];
	bool	wasInterrupted[kMaxSlots];
};


// #pragma mark - child


static Child* sChild;


static Slot*
add_slot(const char* name)
{
	Slot* slot = &sChild->slots[sChild->slotCount];
	strlcpy(slot->name, name, sizeof(slot->name));
	atomic_add(&sChild->slotCount, 1);
	return slot;
}


static void
begin_request(Slot* slot)
{
	atomic_add(&slot->requests, 1);
}


static void
end_request(Slot* slot, bool success)
{
	atomic_add(&slot->requests, 1);
	if (success)
		atomic_add(&slot->successes, 1);
	else
		snooze(10000);
}


static void
request_string_width(Slot* slot)
{
	begin_request(slot);
	BFont font;
	end_request(slot, font.StringWidth("app_server") > 0);
}


static status_t
string_width_thread(void* slot)
{
	while (true) {
		request_string_width((Slot*)slot);
		snooze(500);
	}
	return B_OK;
}


static status_t
bitmap_thread(void* _slot)
{
	Slot* slot = (Slot*)_slot;
	while (true) {
		begin_request(slot);
		bool success;
		{
			BBitmap bitmap(BRect(0, 0, 15, 15), B_RGB32);
			success = bitmap.InitCheck() == B_OK && bitmap.Bits() != NULL;
			if (success)
				memset(bitmap.Bits(), 0x55, bitmap.BitsLength());
		}
		end_request(slot, success);
	}
	return B_OK;
}


/*!	Records a picture within another one and downloads both. A picture made from
	an archive could not be downloaded, as it has deleted those within.
*/
static bool
record_and_download_picture()
{
	BRect bounds(0, 0, 15, 15);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		return false;
	BView* view = new BView(bounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(view);

	BPicture inner;
	view->BeginPicture(&inner);
	view->FillRect(bounds);
	view->EndPicture();

	BPicture outer;
	view->BeginPicture(&outer);
	view->DrawPicture(&inner, B_ORIGIN);
	view->EndPicture();

	bitmap.Unlock();
	BMessage archive;
	return outer.Archive(&archive) == B_OK && archive.HasMessage("piclib");
}


static status_t
picture_thread(void* _slot)
{
	Slot* slot = (Slot*)_slot;
	while (true) {
		begin_request(slot);
		end_request(slot, record_and_download_picture());
		snooze(500);
	}
	return B_OK;
}


class TestWindow : public BWindow {
public:
	TestWindow(int32 index, bigtime_t pause)
		:
		BWindow(BRect(0, 0, 39, 19).OffsetByCopy(60 + index * 50, 60),
			"restart test", B_BORDERED_WINDOW, B_NOT_CLOSABLE | B_AVOID_FOCUS),
		fPause(pause)
	{
		char name[B_OS_NAME_LENGTH];
		snprintf(name, sizeof(name), "window %d", (int)index);
		fSlot = add_slot(name);
		fView = new BView(Bounds(), "view", B_FOLLOW_ALL, B_WILL_DRAW);
		AddChild(fView);
		Show();
		PostMessage(kMsgTick);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kMsgTick) {
			BWindow::MessageReceived(message);
			return;
		}

		begin_request(fSlot);
		fView->FillRect(fView->Bounds());
		fView->Sync();
		// The only simple request that tells whether app_server knows us
		end_request(fSlot, SetFlags(Flags()) == B_OK);
		snooze(fPause);
		PostMessage(kMsgTick);
	}

private:
	BView*		fView;
	Slot*		fSlot;
	bigtime_t	fPause;
};


/*!	Has three views, each of which must have another cursor when it is below the
	mouse pointer. The cursors are told apart by their hot spots.
*/
class CursorWindow : public BWindow {
public:
	CursorWindow()
		:
		BWindow(BRect(0, 0, kCount * kViewSize - 1, kViewSize - 1),
			"restart test", B_NO_BORDER_WINDOW_LOOK,
			B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_AVOID_FOCUS),
		fIndex(0),
		fCount(0),
		fAlwaysCreated(true)
	{
		static const char* kNames[] = {"view's cursor", "application's cursor",
			"cursor set again"};
		for (int32 i = 0; i < kCount; i++) {
			fSlots[i] = add_slot(kNames[i]);
			fViews[i] = new BView(BRect(0, 0, kViewSize - 1, kViewSize - 1)
				.OffsetByCopy(i * kViewSize, 0), kNames[i], B_FOLLOW_NONE,
				B_WILL_DRAW);
			AddChild(fViews[i]);
		}
		Sync();
			// app_server must have the views to set their cursors

		// The view must keep this cursor, though it is deleted here.
		BBitmap bitmap(BRect(0, 0, 15, 15), B_RGBA32);
		memset(bitmap.Bits(), 0xff, bitmap.BitsLength());
		BCursor viewCursor(&bitmap, HotSpot(0));
		fViews[0]->SetViewCursor(&viewCursor);

		memset(fData, 0xff, sizeof(fData));
		fData[0] = 16;
		fData[1] = 1;
		fData[2] = (uint8)HotSpot(1).y;
		fData[3] = (uint8)HotSpot(1).x;
		be_app->SetCursor(fData);

		fData[2] = (uint8)HotSpot(2).y;
		fData[3] = (uint8)HotSpot(2).x;
		fCursor = new BCursor(fData);

		Show();
		PostMessage(kMsgTick);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kMsgTick) {
			BWindow::MessageReceived(message);
			return;
		}

		begin_request(fSlots[fIndex]);
		CreateAndDeleteCursors();
		end_request(fSlots[fIndex], ShowsCursor(fIndex) && fAlwaysCreated);
		fIndex = (fIndex + 1) % kCount;
		snooze(20000);
		PostMessage(kMsgTick);
	}

private:
	static BPoint HotSpot(int32 index)
	{
		return BPoint(3 + index, 12 - index);
	}

	//!	None of this may harm fCursor, not even while app_server is gone.
	void CreateAndDeleteCursors()
	{
		BCursor copy(B_CURSOR_ID_GRAB);
		copy = *fCursor;

		// An unfixed libbe breaks fCursor with this even without a restart,
		// which must not keep the test from getting to the first one.
		if (atomic_get(&sChild->restarted) != 0)
			BCursor equal(fData);

		uint8 data[68];
		memcpy(data, fData, sizeof(data));
		data[4] = (uint8)(fCount++ % 255);
			// never 0xff, as in the others
		BCursor different(data);
		if (different.InitCheck() != B_OK)
			fAlwaysCreated = false;
	}

	bool ShowsCursor(int32 index)
	{
		if (index == 2)
			fViews[index]->SetViewCursor(fCursor);

		BPoint where;
		if (get_mouse(&where, NULL) != B_OK)
			return false;

		// When a window is shown, app_server looks up the cursor of the view
		// below the pointer, even if the mouse is not moved.
		Hide();
		MoveTo(where.x - index * kViewSize - kViewSize / 2,
			where.y - kViewSize / 2);
		Show();
		Sync();

		BPoint hotSpot;
		BBitmap* bitmap = NULL;
		if (get_mouse_bitmap(&bitmap, &hotSpot) != B_OK)
			return false;
		const bool matches = bitmap->Bounds() == BRect(0, 0, 15, 15)
			&& hotSpot == HotSpot(index);
		delete bitmap;
		return matches;
	}

private:
	enum {
		kCount = 3,
		kViewSize = 32
	};

	BView*		fViews[kCount];
	Slot*		fSlots[kCount];
	uint8		fData[68];
	BCursor*	fCursor;
		// made from fData
	int32		fIndex;
	uint32		fCount;
	bool		fAlwaysCreated;
};


class TestApp : public BApplication {
public:
	TestApp(bool makeRequests)
		:
		BApplication("application/x-vnd.Renku-ServerRestartTest"),
		fSlot(add_slot("main thread")),
		fMakeRequests(makeRequests)
	{
		PostMessage(kMsgTick);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kMsgTick) {
			BApplication::MessageReceived(message);
			return;
		}

		if (fMakeRequests)
			request_string_width(fSlot);
		else {
			atomic_add(&fSlot->successes, 1);
			snooze(10000);
		}
		PostMessage(kMsgTick);
	}

private:
	Slot*	fSlot;
	bool	fMakeRequests;
};


static status_t
parent_watcher(void* parent)
{
	team_info info;
	while (get_team_info((team_id)(addr_t)parent, &info) == B_OK)
		snooze(500000);
	kill_team(getpid());
	return B_OK;
}


static void
start_thread(thread_func function, const char* name)
{
	thread_id thread = spawn_thread(function, name, B_NORMAL_PRIORITY,
		add_slot(name));
	if (thread < 0 || resume_thread(thread) != B_OK)
		exit(1);
}


static int
run_child(const char* kind, area_id sharedArea, int32 index, team_id parent)
{
	void* address;
	if (clone_area("shared", &address, B_ANY_ADDRESS,
			B_READ_AREA | B_WRITE_AREA, sharedArea) < B_OK) {
		return 1;
	}
	sChild = (Child*)address + index;
	resume_thread(spawn_thread(parent_watcher, "parent watcher",
		B_NORMAL_PRIORITY, (void*)(addr_t)parent));

	const bool mixed = strcmp(kind, "mixed") == 0;
	const bool bitmaps = strcmp(kind, "bitmaps") == 0;
	const bool loopers = strcmp(kind, "loopers") == 0;

	TestApp app(mixed || strcmp(kind, "main") == 0);

	if (bitmaps || loopers || mixed) {
		// The more there are, the longer does reconnecting them take.
		for (int32 i = 0; i < 300; i++)
			new BBitmap(BRect(0, 0, 15, 15), B_RGB32);
	}
	if (bitmaps || mixed) {
		start_thread(bitmap_thread, "bitmaps 1");
		start_thread(bitmap_thread, "bitmaps 2");
	}
	if (mixed || strcmp(kind, "pictures") == 0)
		start_thread(picture_thread, "pictures");
	if (mixed)
		start_thread(string_width_thread, "string widths");

	const int32 windows = loopers ? 12 : mixed ? 3
		: strcmp(kind, "window") == 0 ? 1 : 0;
	for (int32 i = 0; i < windows; i++)
		new TestWindow(i, loopers ? 20000 : 0);
	if (strcmp(kind, "cursors") == 0)
		new CursorWindow();

	atomic_set(&sChild->ready, 1);
	app.Run();
	return 0;
}


// #pragma mark - parent


static Child* sChildren;


static team_id
find_server(team_id except)
{
	static const char* kName = "/servers/app_server";
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		char* end = strchr(info.args, ' ');
		if (end != NULL)
			*end = '\0';
		const size_t length = strlen(info.args);
		if (info.team != except && length >= strlen(kName)
			&& strcmp(info.args + length - strlen(kName), kName) == 0) {
			return info.team;
		}
	}
	return -1;
}


//!	Waits until launch_daemon has restarted app_server, or asks it to do so.
static team_id
wait_for_server(team_id old)
{
	const bigtime_t start = system_time();
	bigtime_t nextLaunch = start + 3000000;
	while (system_time() < start + kServerTimeout) {
		const team_id team = find_server(old);
		if (team >= 0)
			return team;
		if (system_time() > nextLaunch) {
			system("launch_roster start x-vnd.haiku-app_server "
				">/dev/null 2>&1");
			nextLaunch += 3000000;
		}
		snooze(10000);
	}
	return -1;
}


/*!	Kills app_server, and counts the requests that began before and did not
	end.
	\return whether it is gone.
*/
static bool
kill_server(team_id server)
{
	for (int32 i = 0; i < kKindCount; i++) {
		Child& child = sChildren[i];
		for (int32 j = 0; j < child.slotCount; j++)
			child.requestsBefore[j] = atomic_get(&child.slots[j].requests);
	}

	const bigtime_t start = system_time();
	kill_team(server);
	team_info info;
	while (get_team_info(server, &info) == B_OK) {
		if (system_time() > start + kServerTimeout)
			return false;
		snooze(1000);
	}

	for (int32 i = 0; i < kKindCount; i++) {
		Child& child = sChildren[i];
		for (int32 j = 0; j < child.slotCount; j++) {
			const int32 requests = atomic_get(&child.slots[j].requests);
			child.wasInterrupted[j] = (requests & 1) != 0
				&& requests == child.requestsBefore[j];
			if (child.wasInterrupted[j] && !child.failed)
				child.interrupted++;
			child.successesBefore[j] = atomic_get(&child.slots[j].successes);
		}
		atomic_set(&child.restarted, 1);
	}
	return true;
}


static bool
has_progress(const Child& child, int32 slot)
{
	return child.slots[slot].successes - child.successesBefore[slot] >= 2;
}


static void
fail_child(int32 index, int32 round, const char* reason)
{
	printf("round %d: %s: FAILED: %s\n", (int)round, kKinds[index], reason);
	fflush(stdout);
	sChildren[index].failed = true;
	kill_team(sChildren[index].team);
}


//!	Fails the children that crashed; they must not wait in the debugger.
static void
check_children(int32 round)
{
	for (int32 i = 0; i < kKindCount; i++) {
		if (sChildren[i].failed)
			continue;
		team_info info;
		if (get_team_info(sChildren[i].team, &info) != B_OK)
			fail_child(i, round, "the program is gone");
		else if (info.debugger_nub_thread >= 0)
			fail_child(i, round, "the program crashed or called debugger()");
	}
}


//!	Waits until one or all threads made progress since the last kill.
static bool
wait_for_progress(int32 round, bool all)
{
	const bigtime_t timeout = system_time() + kProgressTimeout;
	do {
		check_children(round);
		int32 waiting = 0;
		int32 done = 0;
		for (int32 i = 0; i < kKindCount; i++) {
			if (sChildren[i].failed)
				continue;
			// The main threads without requests don't need app_server.
			for (int32 j = 0; j < sChildren[i].slotCount; j++) {
				if (!has_progress(sChildren[i], j))
					waiting++;
				else if (sChildren[i].slots[j].requests > 0)
					done++;
			}
		}
		if (waiting == 0 || (!all && done > 0))
			return true;
		snooze(all ? 20000 : 1000);
	} while (system_time() < timeout);
	return false;
}


static void
report_stuck(int32 round)
{
	// To tell a thread that hangs from one whose requests all fail
	int32 requestsNow[kKindCount][kMaxSlots];
	for (int32 i = 0; i < kKindCount; i++) {
		for (int32 j = 0; j < sChildren[i].slotCount; j++)
			requestsNow[i][j] = atomic_get(&sChildren[i].slots[j].requests);
	}
	snooze(500000);

	for (int32 i = 0; i < kKindCount; i++) {
		Child& child = sChildren[i];
		if (child.failed)
			continue;
		int32 stuck = 0;
		for (int32 j = 0; j < child.slotCount; j++) {
			if (has_progress(child, j))
				continue;
			stuck++;
			const int32 requests = child.slots[j].requests;
			const char* state;
			if (requests != requestsNow[i][j])
				state = "runs, but its requests fail";
			else if ((requests & 1) == 0)
				state = "is stuck outside of its requests";
			else if (child.wasInterrupted[j]
				&& requests == child.requestsBefore[j]) {
				state = "is stuck in a request that app_server died in";
			} else
				state = "is stuck in a request it began later";
			printf("round %d: %s: \"%s\" %s\n", (int)round, kKinds[i],
				child.slots[j].name, state);
		}
		if (stuck > 0) {
			char reason[64];
			snprintf(reason, sizeof(reason), "%d of %d threads do not go on",
				(int)stuck, (int)child.slotCount);
			fail_child(i, round, reason);
		}
	}
}


static bool
start_children(area_id area)
{
	image_info image;
	int32 cookie = 0;
	do {
		if (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) != B_OK)
			return false;
	} while (image.type != B_APP_IMAGE);

	char areaString[16], parentString[16];
	snprintf(areaString, sizeof(areaString), "%d", (int)area);
	snprintf(parentString, sizeof(parentString), "%d", (int)getpid());

	for (int32 i = 0; i < kKindCount; i++) {
		char indexString[16];
		snprintf(indexString, sizeof(indexString), "%d", (int)i);
		const char* args[] = {image.name, "--child", areaString, indexString,
			parentString, NULL};
		thread_id thread = load_image(5, args, (const char**)environ);
		if (thread < 0)
			return false;
		// The team has the ID of its main thread.
		sChildren[i].team = thread;
		resume_thread(thread);
	}

	// Wait until they have created all of their threads.
	const bigtime_t timeout = system_time() + kProgressTimeout;
	for (int32 i = 0; i < kKindCount; i++) {
		while (atomic_get(&sChildren[i].ready) == 0) {
			if (system_time() > timeout)
				return false;
			snooze(20000);
		}
	}
	return true;
}


static const char*
run_rounds(int32& rounds)
{
	const bigtime_t start = system_time();
	team_id server = find_server(-1);
	if (server < 0)
		return "app_server is not running";

	while (rounds < kMaxRounds && system_time() - start < kRoundsTimeout) {
		const int32 round = rounds + 1;
		const bool twice = round % 2 == 0;
		for (int32 kill = 0; kill < (twice ? 2 : 1); kill++) {
			// Vary what the threads are doing when app_server dies.
			if (kill == 0)
				snooze(500000 + round * 13700);
			else if (!wait_for_progress(round, false))
				break;

			const team_id old = server;
			const bigtime_t killed = system_time();
			if (!kill_server(old))
				return "cannot kill app_server";
			server = wait_for_server(old);
			if (server < 0)
				return "app_server was not started again";
			printf("round %d: app_server %d killed, %d started after %d ms\n",
				(int)round, (int)old, (int)server,
				(int)((system_time() - killed) / 1000));
			fflush(stdout);
		}

		if (!wait_for_progress(round, true))
			report_stuck(round);
		rounds++;

		bool anyLeft = false;
		for (int32 i = 0; i < kKindCount; i++)
			anyLeft |= !sChildren[i].failed;
		if (!anyLeft)
			break;
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	if (argc == 5 && strcmp(argv[1], "--child") == 0) {
		const int32 index = atoi(argv[3]);
		if (index < 0 || index >= kKindCount)
			return 2;
		return run_child(kKinds[index], atoi(argv[2]), index, atoi(argv[4]));
	}
	if (argc != 2 || strcmp(argv[1], "--restart-app_server") != 0) {
		printf("usage: %s --restart-app_server\n"
			"This kills app_server several times and disrupts the desktop.\n",
			argv[0]);
		return 2;
	}

	void* address;
	const size_t size = (sizeof(Child) * kKindCount + B_PAGE_SIZE - 1)
		& ~(B_PAGE_SIZE - 1);
	area_id area = create_area("server restart test", &address, B_ANY_ADDRESS,
		size, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0) {
		printf("CANNOT RUN: no memory\n");
		return 2;
	}
	sChildren = (Child*)address;
	for (int32 i = 0; i < kKindCount; i++)
		sChildren[i].team = -1;

	int32 rounds = 0;
	const char* error = NULL;
	if (!start_children(area))
		error = "cannot start the programs";
	else if (!wait_for_progress(0, true)) {
		report_stuck(0);
		error = "the programs do not work even before the first restart";
	}
	for (int32 i = 0; error == NULL && i < kKindCount; i++) {
		if (sChildren[i].failed)
			error = "a program failed before the first restart";
	}
	if (error == NULL)
		error = run_rounds(rounds);

	int32 interrupted = 0;
	int32 failed = 0;
	for (int32 i = 0; i < kKindCount; i++) {
		if (sChildren[i].team < 0)
			continue;
		kill_team(sChildren[i].team);
		printf("%s: %d threads, %d requests interrupted: %s\n", kKinds[i],
			(int)sChildren[i].slotCount, (int)sChildren[i].interrupted,
			sChildren[i].failed ? "FAILED" : error != NULL ? "?" : "ok");
		interrupted += sChildren[i].interrupted;
		if (sChildren[i].failed)
			failed++;
	}

	// Never leave the machine without a desktop.
	if (wait_for_server(-1) < 0)
		printf("WARNING: app_server is not running!\n");

	if (error == NULL && failed == 0 && (rounds < 2 || interrupted == 0))
		error = "too few restarts, or none of them interrupted a request";
	if (error != NULL) {
		printf("CANNOT RUN: %s\n", error);
		return 2;
	}
	printf("%s: %d rounds, %d requests interrupted, %d of %d programs failed\n",
		failed == 0 ? "PASS" : "FAIL", (int)rounds, (int)interrupted,
		(int)failed, (int)kKindCount);
	return failed == 0 ? 0 : 1;
}
