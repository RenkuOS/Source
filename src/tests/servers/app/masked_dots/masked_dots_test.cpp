/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	A line of a single pixel has to respect ClipToShape() and ClipToPicture() like
	any other line: nothing outside of them, and half of the color where the
	picture is half transparent. It was always drawn completely.

	Everything is drawn into a bitmap, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>


enum {
	kNoClip,
	kShape,
	kPicture,
	kInversePicture,
	kClipCount
};

enum {
	kLine,
	kLowLine,
	kLineArray,
	kAlphaLine,
	kInPicture,
	kDotCount
};

static const char* const kClips[] = { "no clip", "ClipToShape()",
	"ClipToPicture()", "ClipToInversePicture()" };
static const char* const kDots[] = { "StrokeLine()",
	"StrokeLine() with B_SOLID_LOW", "line array", "StrokeLine() with B_OP_ALPHA",
	"StrokeLine() in a picture" };

static const int32 kSize = 60;
static const rgb_color kBlack = { 0, 0, 0, 255 };


//!	The left half is opaque, the right one half transparent.
static void
draw_mask(BView* view)
{
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	view->SetHighColor(0, 0, 0, 255);
	view->FillRect(BRect(10, 10, 29, 39));
	view->SetHighColor(0, 0, 0, 128);
	view->FillRect(BRect(30, 10, 49, 39));
}


static void
draw_dot(BView* view, int dot, BPoint where)
{
	view->SetHighColor(dot == kLowLine ? make_color(255, 0, 0) : kBlack);
	view->SetLowColor(dot == kLowLine ? kBlack : make_color(255, 0, 0));
	if (dot == kAlphaLine)
		view->SetDrawingMode(B_OP_ALPHA);

	if (dot == kLineArray) {
		view->BeginLineArray(1);
		view->AddLine(where, where, kBlack);
		view->EndLineArray();
	} else
		view->StrokeLine(where, where, dot == kLowLine ? B_SOLID_LOW : B_SOLID_HIGH);
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-masked_dots_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	if (bitmap.InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	BPicture mask;
	view->PushState();
	view->BeginPicture(&mask);
	draw_mask(view);
	view->EndPicture();
	view->PopState();

	BShape shape;
	shape.MoveTo(BPoint(10, 10));
	shape.LineTo(BPoint(30, 10));
	shape.LineTo(BPoint(30, 40));
	shape.LineTo(BPoint(10, 40));
	shape.Close();

	// outside, in the opaque part, in the half transparent part
	static const BPoint kPoints[] = { BPoint(5, 20), BPoint(20, 20),
		BPoint(40, 20) };
	static const int kExpected[kClipCount][3] = {
		{ 0, 0, 0 },
		{ 255, 0, 255 },
		{ 255, 0, 127 },
		{ 0, 255, 128 }
	};

	int failures = 0;
	int count = 0;
	for (int i = 0; i < kClipCount * kDotCount * 3; i++) {
		const int clip = i / 3 / kDotCount;
		const int dot = i / 3 % kDotCount;
		const BPoint where = kPoints[i % 3];

		memset(bitmap.Bits(), 255, bitmap.BitsLength());
		BPicture picture;
		if (dot == kInPicture) {
			view->BeginPicture(&picture);
			view->PushState();
			draw_dot(view, kLine, where);
			view->PopState();
			view->EndPicture();
		}

		view->PushState();
		if (clip == kShape)
			view->ClipToShape(&shape);
		else if (clip == kPicture)
			view->ClipToPicture(&mask);
		else if (clip == kInversePicture)
			view->ClipToInversePicture(&mask);
		if (dot == kInPicture)
			view->DrawPicture(&picture, BPoint(0, 0));
		else
			draw_dot(view, dot, where);
		view->PopState();
		view->Sync();

		int others = 0;
		for (int32 y = 0; y < kSize; y++) {
			const uint8* row = (const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow();
			for (int32 x = 0; x < kSize; x++) {
				if (row[x * 4 + 1] != 255 && BPoint(x, y) != where)
					others++;
			}
		}
		const uint8* pixel = (const uint8*)bitmap.Bits()
			+ (int32)where.y * bitmap.BytesPerRow() + (int32)where.x * 4;
		const int expected = kExpected[clip][i % 3];
		count++;
		if (abs(pixel[0] - expected) > 2 || abs(pixel[1] - expected) > 2
			|| abs(pixel[2] - expected) > 2 || others != 0) {
			printf("WRONG: %s, %s at (%g, %g): %d, %d, %d instead of %d, %d other"
				" pixels\n", kClips[clip], kDots[dot], where.x, where.y, pixel[2],
				pixel[1], pixel[0], expected, others);
			failures++;
		}
	}

	printf("%s: %d of %d dots are wrong\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
