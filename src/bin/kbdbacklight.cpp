/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const char* kBacklightDevice = "/dev/misc/kbd_backlight";


static void
usage(const char* prog)
{
	fprintf(stderr, "Usage: %s [0..255 | 0%%..100%% | +N | -N]\n", prog);
}


int
main(int argc, char** argv)
{
	if (argc > 2 || (argc == 2
			&& (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0))) {
		usage(argv[0]);
		return argc > 2 ? 1 : 0;
	}

	if (argc == 1) {
		int fd = open(kBacklightDevice, O_RDONLY);
		if (fd < 0) {
			fprintf(stderr, "%s: cannot open %s: %s\n", argv[0],
				kBacklightDevice, strerror(errno));
			return 1;
		}
		char buffer[32];
		ssize_t bytesRead = read(fd, buffer, sizeof(buffer) - 1);
		close(fd);
		if (bytesRead < 0) {
			fprintf(stderr, "%s: read failed: %s\n", argv[0], strerror(errno));
			return 1;
		}
		buffer[bytesRead] = '\0';
		fputs(buffer, stdout);
		return 0;
	}

	int fd = open(kBacklightDevice, O_WRONLY);
	if (fd < 0) {
		fprintf(stderr, "%s: cannot open %s: %s\n", argv[0],
			kBacklightDevice, strerror(errno));
		return 1;
	}

	size_t length = strlen(argv[1]);
	ssize_t written = write(fd, argv[1], length);
	int err = errno;
	close(fd);
	if (written < 0) {
		fprintf(stderr, "%s: write failed: %s\n", argv[0], strerror(err));
		return 1;
	}

	return 0;
}
