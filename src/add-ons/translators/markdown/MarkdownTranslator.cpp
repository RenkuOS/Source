/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "MarkdownTranslator.h"
#include "MarkdownCore.h"

#include <Application.h>
#include <ByteOrder.h>
#include <Catalog.h>
#include <Errors.h>
#include <Font.h>
#include <LayoutBuilder.h>
#include <Node.h>
#include <NodeInfo.h>
#include <StringView.h>
#include <TextView.h>
#include <TypeConstants.h>
#include <View.h>

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <memory>
#include <new>
#include <string>
#include <vector>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "MarkdownTranslator"

namespace {

const size_t kIdentifyBufferSize = 4096;
static const off_t kMaxInputSize = 16 * 1024 * 1024;

const translation_format sInputFormats[] = {
	{
		MARKDOWN_FILE_FORMAT,
		B_TRANSLATOR_TEXT,
		0.6f,
		0.8f,
		"text/markdown",
		"Markdown document"
	}
};

const translation_format sOutputFormats[] = {
	{
		B_STYLED_TEXT_FORMAT,
		B_TRANSLATOR_TEXT,
		0.8f,
		0.9f,
		"text/x-vnd.Be-stxt",
		"Be styled text file"
	},
	{
		B_TRANSLATOR_TEXT,
		B_TRANSLATOR_TEXT,
		0.8f,
		0.9f,
		"text/plain",
		"Plain text file"
	},
	{
		HTML_TEXT_FORMAT,
		B_TRANSLATOR_TEXT,
		0.8f,
		0.9f,
		"text/html",
		"HTML document"
	}
};


class MarkdownConfigView : public BView {
public:
	MarkdownConfigView()
		:
		BView(BRect(0, 0, 399, 99), B_TRANSLATE("MarkdownTranslator Settings"),
			B_FOLLOW_LEFT | B_FOLLOW_TOP, B_WILL_DRAW)
	{
		SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

		BStringView* title = new BStringView("title",
			B_TRANSLATE("Markdown translator"));
		title->SetFont(be_bold_font);

		char version[128];
		snprintf(version, sizeof(version), B_TRANSLATE("Version %d.%d.%d, %s"),
			static_cast<int>(
				B_TRANSLATION_MAJOR_VERSION(MARKDOWN_TRANSLATOR_VERSION)),
			static_cast<int>(
				B_TRANSLATION_MINOR_VERSION(MARKDOWN_TRANSLATOR_VERSION)),
			static_cast<int>(
				B_TRANSLATION_REVISION_VERSION(MARKDOWN_TRANSLATOR_VERSION)),
			__DATE__);

		BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
			.SetInsets(B_USE_DEFAULT_SPACING)
			.Add(title)
			.Add(new BStringView("version", version))
			.Add(new BStringView("copyright", B_UTF8_COPYRIGHT "2026 Akakor"))
			.Add(new BStringView("description",
				B_TRANSLATE("Markdown to styled text, plain text and HTML.")))
			.AddGlue()
			.Add(new BStringView("library",
				B_TRANSLATE("Based on md4c 0.6.0")))
			.Add(new BStringView("library copyright",
				B_UTF8_COPYRIGHT "2016-2026 Martin Mitáš"));
	}
};


// True when the source is a file whose type is text/markdown, as Tracker and
// mimeset give .md files.
bool
IsMarkdownFile(BPositionIO* source)
{
	BNode* node = dynamic_cast<BNode*>(source);
	if (node == NULL)
		return false;
	char type[B_MIME_TYPE_LENGTH];
	return BNodeInfo(node).GetType(type) == B_OK
		&& strcasecmp(type, "text/markdown") == 0;
}


status_t
WriteAll(BPositionIO* target, const void* data, size_t size)
{
	const char* bytes = static_cast<const char*>(data);
	while (size > 0) {
		ssize_t written = target->Write(bytes, size);
		if (written < 0)
			return static_cast<status_t>(written);
		if (written == 0)
			return B_IO_ERROR;
		bytes += written;
		size -= static_cast<size_t>(written);
	}
	return B_OK;
}


template<typename Header>
status_t
WriteSwappedHeader(BPositionIO* target, Header& header)
{
	status_t status = swap_data(B_UINT32_TYPE, &header, sizeof(header),
		B_SWAP_HOST_TO_BENDIAN);
	if (status != B_OK)
		return status;
	return WriteAll(target, &header, sizeof(header));
}


struct FreeDeleter {
	void operator()(void* pointer) const
	{
		free(pointer);
	}
};


uint16
StyleFace(const MarkdownCore::Style& style)
{
	uint16 face = 0;
	if ((style.flags & MarkdownCore::kStyleBold) != 0)
		face |= B_BOLD_FACE;
	if ((style.flags & MarkdownCore::kStyleItalic) != 0)
		face |= B_ITALIC_FACE;
	if ((style.flags & MarkdownCore::kStyleUnderline) != 0)
		face |= B_UNDERSCORE_FACE;
	if ((style.flags & MarkdownCore::kStyleStrikeout) != 0)
		face |= B_STRIKEOUT_FACE;
	// BFont::SetFace(0) does nothing, so clear to regular explicitly.
	if (face == 0)
		face = B_REGULAR_FACE;
	return face;
}


status_t
WriteStyledText(BPositionIO* target, const MarkdownCore::Document& document)
{
	if (document.text.size() > static_cast<size_t>(INT32_MAX))
		return B_FILE_TOO_LARGE;
	if (document.runs.size() > static_cast<size_t>(INT32_MAX))
		return B_FILE_TOO_LARGE;

	TranslatorStyledTextStreamHeader stxtHeader;
	stxtHeader.header.magic = B_STYLED_TEXT_FORMAT;
	stxtHeader.header.header_size = sizeof(stxtHeader);
	stxtHeader.header.data_size = 0;
	stxtHeader.version = 100;

	TranslatorStyledTextTextHeader textHeader;
	textHeader.header.magic = B_TRANSLATOR_TEXT;
	textHeader.header.header_size = sizeof(textHeader);
	textHeader.header.data_size
		= static_cast<uint32>(document.text.size());
	textHeader.charset = B_UNICODE_UTF8;

	status_t status = WriteSwappedHeader(target, stxtHeader);
	if (status != B_OK)
		return status;
	status = WriteSwappedHeader(target, textHeader);
	if (status != B_OK)
		return status;

	if (document.text.empty())
		return B_OK;

	status = WriteAll(target, document.text.data(), document.text.size());
	if (status != B_OK)
		return status;

	// The fonts of the style runs need a connection to the app_server, which
	// only a BApplication has; without one the styled text has no runs,
	// which is valid STXT.
	if (be_app == NULL || be_plain_font == NULL || be_fixed_font == NULL)
		return B_OK;

	int32 count = static_cast<int32>(document.runs.size());
	text_run_array* array = BTextView::AllocRunArray(count);
	if (array == NULL)
		return B_NO_MEMORY;

	for (int32 i = 0; i < count; i++) {
		const MarkdownCore::Run& source = document.runs[i];
		text_run& run = array->runs[i];

		run.offset = static_cast<int32>(source.offset);
		bool monospace
			= (source.style.flags & MarkdownCore::kStyleMonospace) != 0;
		const BFont* baseFont = monospace ? be_fixed_font : be_plain_font;
		run.font = *baseFont;
		float factor = source.style.sizeFactor > 0.0f
			? source.style.sizeFactor : 1.0f;
		run.font.SetSize(baseFont->Size() * factor);
		run.font.SetFace(StyleFace(source.style));
		run.color.red = source.style.color.red;
		run.color.green = source.style.color.green;
		run.color.blue = source.style.color.blue;
		run.color.alpha = source.style.color.alpha;
	}

	int32 flattenedSize = 0;
	void* flattened = BTextView::FlattenRunArray(array, &flattenedSize);
	BTextView::FreeRunArray(array);
	if (flattened == NULL || flattenedSize <= 0) {
		free(flattened);
		return B_NO_MEMORY;
	}
	std::unique_ptr<void, FreeDeleter> flattenedGuard(flattened);

	TranslatorStyledTextStyleHeader styleHeader;
	styleHeader.header.magic = 'STYL';
	styleHeader.header.header_size = sizeof(styleHeader);
	styleHeader.header.data_size = static_cast<uint32>(flattenedSize);
	styleHeader.apply_offset = 0;
	styleHeader.apply_length
		= static_cast<uint32>(document.text.size());

	status = WriteSwappedHeader(target, styleHeader);
	if (status != B_OK)
		return status;
	return WriteAll(target, flattened, static_cast<size_t>(flattenedSize));
}

} // namespace


