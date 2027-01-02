/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file glyph_replies_test.cpp
	\brief Tests what app_server replies about characters a string doesn't have.

	Programs may ask for more characters than the string has, for example when
	they pass strlen() of a text with multibyte characters. The rest of the
	reply has to be empty, and not what was in app_server's memory before.

	Each request comes after one with a long string, so that the memory
	app_server probably uses again has something in it. With more characters
	than fit into app_server's stack arrays, that depends on its allocator: a
	server without the fix may pass those.

	Nothing appears on screen, and the requests are harmless to app_server.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Font.h>
#include <Point.h>
#include <Rect.h>


static const int32 kMaxChars = 1000;
static const char* const kShort = "l\xc3\xa9W";
static const int32 kShortChars = 3;

static char sLong[kMaxChars + 1];
static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


/*!	Checks \a reply, for kShort and \a numChars characters, against
	\a expected, for just the characters kShort has. The remaining entries
	have to equal \a empty, but the first one must not, unless \a allEmpty:
	then there was no reply.
*/
template<typename Type>
static void
check(const char* name, int32 numChars, const Type* reply,
	const Type* expected, const Type& empty, bool allEmpty = false)
{
	int32 wrong = 0;
	if (!allEmpty && memcmp(&reply[0], &empty, sizeof(Type)) == 0)
		wrong++;
	for (int32 i = 0; i < numChars; i++) {
		if (memcmp(&reply[i], i < kShortChars ? &expected[i] : &empty,
				sizeof(Type)) != 0) {
			wrong++;
		}
	}

	printf("%s: %s, %d characters: %d wrong\n", wrong == 0 ? "PASS" : "FAIL",
		name, (int)numChars, (int)wrong);
	fflush(stdout);
	if (wrong != 0)
		sFailures++;
}


static void
test(const BFont& font, int32 numChars)
{
	static bool has[kMaxChars];
	bool expectedHas[kShortChars] = { false };
	font.GetHasGlyphs(kShort, kShortChars, expectedHas);
	font.GetHasGlyphs(sLong, numChars, has);
	font.GetHasGlyphs(kShort, numChars, has);
	check("GetHasGlyphs", numChars, has, expectedHas, false);

	static edge_info edges[kMaxChars];
	edge_info expectedEdges[kShortChars] = { { 0, 0 } };
	const edge_info noEdges = { 0, 0 };
	font.GetEdges(kShort, kShortChars, expectedEdges);
	font.GetEdges(sLong, numChars, edges);
	font.GetEdges(kShort, numChars, edges);
	check("GetEdges", numChars, edges, expectedEdges, noEdges);

	static float widths[kMaxChars];
	float expectedWidths[kShortChars] = { 0 };
	font.GetEscapements(kShort, kShortChars, expectedWidths);
	font.GetEscapements(sLong, numChars, widths);
	font.GetEscapements(kShort, numChars, widths);
	check("GetEscapements (float)", numChars, widths, expectedWidths, 0.0f);

	static BPoint escapements[kMaxChars];
	static BPoint offsets[kMaxChars];
	BPoint expectedEscapements[kShortChars];
	BPoint expectedOffsets[kShortChars];
	font.GetEscapements(kShort, kShortChars, NULL, expectedEscapements,
		expectedOffsets);
	font.GetEscapements(sLong, numChars, NULL, escapements, offsets);
	font.GetEscapements(kShort, numChars, NULL, escapements, offsets);
	check("GetEscapements (BPoint)", numChars, escapements,
		expectedEscapements, BPoint());
	check("GetEscapements (offsets)", numChars, offsets, expectedOffsets,
		BPoint(), true);

	static BRect boxes[kMaxChars];
	BRect expectedBoxes[kShortChars];
	font.GetBoundingBoxesAsGlyphs(kShort, kShortChars, B_SCREEN_METRIC,
		expectedBoxes);
	font.GetBoundingBoxesAsGlyphs(sLong, numChars, B_SCREEN_METRIC, boxes);
	font.GetBoundingBoxesAsGlyphs(kShort, numChars, B_SCREEN_METRIC, boxes);
	check("GetBoundingBoxesAsGlyphs", numChars, boxes, expectedBoxes, BRect());
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-GlyphRepliesTest", &status);
	if (status != B_OK) {
		printf("CANNOT RUN: cannot connect to app_server\n");
		return 2;
	}

	for (int32 i = 0; i < kMaxChars; i++)
		sLong[i] = i % 2 == 0 ? 'l' : 'W';

	BFont font(be_plain_font);
	test(font, 50);
	test(font, kMaxChars);

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
