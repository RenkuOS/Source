/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "SVGCore.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <string>

static int sFailures = 0;


static void
Check(bool condition, const char* what)
{
	if (condition)
		return;
	sFailures++;
	fprintf(stderr, "FAIL: %s\n", what);
}


static SVGCore::Status
Render(const char* svg, SVGCore::Image& image, bool headerOnly = false)
{
	return SVGCore::Render(svg, strlen(svg), &image, headerOnly);
}


static void
CheckPixel(const SVGCore::Image& image, uint32_t x, uint32_t y, uint8_t blue,
	uint8_t green, uint8_t red, uint8_t alpha, const char* what)
{
	if (image.pixels == NULL || x >= image.width || y >= image.height) {
		Check(false, what);
		return;
	}
	const uint8_t* pixel = image.pixels + y * image.stride + x * 4;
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


static const char* kBasicSVG =
	"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"3\" "
	"viewBox=\"0 0 4 3\">"
	"<rect x=\"0\" y=\"0\" width=\"2\" height=\"3\" fill=\"#ff0000\"/>"
	"<rect x=\"2\" y=\"0\" width=\"2\" height=\"3\" fill=\"#00ff00\" "
	"fill-opacity=\"0.5\"/>"
	"</svg>";


static void
TestBasic()
{
	SVGCore::Image image;
	Check(Render(kBasicSVG, image) == SVGCore::kOk, "basic SVG renders");
	Check(image.width == 4 && image.height == 3 && image.stride == 16
		&& image.pixels != NULL, "basic dimensions");
	CheckPixel(image, 0, 0, 0x00, 0x00, 0xff, 0xff,
		"red pixel in B_RGBA32 byte order");
	CheckPixel(image, 2, 0, 0x00, 0xff, 0x00, 0x80,
		"half-transparent green keeps straight alpha");
}


static void
TestHeaderOnly()
{
	SVGCore::Image image;
	Check(Render(kBasicSVG, image, true) == SVGCore::kOk,
		"header-only render succeeds");
	Check(image.width == 4 && image.height == 3 && image.stride == 16
		&& image.pixels == NULL,
		"header-only reports dimensions without pixels");
}


static void
TestFractionalSize()
{
	const char* svg =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"2.5\" "
		"height=\"1.2\">"
		"<rect width=\"100%\" height=\"100%\" fill=\"#0000ff\"/>"
		"</svg>";
	SVGCore::Image image;
	Check(Render(svg, image) == SVGCore::kOk,
		"fractional SVG renders");
	Check(image.width == 3 && image.height == 2,
		"fractional dimensions round up");
	CheckPixel(image, 0, 0, 0xff, 0x00, 0x00, 0xff,
		"fractional SVG pixel");
}


static void
TestDocumentFeatures()
{
	const char* document =
		"<?xml version=\"1.0\"?>\n"
		"<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\" "
		"\"http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd\">\n"
		"<!-- a comment -->\n"
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"5\" height=\"5\">"
		"<style>rect { fill: #800080; }</style>"
		"<rect width=\"5\" height=\"5\"/>"
		"</svg>";
	SVGCore::Image image;
	Check(Render(document, image) == SVGCore::kOk,
		"XML declaration, DOCTYPE and CSS render");
	Check(image.width == 5 && image.height == 5,
		"document dimensions");
	CheckPixel(image, 2, 2, 0x80, 0x00, 0x80, 0xff, "CSS fill is purple");

	const char* viewBox =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 10 20\">"
		"<rect width=\"10\" height=\"20\" fill=\"#ff0000\"/>"
		"</svg>";
	SVGCore::Image viewBoxImage;
	Check(Render(viewBox, viewBoxImage) == SVGCore::kOk,
		"viewBox-only SVG renders");
	Check(viewBoxImage.width == 10 && viewBoxImage.height == 20,
		"viewBox-only SVG uses its content bounds");
	CheckPixel(viewBoxImage, 5, 10, 0x00, 0x00, 0xff, 0xff,
		"viewBox-only SVG pixel");
}


static void
TestImages()
{
	const char* external =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" height=\"10\">"
		"<rect width=\"10\" height=\"10\" fill=\"#ff0000\"/>"
		"<image href=\"/etc/passwd\" width=\"10\" height=\"10\"/>"
		"</svg>";
	SVGCore::Image image;
	Check(Render(external, image) == SVGCore::kOk,
		"external image reference is ignored");
	CheckPixel(image, 5, 5, 0x00, 0x00, 0xff, 0xff,
		"external image does not change pixels");

	const char* embedded =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" height=\"10\">"
		"<image width=\"10\" height=\"10\" "
		"href=\"data:image/svg+xml;base64,"
		"PHN2ZyB4bWxucz0iaHR0cDovL3d3dy53My5vcmcvMjAwMC9zdmciIHdpZHRoPSIxMCIg"
		"aGVpZ2h0PSIxMCI+PHJlY3Qgd2lkdGg9IjEwIiBoZWlnaHQ9IjEwIiBmaWxsPSJi"
		"bHVlIi8+PC9zdmc+\"/>"
		"</svg>";
	SVGCore::Image embeddedImage;
	Check(Render(embedded, embeddedImage) == SVGCore::kOk,
		"embedded SVG image renders");
	CheckPixel(embeddedImage, 5, 5, 0xff, 0x00, 0x00, 0xff,
		"embedded SVG image is blue");

	const char* text =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"50\" height=\"20\">"
		"<text x=\"1\" y=\"15\" font-size=\"14\" fill=\"black\">Hello</text>"
		"</svg>";
	SVGCore::Image textImage;
	Check(Render(text, textImage) == SVGCore::kOk,
		"text-only SVG renders without fonts");
	CheckPixel(textImage, 5, 5, 0x00, 0x00, 0x00, 0x00,
		"text is skipped without a font loader");
}


// Ten references to a group with ten references, eight levels deep: 100
// million shapes, unless something stops it.
static void
TestExpansion(const char* tag, const char* child, const char* use)
{
	std::string svg("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><defs>");
	char buffer[256];
	for (int level = 0; level < 9; level++) {
		snprintf(buffer, sizeof(buffer), "<%s id=\"a%d\">", tag, level);
		svg += buffer;
		for (int i = 0; i < 10; i++) {
			snprintf(buffer, sizeof(buffer), child, level - 1);
			svg += level == 0 ? "<rect width=\"9\" height=\"9\"/>" : buffer;
		}
		svg += std::string("</") + tag + ">";
	}
	snprintf(buffer, sizeof(buffer), use, 8);
	svg += std::string("</defs>") + buffer + "</svg>";

	SVGCore::Image image;
	Check(Render(svg.c_str(), image) == SVGCore::kTooLarge, tag);
	Check(Render(kBasicSVG, image) == SVGCore::kOk,
		"a normal SVG renders after an expansion was stopped");
}


static void
TestExpansions()
{
	const char* use = "<use href=\"#a%d\"/>";
	TestExpansion("g", use, use);
	const char* mask = "<rect width=\"9\" height=\"9\" mask=\"url(#a%d)\"/>";
	TestExpansion("mask", mask, mask);
	const char* clip
		= "<rect width=\"9\" height=\"9\" clip-path=\"url(#a%d)\"/>";
	TestExpansion("clipPath", clip, clip);

	// a pattern of tiny tiles on a large shape
	SVGCore::Image image;
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><pattern id=\"p\" width=\"0.001\" height=\"0.001\" "
		"patternUnits=\"userSpaceOnUse\"><rect width=\"1\" height=\"1\"/>"
		"</pattern><rect width=\"9000\" height=\"9000\" fill=\"url(#p)\"/>"
		"</svg>", image) == SVGCore::kTooLarge, "tiny pattern tiles");

	// These must end, whatever they draw.
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><path d=\"M0 0L9e12 9e12C9 9 8 8 9e12 0\" "
		"stroke=\"red\" stroke-dasharray=\"3 1\"/></svg>", image)
		== SVGCore::kOk, "a long path with short dashes");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><path d=\"M1 1Cnan 2 3 4 5 inf\" stroke=\"red\"/>"
		"</svg>", image) == SVGCore::kOk, "a curve with nan and inf");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><image width=\"9\" height=\"9\" "
		"href=\"data:image/svg+xml;base64,\xff\xfe\xfd\xfc\"/></svg>", image)
		== SVGCore::kOk, "invalid base64 data");
}


