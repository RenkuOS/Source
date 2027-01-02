/*
 * Copyright 2026 RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Draws in an opaque layer. It must look as without the layer, in all drawing
	modes whose result can be blended with the background later.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <GradientLinear.h>
#include <Picture.h>
#include <View.h>


enum how { DIRECTLY, IN_LAYER, IN_FILLED_LAYER };

static const BRect kBounds(0, 0, 99, 79);
static const rgb_color kBackground = { 40, 160, 220, 255 };
static const int kTolerance = 3;

static int sCases = 0;
static int sFailures = 0;


static BBitmap*
create_bitmap(BRect bounds, color_space space, bool views)
{
	BBitmap* bitmap = new BBitmap(bounds, space, views);
	if (bitmap->InitCheck() != B_OK) {
		printf("CANNOT RUN: can't create a bitmap\n");
		exit(2);
	}
	return bitmap;
}


class Drawing {
public:
								Drawing(bool overlay) : fOverlay(overlay) {}
	virtual						~Drawing() {}
	virtual	void				Draw(BView* view) const = 0;

			BBitmap*			Render(how layer, const BPicture* mask) const;
			void				Check(const char* name, how reference,
									const BPicture* mask = NULL) const;

private:
			bool				fOverlay;
};


BBitmap*
Drawing::Render(how layer, const BPicture* mask) const
{
	BBitmap* bitmap = create_bitmap(kBounds, B_RGB32, true);
	BView* view = new BView(kBounds, "test", B_FOLLOW_NONE, B_WILL_DRAW);
	bitmap->Lock();
	bitmap->AddChild(view);
	view->SetHighColor(kBackground);
	view->FillRect(kBounds);
	if (mask != NULL)
		view->ClipToPicture(const_cast<BPicture*>(mask));
	// An opaque layer ignores B_ALPHA_OVERLAY, unless it pops a state with it.
	if (fOverlay) {
		view->SetDrawingMode(B_OP_ALPHA);
		view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
		view->PushState();
		view->PushState();
	}
	if (layer != DIRECTLY) {
		view->BeginLayer(255);
		// The view wouldn't send the mode it has already.
		view->SetDrawingMode(B_OP_OVER);
		view->SetDrawingMode(B_OP_COPY);
	}
	if (layer == IN_FILLED_LAYER)
		view->FillRect(kBounds);
	if (fOverlay)
		view->PopState();
	view->SetHighColor(200, 100, 40);
	view->SetLowColor(20, 200, 90);
	Draw(view);
	if (layer != DIRECTLY)
		view->EndLayer();
	view->Sync();
	bitmap->Unlock();
	return bitmap;
}


/*!	\a reference is what to compare the layer with. Shapes and text need a layer
	that is filled first, as layers don't have LCD smoothing.
*/
void
Drawing::Check(const char* name, how reference, const BPicture* mask) const
{
	BBitmap* expected = Render(reference, mask);
	BBitmap* drawn = Render(IN_LAYER, mask);
	const uint8* first = (const uint8*)expected->Bits();
	const uint8* second = (const uint8*)drawn->Bits();
	int different = 0;
	int changed = 0;
	int most = 0;
	for (int32 i = 0; i < expected->BitsLength(); i += 4) {
		int difference = 0;
		for (int32 c = 0; c < 3; c++)
			difference = max_c(difference, abs(first[i + c] - second[i + c]));
		if (difference > kTolerance)
			different++;
		most = max_c(most, difference);
		if (first[i] != kBackground.blue || first[i + 1] != kBackground.green
			|| first[i + 2] != kBackground.red) {
			changed++;
		}
	}
	sCases++;
	if (different > 0 || changed == 0) {
		sFailures++;
		printf("%s: %d of %d pixels differ, by up to %d\n", name, different,
			changed, most);
	}
	delete expected;
	delete drawn;
}


// #pragma mark - bitmaps


enum placement {
	UNSCALED, MOVED, SCALED, SCALED_BILINEAR, DOUBLED_BILINEAR, TILED, ROTATED,
	PLACEMENTS
};
static const char* const kPlacements[] = {
	"unscaled", "moved", "scaled", "scaled bilinear", "doubled bilinear", "tiled",
	"rotated"
};


