/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file remote_engine_test.cpp
	\brief Tests transformations, tiled bitmaps and recorded text of a remote desktop.

	The test is both a program on a remote desktop (TARGET_SCREEN) and its client,
	which draws the bitmaps it gets like RemoteDesktop does, but into an array.

	The desktop listens on kPort until app_server is restarted, as it is never
	deleted. Repeating the test uses it again.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <GradientLinear.h>
#include <NetEndpoint.h>
#include <OS.h>
#include <Picture.h>
#include <Region.h>
#include <Shape.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>

#define CLIENT_COMPILE
#include "RemoteMessage.h"


enum { kPassed, kFailed, kCannotRun };

static const char* const kPort = "10919";
static const uint32 kHeaderSize = sizeof(uint16) + sizeof(uint32);

// The screen has 640 x 480 pixels as long as no client changes it.
static const int32 kWidth = 640;
static const int32 kHeight = 480;
static const int32 kTileSize = 16;
static const BPoint kViewOffset(20, 30);

static team_id sServer = -1;
static bool sFailed;

//!	What the client was told about a drawing engine.
struct State {
	BAffineTransform	transform;
	BRegion				clipping;
};

// By token. There are only two or three engines, with tokens close together.
static State sStates[64];
static uint32 sScreen[kHeight][kWidth];
static BPoint sFilledAt;
static BRect sDrawnRect;
	// of the last bitmap or region, without the transformation
static int32 sDrawn;
	// the number of shapes, bitmaps and regions
static const sem_id sWelcome = create_sem(0, "welcome");
static const sem_id sMarker = create_sem(0, "marker");


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
finish(int result, const char* reason)
{
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s\n", names[result], reason);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	for (int32 i = 0; i < 300; i++, snooze(100000)) {
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0))
			finish(kFailed, "app_server has crashed");
	}
	finish(kCannotRun, "timeout");
	return B_OK;
}


static void
receive(BNetEndpoint& endpoint, void* data, uint32 size)
{
	while (size > 0) {
		const int32 received = endpoint.Receive(data, size);
		if (received <= 0)
			finish(kCannotRun, "app_server closed the connection");
		data = (uint8*)data + received;
		size -= received;
	}
}


//!	Copies the next value from \a data, which is not aligned.
template<typename T>
static T
next(const uint8*& data)
{
	T value;
	memcpy((void*)&value, data, sizeof(T));
	data += sizeof(T);
	return value;
}


//!	Tiles are repeated and not scaled, like in app_server.
static void
draw_bitmap(const State& state, const uint8* bits, int32 width, int32 height,
	int32 bytesPerRow, BRect source, BRect rect, uint32 options)
{
	const bool tile = (options & B_TILE_BITMAP) != 0;
	const float xScale = tile ? 1 : (source.Width() + 1) / (rect.Width() + 1);
	const float yScale = tile ? 1 : (source.Height() + 1) / (rect.Height() + 1);
	for (int32 y = (int32)rect.top; y <= (int32)rect.bottom; y++) {
		for (int32 x = (int32)rect.left; x <= (int32)rect.right; x++) {
			int32 fromX = (int32)floorf(source.left + (x - rect.left) * xScale);
			int32 fromY = (int32)floorf(source.top + (y - rect.top) * yScale);
			if (tile) {
				fromX = (fromX % width + width) % width;
				fromY = (fromY % height + height) % height;
			}
			if (x < 0 || y < 0 || x >= kWidth || y >= kHeight || fromX < 0
				|| fromY < 0 || fromX >= width || fromY >= height
				|| !state.clipping.Contains(x, y))
				continue;
			memcpy(&sScreen[y][x], bits + fromY * bytesPerRow + fromX * 4, 4);
		}
	}
}


