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

#include <Bitmap.h>
#include <Catalog.h>
#include <DataIO.h>
#include <string.h>

#include <new>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "QOITranslator"


// qoi.h accepts up to 400 million pixels; decoding needs the pixels twice
// (qoi_decode()'s buffer and the bitmap), so stay well below that
static const uint64 kMaxPixels = 64 * 1024 * 1024;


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
	: BaseTranslator(B_TRANSLATE("QOI images"),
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
write_bitmap(BBitmap* bitmap, BPositionIO* target)
{
	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds = bitmap->Bounds();
	header.rowBytes = bitmap->BytesPerRow();
	header.colors = B_RGBA32;
	header.dataSize = bitmap->BitsLength();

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

	if (target->Write(&header, sizeof(header)) != (ssize_t)sizeof(header))
		return B_ERROR;
	if (target->Write(bitmap->Bits(), bitmap->BitsLength())
			!= (ssize_t)bitmap->BitsLength()) {
		return B_ERROR;
	}
	return B_OK;
}


status_t
QOITranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* info, BMessage* /*ioExtension*/, uint32 outType,
	BPositionIO* target, int32 /*baseType*/)
{
	if (outType == 0)
		outType = B_TRANSLATOR_BITMAP;

	if (info->type == QOI_IMAGE_FORMAT && outType == B_TRANSLATOR_BITMAP) {
		off_t fileSize = source->Seek(0, SEEK_END);
		if (fileSize < QOI_HEADER_SIZE + 8 || fileSize > 0x10000000LL)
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
		if (width == 0 || height == 0 || (uint64)width * height > kMaxPixels)
			return B_ERROR;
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

		BBitmap bitmap(BRect(0, 0, (int32)desc.width - 1,
			(int32)desc.height - 1), B_RGBA32);
		if (!bitmap.IsValid()) {
			free(decoded);
			return B_ERROR;
		}

		uint8* pixels = (uint8*)decoded;
		for (uint32 y = 0; y < desc.height; y++) {
			uint8* row = (uint8*)bitmap.Bits() + y * bitmap.BytesPerRow();
			const uint8* src = pixels + y * desc.width * 4;
			for (uint32 x = 0; x < desc.width; x++) {
				row[x * 4 + 0] = src[x * 4 + 2];
				row[x * 4 + 1] = src[x * 4 + 1];
				row[x * 4 + 2] = src[x * 4 + 0];
				row[x * 4 + 3] = src[x * 4 + 3];
			}
		}
		free(decoded);

		return write_bitmap(&bitmap, target);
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
		if ((!hasAlpha && header.colors != B_RGB32) || header.rowBytes == 0)
			return B_ERROR;

		int32 width = header.bounds.IntegerWidth() + 1;
		int32 height = header.bounds.IntegerHeight() + 1;
		if (width <= 0 || height <= 0 || (uint64)width * height > kMaxPixels) {
			return B_ERROR;
		}
		size_t rowBytes = header.rowBytes;
		if (rowBytes < (size_t)width * 4
			|| (uint64)rowBytes * height > header.dataSize) {
			return B_ERROR;
		}

		size_t dataSize = rowBytes * height;
		uint8* srcData = new (std::nothrow) uint8[dataSize];
		if (srcData == NULL)
			return B_NO_MEMORY;
		if (source->Read(srcData, dataSize) != (ssize_t)dataSize) {
			delete[] srcData;
			return B_ERROR;
		}

		size_t pixelsSize = (size_t)width * height * 4;
		uint8* rgba = (uint8*)malloc(pixelsSize);
		if (rgba == NULL) {
			delete[] srcData;
			return B_NO_MEMORY;
		}
		for (int32 y = 0; y < height; y++) {
			uint8* row = srcData + y * rowBytes;
			uint8* dst = rgba + y * (size_t)width * 4;
			for (int32 x = 0; x < width; x++) {
				dst[x * 4 + 0] = row[x * 4 + 2];
				dst[x * 4 + 1] = row[x * 4 + 1];
				dst[x * 4 + 2] = row[x * 4 + 0];
				dst[x * 4 + 3] = hasAlpha ? row[x * 4 + 3] : 255;
			}
		}
		delete[] srcData;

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
