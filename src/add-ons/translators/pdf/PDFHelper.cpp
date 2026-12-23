/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "PDFHelper.h"

#include <ByteOrder.h>
#include <FindDirectory.h>
#include <OS.h>
#include <Path.h>
#include <TranslatorFormats.h>

#include <algorithm>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fpdf_edit.h>
#include <fpdf_formfill.h>
#include <fpdf_save.h>
#include <fpdfview.h>


static const double kMaxPixels = 64 * 1024 * 1024;
static const double kMaxSide = 65536;
static const int kMaxPages = 10000;
// PDF pages may not be larger than this many points (200 inches)
static const double kMaxPageSide = 14400;

static const uint64 kMaxMemory = 1536 * 1024 * 1024;
static const bigtime_t kMaxTime = 60 * 1000000LL;


/*!	Ends the process when it uses too much memory or time. PDFium cannot be
	interrupted everywhere, so this does not ask it.
*/
static status_t
watchdog(void*)
{
	const bigtime_t end = system_time() + kMaxTime;
	while (system_time() < end) {
		uint64 memory = 0;
		area_info info;
		ssize_t cookie = 0;
		while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
			memory += info.ram_size;
		if (memory > kMaxMemory)
			break;
		snooze(20000);
	}
	_exit(1);
}


static bool
write_all(const void* data, size_t size)
{
	const uint8* bytes = (const uint8*)data;
	while (size > 0) {
		ssize_t written = write(STDOUT_FILENO, bytes, size);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			return false;
		bytes += written;
		size -= written;
	}
	return true;
}


static bool
read_all_at(off_t position, void* data, size_t size)
{
	uint8* bytes = (uint8*)data;
	while (size > 0) {
		ssize_t bytesRead = pread(STDIN_FILENO, bytes, size, position);
		if (bytesRead < 0 && errno == EINTR)
			continue;
		if (bytesRead <= 0)
			return false;
		bytes += bytesRead;
		position += bytesRead;
		size -= bytesRead;
	}
	return true;
}


static int
get_block(void*, unsigned long position, unsigned char* buffer,
	unsigned long size)
{
	return read_all_at(position, buffer, size);
}


static int
write_block(FPDF_FILEWRITE*, const void* data, unsigned long size)
{
	return write_all(data, size);
}


static void
init_pdfium()
{
	// where to look for fonts that a PDF names but does not contain
	static const directory_which kDirectories[] = {
		B_USER_NONPACKAGED_FONTS_DIRECTORY, B_USER_FONTS_DIRECTORY,
		B_SYSTEM_NONPACKAGED_FONTS_DIRECTORY, B_SYSTEM_FONTS_DIRECTORY
	};
	static BPath paths[B_COUNT_OF(kDirectories)];
	static const char* fontPaths[B_COUNT_OF(kDirectories) + 1];
	int32 count = 0;
	for (size_t i = 0; i < B_COUNT_OF(kDirectories); i++) {
		if (find_directory(kDirectories[i], &paths[i]) == B_OK)
			fontPaths[count++] = paths[i].Path();
	}

	FPDF_LIBRARY_CONFIG config = {};
	config.version = 2;
	config.m_pUserFontPaths = fontPaths;
	FPDF_InitLibraryWithConfig(&config);
}


static int
read_pdf(int32 pageNumber, int32 dpi, const char* mode)
{
	struct stat stat;
	if (fstat(STDIN_FILENO, &stat) != 0)
		return 1;
	FPDF_FILEACCESS access = {};
	access.m_FileLen = stat.st_size;
	access.m_GetBlock = &get_block;
	FPDF_DOCUMENT document = FPDF_LoadCustomDocument(&access, NULL);
	if (document == NULL)
		return 1;

	// The count is what the file says, which can be a million in 300 bytes, and
	// ShowImage makes a menu item for each page.
	const int32 pageCount = std::min(FPDF_GetPageCount(document), kMaxPages);
	FPDF_PAGE page = FPDF_LoadPage(document, pageNumber - 1);
	if (page == NULL)
		return 1;

	const double pageWidth = FPDF_GetPageWidthF(page);
	const double pageHeight = FPDF_GetPageHeightF(page);
	if (!(pageWidth > 0) || !(pageHeight > 0) || !isfinite(pageWidth)
		|| !isfinite(pageHeight)) {
		return 1;
	}
	// a page that would be too large gets a lower resolution
	const double scale = std::min(dpi / 72.0,
		std::min((kMaxSide - 1) / std::max(pageWidth, pageHeight),
			sqrt(kMaxPixels / pageWidth / pageHeight)));
	const int32 width = std::max(1L, lround(pageWidth * scale));
	const int32 height = std::max(1L, lround(pageHeight * scale));

	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds.Set(0, 0, width - 1, height - 1);
	header.rowBytes = width * 4;
	header.colors = B_RGB32;
	header.dataSize = header.rowBytes * height;
	const size_t dataSize = header.dataSize;
	swap_data(B_UINT32_TYPE, &header, sizeof(header), B_SWAP_HOST_TO_BENDIAN);

	if (!write_all(&pageCount, sizeof(pageCount))
		|| (strcmp(mode, PDF_READ_DATA) != 0
			&& !write_all(&header, sizeof(header)))) {
		return 1;
	}
	if (strcmp(mode, PDF_READ_HEADER) == 0)
		return 0;

	void* bits = malloc(dataSize);
	if (bits == NULL)
		return 1;
	FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(width, height, FPDFBitmap_BGRx,
		bits, width * 4);
	if (bitmap == NULL)
		return 1;
	FPDFBitmap_FillRect(bitmap, 0, 0, width, height, 0xffffffff);
	FPDF_RenderPageBitmap(bitmap, page, 0, 0, width, height, 0, FPDF_ANNOT);

	// the contents of form fields are not part of the page
	FPDF_FORMFILLINFO formInfo = {};
	formInfo.version = 1;
	FPDF_FORMHANDLE form = FPDFDOC_InitFormFillEnvironment(document,
		&formInfo);
	if (form != NULL) {
		FPDF_SetFormFieldHighlightAlpha(form, 0);
		FPDF_FFLDraw(form, bitmap, page, 0, 0, width, height, 0, FPDF_ANNOT);
	}

	return write_all(bits, dataSize) ? 0 : 1;
}


