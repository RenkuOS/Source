/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Draws random gradient scenes into an offscreen B_RGBA32 bitmap and prints
	a hash of the pixels for each gradient family and drawing mode.

	The scenes cover linear gradients at many angles (vertical, horizontal,
	nearly so, diagonal, reversed, very short), with up to 8 color stops and
	partially transparent ones, drawn as rects, round rects, ellipses,
	triangles, polygons, arcs and stroked shapes at odd sizes and fractional
	offsets, under identity, translating, scaling, rotating and shearing view
	transforms, unclipped, constrained to a region of several rects or
	clipped to a picture. The destination starts with random pixels. The
	other gradient types (radial, radial focus, diamond, conic) get scenes
	of their own.

	There is no reference in the test itself: run it under two app_servers
	and compare the output, which must be identical.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AffineTransform.h>
#include <Application.h>
#include <Bitmap.h>
#include <GradientConic.h>
#include <GradientDiamond.h>
#include <GradientLinear.h>
#include <GradientRadial.h>
#include <GradientRadialFocus.h>
#include <Picture.h>
#include <Region.h>
#include <View.h>


static const int32 kWidth = 211;
static const int32 kHeight = 157;
static const int32 kCases = 24;
static const int32 kOpsPerCase = 24;


struct mode_info {
	drawing_mode	mode;
	source_alpha	alphaSource;
	alpha_function	alphaFunction;
	const char*		name;
};


static const mode_info kModes[] = {
	{ B_OP_COPY, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "copy" },
	{ B_OP_OVER, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "over" },
	{ B_OP_ERASE, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "erase" },
	{ B_OP_INVERT, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "invert" },
	{ B_OP_ADD, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "add" },
	{ B_OP_SUBTRACT, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "subtract" },
	{ B_OP_BLEND, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "blend" },
	{ B_OP_MIN, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "min" },
	{ B_OP_MAX, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "max" },
	{ B_OP_SELECT, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "select" },
	{ B_OP_ALPHA, B_PIXEL_ALPHA, B_ALPHA_OVERLAY, "alpha pixel overlay" },
	{ B_OP_ALPHA, B_PIXEL_ALPHA, B_ALPHA_COMPOSITE, "alpha pixel composite" },
	{ B_OP_ALPHA, B_CONSTANT_ALPHA, B_ALPHA_OVERLAY,
		"alpha constant overlay" },
	{ B_OP_ALPHA, B_CONSTANT_ALPHA, B_ALPHA_COMPOSITE,
		"alpha constant composite" },
};
static const int32 kModeCount = sizeof(kModes) / sizeof(kModes[0]);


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


//! A coordinate that is often whole, sometimes half or a random fraction.
static float
random_coordinate(int32 min, int32 max)
{
	float value = random_range(min, max);
	switch (random_value() % 4) {
		case 0:
			return value + 0.5f;
		case 1:
			return value + (random_value() % 1000) / 1000.0f;
		default:
			return value;
	}
}


static rgb_color
random_color()
{
	rgb_color color;
	color.red = (uint8)random_value();
	color.green = (uint8)random_value();
	color.blue = (uint8)random_value();
	switch (random_value() % 3) {
		case 0:
			color.alpha = 255;
			break;
		case 1:
			color.alpha = 0;
			break;
		default:
			color.alpha = (uint8)random_value();
			break;
	}
	return color;
}


static void
add_stops(BGradient& gradient)
{
	int32 count = random_range(1, 8);
	for (int32 i = 0; i < count; i++) {
		float offset = count == 1 ? random_range(0, 255)
			: random_range(0, 3) == 0 ? (i == 0 ? 0 : 255)
			: random_range(0, 255);
		gradient.AddColor(random_color(), offset);
	}
	gradient.SortColorStopsByOffset();
}


//! A linear gradient with a typical (or nasty) direction.
static BGradientLinear*
random_linear_gradient()
{
	BPoint start(random_coordinate(-40, kWidth + 40),
		random_coordinate(-40, kHeight + 40));
	BPoint end = start;
	float length = random_range(0, 5) == 0 ? random_range(0, 3)
		: random_range(4, 400);
	switch (random_value() % 9) {
		case 0:
			end.y += length;
			break;
		case 1:
			end.y -= length;
			break;
		case 2:
			end.x += length;
			break;
		case 3:
			end.x -= length;
			break;
		case 4:
			// nearly vertical
			end.y += length;
			end.x += length / 600.0f;
			break;
		case 5:
			// nearly horizontal
			end.x += length;
			end.y -= length / 600.0f;
			break;
		case 6:
			end.x += length;
			end.y += length;
			break;
		default:
			end.x += random_coordinate(-200, 200);
			end.y += random_coordinate(-200, 200);
			break;
	}
	BGradientLinear* gradient = new BGradientLinear(start, end);
	add_stops(*gradient);
	return gradient;
}


static BGradient*
random_other_gradient()
{
	BPoint center(random_coordinate(-20, kWidth + 20),
		random_coordinate(-20, kHeight + 20));
	BGradient* gradient;
	switch (random_value() % 4) {
		case 0:
			gradient = new BGradientRadial(center, random_range(1, 150));
			break;
		case 1:
			gradient = new BGradientRadialFocus(center, random_range(1, 150),
				BPoint(center.x + random_range(-30, 30),
					center.y + random_range(-30, 30)));
			break;
		case 2:
			gradient = new BGradientDiamond(center);
			break;
		default:
			gradient = new BGradientConic(center, random_range(0, 359));
			break;
	}
	add_stops(*gradient);
	return gradient;
}


