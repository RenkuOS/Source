/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Compares glyphs that are drawn as text with their shapes. The curves of
// TrueType fonts, such as the default one, have one control point and those of
// a BShape two.


#include <stdio.h>
#include <stdlib.h>

#include <Application.h>
#include <Bitmap.h>
#include <Shape.h>
#include <View.h>


// Hinting moves edges by up to a pixel, which does not matter in a large glyph.
static const int32 kSize = 2000;


// Draws in white on black, the shape if there is one, and otherwise the text.
static void
draw(BBitmap& bitmap, const BFont& font, const char* text, BShape* shape)
{
	BView* view = new BView(bitmap.Bounds(), NULL, 0, 0);
	bitmap.Lock();
	bitmap.AddChild(view);
	view->SetHighColor(0, 0, 0);
	view->FillRect(view->Bounds());
	view->SetHighColor(255, 255, 255);
	view->SetLowColor(0, 0, 0);
	view->MovePenTo(300, 1600);
	if (shape != NULL)
		view->FillShape(shape);
	else {
		view->SetFont(&font);
		view->DrawString(text);
	}
	view->Sync();
	bitmap.Unlock();
}


int
main()
{
	BApplication app("application/x-vnd.Renku-GlyphShapesTest");
	BFont font(be_plain_font);
	font.SetSize(1500);

	bool passed = true;
	const char* const kGlyphs[] = { "I", "O", "o", "S", "8" };
	for (size_t i = 0; i < sizeof(kGlyphs) / sizeof(kGlyphs[0]); i++) {
		BShape shape;
		BShape* shapes[] = { &shape };
		font.GetGlyphShapes(kGlyphs[i], 1, shapes);

		BRect bounds(0, 0, kSize - 1, kSize - 1);
		BBitmap text(bounds, B_RGB32, true);
		BBitmap filled(bounds, B_RGB32, true);
		draw(text, font, kGlyphs[i], NULL);
		draw(filled, font, kGlyphs[i], &shape);

		int32 drawn = 0;
		int32 different = 0;
		const uint8* textBits = (const uint8*)text.Bits();
		const uint8* filledBits = (const uint8*)filled.Bits();
		for (int32 j = 1; j < text.BitsLength(); j += 4) {
			drawn += textBits[j];
			different += abs(textBits[j] - filledBits[j]);
		}
		const float percentage = drawn > 0 ? 100.0f * different / drawn : 100;
		printf("%s %s: the shape differs by %.1f %%\n",
			percentage < 2 ? "OK" : "FAIL", kGlyphs[i], percentage);
		passed = passed && percentage < 2;
	}
	return passed ? 0 : 1;
}
