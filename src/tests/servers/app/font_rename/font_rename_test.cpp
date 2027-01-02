/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	\file font_rename_test.cpp
	\brief Renames a font file in the user's font directory, and checks that
		the running app_server still answers font requests, and still finds
		the file of that font.

	The font is a copy of an installed one that gets a family name of its own,
	since app_server ignores a second font with the same family and style.
	A font size that wasn't used before makes app_server open the file again.

	Exits with 0 if app_server is correct, 1 if it isn't, and 2 if the test
	could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Application.h>
#include <FindDirectory.h>
#include <Font.h>
#include <OS.h>


static const char* const kSourcePath
	= "/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf";
static const char* const kSourceFamily = "Noto Sans";
static const char* const kStyle = "Regular";
static const char* const kText = "Will it fit?";
static const float kFirstSize = 12;
static const float kNewSize = 37;
static const off_t kMaxFontSize = 32 * 1024 * 1024;

// app_server needs well below a second for any step here. The limits are this
// long so that a slow or busy machine isn't mistaken for a hanging app_server.
static const bigtime_t kPollLimit = 10 * 1000000LL;
static const bigtime_t kHangLimit = 2 * kPollLimit;
	// leaves the last request of a poll at least kPollLimit to return

enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static char sStagedPath[B_PATH_NAME_LENGTH];
static char sFirstPath[B_PATH_NAME_LENGTH];
static char sSecondPath[B_PATH_NAME_LENGTH];

static const char* volatile sStep = "connecting to app_server";
static volatile bigtime_t sHangTime;
static volatile int sHangResult = kCannotRun;


static void
remove_files()
{
	unlink(sStagedPath);
	unlink(sFirstPath);
	unlink(sSecondPath);
}