static BRect
random_rect()
{
	float left = random_coordinate(-30, kWidth);
	float top = random_coordinate(-30, kHeight);
	BRect rect(left, top, left + random_coordinate(0, 120),
		top + random_coordinate(0, 100));
	if (random_range(0, 9) == 0) {
		// one pixel wide or high
		if (random_value() & 1)
			rect.right = rect.left;
		else
			rect.bottom = rect.top;
	}
	return rect;
}


static void
draw_op(BView* view, const BGradient& gradient)
{
	BRect rect = random_rect();
	switch (random_value() % 8) {
		case 0:
		case 1:
		case 2:
			view->FillRect(rect, gradient);
			break;
		case 3:
			view->FillRoundRect(rect, random_range(1, 12), random_range(1, 12),
				gradient);
			break;
		case 4:
			view->FillEllipse(rect, gradient);
			break;
		case 5:
		{
			BPoint points[5];
			for (int32 i = 0; i < 5; i++) {
				points[i] = BPoint(random_coordinate(-20, kWidth + 20),
					random_coordinate(-20, kHeight + 20));
			}
			if (random_value() & 1)
				view->FillTriangle(points[0], points[1], points[2], gradient);
			else
				view->FillPolygon(points, 5, gradient);
			break;
		}
		case 6:
			view->FillArc(rect, random_range(0, 359), random_range(1, 359),
				gradient);
			break;
		default:
			view->SetPenSize(random_range(1, 9));
			if (random_value() & 1)
				view->StrokeRect(rect, gradient);
			else {
				view->StrokeLine(rect.LeftTop(), rect.RightBottom(),
					gradient);
			}
			break;
	}
}


static BAffineTransform
random_transform()
{
	switch (random_value() % 7) {
		case 0:
		case 1:
			return B_AFFINE_IDENTITY_TRANSFORM;
		case 2:
			return BAffineTransform::AffineTranslation(random_range(-9, 9),
				random_range(-9, 9));
		case 3:
			return BAffineTransform::AffineTranslation(
				random_coordinate(-9, 9), random_coordinate(-9, 9));
		case 4:
			return BAffineTransform::AffineScaling(
				random_range(3, 30) / 10.0, random_range(3, 30) / 10.0);
		case 5:
			return BAffineTransform::AffineRotation(
				random_range(-314, 314) / 100.0);
		default:
		{
			BAffineTransform transform;
			transform.shx = random_range(0, 1) ? 1e-30
				: random_range(-5, 5) / 10.0;
			return transform;
		}
	}
}


static void
draw_ops(BView* view, bool linear, int32 count)
{
	for (int32 i = 0; i < count; i++) {
		BGradient* gradient = linear ? (BGradient*)random_linear_gradient()
			: random_other_gradient();
		draw_op(view, *gradient);
		delete gradient;
	}
}


static void
draw_case(BView* view, const mode_info& mode, bool linear)
{
	// pushed states inherit the transform and clipping, so reset them first
	view->SetTransform(B_AFFINE_IDENTITY_TRANSFORM);
	view->ConstrainClippingRegion(NULL);
	view->PushState();

	uint32 clip = random_value() % 4;
	if (clip == 1 || clip == 2) {
		BRegion region;
		for (int32 count = random_range(1, 6); count > 0; count--) {
			int32 left = random_range(-8, kWidth);
			int32 top = random_range(-8, kHeight);
			region.Include(BRect(left, top, left + random_range(0, 70),
				top + random_range(0, 70)));
		}
		view->ConstrainClippingRegion(&region);
	} else if (clip == 3) {
		view->BeginPicture(new BPicture);
		for (int32 count = random_range(1, 5); count > 0; count--)
			view->FillEllipse(random_rect());
		BPicture* picture = view->EndPicture();
		view->ClipToPicture(picture, BPoint(random_range(-10, 10),
			random_range(-10, 10)));
		delete picture;
	}

	view->SetDrawingMode(mode.mode);
	view->SetBlendingMode(mode.alphaSource, mode.alphaFunction);
	view->SetHighColor(random_color());
	view->SetLowColor(random_color());
	view->SetTransform(random_transform());
	draw_ops(view, linear, kOpsPerCase);

	view->PopState();
	view->Sync();
}


static void
fill_destination(BBitmap* bitmap)
{
	uint8* bits = (uint8*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength(); i++)
		bits[i] = (uint8)random_value();
}


static uint32
hash_bits(BBitmap* bitmap, uint32 hash)
{
	// FNV-1a
	const uint8* bits = (const uint8*)bitmap->Bits();
	for (size_t i = 0; i < bitmap->BitsLength(); i++)
		hash = (hash ^ bits[i]) * 16777619u;
	return hash;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-GradientHashTest");

	BRect bounds(0, 0, kWidth - 1, kHeight - 1);
	BBitmap* bitmap = new BBitmap(bounds, B_RGBA32, true);
	BView* view = new BView(bounds, "gradients", 0, 0);
	bitmap->AddChild(view);

	uint32 total = 2166136261u;
	for (int32 linear = 1; linear >= 0; linear--) {
		for (int32 m = 0; m < kModeCount; m++) {
			uint32 hash = 2166136261u;
			for (int32 i = 0; i < kCases; i++) {
				sSeed = 0x9e3779b9u * (uint32)(1 + i + 100 * m
					+ 10000 * linear);
				fill_destination(bitmap);
				bitmap->Lock();
				draw_case(view, kModes[m], linear != 0);
				bitmap->Unlock();
				hash = hash_bits(bitmap, hash);
			}
			printf("%-6s %-26s %08" B_PRIx32 "\n",
				linear != 0 ? "linear" : "other", kModes[m].name, hash);
			total = (total ^ hash) * 16777619u;
		}
	}
	printf("hash %08" B_PRIx32 "\n", total);

	delete bitmap;
	return 0;
}
