/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Has short-lived applications load different fonts from memory in turn, and
// compares their widths with those of the same fonts installed in the system.
// Whether app_server reuses the address of a font manager is up to its
// allocator, so it takes many applications to find a mix-up;
// font_cache_test is the reliable test.


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include <Application.h>
#include <File.h>
#include <Font.h>
#include <image.h>
#include <OS.h>


extern char** environ;

struct test_font {
	const char*	path;
	const char*	family;
};

static const test_font kFonts[] = {
	{ "/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf", "Noto Sans" },
	{ "/boot/system/data/fonts/ttfonts/NotoSansMono-Regular.ttf",
		"Noto Sans Mono" }
};
static const char* const kText = "Will it fit?";


static bool
check_font(const test_font& testFont, bool unload)
{
	BFile file(testFont.path, B_READ_ONLY);
	off_t size;
	if (file.GetSize(&size) != B_OK) {
		printf("FAIL: cannot open %s\n", testFont.path);
		return false;
	}

	void* address;
	area_id area = create_area("test font", &address, B_ANY_ADDRESS,
		(size + B_PAGE_SIZE - 1) & ~(off_t)(B_PAGE_SIZE - 1), B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0 || file.Read(address, size) != size) {
		printf("FAIL: cannot read %s\n", testFont.path);
		return false;
	}

	BFont font;
	status_t status = font.LoadFont(area, size, 0);
	delete_area(area);
	BFont installed;
	if (status == B_OK)
		status = installed.SetFamilyAndStyle(testFont.family, "Regular");
	if (status != B_OK) {
		printf("FAIL: cannot load %s: %s\n", testFont.path, strerror(status));
		return false;
	}

	bool passed = true;
	for (float fontSize = 10; fontSize <= 20; fontSize += 2) {
		font.SetSize(fontSize);
		installed.SetSize(fontSize);
		const float width = font.StringWidth(kText);
		const float expected = installed.StringWidth(kText);
		if (width != expected) {
			printf("FAIL: %s %g: width %g, expected %g\n", testFont.family,
				fontSize, width, expected);
			passed = false;
		}
	}

	if (unload && font.UnloadFont() != B_OK) {
		printf("FAIL: cannot unload %s\n", testFont.path);
		passed = false;
	}
	return passed;
}


static int
run_child(int first)
{
	BApplication app("application/x-vnd.Renku-AppFontTest");

	// The first font is unloaded before the other one is loaded, and that one
	// is left for app_server to clean up.
	bool passed = check_font(kFonts[first], true);
	passed = check_font(kFonts[1 - first], false) && passed;
	fflush(stdout);
	return passed ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "--child") == 0)
		return run_child(atoi(argv[2]) != 0 ? 1 : 0);

	const int32 count = argc > 1 ? atoi(argv[1]) : 100;
	int32 failed = 0;
	for (int32 i = 0; i < count; i++) {
		const char* args[] = { argv[0], "--child", i % 2 == 0 ? "0" : "1",
			NULL };
		thread_id child = load_image(3, args, (const char**)environ);
		if (child >= 0)
			resume_thread(child);
		int status = 0;
		if (child < 0 || waitpid(child, &status, 0) != child || status != 0) {
			printf("FAIL: application %" B_PRId32 ": thread %" B_PRId32
				", status %#x\n", i, child, status);
			failed++;
		}

		// let app_server delete the application
		snooze(100000);
	}

	printf("%s: %" B_PRId32 " of %" B_PRId32 " applications failed\n",
		failed == 0 ? "PASSED" : "FAILED", failed, count);
	return failed == 0 ? 0 : 1;
}
