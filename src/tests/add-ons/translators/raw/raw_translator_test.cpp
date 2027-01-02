/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Tests the RAW translator through the system roster, so next to the TIFF
// translator, which knows DNG, NEF and ARW files as TIFF.
//
// raw_translator_test [RAW files]

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
#include <ByteOrder.h>
#include <File.h>
#include <Message.h>
#include <TranslationKit.h>

#include <stdio.h>
#include <string.h>


static const uint32 kWidth = 101;
	// rows of 24 bit pixels would need padding
static const uint32 kHeight = 66;
static const uint16 kWhite = 4095;

static int sFailures = 0;


static void
check(bool condition, const char* file, const char* what)
{
	printf("%s %s: %s\n", condition ? "OK" : "FAIL", file, what);
	if (!condition)
		sFailures++;
}


//	#pragma mark - DNG files


static void
write_entry(BPositionIO& file, uint16 tag, uint16 type, uint32 count,
	uint32 value)
{
	file.Write(&tag, 2);
	file.Write(&type, 2);
	file.Write(&count, 4);
	file.Write(&value, 4);
}


/*!	Writes an uncompressed DNG file of a monochrome camera, dark on the left
	and bright on the right, or one with an RGGB pattern, blue on the left and
	red on the right.
*/
static void
make_dng(BPositionIO& file, bool monochrome)
{
	const uint32 kEntries = monochrome ? 13 : 17;
	const uint32 kMakeOffset = 8 + 2 + kEntries * 12 + 4;
	const uint32 kMatrixOffset = kMakeOffset + 16;
	const uint32 kNeutralOffset = kMatrixOffset + 9 * 8;
	const uint32 kDataOffset = kNeutralOffset + 3 * 8;
	enum { BYTE = 1, ASCII = 2, SHORT = 3, LONG = 4, RATIONAL = 5,
		SRATIONAL = 10 };

	// all numbers are written in host order
	const uint16 kMagic = 42;
	const uint32 kDirectory = 8;
	file.Write(B_HOST_IS_LENDIAN ? "II" : "MM", 2);
	file.Write(&kMagic, 2);
	file.Write(&kDirectory, 4);

	const uint8 kVersionBytes[4] = {1, 4, 0, 0};
	const uint8 kPatternBytes[4] = {0, 1, 1, 2};
	const uint16 kPatternSize[2] = {2, 2};
	uint32 version, pattern, patternSize;
	memcpy(&version, kVersionBytes, 4);
	memcpy(&pattern, kPatternBytes, 4);
	memcpy(&patternSize, kPatternSize, 4);
	// a single 16 bit value is at the start of the field
	const uint32 kShift = B_HOST_IS_LENDIAN ? 0 : 16;

	uint16 count = kEntries;
	file.Write(&count, 2);
	write_entry(file, 254, LONG, 1, 0);
	write_entry(file, 256, LONG, 1, kWidth);
	write_entry(file, 257, LONG, 1, kHeight);
	write_entry(file, 258, SHORT, 1, 16 << kShift);
	write_entry(file, 259, SHORT, 1, 1 << kShift);
	write_entry(file, 262, SHORT, 1, (monochrome ? 34892 : 32803) << kShift);
	write_entry(file, 271, ASCII, 8, kMakeOffset);
	write_entry(file, 272, ASCII, 8, kMakeOffset + 8);
	write_entry(file, 273, LONG, 1, kDataOffset);
	write_entry(file, 277, SHORT, 1, 1 << kShift);
	write_entry(file, 279, LONG, 1, kWidth * kHeight * 2);
	if (!monochrome) {
		write_entry(file, 33421, SHORT, 2, patternSize);
		write_entry(file, 33422, BYTE, 4, pattern);
	}
	write_entry(file, 50706, BYTE, 4, version);
	write_entry(file, 50717, SHORT, 1, kWhite << kShift);
	if (!monochrome) {
		write_entry(file, 50721, SRATIONAL, 9, kMatrixOffset);
		write_entry(file, 50728, RATIONAL, 3, kNeutralOffset);
	}
	uint32 next = 0;
	file.Write(&next, 4);

	file.Write("Renku\0\0\0" "Test\0\0\0\0", 16);
	// XYZ to linear sRGB, so that the camera's colors are those of sRGB
	const int32 kMatrix[9] = {32406, -15372, -4986, -9689, 18758, 415, 557,
		-2040, 10570};
	const int32 kDenominator = 10000;
	for (int i = 0; i < 9; i++) {
		file.Write(&kMatrix[i], 4);
		file.Write(&kDenominator, 4);
	}
	const uint32 kOne = 1;
	for (int i = 0; i < 6; i++)
		file.Write(&kOne, 4);

	for (uint32 y = 0; y < kHeight; y++) {
		for (uint32 x = 0; x < kWidth; x++) {
			bool bright = x >= kWidth / 2;
			if (!monochrome && x % 2 != 0 && y % 2 != 0)
				bright = !bright;
			uint16 value = bright ? 3000 : 100;
			if (!monochrome && x % 2 != y % 2)
				value = 750;
			file.Write(&value, 2);
		}
	}
}


