/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file direct_window_cursor_test.cpp
	\brief Tests that the cursor is hidden while a full screen direct window
		is visible, and only then.

	app_server doesn't tell whether the cursor is visible, and a screenshot
	shows it even if it isn't. So the test maps the frame buffer as a
	BWindowScreen does, only reads it, and looks whether the pixels around the
	cursor change when the application hides the cursor. That only works if
	app_server draws the cursor itself: the test is skipped if the graphics
	card does.

	Covers the screen a few times, and switches to another workspace and back,
	for about ten seconds in all. The screen mode doesn't change. Don't move
	the mouse meanwhile.

	Exit code: 0 passed, 1 failed, 2 skipped, the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Accelerant.h>
#include <Application.h>
#include <DirectWindow.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <Screen.h>
#include <Window.h>

// for the accelerant of a BWindowScreen
#define private public
#include <WindowScreen.h>
#undef private


static const int32 kRadius = 32;
	// around the hot spot, larger than any usual cursor
static const int32 kSize = 2 * kRadius;

static get_frame_buffer_config sGetFrameBufferConfig;
static get_display_mode sGetDisplayMode;
static display_mode sMode;
static int32 sWorkspace = -1;
	// where the test was started, once it may have left that
static int sFailures;


struct Pixels {
	uint32	bits[kSize][kSize];
	BPoint	cursor;
};


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 50 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
skip(const char* reason)
{
	printf("SKIP: %s\n", reason);
	fflush(stdout);
	if (sWorkspace >= 0)
		activate_workspace(sWorkspace);
	// app_server removes the windows
	_exit(2);
}


static bool
same_mode()
{
	display_mode mode;
	return BScreen().GetMode(&mode) == B_OK
		&& mode.virtual_width == sMode.virtual_width
		&& mode.virtual_height == sMode.virtual_height
		&& mode.space == sMode.space;
}


static void
map_frame_buffer()
{
	if (BScreen().GetMode(&sMode) != B_OK)
		skip("cannot get the screen mode");
	if (sMode.space != B_RGB32)
		skip("the screen doesn't have 32 bits per pixel");

	// It is never shown, and doesn't change anything.
	status_t status;
	BWindowScreen* screen = new BWindowScreen("frame buffer",
		B_32_BIT_640x480, &status);
	if (screen->_InitClone() != B_OK)
		skip("cannot clone the accelerant");
	sGetFrameBufferConfig = (get_frame_buffer_config)
		screen->fGetAccelerantHook(B_GET_FRAME_BUFFER_CONFIG, NULL);
	sGetDisplayMode = (get_display_mode)
		screen->fGetAccelerantHook(B_GET_DISPLAY_MODE, NULL);
	if (sGetFrameBufferConfig == NULL || sGetDisplayMode == NULL)
		skip("the accelerant doesn't tell where the frame buffer is");
}


static void
read_pixels(Pixels& pixels)
{
	uint32 buttons;
	get_mouse(&pixels.cursor, &buttons);
	if (pixels.cursor == B_ORIGIN) {
		// Until the mouse is moved, app_server reports that, but shows the
		// cursor in the middle of the screen.
		pixels.cursor.Set((sMode.virtual_width - 1) / 2,
			(sMode.virtual_height - 1) / 2);
	}
	if (!same_mode())
		skip("the workspaces have different screen modes");

	// app_server may flip between two pages, one below the other, and only
	// the accelerant knows which one is shown.
	frame_buffer_config config;
	display_mode mode;
	if (sGetFrameBufferConfig(&config) != B_OK || config.frame_buffer == NULL
		|| config.bytes_per_row < sMode.virtual_width * 4u
		|| sGetDisplayMode(&mode) != B_OK
		|| mode.v_display_start + sMode.virtual_height > mode.virtual_height) {
		skip("cannot get the frame buffer");
	}
	const uint8* page = (const uint8*)config.frame_buffer
		+ mode.v_display_start * config.bytes_per_row;

	const int32 left = (int32)pixels.cursor.x - kRadius;
	const int32 top = (int32)pixels.cursor.y - kRadius;
	memset(pixels.bits, 0, sizeof(pixels.bits));
	for (int32 y = 0; y < kSize; y++) {
		if (top + y < 0 || top + y >= sMode.virtual_height)
			continue;
		const uint32* row
			= (const uint32*)(page + (top + y) * config.bytes_per_row);
		for (int32 x = 0; x < kSize; x++) {
			if (left + x >= 0 && left + x < sMode.virtual_width)
				pixels.bits[y][x] = row[left + x] & 0xffffff;
		}
	}
}


