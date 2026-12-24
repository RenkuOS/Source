/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Video overlay: window B of the display controller scales a YCbCr 4:2:2
	or RGB32 frame, converts it to RGB, and shows it under the desktop where
	that has the key color. The frames are physically contiguous buffers the
	kernel driver allocates.
*/


#include "accelerant.h"
#include "accelerant_protos.h"

#include <errno.h>
#include <new>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


struct tegra_dc_overlay {
	overlay_buffer		buffer;		// first, app_server sees only this
	area_id				handle;
	area_id				area;
};


static const uint32 kSupportedSpaces[] = { B_YCbCr422, B_RGB32, 0 };

static int32 sOverlayToken;
static bool sOverlayAllocated;


static uint32
bytes_per_pixel(uint32 space)
{
	return space == B_YCbCr422 ? 2 : 4;
}


/*!	The key compares window A pixels before their expansion to 24 bits; red
	is the low byte.
*/
static void
key_range(const overlay_window& window, uint32& lower, uint32& upper)
{
	const overlay_key_color* keys[] = { &window.red, &window.green,
		&window.blue };
	uint32 shifts[] = { 0, 0, 0 };
	if (gInfo->shared_info->current_mode.space == B_RGB16) {
		shifts[0] = 3;
		shifts[1] = 2;
		shifts[2] = 3;
	}

	lower = upper = 0;
	for (int32 i = 0; i < 3; i++) {
		uint32 low = (keys[i]->value & keys[i]->mask) << shifts[i];
		uint32 high = ((keys[i]->value | ~(uint32)keys[i]->mask) << shifts[i])
			& 0xff;
		lower |= (low & 0xff) << (8 * i);
		upper |= high << (8 * i);
	}
}


static status_t
hide_overlay()
{
	tegra_dc_overlay_config config = {};
	if (ioctl(gInfo->device, TEGRA_DC_CONFIGURE_OVERLAY, &config,
			sizeof(config)) != 0) {
		return errno;
	}
	return B_OK;
}


//	#pragma mark -


uint32
tegra_dc_overlay_count(const display_mode* mode)
{
	return 1;
}


const uint32*
tegra_dc_overlay_supported_spaces(const display_mode* mode)
{
	return kSupportedSpaces;
}


uint32
tegra_dc_overlay_supported_features(uint32 colorSpace)
{
	return B_OVERLAY_COLOR_KEY | B_OVERLAY_HORIZONTAL_FILTERING
		| B_OVERLAY_VERTICAL_FILTERING;
}


const overlay_buffer*
tegra_dc_allocate_overlay_buffer(color_space colorSpace, uint16 width,
	uint16 height)
{
	if (colorSpace != B_YCbCr422 && colorSpace != B_RGB32)
		return NULL;
	if (width == 0 || height == 0 || width > 2048 || height > 2048)
		return NULL;

	tegra_dc_overlay* overlay = new(std::nothrow) tegra_dc_overlay;
	if (overlay == NULL)
		return NULL;

	uint32 bytesPerRow = (width * bytes_per_pixel(colorSpace) + 63) & ~63u;
	tegra_dc_overlay_buffer request = {};
	request.size = bytesPerRow * height;
	if (ioctl(gInfo->device, TEGRA_DC_ALLOCATE_OVERLAY_BUFFER, &request,
			sizeof(request)) != 0) {
		delete overlay;
		return NULL;
	}

	overlay->handle = request.handle;
	overlay->area = request.area;
	overlay->buffer.space = colorSpace;
	overlay->buffer.width = width;
	overlay->buffer.height = height;
	overlay->buffer.bytes_per_row = bytesPerRow;
	overlay->buffer.buffer = request.address;
	overlay->buffer.buffer_dma = (void*)(addr_t)request.physical;
	return &overlay->buffer;
}


status_t
tegra_dc_release_overlay_buffer(const overlay_buffer* buffer)
{
	if (buffer == NULL)
		return B_BAD_VALUE;

	tegra_dc_overlay* overlay = (tegra_dc_overlay*)buffer;
	delete_area(overlay->area);
	ioctl(gInfo->device, TEGRA_DC_RELEASE_OVERLAY_BUFFER, &overlay->handle,
		sizeof(overlay->handle));
	delete overlay;
	return B_OK;
}


