/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file layer_state_test.cpp
	\brief Tests the drawing modes after a layer, and the clipping in layers and
		pictures.

	app_server draws a layer with modes of its own. A bad one leaves the view in
	these after EndLayer(). libbe doesn't know, and doesn't send the old mode
	again when it is set.

	A bad app_server also doesn't update the clipping when a layer or picture is
	played back and PopState(), SetOrigin() or SetScale() change it.

	Everything is drawn into a bitmap, nothing appears on screen. All drawing is
	within the bitmaps app_server uses for it, clipped or not, so that a bad
	app_server only gets pixels wrong.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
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

static const BRect kBounds(0, 0, 95, 23);
static const int kTolerance = 2;
	// for the rounding when blending

static const rgb_color kGround = { 200, 100, 40, 255 };
static const rgb_color kClear = { 200, 100, 40, 0 };
static const rgb_color kSolid = { 250, 10, 20, 255 };
static const rgb_color kGlass = { 40, 220, 130, 64 };
static const rgb_color kLow = { 10, 30, 250, 255 };
static const rgb_color kBlack = { 0, 0, 0, 255 };
static const rgb_color kWhite = { 255, 255, 255, 255 };

// Layers always start with the first area. Their bitmap then starts at (0, 0).
static const BRect kFirst(0, 0, 15, 23);
static const BRect kSecond(16, 0, 31, 23);
static const BRect kThird(32, 0, 47, 23);

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static int32 sFinished;
static BBitmap* sBitmap;
static BView* sView;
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


//!	Fills the bitmap, and starts a check in a new state of the view.
static void
start_check(const char* name, rgb_color ground)
{
	sStep = name;
	const uint8 pixel[4] = { ground.blue, ground.green, ground.red,
		ground.alpha };
	uint8* bits = (uint8*)sBitmap->Bits();
	for (int32 i = 0; i < sBitmap->BitsLength(); i++)
		bits[i] = pixel[i % 4];

	sView->PushState();
}


/*!	Compares the colors in the bitmap with those in \a areas, and with \a ground
	elsewhere. Returns if they match.
*/
static bool
finish_check(rgb_color ground, const BRect* areas,
	const rgb_color* colors, int32 count)
{
	sView->PopState();
	sView->Sync();
	check_server();

	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		const uint8* pixel = (const uint8*)sBitmap->Bits()
			+ y * sBitmap->BytesPerRow();
		for (int32 x = 0; x <= (int32)kBounds.right; x++, pixel += 4) {
			rgb_color color = ground;
			for (int32 i = 0; i < count; i++) {
				if (areas[i].Contains(BPoint(x, y)))
					color = colors[i];
			}
			if (abs(pixel[2] - color.red) <= kTolerance
				&& abs(pixel[1] - color.green) <= kTolerance
				&& abs(pixel[0] - color.blue) <= kTolerance)
				continue;

			printf("%s: WRONG, (%d, %d) is %d,%d,%d instead of %d,%d,%d\n",
				sStep, (int)x, (int)y, pixel[2], pixel[1], pixel[0],
				color.red, color.green, color.blue);
			fflush(stdout);
			sFailed++;
			return false;
		}
	}

	printf("%s: ok\n", sStep);
	fflush(stdout);
	return true;
}


static void
end_picture()
{
	if (sView->EndPicture() == NULL) {
		check_server();
		finish(kCannotRun, "%s: cannot record the picture", sStep);
	}
}


// #pragma mark - drawing modes


static rgb_color
mix(rgb_color below, rgb_color color, int alpha)
{
	below.red += (color.red - below.red) * alpha / 255;
	below.green += (color.green - below.green) * alpha / 255;
	below.blue += (color.blue - below.blue) * alpha / 255;
	return below;
}


