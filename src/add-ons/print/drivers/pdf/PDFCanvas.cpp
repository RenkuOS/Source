/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Turns the drawing commands of a BPicture into objects of a PDF page.
	Coordinates and states work as in ServerPicture.cpp and DrawState.cpp of
	app_server.

	shortcut: gradients become one color and patterns a mix of the two colors;
	upgrade when PDFium can create shadings.
	shortcut: PDFium cannot clip one object. Rectangles are cut to the frame of
	the clipping region, everything else is only left out when it is outside of
	that frame. Clipping to a shape or a picture does nothing.
*/


#include "PDFCanvas.h"

#include <algorithm>

#include <math.h>
#include <string.h>

#include <Bitmap.h>
#include <DataIO.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Gradient.h>
#include <Path.h>
#include <Picture.h>
#include <String.h>

#include <agg_bezier_arc.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <StackOrHeapArray.h>
#include <utf8_functions.h>


// app_server uses these families, in this order, for characters that a font
// does not have
static const char* const kFallbackFamilies[] = {
	"Noto Sans", "Noto Sans Thai", "Noto Sans CJK JP", "Noto Sans Cherokee",
	"Noto Sans Symbols", "Noto Sans Symbols 2", "Noto Emoji"
};

static const int32 kMaxPictureDepth = 32;
static const float kThinnestLine = 0.25;


// #pragma mark - PDFFonts


static std::string
font_key(const char* family, const char* style)
{
	return std::string(family) + '\n' + style;
}


PDFFonts::PDFFonts(FPDF_DOCUMENT document)
	:
	fDocument(document)
{
	// in the order of app_server: the first file of a style is the one it uses
	static const directory_which kDirectories[] = {
		B_SYSTEM_FONTS_DIRECTORY, B_SYSTEM_NONPACKAGED_FONTS_DIRECTORY,
		B_USER_FONTS_DIRECTORY, B_USER_NONPACKAGED_FONTS_DIRECTORY
	};
	FT_Library library;
	if (FT_Init_FreeType(&library) != 0)
		return;
	for (size_t i = 0; i < B_COUNT_OF(kDirectories); i++) {
		BPath path;
		if (find_directory(kDirectories[i], &path) != B_OK)
			continue;
		BDirectory directory(path.Path());
		_FindFiles(directory, library);
	}
	FT_Done_FreeType(library);
}


PDFFonts::~PDFFonts()
{
	std::map<std::string, FPDF_FONT>::iterator it = fFonts.begin();
	for (; it != fFonts.end(); it++) {
		if (it->second != NULL)
			FPDFFont_Close(it->second);
	}
}


void
PDFFonts::_FindFiles(BDirectory& directory, FT_Library library)
{
	BEntry entry;
	while (directory.GetNextEntry(&entry) == B_OK) {
		if (entry.IsDirectory()) {
			BDirectory subDirectory(&entry);
			_FindFiles(subDirectory, library);
			continue;
		}
		BPath path;
		FT_Face face;
		if (entry.GetPath(&path) != B_OK
			|| FT_New_Face(library, path.Path(), 0, &face) != 0) {
			continue;
		}
		// PDFium only takes the first font of a file, in its default variation
		if (face->num_faces == 1 && FT_IS_SCALABLE(face)
			&& !FT_HAS_MULTIPLE_MASTERS(face) && face->family_name != NULL
			&& face->style_name != NULL
			&& (FT_Get_FSType_Flags(face)
				& FT_FSTYPE_RESTRICTED_LICENSE_EMBEDDING) == 0) {
			fFiles.insert(std::make_pair(
				font_key(face->family_name, face->style_name), path.Path()));
		}
		FT_Done_Face(face);
	}
}


/*!	Returns the font in the document, or \c NULL when it cannot be embedded. */
FPDF_FONT
PDFFonts::FontFor(const BFont& font)
{
	font_family family;
	font_style style;
	font.GetFamilyAndStyle(&family, &style);
	const std::string key = font_key(family, style);

	std::map<std::string, FPDF_FONT>::iterator known = fFonts.find(key);
	if (known != fFonts.end())
		return known->second;

	FPDF_FONT& result = fFonts[key];
	result = NULL;
	std::map<std::string, std::string>::iterator found = fFiles.find(key);
	if (found == fFiles.end())
		return NULL;

	BFile file(found->second.c_str(), B_READ_ONLY);
	off_t size;
	if (file.GetSize(&size) != B_OK || size <= 0 || size > INT32_MAX)
		return NULL;
	std::vector<uint8> data(size);
	if (file.Read(&data[0], size) != size)
		return NULL;
	result = FPDFText_LoadFont(fDocument, &data[0], size, FPDF_FONT_TRUETYPE,
		true);
	return result;
}


// #pragma mark - PDFCanvas::FlatPicture


/*!	The data of a flattened BPicture, which has the pictures that it uses in
	front of its own data.
*/
struct PDFCanvas::FlatPicture {
	std::vector<FlatPicture> pictures;
	const uint8*	data;
	int32			size;

