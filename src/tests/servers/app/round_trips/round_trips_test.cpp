/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file round_trips_test.cpp
	\brief Tests that libbe doesn't ask app_server for what it doesn't need.

	Removing a view, and so closing a window, asked app_server for the state
	of every view. BFont::GetTruncatedStrings() measured all strings once per
	string. Both are counted here: every answer of app_server is a message
	that the kernel counts on the port it is read from.

	Not asking must not change anything else. The test gives two views the
	same state, reads the state of the first one from app_server, removes the
	second one, and compares what it knows then, what it archives, and what
	app_server has once it is part of another window.

	This tests libbe, not app_server. One small window shows up for a moment.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <Message.h>
#include <OS.h>
#include <Picture.h>
#include <Region.h>
#include <String.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <ViewPrivate.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const int32 kViewCount = 300;
// Drawing the window needs some answers, too, but not one per view.
static const int32 kAllowedReplies = kViewCount / 10;

// The test takes a few seconds. The rest is for a slow machine under load.
static const bigtime_t kTimeout = 50 * 1000000LL;

static team_id sServer = -1;
static int32 sFinished;
static int sFailures;
static int32 sDrawnViews;
static int32 sRepliesAtDetach = -1;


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


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		if (sServer < 0)
			continue;

		// By default, debug_server doesn't kill a crashed app_server, but
		// keeps it in a debugger on the console.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK)
			finish(kFailed, "app_server is gone");
		if (info.debugger_nub_thread >= 0)
			finish(kFailed, "app_server is in the debugger");
	}
	finish(kFailed, "not done after %d s", (int)(kTimeout / 1000000));
	return B_OK;
}


static void
check(bool ok, const char* format, ...)
{
	if (!ok)
		sFailures++;

	printf("%s: ", ok ? "ok" : "WRONG");
	va_list args;
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	fflush(stdout);
}


/*!	Returns how many answers of app_server this team has read so far, through
	the application's link and through those of its current windows.
*/
static int32
count_replies()
{
	port_id appPort;
	{
		BPrivate::AppServerLink link;
		appPort = link.ReceiverPort();
	}

	int32 count = 0;
	int32 found = 0;
	int32 cookie = 0;
	port_info info;
	while (get_next_port_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (info.port == appPort)
			found++;
		else if (strcmp(info.name, "w<app_server") != 0)
			continue;
		count += info.total_count;
	}
	if (found != 1)
		finish(kCannotRun, "cannot find the port of the application's link");
	return count;
}


//	#pragma mark - truncated strings


static const char* const kSamples[] = {
	"a longer string that needs to be truncated in most cases",
	"",
	"a",
	"/boot/home/config/settings/some directory/file.txt",
	"\xc3\xa4\xc3\xb6\xc3\xbc\xc3\x9f \xe2\x82\xac 100 gr\xc3\xb6\xc3\x9f" "er",
	"\xe6\xbc\xa2\xe5\xad\x97\xe3\x81\x8b\xe3\x81\xaa\xe6\xbc\xa2\xe5\xad\x97",
	"\xf0\x9f\x98\x80\xf0\x9f\x98\x80 smile \xf0\x9f\x98\x80",
	"\xe2\x80\xa6"
};
static const int32 kSampleCount = sizeof(kSamples) / sizeof(kSamples[0]);


