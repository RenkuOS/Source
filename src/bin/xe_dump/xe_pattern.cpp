/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	xe_pattern: asks the intel_xe driver to draw colour bars (memory only,
	no register access) into either our scanout buffer or the firmware's
	frame buffer, to show which of the two the display engine scans out.
	Run it while app_server is using intel_xe.

	Usage: xe_pattern own|firmware
*/


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "intel_xe.h"


static int
open_device()
{
	DIR* dir = opendir("/dev/graphics");
	if (dir == NULL)
		return -1;

	int fd = -1;
	while (struct dirent* entry = readdir(dir)) {
		if (strncmp(entry->d_name, "intel_xe_", 9) != 0)
			continue;
		char path[B_PATH_NAME_LENGTH];
		snprintf(path, sizeof(path), "/dev/graphics/%s", entry->d_name);
		fd = open(path, B_READ_WRITE);
		break;
	}
	closedir(dir);
	return fd;
}


int
main(int argc, char** argv)
{
	uint32 target;
	if (argc == 2 && strcmp(argv[1], "own") == 0)
		target = INTEL_XE_PATTERN_OUR_BUFFER;
	else if (argc == 2 && strcmp(argv[1], "firmware") == 0)
		target = INTEL_XE_PATTERN_FIRMWARE_BUFFER;
	else {
		fprintf(stderr, "usage: %s own|firmware\n", argv[0]);
		return 1;
	}

	int fd = open_device();
	if (fd < 0) {
		fprintf(stderr, "no /dev/graphics/intel_xe_* device: %s\n",
			strerror(errno));
		return 1;
	}
	if (ioctl(fd, INTEL_XE_DRAW_TEST_PATTERN, &target, sizeof(target)) != 0) {
		fprintf(stderr, "drawing failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);
	printf("colour bars drawn into the %s buffer at 64,64 (512x256)\n",
		target == INTEL_XE_PATTERN_OUR_BUFFER ? "own" : "firmware");
	return 0;
}
