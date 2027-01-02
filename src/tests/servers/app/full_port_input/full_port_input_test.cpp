/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file full_port_input_test.cpp
	\brief Tests that a window gets the releases of mouse buttons and keys that
		happened while its message port was full.

	app_server doesn't wait when there is no room for an event in the port of a
	window. This program fills the port of its window from the window thread,
	which then can't read it, lets some events happen, and checks that all of
	them arrive once and in order after it reads its port again.

	The events are written to the port input_server sends its events to. To do
	no harm wherever they end up, there are only releases of a mouse button and
	of a key without a code, and changes of the modifiers to what they are
	already. Nothing is ever pressed. The window opens below the mouse pointer,
	as the button is released where the pointer is, and so the pointer doesn't
	have to move. Nothing is sent unless the window is active and has the
	pointer, and no button or modifier key is pressed.

	The events are sent with room in the port first; if they don't arrive then,
	the test can't tell anything.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <MessagePrivate.h>
#include <MessengerPrivate.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const uint32 kSendEvents = 'send';
static const uint32 kSendEventsWhenFull = 'full';

static const char* const kEventPortName = "input server target";
	// created by input_server for app_server
static const char* const kNumberField = "test:number";
static const int32 kEventCount = 12;

static const bigtime_t kTimeout = 45 * 1000000LL;
	// for everything, should a wait in libbe never end
static const bigtime_t kWaitTimeout = 5 * 1000000LL;
	// An answer takes milliseconds, this is for a slow machine under load.

static team_id sServer = -1;
static int32 sFailureResult = kCannotRun;
	// what it means if app_server crashes or hangs now
static int32 sFinished;


/*!	Prints the result and exits at once: the other threads may be waiting for
	app_server in libbe.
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


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);

		// By default, debug_server doesn't kill a crashed app_server, but
		// keeps it in a debugger on the console.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK)
			finish(atomic_get(&sFailureResult), "app_server is gone");
		if (info.debugger_nub_thread >= 0) {
			finish(atomic_get(&sFailureResult),
				"app_server is in the debugger");
		}
	}
	finish(atomic_get(&sFailureResult), "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
}


static bool
is_full(port_id port)
{
	port_info info;
	return get_port_info(port, &info) == B_OK
		&& info.queue_count >= info.capacity;
}


/*!	Leaves no room in the port of the window. The looper ignores messages
	without data.
*/
static void
fill_port(port_id port)
{
	status_t status;
	do {
		status = write_port_etc(port, 'fill', NULL, 0, B_RELATIVE_TIMEOUT, 0);
	} while (status == B_OK || status == B_INTERRUPTED);

	if (status != B_WOULD_BLOCK || !is_full(port))
		finish(kCannotRun, "cannot fill the port: %s", strerror(status));
}


/*!	Waits until \a value is at least \a minimum. */
static bool
wait_for(int32* value, int32 minimum)
{
	const bigtime_t end = system_time() + kWaitTimeout;
	while (atomic_get(value) < minimum) {
		if (system_time() > end)
			return false;
		snooze(10000);
	}
	return true;
}


/*!	Sends the event with this number to app_server, as input_server does. */
static void
send_event(port_id port, team_id team, int32 number, BPoint where,
	const key_info& keyInfo)
{
	// The change of the modifiers comes first: app_server looks for the active
	// window then, and sends the release of a key to the same one.
	static const uint32 kEvents[]
		= { B_MODIFIERS_CHANGED, B_MOUSE_UP, B_KEY_UP };

	BMessage event(kEvents[number % 3]);
	event.AddInt64("when", system_time());
	event.AddInt32("modifiers", keyInfo.modifiers);
	event.AddInt32(kNumberField, number);
	if (event.what == B_MOUSE_UP) {
		event.AddPoint("where", where);
		event.AddInt32("buttons", 0);
	} else {
		event.AddData("states", B_UINT8_TYPE, keyInfo.key_states,
			sizeof(keyInfo.key_states));
		if (event.what == B_KEY_UP) {
			event.AddInt32("key", 0);
			event.AddInt32("raw_char", 0);
		} else
			event.AddInt32("be:old_modifiers", keyInfo.modifiers);
	}

	BMessenger reply;
	status_t status = BMessage::Private(event).SendMessage(port, team, 0,
		1000000, false, reply);
	if (status != B_OK)
		finish(kCannotRun, "cannot send an event: %s", strerror(status));
}


class TestView : public BView {
public:
	TestView(BRect frame)
		:
		BView(frame, "view", B_FOLLOW_ALL, B_WILL_DRAW),
		fHasPointer(0)
	{
	}

	virtual void MouseMoved(BPoint where, uint32 transit,
		const BMessage* dragMessage)
	{
		atomic_set(&fHasPointer,
			transit == B_ENTERED_VIEW || transit == B_INSIDE_VIEW ? 1 : 0);
	}

	int32	fHasPointer;
};


