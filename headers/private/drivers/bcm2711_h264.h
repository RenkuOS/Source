/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BCM2711_H264_H
#define _BCM2711_H264_H


#include <Drivers.h>


/*!	The H.264 decoder of the Raspberry Pi 4's firmware for user programs.
	Each open file descriptor is a decoder of its own. The calls of one
	descriptor are done one after the other.

	There are only one or two decoders in the whole system, so be ready to
	decode in software: BCM2711_H264_SETUP fails with B_BUSY if all are in
	use.
*/

#define BCM2711_H264_DEVICE		"/dev/video/bcm2711_h264/0"

#define BCM2711_H264_MAX_WIDTH	1920
#define BCM2711_H264_MAX_HEIGHT	1088

enum {
	BCM2711_H264_SETUP = B_DEVICE_OP_CODES_END + 0x4800,
		// bcm2711_h264_setup
};

typedef struct bcm2711_h264_setup {
	uint32		width;
	uint32		height;
	uint32		input_size;		// out: the most one call can send
} bcm2711_h264_setup;


#endif	/* _BCM2711_H264_H */
