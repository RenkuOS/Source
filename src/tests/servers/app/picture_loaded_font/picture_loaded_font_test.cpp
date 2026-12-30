/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file picture_loaded_font_test.cpp
	\brief Tests that the running app_server uses a font this program has loaded
		with BFont::LoadFont() in pictures, layers, and clipping pictures, too.

	The same pixels must be set as if the text is drawn directly. At last, the
	picture is played after its font was unloaded: any font may replace it then.

	The fonts are copies of an installed one in memory, with another family or
	style name. Everything is drawn into a bitmap that isn't shown.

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
#include <Picture.h>
#include <String.h>
#include <View.h>

#include <AppServerLink.h>


enum { kPassed, kFailed, kCannotRun };
enum draw_mode { kDirect, kLayer, kPicture, kClipPicture };

static const BRect kBounds(0, 0, 199, 63);

static team_id sServer = -1;
static const char* volatile sStep = "setup";
static volatile int sFailResult = kCannotRun;
static BBitmap* sBitmap;
static BView* sView;
static BFont sPlain;
static BPicture* sPicture;
static int sFailures;


//!	Exits at once: the main thread may be waiting for app_server in libbe.
static void
finish(int result, const char* reason)
{
	const char* const names[] = { "PASS", "FAIL", "CANNOT RUN" };
	printf("%s: %s: %s\n", names[result], sStep, reason);
	fflush(stdout);
	_exit(result);
}


static void
check_server()
{
	// debug_server may keep a crashed app_server in a debugger.
	team_info info;
	if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
			|| info.debugger_nub_thread >= 0))
		finish(sFailResult, "app_server has crashed");
}


static status_t
watchdog(void*)
{
	for (int i = 0; i < 300; i++) {
		snooze(100000);
		check_server();
	}
	finish(sFailResult, "timeout");
	return B_OK;
}


static uint32
read_uint16(const uint8* data)
{
	return data[0] << 8 | data[1];
}


//!	Loads the font with a "Q" as the first letter of its family or style name.
static void
load_font(BFont& font, bool renameStyle)
{
	BFile file("/boot/system/data/fonts/ttfonts/NotoSansMono-Regular.ttf",
		B_READ_ONLY);
	off_t size = 0;
	file.GetSize(&size);
	uint8* data;
	area_id area = create_area("loaded font", (void**)&data, B_ANY_ADDRESS,
		(size + B_PAGE_SIZE - 1) & ~(off_t)(B_PAGE_SIZE - 1), B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0 || size == 0 || file.Read(data, size) != size)
		finish(kCannotRun, "cannot read NotoSansMono-Regular.ttf");

	const uint8* table = data + 12;
	while (memcmp(table, "name", 4) != 0)
		table += 16;
	uint8* names = data + (read_uint16(table + 8) << 16 | read_uint16(table + 10));
	uint8* strings = names + read_uint16(names + 4);
	const uint8* record = names + 6;
	for (uint32 i = read_uint16(names + 2); i > 0; i--, record += 12) {
		// Family names have these IDs, style names the next ones. All are UTF-16,
		// but for the Macintosh platform (1).
		const uint32 id = read_uint16(record + 6) - (renameStyle ? 1 : 0);
		if (id == 1 || id == 16 || id == 21)
			strings[read_uint16(record + 10) + (read_uint16(record) != 1)] = 'Q';
	}

	font_family family;
	font_style style;
	if (font.LoadFont(area, size, 0) != B_OK)
		finish(kCannotRun, "cannot load the font");
	delete_area(area);
	font.GetFamilyAndStyle(&family, &style);
	if ((renameStyle ? style[0] : family[0]) != 'Q')
		finish(kCannotRun, "cannot rename the font");
}


//!	Draws a text with the font, or plays the picture that was recorded with it.
static void
draw(draw_mode mode, const BFont& font)
{
	if (mode == kPicture)
		sView->DrawPicture(sPicture, B_ORIGIN);
	else if (mode == kClipPicture) {
		sView->ClipToPicture(sPicture);
		sView->FillRect(kBounds);
		sView->ClipToPicture(NULL);
	} else {
		if (mode == kLayer)
			sView->BeginLayer(255);
		sView->SetFont(&font);
		sView->DrawString("Will it fit?", BPoint(10, 44));
		if (mode == kLayer)
			sView->EndLayer();
	}
}


static void
record(const BFont& font)
{
	sView->BeginPicture(new BPicture);
	draw(kDirect, font);
	sPicture = sView->EndPicture();
	if (sPicture == NULL)
		finish(kCannotRun, "cannot record a picture");
}


//!	Returns a character for each pixel, an "x" if it is set.
static BString
render(draw_mode mode, const BFont& font)
{
	sView->SetFont(&sPlain);
	sView->Sync();
	memset(sBitmap->Bits(), 0xff, sBitmap->BitsLength());
	draw(mode, font);
	sView->Sync();
	check_server();

	const uint8* bits = (const uint8*)sBitmap->Bits();
	BString image;
	image.SetTo('.', sBitmap->BitsLength() / 4);
	for (int32 i = 0; i < image.Length(); i++) {
		if (bits[i * 4] < 128)
			image.SetByteAt(i, 'x');
	}
	return image;
}


//!	Without an \a expected image, there only has to be some text.
static void
check(const char* name, draw_mode mode, const BFont& font,
	const char* expected)
{
	sStep = name;
	const BString image = render(mode, font);
	const bool passed = expected != NULL ? image == expected
		: image.FindFirst('x') >= 0;
	printf("%s: %s\n", passed ? "ok" : "WRONG", name);
	if (!passed)
		sFailures++;
}


int
main()
{
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));
	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-PictureLoadedFontTest", &status);
	sServer = BPrivate::AppServerLink().TargetTeam();
	sBitmap = new BBitmap(kBounds, B_RGB32, true);
	if (status != B_OK || sServer < 0 || !sBitmap->Lock())
		finish(kCannotRun, "cannot create a bitmap");
	sView = new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	sBitmap->AddChild(sView);

	// Without antialiasing, a pixel is either set or not in all cases.
	sPlain = *be_plain_font;
	sPlain.SetSize(14);
	sPlain.SetFlags(B_DISABLE_ANTIALIASING);
	BFont family(sPlain);
	BFont style(sPlain);
	load_font(family, false);
	load_font(style, true);

	const BString plainText = render(kDirect, sPlain);
	const BString familyText = render(kDirect, family);
	const BString styleText = render(kDirect, style);
	if (familyText == plainText || styleText == plainText)
		finish(kCannotRun, "the loaded fonts look like the plain one");

	sFailResult = kFailed;
	check("layer", kLayer, family, familyText);
	record(style);
	check("picture, new style of an installed family", kPicture, style,
		styleText);
	record(family);
	check("picture", kPicture, family, familyText);
	check("clipping picture", kClipPicture, family, familyText);

	// Nothing else uses the font by now, so this deletes it.
	if (family.UnloadFont() != B_OK)
		finish(kCannotRun, "cannot unload the font");
	check("picture, font unloaded", kPicture, sPlain, NULL);
	check("clipping picture, font unloaded", kClipPicture, sPlain, NULL);

	sStep = "result";
	finish(sFailures == 0 ? kPassed : kFailed, "all checks are done");
}
