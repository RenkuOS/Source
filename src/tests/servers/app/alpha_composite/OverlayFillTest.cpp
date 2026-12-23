/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks app_server's solid B_ALPHA_OVERLAY FillRect() into a B_RGBA32
	bitmap whose pixels, alpha included, start random: every pixel the fill
	covers must get alpha 255, as the other B_ALPHA_OVERLAY paths write, and
	every other pixel must stay unchanged.

	With the identity transform, the fill takes the _BlendRect32() fast path,
	whose color channels are also checked against its per-pixel formula. A
	transform with a shear too small to move any coordinate makes the fill take
	the generic AGG path instead (spans of 4 pixels or more use the same
	blend_line32(), shorter ones and the edges BLEND16()); there only the alpha
	byte and the untouched pixels are checked, because both paths round the
	color channels differently. A third of the cases are constrained to a
	clipping region of several rects.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Region.h>
#include <View.h>


static const int32 kSize = 96;
static const int32 kCases = 400;


static uint32 sSeed = 12345;


static uint32
random_value()
{
	// xorshift32
	sSeed ^= sSeed << 13;
	sSeed ^= sSeed >> 17;
	sSeed ^= sSeed << 5;
	return sSeed;
}


static int32
random_range(int32 min, int32 max)
{
	return min + (int32)(random_value() % (uint32)(max - min + 1));
}


//! The fast path's result for one pixel (blend_line32()).
static void
blend_overlay(uint8* pixel, const rgb_color& color)
{
	uint8 a = color.alpha;
	uint8 r = (color.red * a) >> 8;
	uint8 g = (color.green * a) >> 8;
	uint8 b = (color.blue * a) >> 8;
	uint8 ia = 255 - a;
	pixel[0] = ((pixel[0] * ia) >> 8) + b;
	pixel[1] = ((pixel[1] * ia) >> 8) + g;
	pixel[2] = ((pixel[2] * ia) >> 8) + r;
	pixel[3] = 255;
}


/*!	Fills one random rect and checks the result. Returns whether it is as
	expected.
*/
static bool
run_case(BBitmap* bitmap, int32 index, bool generic)
{
	BView* view = bitmap->ChildAt(0);
	uint8* bits = (uint8*)bitmap->Bits();
	int32 bpr = bitmap->BytesPerRow();

	for (size_t i = 0; i < bitmap->BitsLength(); i++)
		bits[i] = (uint8)random_value();
	uint8* original = (uint8*)malloc(bitmap->BitsLength());
	memcpy(original, bits, bitmap->BitsLength());

	BRegion region;
	bool constrain = random_value() % 3 == 0;
	if (constrain) {
		for (int32 count = random_range(1, 4); count > 0; count--) {
			int32 left = random_range(-8, kSize);
			int32 top = random_range(-8, kSize);
			region.Include(BRect(left, top, left + random_range(0, 50),
				top + random_range(0, 50)));
		}
	}

	int32 left = random_range(-20, kSize + 4);
	int32 top = random_range(-20, kSize + 4);
	BRect rect(left, top, left + random_range(0, 70),
		top + random_range(0, 70));
	rgb_color color;
	color.red = (uint8)random_value();
	color.green = (uint8)random_value();
	color.blue = (uint8)random_value();
	switch (random_value() % 4) {
		case 0:
			color.alpha = 255;
			break;
		case 1:
			// the generic path skips edge pixels at alpha 0
			color.alpha = generic ? 1 : 0;
			break;
		default:
			color.alpha = (uint8)random_range(1, 254);
			break;
	}
	bool low = (random_value() & 1) != 0;

	bitmap->Lock();
	view->ConstrainClippingRegion(constrain ? &region : NULL);
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
	BAffineTransform transform;
	if (generic)
		transform.shx = 1e-30;
	view->SetTransform(transform);
	if (low)
		view->SetLowColor(color);
	else
		view->SetHighColor(color);
	view->FillRect(rect, low ? B_SOLID_LOW : B_SOLID_HIGH);
	view->Sync();
	bitmap->Unlock();

	bool same = true;
	for (int32 y = 0; y < kSize && same; y++) {
		for (int32 x = 0; x < kSize; x++) {
			const uint8* before = original + y * bpr + x * 4;
			const uint8* after = bits + y * bpr + x * 4;
			bool covered = rect.Contains(BPoint(x, y))
				&& (!constrain || region.Contains(BPoint(x, y)));
			uint8 expected[4];
			memcpy(expected, before, 4);
			if (covered)
				blend_overlay(expected, color);

			bool ok;
			if (!covered)
				ok = memcmp(after, before, 4) == 0;
			else if (generic)
				ok = after[3] == 255;
			else
				ok = memcmp(after, expected, 4) == 0;
			if (ok)
				continue;

			printf("FAIL %s case %" B_PRId32 " (%s, rect %" B_PRId32 ",%"
				B_PRId32 " %gx%g, alpha %u%s): pixel (%" B_PRId32 ", %" B_PRId32
				") bgra %u %u %u %u, was %u %u %u %u", generic ? "generic"
				: "fast", index, low ? "low" : "high", left, top,
				rect.Width() + 1, rect.Height() + 1, color.alpha,
				constrain ? ", clipped" : "", x, y, after[0], after[1],
				after[2], after[3], before[0], before[1], before[2],
				before[3]);
			if (covered && !generic) {
				printf(", expected %u %u %u %u", expected[0], expected[1],
					expected[2], expected[3]);
			}
			printf("\n");
			same = false;
			break;
		}
	}

	free(original);
	return same;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-OverlayFillTest");

	BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap* bitmap = new BBitmap(bounds, B_RGBA32, true);
	bitmap->AddChild(new BView(bounds, "target", 0, 0));

	int32 failures = 0;
	for (int32 generic = 0; generic < 2; generic++) {
		int32 pathFailures = 0;
		for (int32 i = 0; i < kCases; i++) {
			if (!run_case(bitmap, i, generic != 0))
				pathFailures++;
		}
		printf("%s path: %" B_PRId32 " of %" B_PRId32 " cases differ\n",
			generic != 0 ? "generic" : "fast", pathFailures, kCases);
		failures += pathFailures;
	}

	printf("%s: %" B_PRId32 " of %" B_PRId32 " cases differ\n",
		failures == 0 ? "PASS" : "FAIL", failures, kCases * 2);

	delete bitmap;
	return failures == 0 ? 0 : 1;
}
