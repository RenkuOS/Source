/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Hardware cursor: a 64x64 image with alpha, on a window of its own. */


#include "accelerant.h"
#include "accelerant_protos.h"

#include <errno.h>
#include <unistd.h>


status_t
tegra_dc_set_cursor_bitmap(uint16 width, uint16 height, uint16 hotX,
	uint16 hotY, color_space colorSpace, uint16 bytesPerRow,
	const uint8* bitmapData)
{
	if (colorSpace != B_RGBA32 || width > TEGRA_DC_CURSOR_SIZE
		|| height > TEGRA_DC_CURSOR_SIZE) {
		return B_BAD_VALUE;
	}

	tegra_dc_cursor_bitmap cursor;
	cursor.width = width;
	cursor.height = height;
	cursor.hot_x = hotX;
	cursor.hot_y = hotY;
	cursor.bytes_per_row = bytesPerRow;
	cursor.bits = bitmapData;
	if (ioctl(gInfo->device, TEGRA_DC_SET_CURSOR_BITMAP, &cursor,
			sizeof(cursor)) != 0) {
		return errno;
	}
	return B_OK;
}


void
tegra_dc_move_cursor(uint16 x, uint16 y)
{
	uint16 position[2] = { x, y };
	ioctl(gInfo->device, TEGRA_DC_MOVE_CURSOR, position, sizeof(position));
}


void
tegra_dc_show_cursor(bool isVisible)
{
	uint32 show = isVisible ? 1 : 0;
	ioctl(gInfo->device, TEGRA_DC_SHOW_CURSOR, &show, sizeof(show));
}