// Nodes are handled recursively. Tracker makes thumbnails in a thread with a
// stack of 256 kB, so the depth has to be bounded.
static void*
TestNesting(void*)
{
	const char* const kElements[][2] = {
		{"<g>", "</g>"},
		{"<svg>", "</svg>"},
		{"<clipPath id=\"a%d\"><rect width=\"9\" height=\"9\" "
			"clip-path=\"url(#a%d)\"/></clipPath>", ""},
		{"<mask id=\"a%d\"><rect width=\"9\" height=\"9\" "
			"mask=\"url(#a%d)\"/></mask>", ""},
		{"<g id=\"a%d\"><use href=\"#a%d\"/></g>", ""},
	};
	for (size_t i = 0; i < sizeof(kElements) / sizeof(kElements[0]); i++) {
		for (int depth = 20; depth <= 2000; depth *= 100) {
			std::string svg("<svg xmlns=\"http://www.w3.org/2000/svg\" "
				"width=\"9\" height=\"9\">");
			char buffer[256];
			for (int level = 0; level < depth; level++) {
				snprintf(buffer, sizeof(buffer), kElements[i][0], level,
					level + 1);
				svg += buffer;
			}
			svg += "<rect width=\"9\" height=\"9\" clip-path=\"url(#a0)\" "
				"mask=\"url(#a0)\"/>";
			for (int level = 0; level < depth; level++)
				svg += kElements[i][1];
			svg += "</svg>";

			SVGCore::Image image;
			Check(Render(svg.c_str(), image)
				== (depth == 20 ? SVGCore::kOk : SVGCore::kTooLarge),
				kElements[i][0]);
		}
	}
	return NULL;
}


