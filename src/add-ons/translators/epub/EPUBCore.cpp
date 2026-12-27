/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "EPUBCore.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <set>

#include <zlib.h>

#include "Entities.h"


namespace EPUBCore {

namespace {

const size_t kMaxFileSize = 16 * 1024 * 1024;
// less on 32 bit, where the memory of an application runs out sooner
const size_t kMaxTextSize = (sizeof(size_t) > 4 ? 64 : 16) * 1024 * 1024;
const size_t kMaxRuns = 65536;
// All that is read from the archive, packed and unpacked, so that a spine that
// names one document many times ends. Packed data can be much larger than what
// it holds.
const size_t kMaxTotalSize = 128 * 1024 * 1024;

const size_t kMaxPathLength = 1024;
const size_t kMaxMetadataSize = 1024;

const char* const kMimeType = "application/epub+zip";


uint32_t
Get16(const uint8_t* data)
{
	return data[0] | (data[1] << 8);
}


uint32_t
Get32(const uint8_t* data)
{
	return Get16(data) | (Get16(data + 2) << 16);
}


bool
IsSpace(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}


// string::compare() of gcc 2 does not find a part equal if more text follows.
bool
HasAt(const std::string& text, size_t position, const char* part)
{
	return strncmp(text.c_str() + position, part, strlen(part)) == 0;
}


// #pragma mark - ZIP


struct Entry {
	uint32_t	method;
	uint32_t	crc;
	uint32_t	compressedSize;
	uint32_t	size;
	uint32_t	offset;
	bool		encrypted;
};


class Zip {
public:
			bool				SetTo(const uint8_t* data, size_t size);
			Status				Read(const std::string& name,
									std::string& contents);
			bool				HasFile(const std::string& name) const
									{ return fEntries.count(name) != 0; }

private:
			const uint8_t*		fData;
			size_t				fSize;
			uint64_t			fTotal;
			std::map<std::string, Entry> fEntries;
};


bool
Zip::SetTo(const uint8_t* data, size_t size)
{
	fData = data;
	fSize = size;
	fTotal = 0;

	// The end record is followed by a comment of up to 64 kB.
	const size_t kEndSize = 22;
	if (size < kEndSize)
		return false;
	size_t end = size - kEndSize;
	size_t last = end > 0xffff ? end - 0xffff : 0;
	while (Get32(data + end) != 0x06054b50) {
		if (end == last)
			return false;
		end--;
	}

	// ZIP64 marks the fields with all bits set, which fails here.
	uint32_t count = Get16(data + end + 10);
	uint64_t offset = Get32(data + end + 16);
	for (uint32_t i = 0; i < count; i++) {
		if (offset + 46 > size)
			return false;
		const uint8_t* record = data + offset;
		uint32_t nameLength = Get16(record + 28);
		if (Get32(record) != 0x02014b50 || offset + 46 + nameLength > size)
			return false;

		Entry entry;
		entry.encrypted = (Get16(record + 8) & 1) != 0;
		entry.method = Get16(record + 10);
		entry.crc = Get32(record + 16);
		entry.compressedSize = Get32(record + 20);
		entry.size = Get32(record + 24);
		entry.offset = Get32(record + 42);
		fEntries[std::string((const char*)record + 46, nameLength)] = entry;

		offset += 46 + nameLength + Get16(record + 30) + Get16(record + 32);
	}
	return true;
}


Status
Zip::Read(const std::string& name, std::string& contents)
{
	fTotal += 1024;
	if (fTotal > kMaxTotalSize)
		return kTooLarge;
	std::map<std::string, Entry>::const_iterator found = fEntries.find(name);
	if (found == fEntries.end())
		return kInvalid;
	const Entry& entry = found->second;
	if (entry.encrypted)
		return kEncrypted;
	fTotal += (uint64_t)entry.compressedSize + entry.size;
	if (entry.size > kMaxFileSize || fTotal > kMaxTotalSize)
		return kTooLarge;

	if ((uint64_t)entry.offset + 30 > fSize)
		return kInvalid;
	const uint8_t* local = fData + entry.offset;
	uint64_t start = (uint64_t)entry.offset + 30 + Get16(local + 26)
		+ Get16(local + 28);
	if (Get32(local) != 0x04034b50 || start + entry.compressedSize > fSize)
		return kInvalid;

	contents.resize(entry.size);
	if (entry.size == 0)
		return kOk;

	if (entry.method == 0 && entry.compressedSize == entry.size)
		memcpy(&contents[0], fData + start, entry.size);
	else if (entry.method == Z_DEFLATED) {
		z_stream stream;
		memset(&stream, 0, sizeof(stream));
		stream.next_in = (Bytef*)(fData + start);
		stream.avail_in = entry.compressedSize;
		stream.next_out = (Bytef*)&contents[0];
		stream.avail_out = entry.size;
		// a negative window size means there is no zlib header
		if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
			return kInvalid;
		int result = inflate(&stream, Z_FINISH);
		inflateEnd(&stream);
		if (result != Z_STREAM_END || stream.avail_out != 0)
			return kInvalid;
	} else
		return kInvalid;

	return crc32(0, (const Bytef*)contents.data(), entry.size) == entry.crc
		? kOk : kInvalid;
}


// #pragma mark - text encoding


void
AppendCodePoint(std::string& text, uint32_t c)
{
	// BTextView ends the text at a zero.
	if (c == 0)
		c = 0xfffd;
	if (c < 0x80) {
		text += (char)c;
		return;
	}
	if (c < 0x800)
		text += (char)(0xc0 | (c >> 6));
	else {
		if (c < 0x10000)
			text += (char)(0xe0 | (c >> 12));
		else {
			text += (char)(0xf0 | (c >> 18));
			text += (char)(0x80 | ((c >> 12) & 0x3f));
		}
		text += (char)(0x80 | ((c >> 6) & 0x3f));
	}
	text += (char)(0x80 | (c & 0x3f));
}


// The length of the valid UTF-8 character at the position, or 0.
size_t
CharacterLength(const std::string& text, size_t position)
{
	uint8_t first = text[position];
	if (first < 0x80)
		return 1;
	size_t length = first >= 0xf0 ? 4 : first >= 0xe0 ? 3 : 2;
	if (first < 0xc2 || first > 0xf4 || position + length > text.size())
		return 0;
	for (size_t i = 1; i < length; i++) {
		if ((text[position + i] & 0xc0) != 0x80)
			return 0;
	}
	uint8_t second = text[position + 1];
	if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second > 0x9f)
		|| (first == 0xf0 && second < 0x90) || (first == 0xf4 && second > 0x8f))
		return 0;
	return length;
}


