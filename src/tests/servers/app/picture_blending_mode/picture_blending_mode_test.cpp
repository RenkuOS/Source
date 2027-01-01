/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that BView::SetBlendingMode() also works in pictures and layers.

	Everything is drawn into a bitmap directly, and again by way of a picture or
	a layer. Both must look the same. Text that is drawn without smoothing must
	stay so in a picture, too.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <Picture.h>
#include <View.h>


static const BRect kBounds(0, 0, 99, 79);

static const struct {
	const char*		name;
	source_alpha	source;
	alpha_function	function;
	bool			inLayers;
		// the others depend on what is below, which a layer doesn't know
} kModes[] = {
	{ "pixel, overlay", B_PIXEL_ALPHA, B_ALPHA_OVERLAY, true },
	{ "pixel, composite", B_PIXEL_ALPHA, B_ALPHA_COMPOSITE, true },
	{ "constant, overlay", B_CONSTANT_ALPHA, B_ALPHA_OVERLAY, true },
	{ "constant, composite", B_CONSTANT_ALPHA, B_ALPHA_COMPOSITE, true },
	{ "pixel, source in", B_PIXEL_ALPHA, B_ALPHA_COMPOSITE_SOURCE_IN, false },
	{ "pixel, source out", B_PIXEL_ALPHA, B_ALPHA_COMPOSITE_SOURCE_OUT, false },
	{ "pixel, destination out", B_PIXEL_ALPHA,
		B_ALPHA_COMPOSITE_DESTINATION_OUT, false },
	{ "pixel, xor", B_PIXEL_ALPHA, B_ALPHA_COMPOSITE_XOR, false },
	{ "pixel, difference", B_PIXEL_ALPHA, B_ALPHA_COMPOSITE_DIFFERENCE, false }
};
static const int32 kModeCount = sizeof(kModes) / sizeof(kModes[0]);

enum { kDirect, kInPicture, kBeforePicture, kAfterMode, kNestedPicture,
	kInLayer, kWayCount };
static const char* const kWays[] = { "direct", "picture",
	"set before the picture", "picture, set after the drawing mode",
	"nested picture", "layer" };


static void
set_mode(BView* view, int32 mode, bool modeFirst)
{
	if (modeFirst)
		view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(kModes[mode].source, kModes[mode].function);
	if (!modeFirst)
		view->SetDrawingMode(B_OP_ALPHA);
}


static void
draw_contents(BView* view, const BBitmap* source)
{
	view->SetHighColor(0, 60, 200, 128);
	view->DrawBitmap(source, BPoint(10, 10));
	view->FillRect(BRect(50, 10, 79, 39));
	view->SetHighColor(200, 60, 0, 255);
	view->FillRect(BRect(60, 20, 89, 59));
}


static void
draw(BView* view, int32 mode, int32 way, const BBitmap* source)
{
	BPicture picture;
	BPicture nested;

	// PopState() also makes sure that the view itself has other modes when the
	// picture is drawn.
	view->PushState();
	switch (way) {
		case kDirect:
			set_mode(view, mode, false);
			draw_contents(view, source);
			break;

		case kInPicture:
		case kAfterMode:
			view->BeginPicture(&picture);
			set_mode(view, mode, way == kAfterMode);
			draw_contents(view, source);
			view->EndPicture();
			break;

		case kBeforePicture:
			set_mode(view, mode, false);
			view->BeginPicture(&picture);
			draw_contents(view, source);
			view->EndPicture();
			break;

		case kNestedPicture:
			view->BeginPicture(&nested);
			set_mode(view, mode, false);
			draw_contents(view, source);
			view->EndPicture();
			view->PopState();
			view->PushState();
			view->BeginPicture(&picture);
			view->DrawPicture(&nested, B_ORIGIN);
			view->EndPicture();
			break;

		case kInLayer:
			view->BeginLayer(255);
			set_mode(view, mode, false);
			draw_contents(view, source);
			view->EndLayer();
			break;
	}
	view->PopState();

	if (way != kDirect && way != kInLayer)
		view->DrawPicture(&picture, B_ORIGIN);
}


