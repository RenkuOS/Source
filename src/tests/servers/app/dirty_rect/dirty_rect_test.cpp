/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Draws into a window outside of BView::Draw(), with and without a
	transform, and checks that everything drawn gets to the screen.

	The app_server draws into a buffer, and then only puts the area on the
	screen that it thinks has changed. The screen is read after drawing, and
	again after inverting the view twice, which shows all of it. Pixels that
	differ were drawn, but were missing on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <float.h>
#include <stdio.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <DirectWindow.h>
#include <GradientLinear.h>
#include <Polygon.h>
#include <Region.h>
#include <Screen.h>
#include <Shape.h>
#include <View.h>
#include <Window.h>


static const int32 kSize = 400;


/*!	Reads what is on the screen in \a frame. The app_server first composes what
	was reported as changed until now.
*/
static bool
read_screen(BBitmap* bitmap, BRect frame)
{
	return BScreen().ReadBitmap(bitmap, false, &frame) == B_OK;
}


enum {
	kRect, kLine, kHorizontalLine, kVerticalLine, kLineArray, kTriangle,
	kPolygon, kOpenPolygon, kEllipse, kFlatEllipse, kArc, kRoundRect, kBezier,
	kShape, kBoxShape, kRegion, kLongArc, kWideArc, kBitmap,
	kBitmapBetweenPixels, kString, kBoldString,
	kUnderlinedString, kBigUnderlinedString, kTurnedString, kStringOffsets,
	kKindCount
};

static const char* const kKinds[] = { "rect", "line", "horizontal line",
	"vertical line", "line array", "triangle", "polygon", "open polygon",
	"ellipse", "flat ellipse", "arc", "round rect", "bezier", "shape",
	"box as a shape", "region", "long arc", "wide arc",
	"bitmap", "bitmap between pixels", "string", "bold string",
	"underlined string", "big underlined string",
	"turned string with lines", "string with offsets" };

enum { kStroke, kFill, kStrokeGradient, kFillGradient, kModeCount };

static const char* const kModes[] = { "stroke", "fill", "stroke gradient",
	"fill gradient" };

static const struct {
	const char*	name;
	cap_mode	cap;
	join_mode	join;
	float		miterLimit;
} kLineModes[] = {
	{ "butt, miter", B_BUTT_CAP, B_MITER_JOIN, B_DEFAULT_MITER_LIMIT },
	{ "butt, miter without a limit", B_BUTT_CAP, B_MITER_JOIN, FLT_MAX },
	{ "square, bevel", B_SQUARE_CAP, B_BEVEL_JOIN, 10 },
	{ "round, round", B_ROUND_CAP, B_ROUND_JOIN, 10 }
};


