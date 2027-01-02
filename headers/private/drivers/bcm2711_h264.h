/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BCM2711_H264_H
#define _BCM2711_H264_H


#include <Drivers.h>


/*!	The H.264 decoder of the Raspberry Pi 4's firmware for user programs.
	Each open file descriptor is a decoder of its own: set it up once, then
	send the stream and fetch the pictures. The calls of one descriptor are
	done one after the other.

	There are only one or two decoders in the whole system, so be ready to
	decode in software: BCM2711_H264_SETUP fails with B_BUSY if all are in
	use. One that had no call for half a second is taken away when another
	program needs it. All its calls then fail with B_CANCELED; it can be set
	up again, and starts at a key frame.
*/

#define BCM2711_H264_DEVICE		"/dev/video/bcm2711_h264/0"

#define BCM2711_H264_MAX_WIDTH	1920
#define BCM2711_H264_MAX_HEIGHT	1088

#define BCM2711_H264_MAX_TIMEOUT	10000000LL

enum {
	BCM2711_H264_SETUP = B_DEVICE_OP_CODES_END + 0x4800,
		// bcm2711_h264_setup
	BCM2711_H264_SEND,
		// bcm2711_h264_input
	BCM2711_H264_GET_FRAME,
		// bcm2711_h264_frame
	BCM2711_H264_FLUSH
		// no argument: drops everything under way, for a seek
};

// for bcm2711_h264_input::flags
#define BCM2711_H264_UNIT_START		0x1
#define BCM2711_H264_UNIT_END		0x2
	// the first and the last piece of an access unit
#define BCM2711_H264_END_OF_STREAM	0x4
	// without data; only BCM2711_H264_FLUSH starts a new stream

typedef struct bcm2711_h264_setup {
	uint32		width;
	uint32		height;
	uint32		input_size;		// out: the most one call can send
} bcm2711_h264_setup;

/*!	BCM2711_H264_SEND: a piece of the stream with start codes (Annex B). An
	access unit larger than input_size goes in pieces.
	Errors: B_WOULD_BLOCK (there is no room, but a picture to fetch first),
	B_TIMED_OUT (no room in time), B_INTERRUPTED (try again). Any other error
	is final.
*/
typedef struct bcm2711_h264_input {
	const void*	data;
	uint32		size;
	uint32		flags;
	int64		time;			// returned with the picture, in microseconds
	bigtime_t	timeout;
} bcm2711_h264_input;

/*!	BCM2711_H264_GET_FRAME: copies the next picture in display order to data.
	It is I420: slice_height rows of stride bytes of luma, then Cb and Cr, each
	with half as many rows of half the length.
	Errors: B_WOULD_BLOCK (the decoder has taken all input and may need more
	for the next picture), B_TIMED_OUT, B_INTERRUPTED (try again),
	B_BUFFER_OVERFLOW (data is too small; all but the picture itself is filled
	in, and it is still there), B_LAST_BUFFER_ERROR (the stream has ended).
	Any other error is final.
*/
typedef struct bcm2711_h264_frame {
	void*		data;
	uint32		size;			// of data; out: of the picture
	uint32		stride;
	uint32		slice_height;
	uint32		x;				// the visible part
	uint32		y;
	uint32		width;
	uint32		height;
	int64		time;
	bigtime_t	timeout;
} bcm2711_h264_frame;


#endif	/* _BCM2711_H264_H */
