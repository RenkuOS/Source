/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Copies from app_server's back buffer to the screen with the 2D engine. */


#include "accelerant.h"
#include "accelerant_protos.h"

#include <errno.h>
#include <unistd.h>


// Writing the caches back before the engine can read the back buffer takes a
// while, whatever the size of what is copied. Below this many pixels the CPU
// is done with all of it in that time.
static const uint32 kMinPixels = 128 * 1024;


status_t
tegra_dc_allocate_back_buffer(uint32 width, uint32 height,
	accelerant_back_buffer* buffer)
{
	if (buffer->size < sizeof(accelerant_back_buffer))
		return B_BAD_VALUE;

	tegra_dc_back_buffer back = {};
	back.height = height;
	back.bytes_per_row = width * 4;
	if (ioctl(gInfo->device, TEGRA_DC_ALLOCATE_BACK_BUFFER, &back,
			sizeof(back)) != 0) {
		return errno;
	}

	area_info info;
	status_t status = get_area_info(back.area, &info);
	if (status != B_OK) {
		delete_area(back.area);
		return status;
	}

	buffer->area = back.area;
	buffer->bits = info.address;
	buffer->bytes_per_row = back.bytes_per_row;
	return B_OK;
}


status_t
tegra_dc_present_back_buffer(const fill_rect_params* rects, uint32 count)
{
	if (count > TEGRA_DC_MAX_PRESENT_RECTS)
		return B_NOT_SUPPORTED;

	uint32 pixels = 0;
	for (uint32 i = 0; i < count; i++) {
		pixels += (uint32)(rects[i].right - rects[i].left + 1)
			* (rects[i].bottom - rects[i].top + 1);
	}
	if (pixels < kMinPixels)
		return B_NOT_SUPPORTED;

	tegra_dc_present present = { count, rects };
	if (ioctl(gInfo->device, TEGRA_DC_PRESENT, &present, sizeof(present)) != 0)
		return errno;
	return B_OK;
}