static BBitmap*
create_bitmap(BView** _view)
{
	BBitmap* bitmap = new BBitmap(kBounds, B_RGB32, true);
	if (bitmap->InitCheck() != B_OK || !bitmap->Lock()) {
		printf("CANNOT RUN: can't create a bitmap\n");
		exit(2);
	}
	memset(bitmap->Bits(), 0xff, bitmap->BitsLength());
	*_view = new BView(kBounds, "test", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap->AddChild(*_view);
	return bitmap;
}


static int32
count_different(const BBitmap* a, const BBitmap* b, int& most)
{
	const uint8* first = (const uint8*)a->Bits();
	const uint8* second = (const uint8*)b->Bits();
	int32 count = 0;
	most = 0;
	for (int32 i = 0; i < (int32)a->BitsLength(); i += 4) {
		int difference = 0;
		for (int32 k = 0; k < 3; k++)
			difference = max_c(difference, abs(first[i + k] - second[i + k]));
		if (difference > 3)
			count++;
				// layers are rounded once more
		most = max_c(most, difference);
	}
	return count;
}


//!	Returns the number of pixels of a text that are neither black nor white.
static int32
count_smooth_pixels(bool picture)
{
	BView* view;
	BBitmap* bitmap = create_bitmap(&view);
	BPicture recorded;
	BFont font(be_plain_font);
	font.SetSize(50);
		// smaller glyphs are always smooth

	view->ForceFontAliasing(true);
	if (picture)
		view->BeginPicture(&recorded);
	view->SetFont(&font);
	view->DrawString("Re", BPoint(5, 60));
	if (picture) {
		view->EndPicture();
		view->DrawPicture(&recorded, B_ORIGIN);
	}
	view->Sync();
	bitmap->Unlock();

	int32 black = 0;
	int32 smooth = 0;
	const uint32* bits = (const uint32*)bitmap->Bits();
	for (int32 i = 0; i < (int32)bitmap->BitsLength() / 4; i++) {
		const uint32 color = bits[i] & 0xffffff;
		if (color == 0)
			black++;
		else if (color != 0xffffff)
			smooth++;
	}
	delete bitmap;
	if (black == 0) {
		printf("no text was drawn\n");
		return -1;
	}
	return smooth;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-picture_blending_mode_test");

	// half transparent at the top, opaque at the bottom
	BBitmap source(BRect(0, 0, 29, 49), B_RGBA32);
	uint32* bits = (uint32*)source.Bits();
	for (int32 i = 0; i < (int32)source.BitsLength() / 4; i++)
		bits[i] = i < (int32)source.BitsLength() / 8 ? 0x80208040 : 0xff802040;

	int failures = 0;
	int count = 0;
	for (int32 mode = 0; mode < kModeCount; mode++) {
		BView* view;
		BBitmap* expected = create_bitmap(&view);
		draw(view, mode, kDirect, &source);
		view->Sync();
		expected->Unlock();

		for (int32 way = kDirect + 1; way < kWayCount; way++) {
			if (way == kInLayer && !kModes[mode].inLayers)
				continue;

			BBitmap* bitmap = create_bitmap(&view);
			draw(view, mode, way, &source);
			view->Sync();
			bitmap->Unlock();

			count++;
			int most;
			const int32 different = count_different(expected, bitmap, most);
			if (different > 0) {
				failures++;
				printf("%s, %s: %d pixels differ, by up to %d\n",
					kModes[mode].name, kWays[way], (int)different, most);
			}
			delete bitmap;
		}
		delete expected;
	}

	if (count_smooth_pixels(false) != 0) {
		printf("CANNOT RUN: ForceFontAliasing() doesn't work at all\n");
		return 2;
	}
	count++;
	const int32 smooth = count_smooth_pixels(true);
	if (smooth != 0) {
		failures++;
		printf("ForceFontAliasing(), picture: %d smooth pixels\n", (int)smooth);
	}

	printf("%s: %d of %d cases failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
