/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * JPEG XL image translator for Haiku
 */

#include "JXLTranslator.h"
#include "ConfigView.h"

#include <Bitmap.h>
#include <Catalog.h>
#include <DataIO.h>
#include <stdlib.h>
#include <string.h>

#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <jxl/types.h>

#include <new>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "JXLTranslator"


// decoding holds the pixels twice (libjxl's output buffer and the bitmap),
// so the size from a small file's header must not be trusted without limit
static const uint64 kMaxPixels = 64 * 1024 * 1024;
// BBitmap bounds are floats; keep each side well inside their exact range
static const uint32 kMaxSide = 65536;


static const translation_format sInputFormats[] = {
	{ JXL_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/jxl", "JPEG XL" },
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (JXLTranslator)" }
};

static const translation_format sOutputFormats[] = {
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 1, 1,
		"image/x-be-bitmap", "Be Bitmap Format (JXLTranslator)" },
	{ JXL_IMAGE_FORMAT, B_TRANSLATOR_BITMAP, 1, 1,
		"image/jxl", "JPEG XL image" }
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


JXLTranslator::JXLTranslator()
	:
	BaseTranslator(B_TRANSLATE("JPEG XL images"),
		B_TRANSLATE("JPEG XL image translator"), JXL_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats, sOutputFormats, kNumOutputFormats,
		"JXLTranslator_Settings", sDefaultSettings, kNumDefaultSettings,
		B_TRANSLATOR_BITMAP, JXL_IMAGE_FORMAT)
{
}


JXLTranslator::~JXLTranslator()
{
}


status_t
JXLTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* inFormat, BMessage* /*ioExtension*/,
	translator_info* info, uint32 outType)
{
	if (outType != 0 && outType != B_TRANSLATOR_BITMAP
		&& outType != JXL_IMAGE_FORMAT) {
		return B_NO_TRANSLATOR;
	}

	// a bare codestream starts with FF 0A, the container with its
	// 12-byte signature box; a tiny codestream can be shorter than that
	static const uint8 kSignatureBox[12]
		= { 0, 0, 0, 12, 'J', 'X', 'L', ' ', '\r', '\n', 0x87, '\n' };
	uint8 header[sizeof(kSignatureBox)];
	ssize_t length = source->ReadAt(0, header, sizeof(header));
	bool codestream = length >= 2 && header[0] == 0xff && header[1] == 0x0a;
	bool container = length == (ssize_t)sizeof(header)
		&& memcmp(header, kSignatureBox, sizeof(header)) == 0;
	if (!codestream && !container)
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
write_bitmap(BBitmap* bitmap, bool headerOnly, bool dataOnly,
	BPositionIO* target)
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

	if (!dataOnly
		&& target->Write(&header, sizeof(header)) != (ssize_t)sizeof(header)) {
		return B_ERROR;
	}
	if (!headerOnly && target->Write(bitmap->Bits(), bitmap->BitsLength())
			!= (ssize_t)bitmap->BitsLength()) {
		return B_ERROR;
	}
	return B_OK;
}


