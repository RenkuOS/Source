/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "MarkdownCore.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <string>

using MarkdownCore::Color;
using MarkdownCore::Document;
using MarkdownCore::Run;
using MarkdownCore::Style;

static int sFailures = 0;

static std::string
Show(const std::string& text)
{
	std::string out;
	for (char c : text) {
		switch (c) {
			case '\n':
				out += "\\n";
				break;
			case '\r':
				out += "\\r";
				break;
			case '\t':
				out += "\\t";
				break;
			default:
				out.push_back(c);
				break;
		}
	}
	return out;
}

static void
Check(bool condition, const char* what)
{
	if (condition)
		return;
	sFailures++;
	fprintf(stderr, "FAIL: %s\n", what);
}

static void
CheckText(const Document& document, const std::string& expected,
	const char* what)
{
	if (document.text == expected)
		return;
	sFailures++;
	fprintf(stderr, "FAIL: %s\n  expected: \"%s\"\n  actual:   \"%s\"\n", what,
		Show(expected).c_str(), Show(document.text).c_str());
}

static const Style*
StyleAt(const Document& document, size_t offset)
{
	const Style* style = NULL;
	for (const Run& run : document.runs) {
		if (run.offset > offset)
			break;
		style = &run.style;
	}
	return style;
}

static const Style*
StyleOf(const Document& document, const std::string& needle, const char* what)
{
	size_t offset = document.text.find(needle);
	if (offset == std::string::npos) {
		sFailures++;
		fprintf(stderr, "FAIL: %s (text \"%s\" not found)\n", what,
			needle.c_str());
		return NULL;
	}
	return StyleAt(document, offset);
}

static void
CheckFlag(const Document& document, const std::string& needle,
	uint32_t flag, bool expected, const char* what)
{
	const Style* style = StyleOf(document, needle, what);
	if (style == NULL)
		return;
	bool set = (style->flags & flag) != 0;
	if (set == expected)
		return;
	sFailures++;
	fprintf(stderr, "FAIL: %s (flags 0x%x, flag 0x%x)\n", what, style->flags,
		flag);
}

static void
TestPlainAndParagraphs()
{
	Document document;
	Check(MarkdownCore::Render("Hello world.\n\nSecond paragraph.\n",
		strlen("Hello world.\n\nSecond paragraph.\n"), document),
		"plain render succeeds");
	CheckText(document, "Hello world.\n\nSecond paragraph.\n",
		"plain paragraphs");
	Check(!document.runs.empty() && document.runs[0].offset == 0,
		"first run starts at offset 0");
	Check(document.runs.size() == 1, "plain text uses one run");
	Check(document.runs[0].style.flags == 0, "plain text has no flags");

	const char* softbreak = "line one\nline two\n";
	Check(MarkdownCore::Render(softbreak, strlen(softbreak), document),
		"softbreak render succeeds");
	CheckText(document, "line one line two\n", "softbreak becomes space");

	Check(MarkdownCore::Render("", 0, document), "empty render succeeds");
	Check(document.text.empty() && document.runs.empty(),
		"empty document has no text or runs");
}

static void
TestFormatting()
{
	const char* input =
		"# Title\n\n"
		"Hello **bold** and *italic* and ~~gone~~ and `code`.\n\n"
		"- one\n- two\n  - nested\n- three\n\n"
		"3. three\n4. four\n\n"
		"> quoted **text**  \n> second line\n";
	const std::string bullet = "\xE2\x80\xA2 ";
	std::string expected = "Title\n\n"
		"Hello bold and italic and gone and code.\n\n"
		+ bullet + "one\n" + bullet + "two\n  " + bullet + "nested\n"
		+ bullet + "three\n\n"
		"3. three\n4. four\n\n"
		"> quoted text\n> second line\n";

	Document document;
	Check(MarkdownCore::Render(input, strlen(input), document),
		"formatting render succeeds");
	CheckText(document, expected, "headings, spans, lists and quote");

	const Style* title = StyleOf(document, "Title", "title style");
	if (title != NULL) {
		Check((title->flags & MarkdownCore::kStyleBold) != 0,
			"heading is bold");
		Check(fabsf(title->sizeFactor - 2.0f) < 0.001f,
			"level 1 heading is twice the size");
	}

	CheckFlag(document, "bold", MarkdownCore::kStyleBold, true, "strong");
	CheckFlag(document, "italic", MarkdownCore::kStyleItalic, true, "em");
	CheckFlag(document, "gone", MarkdownCore::kStyleStrikeout, true,
		"strikethrough");
	CheckFlag(document, "code", MarkdownCore::kStyleMonospace, true,
		"inline code");
	CheckFlag(document, "quoted", MarkdownCore::kStyleItalic, true,
		"blockquote is italic");
	CheckFlag(document, "text", MarkdownCore::kStyleBold, true,
		"strong inside quote");

	const char* tasks = "- [ ] todo\n- [x] done\n";
	Check(MarkdownCore::Render(tasks, strlen(tasks), document),
		"task list render succeeds");
	CheckText(document, bullet + "[ ] todo\n" + bullet + "[x] done\n",
		"task list markers");
}

