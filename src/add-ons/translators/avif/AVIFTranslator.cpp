/*
 * Copyright 2021, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Emmanuel Gil Peyrot
 */


#include "AVIFTranslator.h"

#include <BufferIO.h>
#include <Catalog.h>
#include <FindDirectory.h>
#include <Messenger.h>
#include <Path.h>
#include <TranslatorRoster.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AutoDeleter.h>

#include "avif/avif.h"

#include "ConfigView.h"
#include "TranslatorSettings.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "AVIFTranslator"


// The input formats that this translator knows how to read
static const translation_format sInputFormats[] = {
	{
		AVIF_IMAGE_FORMAT,
		B_TRANSLATOR_BITMAP,
		AVIF_IN_QUALITY,
		AVIF_IN_CAPABILITY,
		"image/avif",
		"AV1 Image File Format"
	},
	{
		B_TRANSLATOR_BITMAP,
		B_TRANSLATOR_BITMAP,
		BITS_IN_QUALITY,
		BITS_IN_CAPABILITY,
		"image/x-be-bitmap",
		"Be Bitmap Format (AVIFTranslator)"
	},
};


// The output formats that this translator knows how to write
static const translation_format sOutputFormats[] = {
	{
		AVIF_IMAGE_FORMAT,
		B_TRANSLATOR_BITMAP,
		AVIF_OUT_QUALITY,
		AVIF_OUT_CAPABILITY,
		"image/avif",
		"AV1 Image File Format"
	},
	{
		B_TRANSLATOR_BITMAP,
		B_TRANSLATOR_BITMAP,
		BITS_OUT_QUALITY,
		BITS_OUT_CAPABILITY,
		"image/x-be-bitmap",
		"Be Bitmap Format (AVIFTranslator)"
	},
};

// Default settings for the Translator
static const TranSetting sDefaultSettings[] = {
	{ B_TRANSLATOR_EXT_HEADER_ONLY, TRAN_SETTING_BOOL, false },
	{ B_TRANSLATOR_EXT_DATA_ONLY, TRAN_SETTING_BOOL, false },
	{ AVIF_SETTING_PIXEL_FORMAT, TRAN_SETTING_INT32,
		AVIF_PIXEL_FORMAT_YUV444 },
	{ AVIF_SETTING_QUALITY, TRAN_SETTING_INT32, 80 },
	{ AVIF_SETTING_SPEED, TRAN_SETTING_INT32, 8 },
};

static const char* const kSettingsFile = "AVIFTranslator_Settings";

const uint32 kNumInputFormats = sizeof(sInputFormats) /
	sizeof(translation_format);
const uint32 kNumOutputFormats = sizeof(sOutputFormats) /
	sizeof(translation_format);
const uint32 kNumDefaultSettings = sizeof(sDefaultSettings) /
	sizeof(TranSetting);


//	#pragma mark -


AVIFTranslator::AVIFTranslator()
	:
	BaseTranslator(B_TRANSLATE("AVIF images"),
		B_TRANSLATE("AVIF image translator"),
		AVIF_TRANSLATOR_VERSION,
		sInputFormats, kNumInputFormats,
		sOutputFormats, kNumOutputFormats,
		kSettingsFile, sDefaultSettings,
		kNumDefaultSettings, B_TRANSLATOR_BITMAP, AVIF_IMAGE_FORMAT)
{
	// The check box "Lossless" of earlier versions is the best quality now.
	BPath path;
	BFile file;
	BMessage stored;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK
		&& path.Append(kSettingsFile) == B_OK
		&& file.SetTo(path.Path(), B_READ_ONLY) == B_OK
		&& stored.Unflatten(&file) == B_OK
		&& !stored.HasInt32(AVIF_SETTING_QUALITY)
		&& stored.GetBool("lossless", false)) {
		int32 quality = AVIF_QUALITY_BEST;
		fSettings->SetGetInt32(AVIF_SETTING_QUALITY, &quality);
	}
}


AVIFTranslator::~AVIFTranslator()
{
}


