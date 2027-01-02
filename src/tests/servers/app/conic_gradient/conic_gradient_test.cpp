/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file conic_gradient_test.cpp
	\brief Tests how app_server draws BGradientConic.

	The colors have to make one full turn around the center, counterclockwise
	from the angle of the gradient, which is in degrees like those of arcs. The
	gradients go from black to white, so the gray of a pixel is its position in
	the gradient.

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
#include <GradientConic.h>
#include <Picture.h>
#include <View.h>


struct conic_check {
	const char*	name;
	float		angle;
	double		scaleX;
	double		scaleY;
	double		rotation;
	bool		picture;
};

static const conic_check kChecks[] = {
	{ "angle 0", 0, 1, 1, 0, false },
	{ "angle 90", 90, 1, 1, 0, false },
	{ "angle 200", 200, 1, 1, 0, false },
	{ "angle -30", -30, 1, 1, 0, false },
	{ "angle 400", 400, 1, 1, 0, false },
	{ "scaled and rotated view", 30, 1.5, 1.5, 0.5, false },
	{ "mirrored view", 30, -1, 1, 0, false },
	{ "mirrored, scaled and rotated view", 30, 0.5, -0.5, 2, false },
	{ "view scaled a lot", 30, 100, 100, 0.5, false },
	{ "picture", 30, 1, 1, 0, true }
};

static const BRect kBounds(0, 0, 127, 127);

// where the center appears in the bitmap
static const BPoint kCenter(60, 70);

// Of 255. The color table and the index into it are rounded.
static const double kTolerance = 3;

// app_server rounds positions to 1/16 pixel, which makes a difference close to
// the center.
static const double kPositionError = 0.1;


static bool
run_check(const conic_check& check)
{
	BBitmap bitmap(kBounds, B_RGBA32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock()) {
		printf("CANNOT RUN: no bitmap\n");
		exit(2);
	}
	memset(bitmap.Bits(), 0, bitmap.BitsLength());
	BView* view = new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap.AddChild(view);

	BGradientConic gradient(B_ORIGIN, check.angle);
	gradient.AddColor(make_color(0, 0, 0), 0);
	gradient.AddColor(make_color(255, 255, 255), 255);

	BAffineTransform transform;
	transform.ScaleBy(check.scaleX, check.scaleY);
	transform.RotateBy(check.rotation);
	transform.TranslateBy(kCenter);

	const BRect rect(-400, -400, 400, 400);
	if (check.picture) {
		view->BeginPicture(new BPicture);
		view->FillRect(rect, gradient);
		BPicture* picture = view->EndPicture();
		view->DrawPicture(picture, kCenter);
		view->Sync();
		delete picture;
	} else {
		view->SetTransform(transform);
		view->FillRect(rect, gradient);
		view->Sync();
	}
	bitmap.Unlock();

	int32 wrong = 0;
	for (int32 y = 0; y <= (int32)kBounds.bottom; y++) {
		for (int32 x = 0; x <= (int32)kBounds.right; x++) {
			const double distance = hypot(x + 0.5 - kCenter.x,
				y + 0.5 - kCenter.y);
			double pointX = x + 0.5;
			double pointY = y + 0.5;
			transform.ApplyInverse(&pointX, &pointY);

			// y points down
			double expected = (atan2(-pointY, pointX) * 180 / M_PI
				- check.angle) / 360;
			expected = (expected - floor(expected)) * 255;

			const uint8* pixel = (const uint8*)bitmap.Bits()
				+ y * bitmap.BytesPerRow() + x * 4;
			// The last color is next to the first one.
			double difference = fabs(pixel[0] - expected);
			difference = min_c(difference, 255 - difference);
			if (pixel[0] == pixel[1] && pixel[0] == pixel[2]
				&& difference <= kTolerance
					+ 255 * kPositionError / (2 * M_PI * distance)) {
				continue;
			}
			if (wrong++ == 0) {
				printf("  pixel %d, %d is %d %d %d, expected %.0f\n", (int)x,
					(int)y, pixel[2], pixel[1], pixel[0], expected);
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
	BApplication app("application/x-vnd.Renku-ConicGradientTest", &status);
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
