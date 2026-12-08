/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Times full-size FillRect() and unscaled DrawBitmap() calls in B_OP_ALPHA
	with B_ALPHA_OVERLAY and B_ALPHA_COMPOSITE into an offscreen B_RGBA32
	bitmap. Usage: AlphaCompositeBenchmark [width height iterations]
*/


#include <stdio.h>
#include <stdlib.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <View.h>


static BBitmap*
make_source(BRect bounds, bool mixed)
{
	BBitmap* bitmap = new BBitmap(bounds, B_RGBA32);
	uint8* bits = (uint8*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength(); i += 4) {
		bits[i + 0] = (uint8)i;
		bits[i + 1] = (uint8)(i >> 8);
		bits[i + 2] = (uint8)(i >> 16);
		// mixed: like an anti-aliased image, mostly opaque or transparent
		uint32 pixel = i / 4;
		uint8 alpha = 255;
		if (mixed) {
			uint32 pick = (pixel * 2654435761u) >> 28;
			alpha = pick < 10 ? 255 : pick < 14 ? 0 : (uint8)(pixel * 37);
		}
		bits[i + 3] = alpha;
	}
	return bitmap;
}


static void
run(BView* view, alpha_function function, const char* name, int32 iterations,
	BBitmap* opaque, BBitmap* mixed)
{
	BRect bounds = view->Bounds();
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, function);

	const struct {
		const char*	label;
		uint8		alpha;
		BBitmap*	bitmap;
	} tests[] = {
		{ "FillRect alpha 255", 255, NULL },
		{ "FillRect alpha 128", 128, NULL },
		{ "DrawBitmap opaque", 0, opaque },
		{ "DrawBitmap mixed", 0, mixed },
	};

	for (size_t t = 0; t < sizeof(tests) / sizeof(tests[0]); t++) {
		// start from an opaque destination, as a browser page usually is
		view->SetDrawingMode(B_OP_COPY);
		view->SetHighColor(255, 255, 255, 255);
		view->FillRect(bounds);
		view->SetDrawingMode(B_OP_ALPHA);
		view->Sync();

		bigtime_t start = system_time();
		for (int32 i = 0; i < iterations; i++) {
			if (tests[t].bitmap != NULL) {
				view->DrawBitmap(tests[t].bitmap, B_ORIGIN);
			} else {
				view->SetHighColor(i & 0xff, 80, 160, tests[t].alpha);
				view->FillRect(bounds);
			}
		}
		view->Sync();
		bigtime_t elapsed = system_time() - start;
		printf("%-9s %-20s %8.1f us/op\n", name, tests[t].label,
			(double)elapsed / iterations);
	}
}


int
main(int argc, char** argv)
{
	int32 width = 1024;
	int32 height = 768;
	int32 iterations = 200;
	if (argc == 4) {
		width = atoi(argv[1]);
		height = atoi(argv[2]);
		iterations = atoi(argv[3]);
	}

	BApplication app("application/x-vnd.RenkuOS-AlphaCompositeBenchmark");

	BRect bounds(0, 0, width - 1, height - 1);
	BBitmap* target = new BBitmap(bounds, B_RGBA32, true);
	BView* view = new BView(bounds, "target", 0, 0);
	target->AddChild(view);
	BBitmap* opaque = make_source(bounds, false);
	BBitmap* mixed = make_source(bounds, true);

	printf("%" B_PRId32 "x%" B_PRId32 ", %" B_PRId32 " iterations\n", width,
		height, iterations);
	target->Lock();
	run(view, B_ALPHA_OVERLAY, "overlay", iterations, opaque, mixed);
	run(view, B_ALPHA_COMPOSITE, "composite", iterations, opaque, mixed);
	target->Unlock();

	delete opaque;
	delete mixed;
	delete target;
	return 0;
}
