/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Clips to a square whose edges cover half a pixel, and fills it in layers. The
	clip may only be applied once: if it is applied again when the layer is
	drawn, the edges get too light. What was drawn in the layer before the clip
	was set must not be clipped at all.

	Everything is drawn into a bitmap, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <Region.h>
#include <Shape.h>
#include <View.h>


enum {
	kShape,
	kPicture,
	kInversePicture,
	kClipCount
};

static const char* const kClips[] = { "shape", "picture", "inverse picture" };

static const int32 kSize = 100;


static void
add_clip(BView* view, int clip)
{
	BShape shape;
	shape.MoveTo(BPoint(20.5, 20.5));
	shape.LineTo(BPoint(60.5, 20.5));
	shape.LineTo(BPoint(60.5, 60.5));
	shape.LineTo(BPoint(20.5, 60.5));
	shape.Close();
	if (clip == kShape) {
		view->ClipToShape(&shape);
		return;
	}

	BPicture picture;
	view->BeginPicture(&picture);
	view->PushState();
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	view->MovePenTo(0, 0);
	view->FillShape(&shape);
	view->PopState();
	view->EndPicture();
	if (clip == kPicture)
		view->ClipToPicture(&picture);
	else
		view->ClipToInversePicture(&picture);
}


/*!	Each character of \a steps is a call: 'c' clips, 'f' fills everything, 'r'
	fills a small rect outside of the clip, '(' begins a layer, '[' one with an
	opacity of 128, ')' ends it, and '{' and '}' push and pop the state.
*/
static void
draw(BBitmap& bitmap, BView* view, const char* steps, int clip)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());

	view->PushState();
	view->SetHighColor(0, 0, 0);
	for (const char* step = steps; *step != '\0'; step++) {
		switch (*step) {
			case 'c':
				add_clip(view, clip);
				break;
			case 'f':
				view->FillRect(view->Bounds());
				break;
			case 'r':
				view->FillRect(BRect(70, 70, 79, 79));
				break;
			case '(':
				view->BeginLayer(255);
				break;
			case '[':
				view->BeginLayer(128);
				break;
			case ')':
				view->EndLayer();
				break;
			case '{':
				view->PushState();
				break;
			case '}':
				view->PopState();
				break;
		}
	}
	view->PopState();
	view->Sync();
}


static uint8
pixel(const BBitmap& bitmap, int32 x, int32 y)
{
	return ((const uint8*)bitmap.Bits())[y * bitmap.BytesPerRow() + x * 4];
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-layer_clip_edges_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	static const struct {
		const char*	steps;
		int			opacity;
		bool		rect;	// is there, and not clipped
	} kCases[] = {
		{ "cf", 255, false },
		{ "c(f)", 255, false },
		{ "(cf)", 255, false },
		{ "({cf})", 255, false },
		{ "c((f))", 255, false },
		{ "(c(f))", 255, false },
		{ "((cf))", 255, false },
		{ "c[f)", 128, false },
		{ "[cf)", 128, false },
		{ "c([f))", 128, false },
		{ "c[(f))", 128, false },
		{ "[(cf))", 128, false },
		{ "c()f", 255, false },
		{ "(cr)f", 255, false },
		{ "(rcf)", 255, true },
		{ "(r(cf))", 255, true },
		{ "((rcf))", 255, true },
		{ "(r{cf})", 255, true },
	};
	const int kCaseCount = sizeof(kCases) / sizeof(kCases[0]);

	int failures = 0;
	for (int i = 0; i < kCaseCount * kClipCount; i++) {
		const int clip = i / kCaseCount;
		const char* const steps = kCases[i % kCaseCount].steps;
		const int opacity = kCases[i % kCaseCount].opacity;
		const bool inverse = clip == kInversePicture;
		if (inverse && kCases[i % kCaseCount].rect)
			continue;
		draw(bitmap, view, steps, clip);

		// how much of the pixel is clipped to, in quarters
		const struct {
			const char*	name;
			int32		x;
			int32		y;
			int			cover;
		} kPoints[] = {
			{ "edge", 20, 40, 2 },
			{ "corner", 20, 20, inverse ? 3 : 1 },
			{ "inside", 40, 40, inverse ? 0 : 4 },
			{ "outside", 90, 90, inverse ? 4 : 0 },
			{ "rect", 75, 75, inverse || kCases[i % kCaseCount].rect ? 4 : 0 }
		};
		bool ok = true;
		for (int k = 0; k < 5; k++) {
			const int expected = 255 - opacity * kPoints[k].cover / 4;
			const int actual = pixel(bitmap, kPoints[k].x, kPoints[k].y);
			if (abs(actual - expected) > 3) {
				printf("WRONG: %s, %s: %s is %d instead of %d\n", kClips[clip],
					steps, kPoints[k].name, actual, expected);
				ok = false;
			}
		}
		if (!ok)
			failures++;
	}

	printf("%s: %d cases failed\n", failures == 0 ? "PASS" : "FAIL", failures);
	return failures == 0 ? 0 : 1;
}
