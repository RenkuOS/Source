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


/*!	The system control processor (SCP) of the Amlogic S905X, which owns the
	CPU clock, its supply and the temperature sensor. One lock for all
	drivers, so that no driver takes another one's reply. Every call can block
	for up to 0.1 s.
*/
typedef struct meson_scpi_module_info {
	module_info	info;

	/*!	The temperature of the SoC, in degrees Celsius. */
	status_t	(*get_temperature)(int32* _celsius);
} meson_scpi_module_info;


#endif	/* _MESON_SCPI_H */
