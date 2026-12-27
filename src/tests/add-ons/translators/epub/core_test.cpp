/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Tests the EPUB reader with books made in memory. With a file name as its
// argument, it writes one of them there, to test the add-on with.

#include "EPUBCore.h"

#include <stdio.h>
#include <string.h>

#include <zlib.h>


using std::string;


static int sFailures = 0;


static void
Check(bool condition, const char* what)
{
	if (!condition) {
		printf("FAIL %s\n", what);
		sFailures++;
	}
}


class Archive {
public:
	Archive()
		:
		fCount(0)
	{
	}

	void Add(const char* name, const string& contents, bool deflated = true)
	{
		string stored(contents);
		if (deflated) {
			stored.resize(contents.size() + contents.size() / 100 + 100);
			z_stream stream;
			memset(&stream, 0, sizeof(stream));
			deflateInit2(&stream, 9, Z_DEFLATED, -MAX_WBITS, 8,
				Z_DEFAULT_STRATEGY);
			stream.next_in = (Bytef*)contents.data();
			stream.avail_in = contents.size();
			stream.next_out = (Bytef*)&stored[0];
			stream.avail_out = stored.size();
			deflate(&stream, Z_FINISH);
			stored.resize(stream.total_out);
			deflateEnd(&stream);
		}
		Add(name, contents, stored, deflated);
	}

	void Add(const char* name, const string& contents, const string& stored,
		bool deflated = true)
	{
		string fields;
		Append(fields, 20, 2);
		Append(fields, 0, 2);
		Append(fields, deflated ? 8 : 0, 2);
		Append(fields, 0, 4);
		Append(fields, crc32(0, (const Bytef*)contents.data(),
			contents.size()), 4);
		Append(fields, stored.size(), 4);
		Append(fields, contents.size(), 4);
		Append(fields, strlen(name), 2);
		Append(fields, 0, 2);

		fDirectory += string("PK\1\2\24\0", 6) + fields + string(10, '\0');
		Append(fDirectory, fData.size(), 4);
		fDirectory += name;
		fData += "PK\3\4" + fields + name + stored;
		fCount++;
	}

	string Data() const
	{
		string end("PK\5\6\0\0\0\0", 8);
		Append(end, fCount, 2);
		Append(end, fCount, 2);
		Append(end, fDirectory.size(), 4);
		Append(end, fData.size(), 4);
		Append(end, 0, 2);
		return fData + fDirectory + end;
	}

private:
	static void Append(string& data, unsigned long value, int size)
	{
		for (; size > 0; size--, value >>= 8)
			data += (char)(value & 0xff);
	}

	string	fData;
	string	fDirectory;
	int		fCount;
};


static string
MakeBook(const string& body, const char* encryption = NULL,
	const string& spine = "<itemref idref='a'/><itemref idref='b'/>",
	const string& folder = "OPS")
{
	Archive archive;
	archive.Add("mimetype", "application/epub+zip", false);
	archive.Add("META-INF/container.xml", "<container><rootfiles>"
		"<rootfile full-path=\"" + folder
		+ "/book.opf\"/></rootfiles></container>");
	if (encryption != NULL) {
		archive.Add("META-INF/encryption.xml", string("<e:EncryptedData>"
			"<e:CipherReference URI='") + encryption + "'/></e:EncryptedData>");
	}
	archive.Add((folder + "/book.opf").c_str(), "<opf:package><opf:metadata>"
		"<dc:title id='t'>\n The  Caf&eacute;\n</dc:title><dc:title>No</dc:title>"
		"<dc:creator>A. One</dc:creator><dc:creator>B. Two</dc:creator>"
		"<dc:subject>Coffee</dc:subject><dc:language>en</dc:language>"
		"<dc:publisher/><dc:identifier>urn:uuid:1</dc:identifier>"
		"<dc:identifier opf:scheme='ISBN'>9780000000002</dc:identifier>"
		"<dc:date>" + string(2000, '1') + "</dc:date>"
		"<dc:date opf:event='modification'>2020</dc:date>"
		"<dc:date opf:event='publication'>1999</dc:date>"
		"</opf:metadata><opf:manifest>"
		"<opf:item id='a' href='text/one%20a.xhtml' "
			"media-type='application/xhtml+xml'/>"
		"<opf:item media-type='application/xhtml+xml' href='./x/../b% c.xhtml' "
			"id='b'/>"
		"</opf:manifest><opf:spine>" + spine
		+ "</opf:spine></opf:package>");
	archive.Add("OPS/text/one a.xhtml", body);
	archive.Add("OPS/b% c.xhtml", "<html><body><p>End</p></body></html>", false);
	return archive.Data();
}