static void
TestNestings()
{
	pthread_attr_t attributes;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, 256 * 1024);
	pthread_t thread;
	if (pthread_create(&thread, &attributes, TestNesting, NULL) == 0)
		pthread_join(thread, NULL);
	else
		Check(false, "a thread with a small stack");
	pthread_attr_destroy(&attributes);
}


// Each of these crashed or never ended.
static void
TestBrokenDocuments()
{
	SVGCore::Image image;
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><path d=\"M1 4A2713782426 2713782426 0 0 1 8 4\" "
		"stroke=\"#f00\" stroke-width=\"4\"/></svg>", image) == SVGCore::kOk,
		"an arc with a huge radius");
	CheckPixel(image, 4, 4, 0x00, 0x00, 0xff, 0xff, "the arc is a line");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><text><path d=\"M0 0L9 9\"><tspan>a</tspan></path>"
		"</text></svg>", image) == SVGCore::kOk, "a tspan inside a path");
	Render("<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"clip-path=\"url(#a)\"><clipPath id=\"a\"/></svg>", image);
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><path d=\"M1 1A5 14771012290 -4 0 1 0 0\" "
		"stroke=\"red\"/></svg>", image) == SVGCore::kOk,
		"a stroked curve far from the origin");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><circle cx=\"109944892400\" cy=\"642893657\" r=\"70\" "
		"stroke=\"red\" stroke-dasharray=\"10 20\"/></svg>", image)
		== SVGCore::kOk, "a dashed circle far from the origin");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" "
		"height=\"200\"><filter id=\"f\"><feGaussianBlur "
		"stdDeviation=\"1e8\"/></filter><rect width=\"99\" height=\"99\" "
		"filter=\"url(#f)\"/></svg>", image) == SVGCore::kOk,
		"a blur with a huge radius");
}


