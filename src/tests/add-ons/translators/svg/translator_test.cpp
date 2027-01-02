/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <Application.h>
#include <ByteOrder.h>
#include <DataIO.h>
#include <Font.h>
#include <image.h>
#include <String.h>
#include <TranslationDefs.h>
#include <Translator.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>
#include <View.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

static const uint32 kSVGFormat = 'SVG ';

static int sFailures = 0;


static void
Check(bool condition, const char* what)
{
	if (condition)
		return;
	sFailures++;
	fprintf(stderr, "FAIL: %s\n", what);
}


static void
Fill(BMallocIO& io, const char* data)
{
	io.Write(data, strlen(data));
	io.Seek(0, SEEK_SET);
}


static void
CheckPixel(const uint8* pixels, uint32 x, uint32 y, uint32 width, uint8 blue,
	uint8 green, uint8 red, uint8 alpha, const char* what)
{
	const uint8* pixel = pixels + (y * width + x) * 4;
	if (pixel[0] == blue && pixel[1] == green && pixel[2] == red
		&& pixel[3] == alpha) {
		return;
	}
	sFailures++;
	fprintf(stderr,
		"FAIL: %s: expected %02x%02x%02x%02x, got %02x%02x%02x%02x\n",
		what, blue, green, red, alpha, pixel[0], pixel[1], pixel[2],
		pixel[3]);
}


static status_t
AddTranslatorFile(BTranslatorRoster& roster, const char* path)
{
	image_id image = load_add_on(path);
	if (image < 0)
		return image;
	BTranslator* (*make)(int32, image_id, uint32, ...);
	status_t status = get_image_symbol(image, "make_nth_translator",
		B_SYMBOL_TYPE_TEXT, reinterpret_cast<void**>(&make));
	if (status != B_OK) {
		unload_add_on(image);
		return status;
	}
	BTranslator* translator = make(0, image, 0);
	if (translator == NULL) {
		unload_add_on(image);
		return B_ERROR;
	}
	status = roster.AddTranslator(translator);
	if (status != B_OK) {
		translator->Release();
		unload_add_on(image);
	}
	return status;
}


// Draws a text on 200 x 40 pixels, and returns the sum of all alpha values. The
// last covered column goes to _right.
static uint32
DrawText(BTranslatorRoster& roster, const char* attributes, const char* text,
	int32* _right)
{
	*_right = -1;
	BMallocIO input;
	Fill(input, (std::string("<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"width=\"200\" height=\"40\"><text x=\"10\" y=\"30\" "
		"font-size=\"20\" ") + attributes + ">" + text + "</text></svg>")
		.c_str());
	BMallocIO output;
	BMessage extension;
	extension.AddBool(B_TRANSLATOR_EXT_DATA_ONLY, true);
	if (roster.Translate(&input, NULL, &extension, &output,
			B_TRANSLATOR_BITMAP) != B_OK || output.BufferLength() != 32000) {
		return 0;
	}
	uint32 sum = 0;
	for (int32 i = 3; i < 32000; i += 4) {
		const uint8 alpha = ((const uint8*)output.Buffer())[i];
		sum += alpha;
		if (alpha > 0 && (i / 4) % 200 > *_right)
			*_right = (i / 4) % 200;
	}
	return sum;
}


// Text uses the installed fonts.
static void
TestText(BTranslatorRoster& roster)
{
	int32 right;
	const uint32 plain = DrawText(roster, "", "iiii Text", &right);
	BFont font(be_plain_font);
	font.SetSize(20);
	const float width = font.StringWidth("iiii Text");
	Check(plain > 10000 && plain < 200000, "text is drawn");
	Check(right > 5 + width && right < 13 + width,
		"text is as wide as the app_server draws it");

	Check(DrawText(roster, "font-weight=\"bold\"", "iiii Text", &right)
		> plain * 11 / 10, "bold text is bolder");

	int32 wide;
	DrawText(roster, "font-family=\"monospace\"", "iiii", &wide);
	DrawText(roster, "font-family=\"No such font\"", "iiii", &right);
	Check(right > 10 && wide > right, "monospace has a font of its own");

	// The default font has no Japanese.
	Check(DrawText(roster, "", "\xe6\x97\xa5\xe6\x9c\xac", &right) > 10000,
		"other fonts are used for missing characters");
}


