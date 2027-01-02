/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	A line array has to look the same when it is drawn by a picture, where its
	lines used the last pattern instead of being solid. What is drawn after it has
	to use that pattern again.

	Everything is drawn into bitmaps, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <View.h>


static const int32 kSize = 150;
static const pattern kStripes = { { 0xcc, 0x66, 0x33, 0x99, 0xcc, 0x66, 0x33,
	0x99 } };

enum {
	kSolidHigh,
	kSolidLow,
	kStriped,
	kPaintCount
};

static const char* const kPaints[] = { "B_SOLID_HIGH", "B_SOLID_LOW", "stripes" };

struct Case {
	int				paint;
	float			scale;
	drawing_mode	mode;
	uint8			alpha;
};


static void
draw(BView* view, const Case& what)
{
	view->PushState();
	view->SetScale(what.scale);
	view->SetDrawingMode(what.mode);
	view->SetHighColor(200, 30, 0, what.alpha);
	view->SetLowColor(0, 130, 60, what.alpha);

	const pattern paint = what.paint == kSolidLow
		? B_SOLID_LOW : what.paint == kStriped ? kStripes : B_SOLID_HIGH;
	view->FillRect(BRect(5, 5, 20, 20), paint);
	view->BeginLineArray(2);
	view->AddLine(BPoint(2, 10), BPoint(40, 10), (rgb_color){ 0, 0, 255, 255 });
	view->AddLine(BPoint(2, 2), BPoint(40, 30), (rgb_color){ 90, 0, 90, 255 });
	view->EndLineArray();
	// the pattern and the color from before
	view->FillRect(BRect(25, 22, 45, 30), paint);
	view->PopState();
	view->Sync();
}


static BBitmap* sBitmap;
static BView* sView;
static int sFailures = 0;
static int sCount = 0;


//!	Draws \a what directly and with a picture, and compares the pixels.
static void
compare(const char* name, const Case& what)
{
	memset(sBitmap->Bits(), 255, sBitmap->BitsLength());
	draw(sView, what);
	BBitmap direct(sBitmap);

	memset(sBitmap->Bits(), 255, sBitmap->BitsLength());
	BPicture picture;
	sView->BeginPicture(&picture);
	draw(sView, what);
	sView->EndPicture();
	sView->DrawPicture(&picture, BPoint(0, 0));
	sView->Sync();

	int different = 0;
	int drawn = 0;
	int most = 0;
	for (int32 i = 0; i < (int32)sBitmap->BitsLength(); i += 4) {
		const uint8* a = (const uint8*)direct.Bits() + i;
		const uint8* b = (const uint8*)sBitmap->Bits() + i;
		int pixel = 0;
		for (int k = 0; k < 3; k++)
			pixel = max_c(pixel, abs(a[k] - b[k]));
		if (pixel != 0)
			different++;
		most = max_c(most, pixel);
		if (a[0] != 255 || a[1] != 255 || a[2] != 255)
			drawn++;
	}

	sCount++;
	if (different != 0 || drawn == 0) {
		printf("WRONG: %s, scale %g: %d pixels differ, by up to %d (%d are"
			" drawn)\n", name, what.scale, different, most, drawn);
		sFailures++;
	}
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-picture_line_array_test");

	const BRect bounds(0, 0, kSize - 1, kSize - 1);
	sBitmap = new BBitmap(bounds, B_RGB32, true);
	if (sBitmap->InitCheck() != B_OK) {
		printf("CANNOT RUN: no bitmap\n");
		return 2;
	}
	sView = new BView(bounds, "test", B_FOLLOW_NONE, 0);
	sBitmap->AddChild(sView);
	sBitmap->Lock();

	static const struct {
		const char*		name;
		drawing_mode	mode;
		uint8			alpha;
	} kModes[] = {
		{ "B_OP_COPY", B_OP_COPY, 255 },
		{ "B_OP_OVER", B_OP_OVER, 255 },
		{ "B_OP_ALPHA", B_OP_ALPHA, 255 },
		{ "B_OP_ALPHA, half transparent", B_OP_ALPHA, 128 },
		{ "B_OP_BLEND", B_OP_BLEND, 255 }
	};
	static const float kScales[] = { 0.5, 1, 1.5, 2, 3 };

	for (size_t mode = 0; mode < sizeof(kModes) / sizeof(kModes[0]); mode++) {
		for (int paint = 0; paint < kPaintCount; paint++) {
			for (size_t i = 0; i < sizeof(kScales) / sizeof(kScales[0]); i++) {
				Case what;
				what.paint = paint;
				what.scale = kScales[i];
				what.mode = kModes[mode].mode;
				what.alpha = kModes[mode].alpha;
				char name[100];
				sprintf(name, "line array after %s, %s", kPaints[paint],
					kModes[mode].name);
				compare(name, what);
			}
		}
	}

	printf("%s: %d of %d pictures are wrong\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures, sCount);
	return sFailures == 0 ? 0 : 1;
}
