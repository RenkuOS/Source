/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file glyph_cache_test.cpp
	\brief Tests and measures the glyph cache of the running app_server.

	The cache has an entry for each font and size. A client can't see it, but
	text in a font that has to be loaded takes many times longer. The test
	first measures both cases, and takes what is in between (the geometric
	mean) as the limit, so the result doesn't depend on the speed of the
	machine. A font counts as cached if its fastest use, not counting the first
	one, is below the limit; other load can only make a use slower.

	Checks:
	- uptime: after more fonts than fit were used 3000 times each, 5 new ones
	  must be cached when they are used in turn.
	- faces: underscored and struck out text must use the glyphs that plain
	  text has loaded.
	- capacity: 60 fonts in turn must all be cached (64 bit only).
	- pixels: text must look the same from a new and from a cached entry, no
	  matter which of the faces the entry was created for.
	Only measured, as it depends on the installed fonts and the CPUs:
	- fallback: text with characters that the font doesn't have.
	- parallel: cached text while another thread loads fonts.

	Text is only measured, or drawn into a bitmap; nothing appears on screen.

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
#include <Font.h>
#include <OS.h>
#include <View.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

// A request takes at most some 100 ms, also on a Raspberry Pi.
static const bigtime_t kAnswerTimeout = 15 * 1000000LL;
static const bigtime_t kTotalTimeout = 55 * 1000000LL;

static const char* const kText = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	"abcdefghijklmnopqrstuvwxyz0123456789!#$%&()*+,-./:;<=>?@[]{}";
static const char* const kFallbackText
	= "a\xe4\xb8\xad\xe0\xb9\x84\xf0\x9f\x98\x80";
	// CJK, Thai, and an emoji
static const char* const kPixelText
	= "Hamburg \xe4\xb8\xad\xe0\xb9\x84\xf0\x9f\x98\x80 fi";

static const int32 kHeavyStrings = 1000;
static const int32 kHeavyRequests = 3;
static const int32 kMaxFonts = 100;
static const int32 kRounds = 5;
static const int32 kFlushFonts = 140;
	// more than fit into the cache

static const uint16 kFaces[] = { 0, B_UNDERSCORE_FACE, B_STRIKEOUT_FACE };
static const int32 kFaceCount = 3;
static const BRect kBounds(0, 0, 399, 59);
static const int32 kBitsLength = 400 * 60 * 4;

static team_id sServer = -1;
static bigtime_t sStart;
static int64 sLastAnswer;
static int32 sFinished;
static int32 sNextSize;
static bool sPassed = true;
static volatile bool sStopLoading;
static int32 sLoaded;