static void
TestLinksAndImages()
{
	const char* input =
		"See [example](https://example.com) and <https://auto.example> and "
		"<me@example.com>.\n\n![alt](logo.png)\n\n![](photo.jpg)\n";
	const char* expected =
		"See example (https://example.com) and https://auto.example and "
		"me@example.com.\n\n[alt]\n\n[photo.jpg]\n";

	Document document;
	Check(MarkdownCore::Render(input, strlen(input), document),
		"link render succeeds");
	CheckText(document, expected, "links and images");

	const Style* link = StyleOf(document, "example", "link style");
	if (link != NULL) {
		Check((link->flags & MarkdownCore::kStyleUnderline) != 0,
			"link is underlined");
		Color expectedColor = { 0, 0, 204, 255 };
		Check(link->color.red == expectedColor.red
			&& link->color.green == expectedColor.green
			&& link->color.blue == expectedColor.blue
			&& link->color.alpha == expectedColor.alpha,
			"link has link color");
	}
}

static void
TestCodeBlocks()
{
	const char* input =
		"```c\n"
		"int main() {\n"
		"    return 0;\n"
		"}\n"
		"```\n\n"
		"    indented code\n";
	const char* expected =
		"int main() {\n    return 0;\n}\n\nindented code\n";

	Document document;
	Check(MarkdownCore::Render(input, strlen(input), document),
		"code block render succeeds");
	CheckText(document, expected, "fenced and indented code blocks");
	CheckFlag(document, "int main", MarkdownCore::kStyleMonospace, true,
		"code block is monospace");
	CheckFlag(document, "indented", MarkdownCore::kStyleMonospace, true,
		"indented code is monospace");
}

static void
TestTables()
{
	const char* input =
		"| Name | Value |\n"
		"| --- | ---: |\n"
		"| **a** | 1 |\n"
		"| b | 2 |\n";
	const char* expected = "Name | Value\na | 1\nb | 2\n";

	Document document;
	Check(MarkdownCore::Render(input, strlen(input), document),
		"table render succeeds");
	CheckText(document, expected, "table rows");
	CheckFlag(document, "Name", MarkdownCore::kStyleBold, true,
		"table header is bold");
	CheckFlag(document, "Name", MarkdownCore::kStyleMonospace, true,
		"table is monospace");
	CheckFlag(document, "a | 1", MarkdownCore::kStyleBold, true,
		"bold inside table cell");
	CheckFlag(document, "1", MarkdownCore::kStyleBold, false,
		"body table cell is not bold");
}

static void
TestOutputLimit()
{
	// a small document with short rows still renders
	std::string input;
	for (int i = 0; i < 32; i++)
		input += "|a";
	input += "|\n";
	for (int i = 0; i < 32; i++)
		input += "|-";
	input += "|\n";
	for (int i = 0; i < 1000; i++)
		input += "b\n";

	Document document;
	std::string html;
	Check(MarkdownCore::Render(input.data(), input.size(), document),
		"short table rows render to text");
	Check(MarkdownCore::RenderHtml(input.data(), input.size(), html),
		"short table rows render to HTML");

	// 3 MB that would become 144 MB of text and 500 MB of HTML
	for (int i = 0; i < 1500000; i++)
		input += "b\n";
	bool tooLarge = false;
	Check(!MarkdownCore::Render(input.data(), input.size(), document,
			&tooLarge)
		&& tooLarge && document.text.empty(), "too much text is refused");
	tooLarge = false;
	Check(!MarkdownCore::RenderHtml(input.data(), input.size(), html,
			&tooLarge)
		&& tooLarge && html.empty(), "too much HTML is refused");
}

static void
TestEntitiesAndBreaks()
{
	const char* input =
		"Tom &amp; Jerry &#65; &#x42; &unknown;\n\n"
		"line one\nline two\n\n"
		"line A  \nline B\n";
	const char* expected =
		"Tom & Jerry A B &unknown;\n\n"
		"line one line two\n\n"
		"line A\nline B\n";

	Document document;
	Check(MarkdownCore::Render(input, strlen(input), document),
		"entity render succeeds");
	CheckText(document, expected, "entities and breaks");

	std::string nullInput("a\0b\n", 4);
	Check(MarkdownCore::Render(nullInput.data(), nullInput.size(), document),
		"null character render succeeds");
	CheckText(document, std::string("a\xEF\xBF\xBD" "b\n"),
		"null character becomes replacement character");
}

