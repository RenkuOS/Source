/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file reconnect_menu_test.cpp
	\brief Tests that nothing is chosen in a menu, and that it closes, when
		app_server goes away.

	app_server is not restarted. Instead, the test makes libbe believe that
	another team is its app_server, ends that team, and cuts the connections of
	its own windows.

	This tests libbe, not app_server. The mouse is simulated, don't use it
	meanwhile. Nothing else on the desktop is affected.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Application.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <OS.h>
#include <PopUpMenu.h>

#include <ApplicationPrivate.h>
#include <MessagePrivate.h>
#include <PortLink.h>

// for BWindow::fLink
#define private public
#include <Window.h>
#undef private


static const uint32 kMsgInvoked = 'invk';
static const int32 kItemCount = 4;
static const int32 kDraggedTo = 2;
static const BPoint kMenuWhere(300, 200);

static port_info sEventPort;
static BPoint sWhere;
static int32 sButtons;
static team_id sServer;
static team_id sFakeServer = -1;
static port_id sMenuPort = -1;
static port_id sWindowPort = -1;
static vint32 sSelected;
static int32 sInvoked;
static int sFailures;
static const char* sCase = "";


//!	Sends an event to app_server, as input_server does.
static void
write_event(uint32 what, BPoint where, int32 buttons)
{
	BMessage event(what);
	event.AddInt64("when", system_time());
	event.AddInt32("modifiers", 0);
	event.AddPoint("where", where);
	event.AddInt32("buttons", buttons);
	BMessenger reply;
	BMessage::Private(event).SendMessage(sEventPort.port, sEventPort.team, 0,
		500000, false, reply);
}


static void
finish(int result)
{
	if (sFakeServer >= 0)
		kill(sFakeServer, SIGKILL);
	if (sButtons != 0)
		write_event(B_MOUSE_UP, sWhere, 0);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	snooze(40000000);
	printf("FAIL: %s: not done in time\n", sCase);
	finish(1);
	return B_OK;
}


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	finish(2);
}


static void
report(const char* what, bool ok)
{
	printf("%s: %s: %s\n", ok ? "PASS" : "FAIL", sCase, what);
	fflush(stdout);
	if (!ok)
		sFailures++;
}


//!	Moves the mouse, or presses or releases its button.
static void
set_mouse(BPoint where, int32 buttons)
{
	write_event(buttons == sButtons ? B_MOUSE_MOVED
		: buttons != 0 ? B_MOUSE_DOWN : B_MOUSE_UP, where, buttons);
	sWhere = where;
	sButtons = buttons;

	BPoint current;
	uint32 currentButtons = 0;
	for (int32 i = 0; i < 300; i++) {
		if (get_mouse(&current, &currentButtons) == B_OK && current == where
			&& (int32)currentButtons == buttons)
			return;
		snooze(10000);
	}
	cannot_run("the simulated mouse doesn't arrive");
}


static void
end_fake_server()
{
	if (sFakeServer < 0)
		return;
	kill(sFakeServer, SIGKILL);
	int status;
	waitpid(sFakeServer, &status, 0);
	sFakeServer = -1;
}


/*!	Lets a window send its messages to a port that nobody reads from. Returns
	the port of app_server.
*/
static port_id
cut_connection(BWindow* window)
{
	if (!window->Lock())
		cannot_run("cannot lock a window");
	const port_id port = window->fLink->SenderPort();
	window->fLink->SetSenderPort(create_port(100, "no app_server"));
	window->Unlock();
	return port;
}


/*!	Makes libbe believe that app_server is gone while \a menu is open, which is
	in a menu bar of \a window if that isn't NULL.
*/
static void
lose_server(BMenu* menu, BWindow* window)
{
	sMenuPort = cut_connection(menu->Window());
	if (window != NULL)
		sWindowPort = cut_connection(window);
	end_fake_server();
}


class TestItem : public BMenuItem {
public:
	TestItem(int32 index)
		:
		BMenuItem("A test item", new BMessage(kMsgInvoked)),
		fIndex(index)
	{
	}

protected:
	virtual void Highlight(bool on)
	{
		if (on)
			sSelected = fIndex;
		BMenuItem::Highlight(on);
	}

	virtual status_t Invoke(BMessage* message)
	{
		atomic_add(&sInvoked, 1);
		return B_OK;
	}

private:
	int32	fIndex;
};


static void
add_items(BMenu* menu)
{
	for (int32 i = 0; i < kItemCount; i++)
		menu->AddItem(new TestItem(i));
}


/*!	Drags the mouse onto an item of the open \a menu. Waits long enough that
	this is no click anymore.
*/
static void
drag_to_item(BMenu* menu)
{
	BPoint where;
	bool open = false;
	for (int32 i = 0; i < 300 && !open; i++) {
		snooze(10000);
		if (menu->LockLooper()) {
			BRect frame = menu->ItemAt(kDraggedTo)->Frame();
			where = menu->ConvertToScreen(BPoint(floorf(frame.Width() / 2),
				floorf((frame.top + frame.bottom) / 2)));
			open = !menu->Window()->IsHidden();
			menu->UnlockLooper();
		}
	}
	if (!open)
		cannot_run("the menu does not open");

	snooze(1000000);
	set_mouse(where, sButtons);
	for (int32 i = 0; i < 300 && sSelected != kDraggedTo; i++)
		snooze(10000);
	if (sSelected != kDraggedTo)
		cannot_run("the item under the mouse is not selected");
}


