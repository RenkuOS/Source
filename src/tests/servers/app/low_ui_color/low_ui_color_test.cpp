/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file low_ui_color_test.cpp
	\brief Tests which colors a view has once it is attached.

	Attaching a view replaced its low UI color by its view UI color. The test
	sets the colors of views in all combinations, attaches the views to a
	bitmap, and compares what libbe knows, what app_server knows, and what
	app_server draws. It also makes sure that the low color still follows the
	view UI color where programs rely on it.

	This tests libbe, not app_server. Nothing is shown on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Message.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <ViewPrivate.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// The test takes a second. The rest is for a slow machine under load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static team_id sServer = -1;
static int32 sFinished;
static int sFailures;


struct ui_or_plain {
	color_which	which;
	float		tint;
	rgb_color	plain;
		// only used if which is B_NO_COLOR

	rgb_color Color() const
	{
		return which == B_NO_COLOR ? plain : tint_color(ui_color(which), tint);
	}
};

static const rgb_color kNoPlain = { 0, 0, 0, 255 };

static const ui_or_plain kLowUI
	= { B_SUCCESS_COLOR, B_DARKEN_1_TINT, kNoPlain };
static const ui_or_plain kViewUI
	= { B_FAILURE_COLOR, B_LIGHTEN_1_TINT, kNoPlain };
static const ui_or_plain kHighUI
	= { B_CONTROL_HIGHLIGHT_COLOR, B_DARKEN_2_TINT, kNoPlain };
static const ui_or_plain kPanel
	= { B_PANEL_BACKGROUND_COLOR, B_NO_TINT, kNoPlain };
static const ui_or_plain kPanelText
	= { B_PANEL_TEXT_COLOR, B_NO_TINT, kNoPlain };

static const ui_or_plain kLowPlain
	= { B_NO_COLOR, B_NO_TINT, { 10, 20, 90, 255 } };
static const ui_or_plain kViewPlain
	= { B_NO_COLOR, B_NO_TINT, { 70, 80, 10, 255 } };
static const ui_or_plain kHighPlain
	= { B_NO_COLOR, B_NO_TINT, { 90, 10, 80, 255 } };
static const ui_or_plain kWhite
	= { B_NO_COLOR, B_NO_TINT, { 255, 255, 255, 255 } };
static const ui_or_plain kBlack = { B_NO_COLOR, B_NO_TINT, { 0, 0, 0, 255 } };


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
report(int failuresBefore, const char* name)
{
	if (sFailures == failuresBefore)
		printf("ok: %s\n", name);
	fflush(stdout);
}


//!	Counts and prints a failure if \a which, \a tint and \a color are wrong.
static void
expect(const char* name, const char* what, const ui_or_plain& expected,
	color_which which, float tint, rgb_color color)
{
	const rgb_color wanted = expected.Color();
	if (which == expected.which && color == wanted
		&& (which == B_NO_COLOR || tint == expected.tint)) {
		return;
	}

	sFailures++;
	printf("WRONG: %s: %s is UI color %d, tint %.3f, %d,%d,%d, expected %d, "
		"%.3f, %d,%d,%d\n", name, what, (int)which, tint, color.red,
		color.green, color.blue, (int)expected.which, expected.tint,
		wanted.red, wanted.green, wanted.blue);
}


//!	Sets those colors of \a view that are not NULL, the view color first.
static void
set_colors(BView* view, const ui_or_plain* low, const ui_or_plain* viewColor,
	const ui_or_plain* high)
{
	if (viewColor != NULL && viewColor->which != B_NO_COLOR)
		view->SetViewUIColor(viewColor->which, viewColor->tint);
	else if (viewColor != NULL)
		view->SetViewColor(viewColor->plain);

	if (low != NULL && low->which != B_NO_COLOR)
		view->SetLowUIColor(low->which, low->tint);
	else if (low != NULL)
		view->SetLowColor(low->plain);

	if (high != NULL && high->which != B_NO_COLOR)
		view->SetHighUIColor(high->which, high->tint);
	else if (high != NULL)
		view->SetHighColor(high->plain);
}