// Looking up each of these goes through a list of the others.
static void
TestReferences()
{
	const char* const kElements[] = {
		"<use href=\"#a%d\"/>",
		"<linearGradient id=\"a%d\"><stop offset=\"1\"/></linearGradient>"
			"<rect width=\"1\" height=\"1\" fill=\"url(#a%d)\"/>",
		"<style>.a%d{fill:red}</style><rect class=\"a%d\"/>",
		"<text><tspan>a</tspan><tspan>b</tspan></text>"
	};
	for (size_t i = 0; i < sizeof(kElements) / sizeof(kElements[0]); i++) {
		std::string svg("<svg xmlns=\"http://www.w3.org/2000/svg\" "
			"width=\"9\" height=\"9\">");
		char buffer[256];
		for (int j = 0; j < 40000; j++) {
			snprintf(buffer, sizeof(buffer), kElements[i], j, j);
			svg += buffer;
		}
		svg += "</svg>";
		SVGCore::Image image;
		Check(Render(svg.c_str(), image)
			== (i == 3 ? SVGCore::kOk : SVGCore::kTooLarge), kElements[i]);
	}
}


// Every character is a square half as wide as the font is high, bold ones are
// as high as the font. There is no "?".
class SquareFont : public SVGCore::FontSource {
public:
	virtual void GetHeight(const Font&, float* ascent, float* descent)
	{
		*ascent = 1;
		*descent = 0;
	}

	virtual bool GetGlyph(const Font& font, uint32_t code,
		SVGCore::Glyph* glyph)
	{
		fCalls++;
		if (code == '?' || code >= 0x20000)
			return false;
		fLast = font.families;
		fLast += font.italic ? "/italic" : "";
		const float height = font.weight >= 600 ? 1 : 0.5;
		glyph->advance = 0.5;
		if (code != ' ') {
			glyph->commands = "MLLLZ";
			glyph->points = { 0, 0, 0.5, 0, 0.5, -height, 0, -height };
		}
		return true;
	}

	std::string fLast;
	int fCalls = 0;
};


// Draws the text on 12 x 4 pixels, and compares what is covered: "#" is a
// character, one column for one pixel, in the rows 1 and 3.
static void
CheckText(const char* text, const char* upper, const char* lower,
	const char* font = NULL)
{
	std::string svg("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"12\" "
		"height=\"4\">");
	svg += std::string(text) + "</svg>";
	SVGCore::Image image;
	SquareFont fonts;
	SVGCore::Status status = SVGCore::Render(svg.c_str(), svg.size(), &image,
		false, &fonts);
	Check(status == SVGCore::kOk && image.width == 12, text);
	if (status != SVGCore::kOk)
		return;
	std::string rows[2];
	for (int i = 0; i < 2; i++) {
		for (int x = 0; x < 12; x++) {
			rows[i] += image.pixels[(i * 2 + 1) * image.stride + x * 4 + 3]
				> 127 ? '#' : '.';
		}
	}
	if (rows[0] != upper || rows[1] != lower
		|| (font != NULL && fonts.fLast != font)) {
		sFailures++;
		fprintf(stderr, "FAIL: %s: got %s %s %s\n", text, rows[0].c_str(),
			rows[1].c_str(), fonts.fLast.c_str());
	}
}


