/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file pen_and_transform_test.cpp
	\brief Tests that BView knows its pen location and transform.

	BView::StrokeLine(toPoint) and BView::Transform() asked app_server for what
	the previous StrokeLine() or TranslateBy() had set, and so waited for all
	drawing before it. The questions are counted here: every answer of
	app_server is a message that the kernel counts on the port it is read from.

	Not asking is only right if app_server has the same values. The test
	compares them after drawing in all kinds of views, also in those where
	app_server doesn't draw anything.

	Everything is drawn into bitmaps, nothing shows up on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <OS.h>
#include <Picture.h>
#include <Region.h>
#include <Shape.h>
#include <View.h>

#include <AppServerLink.h>
#include <ViewPrivate.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const int32 kCount = 100;

// The test takes less than a second. The rest is for a slow machine under load.
static const bigtime_t kTimeout = 25 * 1000000LL;

static const BPoint kStart(10, 10);
static const BPoint kMiddle(60.25, 20.5);
static const BPoint kEnd(40, 70);

static team_id sServer = -1;
static int32 sFinished;
static int sFailures;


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


//!	A view in a white bitmap, which stays locked.
class Target {
public:
	Target(bool attach = true, uint32 flags = 0)
		:
		fBitmap(BRect(0, 0, 199, 199), B_RGB32, true),
		view(new BView(BRect(0, 0, 199, 199), "test", B_FOLLOW_NONE, flags))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		memset(fBitmap.Bits(), 255, fBitmap.BitsLength());
		if (attach)
			Attach();
	}

	~Target()
	{
		if (view->Window() == NULL)
			delete view;
	}

	void Attach()
	{
		fBitmap.AddChild(view);
	}

	bool operator==(const Target& other) const
	{
		view->Sync();
		other.view->Sync();
		return memcmp(fBitmap.Bits(), other.fBitmap.Bits(),
			fBitmap.BitsLength()) == 0;
	}

private:
	BBitmap	fBitmap;

public:
	BView*	view;
};


/*!	Returns how many answers of app_server this team has read so far from its
	windows, which includes the bitmaps.
*/
static int32
count_replies()
{
	int32 count = 0;
	int32 cookie = 0;
	port_info info;
	while (get_next_port_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (strcmp(info.name, "w<app_server") == 0)
			count += info.total_count;
	}
	return count;
}


/*!	Compares what \a view knows with what app_server has, and with what is
	expected, if given.
*/
static void
check_state(const char* name, BView* view, const BPoint* pen,
	const BAffineTransform* transform = NULL)
{
	const BPoint clientPen = view->PenLocation();
	const BAffineTransform client = view->Transform();
	const BAffineTransform clientAll = view->TransformTo(B_VIEW_COORDINATES);

	BView::Private(view).ForgetState();
	const int32 before = count_replies();
	const BPoint serverPen = view->PenLocation();
	const BAffineTransform server = view->Transform();
	const BAffineTransform serverAll = view->TransformTo(B_VIEW_COORDINATES);
	if (count_replies() - before < 3)
		finish(kCannotRun, "%s: app_server was not asked", name);

	if (clientPen != serverPen || (pen != NULL && clientPen != *pen)) {
		if (pen == NULL)
			pen = &serverPen;
		check(false, "%s: pen at %g, %g, in app_server at %g, %g, expected "
			"%g, %g", name, clientPen.x, clientPen.y, serverPen.x, serverPen.y,
			pen->x, pen->y);
	} else if (!client.IsEqual(server, 1e-9)
		|| !clientAll.IsEqual(serverAll, 1e-4)
		|| (transform != NULL && !client.IsEqual(*transform, 1e-9))) {
		check(false, "%s: transform is at %g, %g with scale %g, in app_server "
			"at %g, %g with scale %g", name, client.tx, client.ty, client.sx,
			server.tx, server.ty, server.sx);
	} else
		check(true, "%s", name);
}


//	#pragma mark - questions


static BPoint
point_at(int32 i)
{
	return BPoint(10.25 + i * 37 % 180, 10.5 + i * 53 % 180);
}


static void
check_lines(const char* name, const BGradient* gradient)
{
	Target chained;
	Target separate;
	chained.view->MovePenTo(point_at(0));
	chained.view->Sync();

	const int32 before = count_replies();
	const bigtime_t start = system_time();
	for (int32 i = 1; i <= kCount; i++) {
		if (gradient != NULL)
			chained.view->StrokeLine(point_at(i), *gradient);
		else
			chained.view->StrokeLine(point_at(i));
	}
	const int32 replies = count_replies() - before;
	chained.view->Sync();
	const bigtime_t time = system_time() - start;

	for (int32 i = 1; i <= kCount; i++) {
		if (gradient != NULL)
			separate.view->StrokeLine(point_at(i - 1), point_at(i), *gradient);
		else
			separate.view->StrokeLine(point_at(i - 1), point_at(i));
	}

	check(replies == 0, "%d chained %s: %d answers, expected 0",
		(int)kCount, name, (int)replies);
	printf("%s: %.2f ms\n", name, time / 1000.0);
	check(chained == separate, "%s: same pixels as separate lines", name);
	const BPoint end = point_at(kCount);
	check_state(name, chained.view, &end);
}


