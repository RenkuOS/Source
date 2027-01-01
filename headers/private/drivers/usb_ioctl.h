/*
 * Copyright 2026 David Beckman. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _USB_IOCTL_H
#define _USB_IOCTL_H


#include <USB3.h>


/*!	usb_module_info::usb_ioctl() opcode: the speed a device is actually
	CONNECTED at, which the USB driver API otherwise has no way to ask.

	In:  the buffer holds the device's usb_id (a usb_device), as for 'DNAM'.
	Out: the same uint32 is overwritten with the bus manager's usb_speed:
	     0 low, 1 full, 2 high, 3 SuperSpeed, 4 SuperSpeed+.
	bufferSize must be at least sizeof(uint32).

	A bus manager that predates it answers B_DEV_INVALID_IOCTL; callers must
	keep a fallback. Why it is needed: descriptors only say what a device is
	CAPABLE of, so a high-speed device connected at full speed (behind a USB
	1.1 hub, or on a port whose companion controller took it) looks high
	speed; and the descriptor-based check sends GET_DESCRIPTOR(
	DEVICE_QUALIFIER), which a full-speed-only device must STALL.

	The value is the one Media-OS uses for the same query, so drivers built
	against either bus manager understand each other.
*/
#define USB_IOCTL_GET_DEVICE_SPEED	'MSPD'


/*!	usb_module_info::usb_ioctl() opcode: the physical memory the controller a
	device is attached to can reach, for drivers that hand it physical
	vectors (queue_bulk_v_physical()).

	In:  device, the device's usb_device.
	Out: high_address, the exclusive physical address limit, or 0 if the
	     controller is not restricted beyond what the USB stack always
	     required (32-bit addresses).
	bufferSize must be sizeof(usb_dma_high_address).

	A bus manager that predates it answers B_DEV_INVALID_IOCTL; callers then
	keep the 32-bit limit. Why it is needed: some platforms declare a smaller
	DMA window for their controller (on the Raspberry Pi 4 the xHCI reaches
	only the first 3 GiB, ACPI _DMA), and physical vectors outside it must be
	bounced by the caller; the host controller driver rejects them.
*/
#define USB_IOCTL_GET_DMA_HIGH_ADDRESS	'UDMA'

typedef struct usb_dma_high_address {
	usb_device	device;
	uint64		high_address;
} usb_dma_high_address;


#endif	/* _USB_IOCTL_H */