MarkdownTranslator::MarkdownTranslator()
	:
	fInfo(NULL)
{
	char info[256];
	snprintf(info, sizeof(info), B_TRANSLATE("Markdown translator %d.%d.%d %s"),
		static_cast<int>(
			B_TRANSLATION_MAJOR_VERSION(MARKDOWN_TRANSLATOR_VERSION)),
		static_cast<int>(
			B_TRANSLATION_MINOR_VERSION(MARKDOWN_TRANSLATOR_VERSION)),
		static_cast<int>(
			B_TRANSLATION_REVISION_VERSION(MARKDOWN_TRANSLATOR_VERSION)),
		__DATE__);
	fInfo = strdup(info);
}


MarkdownTranslator::~MarkdownTranslator()
{
	free(fInfo);
}


const char*
MarkdownTranslator::TranslatorName() const
{
	return B_TRANSLATE("Markdown documents");
}


const char*
MarkdownTranslator::TranslatorInfo() const
{
	if (fInfo != NULL)
		return fInfo;
	return B_TRANSLATE("Markdown document translator");
}


int32
MarkdownTranslator::TranslatorVersion() const
{
	return MARKDOWN_TRANSLATOR_VERSION;
}


const translation_format*
MarkdownTranslator::InputFormats(int32* _outCount) const
{
	if (_outCount == NULL)
		return NULL;
	*_outCount = sizeof(sInputFormats) / sizeof(translation_format);
	return sInputFormats;
}


