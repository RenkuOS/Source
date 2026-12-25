/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The firmware's mode, and in own mode the scaled modes the driver offers
	(the panel timing never changes; the pipe scaler fits a smaller plane).
	Setting a mode accepts any request of the same size and color space as
	one of them.

	The driver's last mode may be the combined desktop (the panel's mode,
	twice as wide, B_SCROLL: the Screen preferences' "combine
	horizontally"), with the HDMI monitor showing the right half. It is
	listed only while a monitor with an EDID is connected, and
	B_UPDATE_CONNECTED_DISPLAYS tells app_server when that changes, so that
	it leaves the combined desktop when the monitor goes away. The Screen
	preferences offer it through their "Combine displays" menu, which they
	show only when B_PROPOSE_DISPLAY_MODE answers their multi-monitor
	settings tunnel.
*/


#include "accelerant.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <accelerant_ext.h>


static bool
same_layout(const display_mode& a, const display_mode& b)
{
	return a.space == b.space && a.virtual_width == b.virtual_width
		&& a.virtual_height == b.virtual_height
		&& a.h_display_start == b.h_display_start
		&& a.v_display_start == b.v_display_start;
}


#define SCREEN_PREFS_WINDOW		2000000
	// from their swap displays setting to their mode set


static bool
is_combined(const display_mode& mode)
{
	return (mode.flags & B_SCROLL) != 0
		&& mode.virtual_width == 2 * mode.timing.h_display;
}


//!	What app_server and the Screen preferences ask for, and the answer, with
//!	the time (the syslog has none) to line it up with the driver's lines.
static void
log_request(const char* what, const display_mode& mode, const char* answer)
{
	syslog(LOG_INFO, "intel_xe.accelerant: %" B_PRId64 " ms: %s %ux%u "
		"(timing %ux%u, space 0x%" B_PRIx32 ", flags 0x%" B_PRIx32 "): %s\n",
		system_time() / 1000, what, mode.virtual_width, mode.virtual_height,
		mode.timing.h_display, mode.timing.v_display, mode.space, mode.flags,
		answer);
}


//!	When the Screen preferences last set "swap displays" (multimon.cpp). Their
//!	Apply does that just before setting the mode; app_server's own mode sets
//!	(at boot, stored configurations) do not.
static bigtime_t sSwapSetTime;


static bool
combined_listed(void)
{
	uint32 count = gInfo->shared_info->mode_count;
	return count > 1 && is_combined(gInfo->mode_list[count - 1]);
}


static bool
monitor_connected(const intel_xe_shared_info& shared)
{
	return shared.external_hpd == INTEL_XE_HPD_CONNECTED
		&& shared.external_edid_blocks > 0;
}


/*!	Copies the driver's modes into the list, the combined one only with a
	monitor. It is the driver's last mode, so the list's indices stay the
	driver's (INTEL_XE_SET_MODE).
*/
static void
fill_mode_list(void)
{
	intel_xe_shared_info& shared = *gInfo->shared_info;
	uint32 count = shared.hw_mode_count;
	if (count == 0 || count > INTEL_XE_MAX_MODES) {
		gInfo->mode_list[0] = shared.current_mode;
		count = 1;
	} else {
		memcpy(gInfo->mode_list, shared.modes, count * sizeof(display_mode));
		if (count > 1 && is_combined(gInfo->mode_list[count - 1])
			&& !monitor_connected(shared))
			count--;
	}
	shared.mode_count = count;
}


