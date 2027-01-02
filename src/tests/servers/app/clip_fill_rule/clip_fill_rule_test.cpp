/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	\file clip_fill_rule_test.cpp
	\brief Tests that ClipToShape() follows SetFillRule(), as FillShape() does.

	The shape is a square in another one, both in the same direction: the inner
	one is a hole with B_EVEN_ODD, but not with B_NONZERO. Without the fix, the
	hole is always filled. Nothing appears on screen.
	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Picture.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed = 0, kFailed = 1, kCannotRun = 2 };
enum { kDirect, kInPicture, kInLayer };

static team_id sServer;
static volatile int sFailResult = kCannotRun;
static bool sFailed = false;
static BBitmap* sBitmap;
static BView* sView;


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
finish(int result, const char* reason)
{
	static const char* const kNames[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", kNames[result], reason);
	fflush(stdout);
	_exit(result);
}


//!	Gives up after 30 s, or when app_server has crashed.
static status_t
watch_server(void*)
{
	for (int32 i = 0; i < 300; i++) {
		team_info info;
		if (get_team_info(sServer, &info) != B_OK
			|| info.debugger_nub_thread >= 0)
			finish(sFailResult, "app_server crashed");
		snooze(100000);
	}
	finish(sFailResult, "not done in time");
	return B_OK;
}


static void
add_rect(BShape& shape, BRect rect)
{
	shape.MoveTo(rect.LeftTop());
	shape.LineTo(rect.RightTop());
	shape.LineTo(rect.RightBottom());
	shape.LineTo(rect.LeftBottom());
	shape.Close();
}


/*!	Clips to the shape once with each rule and fills the view in black, or only
	fills the shape. The other rule is set before and after that: it must not
	have an effect, and libbe only sends (and records) a rule that is new.
*/
static void
draw(BShape& shape, int32 how, const int32* rules, int32 count, bool inverse,
	bool clip)
{
	// What an inverse clip leaves out is filled in white on black instead.
	const uint8 color = inverse && !clip ? 255 : 0;
	memset(sBitmap->Bits(), color ^ 255, sBitmap->BitsLength());

	BPicture picture;
	sView->PushState();
	sView->SetHighColor(color, color, color);
	sView->MovePenTo(B_ORIGIN);
	sView->SetFillRule(rules[0] == B_NONZERO ? B_EVEN_ODD : B_NONZERO);
	if (how == kInPicture)
		sView->BeginPicture(&picture);
	else if (how == kInLayer)
		sView->BeginLayer(255);

	for (int32 i = 0; i < count; i++) {
		sView->SetFillRule(rules[i]);
		if (!clip)
			sView->FillShape(&shape);
		else
			inverse ? sView->ClipToInverseShape(&shape)
				: sView->ClipToShape(&shape);
		sView->SetFillRule(rules[i] == B_NONZERO ? B_EVEN_ODD : B_NONZERO);
	}
	if (clip)
		sView->FillRect(sView->Bounds());

	if (how == kInPicture) {
		sView->EndPicture();
		sView->DrawPicture(&picture, B_ORIGIN);
	} else if (how == kInLayer)
		sView->EndLayer();
	sView->PopState();
	sView->Sync();
}


//!	Checks a pixel in each 10x10 square: these are not at an edge of the shape.
static bool
is_drawn(int32 rule, bool inverse)
{
	for (int32 y = 5; y < 100; y += 10) {
		for (int32 x = 5; x < 100; x += 10) {
			const bool inHole = x > 30 && x < 70 && y > 30 && y < 70;
			const bool inShape = x > 10 && x < 90 && y > 10 && y < 90
				&& (rule == B_NONZERO || !inHole);
			const uint8 green = ((const uint8*)sBitmap->Bits())[
				y * sBitmap->BytesPerRow() + x * 4 + 1];
			if ((green < 128) != (inShape != inverse)) {
				printf("  (%d, %d) is %d\n", (int)x, (int)y, green);
				return false;
			}
		}
	}
	return true;
}


static void
check(BShape& shape, int32 how, const int32* rules, int32 count, bool inverse,
	const char* name)
{
	// Two clips leave what is in both of them.
	const int32 rule = count == 1 ? rules[0] : inverse ? B_NONZERO : B_EVEN_ODD;
	draw(shape, how, &rule, 1, inverse, false);
	if (!is_drawn(rule, inverse))
		finish(kCannotRun, "FillShape() does not follow the rule");

	draw(shape, how, rules, count, inverse, true);
	const bool passed = is_drawn(rule, inverse);
	sFailed |= !passed;
	printf("%s %s%s: %s\n", name, inverse ? "inverse " : "",
		rules[0] == B_NONZERO ? "nonzero" : "even-odd", passed ? "ok" : "WRONG");
}


int
main()
{
	status_t status;
	BApplication app("application/x-vnd.Renku-ClipFillRuleTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect to app_server");
	sServer = BPrivate::AppServerLink().TargetTeam();
	if (resume_thread(spawn_thread(watch_server, "watchdog", B_NORMAL_PRIORITY,
			NULL)) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	BBitmap bitmap(BRect(0, 0, 99, 99), B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sBitmap = &bitmap;
	sView = new BView(bitmap.Bounds(), "view", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(sView);
	sFailResult = kFailed;
	static const int32 kRules[] = { B_NONZERO, B_EVEN_ODD, B_NONZERO };
	static const char* const kNames[]
		= { "direct", "picture", "layer", "both in one state, first" };
	for (int32 i = 0; i < 16; i++) {
		// The invisible difference keeps cached masks out of the next round.
		BShape shape;
		add_rect(shape, BRect(10, 10, 90 + i * 0.01, 90));
		add_rect(shape, BRect(30, 30, 70, 70));
		const int32* rules = &kRules[i % 2];
		const bool inverse = i / 2 % 2 != 0;
		const int32 how = i / 4;
		if (how <= kInLayer) {
			check(shape, how, rules, 1, inverse, kNames[how]);
			check(shape, how, rules + 1, 1, inverse, "  then");
		} else
			check(shape, kDirect, rules, 2, inverse, kNames[how]);
	}
	finish(sFailed ? kFailed : kPassed, "all done");
	return kCannotRun;
}
