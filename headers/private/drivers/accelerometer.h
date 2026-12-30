/*
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ported-from: air/OS (github.com/airos-works/haiku),
 *	headers/private/drivers/accelerometer.h, the accelerometer part
 * Ported-from-license: MIT
 */
#ifndef _ACCELEROMETER_H
#define _ACCELEROMETER_H


#include <Drivers.h>
#include <OS.h>


/*	Accelerometers, for programs.

	/dev/sensor/accelerometer/<n> is one accelerometer. It measures the force
	that keeps the device from falling, in thousandths of the standard
	gravity (mg), along the axes of the part of the machine it sits in:

		x	to the right
		y	to the top (of the screen)
		z	out of the screen, towards the user

	A screen that lies on a table, face up, reads (0, 0, 1000); one that stands
	upright reads (0, 1000, 0). (The driver has turned the sensor's own axes
	into these with what it knows about how the chip is mounted.)
	ACCELEROMETER_GET_SAMPLE reads the sensor; reading the device as a file
	gives the same as a line of text, "x y z".
*/

#define ACCELEROMETER_DEVICE_DIRECTORY	"/dev/sensor/accelerometer"

#define ACCELEROMETER_API_VERSION		1

enum {
	ACCELEROMETER_GET_INFO = B_DEVICE_OP_CODES_END + 0x4100,
		// accelerometer_info
	ACCELEROMETER_GET_SAMPLE
		// accelerometer_sample
};

// accelerometer_info.location
enum {
	ACCELEROMETER_LOCATION_UNKNOWN = 0,
	ACCELEROMETER_LOCATION_DISPLAY,
	ACCELEROMETER_LOCATION_BASE
};

typedef struct accelerometer_info {
	uint32		version;		// ACCELEROMETER_API_VERSION
	uint32		location;
	char		name[32];		// the chip, "KXCJK-1013"
	int32		range;			// mg, the largest force it measures
	int32		resolution;		// µg, one step of the sensor
} accelerometer_info;

typedef struct accelerometer_sample {
	bigtime_t	time;			// system_time() when it was read
	int32		x;				// mg
	int32		y;
	int32		z;
	uint32		_reserved;
} accelerometer_sample;


#endif	/* _ACCELEROMETER_H */
