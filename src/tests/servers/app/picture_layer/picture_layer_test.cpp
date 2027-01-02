/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Checks layers that are recorded in a BPicture.

	Every case draws into one bitmap by way of a picture and into another one
	without it. Both must look the same. Some cases begin and end pictures and
	layers in the wrong order, which app_server must survive.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <View.h>


typedef void (*draw_function)(BView* view, bool picture);

static const BRect kBounds(0, 0, 99, 79);
static const BRect kFirst(10, 10, 49, 49);
static const BRect kSecond(30, 30, 69, 69);
static const BRect kThird(60, 5, 89, 39);


static status_t
watchdog(void*)
{
	// A call to app_server never returns if it has crashed.
	snooze(30000000);
	printf("FAIL: not done within 30 s, app_server might have crashed\n");
	fflush(stdout);
	_exit(1);
	return B_OK;
}


static void
fill(BView* view, BRect rect, uint8 red, uint8 green, uint8 blue)
{
	view->SetHighColor(red, green, blue);
	view->FillRect(rect);
}


//!	A half transparent layer, and a rect after it that is not transparent.
static void
draw_layer(BView* view)
{
	view->BeginLayer(128);
	fill(view, kFirst, 0, 0, 0);
	fill(view, kSecond, 200, 0, 0);
	view->EndLayer();
	fill(view, kThird, 0, 0, 200);
}


static void
layer(BView* view, bool picture)
{
	BPicture recorded;
	if (picture)
		view->BeginPicture(&recorded);
	draw_layer(view);
	if (picture) {
		view->EndPicture();
		view->DrawPicture(&recorded, B_ORIGIN);
	}
}


static void
drawn_twice(BView* view, bool picture)
{
	BPicture recorded;
	if (picture) {
		view->BeginPicture(&recorded);
		draw_layer(view);
		view->EndPicture();
		view->DrawPicture(&recorded, B_ORIGIN);
		view->DrawPicture(&recorded, B_ORIGIN);
	} else {
		draw_layer(view);
		draw_layer(view);
	}
}


static void
layer_in_layer(BView* view, bool picture)
{
	BPicture recorded;
	if (picture)
		view->BeginPicture(&recorded);
	view->BeginLayer(128);
	fill(view, kFirst, 0, 0, 0);
	view->BeginLayer(100);
	fill(view, kSecond, 0, 200, 0);
	view->EndLayer();
	fill(view, kThird, 0, 0, 200);
	view->EndLayer();
	if (picture) {
		view->EndPicture();
		view->DrawPicture(&recorded, B_ORIGIN);
	}
}


static void
picture_in_layer(BView* view, bool picture)
{
	BPicture inner;
	BPicture outer;
	if (picture)
		view->BeginPicture(&outer);
	view->BeginLayer(128);
	if (picture) {
		view->BeginPicture(&inner);
		draw_layer(view);
		view->EndPicture();
		view->DrawPicture(&inner, B_ORIGIN);
	} else
		draw_layer(view);
	view->EndLayer();
	if (picture) {
		view->EndPicture();
		view->DrawPicture(&outer, B_ORIGIN);
	}
}


static void
fill_triangle(BView* view)
{
	const BPoint points[] = { BPoint(10, 10), BPoint(85, 31), BPoint(37, 72) };
	view->SetHighColor(200, 100, 40);
	view->FillPolygon(points, 3);
}


/*!	A picture in an opaque layer, with or without a picture around it. The
	picture sets its drawing mode, which must not turn the smooth edges black.
*/
static void
smooth_edges(BView* view, bool picture, drawing_mode mode, bool outer)
{
	BPicture inner;
	BPicture recorded;
	if (!picture) {
		// Compare with a layer: they don't have LCD smoothing.
		view->BeginLayer(255);
		fill_triangle(view);
		view->EndLayer();
		return;
	}

	view->SetDrawingMode(mode);
	view->BeginPicture(&inner);
	fill_triangle(view);
	view->EndPicture();
	if (outer)
		view->BeginPicture(&recorded);
	view->BeginLayer(255);
	view->DrawPicture(&inner, B_ORIGIN);
	view->EndLayer();
	if (outer) {
		view->EndPicture();
		view->DrawPicture(&recorded, B_ORIGIN);
	}
}


static void
smooth_copy(BView* view, bool picture)
{
	smooth_edges(view, picture, B_OP_COPY, false);
}


static void
smooth_copy_in_picture(BView* view, bool picture)
{
	smooth_edges(view, picture, B_OP_COPY, true);
}


