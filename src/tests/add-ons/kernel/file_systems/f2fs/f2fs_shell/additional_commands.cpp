/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// What host_test.sh needs, and cp cannot do.


#include "compatibility.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fssh_errors.h"
#include "fssh_fcntl.h"
#include "fssh_node_monitor.h"
#include "fssh_stat.h"
#include "fssh_string.h"

#include "fssh.h"
#include "syscalls.h"


namespace FSShell {


/*!	Writes a file of the host over the start of an existing one, in one go. */
static fssh_status_t
command_overwrite(int argc, const char* const* argv)
{
	if (argc != 3) {
		printf("Usage: %s <file of the host> <file>\n", argv[0]);
		return FSSH_B_BAD_VALUE;
	}

	FILE* source = fopen(argv[1], "rb");
	if (source == NULL) {
		fprintf(stderr, "Error: Failed to open \"%s\"\n", argv[1]);
		return FSSH_B_ENTRY_NOT_FOUND;
	}
	fseek(source, 0, SEEK_END);
	const long size = ftell(source);
	rewind(source);
	char* buffer = (char*)malloc(size);
	const bool wasRead = buffer != NULL
		&& fread(buffer, 1, size, source) == (size_t)size;
	fclose(source);

	fssh_ssize_t written = FSSH_B_ERROR;
	if (wasRead) {
		int fd = _kern_open(-1, argv[2], FSSH_O_WRONLY, 0);
		written = fd;
		if (fd >= 0) {
			written = _kern_write(fd, 0, buffer, size);
			_kern_close(fd);
		}
	}
	free(buffer);

	if (written < 0) {
		fprintf(stderr, "Error: Failed to write: %s\n",
			fssh_strerror(written));
		return written;
	}
	printf("%ld of %ld bytes written\n", (long)written, size);
	return FSSH_B_OK;
}


static fssh_status_t
command_truncate(int argc, const char* const* argv)
{
	if (argc != 3) {
		printf("Usage: %s <size> <file>\n", argv[0]);
		return FSSH_B_BAD_VALUE;
	}

	struct fssh_stat stat;
	memset(&stat, 0, sizeof(stat));
	stat.fssh_st_size = strtoll(argv[1], NULL, 0);
	fssh_status_t status = _kern_write_stat(-1, argv[2], false, &stat,
		sizeof(stat), FSSH_B_STAT_SIZE);
	if (status != FSSH_B_OK) {
		fprintf(stderr, "Error: Failed to set the size: %s\n",
			fssh_strerror(status));
	}
	return status;
}


void
register_additional_commands()
{
	CommandManager::Default()->AddCommands(
		command_overwrite,	"overwrite",	"write over an existing file",
		command_truncate,	"truncate",		"set the size of a file",
		NULL
	);
}


}	// namespace FSShell