const translation_format*
MarkdownTranslator::OutputFormats(int32* _outCount) const
{
	if (_outCount == NULL)
		return NULL;
	*_outCount = sizeof(sOutputFormats) / sizeof(translation_format);
	return sOutputFormats;
}


status_t
MarkdownTranslator::Identify(BPositionIO* inSource,
	const translation_format* inFormat, BMessage* ioExtension,
	translator_info* outInfo, uint32 outType)
{
	(void)ioExtension;
	if (inSource == NULL || outInfo == NULL)
		return B_BAD_VALUE;

	if (outType == 0)
		outType = B_TRANSLATOR_TEXT;
	if (outType != B_STYLED_TEXT_FORMAT && outType != B_TRANSLATOR_TEXT
		&& outType != HTML_TEXT_FORMAT) {
		return B_NO_TRANSLATOR;
	}

	try {
		off_t start = inSource->Position();
		if (start < 0)
			return static_cast<status_t>(start);

		std::vector<char> buffer(kIdentifyBufferSize);
		size_t total = 0;
		while (total < buffer.size()) {
			ssize_t read = inSource->Read(&buffer[total],
				buffer.size() - total);
			if (read < 0) {
				inSource->Seek(start, SEEK_SET);
				return static_cast<status_t>(read);
			}
			if (read == 0)
				break;
			total += static_cast<size_t>(read);
		}
		inSource->Seek(start, SEEK_SET);

		bool hinted = inFormat != NULL
			&& inFormat->type == MARKDOWN_FILE_FORMAT;
		// The hint may come from the file name only, so check the data, too.
		// An empty file is fine with a hint.
		if ((!hinted || total > 0)
			&& !MarkdownCore::LooksLikeText(buffer.data(), total)) {
			return B_NO_TRANSLATOR;
		}

		outInfo->type = MARKDOWN_FILE_FORMAT;
		outInfo->group = B_TRANSLATOR_TEXT;
		if (hinted) {
			outInfo->quality = 0.9f;
			outInfo->capability = 0.95f;
		} else if (outType == HTML_TEXT_FORMAT) {
			// No other translator makes HTML out of text, so a .txt, .c or
			// .xml file would be rendered as Markdown: only a file of type
			// text/markdown is taken. Its type is not enough for TEXT and
			// STXT, where StyledEdit would save the rendered text over it.
			if (!IsMarkdownFile(inSource))
				return B_NO_TRANSLATOR;
			outInfo->quality = 0.9f;
			outInfo->capability = 0.95f;
		} else {
			// Without a hint the text is not known to be Markdown, and the
			// plain text translator must win, also for files under 20 bytes
			// (0.4 x 0.1): StyledEdit opens files that way, and saving the
			// rendered text would replace the original.
			outInfo->quality = 0.1f;
			outInfo->capability = 0.1f;
		}
		strlcpy(outInfo->name, B_TRANSLATE("Markdown document"),
			sizeof(outInfo->name));
		strcpy(outInfo->MIME, "text/markdown");
		return B_OK;
	} catch (...) {
		return B_NO_MEMORY;
	}
}


