/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Draws with patterns directly, in an opaque layer, and through a clipping
	picture, and compares the pixels: a pattern always starts at the origin of
	the view. The bitmaps of layers and clipping pictures only cover what is
	drawn, and start there. Nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <View.h>


static const BRect kBounds(0, 0, 127, 127);
static const pattern kDiagonal = { { 0x11, 0x22, 0x44, 0x88, 0x11, 0x22, 0x44,
	0x80 } };
	// the last row makes it different at each of the 64 offsets

enum { kDirect, kLayer, kClipPicture };
enum { kRect, kTriangle, kLine, kShapeCount };

static const char* const kShapes[] = { "rect", "triangle", "wide line" };


static void
draw(BView* view, int shape, BPoint at)
{
	view->SetPenSize(5);
	if (shape == kRect)
		view->FillRect(BRect(at, at + BPoint(40, 30)), kDiagonal);
	else if (shape == kTriangle) {
		view->FillTriangle(at, at + BPoint(50, 3), at + BPoint(4, 45),
			kDiagonal);
	} else
		view->StrokeLine(at, at + BPoint(40, 0), kDiagonal);
}


//!	Returns NULL on failure.
static BBitmap*
picture(int way, int shape, BPoint at)
{
	BBitmap* bitmap = new BBitmap(kBounds, B_RGB32, true);
	BView* view = new BView(kBounds, "test", B_FOLLOW_NONE, B_WILL_DRAW);
	if (bitmap->InitCheck() != B_OK || !bitmap->Lock())
		return NULL;
	memset(bitmap->Bits(), 0xff, bitmap->BitsLength());
	bitmap->AddChild(view);

	// What the low color covers is opaque in a layer, but not in a mask.
	if (way == kClipPicture)
		view->SetLowColor(0, 0, 0, 0);

	BPicture clip;
	if (way == kClipPicture) {
		view->BeginPicture(&clip);
		draw(view, shape, at);
		view->EndPicture();
		view->ClipToPicture(&clip);
		view->FillRect(kBounds);
	} else {
		if (way == kLayer)
			view->BeginLayer(255);
		draw(view, shape, at);
		if (way == kLayer)
			view->EndLayer();
	}
	view->Sync();
	bitmap->Unlock();
	return bitmap;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-layer_patterns_test");

	int failures = 0;
	int count = 0;
	for (int shape = 0; shape < kShapeCount; shape++) {
		for (int way = kLayer; way <= kClipPicture; way++) {
			int drawn = 0;
			int different = 0;
			int wrong = 0;
			for (int i = 0; i < 64; i++) {
				const BPoint at(20 + i % 8, 30 + i / 8);
				BBitmap* expected = picture(kDirect, shape, at);
				BBitmap* actual = picture(way, shape, at);
				if (expected == NULL || actual == NULL) {
					printf("CANNOT RUN: no bitmap to draw into\n");
					return 2;
				}
				const uint32* a = (const uint32*)expected->Bits();
				const uint32* b = (const uint32*)actual->Bits();
				const int before = different;
				for (int32 k = expected->BitsLength() / 4; k > 0; k--) {
					const uint32 colorA = *a++ & 0xffffff;
					const uint32 colorB = *b++ & 0xffffff;
					if (colorA == 0)
						drawn++;
					// Smooth edges are something else: layers and masks don't
					// have subpixel antialiasing.
					if ((colorA == 0 && colorB == 0xffffff)
						|| (colorA == 0xffffff && colorB == 0)) {
						different++;
					}
				}
				if (different != before)
					wrong++;
				delete expected;
				delete actual;
			}
			count++;
			if (wrong > 0 || drawn == 0) {
				failures++;
				printf("%s, %s: wrong at %d of 64 places, %d of %d pixels\n",
					kShapes[shape], way == kLayer ? "layer"
						: "clipping picture", wrong, different, drawn);
			}
		}
	}

	printf("%s: %d of %d checks failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