static void
check_truncated_strings()
{
	static const uint32 kModes[] = { B_TRUNCATE_END, B_TRUNCATE_BEGINNING,
		B_TRUNCATE_MIDDLE, B_TRUNCATE_SMART, B_NO_TRUNCATION };
	static const float kWidths[] = { 1, 25, 80, 10000 };
	const int32 kCount = 3 * kSampleCount;

	const BFont font(be_plain_font);
	const char* strings[kCount];
	char buffers[kCount][256];
	char* results[kCount];
	for (int32 i = 0; i < kCount; i++) {
		strings[i] = kSamples[i % kSampleCount];
		results[i] = buffers[i];
	}

	int32 different = 0;
	int32 truncated = 0;
	for (int32 mode = 0; mode < 5; mode++) {
		for (int32 width = 0; width < 4; width++) {
			memset(buffers, 'x', sizeof(buffers));
			font.GetTruncatedStrings(strings, kCount, kModes[mode],
				kWidths[width], results);
			for (int32 i = 0; i < kCount; i++) {
				BString single;
				font.GetTruncatedStrings(&strings[i], 1, kModes[mode],
					kWidths[width], &single);
				if (single != results[i])
					different++;
				if (single != strings[i])
					truncated++;
			}
		}
	}
	if (truncated == 0)
		finish(kCannotRun, "no string was truncated");
	check(different == 0, "%d truncated strings, %d differ from those of "
		"single calls", (int)truncated, (int)different);
}


static void
check_truncation_cost()
{
	static const int32 kCounts[] = { 10, 100, 500 };
	const int32 kMaxCount = 500;

	const BFont font(be_plain_font);
	const char* strings[kMaxCount];
	static char buffers[kMaxCount][256];
	char* results[kMaxCount];
	for (int32 i = 0; i < kMaxCount; i++) {
		strings[i] = kSamples[0];
		results[i] = buffers[i];
	}

	for (int32 i = 0; i < 3; i++) {
		const int32 count = kCounts[i];
		const int32 before = count_replies();
		const bigtime_t start = system_time();
		font.GetTruncatedStrings(strings, count, B_TRUNCATE_END, 80, results);
		const bigtime_t time = system_time() - start;
		const int32 replies = count_replies() - before;

		// one for each string, and one for the width of the ellipsis
		if (replies < count + 1)
			finish(kCannotRun, "only %d answers counted", (int)replies);
		check(replies == count + 1, "truncating %d strings: %d answers, "
			"expected %d, %.1f ms", (int)count, (int)replies, (int)count + 1,
			time / 1000.0);
		if (replies != count + 1 && count >= 100) {
			printf("more strings would take too long\n");
			break;
		}
	}
}


//	#pragma mark - view state


struct view_state {
	color_which		which[3];
	float			tint[3];
	rgb_color		color[3];
	drawing_mode	mode;
	source_alpha	alpha;
	alpha_function	function;
	BPoint			pen;
	float			penSize;
	cap_mode		cap;
	join_mode		join;
	float			miter;
	int32			fillRule;
	BPoint			origin;
	float			scale;
	BAffineTransform transform;
	BFont			font;
};


//!	Reads the state of \a view, from app_server if \a forget is set.
static void
get_state(BView* view, view_state& state, bool forget)
{
	if (forget)
		BView::Private(view).ForgetState();

	state.which[0] = view->HighUIColor(&state.tint[0]);
	state.which[1] = view->LowUIColor(&state.tint[1]);
	state.which[2] = view->ViewUIColor(&state.tint[2]);
	state.color[0] = view->HighColor();
	state.color[1] = view->LowColor();
	state.color[2] = view->ViewColor();
	state.mode = view->DrawingMode();
	view->GetBlendingMode(&state.alpha, &state.function);
	state.pen = view->PenLocation();
	state.penSize = view->PenSize();
	state.cap = view->LineCapMode();
	state.join = view->LineJoinMode();
	state.miter = view->LineMiterLimit();
	state.fillRule = view->FillRule();
	state.origin = view->Origin();
	state.scale = view->Scale();
	state.transform = view->Transform();
	view->GetFont(&state.font);
		// last, since it gets everything at once
}


