/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Checks the limits of the pictures that the glyph cache keeps of outlines: how
// many there are of a glyph, how much memory they all take, and that they go
// with their FontCacheEntry.


#include "FontCache.h"
#include "TextCanvas.h"


static bool sPassed = true;


static void
check(bool condition, const char* what)
{
	printf("%s: %s, %d bytes\n", condition ? "PASS" : "FAIL", what,
		(int)GlyphPictures::TotalBytes());
	sPassed = sPassed && condition;
}


static void
draw(TextCanvas& canvas, const ServerFont& font, const char* text, float x,
	int32 count)
{
	for (int32 i = 0; i < count; i++)
		canvas.Draw(font, text, BPoint(x, 120));
}


int
main()
{
	FontStyle* style = load_test_font();
	TextCanvas canvas;
	gSubpixelAntialiasing = true;

	ServerFont font(*style, 52);
	draw(canvas, font, "e", 10, 1);
	check(GlyphPictures::TotalBytes() == 0, "no picture for the first time");
	draw(canvas, font, "e", 10, 1);
	const int32 one = GlyphPictures::TotalBytes();
	check(one > 0, "a picture for the second time");
	draw(canvas, font, "e", 10, 3);
	draw(canvas, font, "e", 27, 3);
	check(GlyphPictures::TotalBytes() == one, "the same one afterwards");

	for (int32 i = 0; i < 256; i++)
		draw(canvas, font, "e", 10 + i / 256.0, 1);
	check(GlyphPictures::TotalBytes() == one, "none for positions used once");

	for (int32 i = 0; i < 256; i++)
		draw(canvas, font, "e", 10 + i / 256.0, 2);
	check(GlyphPictures::TotalBytes() < one * 10, "at most 8 of a glyph");

	ServerFont bigFont(*style, 97);
	int32 before = GlyphPictures::TotalBytes();
	draw(canvas, bigFont, "e", 10, 3);
	check(GlyphPictures::TotalBytes() == before, "none above 96 pixels");

	// Fewer sizes than there can be entries, so that none goes meanwhile.
	int32 most = 0;
	for (int32 size = 70; size < 95; size++) {
		ServerFont font(*style, size);
		for (int32 position = 0; position < 8; position++) {
			for (char c = '!'; c <= '~'; c++) {
				const char text[] = { c, '\0' };
				draw(canvas, font, text, 10 + position / 8.0, 2);
				most = max_c(most, GlyphPictures::TotalBytes());
			}
		}
	}
	check(most <= GlyphPictures::kMaxTotalBytes, "never above the limit");
	check(most > GlyphPictures::kMaxTotalBytes * 0.9, "the limit was reached");

	FontCache::Default()->RemoveEntriesFor(style);
	check(GlyphPictures::TotalBytes() == 0, "the memory is given back");
	draw(canvas, font, "e", 10, 2);
	check(GlyphPictures::TotalBytes() == one, "and can be used again");

	printf("%s\n", sPassed ? "PASSED" : "FAILED");
	fflush(stdout);
	_exit(sPassed ? 0 : 1);
		// don't tear down the font manager after the static font cache
}