// EPUB allows UTF-8 and UTF-16. Any byte that is not valid UTF-8 is taken as
// Latin 1, which is what the files that break the rule usually have.
std::string
ToUTF8(const std::string& data)
{
	std::string text;
	uint8_t first = data.size() > 1 ? data[0] : 0;
	uint8_t second = data.size() > 1 ? data[1] : 0;
	bool bigEndian = (first == 0xfe && second == 0xff)
		|| (first == 0 && second == '<');
	bool littleEndian = (first == 0xff && second == 0xfe)
		|| (first == '<' && second == 0);

	if (!bigEndian && !littleEndian) {
		size_t i = HasAt(data, 0, "\xef\xbb\xbf") ? 3 : 0;
		while (i < data.size()) {
			size_t length = CharacterLength(data, i);
			if (length > 0 && data[i] != '\0')
				text.append(data, i, length);
			else {
				AppendCodePoint(text, (uint8_t)data[i]);
				length = 1;
			}
			i += length;
		}
		return text;
	}

	uint32_t high = 0;
	for (size_t i = first == 0 || second == 0 ? 0 : 2; i + 1 < data.size();
			i += 2) {
		uint32_t unit = bigEndian
			? ((uint8_t)data[i] << 8) | (uint8_t)data[i + 1]
			: (uint8_t)data[i] | ((uint8_t)data[i + 1] << 8);
		if (unit >= 0xd800 && unit < 0xdc00) {
			high = unit;
			continue;
		}
		if (unit >= 0xdc00 && unit < 0xe000) {
			unit = high != 0
				? 0x10000 + ((high - 0xd800) << 10) + (unit - 0xdc00) : 0xfffd;
		}
		high = 0;
		AppendCodePoint(text, unit);
	}
	return text;
}