	bool ReadInt32(const uint8*& position, const uint8* end, int32& value)
	{
		if (end - position < (ssize_t)sizeof(value))
			return false;
		memcpy(&value, position, sizeof(value));
		position += sizeof(value);
		return true;
	}

	status_t SetTo(const uint8*& position, const uint8* end, int32 depth = 0)
	{
		int32 version;
		int32 endianness;
		int32 count;
		if (depth > kMaxPictureDepth || !ReadInt32(position, end, version)
			|| !ReadInt32(position, end, endianness)
			|| !ReadInt32(position, end, count)) {
			return B_BAD_DATA;
		}
		for (int32 i = 0; i < count; i++) {
			pictures.push_back(FlatPicture());
			status_t status = pictures.back().SetTo(position, end, depth + 1);
			if (status != B_OK)
				return status;
		}
		if (!ReadInt32(position, end, size) || size < 0
			|| end - position < size) {
			return B_BAD_DATA;
		}
		data = position;
		position += size;
		return B_OK;
	}
};


// #pragma mark - PDFCanvas::Path


/*!	Builds a path object, from points in the coordinates of the picture. */
class PDFCanvas::Path : public BShapeIterator {
public:
	Path(PDFCanvas& canvas, const BPoint& offset)
		:
		fCanvas(canvas),
		fOffset(offset),
		fScale(1),
		fObject(NULL)
	{
	}

	void SetPosition(const BPoint& offset, float scale)
	{
		fOffset = offset;
		fScale = scale;
	}

	void MoveTo(const BPoint& point)
	{
		const BPoint mapped = _Map(point);
		if (fObject == NULL)
			fObject = FPDFPageObj_CreateNewPath(mapped.x, mapped.y);
		else
			FPDFPath_MoveTo(fObject, mapped.x, mapped.y);
	}

	void LineTo(const BPoint& point)
	{
		const BPoint mapped = _Map(point);
		FPDFPath_LineTo(fObject, mapped.x, mapped.y);
	}

	void CurveTo(const BPoint& control1, const BPoint& control2,
		const BPoint& end)
	{
		const BPoint mapped1 = _Map(control1);
		const BPoint mapped2 = _Map(control2);
		const BPoint mappedEnd = _Map(end);
		FPDFPath_BezierTo(fObject, mapped1.x, mapped1.y, mapped2.x, mapped2.y,
			mappedEnd.x, mappedEnd.y);
	}

	void Close()
	{
		FPDFPath_Close(fObject);
	}

	/*!	Adds the curves of an arc, as (x, y) pairs from AGG. The first point is
		where the arc starts.
	*/
	void ArcTo(const double* values, unsigned count)
	{
		for (unsigned i = 2; i + 5 < count; i += 6) {
			CurveTo(BPoint(values[i], values[i + 1]),
				BPoint(values[i + 2], values[i + 3]),
				BPoint(values[i + 4], values[i + 5]));
		}
	}

	virtual status_t IterateMoveTo(BPoint* point)
	{
		MoveTo(*point);
		return B_OK;
	}

	virtual status_t IterateLineTo(int32 count, BPoint* points)
	{
		_Start();
		for (int32 i = 0; i < count; i++)
			LineTo(points[i]);
		return B_OK;
	}

	virtual status_t IterateBezierTo(int32 count, BPoint* points)
	{
		_Start();
		for (int32 i = 0; i < count; i++, points += 3)
			CurveTo(points[0], points[1], points[2]);
		return B_OK;
	}

	virtual status_t IterateClose()
	{
		if (fObject != NULL)
			Close();
		return B_OK;
	}

	virtual status_t IterateArcTo(float& rx, float& ry, float& angle,
		bool largeArc, bool counterClockWise, BPoint& point)
	{
		_Start();
		agg::bezier_arc_svg arc(fLast.x, fLast.y, rx, ry, angle * M_PI / 180,
			largeArc, !counterClockWise, point.x, point.y);
		if (arc.radii_ok() && arc.num_vertices() >= 8)
			ArcTo(arc.vertices(), arc.num_vertices());
		else
			LineTo(point);
		return B_OK;
	}

	void Add(bool fill)
	{
		if (fObject != NULL)
			fCanvas._AddPath(fObject, fill);
		fObject = NULL;
	}

private:
	/*!	A shape can start without a point to move to. */
	void _Start()
	{
		if (fObject == NULL)
			MoveTo(B_ORIGIN);
	}

	BPoint _Map(const BPoint& point)
	{
		fLast = point;
		return fCanvas._Map(fOffset
			+ BPoint(point.x * fScale, point.y * fScale));
	}

	PDFCanvas&		fCanvas;
	BPoint			fOffset;
	float			fScale;
	BPoint			fLast;
	FPDF_PAGEOBJECT	fObject;
};