static EPUBCore::Metadata sMetadata;


static EPUBCore::Status
Read(const string& book, string& text, std::vector<EPUBCore::Run>& runs)
{
	return EPUBCore::Read((const uint8_t*)book.data(), book.size(), text, runs,
		sMetadata);
}


static void
CheckText(const string& body, const char* expected, const char* what)
{
	string text;
	std::vector<EPUBCore::Run> runs;
	EPUBCore::Status status = Read(MakeBook(body), text, runs);
	string all = string(expected) + "\n\n\nEnd\n";
	if (status == EPUBCore::kOk && text == all)
		return;
	printf("FAIL %s: status %d, got:\n%s\nexpected:\n%s\n", what, status,
		text.c_str(), all.c_str());
	sFailures++;
}


static void
TestText()
{
	CheckText("<?xml version='1.0'?><!DOCTYPE html><html><head><title>No</title>"
		"</head><body><!-- <p>no</p> --><h1>One</h1>\n<p>a  <b>b</b>\nc</p>"
		"<p>d<br/>e<br/><br/>f</p></body></html>",
		"One\n\na b c\n\nd\ne\n\nf", "paragraphs");
	CheckText("<p>&eacute;&#233;&#xe9;&amp;&bogus;&#0; & &mdash;</p>",
		"\xc3\xa9\xc3\xa9\xc3\xa9&&bogus;&#0; & \xe2\x80\x94", "entities");
	CheckText("<ul><li>a</li><li><p>b</p><ol><li>c</li><li>d</li></ol></li>"
		"</ul><p>e</p>",
		"\xe2\x80\xa2 a\n\xe2\x80\xa2 b\n\n  1. c\n  2. d\n\ne", "lists");
	CheckText("<ul><li>a</li><li></li></ul><p>b</p>",
		"\xe2\x80\xa2 a\n\xe2\x80\xa2 \n\nb", "a list item without text");
	CheckText("<!DOCTYPE html [ <!ENTITY a \"b\"> ]><p>c</p>", "c",
		"a document type with declarations");
	CheckText("<?a [?><p>b</p><script>c = '</' + d + \"</i\";</script>e<p>f]</p>",
		"b\n\ne\n\nf]", "an instruction and a script");
	CheckText("<p>a <![CDATA[<b> &amp; c]]><![CDATA[]]><i>d</i></p>",
		"a <b> &amp; cd", "CDATA");
	CheckText("<table><tr><td>a</td><td>b</td></tr><tr><td/><td>d</td></tr>"
		"</table>", "a\tb\n\td", "table");
	CheckText("<p>x</p><table><tr>\n<td><p>a</p></td>\n<td><p>b</p></td></tr>\n"
		"<tr><td></td><td>\n<p>c</p><p>d</p></td></tr></table><p>e</p>",
		"x\n\na\tb\n\tc\n\nd\n\ne", "paragraphs in cells");
	CheckText("<ol start='11'><li>a</li><li>b</li><li value='0'>c</li></ol>"
		"<ol start='99999999999'><li>d</li></ol><ol start='e'><li>f</li></ol>",
		"11. a\n12. b\n0. c\n\n1. d\n\n1. f", "list numbers");
	CheckText("<html><head><title>t</title><style>s</style><body><p>a</p>",
		"a", "a head without an end tag");
	CheckText("<p>a<br></br>b</p>", "a\nb", "a line break with an end tag");
	CheckText("a<center>b</center>c<details><summary>d</summary>e</details>f",
		"a\nb\nc\n\nd\ne\n\nf", "more blocks");
	CheckText("<p>5 < 6, don't <3 <b>b</b><</p>", "5 < 6, don't <3 b<",
		"a '<' that is not a tag");
	CheckText("<pre>a\n  b\n\nc</pre>", "a\n  b\n\nc", "preformatted text");
	CheckText("<script>if (a<b) no();</script><p>x<svg:svg><svg:title>no"
		"</svg:title></svg:svg>y</p><img alt='cat'/>", "xy\n\n[cat]",
		"skipped elements");
	CheckText("<table><tr><td>a<a href='#n'>1</a></td></tr></table>"
		"<aside id='n' epub:type='footnote'><p>1 note</p></aside>",
		"a1\n\n1 note", "footnotes stay in the text");
	CheckText("<p>caf\xe9 \xc3\xa9</p>", "caf\xc3\xa9 \xc3\xa9",
		"bytes that are not UTF-8");

	CheckText("\xef\xbb\xbf<p>a</p>", "a", "UTF-8 with a byte order mark");

	CheckText(string("<p>a\0b</p>", 10), "a\xef\xbf\xbd" "b", "a zero byte");
	CheckText(string("\xff\xfe<\0p\0>\0a\0\0\0b\0", 14), "a\xef\xbf\xbd" "b",
		"a zero in UTF-16");

	const char kUTF16[] = "\xff\xfe<\0p\0>\0\xe9\0\x3d\xd8\x00\xde<\0/\0p\0>\0";
	CheckText(string(kUTF16, sizeof(kUTF16) - 1),
		"\xc3\xa9\xf0\x9f\x98\x80", "UTF-16");
}


