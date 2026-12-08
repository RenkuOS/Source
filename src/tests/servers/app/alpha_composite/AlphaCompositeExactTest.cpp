/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that app_server's B_ALPHA_COMPOSITE fast paths for FillRect() and
	unscaled DrawBitmap() produce the same pixels as its generic AGG path.

	The same random scene is drawn twice into offscreen B_RGBA32 bitmaps that
	start with the same random pixels (random destination alpha): once with
	the identity transform, which takes the fast paths, and once shifted by a
	translation transform, which the fast paths decline, so the generic path
	draws it. Both runs must match bit for bit. This is repeated with subpixel
	anti-aliasing off and on; the user's setting is restored afterwards.

	The same is done for a view clipped with ClipToPicture() to a picture
	that fills rects and draws bitmaps: app_server renders such a picture
	into an alpha mask bitmap that starts at the picture's bounding box, with
	B_ALPHA_COMPOSITE locked, so the fast paths must honor the renderer
	offset of that bitmap.

	Run it on an app_server without the fast paths as well: there both runs
	use the generic path, which shows that the translation itself changes
	nothing. The printed hashes must also match between the two servers.
*/


#include <stdio.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <Picture.h>
#include <View.h>


// private libbe API
void set_subpixel_antialiasing(bool subpix);
status_t get_subpixel_antialiasing(bool* subpix);


static const int32 kSize = 96;
static const int32 kSourceCount = 6;
static const int32 kCases = 50;
static const int32 kOpsPerCase = 60;


static uint32 sSeed;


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
	of opaque, transparent and partially transparent pixels.
*/
static void
fill_source(BBitmap* bitmap, int32 kind)
{
	uint8* bits = (uint8*)bitmap->Bits();
	int32 count = bitmap->BitsLength() / 4;
	int32 run = 0;
	uint32 mode = kind;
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
	// make fully opaque and fully transparent destinations common too
	for (size_t i = 3; i < bitmap->BitsLength(); i += 4) {
		uint32 pick = random_value() % 4;
		if (pick == 0)
			bits[i] = 0;
		else if (pick == 1)
			bits[i] = 255;
	}
}


/*!	Draws \a count random rect fills and bitmaps, with every coordinate
	moved by -\a shift.
*/
static void
draw_ops(BView* view, BBitmap** sources, int32 count, int32 shift)
{
	for (int32 i = 0; i < count; i++) {
		int32 left = random_range(-20, kSize + 4) - shift;
		int32 top = random_range(-20, kSize + 4) - shift;
		switch (random_value() % 4) {
			case 0:
			case 1:
			{
				BRect rect(left, top, left + random_range(0, 60),
					top + random_range(0, 60));
				view->SetHighColor(random_color());
				view->SetLowColor(random_color());
				view->FillRect(rect,
					(random_value() & 1) != 0 ? B_SOLID_HIGH : B_SOLID_LOW);
				break;
			}
			case 2:
				view->DrawBitmap(sources[random_value() % kSourceCount],
					BPoint(left, top));
				break;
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
				view->DrawBitmap(source, sourceRect,
					sourceRect.OffsetToCopy(left, top));
				break;
			}
		}
	}
}


/*!	Draws one random scene, shifted by \a shift. A non-zero shift is applied
	as a translation transform and taken out of every coordinate again, so
	the pixels must not change.
*/
static void
draw_scene(BView* view, BBitmap** sources, uint32 seed, int32 shift)
{
	sSeed = seed;
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	view->SetTransform(BAffineTransform::AffineTranslation(shift, shift));
	draw_ops(view, sources, kOpsPerCase, shift);
	view->Sync();
}


/*!	Like draw_scene(), but first clips the view to a random picture of rect
	fills and bitmaps. The picture records the shift as its own transform,
	so a non-zero shift makes the alpha mask take the generic path.
*/
static void
draw_clipped_scene(BView* view, BBitmap** sources, uint32 seed, int32 shift)
{
	sSeed = seed;
	// pushed states inherit the transform, so reset it first
	view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
	view->PushState();
	view->BeginPicture(new BPicture);
	view->SetTransform(BAffineTransform::AffineTranslation(shift, shift));
	draw_ops(view, sources, random_range(1, 8), shift);
	BPicture* picture = view->EndPicture();

	view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
	BPoint where(random_range(-10, 10), random_range(-10, 10));
	view->ClipToPicture(picture, where);
	delete picture;

	draw_scene(view, sources, random_value(), shift);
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
	int32 shift);


static int32
run_cases(BBitmap** sources, BBitmap* fast, BBitmap* generic, bool subpixel,
	draw_function draw, uint32* totalHash)
{
	BView* fastView = fast->ChildAt(0);
	BView* genericView = generic->ChildAt(0);
	int32 failures = 0;

	for (int32 i = 0; i < kCases; i++) {
		sSeed = 0x9e3779b9u * (i + 1);
		fill_destination(fast);
		memcpy(generic->Bits(), fast->Bits(), fast->BitsLength());

		uint32 seed = random_value();
		fast->Lock();
		draw(fastView, sources, seed, 0);
		fast->Unlock();
		generic->Lock();
		draw(genericView, sources, seed, 7);
		generic->Unlock();

		uint32 hash = hash_bits(fast);
		*totalHash = (*totalHash ^ hash) * 16777619u;
		if (memcmp(fast->Bits(), generic->Bits(), fast->BitsLength()) == 0)
			continue;

		failures++;
		const uint8* a = (const uint8*)fast->Bits();
		const uint8* b = (const uint8*)generic->Bits();
		for (size_t j = 0; j < fast->BitsLength(); j += 4) {
			if (memcmp(a + j, b + j, 4) == 0)
				continue;
			int32 pixel = (int32)(j / 4);
			printf("FAIL subpixel %d %s case %" B_PRId32 ": first difference at "
				"(%" B_PRId32 ", %" B_PRId32 "): fast bgra %u %u %u %u, "
				"generic %u %u %u %u\n", subpixel,
				draw == draw_scene ? "no clip" : "picture clip", i,
				pixel % kSize, pixel / kSize, a[j], a[j + 1], a[j + 2],
				a[j + 3], b[j], b[j + 1], b[j + 2], b[j + 3]);
			break;
		}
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
	for (int32 i = 0; i < kSourceCount; i++) {
		sources[i] = new BBitmap(BRect(0, 0, random_range(0, 63),
			random_range(0, 63)), B_RGBA32);
		// opaque, transparent, then mixed runs
		fill_source(sources[i], i < 2 ? i : 2);
	}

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
