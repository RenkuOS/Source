/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Measures how long app_server's text renderer needs per glyph, and checks that
// text above 30 pixels that is drawn again is at least twice as fast as from
// its outlines, and has exactly the same pixels, wherever it is.


#include <math.h>

#include <OS.h>

#include "FontCache.h"
#include "TextCanvas.h"


static const char* const kText = "Kerning AVATAR suunnittelu";

static bool sPassed = true;


static void
check(bool condition, const char* what, float size, const char* kind)
{
	printf("%s: %g px, %s: %s\n", condition ? "PASS" : "FAIL", size, kind,
		what);
	sPassed = sPassed && condition;
}


/*!	Returns the nanoseconds per glyph: of drawing the text once, or the least of
	several rounds of drawing it repeatedly.
*/
static double
measure(TextCanvas& canvas, const ServerFont& font, int32 rounds, int32 count)
{
	bigtime_t best = B_INFINITE_TIMEOUT;
	for (int32 round = 0; round < rounds; round++) {
		bigtime_t start = system_time();
		for (int32 i = 0; i < count; i++)
			canvas.Draw(font, kText, BPoint(10, 120));
		bigtime_t time = system_time() - start;
		if (time < best)
			best = time;
	}
	return best * 1000.0 / count / strlen(kText);
}


static void
test_speed(TextCanvas& canvas, FontStyle* style, float size, const char* kind)
{
	ServerFont font(*style, size);

	FontCache::Default()->RemoveEntriesFor(style);
	const double first = measure(canvas, font, 1, 1);
	measure(canvas, font, 1, 3);
	const double again = measure(canvas, font, 15, 20);

	canvas.SetOutlines(true);
	const double outline = measure(canvas, font, 15, 20);
	canvas.SetOutlines(false);

	// moves by a part of a pixel that never comes back
	bigtime_t start = system_time();
	for (int32 i = 0; i < 200; i++)
		canvas.Draw(font, kText, BPoint(10 + i / 256.0, 120));
	const double moving
		= (system_time() - start) * 1000.0 / 200 / strlen(kText);

	printf("%3g px, %s: ns per glyph: first %6.0f, again %6.0f, moving %6.0f, "
		"outlines %6.0f, again is %.1f times as fast\n", size, kind, first,
		again, moving, outline, outline / again);

	if (size > 30 && size <= 96)
		check(again * 2 <= outline, "at least twice as fast", size, kind);
}


/*!	Draws with an empty cache, which is always from the outlines, and then
	repeatedly, and returns the biggest difference of a color value.
*/
static int32
difference(TextCanvas& canvas, FontStyle* style, const ServerFont& font,
	const BPoint* offsets, BPoint where)
{
	static uint8 expected[TextCanvas::kWidth * TextCanvas::kHeight * 4];
	int32 result = 0;

	FontCache::Default()->RemoveEntriesFor(style);
	for (int32 pass = 0; pass < 5; pass++) {
		canvas.Clear();
		if (offsets != NULL)
			canvas.Draw(font, kText, offsets);
		else
			canvas.Draw(font, kText, where);

		if (pass == 0) {
			memcpy(expected, canvas.Bits(), sizeof(expected));
			continue;
		}
		if (memcmp(expected, canvas.Bits(), sizeof(expected)) == 0)
			continue;
		for (size_t i = 0; i < sizeof(expected); i++) {
			int32 difference = abs(canvas.Bits()[i] - expected[i]);
			if (difference > result)
				result = difference;
		}
	}
	return result;
}


static float
random_between(float min, float max)
{
	return min + (max - min) * (rand() / (float)RAND_MAX);
}


static void
test_pixels(TextCanvas& canvas, FontStyle* style, float size, const char* kind)
{
	ServerFont font(*style, size);
	int32 worst = 0;

	for (int32 mode = 0; mode < 3; mode++) {
		// overlapping glyphs show with an alpha value
		canvas.SetMode(mode == 1 ? B_OP_ALPHA : B_OP_OVER,
			mode == 1 ? 90 : 255);
		canvas.SetMasked(mode == 2);

		static const float kPositions[] = { 10, 10.25, 10.3359375, 10.5,
			10.99609375 };
		for (int32 i = 0; i < 5; i++) {
			worst = max_c(worst, difference(canvas, style, font, NULL,
				BPoint(kPositions[i], 120)));
			worst = max_c(worst, difference(canvas, style, font, NULL,
				BPoint(10, kPositions[i] + 100)));
		}

		for (int32 i = 0; i < 20; i++) {
			// anywhere, also cut off at the left, top and bottom edges
			worst = max_c(worst, difference(canvas, style, font, NULL,
				BPoint(random_between(-3 * size, 2 * size),
					random_between(0, TextCanvas::kHeight + size / 4))));

			// from on top of each other to far apart, also backwards
			BPoint offsets[64];
			const float distance = random_between(0.1, 1.2) * size;
			float x = random_between(-size, size);
			for (int32 j = 0; j < 64; j++) {
				offsets[j] = BPoint(x, random_between(110, 125));
				x += random_between(-0.2, 1) * distance;
			}
			worst = max_c(worst, difference(canvas, style, font, offsets,
				BPoint()));
		}
	}
	canvas.SetMode(B_OP_OVER, 255);
	canvas.SetMasked(false);

	char what[64];
	snprintf(what, sizeof(what), "same pixels, biggest difference %d of 255",
		(int)worst);
	check(worst == 0, what, size, kind);
}


int
main()
{
	FontStyle* style = load_test_font();
	TextCanvas canvas;

	for (int32 subpixel = 0; subpixel < 2; subpixel++) {
		gSubpixelAntialiasing = subpixel != 0;
		const char* kind = subpixel != 0 ? "subpixel" : "gray";

		static const float kSizes[] = { 12, 31, 52, 96, 97 };
		for (int32 i = 0; i < 5; i++)
			test_speed(canvas, style, kSizes[i], kind);
		for (int32 i = 1; i < 5; i++)
			test_pixels(canvas, style, kSizes[i], kind);
	}

	printf("%s\n", sPassed ? "PASSED" : "FAILED");
	fflush(stdout);
	_exit(sPassed ? 0 : 1);
		// don't tear down the font manager after the static font cache
}
