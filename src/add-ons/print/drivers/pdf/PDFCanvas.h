/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PDF_CANVAS_H
#define PDF_CANVAS_H


#include <map>
#include <string>
#include <vector>

#include <AffineTransform.h>
#include <Font.h>
#include <Shape.h>

#include <fpdf_edit.h>

#include <PicturePlayer.h>


class BDirectory;
class BGradient;
class BPicture;


/*!	The font files of the system, and those that are in the document. */
class PDFFonts {
public:
								PDFFonts(FPDF_DOCUMENT document);
								~PDFFonts();

			FPDF_FONT			FontFor(const BFont& font);

private:
			void				_FindFiles(BDirectory& directory,
									struct FT_LibraryRec_* library);

			FPDF_DOCUMENT		fDocument;
			std::map<std::string, std::string> fFiles;
			std::map<std::string, FPDF_FONT> fFonts;
};


/*!	Plays the pictures of a print job on a page of a PDF document. */
class PDFCanvas : public BPrivate::PicturePlayerCallbacks {
public:
								PDFCanvas(FPDF_DOCUMENT document,
									FPDF_PAGE page, float scale,
									PDFFonts& fonts);

			status_t			Draw(BPicture& picture, const BPoint& where);

	virtual	void				MovePenBy(const BPoint& delta);
	virtual	void				StrokeLine(const BPoint& start,
									const BPoint& end);
	virtual	void				DrawRect(const BRect& rect, bool fill);
	virtual	void				DrawRoundRect(const BRect& rect,
									const BPoint& radii, bool fill);
	virtual	void				DrawBezier(const BPoint points[4], bool fill);
	virtual	void				DrawArc(const BPoint& center,
									const BPoint& radii, float startTheta,
									float arcTheta, bool fill);
	virtual	void				DrawEllipse(const BRect& rect, bool fill);
	virtual	void				DrawPolygon(size_t count,
									const BPoint points[], bool isClosed,
									bool fill);
	virtual	void				DrawShape(const BShape& shape, bool fill);
	virtual	void				DrawString(const char* string, size_t length,
									const escapement_delta& delta);
	virtual	void				DrawStringLocations(const char* string,
									size_t length, const BPoint locations[],
									size_t locationCount);
	virtual	void				DrawPixels(const BRect& source,
									const BRect& destination, uint32 width,
									uint32 height, size_t bytesPerRow,
									color_space format, uint32 flags,
									const void* data, size_t length);
	virtual	void				DrawPicture(const BPoint& where, int32 token);

	virtual	void				SetClippingRects(size_t count,
									const clipping_rect rects[]);
	virtual	void				ClipToRect(const BRect& rect, bool inverse);

	virtual	void				PushState();
	virtual	void				PopState();
	virtual	void				SetOrigin(const BPoint& origin);
	virtual	void				SetPenLocation(const BPoint& location);
	virtual	void				SetDrawingMode(drawing_mode mode);
	virtual	void				SetLineMode(cap_mode cap, join_mode join,
									float miterLimit);
	virtual	void				SetPenSize(float size);
	virtual	void				SetForeColor(const rgb_color& color);
	virtual	void				SetBackColor(const rgb_color& color);
	virtual	void				SetStipplePattern(const pattern& pattern);
	virtual	void				SetScale(float scale);
	virtual	void				SetFontFamily(const char* family,
									size_t length);
	virtual	void				SetFontStyle(const char* style, size_t length);
	virtual	void				SetFontSpacing(uint8 spacing);
	virtual	void				SetFontSize(float size);
	virtual	void				SetFontRotation(float rotation);
	virtual	void				SetFontFlags(uint32 flags);
	virtual	void				SetFontShear(float shear);
	virtual	void				SetBlendingMode(source_alpha alphaSource,
									alpha_function alphaFunction);
	virtual	void				SetTransform(const BAffineTransform& transform);
	virtual	void				TranslateBy(double x, double y);
	virtual	void				ScaleBy(double x, double y);
	virtual	void				RotateBy(double angle);
	virtual	void				SetFillRule(int32 fillRule);

	virtual	void				DrawRectGradient(const BRect& rect,
									BGradient& gradient, bool fill);
	virtual	void				DrawRoundRectGradient(const BRect& rect,
									const BPoint& radii, BGradient& gradient,
									bool fill);
	virtual	void				DrawBezierGradient(const BPoint points[4],
									BGradient& gradient, bool fill);
	virtual	void				DrawArcGradient(const BPoint& center,
									const BPoint& radii, float startTheta,
									float arcTheta, BGradient& gradient,
									bool fill);
	virtual	void				DrawEllipseGradient(const BRect& rect,
									BGradient& gradient, bool fill);
	virtual	void				DrawPolygonGradient(size_t count,
									const BPoint points[], bool isClosed,
									BGradient& gradient, bool fill);
	virtual	void				DrawShapeGradient(const BShape& shape,
									BGradient& gradient, bool fill);
	virtual	void				StrokeLineGradient(const BPoint& start,
									const BPoint& end, BGradient& gradient);

private:
			class Path;
			class GradientColor;
			struct FlatPicture;

			struct State {
				// "own" is set by the picture, the others include the states
				// below this one
				BPoint			origin;
				float			scale;
				BAffineTransform ownTransform;
				BAffineTransform transform;
				BRect			clip;
				BPoint			pen;
				float			penSize;
				cap_mode		cap;
				join_mode		join;
				int32			fillRule;
				rgb_color		high;
				rgb_color		low;
				::pattern		pattern;
				drawing_mode	mode;
				source_alpha	alphaSource;
				BFont			font;
			};

			State&				_State() { return fStates.back(); }
			const State&		_Parent() const;
			void				_Play(const FlatPicture& picture,
									const BPoint& where);
			BPoint				_Map(const BPoint& point);
			BRect				_MapFrame(const BRect& frame);
			bool				_GetColor(rgb_color& color);
			void				_AddPath(FPDF_PAGEOBJECT path, bool fill);
			void				_Add(FPDF_PAGEOBJECT object);
			void				_DrawText(const char* string,
									const std::vector<uint32>& codes,
									const std::vector<BPoint>& positions);
			void				_DrawOutlines(const BFont& font,
									const char* string, const uint32* codes,
									const BPoint* positions, int32 count);
			void				_DrawRun(const BFont& font, const char* string,
									const uint32* codes,
									const BPoint* positions, int32 count);

			FPDF_DOCUMENT		fDocument;
			FPDF_PAGE			fPage;
			float				fPageHeight;
			PDFFonts&			fFonts;
			std::vector<State>	fStates;
			const FlatPicture*	fPicture;
			size_t				fMinDepth;
};


#endif	// PDF_CANVAS_H
