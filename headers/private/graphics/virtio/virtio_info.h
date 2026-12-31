/*
 * Copyright 2005-2009, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef VIRTIO_INFO_H
#define VIRTIO_INFO_H


#include <Drivers.h>
#include <Accelerant.h>

#include <edid.h>


struct virtio_gpu_shared_info {
	area_id			mode_list_area;		// area containing display mode list
	uint32			mode_count;
	display_mode	current_mode;
	uint32			bytes_per_row;

	area_id			frame_buffer_area;	// area of frame buffer
	uint8*			frame_buffer;
		// pointer to frame buffer (visible by all apps!)

	edid1_raw		edid_raw;
	bool			has_edid;
	uint32			dpms_capabilities;

	char			name[32];
	uint32			vram_size;

	uint32			max_width;			// the framebuffer's size, which
	uint32			max_height;			// limits the display modes

	int32			damage_reporting;	// set by the accelerant, see
	int32			damage_sequence;	// accelerant_set_damage_reporting
	int32			present_gen;		// seqlock (odd while updating)
	uint64			present_sequence;
	bigtime_t		present_time;
	bigtime_t		refresh_interval;
};

//----------------- ioctl() interface ----------------

// list ioctls
enum {
	VIRTIO_GPU_GET_PRIVATE_DATA = B_DEVICE_OP_CODES_END + 1,
	VIRTIO_GPU_GET_DEVICE_NAME,
	VIRTIO_GPU_SET_DISPLAY_MODE,

	VIRTIO_GPU_WAIT_DISPLAY_CHANGE,	// virtio_gpu_display_change
};

// The size the host would like the display to have, usually that of its window.
// Returns once "change" differs from the number of changes there were.
struct virtio_gpu_display_change {
	int32			change;			// in: from the last call, or -1; out
	uint32			width;			// out, 0 if the host turned it off
	uint32			height;			// out
	bigtime_t		timeout;		// relative; 0: only look, < 0: forever
};


#endif	/* VIRTIO_INFO_H */
