/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Lets ThorVG draw text with the glyphs of a SVGCore::FontSource.
 */

#include "SVGText.h"
#include "SVGCore.h"

#include <stdlib.h>
#include <string.h>

#include <map>
#include <stdexcept>

#include <tvgLoader.h>
#include <tvgRender.h>


// See thorvg/README.md for these two.
extern uint32_t svgNodeBudget;
extern tvg::FontLoader* (*svgFontLoader)(const char* name);


namespace SVGCore {

// ThorVG scales the path of a text, so that glyphs can have a fixed size.
static const float kUnitsPerEm = 1000.0f;

static FontSource* sFontSource = NULL;


// Reads one character. Bytes that are no UTF-8 are skipped, as code 0.
static uint32_t
NextCode(const char*& text, const char* end)
{
	const uint8_t first = *text++;
	if (first < 0x80)
		return first;
	const int count = first >= 0xf0 ? 3 : first >= 0xe0 ? 2 : 1;
	if (first < 0xc0 || first >= 0xf8 || end - text < count)
		return 0;
	uint32_t code = first & (0x3f >> count);
	for (int i = 0; i < count; i++) {
		if ((text[i] & 0xc0) != 0x80)
			return 0;
		code = code << 6 | (text[i] & 0x3f);
	}
	text += count;
	return code;
}


class SourceFontLoader : public tvg::FontLoader {
public:
	SourceFontLoader(const FontSource::Font& font, const char* families)
		:
		FontLoader(tvg::FileType::Sfnt),
		fFont(font),
		fFamilies(families)
	{
		fFont.families = fFamilies.c_str();
		sFontSource->GetHeight(fFont, &fAscent, &fDescent);
	}

	virtual ~SourceFontLoader()
	{
		tvg::free(name);
	}

	virtual bool get(tvg::FontMetrics& fm, char* text, uint32_t length,
		tvg::RenderPath& out)
	{
		out.clear();
		fm.lines = 1;
		fm.length = 0;
		fm.size = {};
		if (text == NULL || fm.fontSize <= 0.0f)
			return false;
		fm.scale = kUnitsPerEm / _Pixels(fm);
		if (fm.engine == NULL)
			fm.engine = tvg::calloc(1, 1);
				// ThorVG draws only texts that have one

		const char* end = text + length;
		for (const char* next = text; next < end;) {
			const Glyph* glyph = _Glyph(NextCode(next, end));
			if (glyph == NULL)
				continue;

			// The nodes of the document are limited, but a text can be long.
			_Spend(1 + glyph->points.size() / 16);

			const tvg::Point* point = (const tvg::Point*)glyph->points.data();
			for (size_t i = 0; i < glyph->commands.size(); i++) {
				switch (glyph->commands[i]) {
					case 'M':
						out.moveTo(_Place(fm, *point++));
						break;
					case 'L':
						out.lineTo(_Place(fm, *point++));
						break;
					case 'C':
						out.cubicTo(_Place(fm, point[0]), _Place(fm, point[1]),
							_Place(fm, point[2]));
						point += 3;
						break;
					case 'Z':
						out.close();
						break;
				}
			}
			fm.size.x += glyph->advance * kUnitsPerEm * fm.spacing.x;
			fm.length++;
		}
		fm.size.y = (fAscent + fDescent) * kUnitsPerEm;
		return true;
	}

	virtual void transform(tvg::Paint* paint, tvg::FontMetrics& fm, float)
	{
		const float scale = 1.0f / fm.scale;
		paint->transform({scale, 0, 0, 0, scale, fAscent * _Pixels(fm), 0, 0, 1});
	}

	virtual void release(tvg::FontMetrics& fm)
	{
		tvg::free(fm.engine);
		fm.engine = NULL;
	}

	virtual void copy(const tvg::FontMetrics& in, tvg::FontMetrics& out)
	{
		release(out);
		out = in;
		out.engine = NULL;
			// calloc() can throw
		if (in.engine != NULL)
			out.engine = tvg::calloc(1, 1);
	}

	virtual void metrics(const tvg::FontMetrics& fm, tvg::TextMetrics& out)
	{
		out.ascent = fAscent * _Pixels(fm);
		out.descent = -fDescent * _Pixels(fm);
		out.linegap = 0;
		out.advance = out.ascent - out.descent;
	}

	virtual bool metrics(const tvg::FontMetrics& fm, const char* text,
		tvg::GlyphMetrics& out, const char** next)
	{
		// A character has at most four bytes. This is called for each one, so do
		// not measure the rest of the text.
		const Glyph* glyph = _Glyph(NextCode(text, text + strnlen(text, 4)));
		if (next != NULL)
			*next = text;
		if (glyph == NULL)
			return false;

		// The points of curves are good enough here, this is for the height of
		// an "x".
		out = {};
		out.advance = glyph->advance * _Pixels(fm);
		for (size_t i = 1; i < glyph->points.size(); i += 2)
			out.max.y = std::max(out.max.y, -glyph->points[i] * _Pixels(fm));
		return true;
	}

private:
	static void _Spend(uint32_t cost)
	{
		if (svgNodeBudget <= cost) {
			svgNodeBudget = 0;
			throw std::length_error("too much text");
		}
		svgNodeBudget -= cost;
	}

	static float _Pixels(const tvg::FontMetrics& fm)
	{
		return fm.fontSize * DPI;
	}

	static tvg::Point _Place(const tvg::FontMetrics& fm,
		const tvg::Point& point)
	{
		return {point.x * kUnitsPerEm + fm.size.x, point.y * kUnitsPerEm};
	}

	const Glyph* _Glyph(uint32_t code)
	{
		if (code == 0)
			return NULL;
		std::map<uint32_t, Glyph>::iterator found = fGlyphs.find(code);
		if (found == fGlyphs.end()) {
			// Each new one takes several requests to the app_server, also when
			// no font has it.
			_Spend(128);
			Glyph glyph;
			if (!sFontSource->GetGlyph(fFont, code, &glyph))
				glyph.advance = -1;
			found = fGlyphs.insert(std::make_pair(code, glyph)).first;
		}
		return found->second.advance >= 0 ? &found->second : NULL;
	}

	FontSource::Font			fFont;
	std::string					fFamilies;
	float						fAscent;
	float						fDescent;
	std::map<uint32_t, Glyph>	fGlyphs;
};


// The name is "<weight> <i or n> <families>", see _buildText() in
// tvgSvgBuilder.cpp.
static tvg::FontLoader*
CreateFontLoader(const char* name)
{
	char* rest;
	FontSource::Font font;
	font.weight = strtol(name, &rest, 10);
	if (strlen(rest) < 3)
		return NULL;
	// ThorVG goes through a list of all fonts for each text.
	if (svgNodeBudget <= 1024) {
		svgNodeBudget = 0;
		return NULL;
	}
	svgNodeBudget -= 1024;
	font.italic = rest[1] == 'i';
	return new SourceFontLoader(font, rest + 3);
}


void
UseFontSource(FontSource* source)
{
	sFontSource = source;
	svgFontLoader = source != NULL ? CreateFontLoader : NULL;
}

} // namespace SVGCore
