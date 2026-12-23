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


/*!	Returns the size of the physical range \a minimum to \a maximum in tenths
	of a millimetre, or 0 if it is not a length or does not fit in 16 bits.
	\a unit and \a unitExponent are the Unit and Unit Exponent global items
	(HID 1.11, section 6.2.2.7): a length is 0x11 (SI linear, centimetre) or
	0x13 (English linear, inch), and the exponent is a 4 bit signed value
	that some descriptors give as a whole byte.
*/
static inline uint32
hid_touchpad_physical_size(int32 minimum, int32 maximum, uint8 unitExponent,
	uint32 unit)
{
	uint64 tenthsPerUnit;
	if (unit == 0x11)
		tenthsPerUnit = 100;
	else if (unit == 0x13)
		tenthsPerUnit = 254;
	else
		return 0;

	if (maximum <= minimum)
		return 0;

	int32 exponent = unitExponent & 0x0f;
	if (exponent > 7)
		exponent -= 16;

	uint64 size = (uint64)((int64)maximum - minimum) * tenthsPerUnit;
	for (; exponent > 0; exponent--) {
		size *= 10;
		if (size > 0xffff)
			return 0;
	}
	for (; exponent < 0; exponent++)
		size /= 10;

	return size <= 0xffff ? (uint32)size : 0;
}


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
