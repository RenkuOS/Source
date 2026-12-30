/*
 * QOITranslator.cpp - QOI image translator for Haiku
 *
 * Copyright (c) 2026 Johan Wagenheim <johan@dospuntos.no>
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#define QOI_IMPLEMENTATION
#define QOI_NO_STDIO

#include "QOITranslator.h"
#include "ConfigView.h"
#include "qoi.h"

#include <Catalog.h>
#include <DataIO.h>
#include <string.h>

#include <new>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "QOITranslator"


// qoi.h accepts up to 400 million pixels; stay well below that
static const uint64 kMaxPixels = 64 * 1024 * 1024;
// TranslatorBitmap bounds are floats, exact only up to 2^24
static const uint32 kMaxSide = 65536;
// the largest file the encoder writes: header, 5 bytes per pixel (QOI_OP_RGBA)
// and the end marker
static const off_t kMaxFileSize = QOI_HEADER_SIZE + kMaxPixels * 5 + 8;


static const translation_format sInputFormats[] = {
	{ QOI_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/qoi", "QOI" },
	{ QOI_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 0.8f, 0.8f,
		"image/x-qoi", "QOI" },
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (QOITranslator)" }
};

static const translation_format sOutputFormats[] = {
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (QOITranslator)" },
	{ QOI_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/qoi", "QOI image" }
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


QOITranslator::QOITranslator()
	:
	BaseTranslator(B_TRANSLATE("QOI images"),
		B_TRANSLATE("QOI image translator"), QOI_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats, sOutputFormats, kNumOutputFormats,
		"QOITranslator_Settings", sDefaultSettings, kNumDefaultSettings,
		B_TRANSLATOR_BITMAP, QOI_IMAGE_FORMAT)
{
}


QOITranslator::~QOITranslator()
{
}


status_t
QOITranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* inFormat, BMessage* /*ioExtension*/,
	translator_info* info, uint32 outType)
{
	if (outType != 0 && outType != B_TRANSLATOR_BITMAP
		&& outType != QOI_IMAGE_FORMAT) {
		return B_NO_TRANSLATOR;
	}

	char magic[4];
	if (source->ReadAt(0, magic, sizeof(magic)) != (ssize_t)sizeof(magic))
		return B_NO_TRANSLATOR;
	if (memcmp(magic, "qoif", 4) != 0)
		return B_NO_TRANSLATOR;

	inFormat = &sInputFormats[0];
	info->type = inFormat->type;
	info->group = inFormat->group;
	info->quality = inFormat->quality;
	info->capability = inFormat->capability;
	strlcpy(info->name, inFormat->name, sizeof(info->name));
	strlcpy(info->MIME, inFormat->MIME, sizeof(info->MIME));
	return B_OK;
}


static status_t
write_bitmap(uint8* bits, uint32 width, uint32 height, bool headerOnly,
	bool dataOnly, BPositionIO* target)
{
	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds.Set(0, 0, width - 1, height - 1);
	header.rowBytes = width * 4;
	header.colors = B_RGBA32;
	header.dataSize = header.rowBytes * height;
	size_t dataSize = header.dataSize;

	swap_data(B_UINT32_TYPE, &header.magic, sizeof(uint32),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_RECT_TYPE, &header.bounds, sizeof(BRect),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_UINT32_TYPE, &header.rowBytes, sizeof(uint32),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_UINT32_TYPE, &header.colors, sizeof(color_space),
		B_SWAP_HOST_TO_BENDIAN);
	swap_data(B_UINT32_TYPE, &header.dataSize, sizeof(uint32),
		B_SWAP_HOST_TO_BENDIAN);

	if (!dataOnly
		&& target->Write(&header, sizeof(header)) != (ssize_t)sizeof(header)) {
		return B_ERROR;
	}
	if (!headerOnly && target->Write(bits, dataSize) != (ssize_t)dataSize)
		return B_ERROR;
	return B_OK;
}


