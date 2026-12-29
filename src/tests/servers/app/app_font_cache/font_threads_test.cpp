/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Has several threads load and delete fonts at once, each with font managers of
// its own, like the applications that app_server runs a thread for. All of them
// share one FreeType library and the glyph cache. If the library's list of open
// faces gets mixed up, this crashes sooner or later; run it with
// libroot_debug.so to make it sooner.
//
// Usage: font_threads_test [seconds] [threads]


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <File.h>
#include <OS.h>

#include "AppFontManager.h"
#include "FontManager.h"
#include "FontStyle.h"
#include "ServerFont.h"


extern FT_Library gFreeTypeLibrary;

static const char* const kFonts[] = {
	"/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf",
	"/boot/system/data/fonts/ttfonts/NotoSansMono-Regular.ttf"
};
static const int32 kFontCount = sizeof(kFonts) / sizeof(kFonts[0]);
static const char* const kText = "Will it fit?";
static const int32 kMaxThreads = 64;

static void* sFontData[kFontCount];
static off_t sFontSize[kFontCount];
static float sExpected[kFontCount];
static bigtime_t sEnd;
static int32 sManagers;
static int32 sWrongWidths;


static void
fail(const char* what)
{
	printf("FAIL: cannot %s\n", what);
	fflush(stdout);
	_exit(1);
}


// Loads a font like ServerApp does for AS_ADD_FONT_MEMORY, and returns the width
// of a text in it.
static float
add_font(AppFontManager& manager, int32 index, uint16& family, uint16& style)
{
	FT_Byte* data = (FT_Byte*)malloc(sFontSize[index]);
	if (data == NULL)
		fail("allocate the font");
	memcpy(data, sFontData[index], sFontSize[index]);

	if (manager.AddUserFontFromMemory(data, sFontSize[index], 0, 0, family,
			style) != B_OK) {
		fail("add the font");
	}

	FontStyle* fontStyle = manager.GetStyle(family, style);
	fontStyle->SetFontData(data, sFontSize[index]);
	return ServerFont(*fontStyle).StringWidth(kText, strlen(kText));
}


static status_t
font_thread(void*)
{
	while (system_time() < sEnd) {
		AppFontManager manager;
		manager.Lock();

		uint16 family;
		uint16 style;
		for (int32 i = 0; i < kFontCount; i++) {
			if (add_font(manager, i, family, style) != sExpected[i])
				atomic_add(&sWrongWidths, 1);
		}

		// Unload one and load it again, from its file, and leave the fonts
		// to the font manager.
		if (manager.RemoveUserFont(family, style) != B_OK)
			fail("remove the font");
		if (manager.AddUserFontFromFile(kFonts[kFontCount - 1], 0, 0, family,
				style) != B_OK) {
			fail("add the font file");
		}

		manager.Unlock();
		atomic_add(&sManagers, 1);
	}

	return B_OK;
}


int
main(int argc, char** argv)
{
	const int32 seconds = argc > 1 ? atoi(argv[1]) : 10;
	int32 threadCount = argc > 2 ? atoi(argv[2]) : 8;
	if (threadCount > kMaxThreads)
		threadCount = kMaxThreads;

	if (FT_Init_FreeType(&gFreeTypeLibrary) != 0)
		fail("initialize FreeType");

	for (int32 i = 0; i < kFontCount; i++) {
		BFile file(kFonts[i], B_READ_ONLY);
		if (file.GetSize(&sFontSize[i]) != B_OK)
			fail("open the font");
		sFontData[i] = malloc(sFontSize[i]);
		if (sFontData[i] == NULL
			|| file.Read(sFontData[i], sFontSize[i]) != sFontSize[i]) {
			fail("read the font");
		}

		AppFontManager manager;
		manager.Lock();
		uint16 family;
		uint16 style;
		sExpected[i] = add_font(manager, i, family, style);
		manager.Unlock();
	}

	sEnd = system_time() + seconds * 1000000LL;
	thread_id threads[kMaxThreads];
	for (int32 i = 0; i < threadCount; i++) {
		threads[i] = spawn_thread(font_thread, "font thread",
			B_NORMAL_PRIORITY, NULL);
		if (threads[i] < 0 || resume_thread(threads[i]) != B_OK)
			fail("start a thread");
	}
	for (int32 i = 0; i < threadCount; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}

	printf("%s: %" B_PRId32 " font managers in %" B_PRId32 " threads, %" B_PRId32
		" wrong widths\n", sWrongWidths == 0 ? "PASSED" : "FAILED", sManagers,
		threadCount, sWrongWidths);
	fflush(stdout);
	_exit(sWrongWidths == 0 ? 0 : 1);
}
