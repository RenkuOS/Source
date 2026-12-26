/*
 * Copyright 2018-2024 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		B Krishnan Iyer, krishnaniyer97@gmail.com
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 *		Ron Ben Aroya, sed4906birdie@gmail.com
 */
#include <algorithm>
#include <new>
#include <stdio.h>
#include <string.h>

#include <bus/PCI.h>
#include <ACPI.h>
#include "acpi.h"

#include <KernelExport.h>

#include "IOSchedulerSimple.h"
#include "mmc.h"
#include "sdhci.h"


//#define TRACE_SDHCI
#ifdef TRACE_SDHCI
#	define TRACE(x...) dprintf("\33[33msdhci_pci:\33[0m " x)
#else
#	define TRACE(x...) ;
#endif
#define TRACE_ALWAYS(x...)	dprintf("\33[33msdhci_pci:\33[0m " x)
#define ERROR(x...)			dprintf("\33[33msdhci_pci:\33[0m " x)
#define CALLED(x...)		TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


#define SDHCI_DEVICE_MODULE_NAME "busses/mmc/sdhci/driver_v1"
#define SDHCI_PCI_MMC_BUS_MODULE_NAME "busses/mmc/sdhci/pci/device/v1"

#define SLOT_NUMBER				"device/slot"
#define BAR_INDEX				"device/bar"

#define SDHCI_PCI_SLOT_INFO 							0x40
#define SDHCI_PCI_SLOTS(x) 								((((x) >> 4) & 0x7) + 1)
#define SDHCI_PCI_SLOT_INFO_FIRST_BASE_INDEX(x)			((x) & 0x7)

// Ricoh specific PCI registers
// Ricoh devices start in a vendor-specific mode but can be switched
// to standard sdhci using these PCI registers
#define SDHCI_PCI_RICOH_MODE_KEY						0xf9
#define SDHCI_PCI_RICOH_MODE							0x150
#define SDHCI_PCI_RICOH_MODE_SD20						0x10


// PCI modules embed driver_module_info as their first member. Keep the
// generic output slots separate so get_driver never writes through a
// pointer to a different pointer type.
static status_t
get_pci_driver(device_node* parent, pci_device_module_info*& pci,
	pci_device*& device)
{
	driver_module_info* driver;
	void* cookie;
	status_t status = gDeviceManager->get_driver(parent, &driver, &cookie);
	if (status != B_OK)
		return status;
	if (driver == NULL || cookie == NULL)
		return B_BAD_DATA;

	pci = reinterpret_cast<pci_device_module_info*>(driver);
	device = static_cast<pci_device*>(cookie);
	return B_OK;
}


static sdhci_controller
sdhci_pci_controller(uint16 vendor, uint16 device)
{
	// The separate Braswell SD slot (2296) uses normal card detection
	// and must never receive an eMMC reset pulse.
	if (vendor == 0x8086 && device == 0x2294)
		return kBraswellEMMC;
	return kStandardSDHCI;
}


// The SDHCI slot number counts register sets, not individual PCI BARs.
// Check the skipped sets as well, since each may consume two entries.
static status_t
sdhci_pci_register_range(const pci_info& info, uint8 bar, uint8 slot,
	phys_addr_t& physicalAddress, size_t& registerSize)
{
	if ((info.header_type & PCI_header_type_mask) != PCI_header_type_generic)
		return B_BAD_TYPE;

	const size_t count = sizeof(info.u.h0.base_registers) / sizeof(uint32);
	while (bar < count) {
		uint8 flags = info.u.h0.base_register_flags[bar];
		uint8 type = flags & PCI_address_type;
		if ((flags & PCI_address_space) != 0 || type == PCI_address_type)
			return B_BAD_TYPE;

		uint64 address = info.u.h0.base_registers[bar];
		uint64 size = info.u.h0.base_register_sizes[bar];
		if (type == PCI_address_type_64) {
			if (++bar >= count)
				return B_BAD_VALUE;
			address |= (uint64)info.u.h0.base_registers[bar] << 32;
			size |= (uint64)info.u.h0.base_register_sizes[bar] << 32;
		}
		if (slot == 0) {
			const uint64 maximum = ~(phys_addr_t)0;
			if (address == 0 || (address & 3) != 0 || size < sizeof(registers)
				|| address > maximum || size - 1 > maximum - address) {
				return B_BAD_DATA;
			}
			// Only map the standard registers, even for a large aperture.
			physicalAddress = (phys_addr_t)address;
			registerSize = sizeof(registers);
			return B_OK;
		}
		slot--;
		bar++;
	}
	return B_BAD_VALUE;
}


