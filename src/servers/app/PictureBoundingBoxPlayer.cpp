/*
 * Copyright 2001-2015, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Marc Flerackers (mflerackers@androme.be)
 *		Stefano Ceccherini (stefano.ceccherini@gmail.com)
 *		Marcus Overhagen <marcus@overhagen.de>
 *      Julian Harnath <julian.harnath@rwth-aachen.de>
 */

#include "PictureBoundingBoxPlayer.h"

#include <math.h>
#include <new>
#include <stdio.h>

#include "DrawState.h"
#include "GlobalFontManager.h"
#include "GlyphLayoutEngine.h"
#include "Layer.h"
#include "ServerApp.h"
#include "ServerBitmap.h"
#include "ServerFont.h"
#include "ServerPicture.h"
#include "ServerTokenSpace.h"
#include "View.h"
#include "Window.h"

#include <AutoDeleter.h>
#include <Bitmap.h>
#include <Debug.h>
#include <List.h>
#include <ObjectListPrivate.h>
#include <PicturePlayer.h>
#include <PictureProtocol.h>
#include <Shape.h>
#include <ShapePrivate.h>
#include <StackOrHeapArray.h>


//#define DEBUG_TRACE_BB
#ifdef DEBUG_TRACE_BB
#	define TRACE_BB(text, ...) debug_printf("PBBP: " text, ##__VA_ARGS__)
#else
#	define TRACE_BB(text, ...)
#endif


typedef PictureBoundingBoxPlayer::State BoundingBoxState;


static void get_polygon_frame(const BPoint* points, int32 numPoints,
	BRect* frame);


// #pragma mark - PictureBoundingBoxPlayer::State


class PictureBoundingBoxPlayer::State {
public:
	State(const DrawState* drawState, BRect* boundingBox)
		:
		fDrawState(drawState->Squash()),
		fBoundingBox(boundingBox)
	{
		fBoundingBox->Set(INT_MAX, INT_MAX, INT_MIN, INT_MIN);
	}

	~State()
	{
	}

	DrawState* GetDrawState()
	{
		return fDrawState.Get();
	}

	void PushDrawState()
	{
		DrawState* previousState = fDrawState.Detach();
		DrawState* newState = previousState->PushState();
		if (newState == NULL)
			newState = previousState;

		fDrawState.SetTo(newState);
	}

	void PopDrawState()
	{
		if (fDrawState->PreviousState() != NULL)
			fDrawState.SetTo(fDrawState->PopState());
	}

	SimpleTransform PenToLocalTransform() const
	{
		SimpleTransform transform;
		fDrawState->Transform(transform);
		return transform;
	}

	void IncludeRect(BRect rect)
	{
		if (!fDrawState->CombinedTransform().IsIdentity()) {
			// Painter rounds to whole pixels before it applies the transform,
			// which might enlarge them.
			rect.left--;
			rect.top--;
			rect.right += 2;
			rect.bottom += 2;

			BPoint corners[4] = { rect.LeftTop(), rect.RightTop(),
				rect.LeftBottom(), rect.RightBottom() };
			for (int32 i = 0; i < 4; i++)
				ApplyAffineTransform(corners[i]);
			get_polygon_frame(corners, 4, &rect);
		}

		*fBoundingBox = (*fBoundingBox) | rect;
	}

	//!	Like Painter, this transforms around the current origin.
	void ApplyAffineTransform(BPoint& point) const
	{
		BPoint origin(0, 0);
		PenToLocalTransform().Apply(&origin);
		origin.Set((int32)origin.x, (int32)origin.y);

		point -= origin;
		fDrawState->CombinedTransform().Apply(&point);
		point += origin;
	}

private:
	ObjectDeleter<DrawState>
				fDrawState;
	BRect*		fBoundingBox;
};


// #pragma mark - Picture playback hooks


class BoundingBoxCallbacks: public BPrivate::PicturePlayerCallbacks {
public:
	BoundingBoxCallbacks(BoundingBoxState* const state,
		BObjectList<ServerPicture>* pictures);