/*!	Prints the result and exits at once: the main thread may be waiting for
	app_server in libbe, which would block a regular exit.
*/
static void
finish(int result, const char* format, ...)
{
	// The watchdog and another thread may both get here.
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


static void
check(bool condition, const char* what)
{
	printf("  %s: %s\n", condition ? "ok" : "WRONG", what);
	fflush(stdout);
	sPassed = sPassed && condition;
}


static status_t
watchdog(void*)
{
	while (true) {
		snooze(100000);

		// By default, debug_server doesn't kill a crashed app_server, but
		// keeps it in a debugger on the console.
		team_info info;
		if (sServer >= 0 && (get_team_info(sServer, &info) != B_OK
				|| info.debugger_nub_thread >= 0)) {
			finish(kFailed, "app_server has crashed");
		}

		const bigtime_t now = system_time();
		if (now - atomic_get64(&sLastAnswer) > kAnswerTimeout) {
			finish(sServer >= 0 ? kFailed : kCannotRun,
				"no answer from app_server within %d s",
				(int)(kAnswerTimeout / 1000000));
		}
		if (now - sStart > kTotalTimeout)
			finish(kCannotRun, "this machine is too slow");
	}
	return B_OK;
}


// #pragma mark - fonts


/*!	Returns a size between 12 and 14 that wasn't used before, not by an earlier
	run of this test either, as app_server may still have its fonts.
*/
static float
next_size()
{
	const int32 index = atomic_add(&sNextSize, 1) & 0x7ffff;
	return 12.0f + index / 262144.0f;
}


static BFont
test_font(float size, uint16 face = 0)
{
	BFont font;
	if (font.SetFamilyAndStyle("Noto Sans", "Regular") != B_OK)
		finish(kCannotRun, "Noto Sans is not installed");
	const uint32 style = font.FamilyAndStyle();
	font.SetSize(size);
	font.SetFace(B_REGULAR_FACE | face);
	if (font.FamilyAndStyle() != style || (font.Face() & face) != face)
		finish(kCannotRun, "cannot set the face of the font");
	return font;
}


/*!	Returns the time app_server takes for the width of the text. */
static bigtime_t
time_width(const BFont& font, const char* text = kText)
{
	const bigtime_t start = system_time();
	const float width = font.StringWidth(text);
	const bigtime_t end = system_time();
	if (width <= 0)
		finish(kFailed, "app_server cannot measure text");
	atomic_set64(&sLastAnswer, end);
	return max_c(end - start, 1);
}


static int
compare_times(const void* _a, const void* _b)
{
	const bigtime_t a = *(const bigtime_t*)_a;
	const bigtime_t b = *(const bigtime_t*)_b;
	return a < b ? -1 : a > b ? 1 : 0;
}


static bigtime_t
median(bigtime_t* times, int32 count)
{
	qsort(times, count, sizeof(bigtime_t), compare_times);
	return times[count / 2];
}


/*!	Returns the time between that of cached and that of loaded text. */
static bigtime_t
limit_between(const char* what, bigtime_t cached, bigtime_t loaded)
{
	const bigtime_t limit = (bigtime_t)sqrt((double)cached * loaded);
	printf("%s: cached %lld us, font loaded %lld us, limit %lld us\n", what,
		(long long)cached, (long long)loaded, (long long)limit);
	if (loaded < cached * 4)
		finish(kCannotRun, "cannot tell cached and loaded fonts apart");
	return limit;
}


static bigtime_t
measure_limit()
{
	bigtime_t cached[101];
	bigtime_t loaded[31];
	for (int32 i = 0; i < 31; i++)
		loaded[i] = time_width(test_font(next_size()));
	const BFont font = test_font(next_size());
	time_width(font);
	for (int32 i = 0; i < 101; i++)
		cached[i] = time_width(font);
	return limit_between("measuring a line", median(cached, 101),
		median(loaded, 31));
}


/*!	Uses new fonts in turn, and returns how many of them are cached. */
static int32
use_in_turn(const char* what, int32 count, bigtime_t limit,
	const char* text = kText)
{
	BFont fonts[kMaxFonts];
	bigtime_t fastest[kMaxFonts];
	for (int32 i = 0; i < count; i++) {
		fonts[i] = test_font(next_size());
		fastest[i] = B_INFINITE_TIMEOUT;
	}

	bigtime_t first = 0;
	bigtime_t later = 0;
	for (int32 round = 0; round < kRounds; round++) {
		for (int32 i = 0; i < count; i++) {
			const bigtime_t time = time_width(fonts[i], text);
			if (round == 0)
				first += time;
			else {
				later += time;
				fastest[i] = min_c(fastest[i], time);
			}
		}
	}

	int32 cached = 0;
	for (int32 i = 0; i < count; i++) {
		if (fastest[i] < limit)
			cached++;
	}
	printf("%s: %3d fonts in turn: %3d cached, first use %lld us, later "
		"%lld us per text\n", what, (int)count, (int)cached,
		(long long)first / count, (long long)later / (count * (kRounds - 1)));
	fflush(stdout);
	return cached;
}


static void
check_uptime(bigtime_t limit)
{
	static const char* strings[kHeavyStrings];
	static int32 lengths[kHeavyStrings];
	static float widths[kHeavyStrings];
	for (int32 i = 0; i < kHeavyStrings; i++) {
		strings[i] = "i";
		lengths[i] = 1;
	}

	// app_server looks the font up again for each of the strings.
	for (int32 i = 0; i < kFlushFonts; i++) {
		const BFont font = test_font(next_size());
		for (int32 j = 0; j < kHeavyRequests; j++) {
			font.GetStringWidths(strings, lengths, kHeavyStrings, widths);
			if (widths[kHeavyStrings - 1] <= 0)
				finish(kFailed, "app_server cannot measure text");
			atomic_set64(&sLastAnswer, system_time());
		}
	}

	check(use_in_turn("uptime", 5, limit) == 5,
		"new fonts are cached after others were used very often");
}


// #pragma mark - drawing


/*!	A bitmap to draw text into, locked by the thread that created it. */
class Canvas {
public:
	Canvas()
		:
		fBitmap(kBounds, B_RGB32, true),
		fView(new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW))
	{
		if (fBitmap.InitCheck() != B_OK || fBitmap.BitsLength() != kBitsLength
			|| !fBitmap.Lock()) {
			finish(kCannotRun, "cannot create a bitmap");
		}
		fBitmap.AddChild(fView);
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	/*!	Returns the time app_server takes to draw the text. */
	bigtime_t Draw(const BFont& font, const char* text)
	{
		fView->SetFont(&font);
		fView->Sync();
		memset(fBitmap.Bits(), 0xff, kBitsLength);

		const bigtime_t start = system_time();
		fView->DrawString(text, BPoint(5, 45));
		fView->Sync();
		const bigtime_t end = system_time();
		atomic_set64(&sLastAnswer, end);
		return max_c(end - start, 1);
	}

	const void* Bits() const
	{
		return fBitmap.Bits();
	}

private:
	BBitmap	fBitmap;
	BView*	fView;
};


static void
check_faces()
{
	static const int32 kCount = 15;
	bigtime_t loaded[kCount];
	bigtime_t cached[kCount];
	bigtime_t faces[2 * kCount];

	Canvas canvas;
	for (int32 i = 0; i < kCount; i++) {
		const float size = next_size();
		loaded[i] = canvas.Draw(test_font(size), kText);
		cached[i] = canvas.Draw(test_font(size), kText);
		faces[2 * i] = canvas.Draw(test_font(size, B_UNDERSCORE_FACE), kText);
		faces[2 * i + 1]
			= canvas.Draw(test_font(size, B_STRIKEOUT_FACE), kText);
	}

	const bigtime_t limit = limit_between("drawing a line",
		median(cached, kCount), median(loaded, kCount));
	const bigtime_t time = median(faces, 2 * kCount);
	printf("faces: first underscored or struck out text %lld us\n",
		(long long)time);
	check(time < limit, "underscored text uses the glyphs of plain text");
}


/*!	Draws in a size with each of the faces, from an entry that was created for
	each of the faces.
*/
static void
check_pixels(float size)
{
	static uint8 expected[kFaceCount][kBitsLength];
	static uint8 white[kBitsLength];
	memset(white, 0xff, kBitsLength);

	Canvas canvas;
	int32 different = 0;
	bigtime_t loaded = 0;
	bigtime_t cached = 0;

	// The last pass tests an entry that was created for plain text again, now
	// that all faces are known.
	for (int32 pass = 0; pass <= kFaceCount; pass++) {
		for (int32 i = 0; i < kFlushFonts; i++)
			time_width(test_font(next_size()), "i");

		const int32 creator = pass % kFaceCount;
		loaded += canvas.Draw(test_font(size, kFaces[creator]), kPixelText);
		if (pass < kFaceCount)
			memcpy(expected[creator], canvas.Bits(), kBitsLength);
		else if (memcmp(expected[creator], canvas.Bits(), kBitsLength) != 0)
			different++;

		for (int32 i = 0; i < kFaceCount && i <= pass; i++) {
			const bigtime_t time
				= canvas.Draw(test_font(size, kFaces[i]), kPixelText);
			if (i == creator)
				cached += time;
			if (memcmp(expected[i], canvas.Bits(), kBitsLength) != 0)
				different++;
		}
	}

	if (memcmp(expected[0], white, kBitsLength) == 0
		|| memcmp(expected[0], expected[1], kBitsLength) == 0
		|| memcmp(expected[0], expected[2], kBitsLength) == 0
		|| memcmp(expected[1], expected[2], kBitsLength) == 0) {
		finish(kCannotRun, "the text or its lines are not drawn");
	}

	printf("pixels: size %g: new entry %lld us, cached %lld us, %d different\n",
		size, (long long)loaded / (kFaceCount + 1),
		(long long)cached / (kFaceCount + 1), (int)different);
	check(different == 0, "text looks the same from new and cached entries");
}


// #pragma mark - parallel


static status_t
load_fonts(void*)
{
	Canvas canvas;
	BFont font = test_font(next_size());
	while (!sStopLoading) {
		// Without a request of the application, which would have to wait for
		// those of the main thread, and the other way round.
		font.SetSize(next_size());
		canvas.Draw(font, "i");
		atomic_add(&sLoaded, 1);
	}
	return B_OK;
}


static void
measure_widths(const char* what)
{
	const BFont font = test_font(next_size());
	time_width(font);

	bigtime_t total = 0;
	bigtime_t slowest = 0;
	int32 count = 0;
	const int32 loadedBefore = atomic_get(&sLoaded);
	const bigtime_t end = system_time() + 1000000;
	while (system_time() < end) {
		const bigtime_t time = time_width(font);
		total += time;
		slowest = max_c(slowest, time);
		count++;
	}
	printf("parallel: %s: cached text %.1f us on average, %lld us at most; "
		"%d fonts loaded\n", what, (double)total / count, (long long)slowest,
		(int)(atomic_get(&sLoaded) - loadedBefore));
	fflush(stdout);
}


static void
measure_parallel()
{
	// The drawing thread of a bitmap in app_server loads the fonts, while that
	// of the application measures text.
	measure_widths("alone");
	thread_id thread = spawn_thread(load_fonts, "load fonts",
		B_NORMAL_PRIORITY, NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start a thread");
	measure_widths("while loading fonts");
	sStopLoading = true;
	status_t result;
	wait_for_thread(thread, &result);
}


int
main()
{
	sStart = system_time();
	atomic_set64(&sLastAnswer, sStart);
	sNextSize = (int32)(real_time_clock_usecs() / 1000 % 0x7ffff);

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-GlyphCacheTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));

	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	const bigtime_t limit = measure_limit();

	use_in_turn("capacity", 10, limit);
	use_in_turn("capacity", 20, limit);
	use_in_turn("capacity", 40, limit);
	const int32 cached = use_in_turn("capacity", 60, limit);
	if (sizeof(void*) > 4)
		check(cached == 60, "60 fonts are cached");
	use_in_turn("capacity", kMaxFonts, limit);

	check_uptime(limit);
	check_faces();

	use_in_turn("fallback", 4, limit, kFallbackText);
	use_in_turn("fallback", 12, limit, kFallbackText);
	use_in_turn("fallback", 24, limit, kFallbackText);

	measure_parallel();

	// Glyphs are bitmaps up to a size of 30, and outlines above.
	check_pixels(11.5f);
	check_pixels(24);
	check_pixels(36);

	printf("%.1f s in all\n", (system_time() - sStart) / 1000000.0);
	finish(sPassed ? kPassed : kFailed, "%s", sPassed
		? "app_server keeps the fonts it needs"
		: "see the checks above");
	return kCannotRun;
}