//!	Sets its colors in the constructor, as set_colors() does.
class TestView : public BView {
public:
	TestView(bool layout, const ui_or_plain* low, const ui_or_plain* view,
		const ui_or_plain* high)
		:
		BView(BRect(0, 0, 15, 15), "test", B_FOLLOW_NONE,
			B_WILL_DRAW | (layout ? B_SUPPORTS_LAYOUT : 0)),
		fOnAttach(NULL)
	{
		set_colors(this, low, view, high);
	}

	virtual void AttachedToWindow()
	{
		if (fOnAttach != NULL)
			set_colors(fOnAttach, NULL, &kViewUI, NULL);
	}

	BView* fOnAttach;
		// gets another view color when this view is attached
};


/*!	Checks the colors of the attached \a view: those that libbe has, those
	that app_server has, and those of the pixels it draws into \a bitmap.
*/
static void
check_colors(const char* name, BBitmap& bitmap, BView* view,
	const ui_or_plain& low, const ui_or_plain& high)
{
	for (int i = 0; i < 2; i++) {
		float tint;
		color_which which = view->LowUIColor(&tint);
		expect(name, i == 0 ? "low" : "low in app_server", low, which, tint,
			view->LowColor());
		which = view->HighUIColor(&tint);
		expect(name, i == 0 ? "high" : "high in app_server", high, which, tint,
			view->HighColor());
		BView::Private(view).ForgetState();
	}

	view->FillRect(BRect(0, 0, 7, 15), B_SOLID_LOW);
	view->FillRect(BRect(8, 0, 15, 15), B_SOLID_HIGH);
	view->Sync();
	for (int i = 0; i < 2; i++) {
		const ui_or_plain& expected = i == 0 ? low : high;
		const uint8* pixel = (const uint8*)bitmap.Bits()
			+ 4 * bitmap.BytesPerRow() + (4 + 8 * i) * 4;
		const rgb_color color = { pixel[2], pixel[1], pixel[0],
			expected.Color().alpha };
		expect(name, i == 0 ? "B_SOLID_LOW" : "B_SOLID_HIGH", expected,
			expected.which, expected.tint, color);
	}
}


//!	All combinations of colors that are set before the view is attached.
static void
check_combinations(BBitmap& bitmap)
{
	static const char* const kNames[] = { "no", "UI", "plain" };
	const ui_or_plain* const lows[] = { NULL, &kLowUI, &kLowPlain };
	const ui_or_plain* const views[] = { NULL, &kViewUI, &kViewPlain };
	const ui_or_plain* const highs[] = { NULL, &kHighUI, &kHighPlain };

	// 3 low, 3 view, with and without layout; then 3 high, and in the
	// constructor with the view color first, or later with the low color first
	for (int i = 0; i < 18; i++) {
		const ui_or_plain* low = lows[i % 3];
		const ui_or_plain* view = views[i / 3 % 3];
		const bool layout = i >= 9;

		// A view that supports layout starts with the panel colors.
		const bool viewIsUI = view == &kViewUI || (view == NULL && layout);
		ui_or_plain expectedLow = layout ? kPanel : kWhite;
		if (low == &kLowUI)
			expectedLow = kLowUI;
		else if (viewIsUI)
			expectedLow = view != NULL ? *view : kPanel;
		else if (low != NULL)
			expectedLow = *low;

		char name[128];
		snprintf(name, sizeof(name), "%s view, %s low color, %s view color",
			layout ? "layout" : "simple", kNames[i % 3], kNames[i / 3 % 3]);
		const int failuresBefore = sFailures;
		for (int j = 0; j < 6; j++) {
			const ui_or_plain* high = highs[j % 3];
			TestView* testView;
			if (j < 3)
				testView = new TestView(layout, low, view, high);
			else {
				testView = new TestView(layout, NULL, NULL, high);
				set_colors(testView, low, NULL, NULL);
				set_colors(testView, NULL, view, NULL);
			}
			bitmap.AddChild(testView);
			check_colors(name, bitmap, testView, expectedLow,
				high != NULL ? *high : layout ? kPanelText : kBlack);
			testView->RemoveSelf();
			delete testView;
		}
		report(failuresBefore, name);
	}
}


