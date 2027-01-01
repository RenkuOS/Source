/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	The fill rule of a view is for what is filled. With B_EVEN_ODD, strokes had
	holes where they overlap themselves, and so had text with LCD smoothing.

	Everything is drawn into bitmaps, nothing shows up on the screen. The setting
	for LCD smoothing is changed for a moment.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <GradientLinear.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>


// private libbe API
void set_subpixel_antialiasing(bool subpixel);
status_t get_subpixel_antialiasing(bool* subpixel);


static const int32 kSize = 120;
static const BPoint kCenter(60, 60);

enum {
	// these are the same with each rule
	kArc,
	kEllipse,
	kRoundRect,
	kPolygon,
	kBezier,
	kShape,
	kTurnedPolygon,
	kTurnedText,
	kLastSame = kTurnedText,
	// these have a hole with B_EVEN_ODD
	kFilledPolygon,
	kFilledShape,
	kFilledAfterStroke,
	kKindCount
};

static const char* const kKinds[] = { "StrokeArc()", "StrokeEllipse()",
	"StrokeRoundRect()", "StrokePolygon()", "StrokeBezier()", "StrokeShape()",
	"StrokePolygon(), turned", "DrawString(), turned", "FillPolygon()",
	"FillShape()", "FillPolygon() after StrokeArc()" };


static void
draw(BView* view, int kind, int32 rule, bool withGradient)
{
	// a star whose middle is covered twice
	BPoint star[5];
	for (int i = 0; i < 5; i++) {
		star[i].Set(kCenter.x + 45 * sinf(i * 2 * 2 * M_PI / 5),
			kCenter.y - 45 * cosf(i * 2 * 2 * M_PI / 5));
	}
	BShape shape;
	shape.MoveTo(star[0]);
	for (int i = 1; i < 5; i++)
		shape.LineTo(star[i]);
	shape.Close();

	BGradientLinear black(BPoint(0, 0), BPoint(kSize, 0));
	black.AddColor((rgb_color){ 0, 0, 0, 255 }, 0);
	black.AddColor((rgb_color){ 0, 0, 0, 255 }, 255);

	view->PushState();
	view->SetHighColor(0, 0, 0);
	view->SetFillRule(rule);
	view->SetPenSize(12);
	view->MovePenTo(0, 0);

	BAffineTransform turned;
	turned.RotateBy(kCenter, 0.3);

// gradient, or no pattern
#define DRAW(Name, arguments) \
	if (withGradient) \
		view->Name(arguments, black); \
	else \
		view->Name(arguments);
#define COMMA ,

	switch (kind) {
		case kFilledAfterStroke:
		case kArc:
			DRAW(StrokeArc, kCenter COMMA 5 COMMA 5 COMMA 0 COMMA 350)
			if (kind == kFilledAfterStroke) {
				view->SetHighColor(255, 255, 255);
				view->FillRect(view->Bounds());
				view->SetHighColor(0, 0, 0);
				DRAW(FillPolygon, star COMMA 5)
			}
			break;
		case kEllipse:
			DRAW(StrokeEllipse, kCenter COMMA 4 COMMA 20)
			break;
		case kRoundRect:
			DRAW(StrokeRoundRect, BRect(50 COMMA 30 COMMA 58 COMMA 90) COMMA 3
				COMMA 3)
			break;
		case kTurnedPolygon:
			view->SetTransform(turned);
			// fall through
		case kPolygon:
			DRAW(StrokePolygon, star COMMA 5 COMMA true)
			break;
		case kBezier:
		{
			BPoint points[4] = { BPoint(50, 90), BPoint(75, 20), BPoint(40, 20),
				BPoint(70, 90) };
			DRAW(StrokeBezier, points)
			break;
		}
		case kShape:
			DRAW(StrokeShape, &shape)
			break;
		case kTurnedText:
			view->SetFontSize(40);
			view->SetTransform(turned);
			view->DrawString("A&8", BPoint(15, 70));
			break;
		case kFilledPolygon:
			DRAW(FillPolygon, star COMMA 5)
			break;
		case kFilledShape:
			DRAW(FillShape, &shape)
			break;
	}
	view->PopState();
	view->Sync();
}


static void
draw(BBitmap& bitmap, BView* view, int kind, int32 rule, bool withGradient,
	bool recorded)
{
	memset(bitmap.Bits(), 255, bitmap.BitsLength());
	if (!recorded) {
		draw(view, kind, rule, withGradient);
		return;
	}

	BPicture picture;
	view->BeginPicture(&picture);
	draw(view, kind, rule, withGradient);
	view->EndPicture();
	view->DrawPicture(&picture, BPoint(0, 0));
	view->Sync();
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-stroke_fill_rule_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap bitmap(bounds, B_RGB32, true);
	bool userSetting;
	if (bitmap.InitCheck() != B_OK
		|| get_subpixel_antialiasing(&userSetting) != B_OK) {
		printf("CANNOT RUN: no bitmap or no settings\n");
		return 2;
	}
	BView* view = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	int failures = 0;
	int count = 0;
	for (int i = 0; i < 8 * kKindCount; i++) {
		const int kind = i / 8;
		const bool withGradient = (i & 1) != 0;
		const bool recorded = (i & 2) != 0;
		const bool smooth = (i & 4) != 0;
		// whether pictures know gradients is another matter
		if (withGradient && recorded)
			continue;

		set_subpixel_antialiasing(smooth);
		// The reply comes after the change, which has no reply of its own.
		bool current;
		get_subpixel_antialiasing(&current);

		draw(bitmap, view, kind, B_NONZERO, withGradient, recorded);
		BBitmap nonZero(&bitmap);
		draw(bitmap, view, kind, B_EVEN_ODD, withGradient, recorded);

		int different = 0;
		int drawn = 0;
		for (int32 k = 0; k < (int32)bitmap.BitsLength(); k += 4) {
			const uint8* a = (const uint8*)nonZero.Bits() + k;
			const uint8* b = (const uint8*)bitmap.Bits() + k;
			if (memcmp(a, b, 3) != 0)
				different++;
			if (a[1] != 255)
				drawn++;
		}
		const int32 center = (int32)kCenter.y * bitmap.BytesPerRow()
			+ (int32)kCenter.x * 4 + 1;
		const bool hole = ((const uint8*)nonZero.Bits())[center] == 0
			&& ((const uint8*)bitmap.Bits())[center] == 255;

		count++;
		if (kind <= kLastSame ? different != 0 || drawn == 0 : !hole) {
			printf("WRONG: %s%s%s%s: %d of %d pixels differ between the rules\n",
				kKinds[kind], withGradient ? ", gradient" : "",
				recorded ? ", picture" : "", smooth ? ", LCD smoothing" : "",
				different, drawn);
			failures++;
		}
	}
	set_subpixel_antialiasing(userSetting);
	get_subpixel_antialiasing(&userSetting);

	printf("%s: %d of %d pictures are wrong\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
