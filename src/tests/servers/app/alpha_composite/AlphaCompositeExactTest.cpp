/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that app_server's B_ALPHA_COMPOSITE fast paths for FillRect()
	(also with B_ALPHA_COMPOSITE_CLEAR), unscaled DrawBitmap() and
	DrawTiledBitmap() (and the B_OP_COPY bitmap ones) produce the same pixels
	as its generic AGG path.

	The same random scene is drawn twice into offscreen B_RGBA32 bitmaps that
	start with the same random pixels (random destination alpha): once with
	the identity transform or a whole-pixel translation, which take the fast
	paths, and once shifted by a translation with a shear too small to move
	any coordinate, which the fast paths decline, so the generic path draws
	it. Both runs must match bit for bit. Some scenes are constrained to a
	clipping region of several rects. This is repeated with subpixel
	anti-aliasing off and on; the user's setting is restored afterwards.

	The same is done for a view clipped with ClipToPicture() to a picture
	that fills rects and draws bitmaps: app_server renders such a picture
	into an alpha mask bitmap that starts at the picture's bounding box, with
	B_ALPHA_COMPOSITE locked, so the fast paths must honor the renderer
	offset of that bitmap.

	Run it on an app_server without the fast paths as well: there both runs
	use the generic path, which shows that the transforms themselves change
	nothing. The printed hashes must also match between the two servers.
	That comparison is what checks changes to the generic path itself: the
	SIMD translucent solid fill (blend_hline_alpha_pc_solid()) and the
	bilinear filter that skips taps of weight 0, which the scenes reach with
	translucent FillRect() calls and with one pixel wide or tall bitmap
	slices stretched along one axis (as ShadowBlur draws its edges).
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <Region.h>
#include <View.h>


// private libbe API
void set_subpixel_antialiasing(bool subpix);
status_t get_subpixel_antialiasing(bool* subpix);


static const int32 kSize = 96;
static const int32 kSourceCount = 9;
static const int32 kFastShift = 3;
static const int32 kGenericShift = 7;
static const int32 kCases = 50;
static const int32 kOpsPerCase = 60;


static uint32 sSeed;

// Ops after the first sOpLimit of a scene are skipped, to find the op that
// makes a failing case differ. sOpName describes the last op drawn.
static int32 sOpLimit = INT32_MAX;
static int32 sOpCount;
static char sOpName[160];

// Whether non-tiled bitmaps may be drawn in B_OP_COPY: not in identity
// scenes, where the old Bgr32Copy fast path copies the source alpha while
// the generic path writes 255.
static bool sCopyNonTiled;


static uint32
random_value()
{
	// xorshift32
	sSeed ^= sSeed << 13;
	sSeed ^= sSeed >> 17;
	sSeed ^= sSeed << 5;
	return sSeed;
}


static int32
random_range(int32 min, int32 max)
{
	return min + (int32)(random_value() % (uint32)(max - min + 1));
}


static uint8
random_alpha()
{
	switch (random_value() % 3) {
		case 0:
			return 0;
		case 1:
			return 255;
		default:
			return (uint8)random_value();
	}
}


static rgb_color
random_color()
{
	rgb_color color;
	color.red = (uint8)random_value();
	color.green = (uint8)random_value();
	color.blue = (uint8)random_value();
	color.alpha = random_alpha();
	return color;
}


/*!	Fills a source bitmap: \a kind 0 is opaque, 1 is transparent, 2 has runs
	of opaque, transparent and partially transparent pixels, 3 is one
	partially transparent color (as WebKit's tiled fill bitmap).
*/
static void
fill_source(BBitmap* bitmap, int32 kind)
{
	uint8* bits = (uint8*)bitmap->Bits();
	int32 count = bitmap->BitsLength() / 4;
	int32 run = 0;
	uint32 mode = kind;
	if (kind == 3) {
		uint32 color = random_value() | 0xff000000;
		uint8 alpha = (uint8)random_range(1, 254);
		for (int32 i = 0; i < count; i++)
			((uint32*)bits)[i] = (color & 0x00ffffff) | (alpha << 24);
		return;
	}
	for (int32 i = 0; i < count; i++) {
		if (run-- <= 0) {
			run = random_range(1, 12);
			if (kind == 2)
				mode = random_value() % 3;
		}
		bits[i * 4 + 0] = (uint8)random_value();
		bits[i * 4 + 1] = (uint8)random_value();
		bits[i * 4 + 2] = (uint8)random_value();
		bits[i * 4 + 3] = mode == 0 ? 255
			: mode == 1 ? 0 : (uint8)random_value();
	}
}


