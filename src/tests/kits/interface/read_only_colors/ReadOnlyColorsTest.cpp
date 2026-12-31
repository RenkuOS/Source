/*
 * Copyright 2026 RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Regression test: an application must not be able to change the colors of
	all others by writing into the memory that app_server shares with it, so
	libbe must map that memory read-only, and ui_color() must not write to it.

	ui_color() is tested with a private copy of the shared memory, as an unset
	color would need other settings. Nothing outside of this program is
	changed, with or without the fix.

	It needs a running app_server. It exits with 0 on success and 1 on failure.
*/


#include <stdio.h>
#include <string.h>

#include <OS.h>

// The test has to replace BApplication::fServerReadOnlyMemory.
#define private public
#include <Application.h>
#undef private

#include <GraphicsDefs.h>
#include <InterfaceDefs.h>

#include <ApplicationPrivate.h>
#include <DefaultColors.h>
#include <ServerReadOnlyMemory.h>


static int sFailures = 0;
static server_read_only_memory sCopy;


static void
check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
test_mapping(const server_read_only_memory* shared)
{
	area_info info;
	if (get_area_info(area_for((void*)shared), &info) != B_OK) {
		check(false, "the shared memory is in an area");
		return;
	}

	printf("      area \"%s\", %lu bytes, protection %#lx\n", info.name,
		(unsigned long)info.size, (unsigned long)info.protection);
	check((info.protection & B_READ_AREA) != 0
			&& info.size >= sizeof(server_read_only_memory),
		"the shared memory is readable");
	check((info.protection & B_WRITE_AREA) == 0,
		"the shared memory is not writable");
	check(system_colors() == &shared->colormap,
		"system_colors() is in the shared memory");
}


static void
test_ui_color(const server_read_only_memory* shared)
{
	const int32 unset = color_which_to_index(B_PANEL_BACKGROUND_COLOR);
	const int32 set = color_which_to_index(B_PANEL_TEXT_COLOR);

	memcpy((void*)&sCopy, shared, sizeof(sCopy));
	sCopy.colors[unset] = B_TRANSPARENT_COLOR;
	sCopy.colors[set] = make_color(1, 2, 3);

	void* original = be_app->fServerReadOnlyMemory;
	be_app->fServerReadOnlyMemory = &sCopy;
	rgb_color unsetColor = ui_color(B_PANEL_BACKGROUND_COLOR);
	rgb_color setColor = ui_color(B_PANEL_TEXT_COLOR);
	be_app->fServerReadOnlyMemory = original;

	check(setColor == make_color(1, 2, 3), "ui_color() returns a set color");
	check(unsetColor == BPrivate::kDefaultColors[unset],
		"ui_color() returns the default for an unset color");
	check(sCopy.colors[unset] == B_TRANSPARENT_COLOR,
		"ui_color() does not write to the shared memory");
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-ReadOnlyColorsTest");

	const server_read_only_memory* shared
		= BApplication::Private::ServerReadOnlyMemory();
	if (shared == NULL) {
		printf("FAIL: no shared memory\n");
		return 1;
	}

	test_mapping(shared);
	test_ui_color(shared);

	printf("%s\n", sFailures == 0 ? "all passed" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