	virtual void MovePenBy(const BPoint& where);
	virtual void StrokeLine(const BPoint& start, const BPoint& end);
	virtual void DrawRect(const BRect& rect, bool fill);
	virtual void DrawRoundRect(const BRect& rect, const BPoint& radii, bool fill);
	virtual void DrawBezier(const BPoint controlPoints[4], bool fill);
	virtual void DrawArc(const BPoint& center, const BPoint& radii, float startTheta,
		float arcTheta, bool fill);
	virtual void DrawEllipse(const BRect& rect, bool fill);
	virtual void DrawPolygon(size_t numPoints, const BPoint points[], bool isClosed, bool fill);
	virtual void DrawShape(const BShape& shape, bool fill);
	virtual void DrawString(const char* string, size_t length, const escapement_delta& delta);
	virtual void DrawPixels(const BRect& source, const BRect& destination, uint32 width,
		uint32 height, size_t bytesPerRow, color_space pixelFormat, uint32 flags, const void* data,
		size_t length);
	virtual void DrawPicture(const BPoint& where, int32 token);
	virtual void SetClippingRects(size_t numRects, const clipping_rect rects[]);
	virtual void ClipToPicture(int32 token, const BPoint& where, bool clipToInverse);
	virtual void PushState();
	virtual void PopState();
	virtual void EnterStateChange();
	virtual void ExitStateChange();
	virtual void EnterFontState();
	virtual void ExitFontState();
	virtual void SetOrigin(const BPoint& origin);
	virtual void SetPenLocation(const BPoint& location);
	virtual void SetDrawingMode(drawing_mode mode);
	virtual void SetLineMode(cap_mode capMode, join_mode joinMode, float miterLimit);
	virtual void SetPenSize(float size);
	virtual void SetForeColor(const rgb_color& color);
	virtual void SetBackColor(const rgb_color& color);
	virtual void SetStipplePattern(const pattern& pattern);
	virtual void SetScale(float scale);
	virtual void SetFontFamily(const char* familyName, size_t length);
	virtual void SetFontStyle(const char* styleName, size_t length);
	virtual void SetFontSpacing(uint8 spacing);
	virtual void SetFontSize(float size);
	virtual void SetFontRotation(float rotation);
	virtual void SetFontEncoding(uint8 encoding);
	virtual void SetFontFlags(uint32 flags);
	virtual void SetFontShear(float shear);
	virtual void SetFontFace(uint16 face);
	virtual void SetBlendingMode(source_alpha alphaSourceMode, alpha_function alphaFunctionMode);
	virtual void SetTransform(const BAffineTransform& transform);
	virtual void TranslateBy(double x, double y);
	virtual void ScaleBy(double x, double y);
	virtual void RotateBy(double angleRadians);
	virtual void BlendLayer(Layer* layer);
	virtual void ClipToRect(const BRect& rect, bool inverse);
	virtual void ClipToShape(int32 opCount, const uint32 opList[], int32 ptCount,
		const BPoint ptList[], bool inverse);
	virtual void DrawStringLocations(const char* string, size_t length, const BPoint locations[],
		size_t locationCount);
	virtual void DrawRectGradient(const BRect& rect, BGradient& gradient, bool fill);
	virtual void DrawRoundRectGradient(const BRect& rect, const BPoint& radii, BGradient& gradient,
		bool fill);
	virtual void DrawBezierGradient(const BPoint controlPoints[4], BGradient& gradient, bool fill);
	virtual void DrawArcGradient(const BPoint& center, const BPoint& radii, float startTheta,
		float arcTheta, BGradient& gradient, bool fill);
	virtual void DrawEllipseGradient(const BRect& rect, BGradient& gradient, bool fill);
	virtual void DrawPolygonGradient(size_t numPoints, const BPoint points[], bool isClosed,
		BGradient& gradient, bool fill);
	virtual void DrawShapeGradient(const BShape& shape, BGradient& gradient, bool fill);
	virtual void SetFillRule(int32 fillRule);
	virtual void StrokeLineGradient(const BPoint& start, const BPoint& end, BGradient& gradient);

private:
	void _IncludeText(const char* string, size_t length, const escapement_delta* delta,
		const BPoint locations[], size_t locationCount);

private:
	BoundingBoxState* const fState;
	BObjectList<ServerPicture>* const fPictures;
};


BoundingBoxCallbacks::BoundingBoxCallbacks(BoundingBoxState* const state,
	BObjectList<ServerPicture>* pictures)
	:
	fState(state),
	fPictures(pictures)
{
}


static void
get_polygon_frame(const BPoint* points, int32 numPoints, BRect* frame)
{
	ASSERT(numPoints > 0);

	float left = points->x;
	float top = points->y;
	float right = left;
	float bottom = top;

	points++;
	numPoints--;

	while (numPoints--) {
		if (points->x < left)
			left = points->x;
		if (points->x > right)
			right = points->x;
		if (points->y < top)
			top = points->y;
		if (points->y > bottom)
			bottom = points->y;
		points++;
	}

	frame->Set(left, top, right, bottom);
}


