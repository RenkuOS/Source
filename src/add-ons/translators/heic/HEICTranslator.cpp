/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * HEIC image translator for Haiku. Reading: the container is read by
 * HEIFReader, the HEVC pictures are decoded by the hevc.js decoder
 * (src/libs/hevc) and converted to B_RGBA32. Writing: HEICEncoder, with the
 * HEVC encoder ported from gen2brain/h265 (src/libs/hevc/encoder).
 */

#include "HEICTranslator.h"
#include "ConfigView.h"
#include "HEICDecoder.h"
#include "HEICEncoder.h"
#include "HEIFReader.h"

#include <Catalog.h>
#include <DataIO.h>

#include <string.h>

#include <new>
#include <vector>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "HEICTranslator"


static const off_t kMaxFileSize = 256 * 1024 * 1024;


static const translation_format sInputFormats[] = {
	{ HEIC_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/heic", "HEIC" },
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (HEICTranslator)" }
};

static const translation_format sOutputFormats[] = {
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (HEICTranslator)" },
	{ HEIC_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/heic", "HEIC image" }
};

static const TranSetting sDefaultSettings[] = {
	{ B_TRANSLATOR_EXT_HEADER_ONLY, TRAN_SETTING_BOOL, false },
	{ B_TRANSLATOR_EXT_DATA_ONLY, TRAN_SETTING_BOOL, false },
	{ HEIC_SETTING_QUALITY, TRAN_SETTING_INT32, 60 },
	{ HEIC_SETTING_ALL_CORES, TRAN_SETTING_BOOL, true }
};

static const uint32 kNumInputFormats
	= sizeof(sInputFormats) / sizeof(translation_format);
static const uint32 kNumOutputFormats
	= sizeof(sOutputFormats) / sizeof(translation_format);
static const uint32 kNumDefaultSettings
	= sizeof(sDefaultSettings) / sizeof(TranSetting);


namespace {

uint32
read_be(const uint8* data, uint32 bytes)
{
	uint32 value = 0;
	for (uint32 i = 0; i < bytes; i++)
		value = value << 8 | data[i];
	return value;
}


// Writes a B_RGBA32 bitmap; bits may be NULL for the header alone.
status_t
write_image(const uint8* bits, uint32 width, uint32 height, bool headerOnly,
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

}	// namespace


HEICTranslator::HEICTranslator()
	:
	BaseTranslator(B_TRANSLATE("HEIC images"),
		B_TRANSLATE("HEIC image translator"), HEIC_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats, sOutputFormats, kNumOutputFormats,
		"HEICTranslator_Settings", sDefaultSettings, kNumDefaultSettings,
		B_TRANSLATOR_BITMAP, HEIC_IMAGE_FORMAT)
{
}


HEICTranslator::~HEICTranslator()
{
}


status_t
HEICTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* inFormat, BMessage* /*ioExtension*/,
	translator_info* info, uint32 outType)
{
	// writing HEIC needs a bitmap, which BaseTranslator identifies itself
	if (outType != 0 && outType != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	// an ftyp box first, with one of the HEIC brands as major or
	// compatible brand
	uint8 header[64];
	ssize_t length = source->ReadAt(0, header, sizeof(header));
	if (length < 16 || read_be(header + 4, 4) != HEIF_FOURCC('f', 't', 'y', 'p'))
		return B_NO_TRANSLATOR;
	uint32 boxSize = read_be(header, 4);
	if (boxSize < 16 || boxSize > (uint32)length)
		boxSize = (uint32)length;
	bool found = false;
	for (uint32 offset = 8; offset + 4 <= boxSize && !found; offset += 4) {
		if (offset == 12)
			continue;	// minor_version
		switch (read_be(header + offset, 4)) {
			case HEIF_FOURCC('h', 'e', 'i', 'c'):
			case HEIF_FOURCC('h', 'e', 'i', 'x'):
			case HEIF_FOURCC('h', 'e', 'i', 'm'):
			case HEIF_FOURCC('h', 'e', 'i', 's'):
				found = true;
				break;
		}
	}
	if (!found)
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


status_t
HEICTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* info, BMessage* ioExtension, uint32 outType,
	BPositionIO* target, int32 /*baseType*/)
{
	if (info->type == B_TRANSLATOR_BITMAP && outType == HEIC_IMAGE_FORMAT)
		return _Encode(source, target);
	if (outType == 0)
		outType = B_TRANSLATOR_BITMAP;
	if (info->type != HEIC_IMAGE_FORMAT || outType != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	off_t fileSize = source->Seek(0, SEEK_END);
	if (fileSize < 16 || fileSize > kMaxFileSize)
		return B_ERROR;
	uint8* buffer = new (std::nothrow) uint8[fileSize];
	if (buffer == NULL)
		return B_NO_MEMORY;
	// a stream other than a file may return less than asked
	for (off_t done = 0; done < fileSize;) {
		ssize_t bytes = source->ReadAt(done, buffer + done, fileSize - done);
		if (bytes <= 0) {
			delete[] buffer;
			return B_ERROR;
		}
		done += bytes;
	}

	bool headerOnly = false;
	bool dataOnly = false;
	if (ioExtension != NULL) {
		ioExtension->FindBool(B_TRANSLATOR_EXT_HEADER_ONLY, &headerOnly);
		ioExtension->FindBool(B_TRANSLATOR_EXT_DATA_ONLY, &dataOnly);
	}

	status_t status;
	if (headerOnly) {
		// the size is in the container; nothing needs decoding
		uint32 width;
		uint32 height;
		status = heic_size(buffer, (size_t)fileSize, &width, &height);
		if (status == B_OK)
			status = write_image(NULL, width, height, true, dataOnly, target);
	} else {
		HEICImage image;
		status = decode_heic(buffer, (size_t)fileSize, image);
		if (status == B_OK) {
			status = write_image(image.bits, image.width, image.height, false,
				dataOnly, target);
		}
	}
	delete[] buffer;
	return status;
}


// Writes a bitmap as HEIC.
status_t
HEICTranslator::_Encode(BPositionIO* source, BPositionIO* target)
{
	std::vector<uint8> file;
	status_t status = encode_bitmap(source,
		fSettings->SetGetInt32(HEIC_SETTING_QUALITY),
		fSettings->SetGetBool(HEIC_SETTING_ALL_CORES), file);
	if (status != B_OK)
		return status;
	return target->Write(file.data(), file.size()) == (ssize_t)file.size()
		? B_OK : B_ERROR;
}


BView*
HEICTranslator::NewConfigView(TranslatorSettings* settings)
{
	return new (std::nothrow) ConfigView(settings);
}


BTranslator*
make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/, ...)
{
	if (n != 0)
		return NULL;
	return new HEICTranslator();
}