static void
check_attached(const char* name, BBitmap& bitmap, BView* view, BView* toAdd,
	const ui_or_plain& low)
{
	const int failuresBefore = sFailures;
	bitmap.AddChild(toAdd);
	check_colors(name, bitmap, view, low, kPanelText);
	toAdd->RemoveSelf();
	report(failuresBefore, name);
}


static void
check_other_ways(BBitmap& bitmap)
{
	TestView* view = new TestView(true, NULL, NULL, NULL);
	bitmap.AddChild(view);
	set_colors(view, &kLowUI, &kViewUI, NULL);
	view->RemoveSelf();
	check_attached("removed and added again", bitmap, view, view, kLowUI);
	delete view;

	BMessage archive;
	TestView original(true, &kLowUI, &kViewUI, NULL);
	if (original.Archive(&archive) != B_OK)
		finish(kCannotRun, "cannot archive a view");
	BView* restored = new BView(&archive);
	check_attached("restored from an archive", bitmap, restored, restored,
		kLowUI);
	delete restored;

	// as in many programs: a control has set both colors, its user changes one
	view = new TestView(false, &kLowUI, &kLowUI, &kPanelText);
	set_colors(view, NULL, &kViewUI, NULL);
	check_attached("same colors, then another view color", bitmap, view, view,
		kViewUI);
	delete view;

	// The child has an owner by then, but isn't attached yet.
	TestView* parent = new TestView(true, NULL, NULL, NULL);
	view = new TestView(true, NULL, NULL, NULL);
	parent->AddChild(view);
	parent->fOnAttach = view;
	check_attached("view color set by the attached parent", bitmap, view,
		parent, kViewUI);
	delete parent;

	view = new TestView(true, NULL, NULL, NULL);
	view->fOnAttach = view;
	check_attached("view color set in AttachedToWindow()", bitmap, view, view,
		kPanel);
	delete view;
}


/*!	Gives a window the message for changed UI colors, without changing any.
	Only libbe gets to know, so there is nothing to draw.
*/
static void
check_changed_colors()
{
	BWindow* window = new BWindow(BRect(100, 100, 199, 199), "low UI color",
		B_TITLED_WINDOW, B_NOT_CLOSABLE | B_AVOID_FOCUS);
	if (!window->Lock())
		finish(kCannotRun, "cannot lock the window");
	TestView* own = new TestView(true, &kLowUI, &kViewUI, NULL);
	TestView* following = new TestView(true, NULL, &kViewUI, NULL);
	window->AddChild(own);
	window->AddChild(following);

	const rgb_color newLow = { 1, 100, 200, 255 };
	const rgb_color newView = { 200, 100, 1, 255 };
	BMessage message(B_COLORS_UPDATED);
	message.AddColor(ui_color_name(kLowUI.which), newLow);
	message.AddColor(ui_color_name(kViewUI.which), newView);
	window->DispatchMessage(&message, window);

	const rgb_color expectedLow = tint_color(newLow, kLowUI.tint);
	const rgb_color expectedView = tint_color(newView, kViewUI.tint);
	if (own->ViewColor() != expectedView)
		finish(kCannotRun, "the message didn't reach the view");

	const bool ownOK = own->LowColor() == expectedLow;
	const bool followingOK = following->LowColor() == expectedView;
	sFailures += !ownOK + !followingOK;
	printf("%s: changed UI color, own low UI color\n", ownOK ? "ok" : "WRONG");
	printf("%s: changed UI color, low color follows the view color\n",
		followingOK ? "ok" : "WRONG");
	window->Quit();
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
	BApplication app("application/x-vnd.Renku-LowUIColor", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	if (kLowUI.Color() == kViewUI.Color() || kLowUI.Color() == kPanel.Color()
		|| kViewUI.Color() == kPanel.Color()) {
		finish(kCannotRun, "the UI colors are too similar");
	}

	BBitmap bitmap(BRect(0, 0, 15, 15), B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create the bitmap");
	check_combinations(bitmap);
	check_other_ways(bitmap);
	bitmap.Unlock();
	check_changed_colors();

	if (sFailures != 0)
		finish(kFailed, "%d wrong colors", sFailures);
	finish(kPassed, "attached views have the colors that were set");
	return kCannotRun;
}
