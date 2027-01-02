/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "accelerant.h"


extern "C" void*
get_accelerant_hook(uint32 feature, void* data)
{
	switch (feature) {
		// general
		case B_INIT_ACCELERANT:
			return (void*)intel_xe_init_accelerant;
		case B_UNINIT_ACCELERANT:
			return (void*)intel_xe_uninit_accelerant;
		case B_CLONE_ACCELERANT:
			return (void*)intel_xe_clone_accelerant;
		case B_ACCELERANT_CLONE_INFO_SIZE:
			return (void*)intel_xe_accelerant_clone_info_size;
		case B_GET_ACCELERANT_CLONE_INFO:
			return (void*)intel_xe_get_accelerant_clone_info;
		case B_GET_ACCELERANT_DEVICE_INFO:
			return (void*)intel_xe_get_accelerant_device_info;
		case B_ACCELERANT_RETRACE_SEMAPHORE:
			return (void*)intel_xe_accelerant_retrace_semaphore;

		// mode configuration
		case B_ACCELERANT_MODE_COUNT:
			return (void*)intel_xe_accelerant_mode_count;
		case B_GET_MODE_LIST:
			return (void*)intel_xe_get_mode_list;
		case B_PROPOSE_DISPLAY_MODE:
			return (void*)intel_xe_propose_display_mode;
		case B_SET_DISPLAY_MODE:
			return (void*)intel_xe_set_display_mode;
		case B_GET_DISPLAY_MODE:
			return (void*)intel_xe_get_display_mode;
		case B_GET_PREFERRED_DISPLAY_MODE:
			return (void*)intel_xe_get_preferred_display_mode;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)intel_xe_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)intel_xe_get_pixel_clock_limits;

		// DPMS and backlight
		case B_DPMS_CAPABILITIES:
			return (void*)intel_xe_dpms_capabilities;
		case B_DPMS_MODE:
			return (void*)intel_xe_dpms_mode;
		case B_SET_DPMS_MODE:
			return (void*)intel_xe_set_dpms_mode;
		case B_SET_BRIGHTNESS:
			return (void*)intel_xe_set_brightness;
		case B_GET_BRIGHTNESS:
			return (void*)intel_xe_get_brightness;
		case B_UPDATE_CONNECTED_DISPLAYS:
			return (void*)intel_xe_update_connected_displays;
	}

	return NULL;
}
