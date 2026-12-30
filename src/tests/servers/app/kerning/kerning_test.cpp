/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file kerning_test.cpp
	\brief Tests that the running app_server kerns the right characters.

	The kern table of a font has pairs of glyph indices. A bad app_server looks
	up the character codes there.

	The installed fonts have no such table, so this loads a copy of one from
	memory, in which the GPOS table is replaced by a kern table. It moves the
	glyphs of "AV" together, and those apart whose indices are the character
	codes of "AV". The width of the string and the pixels tell which of the two
	app_server has used. Only B_STRING_SPACING uses kerning.

	Everything is drawn into a bitmap, nothing appears on screen, and no file is
	written.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <File.h>
#include <Font.h>
#include <OS.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

struct kern_pair {
	uint16	left;
	uint16	right;
	int16	value;
};

static const char* const kSourcePath
	= "/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf";
static const off_t kMaxFontSize = 8 * 1024 * 1024;

static const char* const kText = "AV";
// U+4E00 comes from a fallback font.
static const char* const kFallbackText = "A\xe4\xb8\x80";
static const uint16 kFallbackCode = 0x4e00;

// Glyphs are drawn as bitmaps at the first size, as outlines at the second.
// FreeType kerns less below 25 pixels.
static const float kSizes[] = { 25, 40 };
// Whole pixels at both sizes
static const float kKerning = -0.4;

// All of it takes well below a second; the rest is for a Raspberry Pi under
// load.
static const bigtime_t kTimeout = 30 * 1000000LL;

