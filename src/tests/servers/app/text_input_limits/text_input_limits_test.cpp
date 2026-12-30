/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file text_input_limits_test.cpp
	\brief Tests that the running app_server checks the text it has to draw.

	- Text with fewer locations than glyphs must not be drawn, whether it comes
	  from BView::DrawString(), is recorded into a picture, or is in the data of
	  a picture. Otherwise app_server reads locations from behind their array.
	- A glyph of a colour bitmap font must not get a bitmap of any size. At the
	  size used here, the number of bytes wraps around to 8, and a bad
	  app_server crashes by writing 4 GB there. So this check comes last. The
	  advance must still be that of the size asked for.

	Don't run the last check on an app_server without the fix, unless you can
	afford to lose the machine: app_server has the registers of the graphics card
	mapped, and those 4 GB may reach them. With the argument "locations", only
	the checks before it are run; at worst, they draw at a wrong location.

	The font is made here and only loaded for this application. Everything is
	drawn into bitmaps, nothing appears on screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <Message.h>
#include <OS.h>
#include <Picture.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// The whole test takes well below a second. The rest is for a Raspberry Pi
// under load.
static const bigtime_t kTimeout = 40 * 1000000LL;

static const BRect kBounds(0, 0, 63, 63);
static const BPoint kLocation(8, 40);

static const int32 kStrikeSize = 16;
static const float kHugeSize = 32768;
	// 32768 * 32768 * 4 == 2^32

static team_id sServer = -1;
static const char* volatile sStep = "connect";
static volatile int sStepResult = kCannotRun;
static int32 sFinished;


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


/*!	\param result The exit code if app_server crashes or hangs in this step. */
static void
begin_step(const char* step, int result)
{
	sStep = step;
	sStepResult = result;
}


static void
check_server()
{
	if (sServer < 0)
		return;

	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(sStepResult, "app_server is gone after: %s", sStep);
	if (info.debugger_nub_thread >= 0)
		finish(sStepResult, "app_server is in the debugger after: %s", sStep);
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		check_server();
	}
	finish(sStepResult, "no answer from app_server within %d s: %s",
		(int)(kTimeout / 1000000), sStep);
	return B_OK;
}


/*!	A white bitmap with a view to draw into, locked while it exists. */
class Canvas {
public:
	Canvas()
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			finish(kCannotRun, "cannot create a bitmap");
		fBitmap.AddChild(fView);
		fView->SetHighColor(255, 255, 255);
		fView->FillRect(kBounds);
		fView->SetHighColor(0, 0, 0);
		fView->SetFontSize(24);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	BView* View()
	{
		return fView;
	}

	const uint8* PixelAt(int32 x, int32 y)
	{
		return (const uint8*)fBitmap.Bits() + y * fBitmap.BytesPerRow() + x * 4;
	}