// Decodes the entity at the position, which is an ampersand, and moves past
// it. Anything else stays as it is.
void
AppendEntity(const std::string& source, size_t& position, std::string& text)
{
	size_t end = position + 1;
	while (end < source.size() && end - position < 12 && source[end] != ';')
		end++;
	std::string name(source, position + 1, end - position - 1);
	uint32_t c = 0;
	if (end < source.size() && source[end] == ';' && !name.empty()) {
		if (name[0] == '#') {
			bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
			const char* digits = name.c_str() + (hex ? 2 : 1);
			// at most ten digits, so this fits
			unsigned long long value = 0;
			char extra;
			if (sscanf(digits, hex ? "%llx%c" : "%llu%c", &value, &extra) == 1
				&& value < 0x110000 && (value < 0xd800 || value > 0xdfff))
				c = (uint32_t)value;
		} else {
			size_t low = 0;
			size_t high = sizeof(kEntities) / sizeof(kEntities[0]);
			while (low < high) {
				size_t middle = (low + high) / 2;
				int order = strcmp(name.c_str(), kEntities[middle].name);
				if (order == 0) {
					c = kEntities[middle].codePoint;
					break;
				}
				if (order < 0)
					high = middle;
				else
					low = middle + 1;
			}
		}
	}
	if (c != 0) {
		AppendCodePoint(text, c);
		position = end + 1;
	} else
		text += source[position++];
}


std::string
DecodeEntities(const std::string& source)
{
	std::string text;
	for (size_t i = 0; i < source.size();) {
		if (source[i] == '&')
			AppendEntity(source, i, text);
		else
			text += source[i++];
	}
	return text;
}


// #pragma mark - markup


struct Tag {
	std::string	name;		// lower case, without the namespace prefix
	std::string	attributes;
	bool		opens;
	bool		closes;		// both for an empty element
};


void
MakeName(std::string& name)
{
	size_t colon = name.find(':');
	if (colon != std::string::npos)
		name.erase(0, colon + 1);
	for (size_t i = 0; i < name.size(); i++) {
		if (name[i] >= 'A' && name[i] <= 'Z')
			name[i] += 'a' - 'A';
	}
}


// Whether the '<' at the position starts markup. HTML may have others.
bool
IsMarkup(const std::string& source, size_t position)
{
	char c = position + 1 < source.size() ? source[position + 1] : 0;
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'
		|| c == '/' || c == '!' || c == '?';
}


// Parses the tag at the position, which is a '<', and moves past it. Returns
// false for a comment, a declaration, and the like.
bool
ParseTag(const std::string& source, size_t& position, Tag& tag)
{
	size_t i = position + 1;
	char first = i < source.size() ? source[i] : 0;
	if (first == '!' || first == '?') {
		const char* endMark = ">";
		if (HasAt(source, i, "!--")) {
			endMark = "-->";
			i += 3;
		} else if (HasAt(source, i, "![CDATA["))
			endMark = "]]>";
		else if (first == '!') {
			// a document type may hold declarations, which have a '>', too
			size_t bracket = source.find_first_of("[>", i);
			if (bracket != std::string::npos && source[bracket] == '[')
				i = std::min(source.find(']', bracket), source.size());
		}
		size_t end = source.find(endMark, i);
		position = end == std::string::npos
			? source.size() : end + strlen(endMark);
		return false;
	}

	tag.opens = first != '/';
	if (!tag.opens)
		i++;
	size_t start = i;
	while (i < source.size() && !IsSpace(source[i]) && source[i] != '>'
		&& source[i] != '/')
		i++;
	tag.name.assign(source, start, i - start);
	MakeName(tag.name);

	start = i;
	char quote = 0;
	for (; i < source.size() && (quote != 0 || source[i] != '>'); i++) {
		if (quote != 0) {
			if (source[i] == quote)
				quote = 0;
		} else if (source[i] == '"' || source[i] == '\'')
			quote = source[i];
	}
	tag.attributes.assign(source, start, i - start);
	tag.closes = !tag.opens || (i > start && source[i - 1] == '/');
	position = i < source.size() ? i + 1 : i;
	return true;
}


// Finds the next tag, skipping text.
bool
NextTag(const std::string& source, size_t& position, Tag& tag)
{
	while ((position = source.find('<', position)) != std::string::npos) {
		if (!IsMarkup(source, position))
			position++;
		else if (ParseTag(source, position, tag))
			return true;
	}
	return false;
}