static void
fill_destination(BBitmap* bitmap)
{
	uint8* bits = (uint8*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength(); i++)
		bits[i] = (uint8)random_value();
	// make fully opaque and fully transparent destinations common too, in
	// runs, so that the SIMD paths see whole groups of them
	int32 run = 0;
	uint32 pick = 0;
	for (size_t i = 3; i < bitmap->BitsLength(); i += 4) {
		if (run-- <= 0) {
			run = random_range(1, 24);
			pick = random_value() % 4;
		}
		if (pick == 0)
			bits[i] = 0;
		else if (pick == 1)
			bits[i] = 255;
	}
}


/*!	Returns a translation by \a shift. For the \a generic run it gets a
	shear too small to move any coordinate, so that the fast paths, which want
	an identity or pure translation, decline.
*/
static BAffineTransform
shift_transform(int32 shift, bool generic)
{
	BAffineTransform transform
		= BAffineTransform::AffineTranslation(shift, shift);
	if (generic)
		transform.shx = 1e-30;
	return transform;
}


/*!	Draws \a count random rect fills, bitmaps and tiled bitmaps, with every
	coordinate moved by -\a shift. With \a copyOps, some bitmaps are drawn in
	B_OP_COPY.
*/
static void
draw_ops(BView* view, BBitmap** sources, int32 count, int32 shift,
	bool copyOps)
{
	for (int32 i = 0; i < count; i++) {
		if (sOpCount >= sOpLimit)
			return;
		sOpCount++;
		int32 left = random_range(-20, kSize + 4) - shift;
		int32 top = random_range(-20, kSize + 4) - shift;
		uint32 op = random_value() % 8;
		// clears and strips stay in B_OP_ALPHA: scaled B_OP_COPY has its
		// own bilinear path for untransformed views only
		bool copy = copyOps && op >= 2 && op <= 5 && random_value() % 4 == 0
			&& (op >= 4 || sCopyNonTiled);
		if (copy)
			view->SetDrawingMode(B_OP_COPY);
		const char* mode = copy ? "copy" : "composite";
		switch (op) {
			case 0:
			case 1:
			{
				BRect rect(left, top, left + random_range(0, 60),
					top + random_range(0, 60));
				view->SetHighColor(random_color());
				view->SetLowColor(random_color());
				view->FillRect(rect,
					(random_value() & 1) != 0 ? B_SOLID_HIGH : B_SOLID_LOW);
				snprintf(sOpName, sizeof(sOpName), "FillRect %s",
					mode);
				break;
			}
			case 2:
			{
				BBitmap* source = sources[random_value() % kSourceCount];
				view->DrawBitmap(source, BPoint(left, top));
				snprintf(sOpName, sizeof(sOpName), "DrawBitmap %s %" B_PRId32
					"x%" B_PRId32, mode, source->Bounds().IntegerWidth() + 1,
					source->Bounds().IntegerHeight() + 1);
				break;
			}
			case 3:
			{
				BBitmap* source = sources[random_value() % kSourceCount];
				BRect bounds = source->Bounds();
				BRect sourceRect(random_range(0, bounds.IntegerWidth()),
					random_range(0, bounds.IntegerHeight()), 0, 0);
				sourceRect.right = random_range((int32)sourceRect.left,
					bounds.IntegerWidth());
				sourceRect.bottom = random_range((int32)sourceRect.top,
					bounds.IntegerHeight());
				bool bilinear = (random_value() & 1) != 0;
				view->DrawBitmap(source, sourceRect,
					sourceRect.OffsetToCopy(left, top),
					bilinear ? B_FILTER_BITMAP_BILINEAR : 0);
				snprintf(sOpName, sizeof(sOpName), "DrawBitmap rect %s%s",
					mode, bilinear ? " bilinear" : "");
				break;
			}
			case 4:
			case 5:
			{
				BBitmap* source = sources[random_value() % kSourceCount];
				int32 width = source->Bounds().IntegerWidth() + 1;
				int32 height = source->Bounds().IntegerHeight() + 1;
				BRect rect(left, top, left + random_range(0, 80),
					top + random_range(0, 80));
				// odd phases, also negative and beyond the tile
				BPoint phase(random_range(-width, 2 * width),
					random_range(-height, 2 * height));
				view->DrawTiledBitmapAsync(source, rect, phase);
				snprintf(sOpName, sizeof(sOpName), "DrawTiledBitmap %s %"
					B_PRId32 "x%" B_PRId32 " phase %d,%d", mode, width, height,
					(int)phase.x, (int)phase.y);
				break;
			}
			case 6:
			{
				// canvas clearRect(), as WebKit sends it
				BRect rect(left, top, left + random_range(0, 60),
					top + random_range(0, 60));
				// CLEAR ignores the color: transparent and translucent ones
				// must not take a different path than opaque ones
				rgb_color color = random_color();
				if (random_value() % 4 == 0)
					color.alpha = 128;
				view->SetHighColor(color);
				view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE_CLEAR);
				view->FillRect(rect);
				view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
				snprintf(sOpName, sizeof(sOpName), "FillRect clear alpha %d",
					color.alpha);
				break;
			}
			case 7:
			{
				// a one pixel slice stretched along one axis, bilinear
				BBitmap* source = sources[random_value() % kSourceCount];
				BRect bounds = source->Bounds();
				bool horizontal = (random_value() & 1) != 0;
				BRect sourceRect;
				BRect destination;
				if (horizontal) {
					int32 x = random_range(0, bounds.IntegerWidth());
					sourceRect.Set(x, random_range(0, bounds.IntegerHeight()),
						x, 0);
					sourceRect.bottom = random_range((int32)sourceRect.top,
						bounds.IntegerHeight());
					destination.Set(left, top, left + random_range(1, 80),
						top + sourceRect.IntegerHeight());
				} else {
					int32 y = random_range(0, bounds.IntegerHeight());
					sourceRect.Set(random_range(0, bounds.IntegerWidth()), y,
						0, y);
					sourceRect.right = random_range((int32)sourceRect.left,
						bounds.IntegerWidth());
					destination.Set(left, top,
						left + sourceRect.IntegerWidth(),
						top + random_range(1, 80));
				}
				view->DrawBitmap(source, sourceRect, destination,
					B_FILTER_BITMAP_BILINEAR);
				snprintf(sOpName, sizeof(sOpName), "DrawBitmap %s strip %s",
					horizontal ? "horizontal" : "vertical", mode);
				break;
			}
		}
		if (copy)
			view->SetDrawingMode(B_OP_ALPHA);
	}
}


