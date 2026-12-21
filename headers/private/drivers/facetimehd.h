/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _FACETIMEHD_H
#define _FACETIMEHD_H


#define FACETIMEHD_DEVICE_DIR		"/dev/video/facetimehd"
#define FACETIMEHD_DEVICE_PREFIX	"video/facetimehd"

#define FACETIMEHD_PIX_FMT_YUYV		1

#define FACETIMEHD_MIN_WIDTH		320
#define FACETIMEHD_MIN_HEIGHT		240
#define FACETIMEHD_DEFAULT_WIDTH	1280
#define FACETIMEHD_DEFAULT_HEIGHT	720
#define FACETIMEHD_DEFAULT_FPS		30


#if defined(__HAIKU__) || defined(_KERNEL_MODE)

#include <Drivers.h>
#include <OS.h>

enum {
	FACETIMEHD_CTRL_BRIGHTNESS = 1,
	FACETIMEHD_CTRL_CONTRAST,
	FACETIMEHD_CTRL_SATURATION,
	FACETIMEHD_CTRL_HUE,
	FACETIMEHD_CTRL_AUTO_WHITE_BALANCE,
	FACETIMEHD_CTRL_EXPOSURE_AUTO_PRIORITY,
};

enum {
	FACETIMEHD_GET_INFO = B_DEVICE_OP_CODES_END + 100,
	FACETIMEHD_GET_FORMAT,
	FACETIMEHD_SET_FORMAT,
	FACETIMEHD_START_STREAMING,
	FACETIMEHD_STOP_STREAMING,
	FACETIMEHD_DEQUEUE_FRAME,
	FACETIMEHD_GET_CONTROL,
	FACETIMEHD_SET_CONTROL,
	FACETIMEHD_LOAD_FIRMWARE,
};

typedef struct facetimehd_info {
	uint32	sensor_width;
	uint32	sensor_height;
	uint16	sensor_id0;
	uint16	sensor_id1;
	uint32	active_width;
	uint32	active_height;
	uint32	frame_rate;
	uint8	firmware_loaded;
	uint8	streaming;
	uint8	reserved[2];
} facetimehd_info;

typedef struct facetimehd_format {
	uint32	width;
	uint32	height;
	uint32	bytes_per_line;
	uint32	frame_size;
	uint32	pixel_format;
	uint32	frame_rate;
} facetimehd_format;

typedef struct facetimehd_frame {
	void*		data;
	size_t		buffer_size;
	size_t		bytes_used;
	uint32		sequence;
	bigtime_t	timestamp;
	bigtime_t	timeout;
} facetimehd_frame;

typedef struct facetimehd_control {
	uint32	id;
	int32	value;
} facetimehd_control;


#endif /* __HAIKU__ || _KERNEL_MODE */


#endif /* _FACETIMEHD_H */
