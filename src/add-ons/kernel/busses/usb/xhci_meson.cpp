/*
 * Copyright 2026 Akakor
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ported-from: air/OS (github.com/airos-works/haiku), commit 86ea67bbfc37,
 *	src/add-ons/kernel/busses/usb/xhci_fdt.cpp, the DWC3 register names and
 *	the host mode check
 * Ported-from-license: MIT
 *
 * Amlogic S905X ("amlogic,meson-gxl-usb-ctrl"): the USB host is a DesignWare
 * USB3 core (DWC3), an xHCI controller with its own global registers behind
 * the xHCI ones. The driver attaches to the core, the "snps,dwc3" child node:
 * the glue node is probed before its children exist.
 *
 * shortcut: the USB 2.0 PHYs, the clocks and the port power are used as the
 * firmware leaves them (U-Boot after "usb start"), add their setup here when
 * the system has to start without that.
 */


#include "xhci_meson.h"

#include <string.h>

#include <KernelExport.h>
#include <bus/FDT.h>
#include <kernel.h>


#define TRACE_MESON(x...)	dprintf("xhci meson: " x)

// Clock gates, S905X datasheet 0.2, 21.3 "Clock Gating": a set bit enables the
// clock. HHI_GCLK_MPEG1 is at 0xc883c144, HHI_GCLK_MPEG2 at 0xc883c148.
#define HIU_BASE					0xc883c000
#define HHI_GCLK_MPEG1				0x144
#define HHI_GCLK_MPEG2				0x148
#define GCLK_MPEG1_USB_GENERAL		(1u << 26)
#define GCLK_MPEG2_USB1_TO_DDR		(1u << 8)

// DWC3 global registers, relative to the xHCI registers
#define DWC3_GCTL					0xc110
#define DWC3_GCTL_PRTCAPDIR_MASK	(3u << 12)
#define DWC3_GCTL_PRTCAPDIR_HOST	(1u << 12)
#define DWC3_GSNPSID				0xc120
#define DWC3_GLOBALS_END			0xc200


extern device_manager_info* gDeviceManager;


/*!	Checks that the controller has its clock, and turns on the one of its path
	to memory. Reading registers of a block without clock can hang the bus, so
	this comes before any access to the controller.
*/
static status_t
prepare_clocks()
{
	void* address;
	area_id area = map_physical_memory("meson hiu", HIU_BASE, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&address);
	if (area < 0)
		return area;

	vuint32* gate1 = (vuint32*)((addr_t)address + HHI_GCLK_MPEG1);
	vuint32* gate2 = (vuint32*)((addr_t)address + HHI_GCLK_MPEG2);
	bool running = (*gate1 & GCLK_MPEG1_USB_GENERAL) != 0;
	TRACE_MESON("clock gates %#" B_PRIx32 ", %#" B_PRIx32 "\n", *gate1,
		*gate2);
	if (running) {
		// The controller's path to memory. U-Boot does not set this gate itself.
		// It was already on at every start on the Beelink; set it to be safe.
		*gate2 |= GCLK_MPEG2_USB1_TO_DDR;
	}

	delete_area(area);
	return running ? B_OK : B_NO_INIT;
}


static status_t
check_host_mode(phys_addr_t base)
{
	void* address;
	area_id area = map_physical_memory("meson dwc3", base,
		ROUNDUP(DWC3_GLOBALS_END, B_PAGE_SIZE), B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA, &address);
	if (area < 0)
		return area;

	uint32 id = *(vuint32*)((addr_t)address + DWC3_GSNPSID);
	uint32 control = *(vuint32*)((addr_t)address + DWC3_GCTL);
	delete_area(area);

	TRACE_MESON("DWC3 id %#" B_PRIx32 ", control %#" B_PRIx32 "\n", id,
		control);
	return (control & DWC3_GCTL_PRTCAPDIR_MASK) == DWC3_GCTL_PRTCAPDIR_HOST
		? B_OK : B_NO_INIT;
}


bool
meson_usb_supported(device_node* node)
{
	device_node* glue = gDeviceManager->get_parent_node(node);
	const char* compatible;
	bool supported = gDeviceManager->get_attr_string(glue, "fdt/compatible",
			&compatible, false) == B_OK
		&& strcmp(compatible, "amlogic,meson-gxl-usb-ctrl") == 0;
	gDeviceManager->put_node(glue);
	return supported;
}


status_t
meson_usb_init(device_node* node, phys_addr_t* _address, uint64* _length,
	uint32* _irq)
{
	fdt_device_module_info* fdt;
	fdt_device* device;
	uint64 address, length, irq;
	bool found = gDeviceManager->get_driver(node, (driver_module_info**)&fdt,
			(void**)&device) == B_OK
		&& fdt->get_reg(device, 0, &address, &length)
		&& fdt->get_interrupt(device, 0, NULL, &irq);
	if (!found || length < DWC3_GLOBALS_END) {
		TRACE_MESON("controller registers or interrupt missing\n");
		return B_BAD_VALUE;
	}

	status_t status = prepare_clocks();
	if (status == B_OK)
		status = check_host_mode(address);
	if (status != B_OK) {
		TRACE_MESON("USB is not started by the firmware, run \"usb start\" in "
			"U-Boot\n");
		return status;
	}

	TRACE_MESON("xHCI at %#" B_PRIx64 ", irq %" B_PRIu64 "\n", address, irq);
	*_address = address;
	*_length = length;
	*_irq = irq;
	return B_OK;
}