static team_id sServer = -1;
static volatile int sFailResult = kCannotRun;
static int32 sFinished;
static int32 sFailures;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* format, ...)
{
	// The watchdog and the main thread may both get here.
	if (atomic_add(&sFinished, 1) != 0) {
		while (true)
			snooze(1000000);
	}

	printf("%s: ", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN");
	va_list args;
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	const bigtime_t deadline = system_time() + kTimeout;
	while (system_time() < deadline) {
		snooze(100000);
		if (sServer < 0)
			continue;

		// By default, debug_server doesn't kill a crashed app_server, but keeps
		// it in a debugger on the console.
		team_info info;
		if (get_team_info(sServer, &info) != B_OK)
			finish(sFailResult, "app_server is gone");
		if (info.debugger_nub_thread >= 0)
			finish(sFailResult, "app_server is in the debugger");
	}
	finish(sFailResult, "not done within %d s", (int)(kTimeout / 1000000));
	return B_OK;
}


// #pragma mark - font


static uint32
read_big_endian(const uint8* data, int bytes)
{
	uint32 value = 0;
	while (bytes-- > 0)
		value = value << 8 | *data++;
	return value;
}


static uint8*
write_big_endian(uint8* data, uint32 value, int bytes)
{
	for (int i = bytes; i-- > 0; value >>= 8)
		data[i] = (uint8)value;
	return data + bytes;
}


//!	Returns the table's entry in the directory of the font.
static uint8*
find_table(uint8* font, const char* tag)
{
	const uint32 count = read_big_endian(font + 4, 2);
	for (uint32 i = 0; i < count; i++) {
		uint8* entry = font + 12 + i * 16;
		if (memcmp(entry, tag, 4) == 0)
			return entry;
	}
	return NULL;
}


//!	Looks up the glyph index of a character in a format 4 cmap table.
static uint16
glyph_index(uint8* font, uint16 code)
{
	const uint8* entry = find_table(font, "cmap");
	if (entry == NULL)
		finish(kCannotRun, "the font has no cmap table");
	const uint8* cmap = font + read_big_endian(entry + 8, 4);
	const uint8* table = NULL;
	for (uint32 i = 0; i < read_big_endian(cmap + 2, 2); i++) {
		const uint8* candidate = cmap + read_big_endian(cmap + 8 + i * 8, 4);
		if (read_big_endian(candidate, 2) == 4)
			table = candidate;
	}
	if (table == NULL)
		finish(kCannotRun, "the font has no format 4 cmap table");

	const uint32 size = read_big_endian(table + 6, 2);
	for (uint32 i = 0; i < size; i += 2) {
		const uint8* end = table + 14 + i;
		if (code > read_big_endian(end, 2))
			continue;

		const uint8* start = end + size + 2;
		const uint8* delta = start + size;
		const uint8* offset = delta + size;
		const uint32 first = read_big_endian(start, 2);
		if (code < first)
			return 0;
		uint16 index = code;
		if (read_big_endian(offset, 2) != 0) {
			index = read_big_endian(offset + read_big_endian(offset, 2)
				+ (code - first) * 2, 2);
			if (index == 0)
				return 0;
		}
		return index + read_big_endian(delta, 2);
	}
	return 0;
}


//!	Writes the kern table to the end of the font, and returns its size.
static size_t
add_kern_table(uint8* font, size_t fontSize)
{
	const uint8* head = find_table(font, "head");
	uint8* entry = find_table(font, "GPOS");
	if (head == NULL || entry == NULL || find_table(font, "kern") != NULL)
		finish(kCannotRun, "the font has other tables than expected");
	const int16 value = (int16)rintf(kKerning
		* read_big_endian(font + read_big_endian(head + 8, 4) + 18, 2));
		// unitsPerEm

	const uint16 a = glyph_index(font, kText[0]);
	const uint16 v = glyph_index(font, kText[1]);
	if (a == 0 || v == 0 || (a == kText[0] && v == kText[1])
		|| glyph_index(font, kFallbackCode) != 0)
		finish(kCannotRun, "the font has other glyphs than expected");

	kern_pair pairs[] = {
		{ a, v, value },
		{ (uint16)kText[0], (uint16)kText[1], (int16)-value },
		// Neither the character code nor the missing glyph may be used for a
		// glyph of another font.
		{ (uint16)kText[0], kFallbackCode, (int16)-value },
		{ a, 0, (int16)-value }
	};
	const int32 count = sizeof(pairs) / sizeof(pairs[0]);

	uint8* table = font + fontSize;
	uint8* data = write_big_endian(table, 0, 2);
		// version
	data = write_big_endian(data, 1, 2);
		// number of subtables
	data = write_big_endian(data, 0, 2);
	data = write_big_endian(data, 14 + count * 6, 2);
	data = write_big_endian(data, 1, 2);
		// format 0, horizontal
	data = write_big_endian(data, count, 2);
	data = write_big_endian(data, 4 * 6, 2);
	data = write_big_endian(data, 2, 2);
	data = write_big_endian(data, 0, 2);
		// for a binary search: FreeType doesn't need it, nor sorted pairs
	for (int32 i = 0; i < count; i++) {
		data = write_big_endian(data, pairs[i].left, 2);
		data = write_big_endian(data, pairs[i].right, 2);
		data = write_big_endian(data, (uint16)pairs[i].value, 2);
	}

	memcpy(entry, "kern", 4);
	write_big_endian(entry + 8, fontSize, 4);
	write_big_endian(entry + 12, data - table, 4);
	return data - table;
}


static void
load_font(BFont& font)
{
	BFile file(kSourcePath, B_READ_ONLY);
	off_t size;
	if (file.GetSize(&size) != B_OK || size < 1024 || size > kMaxFontSize)
		finish(kCannotRun, "cannot open \"%s\"", kSourcePath);

	const size_t alignedSize = (size + 3) & ~(off_t)3;
	uint8* data;
	area_id area = create_area("kerning test font", (void**)&data,
		B_ANY_ADDRESS, (alignedSize + 2 * B_PAGE_SIZE - 1)
			& ~(size_t)(B_PAGE_SIZE - 1), B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0 || file.Read(data, size) != size)
		finish(kCannotRun, "cannot read \"%s\"", kSourcePath);

	const size_t tableSize = add_kern_table(data, alignedSize);
	const status_t status = font.LoadFont(area, alignedSize + tableSize, 0);
	delete_area(area);
	if (status != B_OK)
		finish(kCannotRun, "cannot load the font: %s", strerror(status));
}


// #pragma mark - checks


static void
check(bool passed, const char* what, const char* mode, float size, float value,
	float expected)
{
	printf("%s: %s, %s, size %g: %g, expected %g\n", passed ? "ok" : "WRONG",
		what, mode, size, value, expected);
	if (!passed)
		sFailures++;
}


//!	Returns the last column that isn't white after drawing \a string at \a x.
static int32
last_column(BBitmap& bitmap, BView* view, const char* string, float x)
{
	view->Sync();
	memset(bitmap.Bits(), 0xff, bitmap.BitsLength());
	view->DrawString(string, BPoint(x, 50));
	view->Sync();

	const uint8* bits = (const uint8*)bitmap.Bits();
	for (int32 column = bitmap.Bounds().IntegerWidth(); column >= 0; column--) {
		for (int32 y = 0; y <= bitmap.Bounds().IntegerHeight(); y++) {
			if (bits[y * bitmap.BytesPerRow() + column * 4 + 1] < 128)
				return column;
		}
	}
	finish(sFailResult, "nothing is drawn");
	return -1;
}


static void
check_spacing(BBitmap& bitmap, BView* view, BFont& font, uint8 spacing,
	const char* mode, float size)
{
	font.SetSpacing(spacing);
	font.SetSize(size);
	view->SetFont(&font);

	const float kerning = spacing == B_STRING_SPACING ? kKerning * size : 0;
	const float widthA = font.StringWidth("A");
	const float width = font.StringWidth(kText) - widthA
		- font.StringWidth("V");
	if (spacing == B_STRING_SPACING && fabsf(width) < 0.1)
		finish(kCannotRun, "app_server doesn't use the kern table");
	check(fabsf(width - kerning) < 0.1, "kerning in the width", mode, size,
		width, kerning);

	const float x = 20;
	const int32 drawn = last_column(bitmap, view, kText, x)
		- last_column(bitmap, view, "V", x + widthA);
	check(fabsf(drawn - kerning) <= 1, "kerning in the pixels", mode, size,
		drawn, kerning);

	if (spacing != B_STRING_SPACING)
		return;
	const float fallback = font.StringWidth(kFallbackText) - widthA
		- font.StringWidth(kFallbackText + 1);
	check(fabsf(fallback) < 0.1, "kerning with a fallback glyph", mode, size,
		fallback, 0);
}


int
main()
{
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-KerningTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	BFont font;
	load_font(font);

	BBitmap bitmap(BRect(0, 0, 127, 63), B_RGB32, true);
	if (bitmap.InitCheck() != B_OK || !bitmap.Lock())
		finish(kCannotRun, "cannot create a bitmap");
	BView* view = new BView(bitmap.Bounds(), "view", B_FOLLOW_NONE,
		B_WILL_DRAW);
	bitmap.AddChild(view);

	sFailResult = kFailed;
	for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++) {
		check_spacing(bitmap, view, font, B_BITMAP_SPACING, "B_BITMAP_SPACING",
			kSizes[i]);
		check_spacing(bitmap, view, font, B_CHAR_SPACING, "B_CHAR_SPACING",
			kSizes[i]);
		check_spacing(bitmap, view, font, B_STRING_SPACING, "B_STRING_SPACING",
			kSizes[i]);
	}

	bitmap.Unlock();
	finish(sFailures == 0 ? kPassed : kFailed, "%d checks failed",
		(int)sFailures);
	return kCannotRun;
}