static void
TestText()
{
	const char* none = "............";
	CheckText("<text x='1' y='4' font-size='2'>a b</text>", none,
		".#.#........");
	CheckText("<text x='1' y='4' font-size='4'>a</text>", none,
		".##.........");
	CheckText("<text x='1' y='4' font-size='4' font-weight='bold'>a</text>",
		".##.........", ".##.........");

	// where the size can be
	CheckText("<g font-size='4'><text x='1' y='4'>a</text></g>", none,
		".##.........");
	CheckText("<text x='1' y='4' style='font-size:4px'>a</text>", none,
		".##.........");
	CheckText("<style>.b{font-size:4px;font-family:Mono}</style>"
		"<text class='b' x='1' y='4'>a</text>", none, ".##.........", "Mono");
	CheckText("<text x='1' y='4' style='font:italic 4px/2 Mono, serif'>a"
		"</text>", none, ".##.........", "Mono, serif/italic");
	CheckText("<g font-size='2'><text y='4' x='1em'><tspan font-size='200%'>a"
		"</tspan></text></g>", none, "..##........");

	// an anchor is that of all runs, up to the next position
	CheckText("<text x='6' y='4' font-size='2' text-anchor='middle'>ab</text>",
		none, ".....##.....");
	CheckText("<text x='12' y='4' font-size='2' text-anchor='end'>a"
		"<tspan>b</tspan><tspan>c</tspan></text>", none, ".........###");
	CheckText("<text x='6' y='4' font-size='2' text-anchor='end'>a"
		"<tspan x='10'>b</tspan></text>", none, ".....#...#..");
	CheckText("<text y='4' font-size='2' text-anchor='end'><tspan x='4'>"
		"<tspan>a</tspan>b</tspan><tspan x='9' dx='1'>c</tspan></text>", none,
		"..##.....#..");
	CheckText("<text x='1' y='2' font-size='2'>a<tspan x='3' dy='1em'>b"
		"</tspan></text>", ".#..........", "...#........");

	// spaces between runs stay, those at the ends go
	CheckText("<text x='1' y='4' font-size='2'>\n a <tspan>b</tspan> "
		"<tspan> c</tspan> </text>", none, ".#.#.#......");

	// characters by number, in UTF-8, missing, and broken ones
	CheckText("<text x='1' y='4' font-size='2'>&#x20ac;&#65;\xe2\x82\xac?b"
		"\xff</text>", none, ".####.......");
	CheckText("<text x='1' y='4' font-size='2' fill='none' stroke='red' "
		"stroke-width='1'>a</text>", none, "###.........");
	CheckText("<text x='2' y='4' font-size='8' fill='none' stroke='red' "
		"stroke-width='2'>a</text>", ".##..##.....", ".######.....");

	// a long text is refused
	std::string text("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
		"height=\"9\"><text>");
	text += std::string(2000000, 'a') + "</text></svg>";
	SVGCore::Image image;
	SquareFont fonts;
	Check(SVGCore::Render(text.c_str(), text.size(), &image, false, &fonts)
		== SVGCore::kTooLarge, "a text of two million characters");

	// many different characters, which the font has or not
	for (int i = 1; i <= 2; i++) {
		text = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
			"height=\"9\"><text>";
		for (int j = 0; j < 50000; j++)
			text += "&#" + std::to_string(i * 0x10000 + j) + ";";
		text += "</text></svg>";
		fonts.fCalls = 0;
		Check(SVGCore::Render(text.c_str(), text.size(), &image, false, &fonts)
			== SVGCore::kTooLarge && fonts.fCalls < 10000,
			"many different characters");
	}

	// one font for each text, and more texts than fit in 16 bits
	for (int i = 0; i < 2; i++) {
		text = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"9\" "
			"height=\"9\">";
		for (int j = 0; j < 70000; j++) {
			text += "<text font-family='f" + std::to_string(i == 0 ? j : 0)
				+ "'>a</text>";
		}
		text += "</svg>";
		Check(SVGCore::Render(text.c_str(), text.size(), &image, false, &fonts)
			== (i == 0 ? SVGCore::kTooLarge : SVGCore::kOk), "many fonts or texts");
	}
}


