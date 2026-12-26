/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#ifndef FONT_SOURCE_H
#define FONT_SOURCE_H

#include "SVGCore.h"

#include <Font.h>
#include <String.h>

#include <map>
#include <string>
#include <vector>


// The installed fonts. Needs a BApplication, for its link to the app_server.
class SystemFontSource : public SVGCore::FontSource {
public:
	virtual	void				GetHeight(const Font& font, float* ascent,
									float* descent);
	virtual	bool				GetGlyph(const Font& font, uint32_t code,
									SVGCore::Glyph* glyph);

private:
			struct Found {
				BFont				font;
				std::vector<BFont>	fallbacks;
					// those that had a character that the font misses
			};

			Found&				_Find(const Font& font);
			bool				_FindFallback(const char* text,
									Found& found, BFont* font);

			std::map<std::string, Found> fFound;
};


#endif	// FONT_SOURCE_H