static void
expand_rect_for_pen_size(BoundingBoxState* state, BRect& rect,
	bool hasJoins = false)
{
	const DrawState* drawState = state->GetDrawState();
	float extent = drawState->PenSize() / 2.0f;
	if (hasJoins && drawState->LineJoinMode() == B_MITER_JOIN) {
		// A join that exceeds the limit is cut off a bit behind it, see
		// agg::math_stroke::calc_miter().
		extent *= max_c(drawState->MiterLimit(), 1.0f) + 1.0f;
	} else {
		// the corners of square caps
		extent *= M_SQRT2;
	}
	extent += 1.0f;
	rect.InsetBy(-extent, -extent);
}


void
BoundingBoxCallbacks::MovePenBy(const BPoint& delta)
{
	TRACE_BB("%p move pen by %.2f %.2f\n", fState, delta.x, delta.y);

	fState->GetDrawState()->SetPenLocation(
		fState->GetDrawState()->PenLocation() + delta);
}


void
BoundingBoxCallbacks::StrokeLine(const BPoint& _start,
	const BPoint& _end)
{
	TRACE_BB("%p stroke line %.2f %.2f -> %.2f %.2f\n", fState,
		_start.x, _start.y, _end.x, _end.y);

	BPoint start = _start;
	BPoint end = _end;

	const SimpleTransform transform = fState->PenToLocalTransform();
	transform.Apply(&start);
	transform.Apply(&end);

	BRect rect;
	if (start.x <= end.x) {
		rect.left = start.x;
		rect.right = end.x;
	} else {
		rect.left = end.x;
		rect.right = start.x;
	}
	if (start.y <= end.y) {
		rect.top = start.y;
		rect.bottom = end.y;
	} else {
		rect.top = end.y;
		rect.bottom = start.y;
	}

	expand_rect_for_pen_size(fState, rect);
	fState->IncludeRect(rect);

	fState->GetDrawState()->SetPenLocation(_end);
}


//!	Invalid rects are drawn, too, as in make_rect_valid() in DrawingEngine.
static BRect
valid_rect(const BRect& rect)
{
	return BRect(min_c(rect.left, rect.right), min_c(rect.top, rect.bottom),
		max_c(rect.left, rect.right), max_c(rect.top, rect.bottom));
}


void
BoundingBoxCallbacks::DrawRect(const BRect& _rect, bool fill)
{
	TRACE_BB("%p draw rect fill=%d %.2f %.2f %.2f %.2f\n", fState, fill,
		_rect.left, _rect.top, _rect.right, _rect.bottom);

	BRect rect = valid_rect(_rect);
	fState->PenToLocalTransform().Apply(&rect);
	if (!fill)
		expand_rect_for_pen_size(fState, rect);
	fState->IncludeRect(rect);
}


void
BoundingBoxCallbacks::DrawRoundRect(const BRect& _rect,
	const BPoint&, bool fill)
{
	DrawRect(_rect, fill);
}


static void
determine_bounds_bezier(BoundingBoxState* state, const BPoint viewPoints[4],
	BRect& outRect)
{
	// Note: this is an approximation which results in a rectangle which
	// encloses all four control points. That will always enclose the curve,
	// although not necessarily tightly, but it's good enough for the purpose.
	// The exact bounding box of a bezier curve is not trivial to determine,
	// (need to calculate derivative of the curve) and we're going for
	// performance here.
	BPoint points[4];
	state->PenToLocalTransform().Apply(points, viewPoints, 4);
	get_polygon_frame(points, 4, &outRect);
}


void
BoundingBoxCallbacks::DrawBezier(const BPoint viewPoints[4], bool fill)
{
	TRACE_BB("%p draw bezier fill=%d (%.2f %.2f) (%.2f %.2f) "
		"(%.2f %.2f) (%.2f %.2f)\n",
		fState,
		fill,
		viewPoints[0].x, viewPoints[0].y,
		viewPoints[1].x, viewPoints[1].y,
		viewPoints[2].x, viewPoints[2].y,
		viewPoints[3].x, viewPoints[3].y);

	BRect rect;
	determine_bounds_bezier(fState, viewPoints, rect);
	if (!fill)
		expand_rect_for_pen_size(fState, rect, true);
	fState->IncludeRect(rect);
}


