/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, Jason K. Firth <jkfirth@gmail.com>
 * RenkuOS Intel SST, intel_sst.cpp
 * Reserve the ACPI resources of the Braswell / Cherry Trail audio DSP
 * and prepare firmware in host memory for a kernel client.
 * Based on Haiku terraSound, TerraSstLpe.cpp (MIT).
 *
 * Even a reset at teardown requires a board driver that can verify the
 * amplifier is off. This module never maps or powers the DSP, changes
 * clocks or publishes an audio device.
 */

#include <ACPI.h>
#include "acpi.h"

#include <new>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "SstDriver.h"


namespace IntelSst {


static const char kDriverName[] = "drivers/audio/hmulti/intel_sst/driver_v1";
static const char kResources[] = "intel_sst/resources";
static device_manager_info* sManager;


struct ResourceScan {
	Resources	resources;
	size_t		ranges;
	size_t		interrupts;
};


struct Device {
	Resources	resources = {};
	int32		removed = 0;
};


static acpi_status
scan_resource(ACPI_RESOURCE* resource, void* context)
{
	ResourceScan* scan = static_cast<ResourceScan*>(context);
	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
		if (scan->ranges == kRangeCount || resource->Length
			< offsetof(ACPI_RESOURCE, Data) + sizeof(resource->Data.FixedMemory32))
			return AE_BAD_DATA;
		Range& range = scan->resources.memory[scan->ranges++];
		range.base = resource->Data.FixedMemory32.Address;
		range.size = resource->Data.FixedMemory32.AddressLength;
	} else if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
		// The sixth interrupt of the 22A8 LPE is the IPC line. There
		// can be several descriptors, each with more than one interrupt.
		const size_t start = offsetof(ACPI_RESOURCE, Data.ExtendedIrq.Interrupts);
		if (resource->Length < start)
			return AE_BAD_DATA;

		size_t count = resource->Data.ExtendedIrq.InterruptCount;
		if (count > 8 - scan->interrupts
			|| count > (resource->Length - start) / sizeof(uint32)) {
			return AE_BAD_DATA;
		}

		// ACPICA declares a one-element tail. Use the descriptor length
		// above and copy from the bytes of the actual allocation.
		const size_t kIpcIndex = 5;
		if (scan->interrupts <= kIpcIndex && scan->interrupts + count > kIpcIndex) {
			size_t offset = start + (kIpcIndex - scan->interrupts) * sizeof(uint32);
			const uint8* bytes = reinterpret_cast<const uint8*>(resource);
			memcpy(&scan->resources.interrupt, bytes + offset, sizeof(uint32));
		}
		scan->interrupts += count;
	}
	return AE_OK;
}


static float
supports_device(device_node* parent)
{
	const char* bus;
	const char* hid;
	uint32 type;
	if (sManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false) != B_OK
		|| strcmp(bus, "acpi") != 0
		|| sManager->get_attr_uint32(parent, ACPI_DEVICE_TYPE_ITEM, &type,
			false) != B_OK || type != ACPI_TYPE_DEVICE
		|| sManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
			false) != B_OK || strcmp(hid, "808622A8") != 0) {
		return 0.0f;
	}
	return 0.8f;
}


static status_t
register_device(device_node* parent)
{
	driver_module_info* driver;
	void* cookie;
	status_t status = sManager->get_driver(parent, &driver, &cookie);
	if (status != B_OK)
		return status;
	if (driver == NULL || cookie == NULL)
		return B_BAD_DATA;

	acpi_device_module_info* acpi = reinterpret_cast<acpi_device_module_info*>(driver);
	acpi_device device = static_cast<acpi_device>(cookie);

	ResourceScan scan = {};
	status = acpi->walk_resources(device, (ACPI_STRING)"_CRS", scan_resource,
		&scan);
	if (status != B_OK || scan.ranges != kRangeCount || !ValidResources(scan.resources)) {
		dprintf("intel_sst: refusing invalid 808622A8 resources\n");
		return status != B_OK ? status : B_BAD_DATA;
	}

	// register_node copies attributes and reserves all three ranges as a
	// unit. These reservations exclude competing device-manager claims.
	// They do not establish that DDR is isolated from the VM page allocator.
	io_resource ranges[kRangeCount + 1] = {};
	for (int i = 0; i < kRangeCount; i++) {
		ranges[i].type = B_IO_MEMORY;
		ranges[i].base = scan.resources.memory[i].base;
		ranges[i].length = scan.resources.memory[i].size;
	}
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Intel SST low power audio engine" }},
		{ kResources, B_RAW_TYPE, { .raw = { &scan.resources, sizeof(Resources) }}},
		{}
	};
	status = sManager->register_node(parent, kDriverName, attrs, ranges, NULL);
	if (status == B_OK)
		dprintf("intel_sst: reserved 808622A8 resources, DSP left idle\n");
	else
		dprintf("intel_sst: cannot reserve 808622A8 resources: %s\n", strerror(status));
	return status;
}


static status_t
init_driver(device_node* node, void** cookie)
{
	const void* data;
	size_t length;
	status_t status = sManager->get_attr_raw(node, kResources, &data, &length,
		false);
	if (status != B_OK)
		return status;
	if (length != sizeof(Resources) || data == NULL)
		return B_BAD_DATA;

	Device* device = new(std::nothrow) Device;
	if (device == NULL)
		return B_NO_MEMORY;
	memcpy(&device->resources, data, length);
	*cookie = device;
	return B_OK;
}


static void
device_removed(void* cookie)
{
	atomic_set(&static_cast<Device*>(cookie)->removed, 1);
}


static void
uninit_driver(void* cookie)
{
	delete static_cast<Device*>(cookie);
}


static status_t
prepare_image(void* cookie, Image** result)
{
	if (result == NULL)
		return B_BAD_VALUE;
	*result = NULL;
	Device* device = static_cast<Device*>(cookie);
	if (device == NULL || atomic_get(&device->removed) != 0)
		return B_DEV_NOT_READY;

	// Read on demand after the boot volume is available. The caller holds
	// a driver reference, and each request has its own plan and bytes.
	Image* image = new(std::nothrow) Image;
	if (image == NULL)
		return B_NO_MEMORY;
	status_t status = ReadImage(*image);
	if (status == B_OK && !ParseImage(image->bytes, sizeof(image->bytes),
			device->resources.memory[kFirmwareMemory].size, image->blocks)) {
		status = B_BAD_DATA;
	}
	if (atomic_get(&device->removed) != 0)
		status = B_DEV_NOT_READY;
	if (status != B_OK) {
		delete image;
		return status;
	}
	*result = image;
	return B_OK;
}


static void
release_image(Image* image)
{
	delete image;
}


static Driver sDriver = {
	{
		{ kDriverName, 0, NULL },
		supports_device,
		register_device,
		init_driver,
		uninit_driver,
		NULL,
		NULL,
		device_removed,
		NULL,
		NULL
	},
	prepare_image,
	release_image
};


} // namespace IntelSst


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&IntelSst::sManager },
	{}
};


module_info* modules[] = {
	&IntelSst::sDriver.info.info,
	NULL
};
