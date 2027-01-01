/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Draws round rects whose radii don't fit, or are no positive numbers. They used
	to be drawn outside of their rect, or never to be finished. Now the radii are
	made smaller, both by the same factor.

	Everything is drawn into bitmaps, nothing shows up on the screen. LCD smoothing
	is switched off for a moment, it also changes the pixels next to an edge.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <View.h>


// private libbe API
void set_subpixel_antialiasing(bool subpixel);
status_t get_subpixel_antialiasing(bool* subpixel);


static const int32 kSize = 100;

// Strokes can leave a trace next to corners that are less than a pixel wide.
static const int kTolerance = 10;

static const BRect kRects[] = {
	BRect(43, 20, 47, 80),
	BRect(20, 43, 80, 47),
	BRect(43, 20, 44, 80),
	BRect(20, 43, 80, 44),
	BRect(43, 20, 43, 80),
	BRect(20, 43, 80, 43),
	BRect(43, 43, 43, 43),
	BRect(30, 30, 70, 60)
};

static const float kRadii[][2] = {
	{ 13, 7.5 }, { 7.5, 13 }, { 40, 40 }, { 1000, 1000 }, { 3, 500 },
	// square corners
	{ 0, 0 }, { -5, -5 }, { -1000, -1000 }, { NAN, NAN },
	// these kept app_server busy forever
	{ 1e38, 1e38 }, { HUGE_VALF, HUGE_VALF }
};

enum {
	kFill,
	kStroke,
	kGradientFill,
	kGradientStroke,
	kKindCount
};

static const char* const kKinds[] = { "FillRoundRect()", "StrokeRoundRect()",
	"FillRoundRect(), gradient", "StrokeRoundRect(), gradient" };


static BGradientLinear
black_gradient()
{
	BGradientLinear gradient(BPoint(0, 0), BPoint(kSize, 0));
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 0);
	gradient.AddColor((rgb_color){ 0, 0, 0, 255 }, 255);
	return gradient;
}


static void
draw(BBitmap& bitmap, BView* view, int kind, BRect rect, float xRadius,
	float yRadius)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());

	const BGradientLinear gradient = black_gradient();

	switch (kind) {
		case kFill:
			view->FillRoundRect(rect, xRadius, yRadius);
			break;
		case kStroke:
			view->StrokeRoundRect(rect, xRadius, yRadius);
			break;
		case kGradientFill:
			view->FillRoundRect(rect, xRadius, yRadius, gradient);
			break;
		case kGradientStroke:
			view->StrokeRoundRect(rect, xRadius, yRadius, gradient);
			break;
	}
	view->Sync();
}


static int
pixel_at(const BBitmap& bitmap, int32 x, int32 y)
{
	return ((const uint8*)bitmap.Bits() + y * bitmap.BytesPerRow())[x * 4 + 1];
}


/*!	Returns what is wrong, or NULL: nothing may be outside of the rect, and the
	round rect has to touch the middle of each of its sides.
*/
static const char*
find_fault(const BBitmap& bitmap, BRect rect)
{
	for (int32 y = 0; y < kSize; y++) {
		for (int32 x = 0; x < kSize; x++) {
			if (!rect.Contains(BPoint(x, y))
				&& pixel_at(bitmap, x, y) < 255 - kTolerance) {
				return "drawn outside of the rect";
			}
		}
	}

	const int32 x = (int32)(rect.left + rect.right) / 2;
	const int32 y = (int32)(rect.top + rect.bottom) / 2;
	if (pixel_at(bitmap, (int32)rect.left, y) > 200
		|| pixel_at(bitmap, (int32)rect.right, y) > 200
		|| pixel_at(bitmap, x, (int32)rect.top) > 200
		|| pixel_at(bitmap, x, (int32)rect.bottom) > 200) {
		return "does not reach the sides of the rect";
	}
	return NULL;
}