std::string
Attribute(const Tag& tag, const char* wanted)
{
	const std::string& source = tag.attributes;
	size_t i = 0;
	while (i < source.size()) {
		while (i < source.size() && (IsSpace(source[i]) || source[i] == '/'))
			i++;
		size_t start = i;
		while (i < source.size() && !IsSpace(source[i]) && source[i] != '=')
			i++;
		std::string name(source, start, i - start);
		MakeName(name);
		while (i < source.size() && IsSpace(source[i]))
			i++;
		if (i >= source.size() || source[i] != '=')
			continue;
		i++;
		while (i < source.size() && IsSpace(source[i]))
			i++;
		if (i >= source.size() || (source[i] != '"' && source[i] != '\''))
			continue;
		size_t end = source.find(source[i], i + 1);
		if (end == std::string::npos)
			break;
		if (name == wanted)
			return DecodeEntities(source.substr(i + 1, end - i - 1));
		i = end + 1;
	}
	return std::string();
}


// The number before the one in the attribute, to count on from.
int
PreviousNumber(const Tag& tag, const char* attribute, int previous)
{
	std::string value = Attribute(tag, attribute);
	char* end;
	long number = strtol(value.c_str(), &end, 10);
	if (end == value.c_str() || number < -999999 || number > 999999)
		return previous;
	return number - 1;
}


// #pragma mark - text


class Writer {
public:
	Writer(std::string& text, std::vector<Run>& runs)
		:
		fText(text),
		fRuns(runs),
		fStyle(0),
		fHeading(0),
		fNewLines(0),
		fRowStart(0),
		fSpace(false),
		fAfterMarker(false)
	{
	}

	void SetStyle(int style, int heading)
	{
		fStyle = style;
		fHeading = heading;
	}

	// Ends the line, and leaves count - 1 empty ones. Breaks do not add up.
	void Break(int count)
	{
		// the first paragraph in a list item or a cell stays on its line
		if (fAfterMarker)
			return;
		if (count > fNewLines)
			fNewLines = count;
		fSpace = false;
	}

	void AddLineBreak()
	{
		fNewLines++;
		fSpace = false;
	}

	void Space()
	{
		fSpace = !fAfterMarker;
	}

	void WriteMarker(const std::string& marker)
	{
		// a list may start an item, which leaves the marker on its own line
		EndItem();
		Break(1);
		Write(marker.data(), marker.size());
		fAfterMarker = true;
	}

	void EndItem()
	{
		fAfterMarker = false;
	}

	void StartRow()
	{
		fRowStart = fText.size();
	}

	void StartCell(bool isFirst)
	{
		if (!isFirst) {
			DropRowBreak();
			Write("\t", 1);
		}
		fAfterMarker = true;
	}

	// Drops the break after the last paragraph of a cell.
	void DropRowBreak()
	{
		if (fText.size() > fRowStart) {
			fNewLines = 0;
			fSpace = false;
		}
	}

	bool IsFull() const
	{
		return fText.size() > kMaxTextSize;
	}

	void Write(const char* data, size_t length)
	{
		if (!fText.empty()) {
			if (fNewLines > 0)
				fText.append(fNewLines > 3 ? 3 : fNewLines, '\n');
			else if (fSpace)
				fText += ' ';
		}
		fNewLines = 0;
		fSpace = false;
		fAfterMarker = false;

		if (fRuns.empty() || (fRuns.size() < kMaxRuns
				&& (fRuns.back().style != fStyle
					|| fRuns.back().heading != fHeading))) {
			Run run = { fText.size(), fStyle, fHeading };
			// the rest of the text is plain
			if (fRuns.size() == kMaxRuns - 1)
				run.style = run.heading = 0;
			fRuns.push_back(run);
		}
		fText.append(data, length);
	}

private:
			std::string&		fText;
			std::vector<Run>&	fRuns;
			int					fStyle;
			int					fHeading;
			int					fNewLines;
			size_t				fRowStart;
			bool				fSpace;
			bool				fAfterMarker;
};


struct Element {
	const char*	name;
	int			style;
	int			breaks;
};

