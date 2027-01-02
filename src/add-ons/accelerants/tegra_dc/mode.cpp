/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Modes: the panel as the firmware set it up, at 32 or 16 bits per pixel. */


#include "accelerant.h"
#include "accelerant_protos.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <create_display_modes.h>
#include <video_overlay.h>


static bool
is_mode_supported(display_mode* mode)
{
	const display_timing& timing = gInfo->shared_info->timing;
	return mode != NULL
		&& mode->timing.h_display == timing.h_display
		&& mode->timing.v_display == timing.v_display
		&& mode->virtual_width == timing.h_display
		&& mode->virtual_height == timing.v_display
		&& (mode->space == B_RGB32 || mode->space == B_RGB16);
}


static void
panel_mode(display_mode& mode, color_space space)
{
	memset(&mode, 0, sizeof(display_mode));
	mode.timing = gInfo->shared_info->timing;
	mode.space = space;
	mode.virtual_width = mode.timing.h_display;
	mode.virtual_height = mode.timing.v_display;
	mode.flags = B_8_BIT_DAC | B_PARALLEL_ACCESS | B_HARDWARE_CURSOR
		| B_SUPPORTS_OVERLAYS;
	if (gInfo->shared_info->has_backlight)
		mode.flags |= B_DPMS;
}


status_t
create_mode_list()
{
	const color_space spaces[] = { B_RGB32, B_RGB16 };
	display_mode mode;
	panel_mode(mode, B_RGB32);

	gInfo->mode_list_area = create_display_modes("tegra_dc modes", NULL,
		&mode, 1, spaces, B_COUNT_OF(spaces), is_mode_supported,
		&gInfo->mode_list, &gInfo->shared_info->mode_count);
	if (gInfo->mode_list_area < 0)
		return gInfo->mode_list_area;

	gInfo->shared_info->mode_list_area = gInfo->mode_list_area;
	return B_OK;
}


//	#pragma mark -


uint32
tegra_dc_accelerant_mode_count(void)
{
	return gInfo->shared_info->mode_count;
}


status_t
tegra_dc_get_mode_list(display_mode* modes)
{
	memcpy(modes, gInfo->mode_list,
		gInfo->shared_info->mode_count * sizeof(display_mode));
	return B_OK;
}


status_t
tegra_dc_propose_display_mode(display_mode* target, const display_mode* low,
	const display_mode* high)
{
	// The panel has one timing: keep the color space, take everything else
	color_space space = (color_space)target->space;
	if (space != B_RGB16)
		space = B_RGB32;
	panel_mode(*target, space);
	return B_OK;
}


status_t
tegra_dc_set_display_mode(display_mode* mode)
{
	if (!is_mode_supported(mode))
		return B_BAD_VALUE;
	if (ioctl(gInfo->device, TEGRA_DC_SET_DISPLAY_MODE, mode,
			sizeof(display_mode)) != 0) {
		return errno;
	}
	return B_OK;
}


status_t
tegra_dc_get_display_mode(display_mode* currentMode)
{
	*currentMode = gInfo->shared_info->current_mode;
	return B_OK;
}


status_t
tegra_dc_get_preferred_display_mode(display_mode* preferredMode)
{
	panel_mode(*preferredMode, B_RGB32);
	return B_OK;
}


status_t
tegra_dc_get_edid_info(void* info, size_t size, uint32* _version)
{
	if (!gInfo->shared_info->has_edid)
		return B_ERROR;
	if (size < sizeof(edid1_info))
		return B_BUFFER_OVERFLOW;

	memcpy(info, &gInfo->shared_info->edid_info, sizeof(edid1_info));
	*_version = EDID_VERSION_1;
	return B_OK;
}


status_t
tegra_dc_get_frame_buffer_config(frame_buffer_config* config)
{
	config->frame_buffer = gInfo->frame_buffer;
	config->frame_buffer_dma = NULL;
	config->bytes_per_row = gInfo->shared_info->bytes_per_row;
	return B_OK;
}


status_t
tegra_dc_get_pixel_clock_limits(display_mode* mode, uint32* _low,
	uint32* _high)
{
	// Only the panel's own pixel clock
	*_low = *_high = gInfo->shared_info->timing.pixel_clock;
	return B_OK;
}
