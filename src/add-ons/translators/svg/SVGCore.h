/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * SVG rendering core, independent of Haiku.
 */

#ifndef SVG_CORE_H
#define SVG_CORE_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>


namespace SVGCore {

// The input is read whole, and the decoded pixels are allocated up front:
// bound both before trusting the dimensions in a small file.
static const uint64_t kMaxInputSize = 64 * 1024 * 1024;
static const uint64_t kMaxPixels = 64 * 1024 * 1024;
static const uint32_t kMaxSide = 65536;
static const uint32_t kMaxNodes = 1024 * 1024;

enum Status {
	kOk = 0,
	kInvalidData,
	kTooLarge,
	kOutOfMemory,
	kRenderFailed
};

struct Image {
	// B_RGBA32 byte order (blue, green, red, alpha), straight alpha.
	// NULL when only the dimensions were requested.
	uint8_t* pixels;
	uint32_t width;
	uint32_t height;
	uint32_t stride;

	Image();
	~Image();

private:
	Image(const Image&);
	Image& operator=(const Image&);
};

// All sizes are relative to that of the font, and y points down from the
// baseline.
struct Glyph {
	// one of M(ove), L(ine), C(urve), and Z (close), which take 1, 1, 3, and 0
	// points of two values each
	std::string			commands;
	std::vector<float>	points;
	float				advance;
};

class FontSource {
public:
	struct Font {
		// as in CSS: names with commas between them, maybe in quotes
		const char*		families;
		int				weight;
		bool			italic;
	};

	virtual				~FontSource() {}

	virtual void		GetHeight(const Font& font, float* ascent,
							float* descent) = 0;
	virtual bool		GetGlyph(const Font& font, uint32_t code,
							Glyph* glyph) = 0;
};

// Renders an SVG document to a newly allocated RGBA32 buffer. When headerOnly
// is true, only the dimensions are filled in and no pixel buffer is allocated.
// Text is left out when there are no fonts.
Status Render(const void* data, size_t size, Image* image,
	bool headerOnly = false, FontSource* fonts = NULL);

} // namespace SVGCore

#endif // SVG_CORE_H
