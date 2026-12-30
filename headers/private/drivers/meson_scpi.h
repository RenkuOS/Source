/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _MESON_SCPI_H
#define _MESON_SCPI_H


#include <module.h>


#define MESON_SCPI_MODULE_NAME "generic/meson_scpi/v1"

#define MESON_SCPI_MAX_POINTS	16


struct meson_scpi_point {
	uint32	hertz;
	uint32	millivolts;
};


/*!	The system control processor (SCP) of the Amlogic S905X, which owns the
	CPU clock, its supply and the temperature sensor. One lock for all
	drivers, so that no driver takes another one's reply. Every call can block
	for up to 0.1 s.
*/
typedef struct meson_scpi_module_info {
	module_info	info;

	/*!	The operating points of the CPUs, slowest first. */
	status_t	(*get_points)(meson_scpi_point points[MESON_SCPI_MAX_POINTS],
					uint32* _count);
	status_t	(*get_point)(uint32* _index);

	/*!	The SCP changes the supply and the clock, in the right order. */
	status_t	(*set_point)(uint32 index);

	/*!	The temperature of the SoC, in degrees Celsius. */
	status_t	(*get_temperature)(int32* _celsius);
} meson_scpi_module_info;


#endif	/* _MESON_SCPI_H */