static int
write_pdf(int32 dpi)
{
	TranslatorBitmap header;
	if (!read_all_at(0, &header, sizeof(header)))
		return 1;
	swap_data(B_UINT32_TYPE, &header, sizeof(header), B_SWAP_BENDIAN_TO_HOST);

	// B_RGB32 has no alpha: its fourth byte is not defined
	const bool hasAlpha = header.colors == B_RGBA32;
	if (header.magic != B_TRANSLATOR_BITMAP
		|| (!hasAlpha && header.colors != B_RGB32)) {
		return 1;
	}
	const double widthInHeader = floor(header.bounds.Width()) + 1;
	const double heightInHeader = floor(header.bounds.Height()) + 1;
	if (!(widthInHeader >= 1 && widthInHeader <= kMaxSide)
		|| !(heightInHeader >= 1 && heightInHeader <= kMaxSide)
		|| widthInHeader * heightInHeader > kMaxPixels) {
		return 1;
	}
	const int32 width = (int32)widthInHeader;
	const int32 height = (int32)heightInHeader;
	const size_t rowSize = width * 4;
	if (header.rowBytes < rowSize
		|| (uint64)header.rowBytes * height > header.dataSize) {
		return 1;
	}

	uint8* bits = (uint8*)malloc(rowSize * height);
	if (bits == NULL)
		return 1;
	for (int32 y = 0; y < height; y++) {
		if (!read_all_at(sizeof(header) + (off_t)header.rowBytes * y,
				bits + rowSize * y, rowSize)) {
			return 1;
		}
	}

	const double pointsPerPixel = std::min(72.0 / dpi,
		kMaxPageSide / std::max(width, height));
	const double pageWidth = width * pointsPerPixel;
	const double pageHeight = height * pointsPerPixel;

	FPDF_DOCUMENT document = FPDF_CreateNewDocument();
	FPDF_PAGE page = FPDFPage_New(document, 0, pageWidth, pageHeight);
	FPDF_PAGEOBJECT image = FPDFPageObj_NewImageObj(document);
	FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(width, height,
		hasAlpha ? FPDFBitmap_BGRA : FPDFBitmap_BGRx, bits, rowSize);
	if (page == NULL || image == NULL || bitmap == NULL
		|| !FPDFImageObj_SetBitmap(&page, 1, image, bitmap)) {
		return 1;
	}
	// a rounding error that makes the image wider than the page would add a
	// column of pixels, and so resample the image, when it is drawn again
	const double shrink = 1 - 1e-6;
	FPDFPageObj_Transform(image, pageWidth * shrink, 0, 0,
		pageHeight * shrink, 0, 0);
	FPDFPage_InsertObject(page, image);
	if (!FPDFPage_GenerateContent(page))
		return 1;

	FPDF_FILEWRITE output = {};
	output.version = 1;
	output.WriteBlock = &write_block;
	return FPDF_SaveAsCopy(document, &output, 0) ? 0 : 1;
}


bool
is_pdf_helper(int argc, char** argv)
{
	return argc > 1 && (strcmp(argv[1], PDF_HELPER_READ) == 0
		|| strcmp(argv[1], PDF_HELPER_WRITE) == 0);
}


/*!	Frees nothing: the caller ends the process with the returned value. */
int
pdf_helper_main(int argc, char** argv)
{
	// a crash on a damaged file is an error of that file, not a reason to
	// show the user a crash dialog
	disable_debugger(1);

	thread_id thread = spawn_thread(&watchdog, "watchdog",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	if (thread < 0 || resume_thread(thread) != B_OK)
		return 1;

	init_pdfium();
	if (argc == 5 && strcmp(argv[1], PDF_HELPER_READ) == 0)
		return read_pdf(atoi(argv[2]), atoi(argv[3]), argv[4]);
	if (argc == 3 && strcmp(argv[1], PDF_HELPER_WRITE) == 0)
		return write_pdf(atoi(argv[2]));
	return 1;
}