/*!	Draws one random scene, shifted by \a shift. The shift is applied as a
	transform (see shift_transform()) and taken out of every coordinate again,
	so the pixels must not change. A third of the scenes are constrained to a
	random clipping region of several rects, which is not transformed.
*/
static void
draw_scene_ops(BView* view, BBitmap** sources, uint32 seed, int32 shift,
	bool generic, bool copyOps)
{
	sSeed = seed;
	BRegion region;
	bool constrain = random_value() % 3 == 0;
	if (constrain) {
		for (int32 count = random_range(1, 4); count > 0; count--) {
			int32 left = random_range(-8, kSize);
			int32 top = random_range(-8, kSize);
			region.Include(BRect(left, top, left + random_range(0, 50),
				top + random_range(0, 50)));
		}
	}
	view->ConstrainClippingRegion(constrain ? &region : NULL);
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	view->SetTransform(shift_transform(shift, generic));
	draw_ops(view, sources, kOpsPerCase, shift, copyOps);
	view->Sync();
}


static void
draw_scene(BView* view, BBitmap** sources, uint32 seed, int32 shift,
	bool generic)
{
	sOpCount = 0;
	draw_scene_ops(view, sources, seed, shift, generic, true);
}


/*!	Like draw_scene(), but first clips the view to a random picture of rect
	fills and bitmaps. The picture records the shift as its own transform,
	so a non-zero shift makes the alpha mask take the generic path.
*/
static void
draw_clipped_scene(BView* view, BBitmap** sources, uint32 seed, int32 shift,
	bool generic)
{
	sSeed = seed;
	sOpCount = 0;
	// pushed states inherit the transform and clipping, so reset them first
	view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
	view->ConstrainClippingRegion(NULL);
	view->PushState();
	view->BeginPicture(new BPicture);
	view->SetTransform(shift_transform(shift, generic));
	draw_ops(view, sources, random_range(1, 8), shift, true);
	BPicture* picture = view->EndPicture();

	view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
	BPoint where(random_range(-10, 10), random_range(-10, 10));
	view->ClipToPicture(picture, where);
	delete picture;

	// B_OP_COPY with an alpha mask keeps the old inexact fast path
	draw_scene_ops(view, sources, random_value(), shift, generic, false);
	view->PopState();
	view->Sync();
}