status_t
MarkdownTranslator::Translate(BPositionIO* inSource,
	const translator_info* inInfo, BMessage* ioExtension, uint32 outType,
	BPositionIO* outDestination)
{
	(void)inInfo;
	(void)ioExtension;
	if (inSource == NULL || outDestination == NULL)
		return B_BAD_VALUE;

	if (outType == 0)
		outType = B_TRANSLATOR_TEXT;
	if (outType != B_STYLED_TEXT_FORMAT && outType != B_TRANSLATOR_TEXT
		&& outType != HTML_TEXT_FORMAT) {
		return B_NO_TRANSLATOR;
	}

	try {
		off_t start = inSource->Position();
		off_t end = inSource->Seek(0, SEEK_END);
		if (start < 0 || end < start)
			return start < 0 ? static_cast<status_t>(start) : B_ERROR;
		if (end - start > kMaxInputSize)
			return B_FILE_TOO_LARGE;
		if (inSource->Seek(start, SEEK_SET) != start)
			return B_ERROR;

		std::string input;
		input.resize(static_cast<size_t>(end - start));
		size_t total = 0;
		while (total < input.size()) {
			ssize_t read = inSource->Read(&input[total],
				input.size() - total);
			if (read < 0)
				return static_cast<status_t>(read);
			if (read == 0)
				break;
			total += static_cast<size_t>(read);
		}
		input.resize(total);

		bool tooLarge;
		if (outType == HTML_TEXT_FORMAT) {
			std::string html;
			if (!MarkdownCore::RenderHtml(input.data(), input.size(), html,
					&tooLarge)) {
				return tooLarge ? B_FILE_TOO_LARGE : B_NO_MEMORY;
			}
			return WriteAll(outDestination, html.data(), html.size());
		}

		MarkdownCore::Document document;
		if (!MarkdownCore::Render(input.data(), input.size(), document,
				&tooLarge)) {
			return tooLarge ? B_FILE_TOO_LARGE : B_NO_MEMORY;
		}

		if (outType == B_TRANSLATOR_TEXT) {
			return WriteAll(outDestination, document.text.data(),
				document.text.size());
		}
		return WriteStyledText(outDestination, document);
	} catch (...) {
		return B_NO_MEMORY;
	}
}


status_t
MarkdownTranslator::MakeConfigurationView(BMessage* ioExtension,
	BView** _view, BRect* _extent)
{
	if (_view == NULL || _extent == NULL)
		return B_BAD_VALUE;
	(void)ioExtension;

	BView* view = new (std::nothrow) MarkdownConfigView();
	if (view == NULL)
		return B_NO_MEMORY;

	*_view = view;
	*_extent = view->Bounds();
	return B_OK;
}


BTranslator*
make_nth_translator(int32 n, image_id you, uint32 flags, ...)
{
	(void)you;
	(void)flags;
	if (n != 0)
		return NULL;
	return new (std::nothrow) MarkdownTranslator();
}
