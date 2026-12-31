/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file font_instance_test.cpp
	\brief Tests that programs can't load an instance a font doesn't have.

	Instances from 0x8000 on made the index for FreeType negative. It then
	returns an empty face, and FontStyle reads from a NULL pointer.

	This links the font code of app_server, and doesn't use the running one.
	Without the fix, only the test crashes; it catches that and ends there. With
	the argument "memory", it skips the fonts from files, to get to those from
	memory in this case, too.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <File.h>

#include "AppFontManager.h"


extern FT_Library gFreeTypeLibrary;

static const char* const kFont
	= "/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf";

static FT_Byte* sData;
static off_t sSize;
static bool sPassed = true;


static void
crashed(int)
{
	static const char kMessage[] = "FAIL: crashed\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


static void
test_instance(AppFontManager& manager, bool memory, uint16 instance,
	status_t expected)
{
	printf("%s, instance %#x: ", memory ? "memory" : "file", instance);
	fflush(stdout);

	uint16 family;
	uint16 style;
	status_t status;
	if (memory) {
		status = manager.AddUserFontFromMemory(sData, sSize, 0, instance,
			family, style);
	} else {
		status = manager.AddUserFontFromFile(kFont, 0, instance, family,
			style);
	}
	if (status == B_OK)
		manager.RemoveUserFont(family, style);

	const bool ok = status == expected;
	printf("%s: %s\n", ok ? "PASS" : "FAIL", strerror(status));
	fflush(stdout);
	sPassed = sPassed && ok;
}


int
main(int argc, char** argv)
{
	signal(SIGSEGV, crashed);
	signal(SIGBUS, crashed);

	if (FT_Init_FreeType(&gFreeTypeLibrary) != 0)
		cannot_run("cannot initialize FreeType");

	BFile file(kFont, B_READ_ONLY);
	if (file.GetSize(&sSize) != B_OK)
		cannot_run("cannot open the font");
	sData = (FT_Byte*)malloc(sSize);
	if (sData == NULL || file.Read(sData, sSize) != sSize)
		cannot_run("cannot read the font");

	AppFontManager manager;
	manager.Lock();
	const bool onlyMemory = argc > 1 && strcmp(argv[1], "memory") == 0;
	for (int32 i = onlyMemory ? 1 : 0; i < 2; i++) {
		const bool memory = i == 1;
		test_instance(manager, memory, 0, B_OK);
		// The font has no instances.
		test_instance(manager, memory, 1, B_ERROR);
		test_instance(manager, memory, 0x7fff, B_ERROR);
		test_instance(manager, memory, 0x8001, B_ERROR);
		test_instance(manager, memory, 0x8000, B_ERROR);
		test_instance(manager, memory, 0xffff, B_ERROR);
		test_instance(manager, memory, 0, B_OK);
	}

	printf("%s\n", sPassed ? "PASS" : "FAIL");
	fflush(stdout);
	_exit(sPassed ? 0 : 1);
		// don't tear down the manager after the static font cache
}