/*!	Draws with the average color of a gradient while it exists. */
class PDFCanvas::GradientColor {
public:
	GradientColor(PDFCanvas& canvas, const BGradient& gradient)
		:
		fState(canvas._State()),
		fHigh(fState.high),
		fPattern(fState.pattern)
	{
		const int32 count = gradient.CountColorStops();
		int32 red = 0, green = 0, blue = 0, alpha = 0;
		for (int32 i = 0; i < count; i++) {
			const rgb_color color = gradient.ColorStopAtFast(i)->color;
			red += color.red;
			green += color.green;
			blue += color.blue;
			alpha += color.alpha;
		}
		if (count > 0) {
			fState.high = make_color(red / count, green / count, blue / count,
				alpha / count);
		}
		fState.pattern = B_SOLID_HIGH;
	}

	~GradientColor()
	{
		fState.high = fHigh;
		fState.pattern = fPattern;
	}

private:
	State&		fState;
	rgb_color	fHigh;
	::pattern	fPattern;
};


// #pragma mark - PDFCanvas


/*!	\a scale is the number of points on the page for one unit in the pictures.
*/
PDFCanvas::PDFCanvas(FPDF_DOCUMENT document, FPDF_PAGE page, float scale,
	PDFFonts& fonts)
	:
	fDocument(document),
	fPage(page),
	fPageHeight(FPDF_GetPageHeightF(page)),
	fFonts(fonts),
	fPicture(NULL),
	fMinDepth(1)
{
	State state;
	state.scale = scale;
	state.clip.Set(0, 0, FPDF_GetPageWidthF(page), fPageHeight);
	state.penSize = 1;
	state.cap = B_BUTT_CAP;
	state.join = B_MITER_JOIN;
	state.fillRule = B_NONZERO;
	state.high = make_color(0, 0, 0);
	state.low = make_color(255, 255, 255);
	state.pattern = B_SOLID_HIGH;
	state.mode = B_OP_COPY;
	state.alphaSource = B_PIXEL_ALPHA;
	fStates.push_back(state);
}


status_t
PDFCanvas::Draw(BPicture& picture, const BPoint& where)
{
	BMallocIO buffer;
	status_t status = picture.Flatten(&buffer);
	if (status != B_OK)
		return status;

	FlatPicture flat;
	const uint8* position = (const uint8*)buffer.Buffer();
	status = flat.SetTo(position, position + buffer.BufferLength());
	if (status != B_OK)
		return status;

	_Play(flat, where);
	return B_OK;
}


void
PDFCanvas::_Play(const FlatPicture& picture, const BPoint& where)
{
	const FlatPicture* previous = fPicture;
	const size_t previousMinDepth = fMinDepth;
	const size_t depth = fStates.size();

	PushState();
	SetOrigin(where);
	PushState();
	fPicture = &picture;
	fMinDepth = fStates.size();
	BPrivate::PicturePlayer player(picture.data, picture.size, NULL);
	player.Play(*this);

	fStates.erase(fStates.begin() + depth, fStates.end());
	fMinDepth = previousMinDepth;
	fPicture = previous;
}


void
PDFCanvas::DrawPicture(const BPoint& where, int32 token)
{
	if (token >= 0 && (size_t)token < fPicture->pictures.size())
		_Play(fPicture->pictures[token], where);
}


// #pragma mark - objects


/*!	Returns where a point of the picture is on the page. */
BPoint
PDFCanvas::_Map(const BPoint& point)
{
	const State& state = _State();
	double x = point.x * state.scale;
	double y = point.y * state.scale;
	state.transform.Apply(&x, &y);
	return BPoint(state.origin.x + x, fPageHeight - (state.origin.y + y));
}


/*!	Returns the frame on the page, with the bottom, as in PDF, the lowest
	value, but in BRect::top.
*/
BRect
PDFCanvas::_MapFrame(const BRect& frame)
{
	const BPoint points[] = {
		_Map(frame.LeftTop()), _Map(frame.RightTop()),
		_Map(frame.LeftBottom()), _Map(frame.RightBottom())
	};
	BRect result(points[0], points[0]);
	for (size_t i = 1; i < B_COUNT_OF(points); i++) {
		result.left = std::min(result.left, points[i].x);
		result.top = std::min(result.top, points[i].y);
		result.right = std::max(result.right, points[i].x);
		result.bottom = std::max(result.bottom, points[i].y);
	}
	return result;
}


/*!	Gets the color to draw with. Returns \c false when there is nothing to draw
	with it.
*/
bool
PDFCanvas::_GetColor(rgb_color& color)
{
	const State& state = _State();
	int32 bits = 0;
	for (int32 i = 0; i < 64; i++)
		bits += (state.pattern.data[i / 8] >> (i % 8)) & 1;

	switch (state.mode) {
		case B_OP_INVERT:
		case B_OP_SELECT:
			// what is highlighted on the screen, such as a cursor
			return false;
		case B_OP_COPY:
			color.red = (state.high.red * bits + state.low.red * (64 - bits))
				/ 64;
			color.green = (state.high.green * bits
				+ state.low.green * (64 - bits)) / 64;
			color.blue = (state.high.blue * bits
				+ state.low.blue * (64 - bits)) / 64;
			color.alpha = 255;
			return true;
		default:
			// only what is set in the pattern
			color = state.mode == B_OP_ERASE ? state.low : state.high;
			color.alpha = (state.mode == B_OP_ALPHA ? color.alpha : 255) * bits
				/ 64;
			return color.alpha != 0;
	}
}