class BitmapDrawing : public Drawing {
public:
	BitmapDrawing(const BBitmap* bitmap, drawing_mode mode, placement where)
		:
		Drawing(mode == B_OP_ALPHA),
		fBitmap(bitmap),
		fMode(mode),
		fPlacement(where)
	{
	}

	virtual void Draw(BView* view) const
	{
		const BRect bounds = fBitmap->Bounds();
		BRect destination(10, 10, 79, 64);
		uint32 options = 0;
		if (fMode != B_OP_ALPHA)
			view->SetDrawingMode(fMode);
		if (fPlacement == UNSCALED || fPlacement == MOVED)
			destination = bounds.OffsetByCopy(10, 10);
		if (fPlacement == MOVED) {
			BAffineTransform transform;
			view->SetTransform(transform.TranslateBy(7, 5));
		} else if (fPlacement == ROTATED) {
			BAffineTransform transform;
			view->SetTransform(transform.RotateBy(BPoint(45, 40), 0.3));
		} else if (fPlacement == SCALED_BILINEAR)
			options = B_FILTER_BITMAP_BILINEAR;
		else if (fPlacement == DOUBLED_BILINEAR) {
			destination.Set(10, 10, 73, 73);
			options = B_FILTER_BITMAP_BILINEAR;
		} else if (fPlacement == TILED)
			options = B_TILE_BITMAP;
		view->DrawBitmap(fBitmap, bounds, destination, options);
	}

private:
	const BBitmap*	fBitmap;
	drawing_mode	fMode;
	placement		fPlacement;
};


static BBitmap*
test_bitmap(color_space space)
{
	BBitmap* source = create_bitmap(BRect(0, 0, 31, 31), B_RGBA32, false);
	uint32* pixel = (uint32*)source->Bits();
	for (uint32 y = 0; y < 32; y++) {
		for (uint32 x = 0; x < 32; x++) {
			// opaque, translucent and transparent ones if there is alpha
			const uint32 alpha = space == B_RGBA32 ? min_c(x * 10, 255) : 255;
			// Neighbors differ a lot, to notice when others are drawn.
			*pixel++ = alpha << 24 | (y * 16 & 0xff) << 16 | 0x8000
				| (x * 16 & 0xff);
		}
	}
	if (space == B_RGBA32)
		return source;

	BBitmap* bitmap = create_bitmap(source->Bounds(), space, false);
	bitmap->ImportBits(source);
	delete source;
	if (space == B_RGB32) {
		// The fourth byte means nothing.
		uint32* bits = (uint32*)bitmap->Bits();
		for (int32 i = 0; i < 32 * 32; i++)
			bits[i] &= 0xffffff;
		for (int32 i = 0; i < 32 * 8; i++)
			bits[i] = B_TRANSPARENT_MAGIC_RGBA32;
	} else if (space == B_CMAP8)
		memset(bitmap->Bits(), B_TRANSPARENT_MAGIC_CMAP8, 32 * 8);
	return bitmap;
}


static void
check_bitmaps(const BPicture* mask)
{
	static const struct {
		color_space	space;
		const char*	name;
	} kSpaces[] = {
		{ B_RGBA32, "B_RGBA32" },
		{ B_RGB32, "B_RGB32" },
		{ B_RGB16, "B_RGB16" },
		{ B_CMAP8, "B_CMAP8" }
	};
	static const struct {
		drawing_mode	mode;
		const char*		name;
	} kModes[] = {
		{ B_OP_COPY, "B_OP_COPY" },
		{ B_OP_OVER, "B_OP_OVER" },
		{ B_OP_ALPHA, "B_ALPHA_OVERLAY" }
	};
	for (uint32 i = 0; i < B_COUNT_OF(kSpaces); i++) {
		BBitmap* bitmap = test_bitmap(kSpaces[i].space);
		for (uint32 k = 0; k < B_COUNT_OF(kModes); k++) {
			// In a layer, B_OP_COPY also copies the alpha, and B_OP_ALPHA takes the
			// fourth byte of B_RGB32 for alpha.
			if ((kModes[k].mode == B_OP_COPY && kSpaces[i].space == B_RGBA32)
				|| (kModes[k].mode == B_OP_ALPHA && kSpaces[i].space == B_RGB32)) {
				continue;
			}
			for (int32 where = 0; where < PLACEMENTS; where++) {
				char name[100];
				snprintf(name, sizeof(name), "%s bitmap, %s, %s%s",
					kSpaces[i].name, kModes[k].name,
					kPlacements[where], mask != NULL ? ", clipped" : "");
				BitmapDrawing(bitmap, kModes[k].mode,
					(placement)where).Check(name, DIRECTLY, mask);
			}
		}
		delete bitmap;
	}
}


