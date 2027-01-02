/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef MARKDOWN_CORE_H
#define MARKDOWN_CORE_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace MarkdownCore {

enum StyleFlags {
	kStyleBold = 1 << 0,
	kStyleItalic = 1 << 1,
	kStyleUnderline = 1 << 2,
	kStyleStrikeout = 1 << 3,
	kStyleMonospace = 1 << 4
};

struct Color {
	uint8_t red = 0;
	uint8_t green = 0;
	uint8_t blue = 0;
	uint8_t alpha = 255;
};

struct Style {
	uint32_t flags = 0;
	float sizeFactor = 1.0f;
	Color color;
};

struct Run {
	size_t offset = 0;
	Style style;
};

struct Document {
	std::string text;
	std::vector<Run> runs;
};

// Renders Markdown to plain UTF-8 text plus a style run per formatting change.
// The first run is always at offset 0 when the text is not empty.
// When it fails, tooLarge tells whether the output got over the size limit.
bool Render(const char* input, size_t size, Document& document,
	bool* tooLarge = NULL);

// True when the start of the input is UTF-8 text without NUL bytes. Any
// such text is valid Markdown.
bool LooksLikeText(const char* input, size_t size);

// Renders Markdown to a standalone HTML document (UTF-8).
bool RenderHtml(const char* input, size_t size, std::string& html,
	bool* tooLarge = NULL);

} // namespace MarkdownCore

#endif // MARKDOWN_CORE_H
