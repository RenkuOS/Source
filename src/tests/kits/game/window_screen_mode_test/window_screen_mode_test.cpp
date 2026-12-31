/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file window_screen_mode_test.cpp
	\brief Tests that a BWindowScreen keeps its display mode when the user
		switches to another workspace and back.

	The window is never shown, so nothing appears on screen. The test calls
	what the window calls when it is activated and deactivated, apart from the
	accelerant and the lock of the screen. It has its own BScreen::SetMode()
	and BScreen::GetMode(), which libgame.so uses instead of the ones of
	libbe.so: the screen mode never changes, whatever libgame.so does.

	To test a libgame.so that isn't installed, put its directory first in
	LIBRARY_PATH; the test prints which one it uses.

	Exit code: 0 passed, 1 failed, 2 skipped, the test could not run.
*/


#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Accelerant.h>
#include <Application.h>
#include <GraphicsCard.h>
#include <Screen.h>
#include <image.h>

// for BWindowScreen::_Deactivate()
#define private public
#include <WindowScreen.h>
#undef private


#if __GNUC__ < 3
static const char* const kSymbols[] = {
	"SetMode__7BScreenP12display_modeb", "GetMode__7BScreenP12display_mode"
};
#else
static const char* const kSymbols[] = {
	"_ZN7BScreen7SetModeEP12display_modeb",
	"_ZN7BScreen7GetModeEP12display_mode"
};
#endif

static const uint32 kSpaces[] = {
	B_32_BIT_640x480, B_32_BIT_800x600, B_32_BIT_1024x768, B_32_BIT_1152x900,
	B_32_BIT_1280x1024, B_32_BIT_1600x1200, B_16_BIT_640x480,
	B_16_BIT_800x600, B_16_BIT_1024x768, B_16_BIT_1152x900,
	B_16_BIT_1280x1024, B_16_BIT_1600x1200
};
static const int32 kSpaceCount = sizeof(kSpaces) / sizeof(kSpaces[0]);

static display_mode sMode;
	// what libgame.so takes for the mode of the screen
static int sFailures;


//!	Replaces the one of libbe.so, see above.
status_t
BScreen::SetMode(display_mode* mode, bool makeDefault)
{
	sMode = *mode;
	return B_OK;
}


//!	Replaces the one of libbe.so, see above.
status_t
BScreen::GetMode(display_mode* mode)
{
	*mode = sMode;
	return B_OK;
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


static bool
equal(const display_mode& a, const display_mode& b)
{
	return a.virtual_width == b.virtual_width
		&& a.virtual_height == b.virtual_height && a.space == b.space;
}


static void
check(const char* name, const display_mode& mode, const display_mode& expected)
{
	const bool passed = equal(mode, expected);
	printf("%s: %s: %dx%d, space %#x\n", passed ? "PASS" : "FAIL", name,
		mode.virtual_width, mode.virtual_height, (unsigned)mode.space);
	fflush(stdout);
	if (!passed)
		sFailures++;
}


static status_t
get_config(frame_buffer_config* config)
{
	memset(config, 0, sizeof(*config));
	return B_OK;
}


static void*
get_hook(uint32 feature, void*)
{
	return feature == B_GET_FRAME_BUFFER_CONFIG ? (void*)get_config : NULL;
}


//!	Prints the libgame.so, and makes sure that it uses our functions.
static void
check_images()
{
	int replaced = 0;
	int32 cookie = 0;
	image_info info;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (strstr(info.name, "libgame.so") != NULL)
			printf("testing %s\n", info.name);
		if (info.type != B_APP_IMAGE)
			continue;
		for (int i = 0; i < 2; i++) {
			const addr_t symbol = (addr_t)dlsym(RTLD_DEFAULT, kSymbols[i]);
			if (symbol >= (addr_t)info.text
				&& symbol < (addr_t)info.text + info.text_size) {
				replaced++;
			}
		}
	}
	if (replaced != 2)
		skip("cannot replace the functions of BScreen");
}


/*!	What BWindowScreen::_Activate() does with the mode. The accelerant isn't
	needed, and the screen isn't locked.
*/
static void
activate(BWindowScreen* screen)
{
	screen->fAddonImage = 0;
		// "already loaded"
	screen->fGetAccelerantHook = get_hook;
	screen->_SetupAccelerantHooks();
	screen->fAddonImage = -1;
	screen->_AssertDisplayMode(screen->fDisplayMode);
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	check_images();

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-WindowScreenMode", &status);
	if (status != B_OK)
		skip("cannot connect to app_server");

	// The modes only have to differ, and to be in the list of the screen.
	sMode.virtual_width = 320;
	sMode.virtual_height = 200;
	sMode.space = B_RGB32;
	const display_mode original = sMode;

	BWindowScreen* screen = NULL;
	uint32 otherSpace = 0;
	display_mode other;
	for (int32 i = 0; i < kSpaceCount && otherSpace == 0; i++) {
		if (screen == NULL) {
			screen = new BWindowScreen("mode", kSpaces[i], &status);
			if (status != B_OK) {
				if (screen->Lock())
					screen->Quit();
				screen = NULL;
			}
		} else if (screen->_GetModeFromSpace(kSpaces[i], &other) == B_OK)
			otherSpace = kSpaces[i];
	}
	if (screen == NULL)
		skip("the screen has none of the modes of a BWindowScreen");
	const display_mode mode = *screen->fDisplayMode;

	activate(screen);
	check("activated", sMode, mode);
	screen->_Deactivate();
	check("deactivated, original mode", sMode, original);
	activate(screen);
	check("activated again", sMode, mode);

	if (otherSpace != 0) {
		screen->SetSpace(otherSpace);
		check("SetSpace()", sMode, other);
		screen->_Deactivate();
		check("deactivated, original mode", sMode, original);
		activate(screen);
		check("activated after SetSpace()", sMode, other);
		screen->_Deactivate();

		screen->SetSpace(otherSpace);
		check("SetSpace() while inactive", sMode, original);
		activate(screen);
		check("activated after that", sMode, other);
	} else
		printf("SKIP: SetSpace(), the screen has only one such mode\n");

	screen->_Deactivate();
	check("at the end, original mode", sMode, original);
	if (screen->Lock())
		screen->Quit();

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
