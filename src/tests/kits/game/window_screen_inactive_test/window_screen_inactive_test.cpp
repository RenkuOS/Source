/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file window_screen_inactive_test.cpp
	\brief Tests the methods of a BWindowScreen that isn't connected.

	The windows are never shown, so nothing appears on screen. The test has its
	own BScreen::SetMode(), which libgame.so uses instead of the one of
	libbe.so: the screen mode never changes, whatever libgame.so does.

	To test a libgame.so that isn't installed, put its directory first in
	LIBRARY_PATH; the test prints which one it uses.

	Exit code: 0 passed, 1 failed, 2 skipped, the test could not run.
*/


#include <dlfcn.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Accelerant.h>
#include <Application.h>
#include <GraphicsCard.h>
#include <Screen.h>
#include <Window.h>
#include <image.h>

// for BWindowScreen::fDisplayMode
#define private public
#include <WindowScreen.h>
#undef private


#if __GNUC__ < 3
static const char* const kSetModeSymbol = "SetMode__7BScreenP12display_modeb";
#else
static const char* const kSetModeSymbol
	= "_ZN7BScreen7SetModeEP12display_modeb";
#endif

static const uint32 kSpaces[] = {
	B_32_BIT_640x480, B_32_BIT_800x600, B_32_BIT_1024x768, B_32_BIT_1152x900,
	B_32_BIT_1280x1024, B_32_BIT_1600x1200, B_16_BIT_640x480,
	B_16_BIT_800x600, B_16_BIT_1024x768, B_16_BIT_1152x900,
	B_16_BIT_1280x1024, B_16_BIT_1600x1200
};
static const int32 kSpaceCount = sizeof(kSpaces) / sizeof(kSpaces[0]);

static int sFailures;
static int sModeChanges;
static sigjmp_buf sCrashed;


//!	Replaces the one of libbe.so, see above.
status_t
BScreen::SetMode(display_mode* mode, bool makeDefault)
{
	sModeChanges++;
	return B_OK;
}


static void
crashed(int)
{
	siglongjmp(sCrashed, 1);
}


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
skip(const char* reason)
{
	printf("SKIP: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


static void
report(const char* name, bool passed, const char* reason = "")
{
	printf("%s: %s%s\n", passed ? "PASS" : "FAIL", name, reason);
	fflush(stdout);
	if (!passed)
		sFailures++;
}


//!	Its members have a value that isn't usable unless they are initialized.
class TestScreen : public BWindowScreen {
public:
	TestScreen(uint32 space, status_t* error)
		:
		BWindowScreen("inactive", space, error)
	{
	}

	void* operator new(size_t size)
	{
		void* memory = malloc(size);
		if (memory == NULL)
			skip("no memory");
		memset(memory, 0xa5, size);
		return memory;
	}

	void operator delete(void* memory)
	{
		free(memory);
	}
};


static TestScreen* sScreen;
static uint32 sOtherSpace;


static bool
test_infos()
{
	return !sScreen->CanControlFrameBuffer()
		&& sScreen->CardInfo()->frame_buffer == NULL
		&& sScreen->FrameBufferInfo()->bytes_per_row == 0
		&& sScreen->CardHookAt(5) == NULL;
}


static bool
test_set_space()
{
	display_mode expected;
	return sScreen->_GetModeFromSpace(sOtherSpace, &expected) == B_OK
		&& sScreen->SetSpace(sOtherSpace) == B_OK
		&& memcmp(sScreen->fDisplayMode, &expected, sizeof(expected)) == 0;
}


static bool
test_set_frame_buffer()
{
	// Drivers may not support it, but asking must be possible.
	const int32 width = sScreen->fDisplayMode->virtual_width;
	const int32 height = sScreen->fDisplayMode->virtual_height;
	return sScreen->SetFrameBuffer(width, height) != B_OK
		|| (sScreen->fDisplayMode->virtual_width == width
			&& sScreen->fDisplayMode->virtual_height == height);
}


static bool
test_move_display_area()
{
	return sScreen->MoveDisplayArea(0, 0) != B_OK;
}


static bool
test_set_color_list()
{
	rgb_color color = { 1, 2, 3, 255 };
	sScreen->SetColorList(&color, 7, 7);
	return memcmp(&sScreen->ColorList()[7], &color, sizeof(color)) == 0;
}


static bool
test_failed_set_space()
{
	return sScreen->SetSpace(sOtherSpace) != B_OK;
}


static bool
test_failed_set_frame_buffer()
{
	return sScreen->SetFrameBuffer(640, 480) != B_OK;
}


static bool
test_failed_activation()
{
	// What the window's thread calls when the window gets the focus.
	sScreen->WorkspaceActivated(0, true);
	sScreen->WindowActivated(true);
	return sScreen->fLockState == 0;
}


static void
run(const char* name, bool (*test)())
{
	sModeChanges = 0;
	if (sigsetjmp(sCrashed, 1) != 0) {
		report(name, false, ": crashed");
		return;
	}
	if (!test())
		report(name, false);
	else
		report(name, sModeChanges == 0, sModeChanges == 0
			? "" : ": changes the screen mode");
}


//!	Prints the libgame.so, and makes sure that it uses our SetMode().
static void
check_images()
{
	const addr_t setMode = (addr_t)dlsym(RTLD_DEFAULT, kSetModeSymbol);
	bool replaced = false;
	int32 cookie = 0;
	image_info info;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (strstr(info.name, "libgame.so") != NULL)
			printf("testing %s\n", info.name);
		if (info.type == B_APP_IMAGE && setMode >= (addr_t)info.text
			&& setMode < (addr_t)info.text + info.text_size) {
			replaced = true;
		}
	}
	if (!replaced)
		skip("cannot replace BScreen::SetMode()");
}


static void
close_window(BWindow* window)
{
	if (window->Lock())
		window->Quit();
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	check_images();

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-WindowScreenInactive", &status);
	if (status != B_OK)
		skip("cannot connect to app_server");

	for (int32 i = 0; i < kSpaceCount; i++) {
		if (sScreen == NULL) {
			sScreen = new TestScreen(kSpaces[i], &status);
			sOtherSpace = kSpaces[i];
			if (status != B_OK) {
				close_window(sScreen);
				sScreen = NULL;
			}
			continue;
		}
		display_mode mode;
		if (sScreen->_GetModeFromSpace(kSpaces[i], &mode) == B_OK) {
			sOtherSpace = kSpaces[i];
			break;
		}
	}
	if (sScreen == NULL)
		skip("the screen has none of the modes of a BWindowScreen");

	signal(SIGSEGV, crashed);
	signal(SIGBUS, crashed);
	signal(SIGILL, crashed);

	run("the infos are empty", test_infos);
	run("SetSpace()", test_set_space);
	run("SetFrameBuffer()", test_set_frame_buffer);
	run("MoveDisplayArea()", test_move_display_area);
	run("SetColorList()", test_set_color_list);
	TestScreen* first = sScreen;

	sScreen = new TestScreen(0, &status);
	report("an unknown space is an error", status != B_OK);
	run("SetSpace() after that", test_failed_set_space);
	run("SetFrameBuffer() after that", test_failed_set_frame_buffer);
	run("activating the window after that", test_failed_activation);

	if (sFailures == 0) {
		close_window(sScreen);
		close_window(first);
	}

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	fflush(stdout);
	// A window may be unusable after a crash.
	_exit(sFailures == 0 ? 0 : 1);
}