//!	Returns false if there is no such thing.
static bool
draw(BView* view, int kind, int mode, const BBitmap* bitmap)
{
	const bool fill = mode == kFill || mode == kFillGradient;
	const bool withGradient = mode >= kStrokeGradient;
	BGradientLinear gradient(BPoint(-20, 0), BPoint(20, 0));
	gradient.AddColor((rgb_color){ 200, 0, 0, 255 }, 0);
	gradient.AddColor((rgb_color){ 0, 0, 200, 255 }, 255);

	const BRect rect(-14, -9, 13, 11);
	BPoint points[4] = { BPoint(-14, -9), BPoint(13, -7), BPoint(-14, -5),
		BPoint(4, 11) };

#define DRAW(name, arguments) \
	if (fill && withGradient) \
		view->Fill##name(arguments, gradient); \
	else if (fill) \
		view->Fill##name(arguments); \
	else if (withGradient) \
		view->Stroke##name(arguments, gradient); \
	else \
		view->Stroke##name(arguments);
#define COMMA ,

	switch (kind) {
		case kRect:
			DRAW(Rect, rect)
			return true;
		case kLine:
		case kHorizontalLine:
		case kVerticalLine:
		{
			if (fill)
				return false;
			BPoint end(points[3]);
			if (kind == kHorizontalLine)
				end.Set(-25, points[0].y);
			else if (kind == kVerticalLine)
				end.Set(points[0].x, -25);
			if (withGradient)
				view->StrokeLine(points[0], end, gradient);
			else
				view->StrokeLine(points[0], end);
			return true;
		}
		case kLineArray:
			if (mode != kStroke)
				return false;
			view->BeginLineArray(2);
			view->AddLine(points[0], points[1], view->HighColor());
			view->AddLine(points[1], points[3], view->HighColor());
			view->EndLineArray();
			return true;
		case kTriangle:
			DRAW(Triangle, points[0] COMMA points[1] COMMA points[2])
			return true;
		case kPolygon:
		case kOpenPolygon:
		{
			const bool closed = kind == kPolygon;
			if (fill && !closed)
				return false;
			BPolygon polygon(points, 4);
			if (fill && withGradient)
				view->FillPolygon(&polygon, gradient);
			else if (fill)
				view->FillPolygon(&polygon);
			else if (withGradient)
				view->StrokePolygon(&polygon, closed, gradient);
			else
				view->StrokePolygon(&polygon, closed);
			return true;
		}
		case kEllipse:
			DRAW(Ellipse, rect)
			return true;
		case kFlatEllipse:
			DRAW(Ellipse, BRect(-14 COMMA 0 COMMA 13 COMMA 0))
			return true;
		case kArc:
			DRAW(Arc, rect COMMA 0 COMMA 270)
			return true;
		case kRoundRect:
			DRAW(RoundRect, rect COMMA 5 COMMA 5)
			return true;
		case kBezier:
			DRAW(Bezier, points)
			return true;
		case kShape:
		{
			BShape shape;
			shape.MoveTo(points[0]);
			shape.LineTo(points[1]);
			shape.BezierTo(points[2], points[3], BPoint(12, 11));
			view->MovePenTo(0, 0);
			DRAW(Shape, &shape)
			return true;
		}
		case kBoxShape:
		{
			BShape shape;
			shape.MoveTo(rect.LeftTop());
			shape.LineTo(rect.RightTop());
			shape.LineTo(rect.RightBottom());
			shape.LineTo(rect.LeftBottom());
			shape.Close();
			view->MovePenTo(0, 0);
			DRAW(Shape, &shape)
			return true;
		}
		case kRegion:
		{
			if (!fill)
				return false;
			BRegion region(rect);
			region.Exclude(BRect(0, 0, 3, 20));
			if (withGradient)
				view->FillRegion(&region, gradient);
			else
				view->FillRegion(&region);
			return true;
		}
		case kLongArc:
			DRAW(Arc, BRect(-3000 COMMA -99 COMMA 85.5 COMMA 0) COMMA -60
				COMMA 120)
			return true;
		case kWideArc:
			DRAW(Arc, BRect(-65 COMMA -35 COMMA 51 COMMA 39) COMMA 71
				COMMA 241)
			return true;
	}

	if (mode != kFill)
		return false;

	if (kind == kBitmap) {
		view->DrawBitmap(bitmap, bitmap->Bounds(), rect);
		return true;
	}
	if (kind == kBitmapBetweenPixels) {
		// The rounding moves its right and bottom edges by a pixel.
		view->DrawBitmap(bitmap, bitmap->Bounds(),
			BRect(-14.5, -9.5, 13, 11));
		return true;
	}

	BFont font(be_plain_font);
	font.SetSize(12);
	if (kind == kBoldString)
		font.SetFalseBoldWidth(2);
	else if (kind == kUnderlinedString)
		font.SetFace(B_UNDERSCORE_FACE);
	else if (kind == kBigUnderlinedString) {
		font.SetSize(40);
		font.SetFace(B_UNDERSCORE_FACE);
	} else if (kind == kTurnedString) {
		font.SetRotation(30);
		font.SetFace(B_UNDERSCORE_FACE | B_STRIKEOUT_FACE);
	}
	view->SetFont(&font);
	if (kind == kStringOffsets) {
		const BPoint offsets[3] = { BPoint(-14, 0), BPoint(-2, 4),
			BPoint(9, 9) };
		view->DrawString("Wlf", offsets, 3);
	} else
		view->DrawString("Wanf", BPoint(-14, 3));
	return true;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-dirty_rect_test");
	app.HideCursor();

	BBitmap bitmap(BRect(0, 0, 9, 9), B_RGB32);
	memset(bitmap.Bits(), 0, bitmap.BitsLength());

	BBitmap first(BRect(0, 0, kSize - 1, kSize - 1), B_RGB32);
	BBitmap second(first.Bounds(), B_RGB32);

	BRect frame(first.Bounds().OffsetToCopy(100, 100));
	BWindow* window = new BWindow(frame, "dirty_rect_test",
		B_TITLED_WINDOW, B_NOT_RESIZABLE | B_NOT_MOVABLE);
	// Without compositing, the screen itself is only read while a program has
	// direct access to it.
	BDirectWindow* directWindow = new BDirectWindow(BRect(20, 100, 50, 130),
		"direct", B_TITLED_WINDOW, 0);
	directWindow->Show();
	BView* view = new BView(window->Bounds(), "test", B_FOLLOW_NONE, 0);
	window->AddChild(view);
	window->Show();
	snooze(500000);
		// the windows are drawn by now
	printf("composited: %s\n", is_composited_desktop() ? "yes" : "no");

	// The screen saver or another window may cover it.
	const int32 center = kSize * kSize / 2 + kSize / 2;
	bool seen = false;
	for (int i = 0; i < 20 && !seen; i++) {
		window->Lock();
		view->SetHighColor(0, 200, 0);
		view->FillRect(view->Bounds());
		view->Sync();
		window->Unlock();
		snooze(200000);
		seen = read_screen(&first, frame)
			&& (((uint32*)first.Bits())[center] & 0xffffff) == 0x00c800;
	}
	if (!seen) {
		printf("CANNOT RUN: the window can't be seen\n");
		return 2;
	}

	struct {
		const char*			name;
		BAffineTransform	transform;
	} transforms[6];
	transforms[0].name = "no transform";
	transforms[1].name = "moved by a fraction";
	transforms[1].transform.TranslateBy(0.4, 0.7);
	transforms[2].name = "scaled by 6";
	transforms[2].transform.ScaleBy(6);
	transforms[3].name = "scaled by 0.4";
	transforms[3].transform.ScaleBy(0.4);
	transforms[4].name = "turned";
	transforms[4].transform.RotateBy(0.5);
	transforms[5].name = "turned, sheared, and scaled by 4";
	transforms[5].transform.ScaleBy(4);
	transforms[5].transform.ShearBy(0.3, 0);
	transforms[5].transform.RotateBy(0.5);

	int failures = 0;
	int count = 0;

	for (int t = 0; t < 6; t++) {
		int transformCount = 0;
		int transformFailures = 0;
		int attempts = 0;
		for (int i = 0; i < kKindCount * kModeCount * 12; i++) {
			const int kind = i / (kModeCount * 12);
			const int mode = i / 12 % kModeCount;
			const int lineMode = i / 3 % 4;
			const float penSize = i % 3 + 1;
			if ((mode == kFill || mode == kFillGradient) && i % 12 != 0)
				continue;

			if (window->LockWithTimeout(5000000) != B_OK) {
				printf("CANNOT RUN: the window is locked\n");
				return 2;
			}
			view->SetHighColor(255, 255, 255);
			view->FillRect(view->Bounds());
			view->Sync();
			bool ok = read_screen(&first, frame);

			view->PushState();
			view->SetOrigin(200, 200);
			view->SetHighColor(0, 0, 0);
			view->SetPenSize(penSize);
			view->SetLineMode(kLineModes[lineMode].cap,
				kLineModes[lineMode].join,
				kLineModes[lineMode].miterLimit);
			view->PushState();
			if (t != 0)
				view->SetTransform(transforms[t].transform);
			const bool drawn = draw(view, kind, mode, &bitmap);
			view->PopState();
			view->PopState();
			view->Sync();
			ok = ok && read_screen(&first, frame);

			// changes nothing, but copies everything
			view->InvertRect(view->Bounds());
			view->InvertRect(view->Bounds());
			view->Sync();
			ok = ok && read_screen(&second, frame);
			window->Unlock();
			if (!ok) {
				printf("CANNOT RUN: can't read the screen\n");
				return 2;
			}
			if (!drawn)
				continue;

			int visible = 0;
			int missing = 0;
			const uint32* before = (const uint32*)first.Bits();
			const uint32* after = (const uint32*)second.Bits();
			for (int32 k = 0; k < kSize * kSize; k++) {
				if ((after[k] & 0xffffff) != 0xffffff)
					visible++;
				if (((before[k] ^ after[k]) & 0xffffff) != 0)
					missing++;
			}
			// Rarely, a drawing is only shown after the screen was read.
			if (missing > 0 && ++attempts < 3) {
				i--;
				continue;
			}
			attempts = 0;

			transformCount++;
			if (missing > 0 || visible == 0) {
				transformFailures++;
				printf("%s: %s %s", transforms[t].name, kModes[mode],
					kKinds[kind]);
				if (mode == kStroke || mode == kStrokeGradient) {
					printf(", pen size %g, %s", penSize,
						kLineModes[lineMode].name);
				}
				printf(": %d of %d pixels not on the screen\n", missing,
					visible);
			}
		}
		printf("== %s: %d of %d drawings incomplete\n", transforms[t].name,
			transformFailures, transformCount);
		failures += transformFailures;
		count += transformCount;
	}

	window->Lock();
	window->Quit();
	directWindow->Lock();
	directWindow->Quit();
	printf("%s: %d of %d drawings are incomplete\n",
		failures == 0 ? "PASS" : "FAIL", failures, count);
	return failures == 0 ? 0 : 1;
}