status_t
AVIFTranslator::DerivedIdentify(BPositionIO* stream,
	const translation_format* format, BMessage* settings,
	translator_info* info, uint32 outType)
{
	(void)format;
	(void)settings;
	if (!outType)
		outType = B_TRANSLATOR_BITMAP;
	if (outType != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	// Read header and first chunck bytes...
	uint32 buf[64];
	ssize_t size = sizeof(buf);
	if (stream->Read(buf, size) != size)
		return B_IO_ERROR;

	// Check it's a valid AVIF format
	avifROData data;
	data.data = reinterpret_cast<const uint8_t*>(buf);
	data.size = static_cast<size_t>(size);
	if (!avifPeekCompatibleFileType(&data))
		return B_ILLEGAL_DATA;

	info->type = AVIF_IMAGE_FORMAT;
	info->group = B_TRANSLATOR_BITMAP;
	info->quality = AVIF_IN_QUALITY;
	info->capability = AVIF_IN_CAPABILITY;
	snprintf(info->name, sizeof(info->name), B_TRANSLATE("AVIF image"));
	strcpy(info->MIME, "image/avif");

	return B_OK;
}


status_t
AVIFTranslator::DerivedTranslate(BPositionIO* stream,
	const translator_info* info, BMessage* ioExtension, uint32 outType,
	BPositionIO* target, int32 baseType)
{
	(void)info;
	if (baseType == 1)
		// if stream is in bits format
		return _TranslateFromBits(stream, ioExtension, outType, target);
	else if (baseType == 0)
		// if stream is NOT in bits format
		return _TranslateFromAVIF(stream, ioExtension, outType, target);
	else
		// if BaseTranslator dit not properly identify the data as
		// bits or not bits
		return B_NO_TRANSLATOR;
}


BView*
AVIFTranslator::NewConfigView(TranslatorSettings* settings)
{
	return new ConfigView(settings);
}


status_t
AVIFTranslator::_TranslateFromBits(BPositionIO* stream, BMessage* ioExtension,
	uint32 outType, BPositionIO* target)
{
	(void)ioExtension;
	if (!outType)
		outType = AVIF_IMAGE_FORMAT;
	if (outType != AVIF_IMAGE_FORMAT)
		return B_NO_TRANSLATOR;

	TranslatorBitmap bitsHeader;
	status_t status;

	status = identify_bits_header(stream, NULL, &bitsHeader);
	if (status != B_OK)
		return status;

	avifPixelFormat format = static_cast<avifPixelFormat>(
		fSettings->SetGetInt32(AVIF_SETTING_PIXEL_FORMAT));
	int32 bytesPerPixel;
	avifRGBFormat rgbFormat;
	bool isRGB = true;
	bool ignoreAlpha = false;
	switch (bitsHeader.colors) {
		case B_RGB32:
			rgbFormat = AVIF_RGB_FORMAT_BGRA;
			ignoreAlpha = true;
			bytesPerPixel = 4;
			break;

		case B_RGB32_BIG:
			rgbFormat = AVIF_RGB_FORMAT_ARGB;
			ignoreAlpha = true;
			bytesPerPixel = 4;
			break;

		case B_RGBA32:
			rgbFormat = AVIF_RGB_FORMAT_BGRA;
			bytesPerPixel = 4;
			break;

		case B_RGBA32_BIG:
			rgbFormat = AVIF_RGB_FORMAT_ARGB;
			bytesPerPixel = 4;
			break;

		case B_RGB24:
			rgbFormat = AVIF_RGB_FORMAT_BGR;
			bytesPerPixel = 3;
			break;

		case B_RGB24_BIG:
			rgbFormat = AVIF_RGB_FORMAT_RGB;
			bytesPerPixel = 3;
			break;

		case B_GRAY8:
			bytesPerPixel = 1;
			isRGB = false;
			break;

		default:
			printf("ERROR: Colorspace not supported: %d\n",
				bitsHeader.colors);
			return B_NO_TRANSLATOR;
	}

	int width = bitsHeader.bounds.IntegerWidth() + 1;
	int height = bitsHeader.bounds.IntegerHeight() + 1;
	int depth = 8;

	if (width < 1 || height < 1
		|| bitsHeader.rowBytes / bytesPerPixel < (uint32)width) {
		return B_BAD_DATA;
	}

	// There are no colors to store.
	if (!isRGB)
		format = AVIF_PIXEL_FORMAT_YUV400;

	avifImage* image = avifImageCreate(width, height, depth, format);
	if (image == NULL)
		return B_NO_MEMORY;
	CObjectDeleter<avifImage, void, avifImageDestroy> imageDeleter(image);
	image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT709;
	image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
	// Red, green, and blue as they are make larger files and take longer, so
	// only for the best quality. They need the full resolution.
	int32 quality = fSettings->SetGetInt32(AVIF_SETTING_QUALITY);
	image->matrixCoefficients
		= quality >= AVIF_QUALITY_BEST && format == AVIF_PIXEL_FORMAT_YUV444
			? AVIF_MATRIX_COEFFICIENTS_IDENTITY
			: AVIF_MATRIX_COEFFICIENTS_BT601;
	image->yuvRange = AVIF_RANGE_FULL;

	size_t bitsSize = (size_t)height * bitsHeader.rowBytes;
	uint8_t* pixels = static_cast<uint8_t*>(malloc(bitsSize));
	if (pixels == NULL)
		return B_NO_MEMORY;
	MemoryDeleter pixelsDeleter(pixels);
	status = stream->ReadExactly(pixels, bitsSize);
	if (status != B_OK)
		return status;

	if (isRGB) {
		avifRGBImage rgb;
		avifRGBImageSetDefaults(&rgb, image);
		rgb.depth = depth;
		rgb.format = rgbFormat;
		rgb.ignoreAlpha = ignoreAlpha;
		rgb.pixels = pixels;
		rgb.rowBytes = bitsHeader.rowBytes;
		if (avifImageRGBToYUV(image, &rgb) != AVIF_RESULT_OK)
			return B_ERROR;
	} else {
		// libavif only frees planes that it allocated itself
		if (avifImageAllocatePlanes(image, AVIF_PLANES_YUV) != AVIF_RESULT_OK)
			return B_NO_MEMORY;
		for (int y = 0; y < height; y++) {
			memcpy(image->yuvPlanes[AVIF_CHAN_Y]
					+ (size_t)y * image->yuvRowBytes[AVIF_CHAN_Y],
				pixels + (size_t)y * bitsHeader.rowBytes, width);
		}
	}
	pixelsDeleter.SetTo(NULL);

	avifEncoder* encoder = avifEncoderCreate();
	if (encoder == NULL)
		return B_NO_MEMORY;
	CObjectDeleter<avifEncoder, void, avifEncoderDestroy>
		encoderDeleter(encoder);

	system_info info;
	if (get_system_info(&info) == B_OK)
		encoder->maxThreads = min_c((int32)info.cpu_count, 8);
	encoder->autoTiling = AVIF_TRUE;
	encoder->quality = quality;
	encoder->speed = fSettings->SetGetInt32(AVIF_SETTING_SPEED);

	avifRWData output = AVIF_DATA_EMPTY;
	avifResult encodeResult = avifEncoderWrite(encoder, image, &output);

	if (encodeResult != AVIF_RESULT_OK) {
		printf("ERROR: Failed to encode: %s\n",
			avifResultToString(encodeResult));
		avifRWDataFree(&output);
		return B_ERROR;
	}

	// output contains a valid .avif file's contents
	status = target->WriteExactly(output.data, output.size);
	avifRWDataFree(&output);
	return status;
}


status_t
AVIFTranslator::_TranslateFromAVIF(BPositionIO* stream, BMessage* ioExtension,
	uint32 outType, BPositionIO* target)
{
	if (!outType)
		outType = B_TRANSLATOR_BITMAP;
	if (outType != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	off_t streamLength = 0;
	stream->GetSize(&streamLength);

	off_t streamSize = stream->Seek(0, SEEK_END);
	stream->Seek(0, SEEK_SET);

	void* streamData = malloc(streamSize);
	if (streamData == NULL)
		return B_NO_MEMORY;
	MemoryDeleter streamDataDeleter(streamData);

	if (stream->Read(streamData, streamSize) != streamSize)
		return B_IO_ERROR;

	avifDecoder* decoder = avifDecoderCreate();
	if (decoder == NULL)
		return B_NO_MEMORY;
	CObjectDeleter<avifDecoder, void, avifDecoderDestroy>
		decoderDeleter(decoder);

	system_info info;
	if (get_system_info(&info) == B_OK)
		decoder->maxThreads = min_c((int32)info.cpu_count, 8);

	avifResult setIOMemoryResult = avifDecoderSetIOMemory(decoder,
		reinterpret_cast<const uint8_t *>(streamData), streamSize);
	if (setIOMemoryResult != AVIF_RESULT_OK)
		return B_NO_MEMORY;

	avifResult decodeResult = avifDecoderParse(decoder);
	if (decodeResult != AVIF_RESULT_OK)
		return B_ILLEGAL_DATA;

	// We don’t support animations yet.
	if (decoder->imageCount != 1)
		return B_ILLEGAL_DATA;

	avifResult nextImageResult = avifDecoderNextImage(decoder);
	if (nextImageResult != AVIF_RESULT_OK)
		return B_ILLEGAL_DATA;

	avifImage* image = decoder->image;
	int width = image->width;
	int height = image->height;

	// libavif converts every kind of image, gray ones and those with more than
	// 8 bits too. Not to B_RGB24: it puts no padding at the end of a row, and
	// a BBitmap needs rows of a multiple of four bytes.
	avifRGBImage rgb = {};
	CObjectDeleter<avifRGBImage, void, avifRGBImageFreePixels>
		rgbDeleter(&rgb);
	avifRGBImageSetDefaults(&rgb, image);
	rgb.depth = 8;
	rgb.format = AVIF_RGB_FORMAT_BGRA;
	rgb.maxThreads = decoder->maxThreads;
	if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK)
		return B_NO_MEMORY;
	if (avifImageYUVToRGB(image, &rgb) != AVIF_RESULT_OK)
		return B_ILLEGAL_DATA;

	uint32 dataSize = rgb.rowBytes * height;

	TranslatorBitmap bitmapHeader;
	bitmapHeader.magic = B_TRANSLATOR_BITMAP;
	bitmapHeader.bounds.Set(0, 0, width - 1, height - 1);
	bitmapHeader.rowBytes = rgb.rowBytes;
	bitmapHeader.colors = image->alphaPlane != NULL ? B_RGBA32 : B_RGB32;
	bitmapHeader.dataSize = dataSize;

	// write out Be's Bitmap header
	swap_data(B_UINT32_TYPE, &bitmapHeader, sizeof(TranslatorBitmap),
		B_SWAP_HOST_TO_BENDIAN);
	ssize_t bytesWritten = target->Write(&bitmapHeader,
		sizeof(TranslatorBitmap));
	if (bytesWritten < B_OK)
		return bytesWritten;

	if ((size_t)bytesWritten != sizeof(TranslatorBitmap))
		return B_IO_ERROR;

	bool headerOnly = false;
	if (ioExtension != NULL)
		ioExtension->FindBool(B_TRANSLATOR_EXT_HEADER_ONLY,
			&headerOnly);

	if (headerOnly)
		return B_OK;

	bytesWritten = target->Write(rgb.pixels, dataSize);
	if (bytesWritten < B_OK)
		return bytesWritten;
	return B_OK;
}


//	#pragma mark -


BTranslator*
make_nth_translator(int32 n, image_id you, uint32 flags, ...)
{
	(void)you;
	(void)flags;
	if (n != 0)
		return NULL;

	return new AVIFTranslator();
}