	int32 CountDrawnPixels()
	{
		fView->Sync();
		check_server();

		int32 count = 0;
		for (int32 y = 0; y <= kBounds.IntegerHeight(); y++) {
			for (int32 x = 0; x <= kBounds.IntegerWidth(); x++) {
				const uint8* pixel = PixelAt(x, y);
				if (pixel[0] != 255 || pixel[1] != 255 || pixel[2] != 255)
					count++;
			}
		}
		return count;
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


// #pragma mark - locations


static int32
draw_text(const char* text, int32 locationCount)
{
	const BPoint locations[4] = { kLocation, kLocation, kLocation, kLocation };
	Canvas canvas;
	canvas.View()->DrawString(text, locations, locationCount);
	return canvas.CountDrawnPixels();
}


static void
record_text(BPicture* picture, const char* text, int32 locationCount)
{
	const BPoint locations[4] = { kLocation, kLocation, kLocation, kLocation };
	Canvas canvas;
	canvas.View()->BeginPicture(picture);
	canvas.View()->DrawString(text, locations, locationCount);
	if (canvas.View()->EndPicture() == NULL) {
		check_server();
		finish(kCannotRun, "cannot record a picture");
	}
}


static int32
draw_picture(const BPicture* picture)
{
	Canvas canvas;
	canvas.View()->DrawPicture(picture, B_ORIGIN);
	return canvas.CountDrawnPixels();
}


static void
expect_drawn(int32 pixels)
{
	printf("%s: %d pixels drawn\n", sStep, (int)pixels);
	fflush(stdout);
	if (pixels == 0)
		finish(kCannotRun, "valid text is not drawn");
}


static bool
expect_not_drawn(int32 pixels)
{
	printf("%s: %d pixels drawn, expected 0: %s\n", sStep, (int)pixels,
		pixels == 0 ? "ok" : "WRONG");
	fflush(stdout);
	return pixels == 0;
}


/*!	Changes the only text in the archived picture from four to one location,
	and leaves its four characters.
*/
static void
remove_locations(BMessage& archive)
{
	const void* data;
	ssize_t size;
	if (archive.FindData("_data", B_RAW_TYPE, &data, &size) != B_OK)
		finish(kCannotRun, "the archived picture has no data");

	// location count, locations, length, characters
	const int32 kCount = 4;
	const ssize_t kLengthOffset = sizeof(int32) + kCount * sizeof(BPoint);
	const ssize_t kTextSize = kLengthOffset + sizeof(int32) + kCount;
	uint8 expected[sizeof(int32) + kCount];
	memcpy(expected, &kCount, sizeof(int32));
	memcpy(expected + sizeof(int32), "WWWW", kCount);

	uint8* copy = new uint8[size];
	memcpy(copy, data, size);
	for (ssize_t i = 0; i + kTextSize <= size; i++) {
		uint8* text = copy + i;
		if (memcmp(text, &kCount, sizeof(int32)) != 0
			|| memcmp(text + kLengthOffset, expected, sizeof(expected)) != 0) {
			continue;
		}

		const int32 one = 1;
		memcpy(text, &one, sizeof(int32));
		memcpy(text + sizeof(int32) + sizeof(BPoint), expected,
			sizeof(expected));
		if (archive.ReplaceData("_data", B_RAW_TYPE, copy, size) != B_OK)
			finish(kCannotRun, "cannot change the archived picture");
		delete[] copy;
		return;
	}
	finish(kCannotRun, "the text is not in the archived picture");
}


static bool
check_locations()
{
	// Each stray continuation byte is drawn as a replacement character.
	static const char* const kInvalidText = "W\x80\x80\x80";

	begin_step("text with enough locations", kCannotRun);
	expect_drawn(draw_text(kInvalidText, 4));

	begin_step("text with too few locations", kFailed);
	bool passed = expect_not_drawn(draw_text(kInvalidText, 1));

	begin_step("picture of text with enough locations", kCannotRun);
	BPicture valid;
	record_text(&valid, "WWWW", 4);
	BMessage archive;
	if (valid.Archive(&archive) != B_OK)
		finish(kCannotRun, "cannot archive a picture");
	{
		BPicture unarchived(&archive);
		expect_drawn(draw_picture(&unarchived));
	}

	begin_step("picture of text with too few locations", kFailed);
	{
		BPicture picture;
		record_text(&picture, kInvalidText, 1);
		passed = expect_not_drawn(draw_picture(&picture)) && passed;
	}

	begin_step("picture data with too few locations", kFailed);
	remove_locations(archive);
	BPicture changed(&archive);
	return expect_not_drawn(draw_picture(&changed)) && passed;
}


// #pragma mark - colour font


/*!	A font without outlines, up to the pixels of its only character "A": a
	square of kStrikeSize (0x10) pixels on the base line, which is also its
	advance. In big endian 16 bit words, as all the tables consist of them.
*/
static const uint16 kFontStart[] = {
	0x0001, 0, 8, 0, 0, 0,			// version, 8 tables
	// tag, checksum (not used), offset, size
	0x4342, 0x4454, 0, 0, 0, 432, 0, 1033,		// CBDT
	0x4342, 0x4c43, 0, 0, 0, 140, 0, 80,		// CBLC
	0x636d, 0x6170, 0, 0, 0, 220, 0, 40,		// cmap
	0x6865, 0x6164, 0, 0, 0, 260, 0, 54,		// head
	0x6868, 0x6561, 0, 0, 0, 316, 0, 36,		// hhea
	0x686d, 0x7478, 0, 0, 0, 352, 0, 6,			// hmtx
	0x6d61, 0x7870, 0, 0, 0, 360, 0, 6,			// maxp
	0x6e61, 0x6d65, 0, 0, 0, 368, 0, 62,		// name

	// CBLC
	3, 0, 0, 1,						// version, 1 size
	0, 56, 0, 24, 0, 1, 0, 0,		// offset, size and count of its indices
	0x1000, 0x1000, 0, 0, 0, 0,		// ascender, descender, width: horizontal
	0x1000, 0x1000, 0, 0, 0, 0,		// and vertical
	1, 1, 0x1010, 0x2001,			// glyphs 1 to 1, pixels per em, 32 bits
	1, 1, 0, 8,						// glyphs 1 to 1, offset of the index
	1, 1, 0, 4,						// index and image format, offset in CBDT
	0, 0, 0, 1029,					// start and end of the glyph

	// cmap: Windows, UCS-4; 'A' to 'A' are the glyphs from 1 on
	0, 1, 3, 10, 0, 12,
	12, 0, 0, 28, 0, 0, 0, 1, 0, 'A', 0, 'A', 0, 1,

	// head: version, magic, 1024 units per em
	1, 0, 0, 0, 0, 0, 0x5f0f, 0x3cf5, 0, 1024,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0,								// padding

	// hhea: version, ascender, 1 metric
	1, 0, 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,

	// hmtx: advance, bearing, bearing of the second glyph; padding
	1024, 0, 0, 0,

	// maxp: version, 2 glyphs; padding
	0, 0x5000, 2, 0,

	// name: family and style, Windows, UCS-2, English
	0, 2, 30,
	3, 1, 0x409, 1, 18, 0,
	3, 1, 0x409, 2, 14, 18,
	'R', 'e', 'n', 'k', 'u', 'T', 'e', 's', 't',
	'R', 'e', 'g', 'u', 'l', 'a', 'r',
	0,								// padding

	// CBDT: version; height and width, left and top
	3, 0, 0x1010, 0x0010
};


static size_t
make_color_font(uint8* data)
{
	uint8* out = data;
	for (size_t i = 0; i < sizeof(kFontStart) / sizeof(kFontStart[0]); i++) {
		*out++ = kFontStart[i] >> 8;
		*out++ = kFontStart[i] & 0xff;
	}
	*out++ = kStrikeSize;
		// advance
	for (int32 i = 0; i < kStrikeSize * kStrikeSize; i++) {
		static const uint8 kRed[] = { 0, 0, 255, 255 };
			// blue, green, red, alpha
		memcpy(out, kRed, sizeof(kRed));
		out += sizeof(kRed);
	}
	return out - data;
}


/*!	Measures and draws the glyph, and returns whether its advance is \a size and
	it is red at the centre of the canvas.
*/
static bool
draw_color_glyph(BFont& font, float size, BPoint where)
{
	font.SetSize(size);
	const float width = font.StringWidth("A");
	check_server();

	Canvas canvas;
	canvas.View()->SetFont(&font);
	canvas.View()->DrawString("A", where);
	canvas.View()->Sync();
	check_server();

	const uint8* pixel = canvas.PixelAt(32, 32);
	const bool passed = fabs(width - size) < 1
		&& pixel[2] > 200 && pixel[1] < 50 && pixel[0] < 50;
	printf("%s: width %g, expected %g, pixel (%d, %d, %d), expected red: %s\n",
		sStep, width, size, pixel[2], pixel[1], pixel[0],
		passed ? "ok" : "WRONG");
	fflush(stdout);
	return passed;
}


static bool
check_color_glyph()
{
	begin_step("load a colour font", kCannotRun);
	uint8* data;
	area_id area = create_area("test font", (void**)&data, B_ANY_ADDRESS,
		B_PAGE_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0)
		finish(kCannotRun, "cannot create an area");
	const size_t size = make_color_font(data);

	BFont font;
	status_t status = font.LoadFont(area, size, 0);
	delete_area(area);
	if (status != B_OK)
		finish(kCannotRun, "cannot load the font: %s", strerror(status));

	begin_step("colour glyph at its own size", kCannotRun);
	if (!draw_color_glyph(font, kStrikeSize, BPoint(24, 40)))
		finish(kCannotRun, "the colour font does not work");

	begin_step("colour glyph at a huge size", kFailed);
	const bool passed = draw_color_glyph(font, kHugeSize, BPoint(0, 64));
	font.UnloadFont();
	return passed;
}


int
main(int argc, char** argv)
{
	const bool locationsOnly = argc == 2 && strcmp(argv[1], "locations") == 0;
	if (argc > 1 && !locationsOnly)
		finish(kCannotRun, "usage: %s [locations]", argv[0]);


	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-TextInputLimitsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");
	check_server();

	bool passed = check_locations();
	if (!locationsOnly)
		passed = check_color_glyph() && passed;

	// app_server may only have stopped after its last answer.
	snooze(500000);
	check_server();

	finish(passed ? kPassed : kFailed, "%s", passed
		? "app_server checks the text it draws" : "see the checks above");
	return kCannotRun;
}
