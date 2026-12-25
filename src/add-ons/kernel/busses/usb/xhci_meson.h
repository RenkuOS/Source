/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef XHCI_MESON_H
#define XHCI_MESON_H


#include <device_manager.h>


/*!	Whether \a node, a "snps,dwc3" device tree node, is the USB host of the
	Amlogic S905X: the child of a "amlogic,meson-gxl-usb-ctrl" node.
*/
bool meson_usb_supported(device_node* node);

/*!	Checks that the firmware left the USB host \a node running and returns
	where its xHCI registers are and its interrupt.
*/
status_t meson_usb_init(device_node* node, phys_addr_t* _address,
	uint64* _length, uint32* _irq);


#endif	// XHCI_MESON_H
