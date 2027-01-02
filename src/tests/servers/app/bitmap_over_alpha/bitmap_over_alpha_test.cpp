/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Draws translucent bitmaps in B_OP_OVER in several ways that must give the
	same as the plain way: moved by a transform, clipped to a shape that is
	larger than the view, tiled, and scaled. Pixels with the transparent color
	must leave what was there before. Nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Shape.h>
#include <View.h>


static const int32 kSize = 16;
static const int32 kScale = 3;
static const BRect kBounds(0, 0, 63, 63);
static const BPoint kPlace(5, 6);

enum { kPlain, kMoved, kClipped, kTiled, kScaled, kFiltered, kWayCount };

static const char* const kWays[] = { "plain", "moved", "clipped", "tiled",
	"scaled", "scaled with a filter" };


//!	Returns NULL on failure.
static BBitmap*
picture(int way, const BBitmap* source)
{
	BBitmap* bitmap = new BBitmap(kBounds, B_RGB32, true);
	BView* view = new BView(kBounds, "test", B_FOLLOW_NONE, B_WILL_DRAW);
	if (bitmap->InitCheck() != B_OK || !bitmap->Lock())
		return NULL;
	bitmap->AddChild(view);
	view->SetHighColor(40, 200, 90);
	view->FillRect(kBounds);
	view->SetDrawingMode(B_OP_OVER);

	const BRect rect(source->Bounds().OffsetByCopy(kPlace));
	switch (way) {
		case kPlain:
			view->DrawBitmap(source, kPlace);
			break;
		case kMoved:
		{
			BAffineTransform transform;
			transform.TranslateBy(3, 4);
			view->SetTransform(transform);
			view->DrawBitmap(source, kPlace - BPoint(3, 4));
			break;
		}
		case kClipped:
		{
			BShape shape;
			shape.MoveTo(BPoint(-10, -10));
			shape.LineTo(BPoint(100, -10));
			shape.LineTo(BPoint(100, 100));
			shape.LineTo(BPoint(-10, 100));
			shape.Close();
			view->ClipToShape(&shape);
			view->DrawBitmap(source, kPlace);
			break;
		}
		case kTiled:
			view->DrawTiledBitmap(source, rect);
			break;
		case kScaled:
		case kFiltered:
			view->DrawBitmap(source, source->Bounds(), BRect(kPlace,
				kPlace + BPoint(kSize * kScale - 1, kSize * kScale - 1)),
				way == kFiltered ? B_FILTER_BITMAP_BILINEAR : 0);
			break;
	}
	view->Sync();
	bitmap->Unlock();
	return bitmap;
}


static const uint8*
pixel_at(const BBitmap* bitmap, int32 x, int32 y)
{
	return (const uint8*)bitmap->Bits() + y * bitmap->BytesPerRow() + x * 4;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-bitmap_over_alpha_test");

	static const color_space kSpaces[] = { B_RGBA32, B_RGB32 };
	int failures = 0;
	int count = 0;
	for (int s = 0; s < 2; s++) {
		// Four areas of one color each, so that a filter gives the same in the
		// middle of them: B_RGBA32 has alpha 128, 0, 255, and 40, and B_RGB32
		// has the transparent color in the second.
		BBitmap source(BRect(0, 0, kSize - 1, kSize - 1), kSpaces[s]);
		for (int32 i = 0; i < kSize * kSize; i++) {
			static const uint32 kColors[] = { 0x80c01020, 0x00ffffff,
				0xff3050f0, 0x28ffffff };
			const int area = i / kSize / 8 * 2 + i % kSize / 8;
			((uint32*)source.Bits())[i] = s == 1 && area == 1
				? B_TRANSPARENT_MAGIC_RGBA32 : kColors[area];
		}

		BBitmap* plain = picture(kPlain, &source);
		for (int way = kMoved; way < kWayCount; way++) {
			BBitmap* other = picture(way, &source);
			if (plain == NULL || other == NULL) {
				printf("CANNOT RUN: no bitmap to draw into\n");
				return 2;
			}
			const int32 scale = way >= kScaled ? kScale : 1;
			int compared = 0;
			int different = 0;
			int most = 0;
			for (int32 y = 0; y < kSize * scale; y++) {
				for (int32 x = 0; x < kSize * scale; x++) {
					const int32 sourceX = x / scale;
					const int32 sourceY = y / scale;
					if (way == kFiltered && (sourceX % 8 == 0
							|| sourceX % 8 == 7 || sourceY % 8 == 0
							|| sourceY % 8 == 7)) {
						continue;
					}
					const uint8* a = pixel_at(plain, 5 + sourceX, 6 + sourceY);
					const uint8* b = pixel_at(other, 5 + x, 6 + y);
					int off = 0;
					for (int i = 0; i < 3; i++)
						off = max_c(off, abs(a[i] - b[i]));
					compared++;
					// some of the ways round differently
					if (off > 1)
						different++;
					most = max_c(most, off);
				}
			}
			delete other;

			count++;
			if (different > 0) {
				failures++;
				printf("%s, %s: %d of %d pixels differ, by up to %d\n",
					s == 0 ? "B_RGBA32" : "B_RGB32", kWays[way], different,
					compared, most);
			}
		}

		// the plain way itself
		const uint8* background = pixel_at(plain, 0, 0);
		if (memcmp(pixel_at(plain, 5 + 12, 6 + 4), background, 3) != 0
			|| memcmp(pixel_at(plain, 5 + 4, 6 + 4), background, 3) == 0) {
			printf("the plain bitmap is wrong\n");
			failures++;
		}
		delete plain;
	}

	printf("%s: %d of %d checks failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