/*!	Adds the object to the page, unless it is outside of what may be drawn. */
void
PDFCanvas::_Add(FPDF_PAGEOBJECT object)
{
	const BRect& clip = _State().clip;
	float left, bottom, right, top;
	if (object == NULL)
		return;
	// a path has no bounds until something asks to calculate them
	FPDFPageObj_Transform(object, 1, 0, 0, 1, 0, 0);
	if (!FPDFPageObj_GetBounds(object, &left, &bottom, &right, &top)
		|| left >= clip.right || right <= clip.left || bottom >= clip.bottom
		|| top <= clip.top) {
		FPDFPageObj_Destroy(object);
		return;
	}
	FPDFPage_InsertObject(fPage, object);
}


void
PDFCanvas::_AddPath(FPDF_PAGEOBJECT path, bool fill)
{
	const State& state = _State();
	rgb_color color;
	if (!_GetColor(color)) {
		FPDFPageObj_Destroy(path);
		return;
	}
	if (fill) {
		FPDFPageObj_SetFillColor(path, color.red, color.green, color.blue,
			color.alpha);
		FPDFPath_SetDrawMode(path, state.fillRule == B_EVEN_ODD
			? FPDF_FILLMODE_ALTERNATE : FPDF_FILLMODE_WINDING, false);
	} else {
		FPDFPageObj_SetStrokeColor(path, color.red, color.green, color.blue,
			color.alpha);
		FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, true);
		const float width = state.penSize * state.scale
			* sqrt(fabs(state.transform.Determinant()));
		FPDFPageObj_SetStrokeWidth(path, std::max(width, kThinnestLine));
		// A thin line includes the pixels of both its ends.
		int cap = FPDF_LINECAP_BUTT;
		if (state.cap == B_ROUND_CAP)
			cap = FPDF_LINECAP_ROUND;
		else if (state.cap == B_SQUARE_CAP || state.penSize <= 1)
			cap = FPDF_LINECAP_PROJECTING_SQUARE;
		FPDFPageObj_SetLineCap(path, cap);
		int join = FPDF_LINEJOIN_MITER;
		if (state.join == B_ROUND_JOIN)
			join = FPDF_LINEJOIN_ROUND;
		else if (state.join != B_MITER_JOIN)
			join = FPDF_LINEJOIN_BEVEL;
		FPDFPageObj_SetLineJoin(path, join);
	}
	_Add(path);
}


/*!	The offset from the coordinates of a pixel to what to draw: a line goes
	through the middle of its pixels.
*/
static BPoint
pixel_offset(bool fill)
{
	return fill ? B_ORIGIN : BPoint(0.5, 0.5);
}


void
PDFCanvas::MovePenBy(const BPoint& delta)
{
	_State().pen += delta;
}


void
PDFCanvas::StrokeLine(const BPoint& start, const BPoint& end)
{
	Path path(*this, pixel_offset(false));
	path.MoveTo(start);
	path.LineTo(end);
	path.Add(false);
	_State().pen = end;
}


void
PDFCanvas::DrawRect(const BRect& rect, bool fill)
{
	if (!rect.IsValid())
		return;

	if (fill && _State().transform.IsDilation()) {
		const BRect frame = _MapFrame(BRect(rect.left, rect.top, rect.right + 1,
			rect.bottom + 1)) & _State().clip;
		if (frame.left < frame.right && frame.top < frame.bottom) {
			_AddPath(FPDFPageObj_CreateNewRect(frame.left, frame.top,
				frame.right - frame.left, frame.bottom - frame.top), true);
		}
		return;
	}

	const float size = fill ? 1 : 0;
	Path path(*this, pixel_offset(fill));
	path.MoveTo(rect.LeftTop());
	path.LineTo(rect.RightTop() + BPoint(size, 0));
	path.LineTo(rect.RightBottom() + BPoint(size, size));
	path.LineTo(rect.LeftBottom() + BPoint(0, size));
	path.Close();
	path.Add(fill);
}


void
PDFCanvas::DrawRoundRect(const BRect& _rect, const BPoint& radii, bool fill)
{
	BRect rect(_rect);
	if (!rect.IsValid())
		return;
	if (fill) {
		rect.right++;
		rect.bottom++;
	}
	const float rx = std::min(radii.x, rect.Width() / 2);
	const float ry = std::min(radii.y, rect.Height() / 2);
	if (!(rx > 0) || !(ry > 0)) {
		DrawRect(_rect, fill);
		return;
	}

	const BPoint centers[] = {
		BPoint(rect.right - rx, rect.bottom - ry),
		BPoint(rect.left + rx, rect.bottom - ry),
		BPoint(rect.left + rx, rect.top + ry),
		BPoint(rect.right - rx, rect.top + ry)
	};
	Path path(*this, pixel_offset(fill));
	path.MoveTo(BPoint(rect.right, rect.bottom - ry));
	for (int32 i = 0; i < 4; i++) {
		agg::bezier_arc arc(centers[i].x, centers[i].y, rx, ry, i * M_PI / 2,
			M_PI / 2);
		path.LineTo(BPoint(arc.vertices()[0], arc.vertices()[1]));
		path.ArcTo(arc.vertices(), arc.num_vertices());
	}
	path.Close();
	path.Add(fill);
}


