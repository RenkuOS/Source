/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file gradient_focus_test.cpp
	\brief Tests that app_server honors the focal point of BGradientRadialFocus.

	The first color has to be at the focal point, the last one at the circle,
	and the colors in between by the distance on the line from one to the other.
	The gradients go from black to white, so the gray of a pixel is its position
	in the gradient. It is compared with one calculated from the intersection
	of that line and the circle.

	Everything is drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <GradientRadialFocus.h>
#include <Picture.h>
#include <View.h>


struct focus_check {
	const char*	name;
	BPoint		focal;
	float		radius;
	bool		transformed;
	bool		picture;
};

static const BPoint kCenter(60, 70);

static const focus_check kChecks[] = {
	{ "focus at the center", BPoint(60, 70), 50, false, false },
	{ "focus to the right", BPoint(90, 70), 50, false, false },
	{ "focus above", BPoint(60, 45), 50, false, false },
	{ "focus to the lower left", BPoint(40, 100), 50, false, false },
	{ "focus on the circle", BPoint(90, 110), 50, false, false },
	{ "focus outside of the circle", BPoint(160, 45), 50, false, false },
	{ "focus very far away", BPoint(-1e30, 70), 50, false, false },
	{ "translated, rotated and scaled view", BPoint(40, 100), 50, true, false },
	{ "picture", BPoint(40, 100), 50, false, true },
	{ "radius 0", BPoint(90, 70), 0, false, false }
};

static const BPoint kPictureOffset(12, -9);

// Of 255. The color table and the index into it are rounded.
static const int kTolerance = 3;

// app_server rounds positions to 1/16 pixel, which makes a difference where the
// circle is close to the focal point.
static const double kPositionError = 1.0 / 16;

static const BRect kBounds(0, 0, 127, 127);


/*!	The position in the gradient, from 0 at \a focalX, \a focalY to 1 at the
	circle and beyond. All coordinates are relative to its center.
*/
static double
gradient_position(double x, double y, double focalX, double focalY,
	double radius)
{
	const double distance = hypot(x - focalX, y - focalY);
	if (distance == 0)
		return 0;
	if (radius == 0)
		return 1;

	// the direction from the focal point, and the nearest point to the center
	// on that line
	const double directionX = (x - focalX) / distance;
	const double directionY = (y - focalY) / distance;
	const double toNearest = -(focalX * directionX + focalY * directionY);
	const double nearestX = focalX + toNearest * directionX;
	const double nearestY = focalY + toNearest * directionY;
	const double toCircle = toNearest + sqrt(radius * radius
		- nearestX * nearestX - nearestY * nearestY);
	return min_c(distance / toCircle, 1);
}


static bool
run_check(const focus_check& check)
{
	BBitmap bitmap(kBounds, B_RGBA32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock()) {
		printf("CANNOT RUN: no bitmap\n");
		exit(2);
	}
	memset(bitmap.Bits(), 0, bitmap.BitsLength());
	BView* view = new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(view);

	BGradientRadialFocus gradient(kCenter, check.radius, check.focal);
	gradient.AddColor(make_color(0, 0, 0), 0);
	gradient.AddColor(make_color(255, 255, 255), 255);

	BAffineTransform transform;
	if (check.transformed) {
		transform.ScaleBy(1.25);
		transform.RotateBy(0.5);
		transform.TranslateBy(25, -50);
	}

	// larger than the view, also with the transform or the offset
	const BRect rect(-300, -300, 400, 400);
	if (check.picture) {
		view->BeginPicture(new BPicture);
		view->FillRect(rect, gradient);
		BPicture* picture = view->EndPicture();
		view->DrawPicture(picture, kPictureOffset);
		view->Sync();
		delete picture;
		transform.TranslateBy(kPictureOffset.x, kPictureOffset.y);
	} else {
		view->SetTransform(transform);
		view->FillRect(rect, gradient);
		view->Sync();
	}
	bitmap.Unlock();

	// A focal point outside of the circle is moved to 99 % of the radius.
	double focalX = check.focal.x - kCenter.x;
	double focalY = check.focal.y - kCenter.y;
	const double focalDistance = hypot(focalX, focalY);
	if (focalDistance > check.radius * 0.99) {
		focalX *= check.radius * 0.99 / focalDistance;
		focalY *= check.radius * 0.99 / focalDistance;
	}

	int32 wrong = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			double pointX = x + 0.5;
			double pointY = y + 0.5;
			transform.ApplyInverse(&pointX, &pointY);
			pointX -= kCenter.x;
			pointY -= kCenter.y;

			// the least and the greatest position nearby
			double least = 1;
			double greatest = 0;
			for (int32 i = 0; i < 9; i++) {
				const double position = gradient_position(
					pointX + (i % 3 - 1) * kPositionError,
					pointY + (i / 3 - 1) * kPositionError, focalX, focalY,
					check.radius);
				least = min_c(least, position);
				greatest = max_c(greatest, position);
			}
			if (fabs(pointX - focalX) <= kPositionError
				&& fabs(pointY - focalY) <= kPositionError) {
				least = 0;
			}

			const uint8* pixel = (const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow() + x * 4;
			if (pixel[0] == pixel[1] && pixel[0] == pixel[2]
				&& pixel[0] >= least * 255 - kTolerance
				&& pixel[0] <= greatest * 255 + kTolerance) {
				continue;
			}
			if (wrong++ == 0) {
				printf("  pixel %d, %d is %d %d %d, expected %.0f to %.0f\n",
					(int)x, (int)y, pixel[2], pixel[1], pixel[0], least * 255,
					greatest * 255);
			}
		}
	}

	printf("%s: %s, %d pixels wrong\n", wrong == 0 ? "PASS" : "FAIL",
		check.name, (int)wrong);
	fflush(stdout);
	return wrong == 0;
}


int
main()
{
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-GradientFocusTest", &status);
	if (status != B_OK) {
		printf("CANNOT RUN: no connection: %s\n", strerror(status));
		return 2;
	}

	const int32 count = sizeof(kChecks) / sizeof(kChecks[0]);
	int32 failed = 0;
	for (int32 i = 0; i < count; i++) {
		if (!run_check(kChecks[i]))
			failed++;
	}
	printf("%s: %d of %d checks failed\n", failed == 0 ? "PASS" : "FAIL",
		(int)failed, (int)count);
	return failed == 0 ? 0 : 1;
}
