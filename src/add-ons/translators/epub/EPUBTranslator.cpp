/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "EPUBTranslator.h"

#include <stdlib.h>
#include <string.h>

#include <new>
#include <string>
#include <vector>

#include <Application.h>
#include <ByteOrder.h>
#include <Catalog.h>
#include <Font.h>
#include <fs_attr.h>
#include <InterfaceDefs.h>
#include <Node.h>
#include <String.h>
#include <TextView.h>

#include "ConfigView.h"
#include "EPUBCore.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "EPUBTranslator"


// The book is read whole.
static const off_t kMaxFileSize = 256 * 1024 * 1024;

static const translation_format sInputFormats[] = {
	{ EPUB_FORMAT, B_TRANSLATOR_TEXT, 0.8f, 0.8f, "application/epub+zip",
		"EPUB book" }
};

static const translation_format sOutputFormats[] = {
	{ B_STYLED_TEXT_FORMAT, B_TRANSLATOR_TEXT, 0.8f, 0.8f,
		"text/x-vnd.Be-stxt", "Be styled text file" },
	{ B_TRANSLATOR_TEXT, B_TRANSLATOR_TEXT, 0.8f, 0.8f, "text/plain",
		"Plain text file" }
};


static bool
IsTextType(uint32 type)
{
	return type == 0 || type == B_TRANSLATOR_TEXT
		|| type == B_STYLED_TEXT_FORMAT;
}


static status_t
WriteAll(BPositionIO* target, const void* data, size_t size)
{
	ssize_t written = target->Write(data, size);
	if (written < 0)
		return written;
	return (size_t)written == size ? B_OK : B_IO_ERROR;
}


template<typename Header>
static status_t
WriteHeader(BPositionIO* target, Header header)
{
	status_t status = swap_data(B_UINT32_TYPE, &header, sizeof(header),
		B_SWAP_HOST_TO_BENDIAN);
	if (status != B_OK)
		return status;
	return WriteAll(target, &header, sizeof(header));
}


static void
SetRun(text_run& target, const EPUBCore::Run& source)
{
	static const float kHeadingSizes[] = { 1, 2, 1.6, 1.4, 1.2, 1.1, 1 };

	uint16 face = 0;
	if ((source.style & EPUBCore::kBold) != 0 || source.heading > 0)
		face |= B_BOLD_FACE;
	if ((source.style & EPUBCore::kItalic) != 0)
		face |= B_ITALIC_FACE;
	if ((source.style & EPUBCore::kUnderline) != 0)
		face |= B_UNDERSCORE_FACE;
	if ((source.style & EPUBCore::kStrikeout) != 0)
		face |= B_STRIKEOUT_FACE;

	target.offset = source.offset;
	target.font = (source.style & EPUBCore::kMonospace) != 0
		? *be_fixed_font : *be_plain_font;
	target.font.SetSize(target.font.Size() * kHeadingSizes[source.heading]);
	target.font.SetFace(face != 0 ? face : B_REGULAR_FACE);
	target.color = ui_color(B_DOCUMENT_TEXT_COLOR);
}


static status_t
WriteStyledText(BPositionIO* target, const std::string& text,
	const std::vector<EPUBCore::Run>& runs)
{
	TranslatorStyledTextStreamHeader streamHeader;
	streamHeader.header.magic = B_STYLED_TEXT_FORMAT;
	streamHeader.header.header_size = sizeof(streamHeader);
	streamHeader.header.data_size = 0;
	streamHeader.version = 100;
	status_t status = WriteHeader(target, streamHeader);
	if (status != B_OK)
		return status;

	TranslatorStyledTextTextHeader textHeader;
	textHeader.header.magic = B_TRANSLATOR_TEXT;
	textHeader.header.header_size = sizeof(textHeader);
	textHeader.header.data_size = text.size();
	textHeader.charset = B_UNICODE_UTF8;
	status = WriteHeader(target, textHeader);
	if (status == B_OK)
		status = WriteAll(target, text.data(), text.size());
	if (status != B_OK)
		return status;

	// Fonts need the app_server. Text without styles is valid, too.
	if (be_app == NULL)
		return B_OK;

	text_run_array* array = BTextView::AllocRunArray(runs.size());
	if (array == NULL)
		return B_NO_MEMORY;
	for (size_t i = 0; i < runs.size(); i++)
		SetRun(array->runs[i], runs[i]);
	int32 size = 0;
	void* flattened = BTextView::FlattenRunArray(array, &size);
	BTextView::FreeRunArray(array);
	if (flattened == NULL)
		return B_NO_MEMORY;

	TranslatorStyledTextStyleHeader styleHeader;
	styleHeader.header.magic = 'STYL';
	styleHeader.header.header_size = sizeof(styleHeader);
	styleHeader.header.data_size = size;
	styleHeader.apply_offset = 0;
	styleHeader.apply_length = text.size();
	status = WriteHeader(target, styleHeader);
	if (status == B_OK)
		status = WriteAll(target, flattened, size);
	free(flattened);
	return status;
}