void
PDFCanvas::DrawBezier(const BPoint points[4], bool fill)
{
	Path path(*this, pixel_offset(fill));
	path.MoveTo(points[0]);
	path.CurveTo(points[1], points[2], points[3]);
	path.Add(fill);
}


void
PDFCanvas::DrawArc(const BPoint& center, const BPoint& _radii,
	float startTheta, float arcTheta, bool fill)
{
	// what app_server uses: the frame of the pixels
	const BPoint radii = fill ? _radii : _radii - BPoint(0.5, 0.5);
	if (!(radii.x > 0) || !(radii.y > 0))
		return;

	agg::bezier_arc arc(center.x, center.y, radii.x, radii.y,
		-startTheta * M_PI / 180, -arcTheta * M_PI / 180);
	if (arc.num_vertices() < 8)
		return;
	const BPoint start(arc.vertices()[0], arc.vertices()[1]);
	Path path(*this, B_ORIGIN);
	if (fill) {
		path.MoveTo(center);
		path.LineTo(start);
	} else
		path.MoveTo(start);
	path.ArcTo(arc.vertices(), arc.num_vertices());
	if (fill || fabs(arcTheta) >= 360)
		path.Close();
	path.Add(fill);
}


void
PDFCanvas::DrawEllipse(const BRect& rect, bool fill)
{
	const BPoint radii((rect.Width() + 1) / 2, (rect.Height() + 1) / 2);
	DrawArc(rect.LeftTop() + radii, radii, 0, 360, fill);
}


void
PDFCanvas::DrawPolygon(size_t count, const BPoint points[], bool isClosed,
	bool fill)
{
	if (count < 2)
		return;
	Path path(*this, pixel_offset(fill));
	path.MoveTo(points[0]);
	for (size_t i = 1; i < count; i++)
		path.LineTo(points[i]);
	if (isClosed)
		path.Close();
	path.Add(fill);
}


void
PDFCanvas::DrawShape(const BShape& shape, bool fill)
{
	// a shape is always relative to the pen
	Path path(*this, _State().pen + pixel_offset(fill));
	path.Iterate(const_cast<BShape*>(&shape));
	path.Add(fill);
}


void
PDFCanvas::DrawPixels(const BRect& _source, const BRect& destination,
	uint32 width, uint32 height, size_t bytesPerRow, color_space format,
	uint32 flags, const void* data, size_t length)
{
	const State& state = _State();
	if (width == 0 || height == 0 || width > INT16_MAX || height > INT16_MAX
		|| length / height < bytesPerRow) {
		return;
	}
	BBitmap bitmap(BRect(0, 0, width - 1, height - 1),
		B_BITMAP_NO_SERVER_LINK, B_RGBA32);
	if (bitmap.InitCheck() != B_OK
		|| bitmap.ImportBits(data, length, bytesPerRow, 0, format) != B_OK) {
		return;
	}

	const BRect source = _source & bitmap.Bounds();
	if (!source.IsValid() || !destination.IsValid())
		return;
	const int32 left = (int32)source.left;
	const int32 top = (int32)source.top;
	const int32 columns = (int32)source.right - left + 1;
	const int32 rows = (int32)source.bottom - top + 1;

	const bool useAlpha = state.mode == B_OP_ALPHA
		&& (format == B_RGBA32 || format == B_RGBA32_BIG || format == B_RGBA15
			|| format == B_RGBA15_BIG);
	const uint32 constantAlpha = state.mode == B_OP_ALPHA
		&& state.alphaSource == B_CONSTANT_ALPHA ? state.high.alpha : 255;
	const uint32 colorMask = 0xffffff;
	bool hasAlpha = false;
	uint8* bits = (uint8*)bitmap.Bits() + top * bitmap.BytesPerRow() + left * 4;
	for (int32 y = 0; y < rows; y++) {
		uint32* pixel = (uint32*)(bits + y * bitmap.BytesPerRow());
		for (int32 x = 0; x < columns; x++, pixel++) {
			uint32 alpha = useAlpha ? *pixel >> 24 : 255;
			if (state.mode != B_OP_COPY && (*pixel & colorMask)
					== (B_TRANSPARENT_MAGIC_RGBA32 & colorMask)) {
				alpha = 0;
			}
			alpha = alpha * constantAlpha / 255;
			hasAlpha |= alpha != 255;
			*pixel = (*pixel & colorMask) | (alpha << 24);
		}
	}

	// the picture is as large as what it shows of the source
	const float scaleX = (destination.Width() + 1) / (_source.Width() + 1);
	const float scaleY = (destination.Height() + 1) / (_source.Height() + 1);
	const BPoint leftTop = destination.LeftTop()
		+ BPoint((left - _source.left) * scaleX, (top - _source.top) * scaleY);
	const BPoint bottomLeft = _Map(leftTop + BPoint(0, rows * scaleY));
	const BPoint right = _Map(leftTop + BPoint(columns * scaleX, rows * scaleY))
		- bottomLeft;
	const BPoint up = _Map(leftTop) - bottomLeft;

	FPDF_BITMAP image = FPDFBitmap_CreateEx(columns, rows,
		hasAlpha ? FPDFBitmap_BGRA : FPDFBitmap_BGRx, bits,
		bitmap.BytesPerRow());
	FPDF_PAGEOBJECT object = FPDFPageObj_NewImageObj(fDocument);
	if (image != NULL && object != NULL
		&& FPDFImageObj_SetBitmap(&fPage, 1, object, image)) {
		const FS_MATRIX matrix = { right.x, right.y, up.x, up.y, bottomLeft.x,
			bottomLeft.y };
		FPDFPageObj_SetMatrix(object, &matrix);
		_Add(object);
	} else if (object != NULL)
		FPDFPageObj_Destroy(object);
	if (image != NULL)
		FPDFBitmap_Destroy(image);
}


