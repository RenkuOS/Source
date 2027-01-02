/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "accelerant_protos.h"

#include <driver_settings.h>


/*!	"hardware_cursor false" in the tegra_dc driver settings leaves the
	cursor to app_server.
*/
static bool
hardware_cursor_enabled()
{
	void* settings = load_driver_settings("tegra_dc");
	bool enabled = get_driver_boolean_parameter(settings, "hardware_cursor",
		true, true);
	unload_driver_settings(settings);
	return enabled;
}


extern "C" void*
get_accelerant_hook(uint32 feature, void* data)
{
	switch (feature) {
		// general
		case B_INIT_ACCELERANT:
			return (void*)tegra_dc_init_accelerant;
		case B_UNINIT_ACCELERANT:
			return (void*)tegra_dc_uninit_accelerant;
		case B_CLONE_ACCELERANT:
			return (void*)tegra_dc_clone_accelerant;
		case B_ACCELERANT_CLONE_INFO_SIZE:
			return (void*)tegra_dc_accelerant_clone_info_size;
		case B_GET_ACCELERANT_CLONE_INFO:
			return (void*)tegra_dc_get_accelerant_clone_info;
		case B_GET_ACCELERANT_DEVICE_INFO:
			return (void*)tegra_dc_get_accelerant_device_info;
		case B_ACCELERANT_RETRACE_SEMAPHORE:
			return (void*)tegra_dc_accelerant_retrace_semaphore;

		// modes
		case B_ACCELERANT_MODE_COUNT:
			return (void*)tegra_dc_accelerant_mode_count;
		case B_GET_MODE_LIST:
			return (void*)tegra_dc_get_mode_list;
		case B_PROPOSE_DISPLAY_MODE:
			return (void*)tegra_dc_propose_display_mode;
		case B_SET_DISPLAY_MODE:
			return (void*)tegra_dc_set_display_mode;
		case B_GET_DISPLAY_MODE:
			return (void*)tegra_dc_get_display_mode;
		case B_GET_PREFERRED_DISPLAY_MODE:
			return (void*)tegra_dc_get_preferred_display_mode;
		case B_GET_EDID_INFO:
			return (void*)tegra_dc_get_edid_info;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)tegra_dc_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)tegra_dc_get_pixel_clock_limits;

		// cursor
		case B_SET_CURSOR_BITMAP:
			return hardware_cursor_enabled()
				? (void*)tegra_dc_set_cursor_bitmap : NULL;
		case B_MOVE_CURSOR:
			return hardware_cursor_enabled()
				? (void*)tegra_dc_move_cursor : NULL;
		case B_SHOW_CURSOR:
			return hardware_cursor_enabled()
				? (void*)tegra_dc_show_cursor : NULL;

		// brightness and display power
		case B_SET_BRIGHTNESS:
			return (void*)tegra_dc_set_brightness;
		case B_GET_BRIGHTNESS:
			return (void*)tegra_dc_get_brightness;
		case B_DPMS_CAPABILITIES:
			return (void*)tegra_dc_dpms_capabilities;
		case B_DPMS_MODE:
			return (void*)tegra_dc_dpms_mode;
		case B_SET_DPMS_MODE:
			return (void*)tegra_dc_set_dpms_mode;

		// overlay
		case B_OVERLAY_COUNT:
			return (void*)tegra_dc_overlay_count;
		case B_OVERLAY_SUPPORTED_SPACES:
			return (void*)tegra_dc_overlay_supported_spaces;
		case B_OVERLAY_SUPPORTED_FEATURES:
			return (void*)tegra_dc_overlay_supported_features;
		case B_ALLOCATE_OVERLAY_BUFFER:
			return (void*)tegra_dc_allocate_overlay_buffer;
		case B_RELEASE_OVERLAY_BUFFER:
			return (void*)tegra_dc_release_overlay_buffer;
		case B_GET_OVERLAY_CONSTRAINTS:
			return (void*)tegra_dc_get_overlay_constraints;
		case B_ALLOCATE_OVERLAY:
			return (void*)tegra_dc_allocate_overlay;
		case B_RELEASE_OVERLAY:
			return (void*)tegra_dc_release_overlay;
		case B_CONFIGURE_OVERLAY:
			return (void*)tegra_dc_configure_overlay;
	}

	return NULL;
}
