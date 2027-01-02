/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef TEXT_CANVAS_H
#define TEXT_CANVAS_H


#include <new>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <File.h>
#include <Region.h>

#include "AGGTextRenderer.h"
#include "AppFontManager.h"
#include "GlobalFontManager.h"
#include "GlobalSubpixelSettings.h"
#include "PatternHandler.h"


static void
crashed(int)
{
	static const char kMessage[] = "FAIL: crashed\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


/*!	Sets up what AppServer and DesktopSettings do for the text renderer, and
	loads Noto Sans like ServerApp does for AS_ADD_FONT_MEMORY. Must be called
	before anything else.
*/
static FontStyle*
load_test_font()
{
	// Don't wait for the debugger, and don't lose lines.
	signal(SIGSEGV, crashed);
	signal(SIGBUS, crashed);
	setvbuf(stdout, NULL, _IOLBF, 0);

	gDefaultHintingMode = HINTING_MODE_ON;
	gSubpixelOrderingRGB = true;
	gSubpixelAverageWeight = 120;

	// It initializes FreeType, and has the font of an empty ServerFont and the
	// fallback fonts. It isn't run, so it stays locked by this thread.
	gFontManager = new(std::nothrow) GlobalFontManager;
	if (gFontManager == NULL || gFontManager->InitCheck() != B_OK)
		cannot_run("cannot set up the font manager");

	static AppFontManager sManager;
	BFile file("/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf",
		B_READ_ONLY);
	off_t size;
	if (file.GetSize(&size) != B_OK)
		cannot_run("cannot open NotoSans-Regular.ttf");

	FT_Byte* data = (FT_Byte*)malloc(size);
	if (data == NULL || file.Read(data, size) != size)
		cannot_run("cannot read NotoSans-Regular.ttf");

	uint16 family;
	uint16 style;
	sManager.Lock();
	if (sManager.AddUserFontFromMemory(data, size, 0, 0, family, style)
			!= B_OK) {
		cannot_run("cannot load NotoSans-Regular.ttf");
	}
	FontStyle* fontStyle = sManager.GetStyle(family, style);
	fontStyle->SetFontData(data, size);
	sManager.Unlock();
	return fontStyle;
}


/*!	A bitmap with the text renderer of app_server, set up like in Painter. */
class TextCanvas {
public:
	enum { kWidth = 2000, kHeight = 160 };

	TextCanvas()
		:
		fBits((uint8*)malloc(kWidth * kHeight * 4)),
		fMaskBits((uint8*)malloc(kWidth * kHeight)),
		fBuffer(fBits, kWidth, kHeight, kWidth * 4),
		fPixelFormat(fBuffer, &fPatternHandler),
		fBaseRenderer(fPixelFormat),
		fSolidRenderer(fBaseRenderer),
		fBinRenderer(fBaseRenderer),
		fSubpixRenderer(fBaseRenderer),
		fMaskBuffer(fMaskBits, kWidth, kHeight, kWidth),
		fMaskedScanline(fMask),
		fActiveMaskedScanline(NULL),
		fTextRenderer(fBaseRenderer, fSubpixRenderer, fSolidRenderer,
			fBinRenderer, fScanline, fSubpixScanline, fSubpixRasterizer,
			fActiveMaskedScanline, fTransform),
		fClipping(BRect(0, 0, kWidth - 1, kHeight - 1))
	{
		fBaseRenderer.set_clipping_region(&fClipping);
		fSubpixRasterizer.clip_box(0, 0, kWidth, kHeight);
		for (int32 i = 0; i < kWidth * kHeight; i++)
			fMaskBits[i] = i % 251;
		fMask.attach(fMaskBuffer, 0, 0, 0);
		SetMode(B_OP_OVER, 255);
		Clear();
	}

	~TextCanvas()
	{
		free(fBits);
		free(fMaskBits);
	}

	void SetMode(drawing_mode mode, uint8 alpha)
	{
		rgb_color color = { 20, 80, 160, alpha };
		fPatternHandler.SetHighColor(color);
		fPatternHandler.SetPattern(B_SOLID_HIGH);
		fPixelFormat.SetDrawingMode(mode, B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
		fSolidRenderer.color(agg::rgba8(20, 80, 160, alpha));
		fSubpixRenderer.color(agg::rgba8(20, 80, 160, alpha));
	}

	void SetMasked(bool masked)
	{
		fActiveMaskedScanline = masked ? &fMaskedScanline : NULL;
	}

	/*!	With \a outlines, the text is scaled by a factor that is too close to 1
		to see, but makes the renderer use the outlines.
	*/
	void SetOutlines(bool outlines)
	{
		fTransform = agg::trans_affine();
		if (outlines)
			fTransform.sx = 1.0 + 1e-12;
	}

	void Clear()
	{
		memset(fBits, 255, kWidth * kHeight * 4);
	}

	void Draw(const ServerFont& font, const char* text, BPoint where)
	{
		fTextRenderer.SetFont(font);
		fTextRenderer.RenderString(text, strlen(text), where,
			fClipping.Frame(), false, NULL, NULL, NULL);
	}

	void Draw(const ServerFont& font, const char* text, const BPoint* offsets)
	{
		fTextRenderer.SetFont(font);
		fTextRenderer.RenderString(text, strlen(text), offsets,
			fClipping.Frame(), false, NULL, NULL);
	}

	const uint8* Bits() const
	{
		return fBits;
	}

private:
	uint8*							fBits;
	uint8*							fMaskBits;
	agg::rendering_buffer			fBuffer;
	PatternHandler					fPatternHandler;
	pixfmt							fPixelFormat;
	renderer_base					fBaseRenderer;
	renderer_type					fSolidRenderer;
	renderer_bin_type				fBinRenderer;
	renderer_subpix_type			fSubpixRenderer;
	scanline_unpacked_type			fScanline;
	scanline_unpacked_subpix_type	fSubpixScanline;
	rasterizer_subpix_type			fSubpixRasterizer;
	agg::rendering_buffer			fMaskBuffer;
	agg::clipped_alpha_mask			fMask;
	scanline_unpacked_masked_type	fMaskedScanline;
	scanline_unpacked_masked_type*	fActiveMaskedScanline;
	agg::trans_affine				fTransform;
	AGGTextRenderer					fTextRenderer;
	BRegion							fClipping;
};


#endif	// TEXT_CANVAS_H