// #pragma mark - text


/*!	Returns the characters, as app_server reads them. */
static std::vector<uint32>
char_codes(const char* string)
{
	std::vector<uint32> codes;
	while (uint32 code = UTF8ToCharCode(&string))
		codes.push_back(code);
	return codes;
}


void
PDFCanvas::DrawString(const char* _string, size_t length,
	const escapement_delta& _delta)
{
	State& state = _State();
	const BString string(_string, length);
	const std::vector<uint32> codes = char_codes(string);
	if (codes.empty())
		return;

	escapement_delta delta = _delta;
	std::vector<float> escapements(codes.size());
	state.font.GetEscapements(string, codes.size(), &delta, &escapements[0]);

	const float angle = state.font.Rotation() * M_PI / 180;
	const BPoint direction(cosf(angle), -sinf(angle));
	std::vector<BPoint> positions;
	float width = 0;
	for (size_t i = 0; i < codes.size(); i++) {
		positions.push_back(state.pen
			+ BPoint(direction.x * width, direction.y * width));
		width += escapements[i] * state.font.Size();
	}
	_DrawText(string, codes, positions);
	state.pen += BPoint(direction.x * width, direction.y * width);
}


void
PDFCanvas::DrawStringLocations(const char* _string, size_t length,
	const BPoint locations[], size_t locationCount)
{
	const BString string(_string, length);
	std::vector<uint32> codes = char_codes(string);
	if (codes.size() > locationCount)
		codes.resize(locationCount);
	if (codes.empty())
		return;
	_DrawText(string, codes,
		std::vector<BPoint>(locations, locations + codes.size()));
	_State().pen = locations[codes.size() - 1];
}


/*!	Draws characters that each have a position. Those next to each other that
	have the same font and are on one line are one text in the PDF.
*/
void
PDFCanvas::_DrawText(const char* string, const std::vector<uint32>& codes,
	const std::vector<BPoint>& positions)
{
	const State& state = _State();
	const int32 count = codes.size();

	// clipping: the lines of text that are next to the page
	const BPoint start = _Map(positions[0]);
	if (start.y < state.clip.top || start.y > state.clip.bottom)
		return;

	font_family family;
	font_style style;
	state.font.GetFamilyAndStyle(&family, &style);
	std::vector<BFont> fonts;
	std::vector<int32> fontOf(count, -1);
	BStackOrHeapArray<bool, 200> hasGlyph(count);
	if (!hasGlyph.IsValid())
		return;
	int32 missing = count;
	for (int32 i = -1; missing > 0
			&& i < (int32)B_COUNT_OF(kFallbackFamilies); i++) {
		BFont font(state.font);
		if (i >= 0
			&& font.SetFamilyAndStyle(kFallbackFamilies[i], style) != B_OK
			&& font.SetFamilyAndStyle(kFallbackFamilies[i], NULL) != B_OK) {
			continue;
		}
		memset(hasGlyph, 0, count * sizeof(bool));
		font.GetHasGlyphs(string, count, hasGlyph, false);
		for (int32 j = 0; j < count; j++) {
			// a control character is nothing that can be seen
			if (fontOf[j] < 0 && (hasGlyph[j] || codes[j] < ' ')) {
				fontOf[j] = fonts.size();
				missing--;
			}
		}
		fonts.push_back(font);
	}

	// Text does not use the pattern. It often still is that of the background.
	const ::pattern pattern = state.pattern;
	_State().pattern = B_SOLID_HIGH;

	const float angle = state.font.Rotation() * M_PI / 180;
	for (int32 i = 0; i < count;) {
		int32 end = i + 1;
		while (end < count && fontOf[end] == fontOf[i]) {
			const BPoint step = positions[end] - positions[i];
			const float along = step.x * cosf(angle) - step.y * sinf(angle);
			const float across = step.x * sinf(angle) + step.y * cosf(angle);
			if (along < 0 || fabsf(across) > 0.01)
				break;
			end++;
		}
		const char* next = string;
		for (int32 j = i; j < end; j++)
			UTF8ToCharCode(&next);
		if (fontOf[i] >= 0) {
			_DrawRun(fonts[fontOf[i]], string, &codes[i], &positions[i],
				end - i);
		} else {
			// the box for a character that no font has
			_DrawOutlines(state.font, string, &codes[i], &positions[i],
				end - i);
		}
		string = next;
		i = end;
	}
	_State().pattern = pattern;
}


