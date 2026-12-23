/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that what BView answers about its drawing state from the client
	side matches what app_server has, across nested PushState()/PopState().

	Two views in one offscreen bitmap get the same random sequence of state
	changes. The first answers from what it keeps itself. The second is made
	to forget that before each question, so that it asks app_server. After
	every step their answers must agree.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <View.h>

#include <ViewPrivate.h>


static int sSteps = 2000;
static const int kMaxDepth = 12;

static uint32 sRandom = 1;
static int sFailures = 0;


static uint32
next_random()
{
	// xorshift: the same sequence on every run and platform
	sRandom ^= sRandom << 13;
	sRandom ^= sRandom >> 17;
	sRandom ^= sRandom << 5;
	return sRandom;
}


static bool
nearly_equal(double a, double b)
{
	// app_server and libbe do the same float math, but the compiler may fuse
	// it differently on each side.
	double magnitude = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
	return fabs(a - b) <= 1e-4 * (magnitude > 1 ? magnitude : 1);
}


static void
check(bool ok, int step, const char* what)
{
	if (ok)
		return;
	if (sFailures++ < 20)
		fprintf(stderr, "step %d: %s differs from app_server\n", step, what);
}


static void
compare_transforms(int step, const char* what, const BAffineTransform& client,
	const BAffineTransform& server)
{
	check(nearly_equal(client.sx, server.sx)
		&& nearly_equal(client.shy, server.shy)
		&& nearly_equal(client.shx, server.shx)
		&& nearly_equal(client.sy, server.sy)
		&& nearly_equal(client.tx, server.tx)
		&& nearly_equal(client.ty, server.ty), step, what);
}


static void
compare(int step, BView* client, BView* server)
{
	static const struct {
		coordinate_space	basis;
		const char*			name;
	} kBases[] = {
		{ B_VIEW_COORDINATES, "TransformTo(B_VIEW_COORDINATES)" },
		{ B_PREVIOUS_STATE_COORDINATES,
			"TransformTo(B_PREVIOUS_STATE_COORDINATES)" },
		{ B_PARENT_VIEW_DRAW_COORDINATES,
			"TransformTo(B_PARENT_VIEW_DRAW_COORDINATES)" },
		{ B_WINDOW_COORDINATES, "TransformTo(B_WINDOW_COORDINATES)" },
	};

	for (size_t i = 0; i < sizeof(kBases) / sizeof(kBases[0]); i++) {
		BView::Private(server).ForgetState();
		compare_transforms(step, kBases[i].name,
			client->TransformTo(kBases[i].basis),
			server->TransformTo(kBases[i].basis));
	}

	BView::Private(server).ForgetState();
	compare_transforms(step, "Transform()", client->Transform(),
		server->Transform());
	check(nearly_equal(client->Scale(), server->Scale()), step, "Scale()");
	BPoint clientOrigin = client->Origin();
	BPoint serverOrigin = server->Origin();
	check(nearly_equal(clientOrigin.x, serverOrigin.x)
		&& nearly_equal(clientOrigin.y, serverOrigin.y), step, "Origin()");
	check(client->HighColor() == server->HighColor(), step, "HighColor()");
	check(client->PenSize() == server->PenSize(), step, "PenSize()");
	check(client->PenLocation() == server->PenLocation(), step,
		"PenLocation()");
	check(client->DrawingMode() == server->DrawingMode(), step,
		"DrawingMode()");
		// Not the font: app_server answers with its size times the scale.
}


int
main(int argc, char** argv)
{
	if (argc > 1)
		sSteps = atoi(argv[1]);

	BApplication app("application/x-vnd.Renku-ViewStateTest");

	BBitmap bitmap(BRect(0, 0, 63, 63), B_RGBA32, true);
	BView* parent = new BView(bitmap.Bounds(), "parent", 0, 0);
	BView* views[2];
	for (int i = 0; i < 2; i++)
		views[i] = new BView(BRect(5, 7, 50, 40), "view", 0, 0);

	bitmap.Lock();
	bitmap.AddChild(parent);
	for (int i = 0; i < 2; i++)
		parent->AddChild(views[i]);

	int depth = 0;
	for (int step = 0; step < sSteps; step++) {
		uint32 operation = next_random() % 13;
		uint32 a = next_random();
		uint32 b = next_random();

		for (int i = 0; i < 2; i++) {
			BView* view = views[i];
			switch (operation) {
				case 0:
				case 1:
					if (depth < kMaxDepth)
						view->PushState();
					break;
				case 2:
				case 3:
					if (depth > 0)
						view->PopState();
					break;
				case 4:
					view->SetOrigin((int)(a % 21) - 10, (int)(b % 21) - 10);
					break;
				case 5:
					view->SetScale(0.5f + (a % 4) * 0.25f);
					break;
				case 6:
				{
					BAffineTransform transform;
					transform.TranslateBy((int)(a % 9) - 4, (int)(b % 9) - 4);
					if ((a & 0x100) != 0)
						transform.ScaleBy(1.5);
					if ((b & 0x300) == 0)
						transform.RotateBy(0.25);
					view->SetTransform(transform);
					break;
				}
				case 7:
					view->TranslateBy((int)(a % 5) - 2, (int)(b % 5) - 2);
					break;
				case 8:
					view->SetHighColor(a & 0xff, b & 0xff, 0);
					view->SetPenSize(1 + a % 4);
					view->SetDrawingMode(
						(a & 0x100) != 0 ? B_OP_OVER : B_OP_COPY);
					break;
				case 9:
					view->MovePenTo(a % 30, b % 30);
					view->StrokeLine(BPoint(b % 30, a % 30));
					break;
				case 10:
					view->ScrollTo(a % 5, b % 5);
					break;
				case 12:
				{
					// state changes while recording a picture
					view->BeginPicture(new BPicture);
					view->PushState();
					view->SetScale(0.5f + (a % 4) * 0.25f);
					view->SetOrigin((int)(b % 9) - 4, 0);
					view->StrokeLine(BPoint(a % 30, b % 30));
					view->PopState();
					delete view->EndPicture();
					break;
				}
				case 11:
					if ((a & 0xf) != 0)
						break;
					// detach and attach again, possibly with states pushed
					view->RemoveSelf();
					parent->AddChild(view);
					break;
			}
		}

		if ((operation == 0 || operation == 1) && depth < kMaxDepth)
			depth++;
		else if ((operation == 2 || operation == 3) && depth > 0)
			depth--;
		else if (operation == 11 && (a & 0xf) == 0)
			depth = 0;

		compare(step, views[0], views[1]);
	}

	while (depth-- > 0) {
		for (int i = 0; i < 2; i++)
			views[i]->PopState();
	}
	parent->Sync();
	bitmap.Unlock();

	if (sFailures != 0) {
		printf("ViewStateTest: %d differences in %d steps: FAILED\n",
			sFailures, sSteps);
		return 1;
	}
	printf("ViewStateTest: %d steps, client and app_server agree: PASSED\n",
		sSteps);
	return 0;
}
