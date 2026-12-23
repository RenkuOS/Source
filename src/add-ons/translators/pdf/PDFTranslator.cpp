/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "PDFTranslator.h"

#include <Catalog.h>
#include <File.h>
#include <image.h>
#include <Message.h>

#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <new>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ConfigView.h"
#include "PDFHelper.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "PDFTranslator"


static const translation_format sInputFormats[] = {
	{ PDF_FORMAT, B_TRANSLATOR_BITMAP, 0.6f, 0.6f,
		"application/pdf", "PDF document" },
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 0.6f, 0.6f,
		"image/x-be-bitmap", "Be Bitmap Format (PDFTranslator)" }
};

static const translation_format sOutputFormats[] = {
	{ B_TRANSLATOR_BITMAP, B_TRANSLATOR_BITMAP, 0.6f, 0.6f,
		"image/x-be-bitmap", "Be Bitmap Format (PDFTranslator)" },
	{ PDF_FORMAT, B_TRANSLATOR_BITMAP, 0.6f, 0.6f,
		"application/pdf", "PDF document" }
};

static const TranSetting sDefaultSettings[] = {
	{ PDF_SETTING_DPI, TRAN_SETTING_INT32, 150 }
};


/*!	Finds the file this code was loaded from: the add-on in an application,
	the translator itself when it was started by the user.
*/
static status_t
get_own_path(char* path, size_t size)
{
	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		addr_t address = (addr_t)&get_own_path;
		if (address >= (addr_t)info.text
			&& address < (addr_t)info.text + info.text_size) {
			return strlcpy(path, info.name, size) < size
				? B_OK : B_NAME_TOO_LONG;
		}
	}
	return B_ENTRY_NOT_FOUND;
}


/*!	The helper needs a file it can read at any position. */
static status_t
copy_to_file(BPositionIO* source, FILE* file)
{
	// not until Read() returns 0: at its end, BBitmapStream returns an error
	off_t size;
	status_t status = source->GetSize(&size);
	if (status != B_OK)
		return status;
	size -= source->Position();

	char buffer[65536];
	while (size > 0) {
		ssize_t bytesRead = source->Read(buffer,
			std::min(size, (off_t)sizeof(buffer)));
		if (bytesRead <= 0)
			return bytesRead < 0 ? bytesRead : B_IO_ERROR;
		if (fwrite(buffer, 1, bytesRead, file) != (size_t)bytesRead)
			return B_DEVICE_FULL;
		size -= bytesRead;
	}
	return fflush(file) == 0 ? B_OK : B_DEVICE_FULL;
}


static bool
read_pipe(int fd, void* data, size_t size)
{
	uint8* bytes = (uint8*)data;
	while (size > 0) {
		ssize_t bytesRead = read(fd, bytes, size);
		if (bytesRead < 0 && errno == EINTR)
			continue;
		if (bytesRead <= 0)
			return false;
		bytes += bytesRead;
		size -= bytesRead;
	}
	return true;
}


/*!	Runs the helper on \a input and writes its output to \a target. The first
	of the \a arguments is filled in here. With \a _pageCount, the output starts
	with the number of pages.
*/
static status_t
run_helper(const char** arguments, int input, BPositionIO* target,
	int32* _pageCount)
{
	char path[B_PATH_NAME_LENGTH];
	status_t status = get_own_path(path, sizeof(path));
	if (status != B_OK)
		return status;
	arguments[0] = path;

	int output[2];
	if (pipe2(output, O_CLOEXEC) != 0)
		return errno;

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_adddup2(&actions, input, STDIN_FILENO);
	posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
	pid_t helper;
	int error = posix_spawn(&helper, path, &actions, NULL,
		(char**)arguments, environ);
	posix_spawn_file_actions_destroy(&actions);
	close(output[1]);
	if (error != 0) {
		close(output[0]);
		return error;
	}

	// The helper limits its own time and memory, so this ends.
	if (_pageCount != NULL
		&& !read_pipe(output[0], _pageCount, sizeof(*_pageCount))) {
		status = B_BAD_DATA;
	}
	char buffer[65536];
	while (status == B_OK) {
		ssize_t bytesRead = read(output[0], buffer, sizeof(buffer));
		if (bytesRead < 0 && errno == EINTR)
			continue;
		if (bytesRead <= 0) {
			if (bytesRead < 0)
				status = errno;
			break;
		}
		ssize_t written = target->Write(buffer, bytesRead);
		if (written != bytesRead)
			status = written < 0 ? written : B_DEVICE_FULL;
	}
	// ends the helper if it is still writing
	close(output[0]);

	int result;
	pid_t pid;
	do {
		pid = waitpid(helper, &result, 0);
	} while (pid < 0 && errno == EINTR);
	if (status == B_OK && (pid != helper || !WIFEXITED(result)
			|| WEXITSTATUS(result) != 0)) {
		status = B_BAD_DATA;
	}
	return status;
}