/*!	Draws text that cannot be searched, but it looks the same. */
void
PDFCanvas::_DrawOutlines(const BFont& font, const char* string,
	const uint32* codes, const BPoint* positions, int32 count)
{
	const float kShapeSize = 100;
	BFont shapeFont(font);
	shapeFont.SetSize(kShapeSize);
	std::vector<BShape*> shapes(count, (BShape*)NULL);
	for (int32 i = 0; i < count; i++)
		shapes[i] = new BShape;
	shapeFont.GetGlyphShapes(string, count, &shapes[0]);

	Path path(*this, B_ORIGIN);
	for (int32 i = 0; i < count; i++) {
		if (codes[i] >= ' ') {
			path.SetPosition(positions[i], font.Size() / kShapeSize);
			path.Iterate(shapes[i]);
		}
		delete shapes[i];
	}
	path.Add(true);
}


void
PDFCanvas::_DrawRun(const BFont& font, const char* string,
	const uint32* codes, const BPoint* positions, int32 count)
{
	const State& state = _State();

	FPDF_FONT embedded = fFonts.FontFor(font);
	if (embedded == NULL) {
		_DrawOutlines(font, string, codes, positions, count);
		return;
	}

	rgb_color color;
	if (!_GetColor(color))
		return;

	std::vector<FPDF_WCHAR> text;
	for (int32 i = 0; i < count; i++) {
		const uint32 code = std::max(codes[i], (uint32)' ');
		if (code >= 0x10000) {
			text.push_back(0xd7c0 + (code >> 10));
			text.push_back(0xdc00 + (code & 0x3ff));
		} else
			text.push_back(code);
	}
	text.push_back(0);

	FPDF_PAGEOBJECT object = FPDFPageObj_CreateTextObj(fDocument, embedded,
		font.Size() * state.scale);
	if (object == NULL)
		return;
	FPDFText_SetText(object, &text[0]);
	std::vector<float> offsets;
	for (int32 i = 1; i < count; i++) {
		const BPoint step = positions[i] - positions[0];
		offsets.push_back(hypotf(step.x, step.y) * state.scale);
	}
	if (!offsets.empty())
		FPDFText_SetPositions(object, &offsets[0], offsets.size());

	// The font, sheared, rotated, and in the transformation of the state. The
	// size has the scale already.
	const float angle = font.Rotation() * M_PI / 180;
	const float shear = tanf((90 - font.Shear()) * M_PI / 180);
	double rightX = cosf(angle);
	double rightY = -sinf(angle);
	double upX = shear * cosf(angle) - sinf(angle);
	double upY = -shear * sinf(angle) - cosf(angle);
	BAffineTransform transform(state.transform);
	transform.tx = 0;
	transform.ty = 0;
	transform.Apply(&rightX, &rightY);
	transform.Apply(&upX, &upY);
	const BPoint start = _Map(positions[0]);
	const FS_MATRIX matrix = { (float)rightX, (float)-rightY, (float)upX,
		(float)-upY, start.x, start.y };
	FPDFPageObj_SetMatrix(object, &matrix);
	FPDFPageObj_SetFillColor(object, color.red, color.green, color.blue,
		color.alpha);
	FPDFPage_InsertObject(fPage, object);
}


// #pragma mark - state


const PDFCanvas::State&
PDFCanvas::_Parent() const
{
	// the first state belongs to the page, _Play() adds two for each picture
	return fStates[fStates.size() - 2];
}


void
PDFCanvas::PushState()
{
	State state(_State());
	state.ownTransform = BAffineTransform();
	fStates.push_back(state);
}


void
PDFCanvas::PopState()
{
	// a picture can only undo what it did itself
	if (fStates.size() > fMinDepth)
		fStates.pop_back();
}


void
PDFCanvas::SetOrigin(const BPoint& origin)
{
	const State& parent = _Parent();
	_State().origin = parent.origin
		+ BPoint(origin.x * parent.scale, origin.y * parent.scale);
}


void
PDFCanvas::SetScale(float scale)
{
	_State().scale = _Parent().scale * scale;
}


void
PDFCanvas::SetTransform(const BAffineTransform& transform)
{
	State& state = _State();
	state.ownTransform = transform;
	state.transform = _Parent().transform * transform;
}


void
PDFCanvas::TranslateBy(double x, double y)
{
	BAffineTransform transform = _State().ownTransform;
	transform.PreTranslateBy(x, y);
	SetTransform(transform);
}


