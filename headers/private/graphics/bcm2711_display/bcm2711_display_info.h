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
	// monitor's preferred one first. While HDMI1 has a monitor (heads 2),
	// each follows a second time twice as wide, with B_SCROLL: the desktop
	// across both, as the Screen preferences combine displays.
	uint32			mode_count;
	display_mode	modes[2 * BCM2711_DISPLAY_MAX_MODES];
	uint32			current_mode;		// index into modes
	uint32			heads;
	uint32			swap_heads;			// HDMI1 shows the left half
	uint32			virtual_height;		// rows: the mode's, or two pages
	uint32			display_start;		// first row shown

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
		// bcm2711_display_set_mode
	BCM2711_DISPLAY_SET_DPMS_MODE,
		// uint32, B_DPMS_*: anything but B_DPMS_ON turns HDMI0 off
	BCM2711_DISPLAY_SET_CURSOR_BITMAP,
		// bcm2711_display_cursor_bitmap
	BCM2711_DISPLAY_MOVE_CURSOR,
		// uint16[2], x and y of the hot spot
	BCM2711_DISPLAY_SHOW_CURSOR,
		// uint32, 0 hides, 1 shows
	BCM2711_DISPLAY_MOVE_DISPLAY,
		// uint16[2], the first column and row of the frame buffer shown
	BCM2711_DISPLAY_GET_RETRACE_SEMAPHORE,
		// sem_id, released at the end of every frame of HDMI0
	BCM2711_DISPLAY_UPDATE_DISPLAYS,
		// uint32, set to 1 when the mode list changed: a monitor with
		// another EDID on HDMI0, or one connected to or gone from HDMI1
	BCM2711_DISPLAY_SET_SWAP_HEADS,
		// uint32, 1 puts HDMI1 on the left of a desktop across both
};


struct bcm2711_display_set_mode {
	uint32			index;				// into the shared info's modes
	uint32			virtual_height;
		// the mode's height up to twice that and one row: a second page
		// to flip to
};


#define BCM2711_DISPLAY_CURSOR_SIZE		64

struct bcm2711_display_cursor_bitmap {
	uint16			width;			// at most BCM2711_DISPLAY_CURSOR_SIZE
	uint16			height;
	uint16			hot_x;
	uint16			hot_y;
	uint32			bytes_per_row;
	const void*		bits;
		// B_RGBA32, premultiplied as app_server keeps its cursors, in the
		// caller's address space
};


#endif	// BCM2711_DISPLAY_INFO_H
