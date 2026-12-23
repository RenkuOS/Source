/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Tests the PDF translator through the system roster.

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
#include <Message.h>
#include <String.h>
#include <TranslationKit.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>


static const uint32 kPDFFormat = 'PDF ';

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


/*!	Appends an object of a PDF file. PDFium finds the objects of a file
	without a cross-reference table by itself.
*/
static void
add_object(BString& pdf, int32 number, const char* dictionary,
	const char* stream = NULL)
{
	pdf << number << " 0 obj\n<<" << dictionary;
	if (stream != NULL) {
		pdf << "/Length " << (int32)strlen(stream) << ">>stream\n" << stream
			<< "\nendstream";
	} else
		pdf << ">>";
	pdf << "\nendobj\n";
}


static status_t
translate(const BString& pdf, BMessage* extension, BPositionIO& output)
{
	BMemoryIO input(pdf.String(), pdf.Length());
	return BTranslatorRoster::Default()->Translate(&input, NULL, extension,
		&output, B_TRANSLATOR_BITMAP);
}


static BBitmap*
read_page(const BString& pdf, int32 page, int32& _pageCount)
{
	BMessage extension;
	extension.AddInt32(B_TRANSLATOR_EXT_DOCUMENT_INDEX, page);
	BBitmapStream stream;
	BBitmap* bitmap = NULL;
	if (translate(pdf, &extension, stream) != B_OK
		|| stream.DetachBitmap(&bitmap) != B_OK) {
		return NULL;
	}
	_pageCount = 0;
	extension.FindInt32(B_TRANSLATOR_EXT_DOCUMENT_COUNT, &_pageCount);
	return bitmap;
}


static void
test_pages()
{
	// a red page and a blue one that is twice as wide
	BString pdf("%PDF-1.7\n");
	add_object(pdf, 1, "/Type/Catalog/Pages 2 0 R");
	add_object(pdf, 2, "/Type/Pages/Count 2/Kids[3 0 R 5 0 R]");
	add_object(pdf, 3,
		"/Type/Page/Parent 2 0 R/MediaBox[0 0 72 72]/Contents 4 0 R");
	add_object(pdf, 4, "", "1 0 0 rg 0 0 72 72 re f");
	add_object(pdf, 5,
		"/Type/Page/Parent 2 0 R/MediaBox[0 0 144 72]/Contents 6 0 R");
	add_object(pdf, 6, "", "0 0 1 rg 0 0 144 72 re f");
	pdf << "trailer\n<</Root 1 0 R/Size 7>>\n%%EOF\n";

	BMemoryIO input(pdf.String(), pdf.Length());
	translator_info info;
	check(BTranslatorRoster::Default()->Identify(&input, NULL, &info) == B_OK
			&& strcmp(info.MIME, "application/pdf") == 0, "PDF identified");

	int32 count = 0;
	BBitmap* first = read_page(pdf, 1, count);
	check(first != NULL && count == 2, "page 1 of 2 read");
	BBitmap* second = read_page(pdf, 2, count);
	check(second != NULL && count == 2, "page 2 of 2 read");
	if (first == NULL || second == NULL)
		return;
	const uint8* red = (const uint8*)first->Bits();
	const uint8* blue = (const uint8*)second->Bits();
	check(red[0] == 0 && red[1] == 0 && red[2] == 255, "page 1 is red");
	check(blue[0] == 255 && blue[1] == 0 && blue[2] == 0, "page 2 is blue");
	check(second->Bounds().IntegerWidth() + 1
			== 2 * (first->Bounds().IntegerWidth() + 1)
		&& second->Bounds().Height() == first->Bounds().Height(),
		"page 2 is twice as wide");
	check(read_page(pdf, 3, count) == NULL, "page 3 refused");

	BMessage headerOnly;
	headerOnly.AddBool(B_TRANSLATOR_EXT_HEADER_ONLY, true);
	BMallocIO header;
	check(translate(pdf, &headerOnly, header) == B_OK
		&& header.BufferLength() == sizeof(TranslatorBitmap), "header alone");

	BMessage dataOnly;
	dataOnly.AddBool(B_TRANSLATOR_EXT_DATA_ONLY, true);
	BMallocIO data;
	check(translate(pdf, &dataOnly, data) == B_OK
		&& data.BufferLength() == (size_t)first->BitsLength()
		&& memcmp(data.Buffer(), first->Bits(), data.BufferLength()) == 0,
		"data alone");
	delete first;
	delete second;
}