static void
TestRuns()
{
	string text;
	std::vector<EPUBCore::Run> runs;
	Check(Read(MakeBook("<h2>T</h2><p>a<b>b<i>c</i></b></b>d<code>e</code></p>"),
		text, runs) == EPUBCore::kOk, "styles");
	struct {
		char	text;
		int		style;
		int		heading;
	} expected[] = {
		{ 'T', 0, 2 }, { 'a', 0, 0 }, { 'b', EPUBCore::kBold, 0 },
		{ 'c', EPUBCore::kBold | EPUBCore::kItalic, 0 }, { 'd', 0, 0 },
		{ 'e', EPUBCore::kMonospace, 0 }, { 'E', 0, 0 }
	};
	size_t count = sizeof(expected) / sizeof(expected[0]);
	Check(runs.size() == count, "number of runs");
	for (size_t i = 0; i < count && i < runs.size(); i++) {
		Check(text[runs[i].offset] == expected[i].text
			&& runs[i].style == expected[i].style
			&& runs[i].heading == expected[i].heading, "run");
	}

	string many;
	for (int i = 0; i < 40000; i++)
		many += "a<b>b</b>";
	Check(Read(MakeBook("<p>" + many + "</p>"), text, runs) == EPUBCore::kOk
		&& runs.size() == 65536 && runs.back().style == 0
		&& runs[1].style == EPUBCore::kBold,
		"the text after the last run is plain");
}


static void
TestMetadata()
{
	string text;
	std::vector<EPUBCore::Run> runs;
	// also for a book that cannot be read
	Check(Read(MakeBook("<p>x</p>", "OPS/b% c.xhtml"), text, runs)
		== EPUBCore::kEncrypted, "metadata of an encrypted book");
	Check(sMetadata["title"] == "The Caf\xc3\xa9", "title");
	Check(sMetadata["creator"] == "A. One, B. Two", "creators");
	Check(sMetadata["subject"] == "Coffee", "subject");
	Check(sMetadata["language"] == "en", "language");
	Check(sMetadata["publisher"].empty(), "empty publisher");
	Check(sMetadata["identifier"] == "9780000000002", "ISBN");
	Check(sMetadata["date"] == "1999", "publication date");
}


