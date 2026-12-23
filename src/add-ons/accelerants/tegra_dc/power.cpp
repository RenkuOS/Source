/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Brightness and display power: the panel backlight, through the kernel
	driver.
*/


#include "accelerant.h"
#include "accelerant_protos.h"

#include <errno.h>
#include <unistd.h>


status_t
tegra_dc_set_brightness(float brightness)
{
	if (!gInfo->shared_info->has_backlight)
		return B_NOT_SUPPORTED;

	// 1 - 256: never fully off, that is what DPMS is for
	if (brightness < 0)
		brightness = 0;
	if (brightness > 1)
		brightness = 1;
	uint32 duty = (uint32)(brightness * 255 + 0.5f) + 1;
	if (ioctl(gInfo->device, TEGRA_DC_SET_BRIGHTNESS, &duty, sizeof(duty))
			!= 0) {
		return errno;
	}
	return B_OK;
}


status_t
tegra_dc_get_brightness(float* brightness)
{
	if (!gInfo->shared_info->has_backlight)
		return B_NOT_SUPPORTED;

	uint32 duty;
	if (ioctl(gInfo->device, TEGRA_DC_GET_BRIGHTNESS, &duty, sizeof(duty))
			!= 0) {
		return errno;
	}
	*brightness = duty <= 1 ? 0 : (duty - 1) / 255.0f;
	return B_OK;
}


uint32
tegra_dc_dpms_capabilities(void)
{
	if (!gInfo->shared_info->has_backlight)
		return B_DPMS_ON;
	return B_DPMS_ON | B_DPMS_STAND_BY | B_DPMS_SUSPEND | B_DPMS_OFF;
}


uint32
tegra_dc_dpms_mode(void)
{
	return gInfo->shared_info->dpms_mode;
}


status_t
tegra_dc_set_dpms_mode(uint32 mode)
{
	if (!gInfo->shared_info->has_backlight)
		return mode == B_DPMS_ON ? B_OK : B_NOT_SUPPORTED;
	if (ioctl(gInfo->device, TEGRA_DC_SET_DPMS_MODE, &mode, sizeof(mode))
			!= 0) {
		return errno;
	}
	return B_OK;
}