struct popup_data {
	BPopUpMenu*	menu;
	bool		loseServer;
};


static status_t
drive_popup(void* _data)
{
	popup_data* data = (popup_data*)_data;
	drag_to_item(data->menu);
	if (data->loseServer)
		lose_server(data->menu, NULL);
	else
		set_mouse(sWhere, 0);
	return B_OK;
}


static void
begin_case(const char* name)
{
	sCase = name;
	sSelected = -1;
	atomic_set(&sInvoked, 0);

	// From now on, libbe only checks whether this one still exists.
	sFakeServer = fork();
	if (sFakeServer == 0) {
		pause();
		_exit(0);
	}
	if (sFakeServer < 0)
		cannot_run("cannot start a team");
	BApplication::Private::ServerLink()->SetTargetTeam(sFakeServer);
}


static void
end_case()
{
	BApplication::Private::ServerLink()->SetTargetTeam(sServer);
	end_fake_server();

	// app_server still shows these windows
	delete_port(sMenuPort);
	delete_port(sWindowPort);
	sMenuPort = sWindowPort = -1;

	if (sButtons != 0)
		set_mouse(sWhere, 0);
}


/*!	Opens a menu on the application's thread, which means that libbe can't
	reconnect until it is closed.
*/
static void
test_popup(const char* name, bool sticky, bool loseServer)
{
	begin_case(name);
	set_mouse(kMenuWhere, sticky ? 0 : 1);

	BPopUpMenu* menu = new BPopUpMenu("test", false, false);
	add_items(menu);
	popup_data data = { menu, loseServer };
	thread_id thread = spawn_thread(drive_popup, "driver", B_NORMAL_PRIORITY,
		&data);
	if (thread < 0 || resume_thread(thread) != B_OK)
		cannot_run("cannot start a thread");

	BMenuItem* item = menu->Go(kMenuWhere, true, sticky);

	status_t status;
	wait_for_thread(thread, &status);
	if (loseServer) {
		report("Go() returns nothing", item == NULL);
		report("nothing is invoked", atomic_get(&sInvoked) == 0);
	} else {
		report("Go() returns the item", item == menu->ItemAt(kDraggedTo));
		report("the item is invoked", atomic_get(&sInvoked) == 1);
	}

	end_case();
	delete menu;
}


static void
test_menu_bar(const char* name, bool loseServer)
{
	begin_case(name);

	BWindow* window = new BWindow(BRect(260, 180, 560, 240), "menu bar",
		B_TITLED_WINDOW, B_AVOID_FOCUS);
	BMenuBar* bar = new BMenuBar(BRect(0, 0, 300, 20), "bar");
	BMenu* menu = new BMenu("Test menu");
	add_items(menu);
	bar->AddItem(menu);
	window->AddChild(bar);
	window->Show();
	window->Sync();

	window->Lock();
	BPoint where = bar->ConvertToScreen(BPoint(20, 8));
	window->Unlock();
	set_mouse(where, 0);
	set_mouse(where, 1);
	drag_to_item(menu);
	if (loseServer)
		lose_server(menu, window);
	else
		set_mouse(sWhere, 0);

	bool open = true;
	for (int32 i = 0; i < 500 && open; i++) {
		snooze(10000);
		if (window->Lock()) {
			open = menu->Window() != NULL;
			window->Unlock();
		}
	}
	snooze(200000);
	report("the menu closes", !open);
	if (loseServer)
		report("nothing is invoked", atomic_get(&sInvoked) == 0);
	else
		report("the item is invoked", atomic_get(&sInvoked) == 1);

	end_case();
	if (!open && window->Lock())
		window->Quit();
}


int
main()
{
	BApplication app("application/x-vnd.Renku-ReconnectMenuTest");
	sServer = BApplication::Private::ServerLink()->TargetTeam();

	uint32 buttons;
	if (get_mouse(&sWhere, &buttons) != B_OK || buttons != 0)
		cannot_run("somebody is using the mouse");
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (get_port_info(find_port("input server target"), &sEventPort) != B_OK
		|| resume_thread(thread) != B_OK)
		cannot_run("no port for input events, or no watchdog");

	// so that the pop-up menus and the mouse have nothing else below them
	BWindow* background = new BWindow(BRect(200, 120, 700, 500),
		"reconnect menu test", B_TITLED_WINDOW, B_AVOID_FOCUS);
	background->Show();
	background->Sync();

	test_popup("pop-up menu, button released", false, false);
	test_popup("pop-up menu, app_server lost while dragging", false, true);
	test_menu_bar("menu bar, button released", false);
	test_menu_bar("menu bar, app_server lost while dragging", true);
	// last, as the menu stays open without the fix
	test_popup("pop-up menu, app_server lost while open", true, true);

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	finish(sFailures == 0 ? 0 : 1);
	return 0;
}
