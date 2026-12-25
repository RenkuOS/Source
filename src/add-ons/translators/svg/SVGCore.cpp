/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * SVG rendering core, independent of Haiku.
 */

#include "SVGCore.h"
#include "SVGText.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <cmath>
#include <mutex>
#include <new>
#include <stdexcept>

#include <thorvg.h>


// ThorVG's svgNodeBudget (see thorvg/README.md): what is left of the nodes that
// a document may expand to. Drawing one element costs two.
extern uint32_t svgNodeBudget;


namespace SVGCore {

// ThorVG is built without thread support, so renders must not overlap.
static std::mutex sRenderMutex;


Image::Image()
	:
	pixels(NULL),
	width(0),
	height(0),
	stride(0)
{
}


Image::~Image()
{
	free(pixels);
}


Status
Render(const void* data, size_t size, Image* image, bool headerOnly,
	FontSource* fonts)
{
	if (image == NULL || data == NULL || size == 0)
		return kInvalidData;
	if (size > kMaxInputSize)
		return kTooLarge;

	free(image->pixels);
	image->pixels = NULL;
	image->width = 0;
	image->height = 0;
	image->stride = 0;

	std::lock_guard<std::mutex> lock(sRenderMutex);
	svgNodeBudget = kMaxNodes;
	UseFontSource(fonts);

	Status status = kRenderFailed;
	tvg::Picture* picture = NULL;
	tvg::SwCanvas* canvas = NULL;
	uint8_t* pixels = NULL;
	bool canvasOwnsPicture = false;
	uint32_t outWidth = 0;
	uint32_t outHeight = 0;
	bool initialized = false;

	// ThorVG reports allocation failure by throwing std::bad_alloc.
	try {
		if (tvg::Initializer::init(0) != tvg::Result::Success)
			return kRenderFailed;
		initialized = true;

		do {
			picture = tvg::Picture::gen();
			if (picture == NULL) {
				status = kOutOfMemory;
				break;
			}

			tvg::Result result = picture->load(
				static_cast<const char*>(data),
				static_cast<uint32_t>(size), "svg", NULL, true);
			if (svgNodeBudget == 0) {
				status = kTooLarge;
				break;
			}
			if (result != tvg::Result::Success) {
				status = kInvalidData;
				break;
			}

			float width = 0.0f;
			float height = 0.0f;
			result = picture->size(&width, &height);
			if (result != tvg::Result::Success) {
				status = kInvalidData;
				break;
			}
			if (!std::isfinite(width) || !std::isfinite(height)
				|| !(width > 0.0f) || !(height > 0.0f)) {
				status = kInvalidData;
				break;
			}
			if (width > static_cast<float>(kMaxSide)
				|| height > static_cast<float>(kMaxSide)) {
				status = kTooLarge;
				break;
			}

			// Match ThorVG's svg2png tool: fractional dimensions round up.
			outWidth = static_cast<uint32_t>(ceilf(width));
			outHeight = static_cast<uint32_t>(ceilf(height));
			if (outWidth == 0 || outHeight == 0) {
				status = kInvalidData;
				break;
			}
			if (outWidth > kMaxSide || outHeight > kMaxSide
				|| static_cast<uint64_t>(outWidth) * outHeight > kMaxPixels) {
				status = kTooLarge;
				break;
			}

			if (headerOnly) {
				status = kOk;
				break;
			}

			size_t bufferSize = static_cast<size_t>(outWidth) * outHeight * 4;
			pixels = static_cast<uint8_t*>(calloc(1, bufferSize));
			if (pixels == NULL) {
				status = kOutOfMemory;
				break;
			}

			canvas = tvg::SwCanvas::gen();
			if (canvas == NULL) {
				status = kOutOfMemory;
				break;
			}
			result = canvas->target(reinterpret_cast<uint32_t*>(pixels),
				outWidth, outWidth, outHeight, tvg::ColorSpace::ARGB8888S);
			if (result != tvg::Result::Success) {
				status = kRenderFailed;
				break;
			}

			result = canvas->add(picture);
			if (result != tvg::Result::Success) {
				status = kRenderFailed;
				break;
			}
			// The canvas owns the picture now; deleting the canvas releases it.
			canvasOwnsPicture = true;

			if (canvas->draw(true) != tvg::Result::Success
				|| canvas->sync() != tvg::Result::Success) {
				status = kRenderFailed;
				break;
			}

			status = kOk;
		} while (false);
	} catch (const std::bad_alloc&) {
		status = kOutOfMemory;
	} catch (const std::length_error&) {
		// The layers take too much memory, or there is too much to draw.
		status = kTooLarge;
	} catch (...) {
		status = kRenderFailed;
	}

	if (canvas != NULL)
		delete canvas;
	if (!canvasOwnsPicture && picture != NULL)
		tvg::Paint::rel(picture);
	if (initialized)
		tvg::Initializer::term();

	if (status == kOk) {
		image->pixels = pixels;
		image->width = outWidth;
		image->height = outHeight;
		image->stride = outWidth * 4;
		pixels = NULL;
	}
	free(pixels);
	return status;
}

} // namespace SVGCore