static status_t
decode_jxl(const uint8* data, size_t size, BBitmap** _bitmap)
{
	JxlDecoder* decoder = JxlDecoderCreate(NULL);
	if (decoder == NULL)
		return B_NO_MEMORY;

	JxlDecoderSubscribeEvents(decoder, JXL_DEC_BASIC_INFO
		| JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE);
	JxlDecoderSetInput(decoder, data, size);

	JxlBasicInfo basicInfo;
	memset(&basicInfo, 0, sizeof(basicInfo));

	JxlPixelFormat format;
	format.data_type = JXL_TYPE_UINT8;
	format.endianness = JXL_NATIVE_ENDIAN;
	format.align = 0;
	format.num_channels = 0;

	uint8* pixels = NULL;
	size_t pixelsSize = 0;
	status_t result = B_ERROR;

	for (;;) {
		JxlDecoderStatus status = JxlDecoderProcessInput(decoder);
		if (status == JXL_DEC_BASIC_INFO) {
			if (JxlDecoderGetBasicInfo(decoder, &basicInfo) != JXL_DEC_SUCCESS)
				break;
			if (basicInfo.xsize == 0 || basicInfo.ysize == 0
				|| basicInfo.xsize > kMaxSide || basicInfo.ysize > kMaxSide
				|| (uint64)basicInfo.xsize * basicInfo.ysize > kMaxPixels
				|| basicInfo.have_animation
				|| (basicInfo.num_color_channels != 1
					&& basicInfo.num_color_channels != 3)) {
				break;
			}
			format.num_channels = basicInfo.num_color_channels
				+ (basicInfo.alpha_bits != 0 ? 1 : 0);
		} else if (status == JXL_DEC_COLOR_ENCODING) {
			// A lossy (XYB) image with an ICC profile would otherwise be
			// decoded to linear sRGB, which looks far too dark as sRGB.
			// Other images keep their own colour encoding; this is ignored.
			JxlColorEncoding sRGB;
			memset(&sRGB, 0, sizeof(sRGB));
			sRGB.color_space = basicInfo.num_color_channels == 1
				? JXL_COLOR_SPACE_GRAY : JXL_COLOR_SPACE_RGB;
			sRGB.white_point = JXL_WHITE_POINT_D65;
			sRGB.primaries = JXL_PRIMARIES_SRGB;
			sRGB.transfer_function = JXL_TRANSFER_FUNCTION_SRGB;
			sRGB.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
			JxlDecoderSetPreferredColorProfile(decoder, &sRGB);
		} else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
			if (format.num_channels == 0
				|| JxlDecoderImageOutBufferSize(decoder, &format, &pixelsSize)
					!= JXL_DEC_SUCCESS) {
				break;
			}
			if (pixelsSize != (size_t)basicInfo.xsize * basicInfo.ysize
					* format.num_channels) {
				break;
			}
			pixels = (uint8*)malloc(pixelsSize);
			if (pixels == NULL) {
				result = B_NO_MEMORY;
				break;
			}
			if (JxlDecoderSetImageOutBuffer(decoder, &format, pixels,
					pixelsSize) != JXL_DEC_SUCCESS) {
				break;
			}
		} else if (status == JXL_DEC_FULL_IMAGE) {
			if (pixels == NULL)
				break;
			BBitmap* bitmap = new (std::nothrow) BBitmap(BRect(0, 0,
				(int32)basicInfo.xsize - 1, (int32)basicInfo.ysize - 1),
				B_RGBA32);
			if (bitmap == NULL || !bitmap->IsValid()) {
				delete bitmap;
				break;
			}

			for (uint32_t y = 0; y < basicInfo.ysize; y++) {
				uint8* row = (uint8*)bitmap->Bits() + y * bitmap->BytesPerRow();
				const uint8* src = pixels
					+ y * (size_t)basicInfo.xsize * format.num_channels;
				for (uint32_t x = 0; x < basicInfo.xsize; x++) {
					uint8 r, g, b, a;
					if (basicInfo.num_color_channels == 1) {
						r = g = b = src[x * format.num_channels];
						a = format.num_channels == 2
							? src[x * 2 + 1] : 255;
					} else {
						r = src[x * format.num_channels];
						g = src[x * format.num_channels + 1];
						b = src[x * format.num_channels + 2];
						a = format.num_channels == 4
							? src[x * 4 + 3] : 255;
					}
					if (basicInfo.alpha_premultiplied && a != 0 && a != 255) {
						// B_RGBA32 has straight alpha
						r = (uint8)min_c(255, (r * 255 + a / 2) / a);
						g = (uint8)min_c(255, (g * 255 + a / 2) / a);
						b = (uint8)min_c(255, (b * 255 + a / 2) / a);
					}
					row[x * 4 + 0] = b;
					row[x * 4 + 1] = g;
					row[x * 4 + 2] = r;
					row[x * 4 + 3] = a;
				}
			}
			*_bitmap = bitmap;
			result = B_OK;
			break;
		} else {
			// errors, truncated input, or the end without a full image
			break;
		}
	}

	free(pixels);
	JxlDecoderDestroy(decoder);
	return result;
}