static void
TestRoster(BTranslatorRoster& roster, const char* path)
{
	status_t status = AddTranslatorFile(roster, path);
	Check(status == B_OK, "the add-on loads");
	if (status != B_OK)
		return;

	translator_id* ids = NULL;
	int32 count = 0;
	status = roster.GetAllTranslators(&ids, &count);
	Check(status == B_OK, "GetAllTranslators succeeds");
	Check(count == 1 && ids != NULL, "one translator in the add-on");
	if (status != B_OK || count != 1 || ids == NULL) {
		delete[] ids;
		return;
	}
	translator_id id = ids[0];
	delete[] ids;

	const char* name = NULL;
	const char* info = NULL;
	int32 version = 0;
	status = roster.GetTranslatorInfo(id, &name, &info, &version);
	Check(status == B_OK, "GetTranslatorInfo succeeds");
	Check(name != NULL && strcmp(name, "SVG images") == 0,
		"translator name");
	Check(info != NULL && strstr(info, "SVG image translator") != NULL,
		"translator info");
	Check(version == B_TRANSLATION_MAKE_VERSION(0, 1, 0),
		"translator version");

	const translation_format* formats = NULL;
	int32 formatCount = 0;
	status = roster.GetInputFormats(id, &formats, &formatCount);
	Check(status == B_OK && formatCount == 1 && formats != NULL,
		"one input format");
	if (status == B_OK && formatCount == 1 && formats != NULL) {
		Check(formats[0].type == kSVGFormat, "input type SVG");
		Check(formats[0].group == B_TRANSLATOR_BITMAP,
			"input group is bitmap");
		Check(strcmp(formats[0].MIME, "image/svg+xml") == 0,
			"input MIME image/svg+xml");
	}

	formats = NULL;
	formatCount = 0;
	status = roster.GetOutputFormats(id, &formats, &formatCount);
	Check(status == B_OK && formatCount == 1 && formats != NULL,
		"one output format");
	if (status == B_OK && formatCount == 1 && formats != NULL) {
		Check(formats[0].type == B_TRANSLATOR_BITMAP,
			"output type is bitmap");
		Check(strcmp(formats[0].MIME, "image/x-be-bitmap") == 0,
			"output MIME image/x-be-bitmap");
	}

	BView* view = NULL;
	BRect extent(0, 0, 0, 0);
	status = roster.MakeConfigurationView(id, NULL, &view, &extent);
	Check(status == B_OK && view != NULL, "MakeConfigurationView succeeds");
	if (view != NULL) {
		Check(extent.Width() > 0 && extent.Height() > 0,
			"configuration view has a size");
		delete view;
	}

	const char* svg =
		"<?xml version=\"1.0\"?>\n"
		"<!-- a comment -->\n"
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"3\" "
		"viewBox=\"0 0 4 3\">"
		"<rect x=\"0\" y=\"0\" width=\"2\" height=\"3\" fill=\"#ff0000\"/>"
		"<rect x=\"2\" y=\"0\" width=\"2\" height=\"3\" fill=\"#00ff00\" "
		"fill-opacity=\"0.5\"/>"
		"</svg>";

	BMallocIO input;
	Fill(input, svg);
	translator_info svgInfo;
	status = roster.Identify(&input, NULL, &svgInfo, 0, NULL, 0);
	Check(status == B_OK, "Identify detects SVG");
	Check(svgInfo.type == kSVGFormat
		&& strcmp(svgInfo.MIME, "image/svg+xml") == 0,
		"Identify reports SVG");
	Check(svgInfo.translator == id, "Identify reports translator id");

	BMallocIO garbageInput;
	Fill(garbageInput, "hello world");
	translator_info garbageInfo;
	status = roster.Identify(&garbageInput, NULL, &garbageInfo, 0, NULL, 0);
	Check(status != B_OK, "Identify rejects garbage");

	BMallocIO xmlInput;
	Fill(xmlInput, "<?xml version=\"1.0\"?><html/>");
	translator_info xmlInfo;
	status = roster.Identify(&xmlInput, NULL, &xmlInfo, 0, NULL, 0);
	Check(status != B_OK, "Identify rejects non-SVG XML");

	BMallocIO prefixInput;
	Fill(prefixInput, "<svgx xmlns=\"http://www.w3.org/2000/svg\"/>");
	translator_info prefixInfo;
	status = roster.Identify(&prefixInput, NULL, &prefixInfo, 0, NULL, 0);
	Check(status != B_OK, "Identify rejects a non-svg root");

	BMallocIO commentInput;
	Fill(commentInput, ("<!--" + std::string(10000, ' ')
		+ "--><svg xmlns=\"http://www.w3.org/2000/svg\"/>").c_str());
	translator_info commentInfo;
	status = roster.Identify(&commentInput, NULL, &commentInfo, 0, NULL, 0);
	Check(status == B_OK && commentInfo.type == kSVGFormat,
		"Identify finds the root after a long comment");

	status = roster.Identify(&input, NULL, &svgInfo, 0, NULL, 'PNG ');
	Check(status != B_OK, "Identify rejects an unsupported output type");

	// Full bitmap output.
	input.Seek(0, SEEK_SET);
	BMallocIO output;
	status = roster.Translate(&input, &svgInfo, NULL, &output,
		B_TRANSLATOR_BITMAP);
	Check(status == B_OK, "Translate to bitmap succeeds");
	const size_t expectedDataSize = 4 * 3 * 4;
	Check(output.BufferLength() == sizeof(TranslatorBitmap) + expectedDataSize,
		"bitmap output size");
	if (output.BufferLength() >= sizeof(TranslatorBitmap)) {
		TranslatorBitmap header;
		memcpy(&header, output.Buffer(), sizeof(header));
		swap_data(B_UINT32_TYPE, &header, sizeof(header),
			B_SWAP_BENDIAN_TO_HOST);
		Check(header.magic == B_TRANSLATOR_BITMAP, "bitmap magic");
		Check(header.bounds.left == 0 && header.bounds.top == 0
			&& header.bounds.right == 3 && header.bounds.bottom == 2,
			"bitmap bounds");
		Check(header.rowBytes == 16, "bitmap row bytes");
		Check(header.colors == B_RGBA32, "bitmap colors are B_RGBA32");
		Check(header.dataSize == expectedDataSize, "bitmap data size");
		if (output.BufferLength()
				>= sizeof(TranslatorBitmap) + expectedDataSize) {
			const uint8* pixels = static_cast<const uint8*>(output.Buffer())
				+ sizeof(TranslatorBitmap);
			CheckPixel(pixels, 0, 0, 4, 0x00, 0x00, 0xff, 0xff,
				"bitmap red pixel");
			CheckPixel(pixels, 2, 0, 4, 0x00, 0xff, 0x00, 0x80,
				"bitmap straight-alpha green pixel");
		}
	}

	TestText(roster);

	// Header-only output.
	input.Seek(0, SEEK_SET);
	BMessage headerExtension;
	headerExtension.AddBool(B_TRANSLATOR_EXT_HEADER_ONLY, true);
	BMallocIO headerOutput;
	status = roster.Translate(&input, &svgInfo, &headerExtension,
		&headerOutput, B_TRANSLATOR_BITMAP);
	Check(status == B_OK, "Translate header-only succeeds");
	Check(headerOutput.BufferLength() == sizeof(TranslatorBitmap),
		"header-only output has only the header");
	if (headerOutput.BufferLength() >= sizeof(TranslatorBitmap)) {
		TranslatorBitmap header;
		memcpy(&header, headerOutput.Buffer(), sizeof(header));
		swap_data(B_UINT32_TYPE, &header, sizeof(header),
			B_SWAP_BENDIAN_TO_HOST);
		Check(header.magic == B_TRANSLATOR_BITMAP, "header-only magic");
		Check(header.bounds.right == 3 && header.bounds.bottom == 2,
			"header-only bounds");
		Check(header.rowBytes == 16 && header.colors == B_RGBA32
			&& header.dataSize == expectedDataSize,
			"header-only format fields");
	}

	// Data-only output.
	input.Seek(0, SEEK_SET);
	BMessage dataExtension;
	dataExtension.AddBool(B_TRANSLATOR_EXT_DATA_ONLY, true);
	BMallocIO dataOutput;
	status = roster.Translate(&input, &svgInfo, &dataExtension, &dataOutput,
		B_TRANSLATOR_BITMAP);
	Check(status == B_OK, "Translate data-only succeeds");
	Check(dataOutput.BufferLength() == expectedDataSize,
		"data-only output has only the pixels");
	if (dataOutput.BufferLength() >= expectedDataSize) {
		const uint8* pixels = static_cast<const uint8*>(dataOutput.Buffer());
		CheckPixel(pixels, 0, 0, 4, 0x00, 0x00, 0xff, 0xff,
			"data-only red pixel");
		CheckPixel(pixels, 2, 0, 4, 0x00, 0xff, 0x00, 0x80,
			"data-only green pixel");
	}

	// Invalid and oversized SVG documents fail in Translate.
	const char* invalidDocuments[] = {
		"<svg",
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"65537\" "
			"height=\"1\"/>"
	};
	for (const char* invalid : invalidDocuments) {
		BMallocIO invalidInput;
		Fill(invalidInput, invalid);
		translator_info invalidInfo;
		status = roster.Identify(&invalidInput, NULL, &invalidInfo, 0, NULL,
			0);
		Check(status == B_OK, "Identify accepts an SVG-looking document");
		if (status != B_OK)
			continue;
		invalidInput.Seek(0, SEEK_SET);
		BMallocIO invalidOutput;
		status = roster.Translate(&invalidInput, &invalidInfo, NULL,
			&invalidOutput, B_TRANSLATOR_BITMAP);
		Check(status != B_OK, "Translate rejects an invalid or oversized SVG");
	}
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr,
			"usage: translator_test <path-to-SVGTranslator>\n");
		return 2;
	}

	BApplication application("application/x-vnd.Haiku-SVGTranslator-test");

	BTranslatorRoster roster;
	TestRoster(roster, argv[1]);

	if (sFailures == 0) {
		printf("translator_test: all checks passed\n");
		return 0;
	}

	fprintf(stderr, "translator_test: %d check(s) failed\n", sFailures);
	return 1;
}