static void
check_transforms()
{
	Target target;
	BView* view = target.view;
	BAffineTransform expected;
	int32 different = 0;
	view->Sync();

	const int32 before = count_replies();
	const bigtime_t start = system_time();
	for (int32 i = 0; i < kCount; i++) {
		switch (i % 3) {
			case 0:
				view->TranslateBy(3.5, -1.25);
				expected.PreTranslateBy(3.5, -1.25);
				break;
			case 1:
				view->ScaleBy(1.01, 0.98);
				expected.PreScaleBy(1.01, 0.98);
				break;
			case 2:
				view->RotateBy(0.1);
				expected.PreRotateBy(0.1);
				break;
		}
		if (!view->Transform().IsEqual(expected, 1e-9))
			different++;
	}
	const int32 replies = count_replies() - before;
	view->Sync();
	const bigtime_t time = system_time() - start;

	check(replies == 0, "%d relative transforms: %d answers, expected 0",
		(int)kCount, (int)replies);
	printf("relative transforms: %.2f ms\n", time / 1000.0);
	check(different == 0, "%d of %d transforms differ", (int)different,
		(int)kCount);
	check_state("relative transforms", view, NULL, &expected);
}


//	#pragma mark - same values


static void
draw_lines(BView* view)
{
	view->MovePenTo(kStart);
	view->StrokeLine(kMiddle);
	view->StrokeLine(kEnd);
}


static void
check_states()
{
	BAffineTransform moved;
	moved.TranslateBy(5, 3);

	{
		Target target(true, B_SUBPIXEL_PRECISE);
		target.view->SetScale(2);
		target.view->SetOrigin(3, 4);
		target.view->TranslateBy(5, 3);
		draw_lines(target.view);
		target.view->PushState();
		target.view->RotateBy(0.5);
		target.view->StrokeLine(kStart);
		check_state("pushed state", target.view, &kStart);
		target.view->PopState();
		check_state("popped state", target.view, &kEnd, &moved);
	}
	{
		// The second one changes too little to be noticed.
		Target target;
		target.view->ScaleBy(1e-15, 1);
		target.view->ScaleBy(10, 1);
		target.view->ScaleBy(1e15, 1);
		check_state("tiny scale", target.view, NULL);
	}
	{
		// If this doesn't fit into a message, app_server never gets the line.
		// Both have to agree on the pen in any case.
		Target target;
		BGradientLinear gradient(0, 0, 100, 0);
		const rgb_color black = { 0, 0, 0, 255 };
		for (int32 i = 0; i < 10000; i++)
			gradient.AddColorStop(BGradient::ColorStop(black, i / 40.0), i);
		target.view->MovePenTo(kStart);
		target.view->StrokeLine(kEnd, gradient);
		check_state("huge gradient", target.view, NULL);
	}
	{
		Target target;
		target.view->BeginLayer(255);
		draw_lines(target.view);
		target.view->TranslateBy(5, 3);
		check_state("in a layer", target.view, &kEnd, &moved);
		target.view->EndLayer();
		check_state("after a layer", target.view, &kEnd, &moved);
	}
	{
		Target target(false);
		target.view->TranslateBy(5, 3);
		target.Attach();
		check_state("changed before attaching", target.view, NULL, &moved);

		draw_lines(target.view);
		target.view->RemoveSelf();
		target.view->StrokeLine(kStart);
		check(target.view->PenLocation() == kEnd, "pen of a removed view");
		target.Attach();
		check_state("attached again", target.view, &kEnd, &moved);
	}
}


static void
fill_shape(BView* view)
{
	BShape shape;
	shape.MoveTo(BPoint(0, 0));
	shape.LineTo(BPoint(30, 0));
	shape.LineTo(BPoint(30, 30));
	shape.Close();
	view->FillShape(&shape);
}


/*!	The pen has to move even if app_server doesn't draw the line. Shapes are
	drawn where app_server has the pen.
*/
static void
check_undrawn_lines(bool hide, const BGradient* gradient)
{
	Target expected;
	expected.view->MovePenTo(kEnd);
	fill_shape(expected.view);

	Target target;
	BRegion empty;
	target.view->MovePenTo(kStart);
	if (hide)
		target.view->Hide();
	else
		target.view->ConstrainClippingRegion(&empty);

	if (gradient != NULL)
		target.view->StrokeLine(kEnd, *gradient);
	else
		target.view->StrokeLine(kEnd);
	check_state(hide ? "line in a hidden view" : "clipped line", target.view,
		&kEnd);

	if (hide)
		target.view->Show();
	else
		target.view->ConstrainClippingRegion(NULL);
	fill_shape(target.view);
	check(target == expected, "shape at the end of that line");
}


static void
check_picture()
{
	Target target;
	BPicture picture;
	target.view->BeginPicture(&picture);
	draw_lines(target.view);
	target.view->MovePenTo(kEnd);
	fill_shape(target.view);
	target.view->TranslateBy(5, 3);
	BAffineTransform moved;
	moved.TranslateBy(5, 3);
	check_state("recording a picture", target.view, &kEnd, &moved);
	if (target.view->EndPicture() == NULL)
		finish(kCannotRun, "cannot record a picture");

	Target played;
	played.view->DrawPicture(&picture);

	Target drawn;
	draw_lines(drawn.view);
	fill_shape(drawn.view);
	check(played == drawn, "picture: same pixels as drawn directly");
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
	BApplication app("application/x-vnd.Renku-PenAndTransform", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	BGradientLinear gradient(0, 0, 199, 199);
	const rgb_color red = { 255, 0, 0, 255 };
	const rgb_color blue = { 0, 0, 255, 255 };
	gradient.AddColor(red, 0);
	gradient.AddColor(blue, 255);

	check_lines("lines", NULL);
	check_lines("gradient lines", &gradient);
	check_transforms();
	check_states();
	check_undrawn_lines(true, NULL);
	check_undrawn_lines(true, &gradient);
	check_undrawn_lines(false, NULL);
	check_undrawn_lines(false, &gradient);
	check_picture();

	if (sFailures != 0)
		finish(kFailed, "%d checks failed", sFailures);
	finish(kPassed, "pen and transform are known, and the same in app_server");
	return kCannotRun;
}
