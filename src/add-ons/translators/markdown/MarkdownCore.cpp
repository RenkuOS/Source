/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "MarkdownCore.h"

#include "md4c.h"
#include "md4c-html.h"

extern "C" {
#include "entity.h"
}

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace MarkdownCore {
namespace {

// Raw HTML is shown as text in every output: the translator is given
// arbitrary files, and HTML from them must not run in a browser.
const uint32_t kParserFlags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH
	| MD_FLAG_TASKLISTS | MD_FLAG_PERMISSIVEAUTOLINKS | MD_FLAG_NOHTML;

const size_t kSniffLimit = 4096;

// Nested quotes and list items each indent every line of their content;
// md4c does not limit the nesting, so the indentation is capped.
const size_t kMaxLinePrefix = 64;

// md4c fills up table rows that have too few cells, so a table of 32 columns
// can become 160 times its size in HTML. It only limits wider tables.
const size_t kMaxOutputSize = 128 * 1024 * 1024;

const Color kLinkColor = { 0, 0, 204, 255 };
const float kHeadingScale[6] = { 2.0f, 1.6f, 1.35f, 1.15f, 1.05f, 1.0f };


void
AppendCodepoint(std::string& out, unsigned codepoint)
{
	if (codepoint == 0 || codepoint > 0x10FFFF
		|| (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
		codepoint = 0xFFFD;
	}

	if (codepoint <= 0x7F) {
		out.push_back(static_cast<char>(codepoint));
	} else if (codepoint <= 0x7FF) {
		out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
		out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
	} else if (codepoint <= 0xFFFF) {
		out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
		out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
	} else {
		out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
		out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
	}
}


void
AppendEntity(std::string& out, const char* text, size_t size)
{
	if (size > 3 && text[0] == '&' && text[1] == '#') {
		unsigned codepoint = 0;
		if (text[2] == 'x' || text[2] == 'X') {
			for (size_t i = 3; i + 1 < size; i++) {
				char c = text[i];
				unsigned digit;
				if (c >= '0' && c <= '9')
					digit = c - '0';
				else if (c >= 'a' && c <= 'f')
					digit = c - 'a' + 10;
				else if (c >= 'A' && c <= 'F')
					digit = c - 'A' + 10;
				else
					break;
				if (codepoint <= 0x10FFFF)
					codepoint = codepoint * 16 + digit;
			}
		} else {
			for (size_t i = 2; i + 1 < size; i++) {
				char c = text[i];
				if (c < '0' || c > '9')
					break;
				if (codepoint <= 0x10FFFF)
					codepoint = codepoint * 10 + (c - '0');
			}
		}
		AppendCodepoint(out, codepoint);
		return;
	}

	const ENTITY* entity = entity_lookup(text, size);
	if (entity == NULL) {
		out.append(text, size);
		return;
	}
	AppendCodepoint(out, entity->codepoints[0]);
	if (entity->codepoints[1] != 0)
		AppendCodepoint(out, entity->codepoints[1]);
}


std::string
DecodeAttribute(const MD_ATTRIBUTE& attribute)
{
	std::string out;
	if (attribute.text == NULL || attribute.substr_types == NULL
		|| attribute.substr_offsets == NULL) {
		return out;
	}

	for (int i = 0; attribute.substr_offsets[i] < attribute.size; i++) {
		MD_OFFSET offset = attribute.substr_offsets[i];
		MD_SIZE length = attribute.substr_offsets[i + 1] - offset;
		const char* text = attribute.text + offset;

		switch (attribute.substr_types[i]) {
			case MD_TEXT_NULLCHAR:
				AppendCodepoint(out, 0xFFFD);
				break;
			case MD_TEXT_ENTITY:
				AppendEntity(out, text, length);
				break;
			default:
				out.append(text, length);
				break;
		}
	}
	return out;
}


bool
SameStyle(const Style& a, const Style& b)
{
	return a.flags == b.flags && a.sizeFactor == b.sizeFactor
		&& a.color.red == b.color.red && a.color.green == b.color.green
		&& a.color.blue == b.color.blue && a.color.alpha == b.color.alpha;
}


class Builder {
public:
	explicit Builder(Document& document)
		:
		fDocument(document)
	{
	}

	void EnterBlock(MD_BLOCKTYPE type, void* detail);
	void LeaveBlock(MD_BLOCKTYPE type, void* detail);
	void EnterSpan(MD_SPANTYPE type, void* detail);
	void LeaveSpan(MD_SPANTYPE type, void* detail);
	void Text(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size);
	void Finish();
	bool TooLarge() const { return fTooLarge; }

private:
	struct ListState {
		bool ordered = false;
		bool tight = true;
		unsigned nextNumber = 1;
		unsigned itemCount = 0;
	};

	struct ContainerState {
		enum Kind {
			kRoot,
			kQuote,
			kItem
		};

		Kind kind = kRoot;
		bool hadBlock = false;
		// what the container puts before each of its lines: "> " for a
		// quote, the width of the marker for a list item
		unsigned width = 0;
	};

	struct LinkState {
		std::string href;
		size_t textStart = 0;
	};

	struct ImageState {
		std::string src;
		size_t altStart = 0;
	};

	Style CurrentStyle() const;
	void AppendWithStyle(const char* text, size_t size, const Style& style);
	void AppendWithStyle(const std::string& text, const Style& style);
	std::string LinePrefix() const;
	void EnsureLineStart();
	void EnsureNewLine();
	void ForceNewLine();
	void BlankLine();
	void InlineText(const char* text, size_t size);
	void CodeText(const MD_CHAR* text, MD_SIZE size);
	void WriteMarker(const std::string& marker);
	void BeginLeafBlock();
	void BeginNestedBlock();
	void PushContainer(ContainerState::Kind kind, unsigned width = 0);
	void EnterList(bool ordered, bool tight, unsigned start);

	Document& fDocument;
	int fHeadingLevel = 0;
	int fQuoteDepth = 0;
	bool fInCodeBlock = false;
	int fEmphasis = 0;
	int fStrong = 0;
	int fStrike = 0;
	int fCode = 0;
	int fLink = 0;
	bool fAtLineStart = true;
	bool fLineHasText = false;
	bool fTooLarge = false;
	bool fInTable = false;
	bool fInTableHeader = false;
	unsigned fTableCellIndex = 0;
	std::vector<ListState> fLists;
	std::vector<ContainerState> fContainers;
	std::vector<LinkState> fLinks;
	std::vector<ImageState> fImages;
};


Style
Builder::CurrentStyle() const
{
	Style style;
	if (fStrong > 0 || fHeadingLevel > 0 || fInTableHeader)
		style.flags |= kStyleBold;
	if (fEmphasis > 0 || fQuoteDepth > 0)
		style.flags |= kStyleItalic;
	if (fLink > 0)
		style.flags |= kStyleUnderline;
	if (fStrike > 0)
		style.flags |= kStyleStrikeout;
	if (fCode > 0 || fInCodeBlock || fInTable)
		style.flags |= kStyleMonospace;

	if (fHeadingLevel >= 1 && fHeadingLevel <= 6)
		style.sizeFactor = kHeadingScale[fHeadingLevel - 1];

	if (fLink > 0)
		style.color = kLinkColor;

	return style;
}


void
Builder::AppendWithStyle(const char* text, size_t size, const Style& style)
{
	if (size == 0)
		return;

	size_t offset = fDocument.text.size();
	if (size > kMaxOutputSize - offset) {
		fTooLarge = true;
		throw std::length_error("output too large");
	}
	fDocument.text.append(text, size);

	if (fDocument.runs.empty()
		|| !SameStyle(fDocument.runs.back().style, style)) {
		Run run;
		run.offset = offset;
		run.style = style;
		fDocument.runs.push_back(run);
	}
}


void
Builder::AppendWithStyle(const std::string& text, const Style& style)
{
	AppendWithStyle(text.data(), text.size(), style);
}


std::string
Builder::LinePrefix() const
{
	std::string prefix;
	for (const ContainerState& container : fContainers) {
		if (prefix.size() >= kMaxLinePrefix)
			break;
		if (container.kind == ContainerState::kQuote)
			prefix += "> ";
		else if (container.kind == ContainerState::kItem)
			prefix.append(container.width, ' ');
	}
	return prefix;
}


void
Builder::EnsureLineStart()
{
	if (!fAtLineStart)
		return;

	AppendWithStyle(LinePrefix(), CurrentStyle());
	fAtLineStart = false;
}


void
Builder::EnsureNewLine()
{
	if (fAtLineStart)
		return;

	AppendWithStyle("\n", 1, Style());
	fAtLineStart = true;
	fLineHasText = false;
}


void
Builder::ForceNewLine()
{
	AppendWithStyle("\n", 1, Style());
	fAtLineStart = true;
	fLineHasText = false;
}


void
Builder::BlankLine()
{
	if (fDocument.text.empty())
		return;

	EnsureNewLine();
	if (fDocument.text.size() >= 2
		&& fDocument.text[fDocument.text.size() - 2] == '\n') {
		return;
	}
	AppendWithStyle("\n", 1, Style());
	fAtLineStart = true;
	fLineHasText = false;
}


void
Builder::InlineText(const char* text, size_t size)
{
	if (size == 0)
		return;

	EnsureLineStart();
	AppendWithStyle(text, size, CurrentStyle());
	fLineHasText = true;
}


void
Builder::CodeText(const MD_CHAR* text, MD_SIZE size)
{
	size_t start = 0;
	while (start < size) {
		size_t end = start;
		while (end < size && text[end] != '\n')
			end++;

		if (end > start)
			InlineText(text + start, end - start);

		if (end == size)
			break;

		ForceNewLine();
		start = end + 1;
	}
}


void
Builder::WriteMarker(const std::string& marker)
{
	if (!fAtLineStart && fLineHasText) {
		EnsureNewLine();
	}

	if (fAtLineStart) {
		std::string prefix = LinePrefix() + marker;
		AppendWithStyle(prefix, CurrentStyle());
		fAtLineStart = false;
	} else {
		// A nested list item directly follows its parent's marker.
		AppendWithStyle(marker, CurrentStyle());
	}
	fLineHasText = false;
}


void
Builder::PushContainer(ContainerState::Kind kind, unsigned width)
{
	ContainerState container;
	container.kind = kind;
	container.hadBlock = false;
	container.width = width;
	fContainers.push_back(container);
}


void
Builder::BeginLeafBlock()
{
	// in a tight list item the text is not in a paragraph block, so a
	// block that follows it in the item starts its own line here
	if (fLineHasText)
		EnsureNewLine();

	if (fContainers.empty())
		return;

	ContainerState& container = fContainers.back();
	if (container.kind == ContainerState::kItem) {
		if (container.hadBlock) {
			bool tight = !fLists.empty() && fLists.back().tight;
			if (tight)
				EnsureNewLine();
			else
				BlankLine();
		}
		container.hadBlock = true;
		return;
	}

	if (container.hadBlock)
		BlankLine();
	container.hadBlock = true;
}


void
Builder::BeginNestedBlock()
{
	// in a tight list item the text is not in a paragraph block, so a
	// block that follows it in the item starts its own line here
	if (fLineHasText)
		EnsureNewLine();

	if (fContainers.empty())
		return;

	ContainerState& container = fContainers.back();
	if (container.kind == ContainerState::kItem) {
		if (container.hadBlock) {
			bool tight = !fLists.empty() && fLists.back().tight;
			if (tight)
				EnsureNewLine();
			else
				BlankLine();
		}
	} else if (container.hadBlock) {
		BlankLine();
	}
	container.hadBlock = true;
}


void
Builder::EnterList(bool ordered, bool tight, unsigned start)
{
	BeginNestedBlock();

	ListState list;
	list.ordered = ordered;
	list.tight = tight;
	list.nextNumber = ordered ? start : 1;
	fLists.push_back(list);
}


void
Builder::EnterBlock(MD_BLOCKTYPE type, void* detail)
{
	switch (type) {
		case MD_BLOCK_DOC:
			PushContainer(ContainerState::kRoot);
			break;

		case MD_BLOCK_QUOTE:
			BeginNestedBlock();
			fQuoteDepth++;
			// right after a list marker only this quote's "> " is missing
			if (!fAtLineStart && !fLineHasText)
				AppendWithStyle("> ", 2, CurrentStyle());
			PushContainer(ContainerState::kQuote);
			break;

		case MD_BLOCK_UL:
		{
			const MD_BLOCK_UL_DETAIL* ul
				= static_cast<const MD_BLOCK_UL_DETAIL*>(detail);
			EnterList(false, ul != NULL && ul->is_tight, 1);
			break;
		}

		case MD_BLOCK_OL:
		{
			const MD_BLOCK_OL_DETAIL* ol
				= static_cast<const MD_BLOCK_OL_DETAIL*>(detail);
			EnterList(true, ol != NULL && ol->is_tight,
				ol != NULL ? ol->start : 1);
			break;
		}

		case MD_BLOCK_LI:
		{
			if (fLists.empty())
				break;
			ListState& list = fLists.back();
			if (!list.tight && list.itemCount > 0)
				BlankLine();

			std::string marker;
			unsigned columns = 0;
			if (list.ordered) {
				char number[32];
				snprintf(number, sizeof(number), "%u. ", list.nextNumber++);
				marker = number;
				columns = static_cast<unsigned>(marker.size());
			} else {
				marker = "\xE2\x80\xA2 ";
				columns = 2;
			}

			const MD_BLOCK_LI_DETAIL* li
				= static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
			if (li != NULL && li->is_task) {
				bool checked = li->task_mark == 'x' || li->task_mark == 'X';
				marker += checked ? "[x] " : "[ ] ";
				columns += 4;
			}

			list.itemCount++;
			WriteMarker(marker);
			PushContainer(ContainerState::kItem, columns);
			break;
		}

		case MD_BLOCK_HR:
			BeginLeafBlock();
			EnsureLineStart();
			AppendWithStyle("----------------------------------------", 40,
				CurrentStyle());
			fLineHasText = true;
			break;

		case MD_BLOCK_H:
		{
			BeginLeafBlock();
			const MD_BLOCK_H_DETAIL* heading
				= static_cast<const MD_BLOCK_H_DETAIL*>(detail);
			fHeadingLevel = heading != NULL ? static_cast<int>(heading->level) : 1;
			break;
		}

		case MD_BLOCK_CODE:
			BeginLeafBlock();
			fInCodeBlock = true;
			break;

		case MD_BLOCK_HTML:
			BeginLeafBlock();
			break;

		case MD_BLOCK_P:
			BeginLeafBlock();
			break;

		case MD_BLOCK_TABLE:
			BeginLeafBlock();
			fInTable = true;
			fTableCellIndex = 0;
			fInTableHeader = false;
			break;

		case MD_BLOCK_TR:
			fTableCellIndex = 0;
			fInTableHeader = false;
			break;

		case MD_BLOCK_TH:
		case MD_BLOCK_TD:
			if (fTableCellIndex > 0) {
				EnsureLineStart();
				AppendWithStyle(" | ", 3, CurrentStyle());
				fLineHasText = true;
			}
			fTableCellIndex++;
			fInTableHeader = type == MD_BLOCK_TH;
			break;

		default:
			break;
	}
}


void
Builder::LeaveBlock(MD_BLOCKTYPE type, void* detail)
{
	(void)detail;
	switch (type) {
		case MD_BLOCK_DOC:
			if (!fContainers.empty())
				fContainers.pop_back();
			break;

		case MD_BLOCK_QUOTE:
			EnsureNewLine();
			if (fQuoteDepth > 0)
				fQuoteDepth--;
			if (!fContainers.empty()
				&& fContainers.back().kind == ContainerState::kQuote) {
				fContainers.pop_back();
			}
			break;

		case MD_BLOCK_UL:
		case MD_BLOCK_OL:
			if (!fLists.empty())
				fLists.pop_back();
			break;

		case MD_BLOCK_LI:
			EnsureNewLine();
			if (!fContainers.empty()
				&& fContainers.back().kind == ContainerState::kItem) {
				fContainers.pop_back();
			}
			break;

		case MD_BLOCK_HR:
		case MD_BLOCK_P:
			EnsureNewLine();
			break;

		case MD_BLOCK_H:
			EnsureNewLine();
			fHeadingLevel = 0;
			break;

		case MD_BLOCK_CODE:
			EnsureNewLine();
			fInCodeBlock = false;
			break;

		case MD_BLOCK_TABLE:
			EnsureNewLine();
			fInTable = false;
			fInTableHeader = false;
			fTableCellIndex = 0;
			break;

		case MD_BLOCK_TR:
			EnsureNewLine();
			fTableCellIndex = 0;
			fInTableHeader = false;
			break;

		case MD_BLOCK_TH:
		case MD_BLOCK_TD:
			fInTableHeader = false;
			break;

		default:
			break;
	}
}


void
Builder::EnterSpan(MD_SPANTYPE type, void* detail)
{
	switch (type) {
		case MD_SPAN_EM:
			fEmphasis++;
			break;

		case MD_SPAN_STRONG:
			fStrong++;
			break;

		case MD_SPAN_DEL:
			fStrike++;
			break;

		case MD_SPAN_CODE:
			fCode++;
			break;

		case MD_SPAN_A:
		{
			const MD_SPAN_A_DETAIL* linkDetail
				= static_cast<const MD_SPAN_A_DETAIL*>(detail);
			LinkState link;
			if (linkDetail != NULL)
				link.href = DecodeAttribute(linkDetail->href);

			EnsureLineStart();
			link.textStart = fDocument.text.size();
			fLinks.push_back(link);
			fLink++;
			break;
		}

		case MD_SPAN_IMG:
		{
			const MD_SPAN_IMG_DETAIL* imageDetail
				= static_cast<const MD_SPAN_IMG_DETAIL*>(detail);
			ImageState image;
			if (imageDetail != NULL)
				image.src = DecodeAttribute(imageDetail->src);

			EnsureLineStart();
			AppendWithStyle("[", 1, CurrentStyle());
			fLineHasText = true;
			image.altStart = fDocument.text.size();
			fImages.push_back(image);
			break;
		}

		default:
			break;
	}
}


void
Builder::LeaveSpan(MD_SPANTYPE type, void* detail)
{
	(void)detail;
	switch (type) {
		case MD_SPAN_EM:
			if (fEmphasis > 0)
				fEmphasis--;
			break;

		case MD_SPAN_STRONG:
			if (fStrong > 0)
				fStrong--;
			break;

		case MD_SPAN_DEL:
			if (fStrike > 0)
				fStrike--;
			break;

		case MD_SPAN_CODE:
			if (fCode > 0)
				fCode--;
			break;

		case MD_SPAN_A:
		{
			if (fLinks.empty())
				break;
			LinkState link = fLinks.back();
			fLinks.pop_back();
			if (fLink > 0)
				fLink--;

			std::string shown = fDocument.text.substr(link.textStart,
				fDocument.text.size() - link.textStart);
			if (shown.empty()) {
				if (!link.href.empty()) {
					AppendWithStyle(link.href, CurrentStyle());
					fLineHasText = true;
				}
				break;
			}

			bool same = link.href.empty() || shown == link.href
				|| link.href == "mailto:" + shown
				|| link.href == "http://" + shown;
			if (!same) {
				std::string suffix = " (" + link.href + ")";
				AppendWithStyle(suffix, CurrentStyle());
				fLineHasText = true;
			}
			break;
		}

		case MD_SPAN_IMG:
		{
			if (fImages.empty())
				break;
			ImageState image = fImages.back();
			fImages.pop_back();

			if (fDocument.text.size() == image.altStart && !image.src.empty()) {
				EnsureLineStart();
				AppendWithStyle(image.src, CurrentStyle());
			}
			AppendWithStyle("]", 1, CurrentStyle());
			fLineHasText = true;
			break;
		}

		default:
			break;
	}
}


void
Builder::Text(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size)
{
	switch (type) {
		case MD_TEXT_NULLCHAR:
			InlineText("\xEF\xBF\xBD", 3);
			break;

		case MD_TEXT_BR:
			if (fInTable)
				InlineText(" ", 1);
			else
				EnsureNewLine();
			break;

		case MD_TEXT_SOFTBR:
			InlineText(" ", 1);
			break;

		case MD_TEXT_ENTITY:
		{
			std::string decoded;
			AppendEntity(decoded, text, size);
			InlineText(decoded.data(), decoded.size());
			break;
		}

		case MD_TEXT_HTML:
			break;

		case MD_TEXT_CODE:
			if (fInCodeBlock)
				CodeText(text, size);
			else
				InlineText(text, size);
			break;

		case MD_TEXT_NORMAL:
		default:
			if (fInCodeBlock)
				CodeText(text, size);
			else
				InlineText(text, size);
			break;
	}
}


void
Builder::Finish()
{
	while (!fDocument.text.empty() && fDocument.text.back() == '\n')
		fDocument.text.pop_back();

	size_t size = fDocument.text.size();
	fDocument.runs.erase(
		std::remove_if(fDocument.runs.begin(), fDocument.runs.end(),
			[size](const Run& run) { return run.offset >= size; }),
		fDocument.runs.end());

	if (fDocument.text.empty()) {
		fDocument.runs.clear();
		return;
	}

	AppendWithStyle("\n", 1, Style());

	if (fDocument.runs.empty() || fDocument.runs[0].offset != 0) {
		Run run;
		run.offset = 0;
		run.style = Style();
		fDocument.runs.insert(fDocument.runs.begin(), run);
	}
}


int
OnEnterBlock(MD_BLOCKTYPE type, void* detail, void* userdata)
{
	try {
		static_cast<Builder*>(userdata)->EnterBlock(type, detail);
		return 0;
	} catch (...) {
		return 1;
	}
}


int
OnLeaveBlock(MD_BLOCKTYPE type, void* detail, void* userdata)
{
	try {
		static_cast<Builder*>(userdata)->LeaveBlock(type, detail);
		return 0;
	} catch (...) {
		return 1;
	}
}


int
OnEnterSpan(MD_SPANTYPE type, void* detail, void* userdata)
{
	try {
		static_cast<Builder*>(userdata)->EnterSpan(type, detail);
		return 0;
	} catch (...) {
		return 1;
	}
}


int
OnLeaveSpan(MD_SPANTYPE type, void* detail, void* userdata)
{
	try {
		static_cast<Builder*>(userdata)->LeaveSpan(type, detail);
		return 0;
	} catch (...) {
		return 1;
	}
}


int
OnText(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* userdata)
{
	try {
		static_cast<Builder*>(userdata)->Text(type, text, size);
		return 0;
	} catch (...) {
		return 1;
	}
}


MD_PARSER
MakeParser()
{
	MD_PARSER parser = {};
	parser.flags = kParserFlags;
	parser.enter_block = OnEnterBlock;
	parser.leave_block = OnLeaveBlock;
	parser.enter_span = OnEnterSpan;
	parser.leave_span = OnLeaveSpan;
	parser.text = OnText;
	return parser;
}


struct HtmlSink {
	std::string* html;
	bool failed;
	bool tooLarge;
};


void
AppendHtml(const MD_CHAR* text, MD_SIZE size, void* userdata)
{
	HtmlSink* sink = static_cast<HtmlSink*>(userdata);
	if (sink->failed)
		return;
	if (size > kMaxOutputSize - sink->html->size()) {
		sink->failed = sink->tooLarge = true;
		return;
	}
	try {
		sink->html->append(text, size);
	} catch (...) {
		sink->failed = true;
	}
}


// Replaces link and image targets that would run code or carry a document
// of their own in a browser (javascript:, vbscript:, data:) with "#". With
// raw HTML off, md4c writes every href and src itself, URL-escaped, so the
// attribute value ends at the next quote.
void
NeutralizeUrls(std::string& html)
{
	static const char* const kAttributes[] = { "<a href=\"", "<img src=\"" };
	static const char* const kSchemes[] = { "javascript", "vbscript", "data" };

	for (const char* attribute : kAttributes) {
		size_t length = strlen(attribute);
		size_t position = 0;
		// Copy instead of replacing in place, which moves the rest of the
		// document for every target.
		std::string result;
		size_t copied = 0;
		while ((position = html.find(attribute, position)) != std::string::npos) {
			size_t start = position + length;
			size_t end = html.find('"', start);
			if (end == std::string::npos)
				break;
			size_t colon = html.find_first_of(":\"", start);
			std::string scheme;
			if (colon < end) {
				for (size_t i = start; i < colon; i++)
					scheme.push_back(tolower((unsigned char)html[i]));
			}
			for (const char* blocked : kSchemes) {
				if (scheme == blocked) {
					result.append(html, copied, start - copied);
					result += '#';
					copied = end;
					break;
				}
			}
			position = end;
		}
		if (copied > 0) {
			result.append(html, copied, std::string::npos);
			html.swap(result);
		}
	}
}

} // namespace


bool
Render(const char* input, size_t size, Document& document, bool* tooLarge)
{
	if (tooLarge != NULL)
		*tooLarge = false;
	document.text.clear();
	document.runs.clear();

	if (input == NULL || size > std::numeric_limits<unsigned>::max())
		return false;

	if (size >= 3 && static_cast<unsigned char>(input[0]) == 0xEF
		&& static_cast<unsigned char>(input[1]) == 0xBB
		&& static_cast<unsigned char>(input[2]) == 0xBF) {
		input += 3;
		size -= 3;
	}

	MD_PARSER parser = MakeParser();
	Builder builder(document);
	int result = md_parse(input, static_cast<MD_SIZE>(size), &parser,
		&builder);
	if (result != 0) {
		if (tooLarge != NULL)
			*tooLarge = builder.TooLarge();
		document.text.clear();
		document.runs.clear();
		return false;
	}

	builder.Finish();
	return true;
}


bool
RenderHtml(const char* input, size_t size, std::string& html, bool* tooLarge)
{
	if (tooLarge != NULL)
		*tooLarge = false;
	html.clear();
	if (input == NULL || size > std::numeric_limits<unsigned>::max())
		return false;

	html = "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"utf-8\">\n"
		"</head>\n<body>\n";

	HtmlSink sink = { &html, false, false };
	int result = md_html(input, static_cast<MD_SIZE>(size), AppendHtml, &sink,
		kParserFlags, MD_HTML_FLAG_SKIP_UTF8_BOM);
	if (result != 0 || sink.failed) {
		if (tooLarge != NULL)
			*tooLarge = sink.tooLarge;
		html.clear();
		return false;
	}

	NeutralizeUrls(html);
	html += "</body>\n</html>\n";
	return true;
}


bool
LooksLikeText(const char* input, size_t size)
{
	if (input == NULL || size == 0)
		return false;
	if (size > kSniffLimit)
		size = kSniffLimit;

	const unsigned char* bytes = reinterpret_cast<const unsigned char*>(input);
	size_t i = 0;
	while (i < size) {
		unsigned char c = bytes[i];
		if (c == 0)
			return false;
		size_t length = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2
			: c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
		if (length == 0)
			return false;
		for (size_t k = 1; k < length; k++) {
			// a sequence cut off by the sniff limit still counts as text
			if (i + k == size)
				return true;
			if ((bytes[i + k] & 0xC0) != 0x80)
				return false;
		}
		i += length;
	}
	return true;
}


} // namespace MarkdownCore
