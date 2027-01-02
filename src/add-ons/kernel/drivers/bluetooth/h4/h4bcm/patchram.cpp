/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Loading a Broadcom controller's patch file (.hcd, "patch RAM"), which is
	a list of HCI commands: opcode, length, parameters. The controller takes
	them after a Download Minidriver command, and runs the patched code after
	the last one (Launch RAM) and a reset. The patch lives in RAM: it is
	loaded every time the device is opened.

	The file is looked up by the controller's name, the first word of its
	local name before it is patched (e.g. "BCM4345C0"), in the transport's
	directory below data/firmware/, the non-packaged one first. The commands
	go through the transport's function, so that any transport (UART, USB)
	can use this.
*/


#include "patchram.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <FindDirectory.h>
#include <KernelExport.h>


#define ERROR(x...)	dprintf("bcm patchram: " x)
#define INFO(x...)	dprintf("bcm patchram: " x)


#define HCI_RESET					0x0c03
#define HCI_READ_LOCAL_NAME			0x0c14
#define HCI_BCM_DOWNLOAD_MINIDRIVER	0xfc2e
#define HCI_BCM_LAUNCH_RAM			0xfc4e

#define MAX_PATCH_SIZE				(1024 * 1024)

static const bigtime_t kCommandTimeout = 2000000;


static bcm_command_function sCommand;

// The local name of the controller after the last patch: the patch stays in
// until the controller loses power, and a patched controller has another name.
static char sPatchedName[248];


static status_t
read_local_name(char* localName, size_t size)
{
	size_t length = size - 1;
	status_t status = sCommand(HCI_READ_LOCAL_NAME, NULL, 0,
		kCommandTimeout, (uint8*)localName, &length);
	if (status != B_OK)
		return status;
	localName[length] = '\0';
	INFO("controller \"%s\"\n", localName);
	return B_OK;
}


/*!	The controller's name for its patch file: the first word of its local
	name, if it is one that can be part of a file name.
*/
static status_t
controller_name(const char* localName, char* name, size_t size)
{
	size_t i = 0;
	while (i + 1 < size && isalnum((uint8)localName[i])) {
		name[i] = localName[i];
		i++;
	}
	name[i] = '\0';
	return i > 0 && (localName[i] == '\0' || localName[i] == ' ')
		? B_OK : B_NAME_NOT_FOUND;
}


static status_t
read_patch(const char* directory, const char* name, uint8** _image,
	size_t* _size)
{
	static const directory_which kPlaces[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY,
		B_SYSTEM_DATA_DIRECTORY
	};

	int fd = -1;
	char path[B_PATH_NAME_LENGTH];
	for (size_t i = 0; i < B_COUNT_OF(kPlaces) && fd < 0; i++) {
		if (find_directory(kPlaces[i], -1, false, path, sizeof(path)) != B_OK)
			continue;
		strlcat(path, "/firmware/", sizeof(path));
		strlcat(path, directory, sizeof(path));
		strlcat(path, "/", sizeof(path));
		strlcat(path, name, sizeof(path));
		strlcat(path, ".hcd", sizeof(path));
		fd = open(path, O_RDONLY);
	}
	if (fd < 0)
		return B_ENTRY_NOT_FOUND;

	struct stat stat;
	if (fstat(fd, &stat) != 0 || stat.st_size < 3
		|| stat.st_size > MAX_PATCH_SIZE) {
		close(fd);
		return B_BAD_DATA;
	}

	uint8* image = (uint8*)malloc(stat.st_size);
	if (image == NULL) {
		close(fd);
		return B_NO_MEMORY;
	}
	ssize_t bytesRead = read(fd, image, stat.st_size);
	close(fd);
	if (bytesRead != stat.st_size) {
		free(image);
		return B_IO_ERROR;
	}

	INFO("patch %s, %" B_PRIdOFF " bytes\n", path, stat.st_size);
	*_image = image;
	*_size = stat.st_size;
	return B_OK;
}


/*!	Sends the records of the patch file. Checks the whole file before the
	first one goes out, so that a truncated file does not leave the
	controller half patched.
*/
static status_t
send_patch(const uint8* image, size_t size, uint32* _records)
{
	size_t offset = 0;
	while (offset + 3 <= size)
		offset += 3 + image[offset + 2];
	if (offset != size)
		return B_BAD_DATA;

	status_t status = sCommand(HCI_BCM_DOWNLOAD_MINIDRIVER, NULL, 0,
		kCommandTimeout, NULL, NULL);
	if (status != B_OK) {
		ERROR("the controller does not take a patch: %s\n", strerror(status));
		return status;
	}
	// the minidriver starts
	snooze(50000);

	uint32 records = 0;
	for (offset = 0; offset < size; offset += 3 + image[offset + 2]) {
		uint16 opcode = image[offset] | (image[offset + 1] << 8);
		status = sCommand(opcode, image + offset + 3, image[offset + 2],
			kCommandTimeout, NULL, NULL);
		if (status != B_OK && opcode == HCI_BCM_LAUNCH_RAM) {
			// it starts the patched code; an answer is a courtesy
			status = B_OK;
		}
		if (status != B_OK) {
			ERROR("patch record %" B_PRIu32 " (opcode %#x) failed: %s\n",
				records, opcode, strerror(status));
			return status;
		}
		records++;
	}

	*_records = records;
	return B_OK;
}


/*!	Loads the controller's patch file, if there is one. Without it the
	controller runs its ROM code, which works, with the bugs the patch would
	have fixed. Only an error once the patch went in is an error: the
	controller is then in an unknown state.
*/
status_t
bcm_patch_controller(bcm_command_function command, const char* directory)
{
	sCommand = command;

	char localName[248];
	char name[32];
	if (read_local_name(localName, sizeof(localName)) != B_OK
		|| controller_name(localName, name, sizeof(name)) != B_OK) {
		INFO("unknown controller name, not patched\n");
		return B_OK;
	}
	if (sPatchedName[0] != '\0' && strcmp(localName, sPatchedName) == 0) {
		INFO("patched already\n");
		return B_OK;
	}

	uint8* image;
	size_t size;
	status_t status = read_patch(directory, name, &image, &size);
	if (status != B_OK) {
		INFO("no patch for %s (data/firmware/%s/%s.hcd: %s), the "
			"controller keeps the code it runs\n", name, directory, name,
			strerror(status));
		return B_OK;
	}

	bigtime_t start = system_time();
	uint32 records = 0;
	status = send_patch(image, size, &records);
	free(image);
	if (status == B_BAD_DATA) {
		ERROR("the patch file is damaged, not loaded\n");
		return B_OK;
	}
	if (status != B_OK)
		return status;

	// the patched controller starts over
	snooze(300000);
	status = sCommand(HCI_RESET, NULL, 0, kCommandTimeout, NULL, NULL);
	if (status != B_OK) {
		ERROR("the patched controller does not answer: %s\n",
			strerror(status));
		return status;
	}

	INFO("patched, %" B_PRIu32 " records in %" B_PRId64 " ms\n", records,
		(system_time() - start) / 1000);
	if (read_local_name(localName, sizeof(localName)) == B_OK)
		strlcpy(sPatchedName, localName, sizeof(sPatchedName));
	return B_OK;
}
