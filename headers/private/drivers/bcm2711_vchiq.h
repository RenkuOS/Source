/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BCM2711_VCHIQ_H
#define _BCM2711_VCHIQ_H


#include <module.h>


/*!	VCHIQ is the message channel to the services of the VideoCore firmware
	of the Raspberry Pi 4 / 400 / CM4: sound output ("AUDS"), the multimedia
	components ("mmal": H.264 decoding, camera) and more. Kernel drivers use
	it through this module.

	The module loads only where the Raspberry Pi UEFI firmware's ACPI tables
	describe the VCHIQ doorbell (device "BCM2835"). The channel starts on
	first use; once the firmware knows our memory the module stays loaded
	until the next boot.
*/

#define BCM2711_VCHIQ_MODULE_NAME	"generic/bcm2711_vchiq/v1"

#define VCHIQ_FOURCC(a, b, c, d) \
	(((uint32)(a) << 24) | ((uint32)(b) << 16) | ((uint32)(c) << 8) \
		| (uint32)(d))


typedef struct bcm2711_vchiq_module_info {
	module_info	info;

	/*!	Starts the channel: gives the firmware our memory and connects.
		Only the first call does the work; open_service() calls it too.
	*/
	status_t	(*start)();

} bcm2711_vchiq_module_info;


#endif	/* _BCM2711_VCHIQ_H */