/*!	Runs the \a script, and compares the three areas with the colors given. Each
	character is a step:
		( [		begin a layer with an opacity of 128 or 255
		)		end a layer
		{ }		begin a picture; end and draw it
		< >		PushState(), PopState()
		1 2 3	fill the first area with kSolid, the second with kSolid or the
				third with kGlass
		g		fill the second area with kGlass
		l		fill the third area with kLow, the high color is kGlass
		c v + - b i a
				set B_OP_COPY, OVER, ADD, SUBTRACT, BLEND, INVERT, ALPHA
		o k p	set the blending mode to pixel alpha and overlay, constant alpha
				and overlay, or pixel alpha and composite
*/
static bool
check_modes(const char* name, const char* script, rgb_color ground,
	rgb_color first, rgb_color second, rgb_color third)
{
	static const char kModes[] = "cv+-bia";
	static const drawing_mode kDrawingModes[] = { B_OP_COPY, B_OP_OVER,
		B_OP_ADD, B_OP_SUBTRACT, B_OP_BLEND, B_OP_INVERT, B_OP_ALPHA };

	start_check(name, ground);

	BPicture picture;
	for (; *script != '\0'; script++) {
		const char step = *script;
		const char* mode = strchr(kModes, step);
		if (mode != NULL)
			sView->SetDrawingMode(kDrawingModes[mode - kModes]);
		else if (step == '(' || step == '[')
			sView->BeginLayer(step == '(' ? 128 : 255);
		else if (step == ')')
			sView->EndLayer();
		else if (step == '{')
			sView->BeginPicture(&picture);
		else if (step == '}') {
			end_picture();
			sView->DrawPicture(&picture, B_ORIGIN);
		} else if (step == '<')
			sView->PushState();
		else if (step == '>')
			sView->PopState();
		else if (step == 'o' || step == 'k') {
			sView->SetBlendingMode(step == 'o' ? B_PIXEL_ALPHA
				: B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
		} else if (step == 'p')
			sView->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
		else {
			sView->SetHighColor(step == '1' || step == '2' ? kSolid : kGlass);
			sView->FillRect(step == '1' ? kFirst : step == '2' || step == 'g'
				? kSecond : kThird, step == 'l' ? B_SOLID_LOW : B_SOLID_HIGH);
		}
	}

	const BRect areas[] = { kFirst, kSecond, kThird };
	const rgb_color colors[] = { first, second, third };
	return finish_check(ground, areas, colors, 3);
}


static void
check_all_modes()
{
	const rgb_color ground = kGround;
	const rgb_color half = mix(ground, kSolid, 128);
	const rgb_color added = { 240, 255, 170, 255 };
	const rgb_color subtracted = { 160, 0, 0, 255 };
	const rgb_color blended = { 120, 160, 85, 255 };
	const rgb_color inverted = { 55, 155, 215, 255 };
	// On a clear ground, only overlay mixes with the color there.
	const rgb_color overlaid = mix(kClear, kGlass, 64);
	// kGlass drawn in a layer on kSolid, blended with it or replacing it
	const rgb_color blendedInLayer = mix(kSolid, kGlass, 64);
	const rgb_color replacedInLayer = mix(ground, kGlass, 64);

	check_modes("copy", "c(1)3", ground, half, ground, kGlass);
	check_modes("copy, opaque layer", "c[1)3", ground, kSolid, ground, kGlass);
	check_modes("copy, empty layer", "c()<>3", ground, ground, ground, kGlass);
	check_modes("over", "v(1)3", ground, half, ground, kGlass);
	check_modes("add", "+(1)3", ground, half, ground, added);
	check_modes("subtract", "-(1)3", ground, half, ground, subtracted);
	check_modes("blend", "b(1)3", ground, half, ground, blended);
	check_modes("invert", "i(1)3", ground, half, ground, inverted);
	check_modes("pixel alpha overlay", "ao(1)3", kClear, kSolid, kClear,
		overlaid);
	check_modes("pixel alpha overlay, opaque layer", "ao[1)3", kClear, kSolid,
		kClear, overlaid);
	check_modes("constant alpha overlay", "ak(1)l", kClear, kSolid, kClear,
		mix(kClear, kLow, 64));

	// A mode set in a transparent layer has no effect there, but after it.
	check_modes("mode set in a layer", "c(12+g)3", ground, half,
		mix(ground, blendedInLayer, 128), added);
	check_modes("blending mode set in a layer", "cp(1ao)3", kClear, kSolid,
		kClear, overlaid);
	check_modes("mode set in an opaque layer", "a[12cg)3", ground, kSolid,
		replacedInLayer, kGlass);

	check_modes("nested layer", "c([1))3", ground, half, ground, kGlass);
	check_modes("mode set before a nested layer", "a[12c[1)g)3", ground,
		kSolid, replacedInLayer, kGlass);
	check_modes("mode set in a nested layer", "a[12(1c)g)3", ground, kSolid,
		replacedInLayer, kGlass);
	check_modes("mode set in a layer nested in a transparent one",
		"a(12[1c)g)3", ground, half, mix(ground, blendedInLayer, 128), kGlass);

	// app_server ignores layers in a picture, but draws their contents.
	check_modes("layer in a picture", "{c(1)3}", ground, kSolid, ground,
		kGlass);
}


// #pragma mark - clipping


enum clip_change {
	kPopState,
	kSetOrigin,
	kSetScale
};


static void
draw_clipped()
{
	sView->ClipToRect(BRect(4, 4, 11, 11));
	sView->FillRect(BRect(2, 2, 20, 13));
}


/*!	Draws with a clipping that changes. If \a nested is given, it is drawn for
	draw_clipped(): the end of a picture also restores the clipping.
*/
static void
draw_change(clip_change change, BPicture* nested)
{
	sView->FillRect(BRect(0, 0, 1, 1));

	if (nested != NULL)
		sView->DrawPicture(nested, B_ORIGIN);
	else {
		sView->PushState();
		switch (change) {
			case kPopState:
				draw_clipped();
				break;
			case kSetOrigin:
				sView->ClipToRect(BRect(36, 4, 43, 11));
				sView->SetOrigin(4, 0);
				sView->FillRect(BRect(30, 2, 50, 13));
				break;
			case kSetScale:
				sView->ClipToRect(BRect(30, 4, 33, 7));
				sView->SetScale(2);
				sView->FillRect(BRect(28, 2, 38, 9));
				break;
		}
		sView->PopState();
	}

	if (change == kPopState)
		sView->FillRect(BRect(24, 2, 31, 13));
}


//!	Checks the \a change in all the ways to draw it.
static void
check_clipping(clip_change change)
{
	static const char* const kChanges[] = {
		"PopState()", "SetOrigin()", "SetScale()"
	};
	static const char* const kWays[] = {
		"directly", "in a picture", "in a layer", "in a nested layer",
		"in a clip picture", "in a picture in a picture"
	};

	BRect areas[] = { BRect(0, 0, 1, 1), BRect(4, 4, 11, 11),
		BRect(24, 2, 31, 13) };
	const rgb_color colors[] = { kBlack, kBlack, kBlack };
	if (change == kSetOrigin)
		areas[1].Set(40, 4, 47, 11);
	else if (change == kSetScale)
		areas[1].Set(60, 8, 67, 15);
	const int32 areaCount = change == kPopState ? 3 : 2;
	const int32 wayCount = change == kPopState ? 6 : 5;

	for (int32 way = 0; way < wayCount; way++) {
		char name[64];
		snprintf(name, sizeof(name), "%s %s", kChanges[change], kWays[way]);
		start_check(name, kWhite);
		sView->SetHighColor(kBlack);

		BPicture picture;
		BPicture nested;
		if (way == 0)
			draw_change(change, NULL);
		else if (way == 2 || way == 3) {
			for (int32 i = 1; i < way; i++)
				sView->BeginLayer(255);
			draw_change(change, NULL);
			for (int32 i = 1; i < way; i++)
				sView->EndLayer();
		} else {
			if (way == 5) {
				sView->BeginPicture(&nested);
				draw_clipped();
				end_picture();
			}
			sView->BeginPicture(&picture);
			draw_change(change, way == 5 ? &nested : NULL);
			end_picture();

			if (way == 4) {
				sView->ClipToPicture(&picture);
				sView->FillRect(kBounds);
			} else
				sView->DrawPicture(&picture, B_ORIGIN);
		}

		// Without a layer or picture, this works in any case.
		if (!finish_check(kWhite, areas, colors, areaCount) && way == 0)
			finish(kCannotRun, "%s doesn't work", sStep);
		sStep = kChanges[change];
	}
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
	BApplication app("application/x-vnd.Renku-LayerStateTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	sBitmap = new BBitmap(kBounds, B_RGBA32, true);
	if (sBitmap->InitCheck() != B_OK || !sBitmap->Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sView = new BView(kBounds, "view", B_FOLLOW_NONE, B_WILL_DRAW);
	sBitmap->AddChild(sView);
	sView->SetLowColor(kLow);
	sView->Sync();

	// The first area is only right if the layer is really used.
	if (!check_modes("layers", "c(1)", kGround, mix(kGround, kSolid, 128),
			kGround, kGround))
		finish(kCannotRun, "layers don't work at all");

	sFailResult = kFailed;
	check_all_modes();
	check_clipping(kPopState);
	check_clipping(kSetOrigin);
	check_clipping(kSetScale);

	finish(sFailed == 0 ? kPassed : kFailed, "%d checks failed", sFailed);
	return kCannotRun;
}