// The layers of groups and effects, and what is drawn, are limited, too.
static void
TestLayers()
{
	SVGCore::Image image;
	const char* blur = "<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"width=\"%d\" height=\"16\"><filter id=\"f\"><feGaussianBlur "
		"stdDeviation=\"2\"/></filter><g opacity=\"0.5\"><rect width=\"9\" "
		"height=\"9\"/><rect width=\"%d\" height=\"9\" "
		"filter=\"url(#f)\"/></g></svg>";
	char buffer[512];
	// A blur needs squares of the longest side. The size of the first two
	// does not fit in 32 bits, and the layer of the group is active when the
	// blur is refused.
	const int widths[] = { 65536, 32768, 20000, 1000 };
	for (int width : widths) {
		snprintf(buffer, sizeof(buffer), blur, width, width);
		Check(Render(buffer, image)
			== (width == 1000 ? SVGCore::kOk : SVGCore::kTooLarge),
			"a blur on a wide canvas");
	}

	std::string groups("<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"width=\"5000\" height=\"5000\">");
	for (int i = 0; i < 90; i++)
		groups += "<g opacity=\"0.9\"><rect width=\"9\" height=\"9\"/>";
	for (int i = 0; i < 90; i++)
		groups += "</g>";
	Check(Render((groups + "</svg>").c_str(), image) == SVGCore::kTooLarge,
		"nested groups on a large canvas");

	std::string shapes("<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"width=\"2000\" height=\"2000\">");
	for (int i = 0; i < 2200; i++)
		shapes += "<rect width=\"2000\" height=\"2000\"/>";
	Check(Render((shapes + "</svg>").c_str(), image) == SVGCore::kTooLarge,
		"more large shapes than can be drawn in time");
	Check(Render(kBasicSVG, image) == SVGCore::kOk,
		"a normal SVG renders after these");
}


static std::string
Repeat(const char* part, int count)
{
	std::string result;
	for (int i = 0; i < count; i++)
		result += part;
	return result;
}


// Each of these took minutes or gigabytes. Most of them are drawn now; those
// that share a large list between many elements are too large.
static void
TestLongLists()
{
	std::string classes;
	for (int i = 0; i < 150000; i++)
		classes += "a" + std::to_string(i) + " ";
	const std::string ones = Repeat("1 ", 200000);
	const std::string name(500000, 'a');
	const struct {
		const char* what;
		std::string body;
		SVGCore::Status status;
	} kDocuments[] = {
		{ "huge exponents",
			"<path d='M" + Repeat("1e4294967295 1 ", 100) + "'/>",
			SVGCore::kOk },
		{ "a style of semicolons",
			"<rect style='" + Repeat(";", 1000000) + "'/>", SVGCore::kOk },
		{ "a style of names",
			"<rect style='" + Repeat("a;", 500000) + "'/>", SVGCore::kOk },
		{ "lines far outside the picture",
			"<path d='M0 0" + Repeat("L900000 100L-900000 101", 20000) + "'/>",
			SVGCore::kOk },
		{ "curves far outside the picture",
			"<path stroke='red' d='M0 0" + Repeat("C900000 900000 -900000 "
				"900000 100 -900000", 5000) + "'/>", SVGCore::kOk },
		{ "many class names",
			"<style>.b{fill:red}</style><rect class='" + classes + "'/>",
			SVGCore::kTooLarge },
		{ "inherited dashes",
			"<g stroke-dasharray='" + ones + "'>" + Repeat("<rect/>", 30000)
				+ "</g>", SVGCore::kTooLarge },
		{ "dashes of a class",
			"<style>.a{stroke-dasharray:" + ones + "}</style>"
				+ Repeat("<rect class='a'/>", 20000), SVGCore::kTooLarge },
		{ "a gradient with many stops",
			"<linearGradient id='g'>" + Repeat("<stop offset='1'/>", 30000)
				+ "</linearGradient>" + Repeat("<rect fill='url(#g)' "
				"width='9' height='9'/>", 20000), SVGCore::kTooLarge },
		{ "an inherited name",
			"<g fill='url(#" + name + ")'>" + Repeat("<rect/>", 30000)
				+ "</g>", SVGCore::kTooLarge },
		{ "copies of a long text",
			"<text id='a'>" + name + "</text>"
				+ Repeat("<use href='#a'/>", 20000), SVGCore::kTooLarge },
		{ "a filter with many blurs",
			"<filter id='f'>" + Repeat("<feGaussianBlur stdDeviation='1'/>",
				20000) + "</filter>" + Repeat("<rect filter='url(#f)' "
				"width='9' height='9'/>", 20000), SVGCore::kTooLarge }
	};
	for (const auto& document : kDocuments) {
		SVGCore::Image image;
		Check(Render(("<svg xmlns='http://www.w3.org/2000/svg' width='200' "
				"height='200'>" + document.body + "</svg>").c_str(), image)
			== document.status, document.what);
	}

	// A map of 40 MB is large, but nothing in it is copied.
	const std::string path = "<path fill='none' d='M1 1"
		+ Repeat("L101.25 101.25L1.25 99.75", 4000) + "'/>";
	SVGCore::Image image;
	Check(Render(("<svg xmlns='http://www.w3.org/2000/svg' width='200' "
			"height='200'>" + Repeat(path.c_str(), 400) + "</svg>").c_str(),
			image) == SVGCore::kOk, "a large map");

	// Only the part of a shape inside the picture shows.
	Check(Render("<svg xmlns='http://www.w3.org/2000/svg' width='4' "
		"height='4'><path fill='#f00' d='M-90000 -90000L90000 -90000L90000 2"
		"L-90000 2z'/></svg>", image) == SVGCore::kOk,
		"a shape around the picture");
	CheckPixel(image, 3, 1, 0, 0, 255, 255, "inside the shape");
	CheckPixel(image, 0, 2, 0, 0, 0, 0, "outside the shape");
}


