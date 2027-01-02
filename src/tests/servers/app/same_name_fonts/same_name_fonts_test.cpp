/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file same_name_fonts_test.cpp
	\brief Tests that a program can load several fonts with the same name.

	The files of the parts a web font is split into can have the same family and
	style name. Each font loaded with BFont::LoadFont() must draw its own glyphs,
	and must be found by the names that GetFamilyAndStyle() returns for it. The
	first one keeps the name of the file.

	The fonts are copies of an installed one in memory, with another family name.
	One has twice the units per em, so its glyphs are half as large.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <File.h>
#include <Font.h>
#include <OS.h>
#include <String.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed, kFailed, kCannotRun };
enum { kLarge, kSmall };

static const char* const kFontPath
	= "/boot/system/data/fonts/ttfonts/NotoSansMono-Regular.ttf";
static const BRect kBounds(0, 0, 199, 63);

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static BBitmap* sBitmap;
static BView* sView;
static BFont sPlain;
static BString sImages[2];
static int sFailures;


//!	Exits at once: the main thread may be waiting for app_server.
static void
finish(int result, const char* reason)
{
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s: %s\n", names[result], sStep, reason);
	fflush(stdout);
	_exit(result);
}


static status_t
watchdog(void*)
{
	for (int i = 0; i < 300; i++) {
		snooze(100000);
		// debug_server may keep a crashed app_server in a debugger.
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0))
			finish(sFailResult, "app_server has crashed");
	}
	finish(sFailResult, "timeout");
	return B_OK;
}


static void
check(const char* name, bool passed)
{
	printf("%s: %s\n", passed ? "ok" : "WRONG", name);
	if (!passed)
		sFailures++;
}


static uint32
read_uint16(const uint8* data)
{
	return data[0] << 8 | data[1];
}


static uint8*
find_table(uint8* data, const char* tag)
{
	const uint8* record = data + 12;
	while (memcmp(record, tag, 4) != 0)
		record += 16;
	return data + (read_uint16(record + 8) << 16 | read_uint16(record + 10));
}


//!	Loads the font with a "Q" as the first letter of its family name.
static void
load_font(BFont& font, int which)
{
	BFile file(kFontPath, B_READ_ONLY);
	off_t size = 0;
	file.GetSize(&size);
	uint8* data;
	area_id area = create_area("loaded font", (void**)&data, B_ANY_ADDRESS,
		(size + B_PAGE_SIZE - 1) & ~(off_t)(B_PAGE_SIZE - 1), B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0 || size == 0 || file.Read(data, size) != size)
		finish(kCannotRun, "cannot read NotoSansMono-Regular.ttf");

	uint8* names = find_table(data, "name");
	uint8* strings = names + read_uint16(names + 4);
	const uint8* record = names + 6;
	for (uint32 i = read_uint16(names + 2); i > 0; i--, record += 12) {
		// These are the IDs of family names. All are UTF-16, but for the
		// Macintosh platform (1).
		const uint32 id = read_uint16(record + 6);
		if (id == 1 || id == 16 || id == 21)
			strings[read_uint16(record + 10) + (read_uint16(record) != 1)] = 'Q';
	}

	if (which == kSmall) {
		uint8* unitsPerEm = find_table(data, "head") + 18;
		const uint32 units = read_uint16(unitsPerEm) * 2;
		unitsPerEm[0] = units >> 8;
		unitsPerEm[1] = units & 0xff;
	}

	font = sPlain;
	const status_t status = font.LoadFont(area, size, 0);
	delete_area(area);
	if (status != B_OK)
		finish(sFailResult, strerror(status));
}


//!	Returns a character for each pixel of a text, an "x" if it is set.
static BString
render(const BFont& font)
{
	memset(sBitmap->Bits(), 0xff, sBitmap->BitsLength());
	sView->SetFont(&font);
	sView->DrawString("Will it fit?", BPoint(10, 44));
	// The view must not keep the font in use.
	sView->SetFont(&sPlain);
	sView->Sync();

	const uint8* bits = (const uint8*)sBitmap->Bits();
	BString image;
	image.SetTo('.', sBitmap->BitsLength() / 4);
	for (int32 i = 0; i < image.Length(); i++) {
		if (bits[i * 4] < 128)
			image.SetByteAt(i, 'x');
	}
	return image;
}


//!	The font must draw its own glyphs, and be found by its names.
static void
check_font(const char* name, const BFont& font, int which,
	bool hasFileName = false)
{
	font_family family;
	font_style style;
	font.GetFamilyAndStyle(&family, &style);
	BFont found(sPlain);
	const bool isFound = found.SetFamilyAndStyle(family, style) == B_OK
		&& found.FamilyAndStyle() == font.FamilyAndStyle();
	const bool isDrawn = render(font) == sImages[which];
	printf("  \"%s\": %s, %s glyphs\n", family,
		isFound ? "found" : "another font found", isDrawn ? "right" : "wrong");
	check(name, isFound && isDrawn
		&& (!hasFileName || strcmp(family, "Qoto Sans Mono") == 0));
}


int
main()
{
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-SameNameFontsTest", &status);
	sServer = BPrivate::AppServerLink().TargetTeam();
	sBitmap = new BBitmap(kBounds, B_RGB32, true);
	if (status != B_OK || sServer < 0 || !sBitmap->Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sView = new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	sBitmap->AddChild(sView);

	// Without antialiasing, a pixel is either set or not.
	sPlain = *be_plain_font;
	sPlain.SetSize(20);
	sPlain.SetFlags(B_DISABLE_ANTIALIASING);

	// Each font on its own: this works without the fix, too.
	BFont large, small;
	load_font(large, kLarge);
	sImages[kLarge] = render(large);
	large.UnloadFont();
	load_font(small, kSmall);
	sImages[kSmall] = render(small);
	small.UnloadFont();
	const BString plainImage = render(sPlain);
	if (sImages[kLarge] == plainImage || sImages[kSmall] == plainImage
		|| sImages[kLarge] == sImages[kSmall])
		finish(kCannotRun, "the fonts look the same");

	sStep = "load two fonts with the same name";
	sFailResult = kFailed;
	load_font(large, kLarge);
	load_font(small, kSmall);
	check_font("first font, with the name of its file", large, kLarge, true);
	check_font("second font", small, kSmall);

	sStep = "unload the first font and load it again";
	check("unload the first font", large.UnloadFont() == B_OK);
	check_font("second font on its own", small, kSmall);
	load_font(large, kLarge);
	check_font("first font again, with the same name", large, kLarge, true);

	sStep = "load the same font twice";
	BFont twin;
	load_font(twin, kLarge);
	check("unload the first of them", large.UnloadFont() == B_OK);
	check_font("second of them", twin, kLarge);
	check_font("font with other glyphs", small, kSmall);

	// More than the 129 families that were possible once.
	sStep = "load a font file 150 times";
	int32 count = 0;
	BFont file;
	while (count < 150 && file.LoadFont(kFontPath) == B_OK)
		count++;
	check(sStep, count == 150);

	sStep = "result";
	finish(sFailures == 0 ? kPassed : kFailed, "all checks are done");
}