/*!	Returns whether a rect without width or height is stroked like one without
	round corners.
*/
static bool
check_thin(BBitmap& bitmap, BView* view, int kind, BRect rect, float xRadius,
	float yRadius)
{
	draw(bitmap, view, kind, rect, xRadius, yRadius);
	BBitmap result(&bitmap);

	memset(bitmap.Bits(), 255, bitmap.BitsLength());
	if (kind == kStroke)
		view->StrokeRect(rect);
	else
		view->StrokeRect(rect, black_gradient());
	view->Sync();
	return memcmp(bitmap.Bits(), result.Bits(), bitmap.BitsLength()) == 0;
}


/*!	Returns whether the picture of a round rect is the same with the radii that
	just fit.
*/
static bool
check_factor(BBitmap& bitmap, BView* view, int kind, BRect rect, float xRadius,
	float yRadius)
{
	draw(bitmap, view, kind, rect, xRadius, yRadius);
	BBitmap result(&bitmap);

	// the rect of a stroke goes through the centers of the pixels
	const bool stroke = kind == kStroke || kind == kGradientStroke;
	const float factor = min_c(1, min_c((rect.Width() + !stroke) / xRadius,
		(rect.Height() + !stroke) / yRadius) / 2);
	draw(bitmap, view, kind, rect, xRadius * factor, yRadius * factor);

	for (int32 y = 0; y < kSize; y++) {
		for (int32 x = 0; x < kSize; x++) {
			if (abs(pixel_at(bitmap, x, y) - pixel_at(result, x, y))
					> kTolerance) {
				return false;
			}
		}
	}
	return true;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-round_rect_radius_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	bool userSetting;
	if (bitmap.InitCheck() != B_OK
		|| get_subpixel_antialiasing(&userSetting) != B_OK) {
		printf("CANNOT RUN: no bitmap or no settings\n");
		return 2;
	}
	set_subpixel_antialiasing(false);
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();
	view->SetHighColor(0, 0, 0);

	int failures = 0;
	int count = 0;
	const int kRectCount = sizeof(kRects) / sizeof(kRects[0]);
	const int kRadiiCount = sizeof(kRadii) / sizeof(kRadii[0]);
	for (int i = 0; i < kRadiiCount * kRectCount; i++) {
		const float xRadius = kRadii[i / kRectCount][0];
		const float yRadius = kRadii[i / kRectCount][1];
		const BRect rect = kRects[i % kRectCount];
		for (int kind = 0; kind < kKindCount; kind++) {
			const char* fault;
			if ((kind == kStroke || kind == kGradientStroke)
				&& (rect.Width() == 0 || rect.Height() == 0)) {
				fault = check_thin(bitmap, view, kind, rect, xRadius, yRadius)
					? NULL : "differs from StrokeRect()";
			} else {
				draw(bitmap, view, kind, rect, xRadius, yRadius);
				fault = find_fault(bitmap, rect);
			}
			if (fault == NULL && xRadius > 0 && xRadius < 1e6
				&& !check_factor(bitmap, view, kind, rect, xRadius, yRadius)) {
				fault = "the corners have another shape";
			}
			count++;
			if (fault != NULL) {
				printf("WRONG: %s, (%g,%g)-(%g,%g), radii %g, %g: %s\n",
					kKinds[kind], rect.left, rect.top, rect.right, rect.bottom,
					xRadius, yRadius, fault);
				fflush(stdout);
				failures++;
			}
		}
	}

	// a rect with room for such radii
	const float kHuge = 1e20;
	draw(bitmap, view, kFill, BRect(-kHuge, -kHuge, kHuge, kHuge), kHuge / 2,
		kHuge / 2);

	set_subpixel_antialiasing(userSetting);
	get_subpixel_antialiasing(&userSetting);

	printf("%s: %d of %d round rects are wrong\n",
		failures == 0 ? "PASS" : "FAIL", failures, count);
	return failures == 0 ? 0 : 1;
}
