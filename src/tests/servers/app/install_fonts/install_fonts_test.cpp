/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file install_fonts_test.cpp
	\brief Tests that app_server answers font requests while fonts are being
		installed, and finds all of the new fonts.

	Copies an installed font several times into a new folder in the user's font
	directory. Each copy gets a family name of its own, since app_server ignores
	a second font with the same family and style. Meanwhile, the main thread
	asks app_server for the new fonts, and measures how long the answers take.

	Another font is written with a long pause, and gets its final name only
	afterwards, like a download. In the end, all files are removed, and the
	fonts must be gone, too.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Application.h>
#include <Autolock.h>
#include <FindDirectory.h>
#include <Font.h>
#include <Locker.h>
#include <OS.h>

#include <AppServerLink.h>


enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

static const char* const kSourcePath
	= "/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf";
static const char* const kStyle = "Regular";
static const off_t kMaxFontSize = 8 * 1024 * 1024;

// An app_server that waits 100 ms for each file stalls for 2 seconds.
static const int32 kFontCount = 20;
static const bigtime_t kMaxStalled = 500000;
// Faster answers than this are not counted as stalled.
static const bigtime_t kStalled = 50000;

// So little of the font that it cannot be opened.
static const size_t kFirstPart = 8192;
static const bigtime_t kPause = 1000000;

// Each step takes about a second at most. The rest is for a slow machine under
// load.
static const bigtime_t kStepTimeout = 10 * 1000000LL;
static const bigtime_t kTimeout = 50 * 1000000LL;

static team_id sServer = -1;
static int32 sFailResult = kCannotRun;
	// what it means if app_server crashes or hangs now
static int32 sFinished;
static volatile sig_atomic_t sInterrupted;

static BLocker sFilesLock("files");
static char sFolder[B_PATH_NAME_LENGTH];
static bool sFolderCreated;
static bool sFilesRemoved;

// the source font, without its name table
static uint8* sFontData;
static size_t sFontSize;


//!	Removes the folder with all files, and makes sure that no more are created.
static void
remove_files()
{
	BAutolock locker(sFilesLock);
	sFilesRemoved = true;
	if (!sFolderCreated)
		return;

	DIR* dir = opendir(sFolder);
	if (dir != NULL) {
		while (dirent* entry = readdir(dir)) {
			if (strcmp(entry->d_name, ".") != 0
				&& strcmp(entry->d_name, "..") != 0)
				unlinkat(dirfd(dir), entry->d_name, 0);
		}
		closedir(dir);
	}

	if (rmdir(sFolder) == 0)
		sFolderCreated = false;
	else
		printf("cannot remove \"%s\": %s\n", sFolder, strerror(errno));
}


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

	remove_files();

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
interrupted(int)
{
	sInterrupted = 1;
		// the watchdog does the rest
}


static void
check_server()
{
	// By default, debug_server doesn't kill a crashed app_server, but keeps it
	// in a debugger on the console.
	team_info info;
	if (get_team_info(sServer, &info) != B_OK)
		finish(atomic_get(&sFailResult), "app_server is gone");
	if (info.debugger_nub_thread >= 0)
		finish(atomic_get(&sFailResult), "app_server is in the debugger");
}