static void
handle_message(uint16 code, const uint8* data)
{
	if (code == RP_INIT_CONNECTION) {
		release_sem(sWelcome);
		return;
	}

	State& state = sStates[next<uint32>(data) % 64];
	if ((code >= RP_INVERT_RECT && code < RP_DRAW_STRING)
		|| code >= RP_STROKE_ARC_GRADIENT)
		sDrawn++;
	switch (code) {
		case RP_CREATE_STATE:
			state = State();
			break;
		case RP_SET_TRANSFORM:
			state.transform = BAffineTransform();
			if (!next<bool>(data)) {
				double* values[] = { &state.transform.sx, &state.transform.shy,
					&state.transform.shx, &state.transform.sy,
					&state.transform.tx, &state.transform.ty };
				for (int32 i = 0; i < 6; i++)
					*values[i] = next<double>(data);
			}
			break;
		case RP_CONSTRAIN_CLIPPING_REGION:
			state.clipping.MakeEmpty();
			for (int32 count = next<int32>(data); count > 0; count--)
				state.clipping.Include(next<BRect>(data));
			break;
		case RP_FILL_RECT:
			// Only our view does this.
			sFilledAt = state.transform.Apply(next<BRect>(data).LeftTop());
			break;
		case RP_DRAW_BITMAP:
		{
			const BRect source = next<BRect>(data);
			const BRect rect = sDrawnRect = next<BRect>(data);
			const uint32 options = next<uint32>(data);
			const int32 width = next<int32>(data);
			const int32 height = next<int32>(data);
			const int32 bytesPerRow = next<int32>(data);
			// color space, flags, length
			draw_bitmap(state, data + 12, width, height, bytesPerRow, source,
				rect, options);
			break;
		}
		case RP_DRAW_BITMAP_RECTS:
		{
			const uint32 options = next<uint32>(data);
			data += 8;
				// color space, flags
			for (int32 count = next<int32>(data); count > 0; count--) {
				const BRect rect = next<BRect>(data);
				const int32 width = next<int32>(data);
				const int32 height = next<int32>(data);
				const int32 bytesPerRow = next<int32>(data);
				const uint32 length = next<uint32>(data);
				draw_bitmap(state, data, width, height, bytesPerRow,
					BRect(0, 0, width - 1, height - 1), rect, options);
				data += length;
			}
			break;
		}
		case RP_FILL_REGION:
		case RP_FILL_REGION_GRADIENT:
		{
			BRegion region;
			for (int32 count = next<int32>(data); count > 0; count--)
				region.Include(next<BRect>(data));
			sDrawnRect = region.Frame();
			break;
		}
		case RP_STROKE_RECT:
			// Only our view does this.
			release_sem(sMarker);
			break;
	}
}


/*!	The client. It has to run before the desktop is created, as app_server waits
	for it when it has too much to send.
*/
static status_t
client(void*)
{
	BNetEndpoint endpoint;
	while (endpoint.Connect("127.0.0.1", atoi(kPort)) != B_OK)
		snooze(50000);
	const uint8 init[] = { RP_INIT_CONNECTION, 0, kHeaderSize, 0, 0, 0 };
	endpoint.Send(init, sizeof(init));

	while (true) {
		uint16 code;
		uint32 size;
		receive(endpoint, &code, sizeof(code));
		receive(endpoint, &size, sizeof(size));
		size -= kHeaderSize;
		if (size > 16 * 1024 * 1024)
			finish(kCannotRun, "the client got a broken message");
		// handle_message() may read more than a short message has.
		uint8* data = (uint8*)calloc(size + 32, 1);
		receive(endpoint, data, size);
		handle_message(code, data);
		free(data);
	}
	return B_OK;
}


//!	Waits until the client has got everything that \a view has drawn so far.
static bool
wait_for_client(BView* view, bigtime_t timeout = 5000000)
{
	view->LockLooper();
	view->StrokeRect(BRect(50, 50, 60, 60));
	view->Sync();
	view->UnlockLooper();
	return acquire_sem_etc(sMarker, 1, B_RELATIVE_TIMEOUT, timeout) == B_OK;
}


/*!	Waits until the client sees the window drawn. Until the window has handled its
	update, which it can't while it is locked, app_server draws nothing else.
*/
static void
wait_for_update(BView* view)
{
	for (int32 i = 0; i < 20; i++) {
		if (wait_for_client(view, 500000))
			return;
	}
	finish(kCannotRun, "the client doesn't see the window drawn");
}


static void
check(const char* name, BPoint position, BPoint expected, float tolerance)
{
	const bool right = fabsf(position.x - expected.x) <= tolerance
		&& fabsf(position.y - expected.y) <= tolerance;
	printf("%s: %s: (%.1f, %.1f), expected (%.1f, %.1f)\n",
		right ? "ok" : "WRONG", name, position.x, position.y, expected.x,
		expected.y);
	sFailed |= !right;
}


static void
check_transform(BView* view, const char* name)
{
	BAffineTransform transform;
	transform.RotateBy(0.25);
	transform.ScaleBy(1.5);

	view->PushState();
	view->SetTransform(transform);
	view->FillRect(BRect(40, 20, 59, 39));
	view->PopState();
	wait_for_client(view);
	check(name, sFilledAt, view->Window()->Frame().LeftTop() + kViewOffset
		+ transform.Apply(BPoint(40, 20)), 0.01);
}


