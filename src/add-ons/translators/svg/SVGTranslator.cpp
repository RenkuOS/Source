/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * SVG image translator for Haiku
 */

#include "SVGTranslator.h"
#include "ConfigView.h"
#include "FontSource.h"
#include "SVGCore.h"

#include <Application.h>
#include <ByteOrder.h>
#include <Catalog.h>
#include <Errors.h>
#include <GraphicsDefs.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <new>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "SVGTranslator"


static const translation_format sInputFormats[] = {
	{ SVG_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 0.8f, 0.8f,
		"image/svg+xml", "SVG image" }
};

static const translation_format sOutputFormats[] = {
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1.0f, 1.0f,
		"image/x-be-bitmap", "Be Bitmap Format (SVGTranslator)" }
};

static const TranSetting sDefaultSettings[] = {
	{ B_TRANSLATOR_EXT_HEADER_ONLY, TRAN_SETTING_BOOL, false },
	{ B_TRANSLATOR_EXT_DATA_ONLY, TRAN_SETTING_BOOL, false }
};

static const uint32 kNumInputFormats
	= sizeof(sInputFormats) / sizeof(translation_format);
static const uint32 kNumOutputFormats
	= sizeof(sOutputFormats) / sizeof(translation_format);
static const uint32 kNumDefaultSettings
	= sizeof(sDefaultSettings) / sizeof(TranSetting);

// A long comment or DOCTYPE can come before the root element.
static const size_t kIdentifySizes[] = { 4096, 65536 };


// Accepts an XML declaration, comments, and a DOCTYPE before the root, and
// requires the first element to be <svg>.
static bool
LooksLikeSVG(const uint8* data, size_t length)
{
	size_t i = 0;
	if (length >= 3 && data[0] == 0xef && data[1] == 0xbb && data[2] == 0xbf)
		i = 3;

	while (i < length) {
		while (i < length && (data[i] == ' ' || data[i] == '\t'
				|| data[i] == '\r' || data[i] == '\n')) {
			i++;
		}
		if (i >= length || data[i] != '<')
			return false;
		i++;
		if (i >= length)
			return false;

		if (data[i] == '?') {
			i++;
			while (i + 1 < length
				&& !(data[i] == '?' && data[i + 1] == '>')) {
				i++;
			}
			if (i + 1 >= length)
				return false;
			i += 2;
			continue;
		}

		if (data[i] == '!') {
			if (length - i >= 3 && data[i + 1] == '-'
				&& data[i + 2] == '-') {
				i += 3;
				while (i + 2 < length
					&& !(data[i] == '-' && data[i + 1] == '-'
						&& data[i + 2] == '>')) {
					i++;
				}
				if (i + 2 >= length)
					return false;
				i += 3;
				continue;
			}
			if (length - i >= 8
				&& strncasecmp(reinterpret_cast<const char*>(data + i + 1),
					"DOCTYPE", 7) == 0) {
				i += 8;
				int bracketDepth = 0;
				char quote = 0;
				bool closed = false;
				while (i < length) {
					char c = static_cast<char>(data[i++]);
					if (quote != 0) {
						if (c == quote)
							quote = 0;
					} else if (c == '"' || c == '\'') {
						quote = c;
					} else if (c == '[') {
						bracketDepth++;
					} else if (c == ']' && bracketDepth > 0) {
						bracketDepth--;
					} else if (c == '>' && bracketDepth == 0) {
						closed = true;
						break;
					}
				}
				if (!closed)
					return false;
				continue;
			}
			return false;
		}

		if (length - i >= 3 && data[i] == 's' && data[i + 1] == 'v'
			&& data[i + 2] == 'g') {
			size_t after = i + 3;
			if (after == length)
				return true;
			char c = static_cast<char>(data[after]);
			if (c == '>' || c == '/' || c == ' ' || c == '\t' || c == '\r'
				|| c == '\n') {
				return true;
			}
		}
		return false;
	}
	return false;
}


