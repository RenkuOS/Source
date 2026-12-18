/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Times full-size FillRect(), unscaled DrawBitmap() (also under a
	translation transform, as WebKit draws) and DrawTiledBitmap() of a 6x6
	partially transparent bitmap (WebKit's non-opaque fills) and of a 64x64
	mixed one, in B_OP_ALPHA with B_ALPHA_OVERLAY and B_ALPHA_COMPOSITE into
	an offscreen B_RGBA32 bitmap. Also canvas clearRect()
	(B_ALPHA_COMPOSITE_CLEAR, also translated) and a one pixel wide column
	stretched bilinear across the view (ShadowBlur's edges).
	Usage: AlphaCompositeBenchmark [width height iterations]
*/


#include <stdio.h>
#include <stdlib.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <View.h>


static BBitmap*
make_fill_tile()
{
	BBitmap* bitmap = new BBitmap(BRect(0, 0, 5, 5), B_RGBA32);
	uint32* bits = (uint32*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength() / 4; i++)
		bits[i] = 0x80204080;
	return bitmap;
}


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


enum draw_kind {
	kFill,
	kBitmap,
	kTranslatedBitmap,
	kTile,
	kClear,
	kTranslatedClear,
	kStrip
};


static void
run(BView* view, alpha_function function, const char* name, int32 iterations,
	BBitmap* opaque, BBitmap* mixed, BBitmap* fillTile, BBitmap* mixedTile)
{
	BRect bounds = view->Bounds();
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, function);

	const struct {
		const char*	label;
		draw_kind	kind;
		uint8		alpha;
		BBitmap*	bitmap;
	} tests[] = {
		{ "FillRect alpha 255", kFill, 255, NULL },
		{ "FillRect alpha 128", kFill, 128, NULL },
		{ "DrawBitmap opaque", kBitmap, 0, opaque },
		{ "DrawBitmap mixed", kBitmap, 0, mixed },
		{ "DrawBitmap mixed +1", kTranslatedBitmap, 0, mixed },
		{ "Tiled 6x6 alpha 128", kTile, 0, fillTile },
		{ "Tiled 64x64 mixed", kTile, 0, mixedTile },
		{ "FillRect clear", kClear, 0, NULL },
		{ "FillRect clear +1", kTranslatedClear, 0, NULL },
		{ "Strip bilinear", kStrip, 0, mixed },
	};

	for (size_t t = 0; t < sizeof(tests) / sizeof(tests[0]); t++) {
		// start from an opaque destination, as a browser page usually is
		view->SetDrawingMode(B_OP_COPY);
		view->SetHighColor(255, 255, 255, 255);
		view->FillRect(bounds);
		view->SetDrawingMode(B_OP_ALPHA);
		view->Sync();

		if (tests[t].kind == kTranslatedBitmap
			|| tests[t].kind == kTranslatedClear) {
			view->SetTransform(BAffineTransform::AffineTranslation(1, 1));
		}
		if (tests[t].kind == kClear || tests[t].kind == kTranslatedClear)
			view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE_CLEAR);

		bigtime_t start = system_time();
		for (int32 i = 0; i < iterations; i++) {
			switch (tests[t].kind) {
				case kFill:
					view->SetHighColor(i & 0xff, 80, 160, tests[t].alpha);
					view->FillRect(bounds);
					break;
				case kBitmap:
				case kTranslatedBitmap:
					view->DrawBitmap(tests[t].bitmap, B_ORIGIN);
					break;
				case kTile:
					view->DrawTiledBitmapAsync(tests[t].bitmap, bounds);
					break;
				case kClear:
				case kTranslatedClear:
					view->FillRect(bounds);
					break;
				case kStrip:
				{
					float x = i % (int32)bounds.Width();
					view->DrawBitmapAsync(tests[t].bitmap,
						BRect(x, 0, x, bounds.bottom), bounds,
						B_FILTER_BITMAP_BILINEAR);
					break;
				}
			}
		}
		view->Sync();
		view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
		view->SetBlendingMode(B_PIXEL_ALPHA, function);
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
	BBitmap* fillTile = make_fill_tile();
	BBitmap* mixedTile = make_source(BRect(0, 0, 63, 63), true);

	printf("%" B_PRId32 "x%" B_PRId32 ", %" B_PRId32 " iterations\n", width,
		height, iterations);
	target->Lock();
	run(view, B_ALPHA_OVERLAY, "overlay", iterations, opaque, mixed, fillTile,
		mixedTile);
	run(view, B_ALPHA_COMPOSITE, "composite", iterations, opaque, mixed,
		fillTile, mixedTile);
	target->Unlock();

	delete opaque;
	delete mixed;
	delete fillTile;
	delete mixedTile;
	delete target;
	return 0;
}
