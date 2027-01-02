/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file glyph_counts_test.cpp
	\brief Tests that app_server refuses requests about more characters than
		can be in a reply.

	In 32 bit, the size of the arrays for that many characters wraps around, so
	that they are too small. The test doesn't provoke this: with the count it
	uses, the size is close to 4 GB in 32 bit, and at least 16 GB in 64 bit. A
	server without the fix tries to allocate that and answers "out of memory".
	So the test only runs with less than 16 GB of free memory and swap space.

	With the argument --large, it also sends the requests that need less (2 GB
	or 8 GB). A server without the fix may really use that much memory for
	them, so do that only in a virtual machine.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Font.h>
#include <OS.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 60 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


//!	Asks about \a count characters, but sends only one.
static status_t
send_request(int32 code, int32 count)
{
	const uint32 font = be_plain_font->FamilyAndStyle();
	const bool escapements = code == AS_GET_ESCAPEMENTS
		|| code == AS_GET_ESCAPEMENTS_AS_FLOATS;

	BPrivate::AppServerLink link;
	link.StartMessage(code);
	link.Attach<uint16>(font >> 16);
	link.Attach<uint16>(font & 0xffff);

	if (code == AS_GET_GLYPH_SHAPES) {
		link.Attach<float>(12);
		link.Attach<float>(90);
		link.Attach<float>(0);
		link.Attach<float>(0);
		link.Attach<uint32>(0);
	} else if (escapements) {
		link.Attach<float>(12);
		link.Attach<uint8>(B_BITMAP_SPACING);
		link.Attach<float>(0);
		link.Attach<uint32>(0);
		link.Attach<float>(0);
		link.Attach<float>(0);
		if (code == AS_GET_ESCAPEMENTS)
			link.Attach<bool>(false);
	} else if (code == AS_GET_BOUNDINGBOXES_CHARS) {
		escapement_delta delta = { 0, 0 };
		link.Attach<float>(12);
		link.Attach<float>(0);
		link.Attach<float>(90);
		link.Attach<float>(0);
		link.Attach<uint8>(B_BITMAP_SPACING);
		link.Attach<uint32>(0);
		link.Attach<font_metric_mode>(B_SCREEN_METRIC);
		link.Attach<bool>(false);
		link.Attach<escapement_delta>(delta);
	} else if (code == AS_GET_STRING_WIDTHS) {
		link.Attach<float>(12);
		link.Attach<uint8>(B_BITMAP_SPACING);
	}

	link.Attach<int32>(count);
	link.Attach<int32>(1);
	link.Attach("a", 1);
	if (code == AS_GET_HAS_GLYPHS)
		link.Attach<bool>(false);

	int32 reply;
	status_t status = link.FlushWithReply(reply);
	if (status != B_OK) {
		printf("FAIL: no reply: %s\n", strerror(status));
		_exit(1);
	}
	return reply;
}


static void
check(const char* name, int32 code, status_t expected = B_BAD_DATA)
{
	const status_t good = send_request(code, 1);
	const status_t status = send_request(code, INT32_MAX);
	const bool ok = good == B_OK && status == expected;
	printf("%s: %s: one: %s, ", ok ? "PASS" : "FAIL", name, strerror(good));
	printf("too many: %s\n", strerror(status));
	fflush(stdout);
	if (!ok)
		sFailures++;
}


int
main(int argc, char** argv)
{
	signal(SIGALRM, timed_out);
	alarm(60);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-GlyphCountsTest", &status);
	if (status != B_OK) {
		printf("CANNOT RUN: cannot connect to app_server\n");
		return 2;
	}

	system_info info;
	get_system_info(&info);
	if ((info.max_pages - info.used_pages + info.free_swap_pages) * B_PAGE_SIZE
			>= 16ULL * 1024 * 1024 * 1024) {
		printf("CANNOT RUN: there is too much free memory\n");
		return 2;
	}

	check("glyph shapes", AS_GET_GLYPH_SHAPES);
	check("edges", AS_GET_EDGES);
	check("escapements", AS_GET_ESCAPEMENTS);
	check("bounding boxes", AS_GET_BOUNDINGBOXES_CHARS);
	if (argc > 1 && strcmp(argv[1], "--large") == 0) {
		check("has glyphs", AS_GET_HAS_GLYPHS);
		check("escapements (float)", AS_GET_ESCAPEMENTS_AS_FLOATS);
		check("string widths", AS_GET_STRING_WIDTHS, B_BAD_VALUE);
	}

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
