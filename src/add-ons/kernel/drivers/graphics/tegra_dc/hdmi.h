/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef TEGRA_DC_HDMI_H
#define TEGRA_DC_HDMI_H


#include <SupportDefs.h>


// The second display controller and the HDMI block show the panel's frame
// buffer on an external screen while one is plugged in. The color depth is
// a window color depth code of the display controller.

status_t hdmi_start(uint32 physical, uint16 width, uint16 height,
	uint32 colorDepth, uint32 bytesPerRow);
void hdmi_stop();
void hdmi_set_source(uint32 colorDepth, uint32 bytesPerRow);

// The cursor: the part of the 64x64 B8G8R8A8 image at \a physical that is
// on the panel at \a x, \a y, starting \a skipX, \a skipY into the image
void hdmi_set_cursor(bool visible, uint32 physical, int32 x, int32 y,
	uint32 width, uint32 height, uint32 skipX, uint32 skipY);

// The video overlay, as window B of the panel's controller shows it
struct hdmi_overlay {
	bool	visible;
	uint32	physical;		// of the source buffer
	uint32	color_depth;
	uint32	byte_swap;
	uint32	options;		// window options: enable, filters, CSC
	uint32	bytes_per_pixel;
	uint32	bytes_per_row;
	uint32	source_x;		// in pixels
	uint32	source_y;
	uint32	source_width;
	uint32	source_height;
	uint32	x;				// on the panel
	uint32	y;
	uint32	width;
	uint32	height;
	bool	color_key;
	uint32	key_lower;
	uint32	key_upper;
};

void hdmi_set_overlay(const hdmi_overlay& overlay);

// A video shown on the whole HDMI screen instead of the mirrored panel
struct hdmi_video {
	bool	enabled;
	uint32	physical;		// of the frame
	uint32	color_depth;
	uint32	byte_swap;
	uint32	options;		// window options: enable, filters, CSC
	uint32	bytes_per_pixel;
	uint32	bytes_per_row;
	uint32	width;
	uint32	height;
};

void hdmi_set_video(const hdmi_video& video);
void hdmi_wait_for_video();
void hdmi_release_buffer(uint32 physical);

struct tegra_dc_hdmi_status;
void hdmi_get_status(tegra_dc_hdmi_status& status);
// stops the output and starts it again with the driver settings
void hdmi_reconnect();


#endif	// TEGRA_DC_HDMI_H