static void
test_write()
{
	BBitmap* bitmap = new BBitmap(BRect(0, 0, 200, 100), B_RGB32);
	uint8* bits = (uint8*)bitmap->Bits();
	for (size_t i = 0; i < (size_t)bitmap->BitsLength(); i++)
		bits[i] = rand();
	BMallocIO original;
	original.Write(bits, bitmap->BitsLength());

	BBitmapStream input(bitmap);
	BMallocIO output;
	check(BTranslatorRoster::Default()->Translate(&input, NULL, NULL, &output,
		kPDFFormat) == B_OK, "bitmap written as PDF");

	BMemoryIO file(output.Buffer(), output.BufferLength());
	BBitmapStream stream;
	BBitmap* result = NULL;
	check(BTranslatorRoster::Default()->Translate(&file, NULL, NULL, &stream,
			B_TRANSLATOR_BITMAP) == B_OK
		&& stream.DetachBitmap(&result) == B_OK
		&& result->Bounds() == BRect(0, 0, 200, 100), "PDF read back");
	if (result == NULL)
		return;
	int32 different = 0;
	const uint8* expected = (const uint8*)original.Buffer();
	const uint8* actual = (const uint8*)result->Bits();
	for (size_t i = 0; i < (size_t)result->BitsLength(); i++) {
		// the fourth byte of B_RGB32 is not defined
		if (i % 4 != 3 && expected[i] != actual[i])
			different++;
	}
	check(different == 0, "same pixels");
	delete result;
}


static void
test_false_claims()
{
	BString pdf("%PDF-1.7\n");
	add_object(pdf, 1, "/Type/Catalog/Pages 2 0 R");
	add_object(pdf, 2, "/Type/Pages/Count 1000000/Kids[3 0 R]");
	add_object(pdf, 3, "/Type/Page/Parent 2 0 R/MediaBox[0 0 72 72]");
	pdf << "trailer\n<</Root 1 0 R/Size 4>>\n%%EOF\n";
	int32 count = 0;
	BBitmap* page = read_page(pdf, 1, count);
	check(page != NULL && count <= 10000, "a million pages not believed");
	delete page;

	const char* text = "A PDF file starts with %PDF-1.7.\n";
	BMemoryIO input(text, strlen(text));
	translator_info info;
	check(BTranslatorRoster::Default()->Identify(&input, NULL, &info) != B_OK
		|| strcmp(info.MIME, "application/pdf") != 0, "text is not a PDF");
}


/*!	Forms that each draw the next one ten times: a renderer uses all memory
	for them, or runs for hours.
*/
static void
test_nested_forms()
{
	BString pdf("%PDF-1.7\n");
	add_object(pdf, 1, "/Type/Catalog/Pages 2 0 R");
	add_object(pdf, 2, "/Type/Pages/Count 1/Kids[3 0 R]");
	add_object(pdf, 3, "/Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]"
		"/Contents 4 0 R/Resources<</XObject<</X 5 0 R>>>>");
	add_object(pdf, 4, "", "/X Do");
	for (int32 i = 5; i < 14; i++) {
		BString dictionary("/Type/XObject/Subtype/Form/BBox[0 0 612 792]"
			"/Group<</S/Transparency/I true>>");
		dictionary << "/Resources<</XObject<</X " << i + 1 << " 0 R>>>>";
		add_object(pdf, i, dictionary,
			"/X Do /X Do /X Do /X Do /X Do /X Do /X Do /X Do /X Do /X Do");
	}
	add_object(pdf, 14, "/Type/XObject/Subtype/Form/BBox[0 0 612 792]",
		"0 0 5 5 re f");
	pdf << "trailer\n<</Root 1 0 R/Size 15>>\n%%EOF\n";

	bigtime_t start = system_time();
	BMallocIO output;
	check(translate(pdf, NULL, output) != B_OK, "nested forms refused");
	bigtime_t seconds = (system_time() - start) / 1000000;
	printf("   after %" B_PRIdBIGTIME " seconds\n", seconds);
	check(seconds < 90, "in time");
	check(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD,
		"no process left");
}


int
main()
{
	BApplication application("application/x-vnd.RenkuOS-pdf-translator-test");

	test_pages();
	test_false_claims();
	test_write();
	test_nested_forms();

	return sFailures == 0 ? 0 : 1;
}