static void
TestHtml()
{
	std::string html;
	const char* input = "# Title\n\nHello **bold** and *italic*.\n";
	Check(MarkdownCore::RenderHtml(input, strlen(input), html),
		"html render succeeds");
	Check(html.find("<!DOCTYPE html>") != std::string::npos,
		"html has doctype");
	Check(html.find("<meta charset=\"utf-8\">") != std::string::npos,
		"html declares UTF-8");
	Check(html.find("<h1>Title</h1>") != std::string::npos,
		"html has heading");
	Check(html.find("<strong>bold</strong>") != std::string::npos,
		"html has strong");
	Check(html.find("<em>italic</em>") != std::string::npos,
		"html has emphasis");
	Check(html.find("</body>") != std::string::npos, "html is closed");

	Check(MarkdownCore::RenderHtml("", 0, html), "empty html render succeeds");
	Check(html.find("<body>") != std::string::npos, "empty html has body");

	const char* bom = "\xEF\xBB\xBF# Hi\n";
	Document document;
	Check(MarkdownCore::Render(bom, strlen(bom), document),
		"BOM render succeeds");
	CheckText(document, "Hi\n", "BOM is stripped");

	Check(MarkdownCore::RenderHtml(bom, strlen(bom), html),
		"BOM html render succeeds");
	Check(html.find("<h1>Hi</h1>") != std::string::npos,
		"HTML skips BOM");
}

static Document
RenderText(const char* input)
{
	Document document;
	Check(MarkdownCore::Render(input, strlen(input), document),
		"render succeeds");
	return document;
}


// Quotes and list items inside each other: each line gets the prefixes of
// its containers in order, and a quote right after a list marker adds only
// its own "> ".
static void
TestNesting()
{
	const std::string bullet = "\xE2\x80\xA2 ";
	CheckText(RenderText("> - > text\n> - > more\n"),
		"> " + bullet + "> text\n> " + bullet + "> more\n",
		"quote in an item in a quote");
	CheckText(RenderText("- item\n\n  > quoted\n  > again\n"),
		bullet + "item\n\n  > quoted again\n", "quote in a loose item");
	CheckText(RenderText("- one\n  - two\n    > deep\n"),
		bullet + "one\n  " + bullet + "two\n    > deep\n",
		"quote after the text of a tight item");

	// md4c does not limit the nesting; the indentation of a line is capped
	std::string deep(100000, '>');
	deep += " x\n";
	// hard line breaks: every line of the paragraph is prefixed
	for (int i = 0; i < 1000; i++)
		deep += "y\\\n";
	Document document;
	Check(MarkdownCore::Render(deep.data(), deep.size(), document),
		"deep quotes render");
	Check(document.text.size() < 2 * deep.size(),
		"deep quotes do not multiply the output");
}


// Raw HTML is shown as text, and links that would run code in a browser
// lose their target.
static void
TestUnsafeHtml()
{
	const char* input = "<script>alert(1)</script>\n\nhi <b>x</b>\n";
	CheckText(RenderText(input), "<script>alert(1)</script>\n\nhi <b>x</b>\n",
		"raw HTML in text");
	std::string html;
	Check(MarkdownCore::RenderHtml(input, strlen(input), html),
		"raw HTML renders");
	Check(html.find("<script") == std::string::npos
		&& html.find("&lt;script&gt;") != std::string::npos
		&& html.find("<b>") == std::string::npos,
		"raw HTML is escaped in HTML");

	const char* links = "[a](javascript:alert(1)) [b](JavaScript:x) "
		"[c](data:text/html,x) ![d](data:image/png;base64,AA) "
		"<javascript:alert(2)> [f](vbscript:x) [e](https://example.org)\n";
	Check(MarkdownCore::RenderHtml(links, strlen(links), html),
		"links render");
	Check(html.find("href=\"javascript") == std::string::npos
		&& html.find("href=\"JavaScript") == std::string::npos
		&& html.find("href=\"data") == std::string::npos
		&& html.find("src=\"data") == std::string::npos
		&& html.find("href=\"vbscript") == std::string::npos,
		"script and data targets are removed");
	Check(html.find("<a href=\"https://example.org\">e</a>")
		!= std::string::npos, "other targets stay");
}


static void
TestText()
{
	struct Case {
		const char* input;
		size_t size;
		bool expected;
	};
	const Case cases[] = {
		{ "# Title\n\nSome **bold** text.\n", 0, true },
		{ "Hello world.\nJust plain prose here.\n", 0, true },
		{ "na\xC3\xAFve caf\xC3\xA9\n", 0, true },
		// a sequence cut off at the end of what was read
		{ "caf\xC3", 0, true },
		{ "", 0, false },
		{ "a\0b", 3, false },
		{ "\x89PNG\r\n", 0, false },
		{ "caf\xE9\n", 0, false }
	};

	for (const Case& test : cases) {
		size_t size = test.size != 0 ? test.size : strlen(test.input);
		bool actual = MarkdownCore::LooksLikeText(test.input, size);
		if (actual != test.expected) {
			sFailures++;
			fprintf(stderr, "FAIL: text \"%s\" expected %d, got %d\n",
				Show(test.input).c_str(), test.expected, actual);
		}
	}
}

int
main()
{
	TestPlainAndParagraphs();
	TestFormatting();
	TestLinksAndImages();
	TestCodeBlocks();
	TestTables();
	TestOutputLimit();
	TestEntitiesAndBreaks();
	TestHtml();
	TestNesting();
	TestUnsafeHtml();
	TestText();

	if (sFailures == 0) {
		printf("core_test: all checks passed\n");
		return 0;
	}

	fprintf(stderr, "core_test: %d check(s) failed\n", sFailures);
	return 1;
}