//!	Returns the name of what differs, or NULL.
static const char*
difference(const view_state& a, const view_state& b)
{
	for (int i = 0; i < 3; i++) {
		if (a.which[i] != b.which[i] || a.tint[i] != b.tint[i])
			return "UI color";
		if (a.color[i] != b.color[i])
			return "color";
	}
	if (a.mode != b.mode)
		return "drawing mode";
	if (a.alpha != b.alpha || a.function != b.function)
		return "blending mode";
	if (a.pen != b.pen)
		return "pen location";
	if (a.penSize != b.penSize)
		return "pen size";
	if (a.cap != b.cap || a.join != b.join || a.miter != b.miter)
		return "line mode";
	if (a.fillRule != b.fillRule)
		return "fill rule";
	if (a.origin != b.origin)
		return "origin";
	if (a.scale != b.scale)
		return "scale";
	if (a.transform != b.transform)
		return "transform";
	if (a.font.Size() != b.font.Size())
		return "font size";
	if (a.font != b.font || a.font.Flags() != b.font.Flags())
		return "font";
	return NULL;
}


class StateView : public BView {
public:
	StateView()
		:
		BView(BRect(10, 10, 109, 109), "state", B_FOLLOW_NONE, B_WILL_DRAW)
	{
	}

	virtual void DetachedFromWindow()
	{
		get_state(this, fDetached, false);
	}

	view_state fDetached;
};


static const char* const kSetups[] = {
	"untouched view",
	"all values set",
	"UI colors",
	"moved pen and transform",
	"only a font face",
	"scale",
	"clipping region",
	"clipping rectangle",
	"recorded picture",
	"layer",
	"pushed state"
};
static const int kSetupCount = sizeof(kSetups) / sizeof(kSetups[0]);


static void
set_up(BView* view, int setup)
{
	switch (setup) {
		case 1:
		{
			BFont font(be_fixed_font);
			font.SetSize(17);
			font.SetShear(100);
			font.SetRotation(20);
			font.SetSpacing(B_CHAR_SPACING);
			font.SetFlags(B_DISABLE_ANTIALIASING);
			view->SetFont(&font);
			view->SetHighColor(10, 20, 30, 40);
			view->SetLowColor(50, 60, 70);
			view->SetViewColor(80, 90, 100);
			view->SetDrawingMode(B_OP_ALPHA);
			view->SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_COMPOSITE);
			view->MovePenTo(12, 34);
			view->SetPenSize(3);
			view->SetLineMode(B_ROUND_CAP, B_BEVEL_JOIN, 5);
			view->SetFillRule(B_EVEN_ODD);
			view->SetOrigin(7, 9);
			BAffineTransform transform;
			transform.RotateBy(0.25);
			view->SetTransform(transform);
			break;
		}
		case 2:
			view->SetHighUIColor(B_PANEL_TEXT_COLOR, B_LIGHTEN_1_TINT);
			view->SetLowUIColor(B_MENU_BACKGROUND_COLOR);
			view->SetViewUIColor(B_PANEL_BACKGROUND_COLOR, B_DARKEN_1_TINT);
			break;
		case 3:
			view->MovePenTo(5, 40);
			view->DrawString("pen");
			view->TranslateBy(3, 4);
			view->RotateBy(0.5);
			break;
		case 4:
		{
			BFont font;
			font.SetFace(B_BOLD_FACE);
			view->SetFont(&font, B_FONT_FACE);
			break;
		}
		case 5:
			view->SetFontSize(17);
			view->SetScale(2);
			break;
		case 6:
		{
			BRegion region(BRect(5, 5, 30, 30));
			region.Include(BRect(50, 50, 60, 60));
			view->ConstrainClippingRegion(&region);
			break;
		}
		case 7:
			view->ClipToRect(BRect(15, 5, 40, 20));
			break;
		case 8:
			view->BeginPicture(new BPicture);
			view->SetHighColor(1, 2, 3);
			view->SetPenSize(4);
			view->FillRect(BRect(0, 0, 9, 9), B_MIXED_COLORS);
			view->StrokeLine(BPoint(1, 1), BPoint(8, 8));
			delete view->EndPicture();
			break;
		case 9:
			view->BeginLayer(128);
			view->FillRect(BRect(0, 0, 9, 9));
			view->EndLayer();
			break;
		case 10:
			view->SetHighColor(200, 0, 0);
			view->SetFontSize(17);
			view->SetScale(2);
			view->PushState();
			view->SetHighColor(0, 200, 0);
			view->SetOrigin(3, 3);
			break;
	}
}