static bool
equal(const Pixels& a, const Pixels& b)
{
	return memcmp(a.bits, b.bits, sizeof(a.bits)) == 0;
}


/*!	Whether the cursor is visible. Afterwards it is, whatever it was before:
	that is what BApplication::ShowCursor() does.
*/
static bool
is_cursor_visible()
{
	static Pixels before, still, hidden;

	for (int32 i = 0; i < 5; i++) {
		// what has just changed must be on the screen
		snooze(300000);
		read_pixels(before);
		snooze(200000);
		read_pixels(still);
		if (!equal(before, still) || before.cursor != still.cursor)
			continue;

		be_app->HideCursor();
		snooze(300000);
		read_pixels(hidden);
		be_app->ShowCursor();
		snooze(100000);
		if (hidden.cursor != before.cursor)
			skip("the mouse was moved");
		return !equal(before, hidden);
	}
	skip("the screen changes all the time around the cursor");
	return false;
}


static void
check(const char* name, bool expected)
{
	const bool visible = is_cursor_visible();
	printf("%s: %s: the cursor is %s\n", visible == expected ? "PASS" : "FAIL",
		name, visible ? "visible" : "hidden");
	fflush(stdout);
	if (visible != expected)
		sFailures++;
}


class TestWindow : public BDirectWindow {
public:
	// Without the focus, the active application stays the same.
	TestWindow()
		:
		BDirectWindow(BRect(150, 150, 249, 219), "direct cursor",
			B_TITLED_WINDOW, B_AVOID_FOCUS),
		fStarted(create_sem(0, "direct start"))
	{
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		if ((info->buffer_state & B_DIRECT_MODE_MASK) == B_DIRECT_START)
			release_sem(fStarted);
	}

	/*!	Nothing may wait for app_server until the window is connected:
		libgame may need the same lock to map the buffer.
	*/
	void WaitForStart()
	{
		if (acquire_sem_etc(fStarted, 1, B_RELATIVE_TIMEOUT, 5000000)
				!= B_OK) {
			skip("no direct connection, app_server may not support it here");
		}
		_ForgetStarts();
	}

	//!	Makes the window full screen again: that hides the cursor.
	void EnterFullScreen()
	{
		SetFullScreen(false);
		snooze(300000);
		_ForgetStarts();
		if (SetFullScreen(true) != B_OK)
			skip("cannot make the window full screen");
		WaitForStart();
	}

private:
	void _ForgetStarts()
	{
		while (acquire_sem_etc(fStarted, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
			;
	}

	sem_id	fStarted;
};


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(50);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-DirectWindowCursor", &status);
	if (status != B_OK)
		skip("cannot connect to app_server");

	map_frame_buffer();

	// Keeps this application active while the direct window is hidden.
	BWindow* other = new BWindow(BRect(300, 300, 499, 399), "active",
		B_TITLED_WINDOW, 0, B_ALL_WORKSPACES);
	other->Show();
	other->Activate();

	be_app->ShowCursor();
	if (!is_cursor_visible())
		skip("the cursor isn't in the frame buffer, or there is no mouse");

	TestWindow* window = new TestWindow;
	window->Show();
	window->WaitForStart();
	check("before full screen", true);

	window->EnterFullScreen();
	check("full screen", false);

	window->EnterFullScreen();
	window->Hide();
	check("Hide()", true);
	window->Show();
	window->WaitForStart();
	check("Show()", false);

	window->EnterFullScreen();
	window->Minimize(true);
	check("minimized", true);
	window->Minimize(false);
	window->WaitForStart();
	check("restored", false);

	if (count_workspaces() > 1) {
		window->EnterFullScreen();
		sWorkspace = current_workspace();
		activate_workspace(sWorkspace == 0 ? 1 : 0);
		check("on another workspace", true);
		activate_workspace(sWorkspace);
		window->WaitForStart();
		check("back on its workspace", false);
	} else
		printf("SKIP: there is only one workspace\n");

	window->EnterFullScreen();
	if (window->Lock())
		window->Quit();
	check("closed", true);

	if (other->Lock())
		other->Quit();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
