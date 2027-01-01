/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Saves plain text as RTF with the installed translator and reads it back. The
// text must stay the same.


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <DataIO.h>
#include <String.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>


static const uint32 kRTFFormat = 'RTF ';

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


static void
test_data(const char* name, const void* data, size_t size, const BString& text)
{
	printf("%s\n", name);

	BMallocIO source;
	source.Write(data, size);
	source.Seek(0, SEEK_SET);

	// The translator must not read more than the text. Leave something behind
	// that would show up, as the next allocation of this size likely gets the
	// same memory.
	char* junk = (char*)malloc(size + 1);
	if (junk != NULL) {
		memset(junk, 'X', size + 1);
		free(junk);
	}

	BTranslatorRoster* roster = BTranslatorRoster::Default();
	BMallocIO rtf;
	status_t status = roster->Translate(&source, NULL, NULL, &rtf, kRTFFormat);
	check(status == B_OK, "write");
	if (status != B_OK)
		return;

	rtf.Seek(0, SEEK_SET);
	BMallocIO output;
	status = roster->Translate(&rtf, NULL, NULL, &output, B_TRANSLATOR_TEXT);
	check(status == B_OK, "read");
	if (status != B_OK)
		return;

	bool same = output.BufferLength() == (size_t)text.Length()
		&& memcmp(output.Buffer(), text.String(), text.Length()) == 0;
	check(same, "the text is the same");
	if (!same && text.Length() < 100) {
		printf("  expected \"%s\"\n  got      \"%.*s\"\n", text.String(),
			(int)output.BufferLength(), (const char*)output.Buffer());
	}
}


static void
test_text(const char* name, const BString& text)
{
	test_data(name, text.String(), text.Length(), text);
}


int
main()
{
	BApplication app("application/x-vnd.Renku-RTFTranslatorTest");

	test_text("one line", "one line");
	test_text("16 characters", "0123456789abcdef");
	test_text("line breaks", "first\nsecond\n\nfourth\n");
	test_text("spaces", "  two before\ntwo behind  \n 1 digit");
	test_text("special characters", "a {b} c \\ d\\par\n}{\\\\");

	test_data("null bytes are left out", "one\0 line\0\0\nnext", 16,
		"one line\nnext");

	BString text;
	for (int32 i = 0; i < 1000; i++)
		text << "line " << i << " {of} many\n";
	test_text("long text", text);

	return sFailures == 0 ? 0 : 1;
}