//!	Draws all kinds of shapes outside of the window, and returns how many.
static int32
draw_shapes(BView* view)
{
	const BRect rect(300, 300, 339, 339);
	const BPoint center(320, 320);
	BPoint points[] = { BPoint(300, 300), BPoint(339, 300), BPoint(339, 339),
		BPoint(300, 339) };
	BShape shape;
	shape.MoveTo(points[0]);
	shape.LineTo(points[1]);
	shape.LineTo(points[2]);
	shape.Close();
	BGradientLinear gradient(points[0], points[2]);
	gradient.AddColor(make_color(255, 0, 0), 0);
	gradient.AddColor(make_color(0, 0, 255), 255);

	view->InvertRect(rect);
	view->StrokeArc(center, 15, 15, 0, 90);
	view->FillArc(center, 15, 15, 0, 90);
	view->FillArc(center, 15, 15, 0, 90, gradient);
	view->StrokeBezier(points);
	view->FillBezier(points);
	view->FillBezier(points, gradient);
	view->StrokeEllipse(rect);
	view->FillEllipse(rect);
	view->FillEllipse(rect, gradient);
	view->StrokePolygon(points, 4);
	view->FillPolygon(points, 4);
	view->FillPolygon(points, 4, gradient);
	view->StrokeRoundRect(rect, 5, 5);
	view->FillRoundRect(rect, 5, 5);
	view->FillRoundRect(rect, 5, 5, gradient);
	view->MovePenTo(0, 0);
	view->StrokeShape(&shape);
	view->FillShape(&shape);
	view->FillShape(&shape, gradient);
	view->StrokeTriangle(points[0], points[1], points[2]);
	view->FillTriangle(points[0], points[1], points[2]);
	view->FillTriangle(points[0], points[1], points[2], gradient);
	view->StrokeLine(points[0], points[2]);
	view->StrokeLine(points[0], points[2], gradient);
	view->StrokeRect(rect, gradient);
	view->FillRect(rect);
	view->FillRect(rect, gradient);
	return 27;
}


static void
check_count(const char* name, int32 count, int32 expected)
{
	printf("%s: %s: %d of %d\n", count == expected ? "ok" : "WRONG", name,
		(int)count, (int)expected);
	sFailed |= count != expected;
}


//!	The bounds that app_server checks don't include the transformation.
static void
check_transformed_bounds(BView* view, const BBitmap* bitmap)
{
	wait_for_client(view);
	sDrawn = 0;
	draw_shapes(view);
	wait_for_client(view);
	check_count("shapes outside", sDrawn - 1, 0);
		// the other one is from wait_for_client()

	BAffineTransform transform;
	transform.TranslateBy(-290, -290);
	view->PushState();
	view->SetTransform(transform);
	sDrawn = 0;
	const int32 count = draw_shapes(view);
	view->PopState();
	wait_for_client(view);
	check_count("shapes moved into the view", sDrawn - 1, count);

	// Partly outside without the transformation: all of it has to be sent.
	const BRect rect(-40, 0, 39, 39);
	const BRect expected = rect.OffsetByCopy(view->Window()->Frame().LeftTop()
		+ kViewOffset);
	BRegion region(BRect(-40, 0, -21, 39));
	region.Include(BRect(0, 0, 39, 39));
	BGradientLinear gradient(rect.LeftTop(), rect.RightBottom());
	gradient.AddColor(make_color(255, 0, 0), 0);
	gradient.AddColor(make_color(0, 0, 255), 255);
	const char* const names[] = { "bitmap", "region", "region with a gradient" };
	transform = BAffineTransform();
	transform.TranslateBy(50, 0);
	for (int32 i = 0; i < 3; i++) {
		sDrawnRect = BRect();
		view->PushState();
		view->SetTransform(transform);
		if (i == 0)
			view->DrawBitmap(bitmap, rect);
		else if (i == 1)
			view->FillRegion(&region);
		else
			view->FillRegion(&region, gradient);
		view->PopState();
		wait_for_client(view);
		printf("%s: transformed %s: x from %g to %g, expected %g to %g\n",
			sDrawnRect == expected ? "ok" : "WRONG", names[i], sDrawnRect.left,
			sDrawnRect.right, expected.left, expected.right);
		sFailed |= sDrawnRect != expected;
	}
}