const Element kElements[] = {
	{ "address", 0, 1 }, { "article", 0, 2 }, { "aside", 0, 2 },
	{ "b", kBold, 0 }, { "blockquote", 0, 2 }, { "body", 0, 2 },
	{ "caption", 0, 1 }, { "center", 0, 1 }, { "code", kMonospace, 0 },
	{ "dd", 0, 1 }, { "del", kStrikeout, 0 }, { "details", 0, 2 },
	{ "dialog", 0, 2 }, { "div", 0, 1 }, { "dl", 0, 2 }, { "dt", 0, 1 },
	{ "em", kItalic, 0 }, { "fieldset", 0, 2 }, { "figcaption", 0, 1 },
	{ "figure", 0, 2 }, { "footer", 0, 2 }, { "form", 0, 1 },
	{ "h1", 0, 2 }, { "h2", 0, 2 }, { "h3", 0, 2 },
	{ "h4", 0, 2 }, { "h5", 0, 2 }, { "h6", 0, 2 }, { "header", 0, 2 },
	{ "hgroup", 0, 2 }, { "hr", 0, 2 }, { "i", kItalic, 0 },
	{ "ins", kUnderline, 0 }, { "kbd", kMonospace, 0 }, { "legend", 0, 1 },
	{ "li", 0, 1 }, { "main", 0, 2 }, { "nav", 0, 2 }, { "ol", 0, 1 },
	{ "p", 0, 2 }, { "pre", kMonospace, 2 }, { "s", kStrikeout, 0 },
	{ "samp", kMonospace, 0 }, { "section", 0, 2 },
	{ "strike", kStrikeout, 0 }, { "strong", kBold, 0 }, { "summary", 0, 1 },
	{ "table", 0, 2 },
	{ "tr", 0, 1 }, { "tt", kMonospace, 0 }, { "u", kUnderline, 0 },
	{ "ul", 0, 1 }
};


// Appends the text of an XHTML document.
void
WriteDocument(const std::string& source, Writer& writer)
{
	// how many elements that set each style are open
	int open[5] = { 0, 0, 0, 0, 0 };
	int heading = 0;
	int preformatted = 0;
	// the number of the last item, or kNoNumbers
	const int kNoNumbers = INT_MIN;
	std::vector<int> lists;
	bool firstCell = true;

	size_t position = 0;
	size_t cdataEnd = 0;
	while (position < source.size() && !writer.IsFull()) {
			// npos is past the end, too
		if (position == cdataEnd && cdataEnd > 0) {
			position += 3;
			cdataEnd = 0;
			continue;
		}
		if (cdataEnd == 0 && HasAt(source, position, "<![CDATA[")) {
			position += 9;
			cdataEnd = std::min(source.find("]]>", position), source.size());
			continue;
		}

		char c = source[position];
		if (c != '<' || cdataEnd > 0 || !IsMarkup(source, position)) {
			std::string text;
			if (cdataEnd > 0 && !IsSpace(c))
				text += source[position++];
			else if (c == '&')
				AppendEntity(source, position, text);
			else if (IsSpace(c)) {
				position++;
				if (preformatted == 0)
					writer.Space();
				else if (c == '\n')
					writer.AddLineBreak();
				else if (c != '\r')
					writer.Write(&c, 1);
				continue;
			} else {
				size_t end = position + 1;
				while (end < source.size() && source[end] != '<'
					&& source[end] != '&' && !IsSpace(source[end]))
					end++;
				text.assign(source, position, end - position);
				position = end;
			}
			writer.Write(text.data(), text.size());
			continue;
		}

		Tag tag;
		if (!ParseTag(source, position, tag))
			continue;
		const std::string& name = tag.name;

		if (tag.opens && !tag.closes && (name == "script" || name == "style"
				|| name == "title")) {
			// Skip to the end tag. These may hold a '<' that is not a tag.
			while ((position = source.find("</", position))
					!= std::string::npos) {
				size_t start = position + 2;
				size_t end = std::min(
					source.find_first_of("<>\"' \t\r\n", start), source.size());
				std::string endName(source, start, end - start);
				MakeName(endName);
				if (endName == name)
					break;
				position = end;
			}
			continue;
		}

		if (name == "br") {
			if (tag.opens)
				writer.AddLineBreak();
			continue;
		}
		if (name == "img" || name == "image") {
			std::string text = Attribute(tag, "alt");
			if (tag.opens && !text.empty()) {
				text = "[" + text + "]";
				writer.Write(text.data(), text.size());
			}
			continue;
		}
		if (name == "td" || name == "th") {
			if (tag.opens)
				writer.StartCell(firstCell);
			if (tag.closes)
				writer.EndItem();
			firstCell = false;
			continue;
		}
		if (name == "tr") {
			firstCell = true;
			writer.EndItem();
			if (tag.opens)
				writer.StartRow();
			else
				writer.DropRowBreak();
		}

		size_t index = 0;
		size_t count = sizeof(kElements) / sizeof(kElements[0]);
		while (index < count && name != kElements[index].name)
			index++;
		if (index == count)
			continue;
		const Element& element = kElements[index];

		// a list in a list item has no empty lines around it
		int breaks = element.breaks;
		if (name == "li" && tag.closes)
			writer.EndItem();
		if ((name == "ul" || name == "ol") && lists.size() < 2
			&& (tag.closes || lists.empty()))
			breaks = 2;
		if (breaks > 0)
			writer.Break(breaks);
		if (tag.opens && tag.closes)
			continue;

		int change = tag.opens ? 1 : -1;
		int style = 0;
		for (int i = 0; i < 5; i++) {
			if ((element.style & (1 << i)) != 0 && open[i] + change >= 0)
				open[i] += change;
			if (open[i] > 0)
				style |= 1 << i;
		}
		if (name.size() == 2 && name[0] == 'h' && name[1] != 'r')
			heading = tag.opens ? name[1] - '0' : 0;
		writer.SetStyle(style, heading);

		if (name == "pre" && preformatted + change >= 0)
			preformatted += change;
		else if (name == "ul" || name == "ol") {
			if (tag.opens)
				lists.push_back(name == "ol"
					? PreviousNumber(tag, "start", 0) : kNoNumbers);
			else if (!lists.empty())
				lists.pop_back();
		} else if (name == "li" && tag.opens) {
			size_t depth = lists.size() > 8 ? 8 : lists.size();
			std::string marker(depth > 1 ? (depth - 1) * 2 : 0, ' ');
			if (!lists.empty() && lists.back() != kNoNumbers) {
				lists.back() = PreviousNumber(tag, "value", lists.back());
				char number[16];
				snprintf(number, sizeof(number), "%d. ", ++lists.back());
				marker += number;
			} else
				marker += "\xe2\x80\xa2 ";
			writer.WriteMarker(marker);
		}
	}
	writer.SetStyle(0, 0);
	writer.EndItem();
	writer.Break(3);
}


