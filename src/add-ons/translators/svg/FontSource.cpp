/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "FontSource.h"

#include <Shape.h>
#include <StringList.h>
#include <UnicodeChar.h>

#include <string.h>


// Hinting and rounding do not matter at this size.
static const float kFontSize = 1000;


class GlyphIterator : public BShapeIterator {
public:
	GlyphIterator(SVGCore::Glyph* glyph)
		:
		fGlyph(glyph)
	{
	}

	virtual status_t IterateMoveTo(BPoint* point)
	{
		return _Add('M', point, 1);
	}

	virtual status_t IterateLineTo(int32 count, BPoint* points)
	{
		for (int32 i = 0; i < count; i++)
			_Add('L', points + i, 1);
		return B_OK;
	}

	virtual status_t IterateBezierTo(int32 count, BPoint* points)
	{
		for (int32 i = 0; i < count; i++)
			_Add('C', points + i * 3, 3);
		return B_OK;
	}

	virtual status_t IterateClose()
	{
		// The shape of a space is only closed.
		return fGlyph->commands.empty() ? B_OK : _Add('Z', NULL, 0);
	}

private:
	status_t _Add(char command, const BPoint* points, int32 count)
	{
		// The contours of a glyph are not closed one by one.
		if (command == 'M' && !fGlyph->commands.empty())
			fGlyph->commands += 'Z';
		fGlyph->commands += command;
		for (int32 i = 0; i < count; i++) {
			fGlyph->points.push_back(points[i].x / kFontSize);
			fGlyph->points.push_back(points[i].y / kFontSize);
		}
		return B_OK;
	}

	SVGCore::Glyph*	fGlyph;
};


void
SystemFontSource::GetHeight(const Font& font, float* ascent, float* descent)
{
	font_height height = {};
	_Find(font).font.GetHeight(&height);
	*ascent = height.ascent / kFontSize;
	*descent = height.descent / kFontSize;
}


bool
SystemFontSource::GetGlyph(const Font& font, uint32_t code,
	SVGCore::Glyph* glyph)
{
	char text[5] = {};
	char* end = text;
	BUnicodeChar::ToUTF8(code, &end);

	Found& found = _Find(font);
	BFont systemFont = found.font;
	bool hasGlyph = false;
	systemFont.GetHasGlyphs(text, 1, &hasGlyph, false);
	if (!hasGlyph && !_FindFallback(text, found, &systemFont))
		return false;

	float escapement = 0;
	systemFont.GetEscapements(text, 1, &escapement);
	glyph->advance = escapement;

	BShape shape;
	BShape* shapes[] = { &shape };
	systemFont.GetGlyphShapes(text, 1, shapes);
	GlyphIterator(glyph).Iterate(&shape);
	return true;
}


SystemFontSource::Found&
SystemFontSource::_Find(const Font& font)
{
	std::string key(font.families);
	key += font.weight >= 600 ? "/bold" : "/";
	key += font.italic ? "/italic" : "/";
	std::map<std::string, Found>::iterator known = fFound.find(key);
	if (known != fFound.end())
		return known->second;

	BFont found(be_plain_font);
	BStringList families;
	BString(font.families).Split(",", true, families);
	for (int32 i = 0; i < families.CountStrings(); i++) {
		BString family = families.StringAt(i);
		family.RemoveSet("\"'").Trim();
		if (family.ICompare("sans-serif") == 0
			|| family.ICompare("system-ui") == 0) {
			break;
		}
		if (family.ICompare("monospace") == 0) {
			found = be_fixed_font;
			break;
		}
		if (family.ICompare("serif") == 0)
			family = "Noto Serif";

		font_family name;
		strlcpy(name, family, sizeof(name));
		if (family.Length() > 0 && found.SetFamilyAndStyle(name, NULL) == B_OK)
			break;
	}

	font_family family;
	font_style style;
	found.GetFamilyAndStyle(&family, &style);
	uint16 face = font.weight >= 600 ? B_BOLD_FACE : 0;
	if (font.italic)
		face |= B_ITALIC_FACE;
	found.SetFamilyAndFace(family, face != 0 ? face : B_REGULAR_FACE);
	found.SetSize(kFontSize);

	Found& result = fFound[key];
	result.font = found;
	return result;
}


bool
SystemFontSource::_FindFallback(const char* text, Found& found, BFont* font)
{
	bool hasGlyph = false;
	for (size_t i = 0; i < found.fallbacks.size(); i++) {
		found.fallbacks[i].GetHasGlyphs(text, 1, &hasGlyph, false);
		if (hasGlyph) {
			*font = found.fallbacks[i];
			return true;
		}
	}

	// The app_server knows whether one of its fallback fonts has the character,
	// but not which.
	bool exists = false;
	font->GetHasGlyphs(text, 1, &exists, true);
	if (!exists)
		return false;

	const int32 count = count_font_families();
	for (int32 i = 0; i < count; i++) {
		font_family family;
		BFont fallback(*font);
		if (get_font_family(i, &family) != B_OK
			|| fallback.SetFamilyAndStyle(family, NULL) != B_OK) {
			continue;
		}
		fallback.GetHasGlyphs(text, 1, &hasGlyph, false);
		if (hasGlyph) {
			found.fallbacks.push_back(fallback);
			*font = fallback;
			return true;
		}
	}
	return false;
}