/*!	Ends the test from any thread, even if app_server never answers the main
	thread again.
*/
static void
finish(int result)
{
	remove_files();
	printf("%s\n", result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN");
	fflush(stdout);
	_exit(result);
}


static void
interrupted(int)
{
	remove_files();
	_exit(kCannotRun);
}


static void
begin_step(const char* step, int hangResult)
{
	sHangTime = system_time() + kHangLimit;
		// first, so that the old limit can't end the new step
	sStep = step;
	sHangResult = hangResult;
}


static status_t
watchdog(void*)
{
	while (system_time() < sHangTime)
		snooze(100000);

	printf("%s: no answer from app_server within %d s\n", sStep,
		(int)(kHangLimit / 1000000));
	finish(sHangResult);
	return B_OK;
}


static void
require(bool condition, const char* what)
{
	if (condition)
		return;

	printf("setup: cannot %s\n", what);
	finish(kCannotRun);
}


static uint32
read_big_endian(const uint8* data, int bytes)
{
	uint32 value = 0;
	for (int i = 0; i < bytes; i++)
		value = value << 8 | data[i];
	return value;
}


static uint8*
write_big_endian(uint8* data, uint32 value, int bytes)
{
	for (int i = bytes; i-- > 0; value >>= 8)
		data[i] = (uint8)value;
	return data + bytes;
}


/*!	Writes a TrueType name table that has nothing but a family and a style.
	\return The size of the table.
*/
static size_t
write_name_table(uint8* table, const char* family, const char* style)
{
	const char* const names[] = { family, style };
	const uint32 stringsOffset = 6 + 2 * 12;

	uint8* record = write_big_endian(table, 0, 2);
	record = write_big_endian(record, 2, 2);
	record = write_big_endian(record, stringsOffset, 2);

	uint8* strings = table + stringsOffset;
	uint8* string = strings;
	for (int i = 0; i < 2; i++) {
		const size_t length = strlen(names[i]);
		record = write_big_endian(record, 3, 2);
			// platform: Windows
		record = write_big_endian(record, 1, 2);
			// encoding: UTF-16
		record = write_big_endian(record, 0x409, 2);
			// language: English
		record = write_big_endian(record, i + 1, 2);
			// name ID: 1 is the family, 2 the style
		record = write_big_endian(record, 2 * length, 2);
		record = write_big_endian(record, string - strings, 2);
		for (size_t j = 0; j < length; j++)
			string = write_big_endian(string, (uint8)names[i][j], 2);
	}

	return string - table;
}


/*!	Copies the installed font to \a path, with \a family as its family name.
	The new name table is appended, and the old one just isn't used anymore.
*/
static void
copy_font(const char* path, const char* family)
{
	FILE* source = fopen(kSourcePath, "rb");
	struct stat stat;
	require(source != NULL && fstat(fileno(source), &stat) == 0,
		"open the installed font");
	require(stat.st_size > 12 && stat.st_size <= kMaxFontSize,
		"use an installed font of this size");

	const size_t size = stat.st_size;
	const size_t tableOffset = (size + 3) & ~(size_t)3;
	uint8* data = (uint8*)calloc(1, tableOffset + 1024);
	require(data != NULL, "allocate the font");
	require(fread(data, 1, size, source) == size, "read the installed font");
	fclose(source);

	const size_t tableSize = write_name_table(data + tableOffset, family,
		kStyle);

	bool found = false;
	const uint32 tableCount = read_big_endian(data + 4, 2);
	for (uint32 i = 0; i < tableCount && 12 + (i + 1) * 16 <= size; i++) {
		uint8* entry = data + 12 + i * 16;
		if (memcmp(entry, "name", 4) == 0) {
			write_big_endian(entry + 8, tableOffset, 4);
			write_big_endian(entry + 12, tableSize, 4);
			found = true;
		}
	}
	require(found, "find the name table of the installed font");

	FILE* copy = fopen(path, "wb");
	require(copy != NULL, "create the font file");
	const size_t written = fwrite(data, 1, tableOffset + tableSize, copy);
	require(fclose(copy) == 0 && written == tableOffset + tableSize,
		"write the font file");
	free(data);
}


/*!	Asks app_server for the font until the result is \a expected.
	\return Whether it was, before the time was up.
*/
static bool
wait_for_font(BFont& font, const char* family, status_t expected)
{
	const bigtime_t start = system_time();
	status_t status;
	do {
		status = font.SetFamilyAndStyle(family, kStyle);
		if (status == expected)
			break;
		snooze(100000);
	} while (system_time() - start < kPollLimit);

	printf("%s: \"%s\" after %d ms, expected \"%s\"\n", sStep,
		strerror(status), (int)((system_time() - start) / 1000),
		strerror(expected));
	return status == expected;
}


static float
width_at(BFont font, float size)
{
	font.SetSize(size);
	return font.StringWidth(kText);
}


int
main()
{
	signal(SIGHUP, interrupted);
	signal(SIGINT, interrupted);
	signal(SIGTERM, interrupted);

	begin_step("setup", kCannotRun);
	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	require(thread >= 0 && resume_thread(thread) == B_OK,
		"start the watchdog");

	BApplication app("application/x-vnd.Renku-FontRenameTest");

	// app_server creates and watches this directory when it starts.
	char data[B_PATH_NAME_LENGTH];
	char fonts[B_PATH_NAME_LENGTH];
	require(find_directory(B_USER_NONPACKAGED_DATA_DIRECTORY, -1, false, data,
			sizeof(data)) == B_OK
		&& find_directory(B_USER_NONPACKAGED_FONTS_DIRECTORY, -1, false, fonts,
			sizeof(fonts)) == B_OK, "find the user's font directory");

	font_family family;
	snprintf(family, sizeof(family), "FontRename%" B_PRId64,
		real_time_clock_usecs());
	snprintf(sStagedPath, sizeof(sStagedPath), "%s/%s.ttf", data, family);
	snprintf(sFirstPath, sizeof(sFirstPath), "%s/%s-1.ttf", fonts, family);
	snprintf(sSecondPath, sizeof(sSecondPath), "%s/%s-2.ttf", fonts, family);

	BFont installed;
	require(installed.SetFamilyAndStyle(kSourceFamily, kStyle) == B_OK,
		"get the installed font from app_server");
	const float firstWidth = width_at(installed, kFirstSize);
	const float newWidth = width_at(installed, kNewSize);
	require(firstWidth > 0 && newWidth > firstWidth,
		"measure with the installed font");

	// Only a complete file may show up in the font directory.
	copy_font(sStagedPath, family);
	require(rename(sStagedPath, sFirstPath) == 0,
		"move the font file into the font directory");

	begin_step("add font", kCannotRun);
	BFont font;
	require(wait_for_font(font, family, B_OK),
		"get app_server to add the font");
	const float width = width_at(font, kFirstSize);
	printf("before rename: width at size %g is %g, expected %g\n", kFirstSize,
		width, firstWidth);
	require(width == firstWidth, "measure with the added font");

	begin_step("load after rename", kFailed);
	require(rename(sFirstPath, sSecondPath) == 0, "rename the font file");

	// There is no telling when app_server has handled the rename. Until then,
	// it's right that it can't open the file, so try more than once.
	const bigtime_t start = system_time();
	float renamedWidth;
	do {
		snooze(500000);
		renamedWidth = width_at(font, kNewSize);
	} while (renamedWidth != newWidth && system_time() - start < kPollLimit);
	printf("%s: width at size %g is %g after %d ms, expected %g\n", sStep,
		kNewSize, renamedWidth, (int)((system_time() - start) / 1000),
		newWidth);
	if (renamedWidth != newWidth)
		finish(kFailed);

	begin_step("find after rename", kFailed);
	if (!wait_for_font(font, family, B_OK))
		finish(kFailed);

	// app_server must still know which file the font belongs to.
	begin_step("remove font", kFailed);
	require(unlink(sSecondPath) == 0, "delete the font file");
	if (!wait_for_font(font, family, B_NAME_NOT_FOUND))
		finish(kFailed);

	finish(kPassed);
}