//	#pragma mark - tests


static void
test_header(BPositionIO& file, const translator_info& info, bool halfSize,
	const BBitmap* bitmap, const char* name, const char* what)
{
	BMessage settings;
	settings.AddBool(B_TRANSLATOR_EXT_HEADER_ONLY, true);
	settings.AddBool("raw:half_size", halfSize);
	BMallocIO output;
	status_t status = BTranslatorRoster::Default()->Translate(&file, &info,
		&settings, &output, B_TRANSLATOR_BITMAP);
	bool matches = status == B_OK
		&& output.BufferLength() == sizeof(TranslatorBitmap);
	if (matches) {
		TranslatorBitmap header;
		memcpy(&header, output.Buffer(), sizeof(header));
		swap_data(B_UINT32_TYPE, &header, sizeof(header),
			B_SWAP_BENDIAN_TO_HOST);
		matches = header.bounds == bitmap->Bounds()
			&& header.rowBytes == (uint32)bitmap->BytesPerRow()
			&& header.dataSize == (uint32)bitmap->BitsLength();
	}
	check(matches, name, what);
}


static BBitmap*
test_file(BPositionIO& file, const char* name)
{
	BTranslatorRoster* roster = BTranslatorRoster::Default();
	translator_info info;
	status_t status = roster->Identify(&file, NULL, &info, 0, NULL,
		B_TRANSLATOR_BITMAP);
	check(status == B_OK && strcmp(info.MIME, "image/x-vnd.photo-raw") == 0,
		name, "identified as RAW image");
	if (status != B_OK)
		return NULL;

	BBitmapStream stream;
	BBitmap* bitmap = NULL;
	status = roster->Translate(&file, &info, NULL, &stream,
		B_TRANSLATOR_BITMAP);
	if (status == B_OK)
		status = stream.DetachBitmap(&bitmap);
	check(status == B_OK && bitmap != NULL && bitmap->IsValid(), name,
		"decoded into a BBitmap");
	if (status != B_OK || bitmap == NULL)
		return NULL;

	test_header(file, info, false, bitmap, name,
		"the header alone is that of the image");

	BMessage halfSize;
	halfSize.AddBool("raw:half_size", true);
	BBitmapStream halfStream;
	BBitmap* halfBitmap = NULL;
	status = roster->Translate(&file, &info, &halfSize, &halfStream,
		B_TRANSLATOR_BITMAP);
	if (status == B_OK)
		status = halfStream.DetachBitmap(&halfBitmap);
	if (status == B_OK && halfBitmap != NULL) {
		test_header(file, info, true, halfBitmap, name,
			"the header alone is that of the image in half size");
		delete halfBitmap;
	} else
		check(false, name, "decoded in half size");

	return bitmap;
}


static void
test_dng(bool monochrome)
{
	const char* name = monochrome ? "monochrome DNG" : "color DNG";
	BMallocIO file;
	make_dng(file, monochrome);

	BBitmap* bitmap = test_file(file, name);
	if (bitmap != NULL) {
		check(bitmap->Bounds() == BRect(0, 0, kWidth - 1, kHeight - 1), name,
			"size");
		const uint8* row = (const uint8*)bitmap->Bits()
			+ kHeight / 2 * bitmap->BytesPerRow();
		const uint8* left = row + kWidth / 4 * 4;
		const uint8* right = row + kWidth * 3 / 4 * 4;
		if (monochrome) {
			check(right[2] > left[2] + 100, name, "dark left, bright right");
			check(right[0] == right[1] && right[1] == right[2], name, "gray");
		} else {
			check(left[0] > left[1] + 20 && left[1] > left[2] + 20, name,
				"blue left");
			check(right[2] > right[1] + 20 && right[1] > right[0] + 20, name,
				"red right");
		}
		delete bitmap;
	}

	// without its pixels
	BMallocIO cut;
	cut.Write(file.Buffer(), file.BufferLength() - kWidth * kHeight * 2);
	BBitmapStream stream;
	translator_info info;
	BTranslatorRoster* roster = BTranslatorRoster::Default();
	check(roster->Identify(&cut, NULL, &info, 0, NULL, B_TRANSLATOR_BITMAP)
				!= B_OK
			|| roster->Translate(&cut, &info, NULL, &stream,
				B_TRANSLATOR_BITMAP) != B_OK,
		name, "refused without its pixels");
}


int
main(int argc, char** argv)
{
	BApplication application("application/x-vnd.RenkuOS-raw-translator-test");

	test_dng(false);
	test_dng(true);

	for (int i = 1; i < argc; i++) {
		const char* name = strrchr(argv[i], '/');
		name = name != NULL ? name + 1 : argv[i];
		BFile file(argv[i], B_READ_ONLY);
		if (file.InitCheck() != B_OK)
			check(false, name, "opened");
		else
			delete test_file(file, name);
	}

	return sFailures == 0 ? 0 : 1;
}