static status_t
WriteBitmap(const SVGCore::Image& image, bool headerOnly, bool dataOnly,
	BPositionIO* target)
{
	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds = BRect(0, 0, image.width - 1, image.height - 1);
	header.rowBytes = image.stride;
	header.colors = B_RGBA32;
	header.dataSize = image.stride * image.height;

	swap_data(B_UINT32_TYPE, &header, sizeof(header), B_SWAP_HOST_TO_BENDIAN);

	if (!dataOnly) {
		status_t status = target->WriteExactly(&header, sizeof(header));
		if (status != B_OK)
			return status;
	}
	if (!headerOnly) {
		if (image.pixels == NULL)
			return B_ERROR;
		size_t size = static_cast<size_t>(image.stride) * image.height;
		return target->WriteExactly(image.pixels, size);
	}
	return B_OK;
}


SVGTranslator::SVGTranslator()
	:
	BaseTranslator(B_TRANSLATE("SVG images"),
		B_TRANSLATE("SVG image translator"), SVG_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats, sOutputFormats, kNumOutputFormats,
		"SVGTranslator_Settings", sDefaultSettings, kNumDefaultSettings,
		B_TRANSLATOR_BITMAP, SVG_IMAGE_FORMAT)
{
}


SVGTranslator::~SVGTranslator()
{
}


status_t
SVGTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* /*inFormat*/, BMessage* /*ioExtension*/,
	translator_info* info, uint32 outType)
{
	if (source == NULL || info == NULL)
		return B_BAD_VALUE;
	if (outType != 0 && outType != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	bool found = false;
	for (size_t size : kIdentifySizes) {
		uint8* buffer = static_cast<uint8*>(malloc(size));
		if (buffer == NULL)
			return B_NO_MEMORY;
		ssize_t length = source->ReadAt(source->Position(), buffer, size);
		found = length > 0 && LooksLikeSVG(buffer, length);
		bool isMarkup = length > 0 && strchr("<\xef \t\r\n", buffer[0]) != NULL
			&& buffer[0] != '\0';
		free(buffer);
		if (found || !isMarkup || length < static_cast<ssize_t>(size))
			break;
	}
	if (!found)
		return B_NO_TRANSLATOR;

	info->type = sInputFormats[0].type;
	info->group = sInputFormats[0].group;
	info->quality = sInputFormats[0].quality;
	info->capability = sInputFormats[0].capability;
	strlcpy(info->name, sInputFormats[0].name, sizeof(info->name));
	strlcpy(info->MIME, sInputFormats[0].MIME, sizeof(info->MIME));
	return B_OK;
}


status_t
SVGTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* /*info*/, BMessage* ioExtension, uint32 outType,
	BPositionIO* target, int32 baseType)
{
	if (source == NULL || target == NULL)
		return B_BAD_VALUE;
	if (outType == 0)
		outType = B_TRANSLATOR_BITMAP;
	if (outType != B_TRANSLATOR_BITMAP || baseType != 0)
		return B_NO_TRANSLATOR;

	off_t start = source->Position();
	off_t end;
	status_t result = source->GetSize(&end);
	if (result != B_OK)
		return result;
	if (start < 0 || end <= start)
		return B_ERROR;
	if (static_cast<uint64>(end - start) > SVGCore::kMaxInputSize)
		return B_FILE_TOO_LARGE;

	size_t size = static_cast<size_t>(end - start);
	uint8* input = static_cast<uint8*>(malloc(size));
	if (input == NULL)
		return B_NO_MEMORY;
	result = source->ReadAtExactly(start, input, size);
	if (result != B_OK) {
		free(input);
		return result;
	}

	bool headerOnly = false;
	bool dataOnly = false;
	if (ioExtension != NULL) {
		ioExtension->FindBool(B_TRANSLATOR_EXT_HEADER_ONLY, &headerOnly);
		ioExtension->FindBool(B_TRANSLATOR_EXT_DATA_ONLY, &dataOnly);
	}

	SVGCore::Image image;
	SystemFontSource fonts;
	SVGCore::Status status = SVGCore::Render(input, size, &image, headerOnly,
		be_app != NULL ? &fonts : NULL);
	free(input);
	if (status != SVGCore::kOk)
		return status == SVGCore::kOutOfMemory ? B_NO_MEMORY : B_ERROR;

	return WriteBitmap(image, headerOnly, dataOnly, target);
}


BView*
SVGTranslator::NewConfigView(TranslatorSettings* settings)
{
	if (settings != NULL)
		settings->Release();
	return new (std::nothrow) ConfigView();
}


BTranslator*
make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/, ...)
{
	if (n != 0)
		return NULL;
	return new (std::nothrow) SVGTranslator();
}
