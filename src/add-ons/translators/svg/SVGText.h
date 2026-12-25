/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Lets ThorVG draw text with the glyphs of a SVGCore::FontSource.
 */

#ifndef SVG_TEXT_H
#define SVG_TEXT_H


namespace SVGCore {

class FontSource;

// Until the next call, text is drawn with this source, or not at all if it is
// NULL.
void UseFontSource(FontSource* source);

} // namespace SVGCore

#endif // SVG_TEXT_H