status_t
intel_xe_create_mode_list(void)
{
	gInfo->mode_list_area = create_area("intel_xe modes",
		(void**)&gInfo->mode_list, B_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (gInfo->mode_list_area < B_OK)
		return gInfo->mode_list_area;

	fill_mode_list();
	gInfo->shared_info->mode_list_area = gInfo->mode_list_area;
	return B_OK;
}


/*!	B_UPDATE_CONNECTED_DISPLAYS, asked once a second by app_server: true when
	the mode list changed because the combined desktop came or went with
	the monitor. The panel always shows a picture.
*/
bool
intel_xe_update_connected_displays(bool* internalPanelOn)
{
	*internalPanelOn = true;
	if (gInfo->is_clone)
		return false;

	uint32 count = gInfo->shared_info->mode_count;
	fill_mode_list();
	if (gInfo->shared_info->mode_count == count)
		return false;
	syslog(LOG_INFO, "intel_xe.accelerant: %" B_PRId64 " ms: %" B_PRIu32
		" modes, the combined desktop is %s\n", system_time() / 1000,
		gInfo->shared_info->mode_count,
		combined_listed() ? "listed" : "withdrawn");
	return true;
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


/*!	B_PROPOSE_DISPLAY_MODE, for the Screen preferences' multi-monitor
	settings tunnel (preferences/screen/multimon.cpp) only, answered as
	intel_extreme answers it: TestMultiMonSupport() succeeds while the
	combined mode is listed, which shows "Combine displays"; "Swap
	displays" stays "no" (the panel is always the left half). Any other
	proposal gets B_UNSUPPORTED, as without the hook.
*/
status_t
intel_xe_propose_display_mode(display_mode* target, const display_mode* low,
	const display_mode* high)
{
	if ((target->timing.flags & RADEON_MODE_MULTIMON_REQUEST) != 0
		&& (target->timing.flags & RADEON_MODE_MULTIMON_REPLY) == 0) {
		bool listed = combined_listed();
		log_request("multi-monitor test", *target,
			listed ? "supported" : "not supported, combined mode not listed");
		if (!listed)
			return B_UNSUPPORTED;
		target->timing.flags &= ~RADEON_MODE_MULTIMON_REQUEST;
		target->timing.flags |= RADEON_MODE_MULTIMON_REPLY;
		return B_OK;
	}

	bool tunnel = target->space == 0 && low->space == 0 && high->space == 0
		&& low->virtual_width == 0xffff && low->virtual_height == 0xffff
		&& high->virtual_width == 0 && high->virtual_height == 0
		&& target->timing.pixel_clock == 0
		&& low->timing.pixel_clock == 'TKTK'
		&& high->timing.pixel_clock == 'KTKT';
	if (!tunnel) {
		log_request("propose", *target, "not supported");
		return B_UNSUPPORTED;
	}
	if (!combined_listed() || target->h_display_start != ms_swap)
		return B_ERROR;
		// ms_use_laptop_panel and ms_tv_standard do not apply

	switch (target->v_display_start) {
		case 0:
			// get
			target->timing.flags = 0;
			return B_OK;
		case 1:
			// set: only "no"
			sSwapSetTime = system_time();
			syslog(LOG_INFO, "intel_xe.accelerant: %" B_PRId64 " ms: swap "
				"displays %s: %s\n", system_time() / 1000,
				target->timing.flags != 0 ? "yes" : "no",
				target->timing.flags == 0 ? "ok" : "not supported");
			return target->timing.flags == 0 ? B_OK : B_NOT_SUPPORTED;
	}
	return B_ERROR;
}


status_t
intel_xe_set_display_mode(display_mode* mode)
{
	if (mode == NULL)
		return B_BAD_VALUE;

	// the Screen preferences' Apply, followed by their "keep" dialog
	bool dialog = sSwapSetTime != 0
		&& system_time() - sSwapSetTime < SCREEN_PREFS_WINDOW;
	sSwapSetTime = 0;

	if (same_layout(*mode, gInfo->shared_info->current_mode)) {
		log_request("set", *mode, "already the driver's mode");
		return B_OK;
	}

	uint32 count = gInfo->shared_info->mode_count;
	for (uint32 index = 0; index < count; index++) {
		if (!same_layout(*mode, gInfo->mode_list[index]))
			continue;
		status_t status = ioctl(gInfo->device, INTEL_XE_SET_MODE, &index,
			sizeof(index)) == 0 ? B_OK : errno;
		char answer[64];
		snprintf(answer, sizeof(answer), "mode %" B_PRIu32 ", driver: %s",
			index, strerror(status));
		log_request("set", *mode, answer);

		// The dialog's Undo or countdown sets the previous mode, so it can
		// stand in for the HDMI trial's confirmation (a no-op without one).
		uint32 operation = INTEL_XE_CLONE_DIALOG;
		if (status == B_OK && dialog && is_combined(gInfo->mode_list[index])
			&& ioctl(gInfo->device, INTEL_XE_CLONE_CONTROL, &operation,
				sizeof(operation)) == 0) {
			syslog(LOG_INFO, "intel_xe.accelerant: %" B_PRId64 " ms: the "
				"Screen preferences' dialog decides the HDMI trial\n",
				system_time() / 1000);
		}
		return status;
	}
	log_request("set", *mode, "not in the mode list");
	return B_UNSUPPORTED;
}


status_t
intel_xe_get_display_mode(display_mode* currentMode)
{
	*currentMode = gInfo->shared_info->current_mode;
	return B_OK;
}


//!	The panel's own mode (the driver's first), also when the current one is
//!	scaled or the combined desktop that app_server falls back from.
status_t
intel_xe_get_preferred_display_mode(display_mode* preferredMode)
{
	*preferredMode = gInfo->mode_list[0];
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