static status_t
encode_jxl(const BBitmap* bitmap, bool hasAlpha, BPositionIO* target)
{
	JxlEncoder* encoder = JxlEncoderCreate(NULL);
	if (encoder == NULL)
		return B_NO_MEMORY;
	JxlEncoderOptions* options = JxlEncoderOptionsCreate(encoder, NULL);
	if (options == NULL) {
		JxlEncoderDestroy(encoder);
		return B_NO_MEMORY;
	}
	JxlEncoderOptionsSetLossless(options, JXL_TRUE);

	JxlBasicInfo info;
	JxlEncoderInitBasicInfo(&info);
	info.xsize = bitmap->Bounds().IntegerWidth() + 1;
	info.ysize = bitmap->Bounds().IntegerHeight() + 1;
	// lossless: no XYB transform, the samples are kept as they are
	info.uses_original_profile = JXL_TRUE;
	info.num_extra_channels = hasAlpha ? 1 : 0;
	info.alpha_bits = hasAlpha ? 8 : 0;
	info.alpha_exponent_bits = 0;

	JxlColorEncoding color;
	JxlColorEncodingSetToSRGB(&color, JXL_FALSE);
	if (JxlEncoderSetColorEncoding(encoder, &color) != JXL_ENC_SUCCESS
		|| JxlEncoderSetBasicInfo(encoder, &info) != JXL_ENC_SUCCESS) {
		JxlEncoderDestroy(encoder);
		return B_ERROR;
	}

	uint32 channels = hasAlpha ? 4 : 3;
	size_t pixelsSize = (size_t)info.xsize * info.ysize * channels;
	uint8* pixels = (uint8*)malloc(pixelsSize);
	if (pixels == NULL) {
		JxlEncoderDestroy(encoder);
		return B_NO_MEMORY;
	}
	for (uint32_t y = 0; y < info.ysize; y++) {
		const uint8* row = (const uint8*)bitmap->Bits()
			+ y * bitmap->BytesPerRow();
		uint8* dst = pixels + y * (size_t)info.xsize * channels;
		for (uint32_t x = 0; x < info.xsize; x++) {
			dst[x * channels + 0] = row[x * 4 + 2];
			dst[x * channels + 1] = row[x * 4 + 1];
			dst[x * channels + 2] = row[x * 4 + 0];
			if (hasAlpha)
				dst[x * 4 + 3] = row[x * 4 + 3];
		}
	}

	JxlPixelFormat format;
	format.num_channels = channels;
	format.data_type = JXL_TYPE_UINT8;
	format.endianness = JXL_NATIVE_ENDIAN;
	format.align = 0;

	status_t result = B_ERROR;
	if (JxlEncoderAddImageFrame(options, &format, pixels, pixelsSize)
			== JXL_ENC_SUCCESS) {
		JxlEncoderCloseInput(encoder);

		size_t capacity = 4096;
		size_t used = 0;
		uint8* output = (uint8*)malloc(capacity);
		if (output != NULL) {
			uint8* next = output;
			size_t available = capacity;
			for (;;) {
				JxlEncoderStatus status = JxlEncoderProcessOutput(encoder,
					&next, &available);
				if (status == JXL_ENC_SUCCESS) {
					used = next - output;
					result = target->Write(output, used) == (ssize_t)used
						? B_OK : B_ERROR;
					break;
				}
				if (status != JXL_ENC_NEED_MORE_OUTPUT)
					break;
				used = next - output;
				size_t grow = capacity;
				uint8* bigger = (uint8*)realloc(output, capacity + grow);
				if (bigger == NULL)
					break;
				output = bigger;
				capacity += grow;
				next = output + used;
				available = capacity - used;
			}
			free(output);
		} else {
			result = B_NO_MEMORY;
		}
	}

	free(pixels);
	JxlEncoderDestroy(encoder);
	return result;
}


status_t
JXLTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* info, BMessage* ioExtension, uint32 outType,
	BPositionIO* target, int32 /*baseType*/)
{
	if (outType == 0)
		outType = B_TRANSLATOR_BITMAP;

	if (info->type == JXL_IMAGE_FORMAT && outType == B_TRANSLATOR_BITMAP) {
		off_t fileSize = source->Seek(0, SEEK_END);
		if (fileSize < 2 || fileSize > 0x10000000LL)
			return B_ERROR;
		source->Seek(0, SEEK_SET);
		uint8* buffer = new (std::nothrow) uint8[fileSize];
		if (buffer == NULL)
			return B_NO_MEMORY;
		if (source->Read(buffer, fileSize) != fileSize) {
			delete[] buffer;
			return B_ERROR;
		}

		BBitmap* bitmap = NULL;
		status_t result = decode_jxl(buffer, (size_t)fileSize, &bitmap);
		delete[] buffer;
		if (result != B_OK)
			return result;
		bool headerOnly = false;
		bool dataOnly = false;
		if (ioExtension != NULL) {
			ioExtension->FindBool(B_TRANSLATOR_EXT_HEADER_ONLY, &headerOnly);
			ioExtension->FindBool(B_TRANSLATOR_EXT_DATA_ONLY, &dataOnly);
		}
		result = write_bitmap(bitmap, headerOnly, dataOnly, target);
		delete bitmap;
		return result;
	}

	if (info->type == B_TRANSLATOR_BITMAP && outType == JXL_IMAGE_FORMAT) {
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
			|| (uint32)height > kMaxSide || (uint64)width * height > kMaxPixels
			|| header.rowBytes < (uint64)width * 4
			|| (uint64)header.rowBytes * height > header.dataSize) {
			return B_ERROR;
		}

		BBitmap bitmap(BRect(0, 0, width - 1, height - 1), header.colors);
		if (!bitmap.IsValid())
			return B_ERROR;
		// the stream's rows may be padded differently from the bitmap's
		uint8* bits = (uint8*)bitmap.Bits();
		for (int32 y = 0; y < height; y++) {
			if (source->Read(bits + y * bitmap.BytesPerRow(), width * 4)
					!= (ssize_t)width * 4) {
				return B_ERROR;
			}
			if (header.rowBytes > (uint32)width * 4
				&& source->Seek(header.rowBytes - width * 4, SEEK_CUR) < 0) {
				return B_ERROR;
			}
		}
		return encode_jxl(&bitmap, hasAlpha, target);
	}

	return B_NO_TRANSLATOR;
}


BView*
JXLTranslator::NewConfigView(TranslatorSettings* /*settings*/)
{
	return new ConfigView();
}


BTranslator*
make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/, ...)
{
	if (n != 0)
		return NULL;
	return new JXLTranslator();
}
