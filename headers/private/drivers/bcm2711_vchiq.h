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

//! The most a message can carry.
#define VCHIQ_MAX_MESSAGE_SIZE	(4096 - 8)


struct vchiq_service;
struct vchiq_bulk_buffer;

enum {
	VCHIQ_EVENT_MESSAGE,
		// data and size are the message; they are gone when the hook returns
	VCHIQ_EVENT_CLOSED,
		// the firmware closed the service
	VCHIQ_EVENT_BULK_DONE,
		// a bulk transfer is complete: data is the memory of its buffer,
		// size what was transferred
	VCHIQ_EVENT_BULK_ABORTED
		// the firmware gave up a bulk transfer, or closed the service before
		// it was done
};

/*!	Called in the module's receiving thread for each message of a service:
	be short, do not wait for another message, and do not close the service
	in here. Sending and queue_bulk() are fine.
*/
typedef void (*vchiq_service_hook)(void* cookie, uint32 event,
	const void* data, size_t size);


typedef struct bcm2711_vchiq_module_info {
	module_info	info;

	/*!	Starts the channel: gives the firmware our memory and connects.
		Only the first call does the work; open_service() calls it too.
	*/
	status_t	(*start)();

	/*!	Opens the firmware's service \a fourcc in \a version, or any version
		down to \a minVersion. Starts the channel first if needed. Fails
		with B_ENTRY_NOT_FOUND if the firmware has no such service.
	*/
	status_t	(*open_service)(uint32 fourcc, int16 version,
					int16 minVersion, vchiq_service_hook hook, void* cookie,
					struct vchiq_service** _service);

	/*!	Closes the service; its hook is not called any more afterwards. */
	void		(*close_service)(struct vchiq_service* service);

	/*!	The version of the service that the firmware speaks. */
	int16		(*peer_version)(struct vchiq_service* service);

	/*!	Sends one message of at most VCHIQ_MAX_MESSAGE_SIZE bytes. */
	status_t	(*queue_message)(struct vchiq_service* service,
					const void* data, size_t size);

	/*!	Memory for bulk transfers of up to \a size bytes, in which the
		firmware copies from or to our memory itself.
	*/
	status_t	(*create_bulk_buffer)(size_t size,
					struct vchiq_bulk_buffer** _buffer, void** _address);

	/*!	Call it after close_service(). If the firmware never said that it is
		through with the memory, the memory is not freed.
	*/
	void		(*delete_bulk_buffer)(struct vchiq_bulk_buffer* buffer);

	/*!	Lets the firmware write (\a receive) or read the first \a size bytes
		of \a buffer. Returns at once; the hook gets VCHIQ_EVENT_BULK_DONE
		or _ABORTED, and until then the memory is the firmware's. Fails with
		B_WOULD_BLOCK if four transfers in this direction are under way.
	*/
	status_t	(*queue_bulk)(struct vchiq_service* service,
					struct vchiq_bulk_buffer* buffer, size_t size,
					bool receive);
} bcm2711_vchiq_module_info;


#endif	/* _BCM2711_VCHIQ_H */