// #pragma mark - package


// Resolves a link in a file of the given folder to a name in the archive.
std::string
ResolvePath(const std::string& folder, const std::string& link)
{
	std::string path;
	for (size_t i = 0; i < link.size() && link[i] != '#'; i++) {
		if (link[i] == '%' && i + 2 < link.size()
			&& isxdigit((uint8_t)link[i + 1])
			&& isxdigit((uint8_t)link[i + 2])) {
			path += (char)strtol(link.substr(i + 1, 2).c_str(), NULL, 16);
			i += 2;
		} else
			path += link[i];
	}
	path = folder + path;

	std::string result;
	for (size_t start = 0; start <= path.size();) {
		size_t end = path.find('/', start);
		if (end == std::string::npos)
			end = path.size();
		std::string part(path, start, end - start);
		start = end + 1;
		if (part == "..") {
			size_t slash = result.rfind('/');
			result.erase(slash == std::string::npos ? 0 : slash);
		} else if (!part.empty() && part != ".") {
			if (!result.empty())
				result += '/';
			result += part;
		}
	}
	return result;
}


// Adds the element whose start tag ends at the position.
void
AddMetadata(const std::string& source, size_t position, const Tag& tag,
	Metadata& metadata)
{
	bool isList = tag.name == "creator" || tag.name == "subject";
	bool isIdentifier = tag.name == "identifier";
	if (!isList && !isIdentifier && tag.name != "title"
		&& tag.name != "publisher" && tag.name != "language"
		&& tag.name != "date")
		return;
	// EPUB 2 can have the dates of several events.
	std::string event = Attribute(tag, "event");
	if (event == "modification")
		return;

	std::string raw = DecodeEntities(
		source.substr(position, source.find('<', position) - position));
	std::string value;
	for (size_t i = 0; i < raw.size() && value.size() <= kMaxMetadataSize;
			i++) {
		if (!IsSpace(raw[i]))
			value += raw[i];
		else if (!value.empty() && value[value.size() - 1] != ' ')
			value += ' ';
	}
	if (!value.empty() && value[value.size() - 1] == ' ')
		value.erase(value.size() - 1);

	std::string& target = metadata[tag.name];
	if (value.empty() || target.size() + value.size() > kMaxMetadataSize)
		return;
	if (target.empty() || event == "publication")
		target = value;
	else if (isList)
		target += ", " + value;
	else if (isIdentifier) {
		// of several identifiers, the ISBN is the useful one
		std::string scheme = Attribute(tag, "scheme") + value.substr(0, 9);
		if (scheme.find("ISBN") != std::string::npos
			|| scheme.find("isbn") != std::string::npos)
			target = value;
	}
}

}	// namespace


