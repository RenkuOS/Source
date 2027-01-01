/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Draws shapes that are partly above and left of the view, and the same in a
	view that is moved so that all of it is visible. What both show must be the
	same. Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <View.h>


static const int32 kSize = 300;
static const int32 kShift = 128;
	// keeps fractions exact

enum {
	kFillArc, kStrokeArc, kFillEllipse, kStrokeEllipse, kFillTriangle,
	kStrokeLine, kStrokeRect, kFillRoundRect, kGradient, kBitmap, kString,
	kKindCount
};

static const char* const kKinds[] = { "FillArc", "StrokeArc", "FillEllipse",
	"StrokeEllipse", "FillTriangle", "StrokeLine", "StrokeRect",
	"FillRoundRect", "vertical gradient", "scaled bitmap", "string" };


static void
draw(BView* view, int kind, float fraction, const BBitmap* source)
{
	const BRect rect(-20 + fraction, -7 + fraction, 55 + fraction,
		15 + fraction);
	switch (kind) {
		case kFillArc:
			view->FillArc(rect, -283, -265);
			break;
		case kStrokeArc:
			view->StrokeArc(rect, -283, -265);
			break;
		case kFillEllipse:
			view->FillEllipse(rect);
			break;
		case kStrokeEllipse:
			view->StrokeEllipse(rect);
			break;
		case kFillTriangle:
			view->FillTriangle(rect.LeftTop(), rect.RightTop(),
				rect.LeftBottom() + BPoint(25, 20));
			break;
		case kStrokeLine:
			view->StrokeLine(rect.LeftTop(), rect.RightBottom());
			break;
		case kStrokeRect:
			// its right and bottom edges are visible
			view->StrokeRect(rect);
			break;
		case kFillRoundRect:
			view->FillRoundRect(rect, 8, 8);
			break;
		case kGradient:
		{
			BGradientLinear gradient(rect.LeftTop(), rect.LeftBottom());
			gradient.AddColor((rgb_color){ 255, 0, 0, 255 }, 0);
			gradient.AddColor((rgb_color){ 0, 0, 255, 255 }, 255);
			view->FillRect(rect, gradient);
			break;
		}
		case kBitmap:
			view->DrawBitmap(source, source->Bounds(), rect);
			break;
		case kString:
			view->DrawString("Renku", BPoint(rect.left, 15 + rect.top));
			break;
	}
}


/*!	Draws into a new bitmap, in a view moved by \a shift. Returns NULL on
	failure.
*/
static BBitmap*
picture(int kind, float fraction, float shift, const BBitmap* source)
{
	BBitmap* bitmap = new BBitmap(BRect(0, 0, kSize - 1, kSize - 1), B_RGB32,
		true);
	BView* view = new BView(bitmap->Bounds().OffsetByCopy(shift, shift),
		"test", B_FOLLOW_NONE, B_WILL_DRAW);
	if (bitmap->InitCheck() != B_OK || !bitmap->Lock())
		return NULL;
	memset(bitmap->Bits(), 0xff, bitmap->BitsLength());
	bitmap->AddChild(view);
	draw(view, kind, fraction, source);
	view->Sync();
	bitmap->Unlock();
	return bitmap;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-negative_coordinates_test");

	BBitmap source(BRect(0, 0, 9, 9), B_RGB32);
	for (int32 i = 0; i < (int32)source.BitsLength() / 4; i++)
		((uint32*)source.Bits())[i] = 0xff000000 | (i * 2654435);

	static const float kFractions[] = { 0, 0.25, 0.5, 0.75 };
	int failures = 0;
	int count = 0;
	for (int kind = 0; kind < kKindCount; kind++) {
		for (int i = 0; i < 4; i++) {
			BBitmap* cut = picture(kind, kFractions[i], 0, &source);
			BBitmap* whole = picture(kind, kFractions[i], kShift, &source);
			if (cut == NULL || whole == NULL) {
				printf("CANNOT RUN: no bitmap to draw into\n");
				return 2;
			}

			int drawn = 0;
			int different = 0;
			int most = 0;
			for (int32 y = 0; y < kSize - kShift; y++) {
				const uint32* a = (const uint32*)((const uint8*)cut->Bits()
					+ y * cut->BytesPerRow());
				const uint32* b = (const uint32*)((const uint8*)whole->Bits()
					+ (y + kShift) * whole->BytesPerRow()) + kShift;
				for (int32 x = 0; x < kSize - kShift; x++) {
					if ((b[x] & 0xffffff) != 0xffffff)
						drawn++;
					int off = 0;
					for (int shift = 0; shift < 24; shift += 8) {
						off = max_c(off, abs((int)(a[x] >> shift & 0xff)
							- (int)(b[x] >> shift & 0xff)));
					}
					// LCD smoothing may round differently by one.
					if (off > 1)
						different++;
					most = max_c(most, off);
				}
			}
			delete cut;
			delete whole;

			count++;
			if (different > 0 || drawn == 0) {
				failures++;
				printf("%s at a fraction of %g: %d of %d pixels differ, by up to"
					" %d\n", kKinds[kind], kFractions[i], different, drawn, most);
			}
		}
	}

	printf("%s: %d of %d drawings differ\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
