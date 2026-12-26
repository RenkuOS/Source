/*
 * SPDX-License-Identifier: MIT
 * RenkuOS I2C ELAN driver, ELANReport.h
 * Validate and unpack a native frame without changing gesture history.
 * The caller owns I2C transfers, tracking and button emulation.
 * Adapted from Haiku ELANDevice.cpp, distributed under the MIT license.
 * Copyright (c) 2026 Haiku Terra Touchpad Port contributors
 * Copyright 2020, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2008-2011, Michael Lotz <mmlr@mlotz.ch>
 * Copyright 2020, 2022 Vladimir Kondratyev <wulf@FreeBSD.org>
 * Copyright 2023 Vladimir Serbinenko <phcoder@gmail.com>
 */
#ifndef I2C_ELAN_REPORT_H
#define I2C_ELAN_REPORT_H

#include <stddef.h>
#include <stdint.h>


#define ETP_I2C_REPORT_LEN		34
#define ETP_I2C_REPORT_LEN_ID2	39
#define ELAN_MAX_REPORT_LENGTH	ETP_I2C_REPORT_LEN_ID2
#define ELAN_MAX_FINGERS		5


struct elan_finger {
	uint32_t	x;
	uint32_t	y;
	uint32_t	pressure;
	uint32_t	width;
};


struct elan_report {
	elan_finger	fingers[ELAN_MAX_FINGERS];
	uint32_t	mask;
	int			count;
	uint8_t		buttons;
	uint8_t		length;
	uint8_t		rawMask;
	bool		released;
	bool		cancelTap;
};


enum elan_report_status {
	ELAN_BAD_REPORT,
	ELAN_IGNORE_REPORT,
	ELAN_TOUCH_REPORT
};


// The caller retains the last sample across reads and clears it on wake.
// Only a complete touch frame can update the three physical button bits.
static inline elan_report_status
decode_elan_report(const uint8_t* data, size_t capacity, uint16_t maxX,
	uint16_t maxY, uint8_t pressureAdjustment, elan_report& result)
{
	// The little-endian length includes itself and the report ID.
	if (data == NULL || capacity < 3 || maxX == 0 || maxY == 0)
		return ELAN_BAD_REPORT;
	const size_t length = data[0] | (size_t)data[1] << 8;
	// Empty reads, reset acknowledgements and TrackPoint reports are
	// normal traffic. They don't use the touchpad's error log budget.
	if (length == 0 || length == 0xffff || data[2] == 0x5e || data[2] == 0x5f)
		return ELAN_IGNORE_REPORT;

	const bool precise = data[2] == 0x60;
	if ((!precise && data[2] != 0x5d) || length < 4 || length > capacity
		|| length > ELAN_MAX_REPORT_LENGTH) {
		return ELAN_BAD_REPORT;
	}

	// The transfer size includes padding. Require only the fields for
	// the active slots. Keep using the contact mask to recognize lifts.
	// Some devices may still have active slots with bit 6 of byte 30 set.
	elan_report report = {};
	report.length = (uint8_t)length;
	report.buttons = data[3] & 7;
	report.released = result.buttons != 0 && report.buttons == 0;
	report.rawMask = data[3] >> 3;
	report.mask = report.rawMask;
	size_t offset = 4;
	for (unsigned i = 0; i < ELAN_MAX_FINGERS; i++) {
		if ((report.mask & (1U << i)) == 0)
			continue;

		// Contacts are packed. Precise widths are indexed by slot.
		if (offset + 5 > length || (precise && 33U + i >= length))
			return ELAN_BAD_REPORT;
		const uint8_t* finger = data + offset;
		offset += 5;
		elan_finger contact;
		uint8_t traces;
		if (precise) {
			contact.x = (uint32_t)finger[0] << 8 | finger[1];
			contact.y = (uint32_t)finger[2] << 8 | finger[3];
			traces = data[33 + i];
		} else {
			contact.x = ((uint32_t)finger[0] & 0xf0) << 4 | finger[1];
			contact.y = ((uint32_t)finger[0] & 0x0f) << 8 | finger[2];
			traces = finger[3];
		}

		// Skip only this slot. Keep the physical buttons and other fingers.
		if (contact.x > maxX || contact.y > maxY) {
			report.mask &= ~(1U << i);
			continue;
		}

		contact.pressure = (uint32_t)finger[4] + pressureAdjustment;
		uint32_t widthX = traces & 0xf;
		uint32_t widthY = traces >> 4;
		contact.width = widthX > widthY ? widthX : widthY;
		report.fingers[i] = contact;
		report.count++;
	}

	// A finger that stays down as it crosses the edge can look like a
	// lift on the way out or a new tap on the way back. A resting finger
	// outside the pad mustn't interfere with taps by the other fingers.
	const uint32_t held = report.rawMask & result.rawMask;
	report.cancelTap = report.released
		|| ((report.mask ^ result.mask) & held) != 0;
	result = report;
	return ELAN_TOUCH_REPORT;
}


#endif // I2C_ELAN_REPORT_H
/* end of ELANReport.h */