// #pragma mark - shapes


enum shape { TRIANGLE, LINE, TEXT, GRADIENT, SHAPES };
static const char* const kShapes[] = { "triangle", "line", "text", "gradient" };


class ShapeDrawing : public Drawing {
public:
	ShapeDrawing(shape what, drawing_mode mode, pattern drawn)
		:
		Drawing(false),
		fShape(what),
		fMode(mode),
		fPattern(drawn)
	{
	}

	virtual void Draw(BView* view) const
	{
		const BPoint points[]
			= { BPoint(10, 10), BPoint(85, 31), BPoint(37, 72) };
		view->SetDrawingMode(fMode);
		if (fShape == TRIANGLE)
			view->FillPolygon(points, 3, fPattern);
		else if (fShape == LINE) {
			view->SetPenSize(5);
			view->StrokeLine(points[0], points[1], fPattern);
		} else if (fShape == TEXT) {
			view->SetFontSize(30);
			view->DrawString("Layer", BPoint(10, 50));
		} else {
			BGradientLinear gradient(points[0], points[1]);
			gradient.AddColor(make_color(255, 0, 0, 255), 0);
			gradient.AddColor(make_color(0, 0, 255, 255), 255);
			view->FillPolygon(points, 3, gradient);
		}
	}

private:
	shape			fShape;
	drawing_mode	fMode;
	pattern			fPattern;
};


static void
check_shapes()
{
	static const struct {
		drawing_mode	mode;
		const char*		name;
	} kModes[] = {
		{ B_OP_COPY, "B_OP_COPY" },
		{ B_OP_OVER, "B_OP_OVER" },
		{ B_OP_ERASE, "B_OP_ERASE" },
		{ B_OP_BLEND, "B_OP_BLEND" }
	};
	static const pattern kStripes
		= {{ 0xcc, 0x66, 0x33, 0x99, 0xcc, 0x66, 0x33, 0x99 }};
	for (uint32 i = 0; i < B_COUNT_OF(kModes); i++) {
		for (int32 what = 0; what < SHAPES; what++) {
			for (int32 striped = 0; striped < (what < TEXT ? 2 : 1); striped++) {
				char name[100];
				snprintf(name, sizeof(name), "%s, %s%s", kShapes[what],
					kModes[i].name, striped ? ", stripes" : "");
				ShapeDrawing((shape)what, kModes[i].mode,
					striped ? kStripes : B_SOLID_HIGH).Check(name,
						IN_FILLED_LAYER);
			}
		}
	}
}


int
main()
{
	setbuf(stdout, NULL);
	BApplication app("application/x-vnd.RenkuOS-layer_transparent_modes_test");

	BBitmap* bitmap = create_bitmap(kBounds, B_RGB32, true);
	BView* view = new BView(kBounds, "mask", B_FOLLOW_NONE, B_WILL_DRAW);
	BPicture mask;
	bitmap->Lock();
	bitmap->AddChild(view);
	view->BeginPicture(&mask);
	view->FillRect(BRect(5, 5, 60, 50));
	view->EndPicture();
	bitmap->Unlock();

	check_bitmaps(NULL);
	check_bitmaps(&mask);
	check_shapes();
	delete bitmap;

	printf("%s: %d of %d cases failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures, sCases);
	return sFailures == 0 ? 0 : 1;
}