static uint32
hash_bits(BBitmap* bitmap)
{
	// FNV-1a
	uint32 hash = 2166136261u;
	const uint8* bits = (const uint8*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength(); i++)
		hash = (hash ^ bits[i]) * 16777619u;
	return hash;
}


typedef void (*draw_function)(BView* view, BBitmap** sources, uint32 seed,
	int32 shift, bool generic);


/*!	Draws case \a index into both bitmaps, the scene cut after \a opLimit
	ops. Returns whether they match.
*/
static bool
run_case(BBitmap** sources, BBitmap* fast, BBitmap* generic,
	draw_function draw, int32 index, int32 opLimit)
{
	sSeed = 0x9e3779b9u * (index + 1);
	fill_destination(fast);
	memcpy(generic->Bits(), fast->Bits(), fast->BitsLength());

	uint32 seed = random_value();
	sOpLimit = opLimit;
	sCopyNonTiled = (index & 1) != 0;
	fast->Lock();
	// identity and whole-pixel translation both take the fast paths
	draw(fast->ChildAt(0), sources, seed,
		(index & 1) != 0 ? kFastShift : 0, false);
	fast->Unlock();
	generic->Lock();
	draw(generic->ChildAt(0), sources, seed, kGenericShift, true);
	generic->Unlock();
	sOpLimit = INT32_MAX;

	return memcmp(fast->Bits(), generic->Bits(), fast->BitsLength()) == 0;
}


//! Prints what differs in a failing case, and the first op that makes it so.
static void
report_failure(BBitmap** sources, BBitmap* fast, BBitmap* generic,
	draw_function draw, bool subpixel, int32 index)
{
	const uint8* a = (const uint8*)fast->Bits();
	const uint8* b = (const uint8*)generic->Bits();
	int32 count = 0;
	int32 maxDelta = 0;
	int32 first = -1;
	for (size_t j = 0; j < fast->BitsLength(); j += 4) {
		if (memcmp(a + j, b + j, 4) == 0)
			continue;
		if (first < 0)
			first = (int32)j;
		count++;
		for (int32 c = 0; c < 4; c++) {
			int32 delta = abs((int32)a[j + c] - (int32)b[j + c]);
			if (delta > maxDelta)
				maxDelta = delta;
		}
	}
	int32 pixel = first / 4;
	printf("FAIL subpixel %d %s case %" B_PRId32 ": %" B_PRId32 " pixels "
		"differ, max channel delta %" B_PRId32 ", first at (%" B_PRId32 ", %"
		B_PRId32 "): fast bgra %u %u %u %u, generic %u %u %u %u\n", subpixel,
		draw == draw_scene ? "no clip" : "picture clip", index, count,
		maxDelta, pixel % kSize, pixel / kSize, a[first], a[first + 1],
		a[first + 2], a[first + 3], b[first], b[first + 1], b[first + 2],
		b[first + 3]);

	// sOpCount stays at the number of ops the full scene drew
	int32 total = sOpCount;
	for (int32 limit = 1; limit <= total; limit++) {
		if (!run_case(sources, fast, generic, draw, index, limit)) {
			printf("    first differing op %" B_PRId32 " of %" B_PRId32
				" (%s): %s\n", limit, total,
				(index & 1) != 0 ? "translated" : "identity", sOpName);
			return;
		}
	}
	printf("    no single op prefix differs\n");
}