static void
smooth_over_in_picture(BView* view, bool picture)
{
	smooth_edges(view, picture, B_OP_OVER, true);
}


static void
picture_in_picture(BView* view, bool picture)
{
	if (!picture) {
		draw_layer(view);
		return;
	}

	BPicture* inner = new BPicture;
	BPicture outer;
	view->BeginPicture(inner);
	draw_layer(view);
	view->EndPicture();
	view->BeginPicture(&outer);
	view->DrawPicture(inner, B_ORIGIN);
	view->EndPicture();
	view->Sync();
	delete inner;
	view->DrawPicture(&outer, B_ORIGIN);
}


static void
cloned(BView* view, bool picture)
{
	if (!picture) {
		layer_in_layer(view, false);
		return;
	}

	BPicture* recorded = new BPicture;
	view->BeginPicture(recorded);
	layer_in_layer(view, false);
	view->EndPicture();
	BPicture clone(*recorded);
	delete recorded;
	view->DrawPicture(&clone, B_ORIGIN);
}


static void
flattened(BView* view, bool picture)
{
	if (!picture) {
		layer_in_layer(view, false);
		return;
	}

	BPicture* recorded = new BPicture;
	view->BeginPicture(recorded);
	layer_in_layer(view, false);
	view->EndPicture();
	BMallocIO data;
	if (recorded->Flatten(&data) != B_OK)
		printf("can't flatten the picture\n");
	delete recorded;
	data.Seek(0, SEEK_SET);
	BPicture restored;
	if (restored.Unflatten(&data) != B_OK)
		printf("can't unflatten the picture\n");
	view->DrawPicture(&restored, B_ORIGIN);
}


static void
appended(BView* view, bool picture)
{
	BPicture recorded;
	if (picture) {
		view->BeginPicture(&recorded);
		fill(view, kSecond, 0, 200, 0);
		view->EndPicture();
		view->AppendToPicture(&recorded);
	} else
		fill(view, kSecond, 0, 200, 0);
	draw_layer(view);
	if (picture) {
		view->EndPicture();
		view->DrawPicture(&recorded, B_ORIGIN);
	}
}


static void
moved_and_scaled(BView* view, bool picture)
{
	BPicture recorded;
	if (picture) {
		view->BeginPicture(&recorded);
		draw_layer(view);
		view->EndPicture();
	}
	view->PushState();
	view->SetOrigin(5, 3);
	view->SetScale(0.5);
	if (picture)
		view->DrawPicture(&recorded, B_ORIGIN);
	else
		draw_layer(view);
	view->PopState();
}


//!	The drawing mode set in a layer stays in effect after it.
static void
drawing_mode_set(BView* view, bool picture)
{
	BPicture recorded;
	if (picture)
		view->BeginPicture(&recorded);
	view->BeginLayer(128);
	view->SetDrawingMode(B_OP_INVERT);
	fill(view, kFirst, 0, 0, 0);
	view->EndLayer();
	fill(view, kThird, 0, 0, 200);
	if (picture) {
		view->EndPicture();
		view->SetDrawingMode(B_OP_COPY);
		view->DrawPicture(&recorded, B_ORIGIN);
	}
}


//!	EndPicture() also ends the layers that were begun in the picture.
static void
layers_not_ended(BView* view, bool picture)
{
	BPicture recorded;
	if (picture)
		view->BeginPicture(&recorded);
	view->BeginLayer(128);
	fill(view, kFirst, 0, 0, 0);
	view->BeginLayer(100);
	fill(view, kSecond, 0, 200, 0);
	if (picture) {
		view->EndPicture();
		view->DrawPicture(&recorded, B_ORIGIN);
	} else {
		view->EndLayer();
		view->EndLayer();
	}
	fill(view, kThird, 0, 0, 200);
}


static void
end_without_begin(BView* view, bool picture)
{
	BPicture recorded;
	if (picture) {
		view->BeginPicture(&recorded);
		view->EndLayer();
	}
	draw_layer(view);
	if (picture) {
		view->EndLayer();
		view->EndPicture();
		view->EndLayer();
		view->DrawPicture(&recorded, B_ORIGIN);
	}
}