static void
TestInvalid()
{
	string text;
	std::vector<EPUBCore::Run> runs;
	Check(Read("", text, runs) == EPUBCore::kInvalid, "empty file");

	Archive other;
	other.Add("mimetype", "application/vnd.oasis.opendocument.text", false);
	Check(Read(other.Data(), text, runs) == EPUBCore::kInvalid,
		"another ZIP format");

	Check(Read(MakeBook("<p>x</p>", "OPS/b% c.xhtml"), text, runs)
		== EPUBCore::kEncrypted, "encrypted text");
	Check(Read(MakeBook("<p>x</p>", "OPS/font.otf"), text, runs)
		== EPUBCore::kOk, "encrypted font");

	// all of these must end, without a crash
	string book = MakeBook("<p>x&amp;<b>y</b></p>");
	for (size_t i = 0; i < book.size(); i++) {
		Check(Read(book.substr(0, i), text, runs) != EPUBCore::kOk,
			"cut off file");
		string damaged(book);
		damaged[i] = ~damaged[i];
		Read(damaged, text, runs);
	}

	string spine;
	for (int i = 0; i < 200000; i++)
		spine += "<itemref idref='a'/>";
	Check(Read(MakeBook("<p></p>", NULL, spine), text, runs)
		== EPUBCore::kTooLarge, "a document named many times");

	// a document of one byte in 1 MB of blocks without data, named 1000 times
	string packed;
	for (int i = 0; i < 200000; i++)
		packed.append("\0\0\0\xff\xff", 5);
	packed.append("\1\1\0\xfe\xffx", 6);
	Archive slow;
	slow.Add("mimetype", "application/epub+zip", false);
	slow.Add("META-INF/container.xml", "<rootfile full-path='b.opf'/>");
	slow.Add("b.opf", "<item id='a' href='a' media-type='text/html'/>"
		+ spine.substr(0, 20 * 1000));
	slow.Add("a", "x", packed);
	Check(Read(slow.Data(), text, runs) == EPUBCore::kTooLarge,
		"a document that is slow to unpack");

	Check(Read(MakeBook("<p>x</p>", NULL, "", string(2000, 'x')), text, runs)
		== EPUBCore::kInvalid, "a long package path");
	Check(Read(MakeBook("<p>x</p>", NULL, "<itemref idref='a'/>", "OPT"), text,
		runs) == EPUBCore::kInvalid, "a book without any of its documents");
	Archive missing;
	missing.Add("mimetype", "application/epub+zip", false);
	missing.Add("META-INF/container.xml", "<rootfile full-path='b.opf'/>");
	missing.Add("b.opf", "<dc:date opf:event='modification'>2020</dc:date>"
		"<dc:date opf:event='creation'>1998</dc:date>"
		"<item id='a' media-type='text/html' href='"
		+ string(1000000, 'x') + "'/>" + spine);
	Check(Read(missing.Data(), text, runs) == EPUBCore::kTooLarge,
		"a missing document named many times");
	Check(sMetadata["date"] == "1998", "a date of another event");

	string protectedBook = MakeBook("<p>x</p>", "OPS/b% c.xhtml");
	protectedBook[protectedBook.find("encryption.xml") + 20] ^= 0x55;
	Check(Read(protectedBook, text, runs) == EPUBCore::kInvalid,
		"a damaged list of what is encrypted");

	string damagedBook = MakeBook("<p>x</p>");
	damagedBook[damagedBook.find("End")] = 'e';
	Check(Read(damagedBook, text, runs) == EPUBCore::kOk
		&& text == "x\n\n\n[This part of the book is missing or damaged.]\n",
		"a damaged document");

	string nested;
	for (int i = 0; i < 100000; i++)
		nested += "<aside id='a' epub:type='footnote'><table><tr><td><ol><li>";
	Check(Read(MakeBook(nested), text, runs) == EPUBCore::kOk,
		"deeply nested elements");
	Check(Read(MakeBook(string(17 * 1024 * 1024, 'x')), text, runs)
		== EPUBCore::kTooLarge, "a document that is too large");
	spine.erase();
	for (int i = 0; i < 9; i++)
		spine += "<itemref idref='a'/>";
	Check(Read(MakeBook(string(8 * 1024 * 1024, 'x'), NULL, spine), text, runs)
		== EPUBCore::kTooLarge, "too much text");
}


int
main(int argc, char** argv)
{
	if (argc > 1) {
		string book = MakeBook("<h1>Title</h1><p>caf&eacute; <b>bold</b></p>");
		FILE* file = fopen(argv[1], "wb");
		if (file == NULL
			|| fwrite(book.data(), 1, book.size(), file) != book.size())
			return 1;
		return fclose(file) == 0 ? 0 : 1;
	}

	TestText();
	TestRuns();
	TestMetadata();
	TestInvalid();
	if (sFailures == 0)
		printf("epub_core_test: all checks passed\n");
	return sFailures == 0 ? 0 : 1;
}