status_t
init_bus_pci(device_node* node, void** bus_cookie)
{
	CALLED();

	// Get the PCI driver and device
	pci_device_module_info* pci;
	pci_device* device;

	device_node* parent = gDeviceManager->get_parent_node(node);
	if (parent == NULL)
		return B_NO_INIT;
	device_node* pciParent = gDeviceManager->get_parent_node(parent);
	gDeviceManager->put_node(parent);
	if (pciParent == NULL)
		return B_NO_INIT;
	status_t status = get_pci_driver(pciParent, pci, device);
	gDeviceManager->put_node(pciParent);
	if (status != B_OK)
		return status;

	uint8_t bar, slot;
	if (gDeviceManager->get_attr_uint8(node, SLOT_NUMBER, &slot, false) < B_OK
		|| gDeviceManager->get_attr_uint8(node, BAR_INDEX, &bar, false) < B_OK)
		return B_BAD_TYPE;

	pci_info pciInfo;
	pci->get_pci_info(device, &pciInfo);
	phys_addr_t physicalAddress;
	size_t barSize;
	status = sdhci_pci_register_range(pciInfo, bar, slot, physicalAddress,
		barSize);
	if (status != B_OK)
		return status;

	void* mapped;
	area_id regsArea = map_physical_memory("sdhc_regs_map",
		physicalAddress, barSize, B_ANY_KERNEL_BLOCK_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &mapped);
	if (regsArea < B_OK) {
		ERROR("Could not map registers\n");
		return regsArea;
	}

	// Enable memory decoding and bus mastering only after mapping the slot.
	uint16 pcicmd = pci->read_pci_config(device, PCI_command, 2);
	pcicmd &= ~(PCI_command_int_disable | PCI_command_io);
	pcicmd |= PCI_command_master | PCI_command_memory;
	pci->write_pci_config(device, PCI_command, 2, pcicmd);

	// Slots share the interrupt. Each handler checks its own status.
	registers* regs = static_cast<registers*>(mapped);
	uint8_t irq = pciInfo.u.h0.interrupt_line;
	TRACE("irq interrupt line: %d\n", irq);

	SdhciBus* bus = new(std::nothrow) SdhciBus(regs, irq, false,
		sdhci_pci_controller(pciInfo.vendor_id, pciInfo.device_id));

	status = B_NO_MEMORY;
	if (bus != NULL)
		status = bus->InitCheck();

	if (status != B_OK) {
		if (bus != NULL)
			delete bus;
		else
			delete_area(regsArea);
		return status;
	}

	// Store the created object as a cookie, allowing users of the bus to
	// locate it.
	*bus_cookie = bus;

	return status;
}

status_t
register_child_devices_pci(void* cookie)
{
	CALLED();
	SdhciDevice* context = (SdhciDevice*)cookie;
	device_node* parent = gDeviceManager->get_parent_node(context->fNode);
	pci_device_module_info* pci;
	pci_device* device;

	if (parent == NULL)
		return B_NO_INIT;
	status_t status = get_pci_driver(parent, pci, device);
	gDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;
	uint8 slotsInfo = pci->read_pci_config(device, SDHCI_PCI_SLOT_INFO, 1);
	uint8 bar = SDHCI_PCI_SLOT_INFO_FIRST_BASE_INDEX(slotsInfo);
	uint8 slotsCount = SDHCI_PCI_SLOTS(slotsInfo);

	TRACE("register_child_devices: %u, %u\n", bar, slotsCount);

	char prettyName[25];

	if (bar >= 6 || slotsCount > 6 - bar) {
		ERROR("Invalid slots count: %d or BAR count: %d \n", slotsCount, bar);
		return B_BAD_VALUE;
	}

	for (uint8_t slot = 0; slot < slotsCount; slot++) {
		sprintf(prettyName, "SDHC bus %" B_PRIu8, slot);
		device_attr attrs[] = {
			// properties of this controller for mmc bus manager
			{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = prettyName } },
			{ B_DEVICE_FIXED_CHILD, B_STRING_TYPE,
				{.string = MMC_BUS_MODULE_NAME} },
			{ B_DEVICE_BUS, B_STRING_TYPE, {.string = "mmc"} },

			// DMA properties
			// The high alignment is to force access only to complete sectors
			// These constraints could be removed by using ADMA which allows
			// use of the full 64bit address space and can do scatter-gather.
			{ B_DMA_ALIGNMENT, B_UINT32_TYPE, { .ui32 = 511 }},
			{ B_DMA_HIGH_ADDRESS, B_UINT64_TYPE, { .ui64 = 0x100000000LL }},
			{ B_DMA_BOUNDARY, B_UINT32_TYPE, { .ui32 = (1 << 19) - 1 }},
			{ B_DMA_MAX_SEGMENT_COUNT, B_UINT32_TYPE, { .ui32 = 1 }},
			{ B_DMA_MAX_SEGMENT_BLOCKS, B_UINT32_TYPE, { .ui32 = (1 << 10) - 1 }},

			// private data to identify device
			{ SLOT_NUMBER, B_UINT8_TYPE, { .ui8 = slot} },
			{ BAR_INDEX, B_UINT8_TYPE, { .ui8 = bar} },
			{ NULL }
		};
		status = gDeviceManager->register_node(context->fNode,
			SDHCI_PCI_MMC_BUS_MODULE_NAME, attrs, NULL, NULL);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}