class TestWindow : public BWindow {
public:
	TestWindow(BRect frame, port_id eventPort, team_id eventTeam)
		:
		BWindow(frame, "Full port test", B_NO_BORDER_WINDOW_LOOK,
			B_FLOATING_ALL_WINDOW_FEEL, B_NOT_CLOSABLE | B_NOT_RESIZABLE),
		fView(new TestView(Bounds())),
		fActive(0),
		fPort(-1),
		fEventPort(eventPort),
		fEventTeam(eventTeam),
		fSentCount(0),
		fReceivedCount(0)
	{
		BMessenger messenger(this);
		fPort = BMessenger::Private(messenger).Port();
		AddChild(fView);
	}

	virtual void WindowActivated(bool active)
	{
		atomic_set(&fActive, active ? 1 : 0);
	}

	virtual void DispatchMessage(BMessage* message, BHandler* handler)
	{
		int32 number;
		if (message->FindInt32(kNumberField, &number) == B_OK) {
			const int32 count = atomic_get(&fReceivedCount);
			if (count < kEventCount * 2)
				fReceived[count] = number;
			atomic_add(&fReceivedCount, 1);
		} else if (message->what == kSendEvents
			|| message->what == kSendEventsWhenFull) {
			_SendEvents(message->what == kSendEventsWhenFull);
		} else
			BWindow::DispatchMessage(message, handler);
	}

	/*!	Returns whether all events arrived once and in order. */
	bool Check(uint32 command)
	{
		atomic_set(&fReceivedCount, 0);
		atomic_set(&fSentCount, 0);
		PostMessage(command);
		if (!wait_for(&fSentCount, kEventCount))
			finish(kCannotRun, "the events were not sent");
		wait_for(&fReceivedCount, kEventCount);
		snooze(300000);
			// there could be more than expected

		const int32 count = atomic_get(&fReceivedCount);
		bool inOrder = count <= kEventCount * 2;
		for (int32 i = 0; inOrder && i < count; i++)
			inOrder = fReceived[i] == i;
		printf("%s port: %d of %d events arrived%s\n",
			command == kSendEventsWhenFull ? "full" : "empty", (int)count,
			(int)kEventCount, inOrder ? "" : ", NOT IN ORDER");
		fflush(stdout);
		return inOrder && count == kEventCount;
	}

	TestView*	fView;
	int32		fActive;

private:
	void _SendEvents(bool whenFull)
	{
		// Without looking at the message queue, this asks app_server.
		BPoint where;
		uint32 buttons;
		fView->GetMouse(&where, &buttons, false);
		key_info keyInfo;
		if (get_key_info(&keyInfo) != B_OK)
			finish(kCannotRun, "cannot get the state of the keyboard");
		if (atomic_get(&fActive) == 0 || atomic_get(&fView->fHasPointer) == 0
			|| !fView->Bounds().Contains(where) || buttons != 0
			|| (keyInfo.modifiers & (B_SHIFT_KEY | B_COMMAND_KEY
				| B_CONTROL_KEY | B_OPTION_KEY)) != 0) {
			finish(kCannotRun, "somebody is using the mouse or the keyboard");
		}
		fView->ConvertToScreen(&where);

		if (whenFull)
			fill_port(fPort);
		for (int32 i = 0; i < kEventCount; i++)
			send_event(fEventPort, fEventTeam, i, where, keyInfo);

		if (whenFull) {
			// Stay busy until app_server has handled them
			const bigtime_t end = system_time() + kWaitTimeout;
			while (port_count(fEventPort) > 0 && system_time() < end)
				snooze(10000);
			snooze(500000);
			if (port_count(fEventPort) > 0 || !is_full(fPort))
				finish(kCannotRun, "the port did not stay full");
		}
		atomic_set(&fSentCount, kEventCount);
	}

	port_id		fPort;
	port_id		fEventPort;
	team_id		fEventTeam;
	int32		fSentCount;
	int32		fReceived[kEventCount * 2];
	int32		fReceivedCount;
};


int
main()
{
	status_t status;
	BApplication app("application/x-vnd.Renku-FullPortInput", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (sServer < 0 || thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot watch app_server");

	port_info eventPort;
	if (get_port_info(find_port(kEventPortName), &eventPort) != B_OK)
		finish(kCannotRun, "cannot find the port \"%s\"", kEventPortName);

	BPoint where;
	uint32 buttons;
	if (get_mouse(&where, &buttons) != B_OK)
		finish(kCannotRun, "cannot get the position of the mouse");
	TestWindow* window = new TestWindow(
		BRect(where.x - 40, where.y - 40, where.x + 40, where.y + 40),
		eventPort.port, eventPort.team);
	window->Show();
	window->Activate();
	if (!wait_for(&window->fActive, 1))
		finish(kCannotRun, "the window does not get active");
	if (!wait_for(&window->fView->fHasPointer, 1))
		finish(kCannotRun, "the window does not get the mouse pointer");

	if (!window->Check(kSendEvents))
		finish(kCannotRun, "events do not arrive with room in the port either");
	atomic_set(&sFailureResult, kFailed);

	if (!window->Check(kSendEventsWhenFull))
		finish(kFailed, "a window loses events while its port is full");
	finish(kPassed, "a window gets its events after its port was full");
	return kCannotRun;
}
