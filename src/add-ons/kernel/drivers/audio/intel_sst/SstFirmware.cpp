/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, Jason K. Firth <jkfirth@gmail.com>
 * RenkuOS Intel SST, SstFirmware.cpp
 * Read the system 22A8 firmware into caller-owned memory. The driver
 * validates the block plan separately. Nothing here writes device memory.
 * Adapted from Haiku terraSound, TerraFirmwareFile.cpp (MIT).
 */

#include "SstDriver.h"

#include <FindDirectory.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <syscalls.h>


namespace IntelSst {


static status_t
read_descriptor(int fd, Image& image)
{
	struct stat info;
	status_t status = _kern_read_stat(fd, NULL, false, &info, sizeof(info));
	if (status != B_OK)
		return status;
	if (!S_ISREG(info.st_mode) || info.st_size != (off_t)kImageSize)
		return B_BAD_DATA;

	// Kernel syscalls return a negative status directly. Short reads are
	// legal, but a truncated image or a file that grew after stat is not.
	size_t offset = 0;
	while (offset < kImageSize) {
		size_t remaining = kImageSize - offset;
		ssize_t count = _kern_read(fd, (off_t)offset, image.bytes + offset,
			remaining);
		if (count < 0)
			return (status_t)count;
		if (count == 0 || (size_t)count > remaining)
			return B_BAD_DATA;
		offset += (size_t)count;
	}

	uint8 extra;
	ssize_t count = _kern_read(fd, (off_t)kImageSize, &extra, 1);
	if (count < 0)
		return (status_t)count;
	return count == 0 ? B_OK : B_BAD_DATA;
}


status_t
ReadImage(Image& image)
{
	static const directory_which kDirectories[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY,
		B_SYSTEM_DATA_DIRECTORY
	};
	static const char kSuffix[] = "/firmware/intel/fw_sst_22a8.bin";

	// Only a missing file permits fallback. An invalid system override
	// should be visible to the client, even if a packaged copy exists.
	for (size_t i = 0; i < B_COUNT_OF(kDirectories); i++) {
		char path[B_PATH_NAME_LENGTH];
		status_t status = find_directory(kDirectories[i], -1, false, path,
			sizeof(path));
		if (status == B_ENTRY_NOT_FOUND)
			continue;
		if (status != B_OK)
			return status;
		if (strlcat(path, kSuffix, sizeof(path)) >= sizeof(path))
			return B_NAME_TOO_LONG;

		int fd = _kern_open(-1, path, O_RDONLY | O_NONBLOCK, 0);
		if (fd == B_ENTRY_NOT_FOUND)
			continue;
		if (fd < 0)
			return fd;

		status = read_descriptor(fd, image);
		status_t closeStatus = _kern_close(fd);
		return status == B_OK ? closeStatus : status;
	}
	return B_ENTRY_NOT_FOUND;
}


} // namespace IntelSst