status_t
init_device_pci(device_node* node, SdhciDevice* context)
{
	// Get the PCI driver and device
	pci_device_module_info* pci;
	pci_device* device;
	uint16 vendorId, deviceId;

	device_node* pciParent = gDeviceManager->get_parent_node(context->fNode);
	if (pciParent == NULL)
		return B_NO_INIT;
	status_t status = get_pci_driver(pciParent, pci, device);
	gDeviceManager->put_node(pciParent);
	if (status != B_OK)
		return status;

	if (gDeviceManager->get_attr_uint16(node, B_DEVICE_VENDOR_ID,
			&vendorId, true) != B_OK
		|| gDeviceManager->get_attr_uint16(node, B_DEVICE_ID, &deviceId,
			true) != B_OK) {
		return B_BAD_VALUE;
	}

	if (vendorId == 0x1180 && deviceId == 0xe823) {
		// Switch the device to SD2.0 mode
		// This should change its device id to 0xe822 if succesful.
		// The device then remains in SD2.0 mode even after reboot.
		pci->write_pci_config(device, SDHCI_PCI_RICOH_MODE_KEY, 1, 0xfc);
		context->fRestoreRicohMode = true;
		context->fRicohOriginalMode = pci->read_pci_config(device,
			SDHCI_PCI_RICOH_MODE, 1);
		pci->write_pci_config(device, SDHCI_PCI_RICOH_MODE, 1,
			SDHCI_PCI_RICOH_MODE_SD20);
		pci->write_pci_config(device, SDHCI_PCI_RICOH_MODE_KEY, 1, 0);

		deviceId = pci->read_pci_config(device, 2, 2);
		TRACE("Device ID after Ricoh quirk: %x\n", deviceId);
	}

	return B_OK;
}

void
uninit_device_pci(SdhciDevice* context, device_node* pciParent)
{
	// Get the PCI driver and device
	pci_device_module_info* pci;
	pci_device* device;
	if (get_pci_driver(pciParent, pci, device) != B_OK)
		return;

	// The mode switch may have changed the device ID. Use the saved state.
	pci->write_pci_config(device, SDHCI_PCI_RICOH_MODE_KEY, 1, 0xfc);
	pci->write_pci_config(device, SDHCI_PCI_RICOH_MODE, 1,
		context->fRicohOriginalMode);
	pci->write_pci_config(device, SDHCI_PCI_RICOH_MODE_KEY, 1, 0);
}


float
supports_device_pci(device_node* parent)
{
	uint16 type, subType;
	uint16 vendorId, deviceId;

	if (gDeviceManager->get_attr_uint16(parent, B_DEVICE_VENDOR_ID, &vendorId,
			false) != B_OK
		|| gDeviceManager->get_attr_uint16(parent, B_DEVICE_ID, &deviceId,
			false) != B_OK) {
		TRACE("No vendor or device id attribute\n");
		return 0.0f;
	}

	TRACE("supports_device(vid:%04x pid:%04x)\n", vendorId, deviceId);

	if (gDeviceManager->get_attr_uint16(parent, B_DEVICE_SUB_TYPE, &subType,
			false) < B_OK
		|| gDeviceManager->get_attr_uint16(parent, B_DEVICE_TYPE, &type,
			false) < B_OK) {
		TRACE("Could not find type/subtype attributes\n");
		return -1;
	}

	if (type == PCI_base_peripheral) {
		if (subType != PCI_sd_host) {
			// Also accept some compliant devices that do not advertise
			// themselves as such.
			if (vendorId != 0x1180
				|| (deviceId != 0xe823 && deviceId != 0xe822)) {
				TRACE("Not the right subclass, and not a Ricoh device\n");
				return 0.0f;
			}
		}

		TRACE("SDHCI Device found! Subtype: 0x%04x, type: 0x%04x\n",
			subType, type);

		return 0.8f;
	}

	return 0.0f;
}

// Device node registered for each SD slot. It implements the MMC operations so
// the bus manager can use it to communicate with SD cards.
mmc_bus_interface gSDHCIPCIDeviceModule = {
	.info = {
		.info = {
			.name = SDHCI_PCI_MMC_BUS_MODULE_NAME,
		},

		.init_driver = init_bus_pci,
		.uninit_driver = uninit_bus,
		.device_removed = bus_removed,
	},

	.set_clock = set_clock,
	.execute_command = execute_command,
	.do_io = do_io,
	.set_scan_semaphore = set_scan_semaphore,
	.set_bus_width = set_bus_width,
	.terminate_bus = terminate_bus,
	.set_card_type = set_card_type,
	.read_data = read_data,
	.set_timing = set_timing,
	.transfer_io = transfer_io,
	.set_card_interrupt = set_card_interrupt,
};
