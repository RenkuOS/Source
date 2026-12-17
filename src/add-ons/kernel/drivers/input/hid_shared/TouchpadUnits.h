/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef HID_TOUCHPAD_UNITS_H
#define HID_TOUCHPAD_UNITS_H


//!	Conversions of HID touchpad values for movement_maker.


#include <SupportDefs.h>


//!	The pressure a HID touchpad reports for the hardest press.
#define HID_TOUCHPAD_MAX_PRESSURE	200


/*!	Scales a tip pressure \a value of the logical range \a minimum to
	\a maximum to 1 to HID_TOUCHPAD_MAX_PRESSURE: a contact always has some
	pressure.
*/
static inline uint8
hid_touchpad_pressure(uint32 value, uint32 minimum, uint32 maximum)
{
	if (maximum <= minimum)
		return HID_TOUCHPAD_MAX_PRESSURE;

	value = min_c(max_c(value, minimum), maximum);
	uint32 pressure = (uint32)((uint64)(value - minimum)
		* HID_TOUCHPAD_MAX_PRESSURE / (maximum - minimum));
	return (uint8)max_c(pressure, (uint32)1);
}


#endif	// HID_TOUCHPAD_UNITS_H
