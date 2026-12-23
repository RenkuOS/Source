/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Tests the EPUB add-on next to the one for styled text, which has the text
// files. The arguments are the paths of both add-ons, and of a book that
// epub_core_test wrote and that has no attributes yet.

#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <DataIO.h>
#include <File.h>
#include <Font.h>
#include <fs_attr.h>
#include <image.h>
#include <String.h>
#include <TextView.h>
#include <TranslationUtils.h>
#include <Translator.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static const uint32 kEPUBFormat = 'EPUB';
static const char* const kText = "Title\n\ncaf\xc3\xa9 bold\n\n\nEnd\n";

static int sFailures = 0;


static void
Check(bool condition, const char* what)
{
	if (!condition) {
		printf("FAIL %s\n", what);
		sFailures++;
	}
}


static status_t
AddTranslatorFile(BTranslatorRoster& roster, const char* path)
{
	image_id image = load_add_on(path);
	if (image < 0)
		return image;

	BTranslator* (*makeNthTranslator)(int32, image_id, uint32, ...);
	status_t status = get_image_symbol(image, "make_nth_translator",
		B_SYMBOL_TYPE_TEXT, (void**)&makeNthTranslator);
	BTranslator* translator = NULL;
	if (status == B_OK) {
		translator = makeNthTranslator(0, image, 0);
		if (translator == NULL)
			status = B_NO_MEMORY;
	}
	// The roster takes over the first reference.
	if (status == B_OK)
		status = roster.AddTranslator(translator);
	if (status != B_OK) {
		if (translator != NULL)
			translator->Release();
		unload_add_on(image);
	}
	return status;
}


static bool
IsEPUB(BTranslatorRoster& roster, BPositionIO& source, uint32 wantType)
{
	translator_info info;
	return roster.Identify(&source, NULL, &info, 0, NULL, wantType) == B_OK
		&& info.type == kEPUBFormat && info.group == B_TRANSLATOR_TEXT
		&& strcmp(info.MIME, "application/epub+zip") == 0;
}


static void
TestIdentify(BTranslatorRoster& roster, BFile& book)
{
	Check(IsEPUB(roster, book, 0), "identify a book");
	Check(IsEPUB(roster, book, B_TRANSLATOR_TEXT), "a book as text");
	Check(IsEPUB(roster, book, B_STYLED_TEXT_FORMAT), "a book as styled text");
	Check(!IsEPUB(roster, book, B_TRANSLATOR_BITMAP), "a book is no bitmap");

	BMemoryIO text("mimetypeapplication/epub+zip, in a text file", 44);
	Check(!IsEPUB(roster, text, 0), "a text file is no book");
	BMemoryIO empty("", (size_t)0);
	Check(!IsEPUB(roster, empty, 0), "an empty file is no book");
}


static void
TestTranslate(BTranslatorRoster& roster, BFile& book)
{
	BMallocIO text;
	Check(roster.Translate(&book, NULL, NULL, &text, B_TRANSLATOR_TEXT) == B_OK
		&& text.BufferLength() == strlen(kText)
		&& memcmp(text.Buffer(), kText, strlen(kText)) == 0, "plain text");

	// what StyledEdit does with a file
	BTextView view("text");
	view.SetStylable(true);
	Check(BTranslationUtils::GetStyledText(&book, &view, &roster) == B_OK
		&& strcmp(view.Text(), kText) == 0, "styled text");
	BFont title;
	BFont body;
	BFont bold;
	view.GetFontAndColor(0, &title);
	view.GetFontAndColor(strstr(kText, "caf") - kText, &body);
	view.GetFontAndColor(strstr(kText, "bold") - kText, &bold);
	Check(title.Size() > body.Size() && (title.Face() & B_BOLD_FACE) != 0,
		"the font of a heading");
	Check((body.Face() & B_BOLD_FACE) == 0 && body.Size() == bold.Size()
		&& (bold.Face() & B_BOLD_FACE) != 0, "the font of bold text");

	// the end of the archive is missing
	char start[200];
	ssize_t size = book.ReadAt(0, start, sizeof(start));
	BMemoryIO cut(start, size > 0 ? size : 0);
	BMallocIO nothing;
	Check(IsEPUB(roster, cut, 0), "identify a cut off book");
	Check(roster.Translate(&cut, NULL, NULL, &nothing, B_TRANSLATOR_TEXT)
		!= B_OK && nothing.BufferLength() == 0, "a cut off book is refused");
}


static void
TestAttributes(BTranslatorRoster& roster, BFile& book)
{
	BString value;
	Check(book.ReadAttrString("META:title", &value) == B_OK
		&& value == "The Caf\xc3\xa9", "the title attribute");
	Check(book.ReadAttrString("META:author", &value) == B_OK
		&& value == "A. One, B. Two", "the author attribute");
	attr_info info;
	Check(book.GetAttrInfo("EPUB:publisher", &info) == B_ENTRY_NOT_FOUND,
		"no attribute without a value");

	value = "Mine";
	Check(book.WriteAttrString("META:title", &value) == B_OK
		&& book.RemoveAttr("META:author") == B_OK, "change the attributes");
	BMallocIO text;
	roster.Translate(&book, NULL, NULL, &text, B_TRANSLATOR_TEXT);
	Check(book.ReadAttrString("META:title", &value) == B_OK && value == "Mine",
		"an edited title is kept");
	Check(book.ReadAttrString("META:author", &value) == B_OK
		&& value == "A. One, B. Two", "a missing author is added");
}


int
main(int argc, char** argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: %s <EPUBTranslator> <STXTTranslator> <book>\n",
			argv[0]);
		return 1;
	}

	BApplication app("application/x-vnd.Renku-epub_translator_test");
	BTranslatorRoster roster;
	BFile book(argv[3], B_READ_ONLY);
	if (AddTranslatorFile(roster, argv[1]) != B_OK
		|| AddTranslatorFile(roster, argv[2]) != B_OK
		|| book.InitCheck() != B_OK) {
		printf("FAIL cannot load the add-ons and the book\n");
		return 1;
	}

	TestIdentify(roster, book);
	TestTranslate(roster, book);
	TestAttributes(roster, book);
	if (sFailures == 0)
		printf("epub_translator_test: all checks passed\n");
	return sFailures == 0 ? 0 : 1;
}
