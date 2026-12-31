/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file font_file_path_test.cpp
	\brief Tests that app_server frees the paths of the fonts programs load.

	Asks the running app_server for fonts with paths of 2 MB, which it refuses
	as too long, and counts the areas of that size in its heap. Paths of a
	normal length don't show the fault from outside: the heap takes them from
	free memory it already has. malloc() creates an area of its own for each
	block this large though, and deletes it as soon as the block is freed.

	Without the fix, app_server loses 16 MB, until it is restarted.

	With the argument --malformed, it also sends a request without a path.
	Without the fix, app_server then uses an uninitialized pointer and may
	crash, so do that only in a virtual machine.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Font.h>
#include <OS.h>

#include <ApplicationPrivate.h>
#include <AppServerLink.h>
#include <ServerProtocol.h>


static const int32 kPathLength = 512 * B_PAGE_SIZE;
	// With the terminating null, just above kLargestUsefulChunk in
	// libroot's PagesAllocator.cpp
static const int32 kCount = 8;

static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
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
report(const char* name, bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	fflush(stdout);
	if (!ok)
		sFailures++;
}


//!	Counts the areas malloc() created for a path of kPathLength.
static int32
count_paths(team_id team)
{
	int32 count = 0;
	ssize_t cookie = 0;
	area_info info;
	while (get_next_area_info(team, &cookie, &info) == B_OK) {
		if (strcmp(info.name, "heap large allocation") == 0
			&& info.size > (size_t)kPathLength
			&& info.size <= (size_t)kPathLength + 65536) {
			count++;
		}
	}
	return count;
}


static status_t
add_font_file(const char* path, int32 length)
{
	// BFont::LoadFont() does not send paths this long.
	BPrivate::AppServerLink link;
	link.StartMessage(AS_ADD_FONT_FILE);
	link.Attach<int32>(length);
	link.Attach(path, length);
	link.Attach<uint16>(0);
	link.Attach<uint16>(0);

	int32 code;
	status_t status = link.FlushWithReply(code);
	return status != B_OK ? status : code;
}


static void
test_long_paths(team_id server)
{
	// Checks that the areas can be seen at all
	char* path = (char*)malloc(kPathLength + 1);
	if (path == NULL)
		cannot_run("no memory");
	if (count_paths(getpid()) != 1)
		cannot_run("malloc() does not create an area for a long path");
	memset(path, 'a', kPathLength);
	path[kPathLength] = '\0';

	const int32 before = count_paths(server);
	bool refused = true;
	for (int32 i = 0; i < kCount; i++) {
		status_t status = add_font_file(path, kPathLength);
		if (status != B_NAME_TOO_LONG) {
			printf("long path: %s\n", strerror(status));
			refused = false;
		}
	}
	const int32 left = count_paths(server) - before;
	free(path);

	report("refuse long paths", refused);
	printf("app_server still has %d of %d long paths\n", (int)left,
		(int)kCount);
	report("free long paths", refused && left <= 0);
}


int
main(int argc, char** argv)
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-FontFilePathTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	// The port app_server reads from belongs to this team, not to app_server.
	const team_id server = BApplication::Private::ServerLink()->TargetTeam();
	if (server < 0 || server == getpid())
		cannot_run("cannot find app_server");

	BFont font;
	BFont installed;
	if (installed.SetFamilyAndStyle("Noto Sans", "Regular") != B_OK)
		cannot_run("Noto Sans is not installed");
	installed.SetSize(font.Size());
	status = font.LoadFont(
		"/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf");
	report("load a font", status == B_OK
		&& font.StringWidth("Will it fit?") > 0
		&& font.StringWidth("Will it fit?")
			== installed.StringWidth("Will it fit?"));
	if (status == B_OK)
		report("unload it", font.UnloadFont() == B_OK);

	report("refuse a missing file", font.LoadFont(
		"/boot/system/data/fonts/ttfonts/missing.ttf") == B_ENTRY_NOT_FOUND);

	test_long_paths(server);

	if (argc > 1 && strcmp(argv[1], "--malformed") == 0) {
		BPrivate::AppServerLink link;
		link.StartMessage(AS_ADD_FONT_FILE);
		int32 code = B_OK;
		report("request without a path",
			link.FlushWithReply(code) == B_OK && code != B_OK);
	}

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