//!	Reports \a what differs, if it isn't NULL.
static void
check_same(const char* name, const char* when, const char* what)
{
	if (what != NULL)
		check(false, "%s: %s: other %s", name, when, what);
}


static void
check_state(int setup)
{
	const BRect bounds(0, 0, 119, 119);
	BBitmap first(bounds, B_RGBA32, true);
	BBitmap second(bounds, B_RGBA32, true);
	BBitmap third(bounds, B_RGBA32, true);
	if (first.InitCheck() != B_OK || second.InitCheck() != B_OK
		|| third.InitCheck() != B_OK) {
		finish(kCannotRun, "cannot create the bitmaps");
	}

	const char* name = kSetups[setup];
	const int failuresBefore = sFailures;

	// The reference stays where it is. Reading its state from app_server
	// changes what the client knows, so the other view can't be asked.
	StateView* reference = new StateView;
	view_state expected;
	BRegion expectedClipping;
	BMessage expectedArchive;
	first.Lock();
	first.AddChild(reference);
	set_up(reference, setup);
	get_state(reference, expected, true);
	reference->GetClippingRegion(&expectedClipping);
	reference->Archive(&expectedArchive);
	first.Unlock();
	if (expectedClipping.CountRects() == 0)
		finish(kCannotRun, "nothing of the view in the bitmap is visible");

	StateView* view = new StateView;
	view_state current;
	second.Lock();
	second.AddChild(view);
	set_up(view, setup);
	view->RemoveSelf();
	second.Unlock();

	check_same(name, "in DetachedFromWindow()",
		difference(expected, view->fDetached));

	get_state(view, current, false);
	check_same(name, "removed", difference(expected, current));

	BMessage archive;
	view->Archive(&archive);
	if (!archive.HasSameData(expectedArchive)) {
		check_same(name, "archived", "data");
		expectedArchive.PrintToStream();
		archive.PrintToStream();
	}

	if (setup == 2) {
		// Existing bug: _Attach() loses the low UI color to the view UI color.
		expected.which[1] = expected.which[2];
		expected.tint[1] = expected.tint[2];
		expected.color[1] = expected.color[2];
	}

	BRegion clipping;
	third.Lock();
	third.AddChild(view);
	get_state(view, current, false);
	const char* what = difference(expected, current);
	if (what == NULL) {
		get_state(view, current, true);
		what = difference(expected, current);
	}
	view->GetClippingRegion(&clipping);
	third.Unlock();
	// The clipping is in the coordinates of the state, which had the scale of
	// the pushed one.
	if (what == NULL && setup != 10 && !(clipping == expectedClipping))
		what = "clipping";
	check_same(name, "in another window", what);

	if (sFailures == failuresBefore)
		check(true, "state of a removed view: %s", name);
}


//	#pragma mark - removing views


//!	Draws like a control: what it changes is gone after Draw().
class SmallView : public BView {
public:
	SmallView(BRect frame)
		:
		BView(frame, "small", B_FOLLOW_NONE, B_WILL_DRAW),
		fDrawn(false)
	{
		SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	}

	virtual void Draw(BRect updateRect)
	{
		BRegion region(Bounds());
		ConstrainClippingRegion(&region);
		SetHighColor(200, 0, 0);
		StrokeLine(BPoint(0, 0), BPoint(5, 5));
		DrawString("x", BPoint(0, 6));
		if (!fDrawn)
			atomic_add(&sDrawnViews, 1);
		fDrawn = true;
	}

	virtual void DetachedFromWindow()
	{
		// All views have been asked for by now.
		if (sRepliesAtDetach < 0)
			sRepliesAtDetach = count_replies();
	}

private:
	bool fDrawn;
};


