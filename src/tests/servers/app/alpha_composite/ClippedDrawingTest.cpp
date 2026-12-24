/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Draws random scenes of text, lines, shapes, fills, gradients, bitmaps
	and pictures through complex clipping regions (many rects, holes, single
	pixels, many thin bands, an empty region, rects outside the view) into a
	B_RGBA32 bitmap that starts with random pixels, with subpixel
	anti-aliasing off and on (the user's setting is restored afterwards).

	It checks that no pixel outside the clipping region changes, and prints a
	hash of every scene and of all of them. Changes to how app_server walks
	the clipping region must not change any of those hashes: run it on the
	server before and after such a change and compare the output.
*/


#include <stdio.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <Picture.h>
#include <Region.h>
#include <View.h>


// private libbe API
void set_subpixel_antialiasing(bool subpix);
status_t get_subpixel_antialiasing(bool* subpix);


static const int32 kWidth = 160;
static const int32 kHeight = 120;
static const int32 kScenes = 64;
static const int32 kOpsPerScene = 40;
static const int32 kSourceCount = 3;
static const int32 kPictureCount = 2;
static const int32 kRegionKinds = 8;

static const char* kRegionNames[kRegionKinds] = {
	"none", "random rects", "holes", "single pixels", "thin bands",
	"empty", "one rect", "outside"
};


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


static rgb_color
random_color()
{
	rgb_color color;
	color.red = (uint8)random_value();
	color.green = (uint8)random_value();
	color.blue = (uint8)random_value();
	uint32 pick = random_value() % 3;
	color.alpha = pick == 0 ? 255 : pick == 1 ? 0 : (uint8)random_value();
	return color;
}


static BPoint
random_point()
{
	return BPoint(random_range(-20, kWidth + 20) + (random_value() % 4) / 4.0f,
		random_range(-20, kHeight + 20) + (random_value() % 4) / 4.0f);
}


static BRect
random_rect(int32 maxSize)
{
	int32 left = random_range(-20, kWidth + 4);
	int32 top = random_range(-20, kHeight + 4);
	return BRect(left, top, left + random_range(0, maxSize),
		top + random_range(0, maxSize));
}


static void
fill_random(BBitmap* bitmap)
{
	uint8* bits = (uint8*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength(); i++)
		bits[i] = (uint8)random_value();
}


/*!	Builds a clipping region of the given kind, in view coordinates. Kind 0
	is no clipping (returns false).
*/
static bool
make_region(int32 kind, BRegion& region)
{
	region.MakeEmpty();
	switch (kind) {
		case 0:
			return false;
		case 1:
			// many overlapping random rects: many bands, several rects each
			for (int32 i = random_range(20, 40); i > 0; i--)
				region.Include(random_rect(40));
			break;
		case 2:
			// a big rect with holes
			region.Include(BRect(4, 4, kWidth - 5, kHeight - 5));
			for (int32 i = random_range(6, 16); i > 0; i--)
				region.Exclude(random_rect(20));
			break;
		case 3:
			// single pixels, some of them touching
			for (int32 i = random_range(100, 300); i > 0; i--) {
				int32 x = random_range(0, kWidth - 1);
				int32 y = random_range(0, kHeight - 1);
				region.Include(BRect(x, y, x, y));
			}
			break;
		case 4:
		{
			// every other row, cut into columns
			BRegion columns;
			for (int32 x = random_range(0, 5); x < kWidth; x += 7)
				columns.Include(BRect(x, 0, x + random_range(0, 4),
					kHeight - 1));
			for (int32 y = 0; y < kHeight; y += 2)
				region.Include(BRect(0, y, kWidth - 1, y));
			region.IntersectWith(&columns);
			break;
		}
		case 5:
			// empty
			break;
		case 6:
			region.Include(random_rect(120));
			break;
		case 7:
			// partly and completely outside of the view
			region.Include(BRect(-30, -30, 20, 200));
			region.Include(BRect(kWidth - 10, -5, kWidth + 40, 30));
			region.Include(BRect(500, 500, 600, 600));
			region.Include(random_rect(60));
			break;
	}
	return true;
}


static const drawing_mode kModes[] = {
	B_OP_COPY, B_OP_OVER, B_OP_ALPHA, B_OP_BLEND, B_OP_ADD, B_OP_INVERT
};


/*!	Solid B_ALPHA_OVERLAY drawing (blend_line32()) may leave undefined alpha
	bytes on servers without the fix for that, so overlay is only used for
	bitmaps (\a overlay).
*/
static void
random_drawing_mode(BView* view, bool overlay)
{
	drawing_mode mode = kModes[random_value() % (sizeof(kModes)
		/ sizeof(kModes[0]))];
	view->SetDrawingMode(mode);
	if (mode == B_OP_ALPHA) {
		bool pick = (random_value() & 1) != 0;
		view->SetBlendingMode(B_PIXEL_ALPHA, pick && overlay
			? B_ALPHA_OVERLAY : B_ALPHA_COMPOSITE);
	}
}


static void
draw_text(BView* view)
{
	static const char* kTexts[] = {
		"The quick brown fox jumps over the lazy dog",
		"Clipping 0123456789 !?#%&",
		"WWW iii lll ... |||",
		"\xc3\xa4\xc3\xb6\xc3\xbc \xc3\x9f \xe2\x82\xac \xc2\xa9 \xc3\xa9"
	};
	static const BFont* kFonts[] = { be_plain_font, be_bold_font,
		be_fixed_font };
	BFont font(kFonts[random_value() % 3]);
	font.SetSize(random_range(6, 36));
	uint32 pick = random_value() % 6;
	if (pick == 0)
		font.SetRotation(random_range(-90, 90));
	else if (pick == 1)
		font.SetShear(random_range(60, 120));
	view->SetFont(&font);
	view->SetHighColor(random_color());
	view->SetLowColor(random_color());
	view->DrawString(kTexts[random_value() % 4], random_point());
}


//! Draws one random op. \a pictures may be NULL (while recording one).
static void
draw_op(BView* view, BBitmap** sources, BPicture** pictures)
{
	view->SetHighColor(random_color());
	view->SetLowColor(random_color());
	uint32 op = random_value() % 13;
	random_drawing_mode(view, op == 7 || op == 8);
	pattern patterns[] = { B_SOLID_HIGH, B_SOLID_LOW, B_MIXED_COLORS };
	pattern fill = patterns[random_value() % 3];

	switch (op) {
		case 0:
		case 1:
			draw_text(view);
			break;
		case 2:
		{
			// some of them single dots
			view->SetPenSize(random_range(0, 5) + (random_value() % 2) / 2.0f);
			BPoint start = random_point();
			view->StrokeLine(start, random_value() % 4 == 0 ? start
				: random_point(), fill);
			break;
		}
		case 3:
		{
			// straight one pixel lines take their own path
			BPoint start = random_point();
			start.x = (int32)start.x;
			start.y = (int32)start.y;
			BPoint end = start;
			if ((random_value() & 1) != 0)
				end.x += random_range(-100, 100);
			else
				end.y += random_range(-100, 100);
			view->SetPenSize(1);
			view->StrokeLine(start, end, fill);
			break;
		}
		case 4:
			view->FillRect(random_rect(100), fill);
			break;
		case 5:
			if ((random_value() & 1) != 0)
				view->FillEllipse(random_rect(80), fill);
			else {
				view->SetPenSize(random_range(1, 4));
				view->StrokeEllipse(random_rect(80), fill);
			}
			break;
		case 6:
		{
			BPoint points[5];
			for (int32 i = 0; i < 5; i++)
				points[i] = random_point();
			view->FillPolygon(points, random_range(3, 5), fill);
			break;
		}
		case 7:
			view->DrawBitmap(sources[random_value() % kSourceCount],
				BPoint(random_range(-30, kWidth), random_range(-30, kHeight)));
			break;
		case 8:
		{
			BBitmap* source = sources[random_value() % kSourceCount];
			view->DrawBitmap(source, source->Bounds(), random_rect(120),
				(random_value() & 1) != 0 ? B_FILTER_BITMAP_BILINEAR : 0);
			break;
		}
		case 9:
		{
			BGradientLinear gradient(random_point(), random_point());
			gradient.AddColor(random_color(), 0);
			gradient.AddColor(random_color(), random_range(1, 254));
			gradient.AddColor(random_color(), 255);
			view->FillRect(random_rect(120), gradient);
			break;
		}
		case 10:
			view->FillRoundRect(random_rect(80), random_range(1, 12),
				random_range(1, 12), fill);
			break;
		case 11:
			if ((random_value() & 1) != 0)
				view->StrokeRect(random_rect(100), fill);
			else
				view->InvertRect(random_rect(100));
			break;
		case 12:
			// pictures change the clipping while they are played
			if (pictures == NULL)
				view->FillRect(random_rect(60), fill);
			else {
				view->DrawPicture(pictures[random_value() % kPictureCount],
					BPoint(random_range(-20, 20), random_range(-20, 20)));
			}
			break;
	}
}


static void
set_transform(BView* view, uint32 pick)
{
	switch (pick % 4) {
		case 0:
		case 1:
			view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
			break;
		case 2:
			view->SetTransform(BAffineTransform::AffineTranslation(
				random_range(-9, 9), random_range(-9, 9)));
			break;
		case 3:
			view->SetTransform(BAffineTransform::AffineRotation(
				random_range(-20, 20) / 100.0));
			break;
	}
}


/*!	Records a picture that changes the clipping (ClipToRect() and
	ConstrainClippingRegion()) between drawing ops, so that playing it
	updates the clipping of the view it is drawn in.
*/
static BPicture*
record_picture(BView* view, BBitmap** sources, int32 index)
{
	view->BeginPicture(new BPicture);
	view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
	for (int32 i = 0; i < 4; i++) {
		if (i == 1)
			view->ClipToRect(random_rect(100));
		if (i == 2 && index == 1) {
			BRegion region;
			make_region(2, region);
			view->ConstrainClippingRegion(&region);
		}
		for (int32 j = 0; j < 3; j++)
			draw_op(view, sources, NULL);
	}
	return view->EndPicture();
}


static uint32
hash_bits(const BBitmap* bitmap)
{
	// FNV-1a
	uint32 hash = 2166136261u;
	const uint8* bits = (const uint8*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength(); i++)
		hash = (hash ^ bits[i]) * 16777619u;
	return hash;
}


//! Returns the number of pixels outside \a region that differ from \a before.
static int32
count_outside_changes(const BBitmap* bitmap, const uint8* before,
	const BRegion* region)
{
	if (region == NULL)
		return 0;
	const uint8* bits = (const uint8*)bitmap->Bits();
	int32 bpr = bitmap->BytesPerRow();
	int32 changed = 0;
	for (int32 y = 0; y < kHeight; y++) {
		for (int32 x = 0; x < kWidth; x++) {
			if (region->Contains(BPoint(x, y)))
				continue;
			if (memcmp(bits + y * bpr + x * 4, before + y * bpr + x * 4, 4)
					!= 0)
				changed++;
		}
	}
	return changed;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-ClippedDrawingTest");

	BRect bounds(0, 0, kWidth - 1, kHeight - 1);
	BBitmap* bitmap = new BBitmap(bounds, B_RGBA32, true);
	BView* view = new BView(bounds, "view", 0, 0);
	bitmap->AddChild(view);
	uint8* before = new uint8[bitmap->BitsLength()];

	sSeed = 2463534242u;
	BBitmap* sources[kSourceCount];
	sources[0] = new BBitmap(BRect(0, 0, 47, 31), B_RGBA32);
	sources[1] = new BBitmap(BRect(0, 0, 0, 0), B_RGBA32);
	sources[2] = new BBitmap(BRect(0, 0, 70, 9), B_RGB32);
	for (int32 i = 0; i < kSourceCount; i++)
		fill_random(sources[i]);

	bitmap->Lock();
	BPicture* pictures[kPictureCount];
	for (int32 i = 0; i < kPictureCount; i++)
		pictures[i] = record_picture(view, sources, i);
	bitmap->Unlock();

	bool originalSubpixel = false;
	get_subpixel_antialiasing(&originalSubpixel);

	int32 outsideChanges = 0;
	uint32 totalHash = 2166136261u;
	for (int32 subpixel = 0; subpixel < 2; subpixel++) {
		set_subpixel_antialiasing(subpixel != 0);
		bool current = false;
		get_subpixel_antialiasing(&current);
			// synchronous, so the setting is in effect

		for (int32 scene = 0; scene < kScenes; scene++) {
			sSeed = 0x9e3779b9u * (scene + 1);
			int32 kind = scene % kRegionKinds;
			BRegion region;
			bool constrain = make_region(kind, region);

			bitmap->Lock();
			fill_random(bitmap);
			memcpy(before, bitmap->Bits(), bitmap->BitsLength());
			view->ConstrainClippingRegion(constrain ? &region : NULL);
			for (int32 i = 0; i < kOpsPerScene; i++) {
				if (i % 10 == 0)
					set_transform(view, random_value());
				view->PushState();
				draw_op(view, sources, pictures);
				view->PopState();
			}
			view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
			view->Sync();
			bitmap->Unlock();

			int32 changes = count_outside_changes(bitmap, before,
				constrain ? &region : NULL);
			uint32 hash = hash_bits(bitmap);
			totalHash = (totalHash ^ hash) * 16777619u;
			printf("subpixel %d scene %2" B_PRId32 " %-14s %3" B_PRId32
				" rects: hash %08" B_PRIx32 "%s\n", current, scene,
				kRegionNames[kind], constrain ? region.CountRects() : 0, hash,
				changes != 0 ? " OUTSIDE CHANGED" : "");
			if (changes != 0) {
				printf("    %" B_PRId32 " pixels outside the region changed\n",
					changes);
			}
			outsideChanges += changes;
		}
	}

	set_subpixel_antialiasing(originalSubpixel);

	printf("hash %08" B_PRIx32 "\n", totalHash);
	printf("%s: %" B_PRId32 " pixels outside the clipping changed\n",
		outsideChanges == 0 ? "PASS" : "FAIL", outsideChanges);

	for (int32 i = 0; i < kPictureCount; i++)
		delete pictures[i];
	for (int32 i = 0; i < kSourceCount; i++)
		delete sources[i];
	delete[] before;
	delete bitmap;
	return outsideChanges == 0 ? 0 : 1;
}
