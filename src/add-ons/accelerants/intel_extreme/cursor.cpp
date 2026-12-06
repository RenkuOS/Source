/*
 * Copyright 2006-2008, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 */


#include "accelerant_protos.h"
#include "accelerant.h"

#include <string.h>


static bool
vlv_pipe_b_runs()
{
	return gInfo->shared_info->device_type.InGroup(INTEL_GROUP_VLV)
		&& (read32(INTEL_DISPLAY_B_PIPE_CONTROL) & INTEL_PIPE_ENABLED) != 0;
}


//! Alder Lake mirrors the cursor on pipe B (TGL_CURSOR_OFFSETS: pipe B at +0x1000), Valleyview
//! while a monitor runs on pipe B (Linux CURSOR_B_OFFSET: +0x40)
static uint32
cursor_pipe_count()
{
	return gInfo->shared_info->device_type.InGroup(INTEL_GROUP_ALD)
		|| vlv_pipe_b_runs() ? 2 : 1;
}


static uint32
cursor_offset(uint32 pipe)
{
	return pipe * (gInfo->shared_info->device_type.InGroup(INTEL_GROUP_VLV)
		? 0x40 : INTEL_DISPLAY_OFFSET);
}


static void
write_cursor_register(uint32 reg, uint32 value)
{
	for (uint32 pipe = 0; pipe < cursor_pipe_count(); pipe++)
		write32(reg + cursor_offset(pipe), value);
}


status_t
intel_set_cursor_shape(uint16 width, uint16 height, uint16 hotX, uint16 hotY,
	uint8* andMask, uint8* xorMask)
{
	if (width > 64 || height > 64)
		return B_BAD_VALUE;

	write_cursor_register(INTEL_CURSOR_CONTROL, 0);
		// disable cursor

	// In two-color mode, the data is ordered as follows (always 64 bit per
	// line):
	//	plane 1: line 0 (AND mask)
	//	plane 0: line 0 (XOR mask)
	//	plane 1: line 1 (AND mask)
	//	...
	//
	// If the planes add to the value 0x2, the corresponding pixel is
	// transparent, for 0x3 it inverts the background, so only the first
	// two palette entries will be used (since we're using the 2 color mode).

	uint8* data = gInfo->shared_info->cursor_memory;
	uint8 byteWidth = (width + 7) / 8;

	for (int32 y = 0; y < height; y++) {
		for (int32 x = 0; x < byteWidth; x++) {
			data[16 * y + x] = andMask[byteWidth * y + x];
			data[16 * y + x + 8] = xorMask[byteWidth * y + x];
		}
	}

	// set palette entries to white/black
	write_cursor_register(INTEL_CURSOR_PALETTE + 0, 0x00ffffff);
	write_cursor_register(INTEL_CURSOR_PALETTE + 4, 0);

	gInfo->shared_info->cursor_format = CURSOR_FORMAT_2_COLORS;

	write_cursor_register(INTEL_CURSOR_CONTROL,
		CURSOR_ENABLED | gInfo->shared_info->cursor_format);
	if (!gInfo->shared_info->device_type.InGroup(INTEL_GROUP_VLV))
		write_cursor_register(INTEL_CURSOR_SIZE, height << 12 | width);
			// Valleyview has no CURSIZE (Linux i915_reg.h)

	write_cursor_register(INTEL_CURSOR_BASE,
		(uint32)gInfo->shared_info->physical_graphics_memory
		+ gInfo->shared_info->cursor_buffer_offset);

	// changing the hot point changes the cursor position, too

	if (hotX != gInfo->shared_info->cursor_hot_x
		|| hotY != gInfo->shared_info->cursor_hot_y) {
		int32 x = read32(INTEL_CURSOR_POSITION);
		int32 y = x >> 16;
		x &= 0xffff;
		
		if (x & CURSOR_POSITION_NEGATIVE)
			x = -(x & CURSOR_POSITION_MASK);
		if (y & CURSOR_POSITION_NEGATIVE)
			y = -(y & CURSOR_POSITION_MASK);

		x += gInfo->shared_info->cursor_hot_x + pipe_x_offset(0);
		y += gInfo->shared_info->cursor_hot_y;

		gInfo->shared_info->cursor_hot_x = hotX;
		gInfo->shared_info->cursor_hot_y = hotY;

		intel_move_cursor(x, y);
	}

	return B_OK;
}


/*!	Valleyview: gives pipe B the cursor of pipe A while pipe B runs, and
	turns it off otherwise (a plane needs a running pipe).
*/
void
vlv_update_cursor_b()
{
	const uint32 offset = cursor_offset(1);
	write32(INTEL_CURSOR_CONTROL + offset,
		vlv_pipe_b_runs() ? read32(INTEL_CURSOR_CONTROL) : 0);
	write32(INTEL_CURSOR_POSITION + offset, read32(INTEL_CURSOR_POSITION));
	write32(INTEL_CURSOR_BASE + offset, read32(INTEL_CURSOR_BASE));
}


void
intel_move_cursor(uint16 _x, uint16 _y)
{
	// in combine mode each pipe gets the position relative to its half; the hardware clips
	// the cursor at the screen edges, so a straddling one shows partly on both
	for (uint32 pipe = 0; pipe < cursor_pipe_count(); pipe++) {
		int32 x = (int32)_x - gInfo->shared_info->cursor_hot_x - pipe_x_offset(pipe);
		int32 y = (int32)_y - gInfo->shared_info->cursor_hot_y;

		if (x < 0)
			x = -x | CURSOR_POSITION_NEGATIVE;
		if (y < 0)
			y = -y | CURSOR_POSITION_NEGATIVE;

		const uint32 offset = cursor_offset(pipe);
		write32(INTEL_CURSOR_POSITION + offset, (y << 16) | x);
		if (cursor_pipe_count() > 1) {
			// CURBASE arms the position update (Linux i9xx_cursor_update_arm())
			write32(INTEL_CURSOR_BASE + offset, read32(INTEL_CURSOR_BASE + offset));
		}
	}
}


void
intel_show_cursor(bool isVisible)
{
	if (gInfo->shared_info->cursor_visible == isVisible)
		return;

	write_cursor_register(INTEL_CURSOR_CONTROL, (isVisible ? CURSOR_ENABLED : 0)
		| gInfo->shared_info->cursor_format);
	write_cursor_register(INTEL_CURSOR_BASE,
		(uint32)gInfo->shared_info->physical_graphics_memory
		+ gInfo->shared_info->cursor_buffer_offset);

	gInfo->shared_info->cursor_visible = isVisible;
}