status_t
tegra_dc_get_overlay_constraints(const display_mode* mode,
	const overlay_buffer* buffer, overlay_constraints* constraints)
{
	if (buffer == NULL || constraints == NULL)
		return B_BAD_VALUE;

	memset(constraints, 0, sizeof(overlay_constraints));

	// 4:2:2 frames start on a pixel pair
	uint16 alignment = buffer->space == B_YCbCr422 ? 1 : 0;
	constraints->view.h_alignment = alignment;
	constraints->view.width_alignment = alignment;
	constraints->view.width.min = 2;
	constraints->view.width.max = buffer->width;
	constraints->view.height.min = 2;
	constraints->view.height.max = buffer->height;

	constraints->window.width.min = 2;
	constraints->window.width.max = 4096;
	constraints->window.height.min = 2;
	constraints->window.height.max = 4096;

	// The DDA steps at most 8 (2 bytes per pixel) or 4 (4 bytes) source
	// pixels horizontally and 15 lines vertically
	constraints->h_scale.min = buffer->space == B_YCbCr422 ? 1.0f / 8 : 1.0f / 4;
	constraints->h_scale.max = 16.0f;
	constraints->v_scale.min = 1.0f / 15;
	constraints->v_scale.max = 16.0f;
	return B_OK;
}


overlay_token
tegra_dc_allocate_overlay(void)
{
	if (sOverlayAllocated)
		return NULL;
	sOverlayAllocated = true;
	return (overlay_token)&sOverlayToken;
}


status_t
tegra_dc_release_overlay(overlay_token overlayToken)
{
	if (overlayToken != (overlay_token)&sOverlayToken || !sOverlayAllocated)
		return B_BAD_VALUE;

	hide_overlay();
	sOverlayAllocated = false;
	return B_OK;
}


status_t
tegra_dc_configure_overlay(overlay_token overlayToken,
	const overlay_buffer* buffer, const overlay_window* window,
	const overlay_view* view)
{
	if (overlayToken != (overlay_token)&sOverlayToken)
		return B_BAD_VALUE;
	if (buffer == NULL || window == NULL || view == NULL)
		return hide_overlay();

	const tegra_dc_overlay* overlay = (const tegra_dc_overlay*)buffer;
	if (window->width == 0 || window->height == 0 || view->width == 0
		|| view->height == 0) {
		return hide_overlay();
	}

	// Clip the window to the screen, and the view with it
	const display_timing& timing = gInfo->shared_info->current_mode.timing;
	int32 left = max_c(window->h_start, 0);
	int32 top = max_c(window->v_start, 0);
	int32 right = min_c(window->h_start + window->width,
		(int32)timing.h_display);
	int32 bottom = min_c(window->v_start + window->height,
		(int32)timing.v_display);
	if (left >= right || top >= bottom)
		return hide_overlay();

	float hScale = (float)view->width / window->width;
	float vScale = (float)view->height / window->height;
	int32 sourceLeft = view->h_start
		+ (int32)((left - window->h_start) * hScale + 0.5f);
	int32 sourceTop = view->v_start
		+ (int32)((top - window->v_start) * vScale + 0.5f);
	int32 sourceRight = view->h_start
		+ (int32)((right - window->h_start) * hScale + 0.5f);
	int32 sourceBottom = view->v_start
		+ (int32)((bottom - window->v_start) * vScale + 0.5f);
	sourceRight = min_c(sourceRight, (int32)buffer->width);
	sourceBottom = min_c(sourceBottom, (int32)buffer->height);
	if (sourceLeft >= sourceRight || sourceTop >= sourceBottom)
		return hide_overlay();

	tegra_dc_overlay_config config = {};
	config.enable = 1;
	config.handle = overlay->handle;
	config.space = buffer->space;
	config.bytes_per_row = buffer->bytes_per_row;
	config.source_x = sourceLeft;
	config.source_y = sourceTop;
	config.source_width = sourceRight - sourceLeft;
	config.source_height = sourceBottom - sourceTop;
	config.x = left;
	config.y = top;
	config.width = right - left;
	config.height = bottom - top;
	if ((window->flags & B_OVERLAY_HORIZONTAL_FILTERING) != 0)
		config.filter |= 1;
	if ((window->flags & B_OVERLAY_VERTICAL_FILTERING) != 0)
		config.filter |= 2;
	if ((window->flags & B_OVERLAY_COLOR_KEY) != 0) {
		config.color_key = true;
		key_range(*window, config.key_lower, config.key_upper);
	}

	if (ioctl(gInfo->device, TEGRA_DC_CONFIGURE_OVERLAY, &config,
			sizeof(config)) != 0) {
		return errno;
	}
	return B_OK;
}