void
BoundingBoxCallbacks::DrawEllipse(const BRect& _rect, bool fill)
{
	TRACE_BB("%p draw ellipse fill=%d (%.2f %.2f) (%.2f %.2f)\n", fState, fill,
		_rect.left, _rect.top, _rect.right, _rect.bottom);

	BRect rect = valid_rect(_rect);
	fState->PenToLocalTransform().Apply(&rect);
	if (!fill)
		expand_rect_for_pen_size(fState, rect);
	else {
		// Arcs may reach a little beyond the rect.
		rect.InsetBy(-1, -1);
	}
	fState->IncludeRect(rect);
}


void
BoundingBoxCallbacks::DrawArc(const BPoint& center,
	const BPoint& radii, float, float, bool fill)
{
	BRect rect(center.x - radii.x, center.y - radii.y,
		center.x + radii.x - 1, center.y + radii.y - 1);
	DrawEllipse(rect, fill);
}


static void
determine_bounds_polygon(BoundingBoxState* state, int32 numPoints,
	const BPoint* viewPoints, BRect& outRect)
{
	if (numPoints <= 0)
		return;

	BStackOrHeapArray<BPoint, 200> points(numPoints);
	state->PenToLocalTransform().Apply(points, viewPoints, numPoints);
	get_polygon_frame(points, numPoints, &outRect);
}


void
BoundingBoxCallbacks::DrawPolygon(size_t numPoints,
	const BPoint viewPoints[], bool, bool fill)
{
	TRACE_BB("%p draw polygon fill=%d (%ld points)\n", fState, fill, numPoints);
	if (numPoints == 0)
		return;

	BRect rect;
	determine_bounds_polygon(fState, numPoints, viewPoints, rect);
	if (!fill)
		expand_rect_for_pen_size(fState, rect, true);
	fState->IncludeRect(rect);
}


static BRect
determine_bounds_shape(const BShape& shape)
{
	// This encloses all points, and with them everything but the arcs.
	BRect bounds = shape.Bounds();

	const shape_data* data
		= BShape::Private(const_cast<BShape&>(shape)).PrivateData();
	int32 index = 0;
	for (int32 i = 0; i < data->opCount; i++) {
		const uint32 op = data->opList[i] & 0xff000000;
		const int32 count = data->opList[i] & 0x00ffffff;
		if ((op & OP_MOVETO) != 0)
			index++;
		if (count > data->ptCount - index)
			break;

		if ((op & (OP_LARGE_ARC_TO_CW | OP_LARGE_ARC_TO_CCW
				| OP_SMALL_ARC_TO_CW | OP_SMALL_ARC_TO_CCW)) != 0
			&& index > 0) {
			for (int32 arc = index; arc + 3 <= index + count; arc += 3) {
				const BPoint start = data->ptList[arc - 1];
				const BPoint radii = data->ptList[arc];
				const BPoint end = data->ptList[arc + 2];
				const float minRadius = min_c(fabsf(radii.x), fabsf(radii.y));
				const float maxRadius = max_c(fabsf(radii.x), fabsf(radii.y));
				if (minRadius == 0)
					continue;

				// No two points of an ellipse are further apart than this. AGG
				// enlarges radii that are too small up to sqrt(10) times,
				// beyond that it draws a line.
				float scale = hypotf(end.x - start.x, end.y - start.y)
					/ (2 * minRadius);
				scale = min_c(max_c(scale, 1.0f), 3.2f);
				const float extent = 2 * maxRadius * scale;
				bounds = bounds | BRect(end.x - extent, end.y - extent,
					end.x + extent, end.y + extent);
			}
		}
		index += count;
	}

	return bounds;
}


void
BoundingBoxCallbacks::DrawShape(const BShape& shape, bool fill)
{
	BRect rect = determine_bounds_shape(shape);

	TRACE_BB("%p stroke shape (bounds %.2f %.2f %.2f %.2f)\n", fState,
		rect.left, rect.top, rect.right, rect.bottom);

	// Shapes are offset by the pen location, see ShapePainter::Draw().
	const DrawState* drawState = fState->GetDrawState();
	BPoint offset = drawState->PenLocation();
	fState->PenToLocalTransform().Apply(&offset);
	const float scale = drawState->CombinedScale();
	rect.Set(rect.left * scale + offset.x, rect.top * scale + offset.y,
		rect.right * scale + offset.x, rect.bottom * scale + offset.y);

	if (!fill)
		expand_rect_for_pen_size(fState, rect, true);
	fState->IncludeRect(rect);
}