PDFTranslator::PDFTranslator()
	:
	BaseTranslator(B_TRANSLATE("PDF documents"),
		B_TRANSLATE("PDF document translator"), PDF_TRANSLATOR_VERSION,
		sInputFormats, B_COUNT_OF(sInputFormats),
		sOutputFormats, B_COUNT_OF(sOutputFormats),
		"PDFTranslator_Settings", sDefaultSettings,
		B_COUNT_OF(sDefaultSettings), B_TRANSLATOR_BITMAP, PDF_FORMAT)
{
}


status_t
PDFTranslator::DerivedIdentify(BPositionIO* source,
	const translation_format* /*format*/, BMessage* /*extension*/,
	translator_info* info, uint32 outType)
{
	if (outType != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	// only at the start, like the file type: a text about PDF files is not one
	char magic[5];
	if (source->ReadAt(source->Position(), magic, sizeof(magic))
			!= (ssize_t)sizeof(magic)
		|| memcmp(magic, "%PDF-", sizeof(magic)) != 0) {
		return B_NO_TRANSLATOR;
	}

	info->type = sInputFormats[0].type;
	info->group = sInputFormats[0].group;
	info->quality = sInputFormats[0].quality;
	info->capability = sInputFormats[0].capability;
	strlcpy(info->name, sInputFormats[0].name, sizeof(info->name));
	strlcpy(info->MIME, sInputFormats[0].MIME, sizeof(info->MIME));
	return B_OK;
}


status_t
PDFTranslator::DerivedTranslate(BPositionIO* source,
	const translator_info* /*info*/, BMessage* extension, uint32 outType,
	BPositionIO* target, int32 baseType)
{
	const bool reading = baseType == 0 && outType == B_TRANSLATOR_BITMAP;
	if (!reading && (baseType != 1 || outType != PDF_FORMAT))
		return B_NO_TRANSLATOR;

	int32 index = 1;
	const char* mode = PDF_READ_ALL;
	if (extension != NULL) {
		index = extension->GetInt32(B_TRANSLATOR_EXT_DOCUMENT_INDEX, 1);
		if (extension->GetBool(B_TRANSLATOR_EXT_HEADER_ONLY, false))
			mode = PDF_READ_HEADER;
		else if (extension->GetBool(B_TRANSLATOR_EXT_DATA_ONLY, false))
			mode = PDF_READ_DATA;
	}
	char page[16];
	char dpi[16];
	snprintf(page, sizeof(page), "%" B_PRId32, index);
	snprintf(dpi, sizeof(dpi), "%" B_PRId32,
		std::min(std::max(fSettings->SetGetInt32(PDF_SETTING_DPI),
			(int32)PDF_MIN_DPI), (int32)PDF_MAX_DPI));
	const char* readArguments[] = { NULL, PDF_HELPER_READ, page, dpi, mode,
		NULL };
	const char* writeArguments[] = { NULL, PDF_HELPER_WRITE, dpi, NULL };
	const char** arguments = reading ? readArguments : writeArguments;

	int32 pageCount = 0;
	int32* pageCountPointer = reading ? &pageCount : NULL;
	status_t status;
	BFile* file = dynamic_cast<BFile*>(source);
	int input = file != NULL && file->Position() == 0 ? file->Dup() : -1;
	if (input >= 0) {
		status = run_helper(arguments, input, target, pageCountPointer);
		close(input);
	} else {
		FILE* copy = tmpfile();
		if (copy == NULL)
			return errno;
		status = copy_to_file(source, copy);
		if (status == B_OK) {
			status = run_helper(arguments, fileno(copy), target,
				pageCountPointer);
		}
		fclose(copy);
	}

	if (status == B_OK && reading && extension != NULL) {
		extension->RemoveName(B_TRANSLATOR_EXT_DOCUMENT_COUNT);
		extension->AddInt32(B_TRANSLATOR_EXT_DOCUMENT_COUNT, pageCount);
	}
	return status;
}


BView*
PDFTranslator::NewConfigView(TranslatorSettings* settings)
{
	return new(std::nothrow) ConfigView(settings);
}


BTranslator*
make_nth_translator(int32 n, image_id /*you*/, uint32 /*flags*/, ...)
{
	if (n != 0)
		return NULL;
	return new(std::nothrow) PDFTranslator();
}