static int32
run_cases(BBitmap** sources, BBitmap* fast, BBitmap* generic, bool subpixel,
	draw_function draw, uint32* totalHash)
{
	int32 failures = 0;

	for (int32 i = 0; i < kCases; i++) {
		bool same = run_case(sources, fast, generic, draw, i, INT32_MAX);
		uint32 hash = hash_bits(fast);
		*totalHash = (*totalHash ^ hash) * 16777619u;
		if (same)
			continue;

		failures++;
		report_failure(sources, fast, generic, draw, subpixel, i);
	}
	return failures;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-AlphaCompositeExactTest");

	BRect bounds(0, 0, kSize - 1, kSize - 1);
	BBitmap* fast = new BBitmap(bounds, B_RGBA32, true);
	BBitmap* generic = new BBitmap(bounds, B_RGBA32, true);
	fast->AddChild(new BView(bounds, "fast", 0, 0));
	generic->AddChild(new BView(bounds, "generic", 0, 0));

	sSeed = 12345;
	BBitmap* sources[kSourceCount];
	for (int32 i = 0; i < 6; i++) {
		sources[i] = new BBitmap(BRect(0, 0, random_range(0, 63),
			random_range(0, 63)), B_RGBA32);
		// opaque, transparent, then mixed runs
		fill_source(sources[i], i < 2 ? i : 2);
	}
	// small tiles: one pixel, WebKit's 6x6 fill color, and an odd mixed one
	sources[6] = new BBitmap(BRect(0, 0, 0, 0), B_RGBA32);
	fill_source(sources[6], 2);
	sources[7] = new BBitmap(BRect(0, 0, 5, 5), B_RGBA32);
	fill_source(sources[7], 3);
	sources[8] = new BBitmap(BRect(0, 0, 4, 2), B_RGBA32);
	fill_source(sources[8], 2);

	bool originalSubpixel = false;
	get_subpixel_antialiasing(&originalSubpixel);

	int32 failures = 0;
	uint32 totalHash = 2166136261u;
	for (int32 subpixel = 0; subpixel < 2; subpixel++) {
		set_subpixel_antialiasing(subpixel != 0);
		bool current = false;
		get_subpixel_antialiasing(&current);
			// synchronous, so the setting is in effect
		for (int32 clipped = 0; clipped < 2; clipped++) {
			int32 caseFailures = run_cases(sources, fast, generic, current,
				clipped != 0 ? draw_clipped_scene : draw_scene, &totalHash);
			printf("subpixel anti-aliasing %s, %s: %" B_PRId32 " of %"
				B_PRId32 " cases differ\n", current ? "on" : "off",
				clipped != 0 ? "picture clip" : "no clip", caseFailures,
				kCases);
			failures += caseFailures;
		}
	}

	set_subpixel_antialiasing(originalSubpixel);

	printf("hash %08" B_PRIx32 "\n", totalHash);
	printf("%s: %" B_PRId32 " of %" B_PRId32 " cases differ\n",
		failures == 0 ? "PASS" : "FAIL", failures, kCases * 4);

	for (int32 i = 0; i < kSourceCount; i++)
		delete sources[i];
	delete fast;
	delete generic;
	return failures == 0 ? 0 : 1;
}