static uint32
tile_pixel(int32 x, int32 y)
{
	return 0xff000000 | (x % kTileSize) << 8 | (y % kTileSize + 1);
}


static void
check_tiles(BView* view, const BBitmap* bitmap, const char* name, BRect rect,
	BPoint phase, const BRegion* clipping)
{
	memset(sScreen, 0, sizeof(sScreen));
	BRegion* region = const_cast<BRegion*>(clipping);
	view->ConstrainClippingRegion(region);
	view->DrawTiledBitmap(bitmap, rect, phase);
	view->ConstrainClippingRegion(NULL);
	wait_for_client(view);

	const BPoint origin = view->Window()->Frame().LeftTop() + kViewOffset;
	int32 wrong = 0, total = 0;
	for (int32 y = 0; y <= view->Bounds().IntegerHeight(); y++) {
		for (int32 x = 0; x <= view->Bounds().IntegerWidth(); x++) {
			uint32 expected = 0;
			if (rect.Contains(BPoint(x, y))
				&& (region == NULL || region->Contains(x, y))) {
				expected = tile_pixel((int32)(x - rect.left + phase.x),
					(int32)(y - rect.top + phase.y));
				total++;
			}
			if (sScreen[(int32)origin.y + y][(int32)origin.x + x] != expected)
				wrong++;
		}
	}
	printf("%s: %s: %d pixels wrong, %d expected\n", wrong == 0 ? "ok" : "WRONG",
		name, (int)wrong, (int)total);
	sFailed |= wrong != 0;
}


int
main()
{
	setenv("TARGET_SCREEN", kPort, 1);
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));
	resume_thread(spawn_thread(client, "client", B_NORMAL_PRIORITY, NULL));

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-RemoteEngineTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot open a remote desktop");
	sServer = BPrivate::AppServerLink().TargetTeam();
	acquire_sem(sWelcome);

	// Without a border, as a decorator would change the state of the engine.
	BWindow* window = new BWindow(BRect(100, 100, 299, 249), "remote engine",
		B_NO_BORDER_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, B_AVOID_FOCUS);
	BView* view = new BView(window->Bounds().InsetByCopy(20, 30), "view",
		B_FOLLOW_NONE, B_WILL_DRAW);
	window->AddChild(view);
	window->Show();
	wait_for_update(view);

	window->Lock();
	check_transform(view, "transformed rect");
	window->MoveTo(150, 130);
	check_transform(view, "the same in the moved window");

	BBitmap bitmap(BRect(0, 0, kTileSize - 1, kTileSize - 1), B_RGB32);
	for (int32 y = 0; y < kTileSize; y++) {
		for (int32 x = 0; x < kTileSize; x++) {
			((uint32*)((uint8*)bitmap.Bits() + y * bitmap.BytesPerRow()))[x]
				= tile_pixel(x, y);
		}
	}
	check_transformed_bounds(view, &bitmap);

	BRegion clipping(BRect(10, 10, 49, 29));
	clipping.Include(BRect(30, 30, 79, 69));
	const BRect large(5, 5, 104, 74);
	const BPoint phase(5, 3);
	check_tiles(view, &bitmap, "tiles", large, BPoint(0, 0), NULL);
	check_tiles(view, &bitmap, "tiles with a phase", large, phase, NULL);
	check_tiles(view, &bitmap, "tiles, clipped", large, BPoint(0, 0), &clipping);
	check_tiles(view, &bitmap, "tiles with a phase, clipped", large, phase,
		&clipping);
	check_tiles(view, &bitmap, "part of a tile", BRect(5, 5, 14, 12), phase, NULL);
	check_tiles(view, &bitmap, "part of a tile, clipped", BRect(5, 5, 14, 12),
		phase, &clipping);

	// A remote desktop must return the same pen locations while recording.
	BFont font(be_plain_font);
	font.SetSize(40);
	const float width = font.StringWidth("W");
	const BPoint locations[] = { BPoint(10, 20), BPoint(30, 50) };
	BPicture picture;
	view->BeginPicture(&picture);
	view->SetFont(&font);
	view->DrawString("WW", locations, 2);
	check("recorded string with locations", view->PenLocation(),
		locations[1] + BPoint(width, 0), 1.5);
	font.SetRotation(90);
	view->SetFont(&font);
	view->DrawString("W", BPoint(50, 80));
	check("recorded rotated string", view->PenLocation(), BPoint(50, 80 - width),
		1.5);
	view->EndPicture();

	window->Quit();
	finish(sFailed ? kFailed : kPassed, "all checks are done");
}