/*!	Determines the bounds of a text and where it ends, before the rotation and
	shear of the font are applied. Given locations are not subject to these, so
	they are mapped to where the transform puts them back in place.
*/
class TextBoundsConsumer {
public:
	TextBoundsConsumer(const Transformable* locationTransform)
		:
		fBounds(INT_MAX, INT_MAX, INT_MIN, INT_MIN),
		fEnd(0, 0),
		fLocationTransform(locationTransform),
		fOffsetX(0),
		fOffsetY(0)
	{
	}

	bool NeedsVector() { return false; }
	void Start() {}

	void Finish(double x, double y)
	{
		fEnd.Set(x + fOffsetX, y + fOffsetY);
	}

	void ConsumeEmptyGlyph(int32 index, uint32 charCode, double x, double y)
	{
		_MapLocation(x, y);
	}

	bool ConsumeGlyph(int32 index, uint32 charCode, const GlyphCache* glyph,
		FontCacheEntry* entry, double x, double y, double advanceX,
		double advanceY)
	{
		_MapLocation(x, y);

		const agg::rect_i& r = glyph->bounds;
		if (r.is_valid()) {
			fBounds = fBounds | BRect(r.x1 + x, r.y1 + y, r.x2 + x + 1,
				r.y2 + y + 1);
		}
		return true;
	}

	const BRect& Bounds() const { return fBounds; }
	const BPoint& End() const { return fEnd; }

private:
	void _MapLocation(double& x, double& y)
	{
		if (fLocationTransform == NULL)
			return;

		const double locationX = x;
		const double locationY = y;
		fLocationTransform->InverseTransform(&x, &y);
		fOffsetX = x - locationX;
		fOffsetY = y - locationY;
	}

private:
	BRect					fBounds;
	BPoint					fEnd;
	const Transformable*	fLocationTransform;
	double					fOffsetX;
	double					fOffsetY;
};


/*!	Includes a text at the pen location or, if given, at the \a locations, and
	moves the pen to its end. See AGGTextRenderer for how it is drawn.
*/
void
BoundingBoxCallbacks::_IncludeText(const char* string, size_t length,
	const escapement_delta* delta, const BPoint locations[], size_t locationCount)
{
	DrawState* const drawState = fState->GetDrawState();
	const ServerFont font = drawState->Font();
	const Transformable transform(font.EmbeddedTransformation());

	TextBoundsConsumer consumer(locations != NULL ? &transform : NULL);
	if (!GlyphLayoutEngine::LayoutGlyphs(consumer, font, string, length,
			locations != NULL ? (int32)locationCount : INT32_MAX, delta,
			font.Spacing(), locations)) {
		return;
	}

	BPoint offset(0, 0);
	if (locations == NULL) {
		offset = drawState->PenLocation();
		fState->PenToLocalTransform().Apply(&offset);
	}

	BPoint end = consumer.End();
	BRect bounds = consumer.Bounds();
	if (bounds.IsValid()) {
		const float halfLineWidth = font.Size() / 24;
		if ((font.Face() & B_UNDERSCORE_FACE) != 0) {
			const float y = end.y + 2;
			bounds = bounds | BRect(bounds.left, y - halfLineWidth,
				bounds.right, y + halfLineWidth);
		}
		if ((font.Face() & B_STRIKEOUT_FACE) != 0) {
			font_height height;
			font.GetHeight(height);
			const float y = end.y - (height.ascent + height.descent) / 4;
			bounds = bounds | BRect(bounds.left, y - halfLineWidth,
				bounds.right, y + halfLineWidth);
		}

		// One pixel is for rounded locations. The outline for a false bold
		// font has miter joins with AGG's default limit of 4.
		const float inset = -1 - 4 * fabsf(font.FalseBoldWidth());
		bounds.InsetBy(inset, inset);

		bounds = transform.TransformBounds(bounds);
		bounds.OffsetBy(offset);
		fState->IncludeRect(bounds);
	}

	transform.Transform(&end);
	end += offset;
	fState->ApplyAffineTransform(end);
	SimpleTransform localToPen;
	drawState->InverseTransform(localToPen);
	localToPen.Apply(&end);
	drawState->SetPenLocation(end);
}


void
BoundingBoxCallbacks::DrawString(const char* string, size_t length,
	const escapement_delta& delta)
{
	TRACE_BB("%p string '%s'\n", fState, string);

	_IncludeText(string, length, &delta, NULL, 0);
}


