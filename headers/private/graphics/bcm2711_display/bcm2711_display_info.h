/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef BCM2711_DISPLAY_INFO_H
#define BCM2711_DISPLAY_INFO_H


#include <Accelerant.h>
#include <Drivers.h>


#define BCM2711_DISPLAY_ACCELERANT_NAME	"bcm2711_display.accelerant"
#define BCM2711_DISPLAY_DEVICE_NAME		"graphics/bcm2711_display"
#define BCM2711_DISPLAY_MAX_MODES		32


/*!	Shared between the kernel driver and the accelerant, which clones it
	read only: the driver owns the display, the accelerant asks for changes
	through the ioctls below.
*/
struct bcm2711_display_shared_info {
	// what HDMI0 can show of the monitor's EDID timings, B_RGB32; the
	// monitor's preferred one first
	uint32			mode_count;
	display_mode	modes[BCM2711_DISPLAY_MAX_MODES];
	uint32			current_mode;		// index into modes

	uint32			bytes_per_row;
	uint32			frame_buffer_size;
	uint32			frame_buffer_generation;
		// changes when the driver replaces the frame buffer
	uint32			dpms_mode;			// B_DPMS_ON or B_DPMS_OFF

	uint32			edid_length;		// base block and first extension
	uint8			edid[256];
};


enum {
	BCM2711_DISPLAY_GET_PRIVATE_DATA = B_DEVICE_OP_CODES_END + 1,
		// area_id of the shared info
	BCM2711_DISPLAY_CLONE_FRAME_BUFFER,
		// area_info of a clone of the frame buffer in the caller's team
	BCM2711_DISPLAY_SET_DISPLAY_MODE,
		// uint32, index into the shared info's modes
	BCM2711_DISPLAY_SET_DPMS_MODE,
		// uint32, B_DPMS_*: anything but B_DPMS_ON turns HDMI0 off
};


#endif	// BCM2711_DISPLAY_INFO_H