status_t
QOITranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* info, BMessage* ioExtension, uint32 outType,
	BPositionIO* target, int32 /*baseType*/)
{
	if (outType == 0)
		outType = B_TRANSLATOR_BITMAP;

	if (info->type == QOI_IMAGE_FORMAT && outType == B_TRANSLATOR_BITMAP) {
		off_t fileSize = source->Seek(0, SEEK_END);
		if (fileSize < QOI_HEADER_SIZE + 8 || fileSize > kMaxFileSize)
			return B_ERROR;

		// check the size in the header before anything is allocated
		uint8 qoiHeader[QOI_HEADER_SIZE];
		if (source->ReadAt(0, qoiHeader, sizeof(qoiHeader))
				!= (ssize_t)sizeof(qoiHeader)) {
			return B_ERROR;
		}
		uint32 width = (uint32)qoiHeader[4] << 24 | qoiHeader[5] << 16
			| qoiHeader[6] << 8 | qoiHeader[7];
		uint32 height = (uint32)qoiHeader[8] << 24 | qoiHeader[9] << 16
			| qoiHeader[10] << 8 | qoiHeader[11];
		if (width == 0 || height == 0 || width > kMaxSide || height > kMaxSide
			|| (uint64)width * height > kMaxPixels) {
			return B_ERROR;
		}

		bool headerOnly = false;
		bool dataOnly = false;
		if (ioExtension != NULL) {
			ioExtension->FindBool(B_TRANSLATOR_EXT_HEADER_ONLY, &headerOnly);
			ioExtension->FindBool(B_TRANSLATOR_EXT_DATA_ONLY, &dataOnly);
		}
		if (headerOnly)
			return write_bitmap(NULL, width, height, true, dataOnly, target);

		source->Seek(0, SEEK_SET);

		uint8* buffer = new (std::nothrow) uint8[fileSize];
		if (buffer == NULL)
			return B_NO_MEMORY;
		if (source->Read(buffer, fileSize) != fileSize) {
			delete[] buffer;
			return B_ERROR;
		}

		// qoi_decode() fills a file that was cut short with its last pixel;
		// every complete file ends with the stream end marker
		static const uint8 kEndMarker[8] = { 0, 0, 0, 0, 0, 0, 0, 1 };
		if (memcmp(buffer + fileSize - sizeof(kEndMarker), kEndMarker,
				sizeof(kEndMarker)) != 0) {
			delete[] buffer;
			return B_ERROR;
		}

		qoi_desc desc;
		void* decoded = qoi_decode(buffer, (int)fileSize, &desc, 4);
		delete[] buffer;
		if (decoded == NULL || desc.width == 0 || desc.height == 0) {
			free(decoded);
			return B_ERROR;
		}

		// RGBA to B_RGBA32 (BGRA in memory), in place
		uint8* pixels = (uint8*)decoded;
		size_t pixelCount = (size_t)desc.width * desc.height;
		for (size_t i = 0; i < pixelCount; i++) {
			uint8 red = pixels[i * 4];
			pixels[i * 4] = pixels[i * 4 + 2];
			pixels[i * 4 + 2] = red;
		}

		status_t result = write_bitmap(pixels, desc.width, desc.height, false,
			dataOnly, target);
		free(decoded);
		return result;
	}

	if (info->type == B_TRANSLATOR_BITMAP && outType == QOI_IMAGE_FORMAT) {
		TranslatorBitmap header;
		if (source->Read(&header, sizeof(header)) != (ssize_t)sizeof(header))
			return B_ERROR;
		swap_data(B_UINT32_TYPE, &header.magic, sizeof(uint32),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_RECT_TYPE, &header.bounds, sizeof(BRect),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_UINT32_TYPE, &header.rowBytes, sizeof(uint32),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_UINT32_TYPE, &header.colors, sizeof(color_space),
			B_SWAP_BENDIAN_TO_HOST);
		swap_data(B_UINT32_TYPE, &header.dataSize, sizeof(uint32),
			B_SWAP_BENDIAN_TO_HOST);

		if (header.magic != B_TRANSLATOR_BITMAP)
			return B_NO_TRANSLATOR;
		// B_RGB32 has no alpha: its fourth byte is not defined
		bool hasAlpha = header.colors == B_RGBA32;
		if (!hasAlpha && header.colors != B_RGB32)
			return B_NO_TRANSLATOR;
		if (header.rowBytes == 0)
			return B_ERROR;

		int32 width = header.bounds.IntegerWidth() + 1;
		int32 height = header.bounds.IntegerHeight() + 1;
		if (width <= 0 || height <= 0 || (uint32)width > kMaxSide
			|| (uint32)height > kMaxSide
			|| (uint64)width * height > kMaxPixels) {
			return B_ERROR;
		}
		// rowBytes is only used to skip the padding, so a large value in the
		// header makes nothing allocate
		size_t usedBytes = (size_t)width * 4;
		if (header.rowBytes < usedBytes
			|| (uint64)header.rowBytes * height > header.dataSize) {
			return B_ERROR;
		}
		off_t padding = header.rowBytes - usedBytes;

		uint8* rgba = (uint8*)malloc(usedBytes * height);
		if (rgba == NULL)
			return B_NO_MEMORY;
		for (int32 y = 0; y < height; y++) {
			uint8* row = rgba + y * usedBytes;
			if (source->Read(row, usedBytes) != (ssize_t)usedBytes
				|| (padding > 0 && y + 1 < height
					&& source->Seek(padding, SEEK_CUR) < 0)) {
				free(rgba);
				return B_ERROR;
			}
			// B_RGBA32 (BGRA in memory) to RGBA, in place
			for (int32 x = 0; x < width; x++) {
				uint8 blue = row[x * 4];
				row[x * 4] = row[x * 4 + 2];
				row[x * 4 + 2] = blue;
				if (!hasAlpha)
					row[x * 4 + 3] = 255;
			}
		}

		qoi_desc desc;
		desc.width = (unsigned int)width;
		desc.height = (unsigned int)height;
		desc.channels = 4;
		desc.colorspace = QOI_SRGB;

		int outLength = 0;
		void* encoded = qoi_encode(rgba, &desc, &outLength);
		free(rgba);
		if (encoded == NULL)
			return B_ERROR;
		status_t result = target->Write(encoded, outLength) == outLength
			? B_OK : B_ERROR;
		free(encoded);
		return result;
	}

	return B_NO_TRANSLATOR;
}


BView*
QOITranslator::NewConfigView(TranslatorSettings* /*settings*/)
{
	return new ConfigView();
}


BTranslator*
make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/, ...)
{
	if (n != 0)
		return NULL;
	return new QOITranslator();
}