static void
TestInvalid()
{
	SVGCore::Image image;
	Check(SVGCore::Render(NULL, 0, &image) == SVGCore::kInvalidData,
		"null input is rejected");
	Check(SVGCore::Render(kBasicSVG, 0, &image) == SVGCore::kInvalidData,
		"empty input is rejected");
	Check(Render("hello world", image) == SVGCore::kInvalidData,
		"garbage is rejected");
	Check(Render("<html><body/></html>", image) == SVGCore::kInvalidData,
		"non-SVG XML is rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\"><defs/></svg>",
		image) == SVGCore::kInvalidData, "no size and no drawing is rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"0\" "
		"height=\"10\"><rect width=\"10\" height=\"10\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kInvalidData,
		"zero width is rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"-10\" "
		"height=\"-20\"><rect width=\"10\" height=\"20\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kInvalidData,
		"negative dimensions are rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"nan\" "
		"height=\"inf\"><rect width=\"10\" height=\"20\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kInvalidData,
		"non-finite dimensions are rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" "
		"width=\"100000000\" height=\"100000000\">"
		"<rect width=\"100000000\" height=\"100000000\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kTooLarge,
		"huge dimensions are rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"65537\" "
		"height=\"1\"><rect width=\"65537\" height=\"1\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kTooLarge,
		"a side above the limit is rejected");
	Check(Render("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8192\" "
		"height=\"8193\"><rect width=\"8192\" height=\"8193\" fill=\"red\"/>"
		"</svg>", image) == SVGCore::kTooLarge,
		"a pixel count above the limit is rejected");
	Check(SVGCore::Render(kBasicSVG,
		static_cast<size_t>(SVGCore::kMaxInputSize) + 1, &image)
		== SVGCore::kTooLarge, "an input above the size limit is rejected");
}


int
main()
{
	TestBasic();
	TestHeaderOnly();
	TestFractionalSize();
	TestDocumentFeatures();
	TestImages();
	TestExpansions();
	TestNestings();
	TestBrokenDocuments();
	TestReferences();
	TestText();
	TestLayers();
	TestLongLists();
	TestInvalid();

	if (sFailures == 0) {
		printf("core_test: all checks passed\n");
		return 0;
	}

	fprintf(stderr, "core_test: %d check(s) failed\n", sFailures);
	return 1;
}
