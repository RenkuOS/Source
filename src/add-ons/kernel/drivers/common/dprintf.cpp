/*
 * Copyright 2005-2007, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Author(s):
 *   Ingo Weinhold <bonefish@users.sourceforge.net>
 *
 * Copyright 2001-2002, Travis Geiselbrecht. All rights reserved.
 * Distributed under the terms of the NewOS License.
 */


#include <debug.h>

#include <Drivers.h>
#include <KernelExport.h>

#include <string.h>
#include <termios.h>


#define DEVICE_NAME "dprintf"

int32 api_version = B_CUR_DRIVER_API_VERSION;


static status_t
dprintf_open(const char *name, uint32 flags, void **cookie)
{
	*cookie = NULL;
	return B_OK;
}


static status_t
dprintf_close(void *cookie)
{
	return B_OK;
}


static status_t
dprintf_freecookie(void *cookie)
{
	return B_OK;
}


static status_t
dprintf_ioctl(void *cookie, uint32 op, void *buffer, size_t length)
{
	if (op == TCGETA) {
		// let isatty() think we are a terminal
		// (this lets libroot use unbuffered I/O)
		return B_OK;
	}

	return EPERM;
}


static status_t
dprintf_read(void *cookie, off_t pos, void *buffer, size_t *length)
{
	*length = 0;
	return B_OK;
}


static status_t
dprintf_write(void *cookie, off_t pos, const void *buffer, size_t *_length)
{
	// The buffer usually belongs to a userland caller: nothing in it may
	// be touched directly, and it does not have to be null-terminated. So
	// every piece is copied into a local buffer first, and only that copy
	// is handed to the debug output.
	const char *source = (const char*)buffer;
	size_t bytesLeft = *_length;
	size_t bytesWritten = 0;

	while (bytesLeft > 0) {
		char localBuffer[512];
		size_t chunkSize = min_c(bytesLeft, sizeof(localBuffer) - 1);

		if (user_memcpy(localBuffer, source, chunkSize) != B_OK)
			break;
		localBuffer[chunkSize] = '\0';

		// The chunk may contain null bytes: print the strings between
		// them, and skip the null bytes themselves.
		size_t offset = 0;
		while (offset < chunkSize) {
			size_t length = strlen(localBuffer + offset);
			if (length > 0)
				debug_puts(localBuffer + offset, length);
			offset += length + 1;
		}

		source += chunkSize;
		bytesLeft -= chunkSize;
		bytesWritten += chunkSize;
	}

	*_length = bytesWritten;

	// Report a short write if only part of the buffer could be read.
	if (bytesLeft > 0 && bytesWritten == 0)
		return B_BAD_ADDRESS;

	return B_OK;
}


//	#pragma mark -


status_t
init_hardware(void)
{
	return B_OK;
}


const char **
publish_devices(void)
{
	static const char *devices[] = {
		DEVICE_NAME, 
		NULL
	};

	return devices;
}


device_hooks *
find_device(const char *name)
{
	static device_hooks hooks = {
		&dprintf_open,
		&dprintf_close,
		&dprintf_freecookie,
		&dprintf_ioctl,
		&dprintf_read,
		&dprintf_write,
		/* Leave select/deselect/readv/writev undefined. The kernel will
		 * use its own default implementation. The basic hooks above this
		 * line MUST be defined, however. */
		NULL,
		NULL,
		NULL,
		NULL
	};

	if (!strcmp(name, DEVICE_NAME))
		return &hooks;

	return NULL;
}


status_t
init_driver(void)
{
	return B_OK;
}


void
uninit_driver(void)
{
}