static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kTimeout;
	while (system_time() < end) {
		snooze(100000);
		if (sInterrupted)
			finish(kCannotRun, "interrupted");
		if (sServer >= 0)
			check_server();
	}
	finish(atomic_get(&sFailResult), "not done after %d s",
		(int)(kTimeout / 1000000));
	return B_OK;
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
write_name_table(uint8* table, const char* family)
{
	const char* const names[] = { family, kStyle };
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


/*!	Reads the source font, and lets it expect its name table at the end of the
	file, where write_font() puts it. All family names must have the same length
	as \a family.
*/
static void
read_source_font(const char* family)
{
	const int fd = open(kSourcePath, O_RDONLY);
	struct stat stat;
	if (fd < 0 || fstat(fd, &stat) != 0)
		finish(kCannotRun, "cannot open \"%s\"", kSourcePath);
	if (stat.st_size <= (off_t)kFirstPart || stat.st_size > kMaxFontSize)
		finish(kCannotRun, "the source font has an unexpected size");

	const size_t size = stat.st_size;
	sFontSize = (size + 3) & ~(size_t)3;
	sFontData = (uint8*)calloc(1, sFontSize);
	if (sFontData == NULL || read(fd, sFontData, size) != (ssize_t)size)
		finish(kCannotRun, "cannot read the source font");
	close(fd);

	uint8 table[1024];
	const size_t tableSize = write_name_table(table, family);
	const int tableCount = sFontData[4] << 8 | sFontData[5];
	for (int i = 0; i < tableCount && 12 + (i + 1) * 16 <= (int)kFirstPart;
			i++) {
		uint8* entry = sFontData + 12 + i * 16;
		if (memcmp(entry, "name", 4) == 0) {
			write_big_endian(entry + 8, sFontSize, 4);
			write_big_endian(entry + 12, tableSize, 4);
			return;
		}
	}
	finish(kCannotRun, "the source font has no name table");
}


static void
get_path(char* path, const char* name)
{
	snprintf(path, B_PATH_NAME_LENGTH, "%s/%s", sFolder, name);
}


static int
create_file(const char* path)
{
	BAutolock locker(sFilesLock);
	if (sFilesRemoved)
		return -1;
	return open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
}


//!	Writes a font to our folder, and waits for \a pause after the first part.
static void
write_font(const char* name, const char* family, bigtime_t pause)
{
	uint8 table[1024];
	const ssize_t tableSize = write_name_table(table, family);
	const ssize_t restSize = sFontSize - kFirstPart;

	char path[B_PATH_NAME_LENGTH];
	get_path(path, name);
	const int fd = create_file(path);
	bool written = fd >= 0
		&& write(fd, sFontData, kFirstPart) == (ssize_t)kFirstPart;
	if (pause > 0)
		snooze(pause);
	written = written && write(fd, sFontData + kFirstPart, restSize) == restSize
		&& write(fd, table, tableSize) == tableSize;
	if (!written || close(fd) != 0)
		finish(kCannotRun, "cannot write \"%s\": %s", path, strerror(errno));
}


static void
get_family(font_family family, bigtime_t id, int32 index)
{
	snprintf(family, sizeof(font_family), "InstallFonts%" B_PRIdBIGTIME "-%02d",
		id, (int)index);
}


static status_t
write_fonts(void* _id)
{
	const bigtime_t id = *(bigtime_t*)_id;
	for (int32 i = 1; i <= kFontCount; i++) {
		font_family family;
		get_family(family, id, i);
		char name[B_FILE_NAME_LENGTH];
		snprintf(name, sizeof(name), "%02d.ttf", (int)i);
		write_font(name, family, 0);
	}
	return B_OK;
}


/*!	Asks app_server for fonts until it has all of them, or none.
	\param _stalled is set to the total time of all slow answers.
	\return Whether that was the case before the time was up.
*/
static bool
wait_for_fonts(const char* step, bigtime_t id, int32 first, int32 last,
	bool available, bigtime_t* _stalled = NULL)
{
	const bigtime_t start = system_time();
	bigtime_t stalled = 0;
	bigtime_t longest = 0;
	int32 index = first;
	while (index <= last && system_time() - start < kStepTimeout) {
		font_family family;
		get_family(family, id, index);

		BFont font;
		const bigtime_t requestStart = system_time();
		const status_t status = font.SetFamilyAndStyle(family, kStyle);
		const bigtime_t duration = system_time() - requestStart;

		if (duration >= kStalled)
			stalled += duration;
		longest = max_c(longest, duration);

		if ((status == B_OK) == available)
			index++;
		else
			snooze(1000);
	}
	check_server();
		// without it, no font is available

	printf("%s: %d of %d fonts %s after %d ms, longest answer %.1f ms, "
		"%d ms in slow answers\n", step, (int)(index - first),
		(int)(last - first + 1), available ? "available" : "gone",
		(int)((system_time() - start) / 1000), longest / 1000.0,
		(int)(stalled / 1000));
	fflush(stdout);

	if (_stalled != NULL)
		*_stalled = stalled;
	return index > last;
}


int
main()
{
	signal(SIGHUP, interrupted);
	signal(SIGINT, interrupted);
	signal(SIGTERM, interrupted);
	signal(SIGPIPE, SIG_IGN);

	thread_id thread = spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the watchdog");

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-InstallFontsTest", &status);
	if (status != B_OK)
		finish(kCannotRun, "cannot connect: %s", strerror(status));
	{
		BPrivate::AppServerLink link;
		sServer = link.TargetTeam();
	}
	if (sServer < 0)
		finish(kCannotRun, "cannot find app_server");

	bigtime_t id = real_time_clock_usecs();
	font_family family;
	get_family(family, id, 0);
	read_source_font(family);

	// app_server creates and watches this directory when it starts.
	char fonts[B_PATH_NAME_LENGTH];
	if (find_directory(B_USER_NONPACKAGED_FONTS_DIRECTORY, -1, false, fonts,
			sizeof(fonts)) != B_OK)
		finish(kCannotRun, "cannot find the user's font directory");
	snprintf(sFolder, sizeof(sFolder), "%s/%s", fonts, family);
	{
		BAutolock locker(sFilesLock);
		sFolderCreated = !sFilesRemoved && mkdir(sFolder, 0755) == 0;
	}
	if (!sFolderCreated)
		finish(kCannotRun, "cannot create \"%s\"", sFolder);

	// Once this font is available, app_server watches the new folder.
	write_font("00.ttf", family, 0);
	atomic_set(&sFailResult, kFailed);
	if (!wait_for_fonts("new folder", id, 0, 0, true))
		finish(kFailed, "app_server doesn't find a font in a new folder");

	const char* failure = NULL;

	thread = spawn_thread(write_fonts, "write fonts", B_NORMAL_PRIORITY, &id);
	if (thread < 0 || resume_thread(thread) != B_OK)
		finish(kCannotRun, "cannot start the thread that writes the fonts");
	bigtime_t stalled;
	if (!wait_for_fonts("many fonts", id, 1, kFontCount, true, &stalled))
		failure = "app_server doesn't find all fonts";
	else if (stalled > kMaxStalled)
		failure = "font requests wait while fonts are installed";
	wait_for_thread(thread, &status);

	// A file that is gone before app_server can look at it.
	const int32 goneIndex = kFontCount + 1;
	const int32 slowIndex = kFontCount + 2;
	char path[B_PATH_NAME_LENGTH];
	get_family(family, id, goneIndex);
	write_font("gone.ttf", family, 0);
	get_path(path, "gone.ttf");
	unlink(path);

	get_family(family, id, slowIndex);
	write_font("slow.part", family, kPause);
	get_path(path, "slow.part");
	char finalPath[B_PATH_NAME_LENGTH];
	get_path(finalPath, "slow.ttf");
	if (rename(path, finalPath) != 0)
		finish(kCannotRun, "cannot rename the font file");
	if (!wait_for_fonts("slow file", id, slowIndex, slowIndex, true)
		&& failure == NULL)
		failure = "app_server doesn't find a font that is written slowly";
	if (!wait_for_fonts("removed file", id, goneIndex, goneIndex, false)
		&& failure == NULL)
		failure = "app_server has a font whose file was removed at once";

	remove_files();
	if (!wait_for_fonts("all removed", id, 0, slowIndex, false)
		&& failure == NULL)
		failure = "app_server keeps fonts whose files were removed";

	if (failure != NULL)
		finish(kFailed, "%s", failure);
	finish(kPassed, "app_server answers while it finds all new fonts");
	return kCannotRun;
}