// #pragma mark -


// The first file must be "mimetype", stored, so the type is at a fixed place.
bool
IsEPUB(const uint8_t* data, size_t size)
{
	const size_t kNameOffset = 30;
	if (size < kNameOffset || Get32(data) != 0x04034b50 || Get16(data + 26) != 8)
		return false;
	size_t start = kNameOffset + 8 + Get16(data + 28);
	return start + strlen(kMimeType) <= size
		&& memcmp(data + kNameOffset, "mimetype", 8) == 0
		&& memcmp(data + start, kMimeType, strlen(kMimeType)) == 0;
}


Status
Read(const uint8_t* data, size_t size, std::string& text,
	std::vector<Run>& runs, Metadata& metadata)
{
	text.erase();
	runs.erase(runs.begin(), runs.end());
	metadata.clear();

	Zip zip;
	if (!IsEPUB(data, size) || !zip.SetTo(data, size))
		return kInvalid;

	std::string file;
	Status status = zip.Read("META-INF/container.xml", file);
	if (status != kOk)
		return status;
	file = ToUTF8(file);
	Tag tag;
	std::string package;
	for (size_t position = 0; package.empty() && NextTag(file, position, tag);) {
		if (tag.name == "rootfile")
			package = ResolvePath("", Attribute(tag, "full-path"));
	}

	// Copy protection leaves the names readable. Books may encrypt only their
	// fonts, so look at what is encrypted.
	std::set<std::string> encrypted;
	if (zip.HasFile("META-INF/encryption.xml")) {
		status = zip.Read("META-INF/encryption.xml", file);
		if (status != kOk)
			return status;
		file = ToUTF8(file);
		for (size_t position = 0; NextTag(file, position, tag);) {
			if (tag.name == "cipherreference")
				encrypted.insert(ResolvePath("", Attribute(tag, "uri")));
		}
	}

	if (package.size() > kMaxPathLength)
		return kInvalid;
	if (encrypted.count(package) != 0)
		return kEncrypted;
	status = zip.Read(package, file);
	if (status != kOk)
		return status;
	file = ToUTF8(file);

	size_t slash = package.rfind('/');
	std::string folder(package, 0, slash == std::string::npos ? 0 : slash + 1);
	std::map<std::string, std::string> items;
	std::vector<std::string> spine;
	for (size_t position = 0; NextTag(file, position, tag);) {
		if (tag.name == "item") {
			std::string type = Attribute(tag, "media-type");
			if (type == "application/xhtml+xml" || type == "text/html") {
				// The spine can name an item many times, so a link that is too
				// long to resolve each time counts as missing.
				std::string link = Attribute(tag, "href");
				items[Attribute(tag, "id")]
					= link.size() <= kMaxPathLength ? link : std::string();
			}
		} else if (tag.name == "itemref")
			spine.push_back(Attribute(tag, "idref"));
		else if (tag.opens && !tag.closes)
			AddMetadata(file, position, tag, metadata);
	}

	Writer writer(text, runs);
	bool hasDocuments = false;
	for (size_t i = 0; i < spine.size(); i++) {
		std::map<std::string, std::string>::const_iterator item
			= items.find(spine[i]);
		if (item == items.end())
			continue;
		std::string name = ResolvePath(folder, item->second);
		if (encrypted.count(name) != 0)
			return kEncrypted;
		status = zip.Read(name, file);
		if (status == kInvalid) {
			// the rest of the book can still be read
			file = "<p>[This part of the book is missing or damaged.]</p>";
		} else if (status != kOk)
			return status;
		else
			hasDocuments = true;
		WriteDocument(ToUTF8(file), writer);
		if (writer.IsFull())
			return kTooLarge;
	}
	if (text.empty() || !hasDocuments)
		return kInvalid;
	text += '\n';
	return kOk;
}

}	// namespace EPUBCore