// Stores the metadata as attributes of the book, for Tracker and queries.
// Attributes that are there already may have been edited, so they stay.
static void
WriteAttributes(BPositionIO* source, const EPUBCore::Metadata& metadata)
{
	static const struct {
		const char*	element;
		const char*	attribute;
	} kAttributes[] = {
		{ "title", "META:title" },
		{ "creator", "META:author" },
		{ "subject", "META:keyw" },
		{ "publisher", "EPUB:publisher" },
		{ "language", "EPUB:language" },
		{ "date", "EPUB:date" },
		{ "identifier", "EPUB:identifier" }
	};

	BNode* node = dynamic_cast<BNode*>(source);
	if (node == NULL)
		return;

	for (size_t i = 0; i < sizeof(kAttributes) / sizeof(kAttributes[0]); i++) {
		EPUBCore::Metadata::const_iterator found
			= metadata.find(kAttributes[i].element);
		attr_info info;
		if (found == metadata.end() || found->second.empty()
			|| node->GetAttrInfo(kAttributes[i].attribute, &info)
				!= B_ENTRY_NOT_FOUND)
			continue;
		// This fails on a read-only volume or one without attributes, which
		// does not matter for the translation.
		BString value(found->second.c_str());
		node->WriteAttrString(kAttributes[i].attribute, &value);
	}
}


// #pragma mark -


EPUBTranslator::EPUBTranslator()
	:
	BaseTranslator(B_TRANSLATE("EPUB books"), B_TRANSLATE("EPUB translator"),
		EPUB_TRANSLATOR_VERSION,
		sInputFormats, sizeof(sInputFormats) / sizeof(sInputFormats[0]),
		sOutputFormats, sizeof(sOutputFormats) / sizeof(sOutputFormats[0]),
		"EPUBTranslator_Settings", NULL, 0, B_TRANSLATOR_TEXT, EPUB_FORMAT)
{
}


EPUBTranslator::~EPUBTranslator()
{
}


status_t
EPUBTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* format, BMessage* extension,
	translator_info* info, uint32 outType)
{
	if (!IsTextType(outType))
		return B_NO_TRANSLATOR;

	uint8 header[EPUBCore::kHeaderSize];
	ssize_t size = source->ReadAt(source->Position(), header, sizeof(header));
	if (size < 0 || !EPUBCore::IsEPUB(header, size))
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
EPUBTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* info, BMessage* extension, uint32 outType,
	BPositionIO* target, int32 baseType)
{
	if (!IsTextType(outType))
		return B_NO_TRANSLATOR;

	off_t start = source->Position();
	off_t end = source->Seek(0, SEEK_END);
	source->Seek(start, SEEK_SET);
	if (start < 0 || end < start)
		return B_IO_ERROR;
	if (end - start > kMaxFileSize)
		return B_FILE_TOO_LARGE;
	size_t size = end - start;

	uint8* data = (uint8*)malloc(size);
	if (data == NULL)
		return size == 0 ? B_NO_TRANSLATOR : B_NO_MEMORY;
	ssize_t bytesRead = source->Read(data, size);
	if (bytesRead < 0 || (size_t)bytesRead != size) {
		free(data);
		return bytesRead < 0 ? bytesRead : B_IO_ERROR;
	}

	// The strings throw when memory runs out, which must not reach the
	// application.
	status_t status = B_NO_MEMORY;
	try {
		std::string text;
		std::vector<EPUBCore::Run> runs;
		EPUBCore::Metadata metadata;
		EPUBCore::Status result
			= EPUBCore::Read(data, size, text, runs, metadata);
		// a book inside another file is not described by that file
		if (start == 0)
			WriteAttributes(source, metadata);
		switch (result) {
			case EPUBCore::kOk:
				status = outType == B_STYLED_TEXT_FORMAT
					? WriteStyledText(target, text, runs)
					: WriteAll(target, text.data(), text.size());
				break;
			case EPUBCore::kEncrypted:
				status = B_NOT_ALLOWED;
				break;
			case EPUBCore::kTooLarge:
				status = B_FILE_TOO_LARGE;
				break;
			default:
				status = B_BAD_DATA;
				break;
		}
	} catch (...) {
	}
	free(data);
	return status;
}


BView*
EPUBTranslator::NewConfigView(TranslatorSettings* settings)
{
	settings->Release();
	return new(std::nothrow) ConfigView();
}


// #pragma mark -


BTranslator*
make_nth_translator(int32 n, image_id image, uint32 flags, ...)
{
	return n == 0 ? new(std::nothrow) EPUBTranslator() : NULL;
}