void
BoundingBoxCallbacks::DrawPixels(const BRect&, const BRect& _dest,
	uint32, uint32, size_t, color_space, uint32, const void*, size_t)
{
	TRACE_BB("%p pixels (dest %.2f %.2f %.2f %.2f)\n", fState,
		_dest.left, _dest.top, _dest.right, _dest.bottom);

	BRect dest = _dest;
	fState->PenToLocalTransform().Apply(&dest);
	fState->IncludeRect(dest);
}


void
BoundingBoxCallbacks::DrawPicture(const BPoint& where, int32 token)
{
	TRACE_BB("%p picture\n", fState);

	if (fPictures == NULL)
		return;

	BReference<ServerPicture> picture(fPictures->ItemAt(token), false);
	if (picture == NULL)
		return;

	fState->PushDrawState();
	fState->GetDrawState()->SetOrigin(where);

	fState->PushDrawState();
	PictureBoundingBoxPlayer::Play(picture, fState);
	fState->PopDrawState();

	fState->PopDrawState();
}


void
BoundingBoxCallbacks::SetClippingRects(size_t numRects, const clipping_rect rects[])
{
	TRACE_BB("%p clipping rects (%ld rects)\n", fState, numRects);

	// TODO
	(void)rects;
	(void)numRects;
}


void
BoundingBoxCallbacks::ClipToPicture(int32 pictureToken, const BPoint& where,
	bool clipToInverse)
{
	TRACE_BB("%p clip to picture (unimplemented)\n", fState);

	// TODO
}


void
BoundingBoxCallbacks::PushState()
{
	TRACE_BB("%p push state\n", fState);

	fState->PushDrawState();
}


void
BoundingBoxCallbacks::PopState()
{
	TRACE_BB("%p pop state\n", fState);

	fState->PopDrawState();
}


void
BoundingBoxCallbacks::EnterStateChange()
{
}


void
BoundingBoxCallbacks::ExitStateChange()
{
}


void
BoundingBoxCallbacks::EnterFontState()
{
}


void
BoundingBoxCallbacks::ExitFontState()
{
}


void
BoundingBoxCallbacks::SetOrigin(const BPoint& pt)
{
	TRACE_BB("%p set origin %.2f %.2f\n", , pt.x, pt.y);
	fState->GetDrawState()->SetOrigin(pt);
}


void
BoundingBoxCallbacks::SetPenLocation(const BPoint& pt)
{
	TRACE_BB("%p set pen location %.2f %.2f\n", fState, pt.x, pt.y);
	fState->GetDrawState()->SetPenLocation(pt);
}


void
BoundingBoxCallbacks::SetDrawingMode(drawing_mode)
{
}


void
BoundingBoxCallbacks::SetLineMode(cap_mode capMode, join_mode joinMode,
	float miterLimit)
{
	DrawState* drawState = fState->GetDrawState();
	drawState->SetLineCapMode(capMode);
	drawState->SetLineJoinMode(joinMode);
	drawState->SetMiterLimit(miterLimit);
}


void
BoundingBoxCallbacks::SetPenSize(float size)
{
	TRACE_BB("%p set pen size %.2f\n", fState, size);

	fState->GetDrawState()->SetPenSize(size);
}


void
BoundingBoxCallbacks::SetForeColor(const rgb_color& color)
{
	fState->GetDrawState()->SetHighColor(color);
}


void
BoundingBoxCallbacks::SetBackColor(const rgb_color& color)
{
	fState->GetDrawState()->SetLowColor(color);
}


void
BoundingBoxCallbacks::SetStipplePattern(const pattern& _pattern)
{
	fState->GetDrawState()->SetPattern(Pattern(_pattern));
}


void
BoundingBoxCallbacks::SetScale(float scale)
{
	fState->GetDrawState()->SetScale(scale);
}


void
BoundingBoxCallbacks::SetFontFamily(const char* _family, size_t length)
{
	BString family(_family, length);
	gFontManager->Lock();
	FontStyle* fontStyle = gFontManager->GetStyleByIndex(family, 0);
	ServerFont font;
	font.SetStyle(fontStyle);
	gFontManager->Unlock();
	fState->GetDrawState()->SetFont(font, B_FONT_FAMILY_AND_STYLE);
}


void
BoundingBoxCallbacks::SetFontStyle(const char* _style, size_t length)
{
	BString style(_style, length);
	ServerFont font(fState->GetDrawState()->Font());
	gFontManager->Lock();
	FontStyle* fontStyle = gFontManager->GetStyle(font.Family(), style);
	font.SetStyle(fontStyle);
	gFontManager->Unlock();
	fState->GetDrawState()->SetFont(font, B_FONT_FAMILY_AND_STYLE);
}


