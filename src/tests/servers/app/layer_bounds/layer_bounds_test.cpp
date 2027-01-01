/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file layer_bounds_test.cpp
	\brief Tests that nothing is cut off in layers.

	app_server determines how large the bitmap of a layer has to be from what is
	drawn into it. If it underestimates that, a part is missing on screen.

	Each check draws directly, and then once more between BeginLayer() and
	EndLayer(). Both must give the same picture. Clip pictures are compared with
	a rect in the same way.

	Everything is drawn into a bitmap, nothing appears on screen. A bad
	app_server clips to the bitmap of the layer, so it only gets pixels wrong.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <GradientLinear.h>
#include <OS.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static const int32 kWidth = 160;
static const int32 kHeight = 120;

// Edges are blended a bit differently in a layer, so only black pixels that are
// white in the other picture count. A few of them are fine. The bugs tested
// here each cost more than 70.
static const int32 kAllowedPixels = 16;
static const int32 kMinPixels = 100;

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static int32 sFinished;
static BBitmap* sBitmap;
static BView* sView;
static BPicture* sPicture;
static int sFailed;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* format, ...)
{
	// The watchdog and the main thread may both get here.
	if (atomic_add(&sFinished, 1) != 0) {
		while (true)
			snooze(1000000);
	}

	printf("%s: ", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN");
	va_list args;
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	fflush(stdout);
	_exit(result);
}


static void
check_server()
{
	if (sServer < 0)
		return;

	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(sFailResult, "%s: app_server is gone", sStep);
	if (info.debugger_nub_thread >= 0)
		finish(sFailResult, "%s: app_server is in the debugger", sStep);
}


static status_t
watchdog(void*)
{
	const bigtime_t deadline = system_time() + kTimeout;
	while (system_time() < deadline) {
		snooze(100000);
		check_server();
	}
	finish(sFailResult, "%s: not done within %d s", sStep,
		(int)(kTimeout / 1000000));
	return B_OK;
}


// #pragma mark - what is drawn


enum {
	kRect, kPartlyOutside, kInvertedRect, kInvertedEllipse, kInvertedArc,
	kInvertedRoundRectGradient, kInvertedEllipseGradient, kInvertedArcGradient,
	kCaps, kMiterJoin, kBezier,
	kShapeAtPen, kShapeWithArcs, kTextAtLocations, kShapeAfterText,
	kShearedText, kRotatedText, kUnderscoredText, kPicture, kRotatedView,
	kEnlargedView, kEnlargedWithOrigin, kTransformInLayer, kOriginInLayer,
	kNestedLayer, kHiddenLayer, kClipPicture, kClipPictureWithTransform,
	kCheckCount
};

static const char* const kNames[kCheckCount] = {
	"rect", "rect partly outside the view", "stroked inverted rect",
	"inverted ellipse", "inverted arc", "inverted round rect with a gradient",
	"inverted ellipse with a gradient", "inverted arc with a gradient",
	"diagonal line with square caps", "miter join", "bezier curve",
	"shape at the pen location", "shape with arcs", "text at locations",
	"shape after text", "sheared text", "rotated text", "underscored text",
	"picture", "rotated view", "enlarged view",
	"enlarged view with an origin", "transform set in the layer",
	"origin set in the layer", "nested layer in a moved view",
	"line after a hidden nested layer",
	"clip picture with origin and scale",
	"clip picture with origin and transform"
};

static const BRect kSquare(10, 10, 39, 39);
static const BRect kInverted(110, 80, 50, 40);


static void
set_font(float size, float shear, float rotation, uint16 face)
{
	BFont font(be_plain_font);
	font.SetSize(size);
	font.SetShear(shear);
	font.SetRotation(rotation);
	font.SetFace(face);
	sView->SetFont(&font, B_FONT_SIZE | B_FONT_SHEAR | B_FONT_ROTATION
		| B_FONT_FACE);
}


static void
set_transform(double scale, double degrees, double x, double y)
{
	BAffineTransform transform;
	transform.ScaleBy(scale);
	transform.RotateBy(degrees * M_PI / 180);
	transform.TranslateBy(x, y);
	sView->SetTransform(transform);
}


static void
fill_square_shape()
{
	BShape shape;
	shape.MoveTo(BPoint(0, 0));
	shape.LineTo(BPoint(30, 0));
	shape.LineTo(BPoint(30, 30));
	shape.LineTo(BPoint(0, 30));
	shape.Close();
	sView->FillShape(&shape);
}


//!	Sets what is already in effect when the layer begins.
static void
prepare(int32 check)
{
	if (check == kRotatedView)
		set_transform(1, 135, 100, 40);
	else if (check == kEnlargedView)
		set_transform(10, 0, 0, 0);
	else if (check == kNestedLayer)
		set_transform(1, 0, 50, 30);
	else if (check == kClipPicture) {
		sView->SetOrigin(5, 3);
		sView->SetScale(2);
	} else if (check == kEnlargedWithOrigin
		|| check == kClipPictureWithTransform) {
		sView->SetOrigin(30, 20);
		set_transform(2, 0, 0, 0);
	}
}


static void
draw_contents(int32 check)
{
	BGradientLinear gradient(BPoint(50, 40), BPoint(110, 80));
	gradient.AddColor(make_color(0, 0, 0), 0);
	gradient.AddColor(make_color(40, 40, 40), 255);

	switch (check) {
		case kRect:
		case kEnlargedWithOrigin:
		case kClipPicture:
		case kClipPictureWithTransform:
			sView->FillRect(kSquare);
			break;
		case kPartlyOutside:
			sView->FillRect(BRect(-30, -20, 50, 40));
			break;
		case kInvertedRect:
			sView->SetPenSize(10);
			sView->StrokeRect(kInverted);
			break;
		case kInvertedEllipse:
			sView->FillEllipse(kInverted);
			break;
		case kInvertedArc:
			sView->FillArc(kInverted, 30, 250);
			break;
		case kInvertedRoundRectGradient:
			sView->FillRoundRect(kInverted, 10, 10, gradient);
			break;
		case kInvertedEllipseGradient:
			sView->FillEllipse(kInverted, gradient);
			break;
		case kInvertedArcGradient:
			sView->FillArc(kInverted, 30, 250, gradient);
			break;
		case kCaps:
			sView->SetPenSize(40);
			sView->SetLineMode(B_SQUARE_CAP, B_BEVEL_JOIN);
			sView->StrokeLine(BPoint(50, 45), BPoint(85, 80));
			break;
		case kMiterJoin:
		{
			const BPoint points[] = { BPoint(120, 44), BPoint(60, 60),
				BPoint(120, 76) };
			sView->SetPenSize(16);
			sView->SetLineMode(B_BUTT_CAP, B_MITER_JOIN, 10);
			sView->StrokePolygon(points, 3, false);
			break;
		}
		case kBezier:
		{
			BPoint points[] = { BPoint(20, 100), BPoint(60, 10),
				BPoint(100, 10), BPoint(140, 100) };
			sView->FillBezier(points);
			break;
		}
		case kShapeAtPen:
			sView->MovePenTo(80, 60);
			fill_square_shape();
			break;
		case kShapeWithArcs:
		{
			BShape shape;
			shape.MoveTo(BPoint(50, 60));
			shape.ArcTo(30, 30, 0, false, true, BPoint(110, 60));
			shape.ArcTo(30, 30, 0, false, true, BPoint(50, 60));
			shape.Close();
			sView->FillShape(&shape);
			break;
		}
		case kTextAtLocations:
		{
			const BPoint locations[] = { BPoint(20, 30), BPoint(60, 50),
				BPoint(100, 70), BPoint(20, 100) };
			set_font(28, 90, 0, B_REGULAR_FACE);
			sView->DrawString("HHHH", 4, locations, 4);
			break;
		}
		case kShapeAfterText:
			set_font(28, 90, 0, B_REGULAR_FACE);
			sView->DrawString("HHH", BPoint(10, 40));
			fill_square_shape();
			break;
		case kShearedText:
			set_font(60, 120, 0, B_REGULAR_FACE);
			sView->DrawString("H", BPoint(40, 90));
			break;
		case kRotatedText:
			set_font(30, 90, 30, B_REGULAR_FACE);
			sView->DrawString("HHHH", BPoint(30, 105));
			break;
		case kUnderscoredText:
			set_font(60, 90, 0, B_UNDERSCORE_FACE);
			sView->DrawString("HHH", BPoint(10, 80));
			break;
		case kPicture:
			sView->DrawPicture(sPicture, BPoint(60, 40));
			break;
		case kRotatedView:
			sView->FillRect(BRect(0, 0, 59, 19));
			break;
		case kEnlargedView:
			sView->FillRect(BRect(3, 3, 5, 5));
			break;
		case kTransformInLayer:
			set_transform(1, 0, 50, 40);
			sView->FillRect(kSquare);
			break;
		case kOriginInLayer:
			sView->SetOrigin(50, 40);
			sView->FillRect(kSquare);
			break;
		case kNestedLayer:
			sView->BeginLayer(255);
			sView->FillRect(kSquare);
			sView->EndLayer();
			break;
		case kHiddenLayer:
			// Nothing of this layer shows, but its pen size stays in effect.
			sView->BeginLayer(255);
			sView->SetPenSize(24);
			sView->StrokeLine(BPoint(40, -80), BPoint(120, -80));
			sView->EndLayer();
			sView->StrokeLine(BPoint(40, 60), BPoint(120, 60));
			break;
	}
}


// #pragma mark -


//!	Draws in a new state of the view, and copies the green values to \a pixels.
static void
draw(int32 check, bool inLayer, uint8* pixels)
{
	memset(sBitmap->Bits(), 255, sBitmap->BitsLength());

	sView->PushState();
	prepare(check);
	if (inLayer && check >= kClipPicture) {
		// The bitmap for a clip picture is measured by the same code, but
		// unlike a layer, the picture is played in a pushed state. The check
		// with a scale also passes without the fix for layers.
		sView->ClipToPicture(sPicture);
		sView->FillRect(BRect(-200, -200, 200, 200));
	} else {
		if (inLayer)
			sView->BeginLayer(255);
		draw_contents(check);
		if (inLayer)
			sView->EndLayer();
	}
	sView->PopState();
	sView->Sync();
	check_server();

	const uint8* bits = (const uint8*)sBitmap->Bits();
	for (int32 y = 0; y < kHeight; y++) {
		for (int32 x = 0; x < kWidth; x++)
			*pixels++ = bits[y * sBitmap->BytesPerRow() + x * 4 + 1];
	}
}


static void
run_check(int32 check)
{
	static uint8 direct[kWidth * kHeight];
	static uint8 layer[kWidth * kHeight];

	sStep = kNames[check];
	draw(check, false, direct);
	draw(check, true, layer);

	int32 drawn = 0;
	int32 missing = 0;
	int32 extra = 0;
	int32 first = -1;
	for (int32 i = 0; i < kWidth * kHeight; i++) {
		if (direct[i] < 64)
			drawn++;
		if (direct[i] < 64 && layer[i] > 192)
			missing++;
		else if (direct[i] > 192 && layer[i] < 64)
			extra++;
		else
			continue;
		if (first < 0)
			first = i;
	}

	if (drawn < kMinPixels)
		finish(kCannotRun, "%s: only %d pixels drawn directly", sStep,
			(int)drawn);

	if (missing + extra > kAllowedPixels) {
		printf("%s: WRONG, %d of %d pixels missing, %d extra, first at "
			"(%d, %d)\n", sStep, (int)missing, (int)drawn, (int)extra,
			(int)(first % kWidth), (int)(first / kWidth));
		sFailed++;
	} else
		printf("%s: ok\n", sStep);
	fflush(stdout);
}


int
main()
{
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-LayerBoundsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	const BRect bounds(0, 0, kWidth - 1, kHeight - 1);
	sBitmap = new BBitmap(bounds, B_RGBA32, true);
	if (sBitmap->InitCheck() != B_OK || !sBitmap->Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sView = new BView(bounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	sBitmap->AddChild(sView);
	sView->SetHighColor(0, 0, 0);

	// This is only gray if the layer is really used.
	memset(sBitmap->Bits(), 255, sBitmap->BitsLength());
	sView->BeginLayer(128);
	sView->FillRect(kSquare);
	sView->EndLayer();
	sView->Sync();
	check_server();
	const int gray = ((uint8*)sBitmap->Bits())[20 * sBitmap->BytesPerRow()
		+ 20 * 4 + 1];
	if (abs(gray - 127) > 4)
		finish(kCannotRun, "layers don't work at all: %d", gray);

	sView->BeginPicture(new BPicture);
	sView->FillRect(kSquare);
	sPicture = sView->EndPicture();
	if (sPicture == NULL)
		finish(kCannotRun, "cannot record a picture");

	sFailResult = kFailed;
	for (int32 i = 0; i < kCheckCount; i++)
		run_check(i);

	finish(sFailed == 0 ? kPassed : kFailed, "%d of %d checks failed", sFailed,
		(int)kCheckCount);
	return kCannotRun;
}
