/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The firmware's mode, and in own mode the scaled modes the driver offers
	(the panel timing never changes; the pipe scaler fits a smaller plane).
	Setting a mode accepts any request of the same size and color space as
	one of them.
*/


#include "accelerant.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>


static bool
same_layout(const display_mode& a, const display_mode& b)
{
	return a.space == b.space && a.virtual_width == b.virtual_width
		&& a.virtual_height == b.virtual_height
		&& a.h_display_start == b.h_display_start
		&& a.v_display_start == b.v_display_start;
}


status_t
intel_xe_create_mode_list(void)
{
	gInfo->mode_list_area = create_area("intel_xe modes",
		(void**)&gInfo->mode_list, B_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (gInfo->mode_list_area < B_OK)
		return gInfo->mode_list_area;

	intel_xe_shared_info& shared = *gInfo->shared_info;
	uint32 count = shared.hw_mode_count;
	if (count == 0 || count > INTEL_XE_MAX_MODES) {
		gInfo->mode_list[0] = shared.current_mode;
		count = 1;
	} else
		memcpy(gInfo->mode_list, shared.modes, count * sizeof(display_mode));
	shared.mode_list_area = gInfo->mode_list_area;
	shared.mode_count = count;
	return B_OK;
}


uint32
intel_xe_accelerant_mode_count(void)
{
	return gInfo->shared_info->mode_count;
}


status_t
intel_xe_get_mode_list(display_mode* modeList)
{
	memcpy(modeList, gInfo->mode_list,
		gInfo->shared_info->mode_count * sizeof(display_mode));
	return B_OK;
}


status_t
intel_xe_set_display_mode(display_mode* mode)
{
	if (mode == NULL)
		return B_BAD_VALUE;
	if (same_layout(*mode, gInfo->shared_info->current_mode))
		return B_OK;

	uint32 count = gInfo->shared_info->mode_count;
	for (uint32 index = 0; index < count; index++) {
		if (!same_layout(*mode, gInfo->mode_list[index]))
			continue;
		if (ioctl(gInfo->device, INTEL_XE_SET_MODE, &index, sizeof(index))
				!= 0)
			return errno;
		return B_OK;
	}
	return B_UNSUPPORTED;
}


status_t
intel_xe_get_display_mode(display_mode* currentMode)
{
	*currentMode = gInfo->shared_info->current_mode;
	return B_OK;
}


status_t
intel_xe_get_preferred_display_mode(display_mode* preferredMode)
{
	*preferredMode = gInfo->shared_info->current_mode;
	return B_OK;
}


status_t
intel_xe_get_frame_buffer_config(frame_buffer_config* config)
{
	config->frame_buffer = gInfo->frame_buffer;
	config->frame_buffer_dma
		= (void*)(addr_t)gInfo->shared_info->frame_buffer_physical;
	config->bytes_per_row = gInfo->shared_info->bytes_per_row;
	return B_OK;
}


status_t
intel_xe_get_pixel_clock_limits(display_mode* mode, uint32* _low,
	uint32* _high)
{
	// Only the running clock is possible.
	*_low = *_high = gInfo->shared_info->current_mode.timing.pixel_clock;
	return B_OK;
}


uint32
intel_xe_dpms_capabilities(void)
{
	return gInfo->shared_info->dpms_capabilities;
}


uint32
intel_xe_dpms_mode(void)
{
	uint32 mode;
	if (ioctl(gInfo->device, INTEL_XE_GET_DPMS, &mode, sizeof(mode)) != 0)
		return B_DPMS_ON;
	return mode;
}


//!	Soft blank: the driver dims the backlight (and in own mode disables the
//!	plane); every mode other than B_DPMS_ON blanks.
status_t
intel_xe_set_dpms_mode(uint32 dpmsFlags)
{
	if ((dpmsFlags & intel_xe_dpms_capabilities()) == 0)
		return B_NOT_SUPPORTED;
	if (ioctl(gInfo->device, INTEL_XE_SET_DPMS, &dpmsFlags,
			sizeof(dpmsFlags)) != 0)
		return errno;
	return B_OK;
}


status_t
intel_xe_set_brightness(float brightness)
{
	if (!gInfo->shared_info->has_backlight)
		return B_NOT_SUPPORTED;
	if (brightness < 0.0f)
		brightness = 0.0f;
	if (brightness > 1.0f)
		brightness = 1.0f;

	// The driver clamps to INTEL_XE_MIN_BRIGHTNESS_PERMILLE.
	uint32 perMille = (uint32)(brightness * 1000.0f + 0.5f);
	if (ioctl(gInfo->device, INTEL_XE_SET_BRIGHTNESS, &perMille,
			sizeof(perMille)) != 0)
		return errno;
	return B_OK;
}


status_t
intel_xe_get_brightness(float* brightness)
{
	uint32 perMille;
	if (ioctl(gInfo->device, INTEL_XE_GET_BRIGHTNESS, &perMille,
			sizeof(perMille)) != 0)
		return errno;
	*brightness = perMille / 1000.0f;
	return B_OK;
}
