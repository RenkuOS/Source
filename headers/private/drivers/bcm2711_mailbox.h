/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BCM2711_MAILBOX_H
#define _BCM2711_MAILBOX_H


#include <module.h>


#define BCM2711_MAILBOX_MODULE_NAME "generic/bcm2711_mailbox/v1"

/*!	Size limit of a property message passed to call_property(). */
#define BCM2711_MAILBOX_MAX_MESSAGE_SIZE 4096


/*!	The property channel of the VideoCore firmware mailbox of the Raspberry
	Pi 4 / 400 / CM4, for all drivers that need it. Messages go through one
	lock, so that no driver takes another one's reply.

	The module only loads when the ACPI tables were made by the Raspberry Pi
	UEFI firmware (DSDT OEM ID "RPIFDN").
*/
typedef struct bcm2711_mailbox_module_info {
	module_info	info;

	/*!	Sends a complete property message: the size word, the request code,
		the tags and the end tag, \a size bytes in total. The answer of the
		firmware is copied back to \a message. Returns \c B_OK if the
		firmware processed the message; the caller checks the response bit
		of each tag.
	*/
	status_t	(*call_property)(uint32* message, size_t size);

	/*!	Sends a single tag. \a values holds \a valueWords words that are sent
		to the firmware, and are replaced by its answer. Fails if the tag was
		not answered.
	*/
	status_t	(*property)(uint32 tag, uint32* values, uint32 valueWords);
} bcm2711_mailbox_module_info;


#endif	/* _BCM2711_MAILBOX_H */