void
BoundingBoxCallbacks::SetFontSpacing(uint8 spacing)
{
	ServerFont font;
	font.SetSpacing(spacing);
	fState->GetDrawState()->SetFont(font, B_FONT_SPACING);
}


void
BoundingBoxCallbacks::SetFontSize(float size)
{
	ServerFont font;
	font.SetSize(size);
	fState->GetDrawState()->SetFont(font, B_FONT_SIZE);
}


void
BoundingBoxCallbacks::SetFontRotation(float rotation)
{
	ServerFont font;
	font.SetRotation(rotation);
	fState->GetDrawState()->SetFont(font, B_FONT_ROTATION);
}


void
BoundingBoxCallbacks::SetFontEncoding(uint8 encoding)
{
	ServerFont font;
	font.SetEncoding(encoding);
	fState->GetDrawState()->SetFont(font, B_FONT_ENCODING);
}


void
BoundingBoxCallbacks::SetFontFlags(uint32 flags)
{
	ServerFont font;
	font.SetFlags(flags);
	fState->GetDrawState()->SetFont(font, B_FONT_FLAGS);
}


void
BoundingBoxCallbacks::SetFontShear(float shear)
{
	ServerFont font;
	font.SetShear(shear * (180 / M_PI) + 90);
	fState->GetDrawState()->SetFont(font, B_FONT_SHEAR);
}


void
BoundingBoxCallbacks::SetFontFace(uint16 face)
{
	ServerFont font;
	font.SetFace(face);
	fState->GetDrawState()->SetFont(font, B_FONT_FACE);
}


void
BoundingBoxCallbacks::SetBlendingMode(source_alpha, alpha_function)
{
}


void
BoundingBoxCallbacks::SetTransform(const BAffineTransform& transform)
{
	TRACE_BB("%p transform\n", fState);
	fState->GetDrawState()->SetTransform(transform);
}


void
BoundingBoxCallbacks::TranslateBy(double x, double y)
{
	TRACE_BB("%p translate\n", fState);
	BAffineTransform transform = fState->GetDrawState()->Transform();
	transform.PreTranslateBy(x, y);
	fState->GetDrawState()->SetTransform(transform);
}


void
BoundingBoxCallbacks::ScaleBy(double x, double y)
{
	TRACE_BB("%p scale\n", fState);
	BAffineTransform transform = fState->GetDrawState()->Transform();
	transform.PreScaleBy(x, y);
	fState->GetDrawState()->SetTransform(transform);
}


void
BoundingBoxCallbacks::RotateBy(double angleRadians)
{
	TRACE_BB("%p rotate\n", fState);
	BAffineTransform transform = fState->GetDrawState()->Transform();
	transform.PreRotateBy(angleRadians);
	fState->GetDrawState()->SetTransform(transform);
}


void
BoundingBoxCallbacks::BlendLayer(Layer* layer)
{
	TRACE_BB("%p nested layer\n", fState);

	// What the nested layer changes stays in effect after it.
	PictureBoundingBoxPlayer::Play(layer, fState);
}


void
BoundingBoxCallbacks::DrawRectGradient(const BRect& _rect, BGradient& gradient, bool fill)
{
	TRACE_BB("%p draw rect gradient fill=%d %.2f %.2f %.2f %.2f\n", fState, fill,
		_rect.left, _rect.top, _rect.right, _rect.bottom);

	BRect rect = valid_rect(_rect);
	const SimpleTransform transform = fState->PenToLocalTransform();
	transform.Apply(&rect);
	transform.Apply(&gradient);
	if (!fill)
		expand_rect_for_pen_size(fState, rect);
	fState->IncludeRect(rect);
}


void
BoundingBoxCallbacks::DrawRoundRectGradient(const BRect& rect, const BPoint& radii,
	BGradient& gradient, bool fill)
{
	TRACE_BB("%p draw round rect gradient fill=%d %.2f %.2f %.2f %.2f\n", fState, fill,
		rect.left, rect.top, rect.right, rect.bottom);
	DrawRectGradient(rect, gradient, fill);
}


void
BoundingBoxCallbacks::DrawBezierGradient(const BPoint controlPoints[4], BGradient& gradient,
	bool fill)
{
	TRACE_BB("%p draw bezier gradient fill=%d (%.2f %.2f) (%.2f %.2f) "
		"(%.2f %.2f) (%.2f %.2f)\n",
		fState,
		fill,
		viewPoints[0].x, viewPoints[0].y,
		viewPoints[1].x, viewPoints[1].y,
		viewPoints[2].x, viewPoints[2].y,
		viewPoints[3].x, viewPoints[3].y);

	BRect rect;
	determine_bounds_bezier(fState, controlPoints, rect);
	fState->PenToLocalTransform().Apply(&gradient);
	if (!fill)
		expand_rect_for_pen_size(fState, rect, true);
	fState->IncludeRect(rect);
}