//!	Ends a layer while a picture is recorded that was begun in it.
static void
ended_too_early(BView* view, bool picture)
{
	if (!picture) {
		layer_in_layer(view, false);
		return;
	}

	BPicture outer;
	BPicture inner;
	view->BeginPicture(&outer);
	view->BeginLayer(128);
	fill(view, kFirst, 0, 0, 0);
	view->BeginPicture(&inner);
	view->EndLayer();
	view->BeginLayer(100);
	fill(view, kSecond, 0, 200, 0);
	view->EndLayer();
	view->EndPicture();
	view->DrawPicture(&inner, B_ORIGIN);
	fill(view, kThird, 0, 0, 200);
	view->EndLayer();
	view->EndPicture();
	view->DrawPicture(&outer, B_ORIGIN);
}


//!	Deletes a view that is still recording layers and pictures.
static void
never_ended(BView* view, bool picture)
{
	if (picture) {
		BView* child = new BView(kBounds, "child", B_FOLLOW_NONE, B_WILL_DRAW);
		child->SetViewColor(B_TRANSPARENT_COLOR);
		view->AddChild(child);
		BPicture* pictures = new BPicture[50];
		for (int32 i = 0; i < 50; i++) {
			child->BeginPicture(&pictures[i]);
			child->BeginLayer(128);
			child->FillRect(kFirst);
			child->BeginLayer(128);
		}
		child->Sync();
		child->RemoveSelf();
		delete child;
		delete[] pictures;
	}
	draw_layer(view);
}


static const struct {
	const char*		name;
	draw_function	draw;
} kCases[] = {
	{ "layer in a picture", &layer },
	{ "picture drawn twice", &drawn_twice },
	{ "layer in a layer", &layer_in_layer },
	{ "picture in a layer", &picture_in_layer },
	{ "smooth edges, B_OP_COPY in an opaque layer", &smooth_copy },
	{ "the same in a picture", &smooth_copy_in_picture },
	{ "the same with B_OP_OVER", &smooth_over_in_picture },
	{ "picture in a picture", &picture_in_picture },
	{ "copy of a picture", &cloned },
	{ "flattened picture", &flattened },
	{ "appended to a picture", &appended },
	{ "moved and scaled", &moved_and_scaled },
	{ "drawing mode set in a layer", &drawing_mode_set },
	{ "layers not ended", &layers_not_ended },
	{ "layer ended without begin", &end_without_begin },
	{ "layer ended too early", &ended_too_early },
	{ "layers and pictures never ended", &never_ended }
};
static const int32 kCaseCount = sizeof(kCases) / sizeof(kCases[0]);


static BBitmap*
draw(draw_function function, bool picture)
{
	BBitmap* bitmap = new BBitmap(kBounds, B_RGB32, true);
	if (bitmap->InitCheck() != B_OK || !bitmap->Lock()) {
		printf("CANNOT RUN: can't create a bitmap\n");
		exit(2);
	}
	memset(bitmap->Bits(), 0xff, bitmap->BitsLength());
	BView* view = new BView(kBounds, "test", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap->AddChild(view);
	function(view, picture);
	view->Sync();
	bitmap->Unlock();
	return bitmap;
}


int
main()
{
	setbuf(stdout, NULL);
	BApplication app("application/x-vnd.RenkuOS-picture_layer_test");

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK) {
		printf("CANNOT RUN: can't watch app_server\n");
		return 2;
	}

	// Is the layer there at all, without a picture?
	BBitmap* bitmap = draw(&layer, false);
	const uint8 gray = *((uint8*)bitmap->Bits() + 20 * bitmap->BytesPerRow()
		+ 20 * 4);
	delete bitmap;
	if (abs(gray - 127) > 3) {
		printf("CANNOT RUN: a layer without a picture is wrong, %d\n", gray);
		return 2;
	}

	int failures = 0;
	for (int32 i = 0; i < kCaseCount; i++) {
		BBitmap* expected = draw(kCases[i].draw, false);
		BBitmap* drawn = draw(kCases[i].draw, true);
		const uint8* first = (const uint8*)expected->Bits();
		const uint8* second = (const uint8*)drawn->Bits();
		int different = 0;
		int most = 0;
		for (int32 k = 0; k < (int32)expected->BitsLength(); k += 4) {
			int difference = 0;
			for (int32 c = 0; c < 3; c++) {
				difference = max_c(difference,
					abs(first[k + c] - second[k + c]));
			}
			if (difference > 2)
				different++;
			most = max_c(most, difference);
		}
		if (different > 0) {
			failures++;
			printf("%s: %d pixels differ, by up to %d\n", kCases[i].name,
				different, most);
		}
		delete expected;
		delete drawn;
	}

	printf("%s: %d of %d cases failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, (int)kCaseCount);
	return failures == 0 ? 0 : 1;
}