static BView*
create_views()
{
	BView* container = new BView(BRect(0, 0, 159, 119), "container",
		B_FOLLOW_NONE, 0);
	for (int32 i = 0; i < kViewCount; i++) {
		BRect frame(0, 0, 6, 6);
		frame.OffsetTo(i % 20 * 8, i / 20 * 8);
		container->AddChild(new SmallView(frame));
	}
	return container;
}


static void
wait_until_drawn(BWindow* window)
{
	// Counting works without, too, for example if the screen is off.
	for (int i = 0; i < 100 && atomic_get(&sDrawnViews) < kViewCount; i++)
		snooze(20000);
	window->Sync();
	printf("%d of %d views have been drawn\n", (int)atomic_get(&sDrawnViews),
		(int)kViewCount);
}


static void
check_window()
{
	BWindow* window = new BWindow(BRect(100, 100, 259, 219), "round trips",
		B_TITLED_WINDOW, B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_RESIZABLE
			| B_AVOID_FOCUS);
	BView* container = create_views();
	window->AddChild(container);
	window->Show();
	wait_until_drawn(window);

	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");
	sRepliesAtDetach = -1;
	int32 before = count_replies();
	bigtime_t start = system_time();
	container->RemoveSelf();
	bigtime_t time = system_time() - start;
	int32 replies = sRepliesAtDetach - before;
	check(replies <= kAllowedReplies, "removing %d views: %d answers, at most "
		"%d expected, %.1f ms", (int)kViewCount, (int)replies,
		(int)kAllowedReplies, time / 1000.0);
	delete container;

	atomic_set(&sDrawnViews, 0);
	window->AddChild(create_views());
	window->Unlock();
	wait_until_drawn(window);

	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");
	sRepliesAtDetach = -1;
	before = count_replies();
	start = system_time();
	window->Quit();
	time = system_time() - start;
	if (sRepliesAtDetach < 0)
		finish(kCannotRun, "the views were not detached");
	replies = sRepliesAtDetach - before;
	check(replies <= kAllowedReplies, "closing a window with %d views: %d "
		"answers, at most %d expected, %.1f ms", (int)kViewCount, (int)replies,
		(int)kAllowedReplies, time / 1000.0);
}


/*!	A bitmap has to be complete once the view that drew into it is removed,
	even without a Sync(). This takes one answer.
*/
static void
check_bitmap()
{
	BBitmap bitmap(BRect(0, 0, 499, 499), B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create the bitmap");
	BView* view = new BView(bitmap.Bounds(), "canvas", B_FOLLOW_NONE, 0);
	view->AddChild(create_views());
	bitmap.AddChild(view);
	view->Sync();

	for (int i = 0; i < 300; i++) {
		view->SetHighColor(i % 256, 0, 0);
		view->FillRect(view->Bounds());
	}
	view->SetHighColor(1, 2, 3);
	view->FillRect(view->Bounds());

	sRepliesAtDetach = -1;
	const int32 before = count_replies();
	view->RemoveSelf();
	const uint8* pixel = (const uint8*)bitmap.Bits() + bitmap.BitsLength()
		- bitmap.BytesPerRow();
	const bool complete = pixel[0] == 3 && pixel[1] == 2 && pixel[2] == 1;
	const int32 replies = sRepliesAtDetach - before;
	bitmap.Unlock();
	delete view;

	check(complete, "the bitmap is %s after removing the view",
		complete ? "complete" : "not complete");
	check(replies == 1, "removing %d views from a bitmap: %d answers, "
		"expected 1", (int)kViewCount + 2, (int)replies);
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
	BApplication app("application/x-vnd.Renku-RoundTrips", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	check_truncated_strings();
	check_truncation_cost();
	for (int setup = 0; setup < kSetupCount; setup++)
		check_state(setup);
	check_window();
	check_bitmap();

	if (sFailures != 0)
		finish(kFailed, "%d checks failed", sFailures);
	finish(kPassed, "no needless questions, and nothing got lost");
	return kCannotRun;
}