void
PDFCanvas::ScaleBy(double x, double y)
{
	BAffineTransform transform = _State().ownTransform;
	transform.PreScaleBy(x, y);
	SetTransform(transform);
}


void
PDFCanvas::RotateBy(double angle)
{
	BAffineTransform transform = _State().ownTransform;
	transform.PreRotateBy(angle);
	SetTransform(transform);
}


void
PDFCanvas::SetClippingRects(size_t count, const clipping_rect rects[])
{
	State& state = _State();
	state.clip = _Parent().clip;
	if (count == 0)
		return;
	BRect frame(rects[0].left, rects[0].top, rects[0].right, rects[0].bottom);
	for (size_t i = 1; i < count; i++) {
		frame = frame | BRect(rects[i].left, rects[i].top, rects[i].right,
			rects[i].bottom);
	}
	ClipToRect(frame, false);
}


void
PDFCanvas::ClipToRect(const BRect& rect, bool inverse)
{
	if (inverse)
		return;
	State& state = _State();
	state.clip = state.clip & _MapFrame(BRect(rect.left, rect.top,
		rect.right + 1, rect.bottom + 1));
}


void
PDFCanvas::SetPenLocation(const BPoint& location)
{
	_State().pen = location;
}


void
PDFCanvas::SetDrawingMode(drawing_mode mode)
{
	_State().mode = mode;
}


void
PDFCanvas::SetLineMode(cap_mode cap, join_mode join, float miterLimit)
{
	_State().cap = cap;
	_State().join = join;
}


void
PDFCanvas::SetPenSize(float size)
{
	_State().penSize = size;
}


void
PDFCanvas::SetForeColor(const rgb_color& color)
{
	_State().high = color;
}


void
PDFCanvas::SetBackColor(const rgb_color& color)
{
	_State().low = color;
}


void
PDFCanvas::SetStipplePattern(const pattern& pattern)
{
	_State().pattern = pattern;
}


void
PDFCanvas::SetBlendingMode(source_alpha alphaSource,
	alpha_function alphaFunction)
{
	_State().alphaSource = alphaSource;
}


void
PDFCanvas::SetFillRule(int32 fillRule)
{
	_State().fillRule = fillRule;
}


void
PDFCanvas::SetFontFamily(const char* family, size_t length)
{
	_State().font.SetFamilyAndStyle(BString(family, length), NULL);
}


void
PDFCanvas::SetFontStyle(const char* style, size_t length)
{
	font_family family;
	font_style oldStyle;
	_State().font.GetFamilyAndStyle(&family, &oldStyle);
	_State().font.SetFamilyAndStyle(family, BString(style, length));
}


void
PDFCanvas::SetFontSpacing(uint8 spacing)
{
	_State().font.SetSpacing(spacing);
}


void
PDFCanvas::SetFontSize(float size)
{
	_State().font.SetSize(size);
}


void
PDFCanvas::SetFontRotation(float rotation)
{
	_State().font.SetRotation(rotation);
}


void
PDFCanvas::SetFontFlags(uint32 flags)
{
	_State().font.SetFlags(flags);
}


void
PDFCanvas::SetFontShear(float shear)
{
	_State().font.SetShear(shear * 180 / M_PI + 90);
}


// #pragma mark - gradients


void
PDFCanvas::DrawRectGradient(const BRect& rect, BGradient& gradient, bool fill)
{
	GradientColor color(*this, gradient);
	DrawRect(rect, fill);
}


void
PDFCanvas::DrawRoundRectGradient(const BRect& rect, const BPoint& radii,
	BGradient& gradient, bool fill)
{
	GradientColor color(*this, gradient);
	DrawRoundRect(rect, radii, fill);
}


void
PDFCanvas::DrawBezierGradient(const BPoint points[4], BGradient& gradient,
	bool fill)
{
	GradientColor color(*this, gradient);
	DrawBezier(points, fill);
}


void
PDFCanvas::DrawArcGradient(const BPoint& center, const BPoint& radii,
	float startTheta, float arcTheta, BGradient& gradient, bool fill)
{
	GradientColor color(*this, gradient);
	DrawArc(center, radii, startTheta, arcTheta, fill);
}


void
PDFCanvas::DrawEllipseGradient(const BRect& rect, BGradient& gradient,
	bool fill)
{
	GradientColor color(*this, gradient);
	DrawEllipse(rect, fill);
}


void
PDFCanvas::DrawPolygonGradient(size_t count, const BPoint points[],
	bool isClosed, BGradient& gradient, bool fill)
{
	GradientColor color(*this, gradient);
	DrawPolygon(count, points, isClosed, fill);
}


void
PDFCanvas::DrawShapeGradient(const BShape& shape, BGradient& gradient,
	bool fill)
{
	GradientColor color(*this, gradient);
	DrawShape(shape, fill);
}


void
PDFCanvas::StrokeLineGradient(const BPoint& start, const BPoint& end,
	BGradient& gradient)
{
	GradientColor color(*this, gradient);
	StrokeLine(start, end);
}