void
BoundingBoxCallbacks::DrawEllipseGradient(const BRect& _rect, BGradient& gradient, bool fill)
{
	TRACE_BB("%p draw ellipse gradient fill=%d (%.2f %.2f) (%.2f %.2f)\n", fState, fill,
		_rect.left, _rect.top, _rect.right, _rect.bottom);

	BRect rect = valid_rect(_rect);
	const SimpleTransform transform = fState->PenToLocalTransform();
	transform.Apply(&rect);
	transform.Apply(&gradient);
	if (!fill)
		expand_rect_for_pen_size(fState, rect);
	else {
		// Arcs may reach a little beyond the rect.
		rect.InsetBy(-1, -1);
	}
	fState->IncludeRect(rect);
}


void
BoundingBoxCallbacks::DrawArcGradient(const BPoint& center, const BPoint& radii, float startTheta,
	float arcTheta, BGradient& gradient, bool fill)
{
	BRect rect(center.x - radii.x, center.y - radii.y,
		center.x + radii.x - 1, center.y + radii.y - 1);
	DrawEllipseGradient(rect, gradient, fill);
}


void
BoundingBoxCallbacks::DrawPolygonGradient(size_t numPoints, const BPoint points[], bool isClosed,
	BGradient& gradient, bool fill)
{
	TRACE_BB("%p draw polygon fill=%d (%ld points)\n", fState, fill, numPoints);
	if (numPoints <= 0)
		return;

	BRect rect;
	determine_bounds_polygon(fState, numPoints, points, rect);
	fState->PenToLocalTransform().Apply(&gradient);
	if (!fill)
		expand_rect_for_pen_size(fState, rect, true);
	fState->IncludeRect(rect);
}


void
BoundingBoxCallbacks::DrawShapeGradient(const BShape& shape, BGradient& gradient, bool fill)
{
	DrawShape(shape, fill);
}


void
BoundingBoxCallbacks::ClipToRect(const BRect& rect, bool inverse)
{
	// TODO
}


void
BoundingBoxCallbacks::ClipToShape(int32 opCount, const uint32 opList[], int32 ptCount,
	const BPoint ptList[], bool inverse)
{
	// TODO
}


void
BoundingBoxCallbacks::DrawStringLocations(const char* string, size_t length,
	const BPoint locations[], size_t locationCount)
{
	if (locationCount == 0)
		return;

	BStackOrHeapArray<BPoint, 200> localLocations(locationCount);
	if (!localLocations.IsValid())
		return;

	fState->PenToLocalTransform().Apply(localLocations, locations, locationCount);
	_IncludeText(string, length, NULL, localLocations, locationCount);
}


void
BoundingBoxCallbacks::SetFillRule(int32 fillRule)
{
	// TODO
}


void
BoundingBoxCallbacks::StrokeLineGradient(const BPoint& start, const BPoint& end,
	BGradient& gradient)
{
	TRACE_BB("%p stroke line gradient %.2f %.2f -> %.2f %.2f\n", fState,
		start.x, start.y, end.x, end.y);
	const SimpleTransform transform = fState->PenToLocalTransform();
	transform.Apply(&gradient);
	StrokeLine(start, end);
}


/*!	Plays the picture in a copy of \a drawState itself, as for a layer. If it is
	drawn in a pushed state, the caller must pass one.
*/
/* static */ void
PictureBoundingBoxPlayer::Play(ServerPicture* picture,
	const DrawState* drawState, BRect* outBoundingBox)
{
	State state(drawState, outBoundingBox);
	Play(picture, &state);
}


/* static */ void
PictureBoundingBoxPlayer::Play(ServerPicture* picture, State* state)
{
	BMallocIO* mallocIO = dynamic_cast<BMallocIO*>(picture->fData.Get());
	if (mallocIO == NULL)
		return;

	BoundingBoxCallbacks callbacks(state, picture->fPictures.Get());

	BPrivate::PicturePlayer player(mallocIO->Buffer(),
		mallocIO->BufferLength(), ServerPicture::PictureList::Private(
			picture->fPictures.Get()).AsBList());
	player.Play(callbacks);
}
