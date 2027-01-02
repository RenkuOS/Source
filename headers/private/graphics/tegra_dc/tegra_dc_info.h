/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef TEGRA_DC_INFO_H
#define TEGRA_DC_INFO_H


#include <Accelerant.h>
#include <Drivers.h>
#include <edid.h>


#define TEGRA_DC_ACCELERANT_NAME	"tegra_dc.accelerant"
#define TEGRA_DC_DEVICE_NAME		"graphics/tegra_dc"


/*!	Shared between the kernel driver and the accelerant (cloned read-write
	by it). The kernel driver owns the hardware: the accelerant only reads
	this and asks for changes through the ioctls below.
*/
struct tegra_dc_shared_info {
	area_id			mode_list_area;		// created by the primary accelerant
	uint32			mode_count;

	display_mode	current_mode;
	uint32			bytes_per_row;

	display_timing	timing;				// as the firmware set the panel up
	uint32			frame_buffer_size;	// bytes mapped for scanout

	sem_id			vblank_sem;
	uint32			vblank_count;		// vertical blank interrupts so far

	bool			has_backlight;		// the backlight PWM runs
	uint32			dpms_mode;			// B_DPMS_*

	edid1_info		edid_info;
	bool			has_edid;
};


enum {
	TEGRA_DC_GET_PRIVATE_DATA = B_DEVICE_OP_CODES_END + 1,
		// area_id of the shared info
	TEGRA_DC_GET_DEVICE_NAME,
		// char[B_PATH_NAME_LENGTH]
	TEGRA_DC_CLONE_FRAME_BUFFER,
		// area_info of a clone of the scanout memory in the caller
	TEGRA_DC_SET_DISPLAY_MODE,
		// display_mode
	TEGRA_DC_GET_BRIGHTNESS,
		// uint32, backlight duty cycle 0 - 256
	TEGRA_DC_SET_BRIGHTNESS,
		// uint32, backlight duty cycle 1 - 256
	TEGRA_DC_SET_DPMS_MODE,
		// uint32, B_DPMS_*
	TEGRA_DC_SET_CURSOR_BITMAP,
		// tegra_dc_cursor_bitmap
	TEGRA_DC_MOVE_CURSOR,
		// uint16[2], x and y of the hot spot
	TEGRA_DC_SHOW_CURSOR,
		// uint32, 0 hides
	TEGRA_DC_ALLOCATE_BACK_BUFFER,
		// tegra_dc_back_buffer, for TEGRA_DC_PRESENT
	TEGRA_DC_PRESENT,
		// tegra_dc_present, copies from the back buffer to the screen
};


struct tegra_dc_back_buffer {
	uint32			height;			// in
	uint32			bytes_per_row;	// in
	area_id			area;			// out, belongs to the caller
};


#define TEGRA_DC_MAX_PRESENT_RECTS	64

struct tegra_dc_present {
	uint32			count;
	const fill_rect_params*	rects;	// both corners belong to them
};


#define TEGRA_DC_CURSOR_SIZE		64

struct tegra_dc_cursor_bitmap {
	uint16			width;
	uint16			height;
	uint16			hot_x;
	uint16			hot_y;
	uint32			bytes_per_row;
	const void*		bits;			// B_RGBA32, in the caller's address space
};


#endif	// TEGRA_DC_INFO_H
