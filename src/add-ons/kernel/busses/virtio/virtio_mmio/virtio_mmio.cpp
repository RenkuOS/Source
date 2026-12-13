/*
 * Copyright 2013, 2018, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <new>
#include <stdio.h>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <device_manager.h>

#include <drivers/ACPI.h>
#include <drivers/bus/FDT.h>

#include <cpu.h>
#include <kernel.h>
#include <AutoDeleterDrivers.h>
#include <AutoDeleterOS.h>

#include <acpi.h>

#include <virtio.h>
#include <virtio_defs.h>


//#define TRACE_VIRTIO
#ifdef TRACE_VIRTIO
#	define TRACE(x...) dprintf("\33[33mvirtio_mmio:\33[0m " x)
#else
#	define TRACE(x...) ;
#endif
#define TRACE_ALWAYS(x...)	dprintf("\33[33mvirtio_mmio:\33[0m " x)
#define ERROR(x...)			dprintf("\33[33mvirtio_mmio:\33[0m " x)
#define CALLED()			TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


#define VIRTIO_MMIO_DEVICE_MODULE_NAME "busses/virtio/virtio_mmio/driver_v1"
#define VIRTIO_MMIO_SIM_MODULE_NAME "busses/virtio/virtio_mmio/device/v1"

#define VIRTIO_MMIO_VRING_ALIGN	4096


device_manager_info* gDeviceManager;
virtio_for_controller_interface* gVirtio;


typedef struct {
	virtio_sim sim;
	device_node* node;
	area_id regsArea;
	volatile VirtioRegs* regs;
	int32 irq;
	bool modern;
} virtio_mmio_sim_info;


struct virtio_memory_range {
	uint64 base;
	uint64 length;
};


static acpi_status
virtio_crs_find_address(acpi_resource *res, void *context)
{
	virtio_memory_range &range = *((virtio_memory_range *)context);

	if (res->type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
		range.base = res->data.fixed_memory32.address;
		range.length = res->data.fixed_memory32.address_length;
	}

	return B_OK;
}


static acpi_status
virtio_crs_find_interrupt(acpi_resource *res, void *context)
{
	uint64 &interrupt = *((uint64 *)context);

	if (res->type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ)
		interrupt = res->data.extended_irq.interrupts[0];

	return B_OK;
}


/*!	Reads the register base, length and interrupt of a virtio-mmio device
	from its parent FDT or ACPI device node.
*/
static status_t
virtio_mmio_get_resources(device_node* parent, uint64& regs, uint64& regsLen,
	uint64& interrupt)
{
	const char* bus;
	status_t status = gDeviceManager->get_attr_string(parent, B_DEVICE_BUS,
		&bus, false);
	if (status < B_OK)
		return status;

	if (strcmp(bus, "fdt") == 0) {
		fdt_device_module_info* parentModule;
		fdt_device* parentDev;
		if (gDeviceManager->get_driver(parent,
				(driver_module_info**)&parentModule, (void**)&parentDev) != B_OK) {
			ERROR("can't get parent node driver\n");
			return B_ERROR;
		}

		if (!parentModule->get_reg(parentDev, 0, &regs, &regsLen)) {
			ERROR("no regs\n");
			return B_ERROR;
		}

		device_node* interruptController;
		if (!parentModule->get_interrupt(parentDev, 0, &interruptController,
				&interrupt)) {
			ERROR("no interrupts\n");
			return B_ERROR;
		}

		return B_OK;
	}

	if (strcmp(bus, "acpi") == 0) {
		acpi_device_module_info* parentModule;
		acpi_device parentDev;
		if (gDeviceManager->get_driver(parent,
				(driver_module_info**)&parentModule, (void**)&parentDev) != B_OK) {
			ERROR("can't get parent node driver\n");
			return B_ERROR;
		}

		virtio_memory_range range = { 0, 0 };
		parentModule->walk_resources(parentDev, (char*)"_CRS",
			virtio_crs_find_address, &range);
		regs = range.base;
		regsLen = range.length;

		interrupt = 0;
		parentModule->walk_resources(parentDev, (char*)"_CRS",
			virtio_crs_find_interrupt, &interrupt);

		if (regs == 0 || regsLen == 0) {
			ERROR("no memory resource\n");
			return B_ERROR;
		}
		if (interrupt == 0) {
			ERROR("no interrupt resource\n");
			return B_ERROR;
		}

		return B_OK;
	}

	return B_ERROR;
}


//	#pragma mark - virtio_sim_interface


static int32
virtio_mmio_interrupt(void* data)
{
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)data;

	uint32 status = bus->regs->interruptStatus;
	if (status == 0)
		return B_UNHANDLED_INTERRUPT;

	bus->regs->interruptAck = status;

	if ((status & kVirtioIntQueue) != 0)
		gVirtio->queue_interrupt_handler(bus->sim, INT16_MAX);

	if ((status & kVirtioIntConfig) != 0)
		gVirtio->config_interrupt_handler(bus->sim);

	return B_HANDLED_INTERRUPT;
}


static void
set_sim(void* cookie, virtio_sim sim)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;
	bus->sim = sim;
}


static status_t
read_host_features(void* cookie, uint64* features)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	if (bus->modern) {
		bus->regs->deviceFeaturesSel = 0;
		*features = bus->regs->deviceFeatures;
		bus->regs->deviceFeaturesSel = 1;
		*features |= ((uint64)bus->regs->deviceFeatures << 32);
		TRACE("read_host_features() %#" B_PRIx64 "\n", *features);
	} else {
		*features = bus->regs->deviceFeatures;
	}
	return B_OK;
}


static status_t
write_guest_features(void* cookie, uint64 features)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	if (bus->modern) {
		bus->regs->driverFeaturesSel = 0;
		bus->regs->driverFeatures = (uint32)features;
		bus->regs->driverFeaturesSel = 1;
		bus->regs->driverFeatures = (uint32)(features >> 32);
	} else {
		bus->regs->driverFeatures = (uint32)features;
	}
	return B_OK;
}


static uint8
get_status(void* cookie)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;
	return bus->regs->status;
}


static void
set_status(void* cookie, uint8 status)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	if (status == 0) {
		bus->regs->status = 0;
		while (bus->regs->status != 0)
			cpu_pause();
	} else {
		bus->regs->status = status | bus->regs->status;
	}
}


static status_t
read_device_config(void* cookie, uint8 offset, void* buffer,
	size_t bufferSize)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	vuint8* src = &bus->regs->config[offset];
	uint8* dst = (uint8*)buffer;
	while (bufferSize > 0) {
		uint8 size = 4;
		if (bufferSize == 1) {
			size = 1;
			*dst = *src;
		} else if (bufferSize <= 3) {
			size = 2;
			*(uint16*)dst = *(vuint16*)src;
		} else
			*(uint32*)dst = *(vuint32*)src;

		dst += size;
		bufferSize -= size;
		src += size;
	}

	return B_OK;
}


static status_t
write_device_config(void* cookie, uint8 offset, const void* buffer,
	size_t bufferSize)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	const uint8* src = (const uint8*)buffer;
	vuint8* dst = &bus->regs->config[offset];
	while (bufferSize > 0) {
		uint8 size = 4;
		if (bufferSize == 1) {
			size = 1;
			*dst = *src;
		} else if (bufferSize <= 3) {
			size = 2;
			*(vuint16*)dst = *(uint16*)src;
		} else
			*(vuint32*)dst = *(uint32*)src;

		dst += size;
		bufferSize -= size;
		src += size;
	}

	return B_OK;
}


static uint16
get_queue_ring_size(void* cookie, uint16 queue)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	bus->regs->queueSel = queue;
	return bus->regs->queueNumMax;
}


static status_t
setup_queue(void* cookie, uint16 queue, uint16 ringSize, phys_addr_t phy,
	phys_addr_t phyAvail, phys_addr_t phyUsed)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	bus->regs->queueSel = queue;
	uint32 queueNumMax = bus->regs->queueNumMax;
	if (queueNumMax == 0) {
		ERROR("setup_queue() queue %u does not exist\n", queue);
		return B_BAD_VALUE;
	}
	if (ringSize == 0 || (ringSize & (ringSize - 1)) != 0
			|| ringSize > queueNumMax) {
		ERROR("setup_queue() invalid ring size %u for queue %u (maximum %u)\n",
			ringSize, queue, (uint32)queueNumMax);
		return B_BAD_VALUE;
	}

	if (bus->modern) {
		bus->regs->queueNum = ringSize;
		bus->regs->queueDescLow = (uint32)phy;
		bus->regs->queueDescHi = (uint32)(phy >> 32);
		bus->regs->queueAvailLow = (uint32)phyAvail;
		bus->regs->queueAvailHi = (uint32)(phyAvail >> 32);
		bus->regs->queueUsedLow = (uint32)phyUsed;
		bus->regs->queueUsedHi = (uint32)(phyUsed >> 32);
		bus->regs->queueReady = 1;
	} else {
		// The legacy transport uses a single contiguous ring layout. The
		// bus manager lays the rings out with VIRTIO_MMIO_VRING_ALIGN,
		// matching the alignment programmed here.
		bus->regs->queueNum = ringSize;
		bus->regs->queueAlign = VIRTIO_MMIO_VRING_ALIGN;
		bus->regs->queuePfn = (uint32)(phy / VIRTIO_MMIO_VRING_ALIGN);
	}

	return B_OK;
}


static status_t
setup_interrupt(void* cookie, uint16 queueCount)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	status_t status = install_io_interrupt_handler(bus->irq,
		virtio_mmio_interrupt, bus, 0);
	if (status != B_OK) {
		ERROR("can't install interrupt handler\n");
		return status;
	}

	TRACE("setup_interrupt() installed interrupt handler on irq %" B_PRId32
		"\n", bus->irq);
	return B_OK;
}


static status_t
free_interrupt(void* cookie)
{
	CALLED();
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	remove_io_interrupt_handler(bus->irq, virtio_mmio_interrupt, bus);
	return B_OK;
}


static void
notify_queue(void* cookie, uint16 queue)
{
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)cookie;

	memory_write_barrier();
	bus->regs->queueNotify = queue;
}


//	#pragma mark - driver module


static status_t
init_bus(device_node* node, void** bus_cookie)
{
	CALLED();

	device_node* parent = gDeviceManager->get_parent_node(node);
	device_node* busParent = gDeviceManager->get_parent_node(parent);
	gDeviceManager->put_node(parent);

	uint64 regs = 0;
	uint64 regsLen = 0;
	uint64 interrupt = 0;
	status_t status = virtio_mmio_get_resources(busParent, regs, regsLen,
		interrupt);
	gDeviceManager->put_node(busParent);
	if (status != B_OK)
		return status;

	if (regsLen < sizeof(VirtioRegs) - sizeof(((VirtioRegs*)NULL)->config)) {
		ERROR("register range too small: %#" B_PRIx64 "\n", regsLen);
		return B_ERROR;
	}

	virtio_mmio_sim_info* bus = new(std::nothrow) virtio_mmio_sim_info;
	if (bus == NULL)
		return B_NO_MEMORY;
	memset(bus, 0, sizeof(virtio_mmio_sim_info));

	ObjectDeleter<virtio_mmio_sim_info> busDeleter(bus);

	bus->node = node;
	bus->irq = (int32)interrupt;
	AreaDeleter regsArea(map_physical_memory("Virtio MMIO", regs, regsLen,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)&bus->regs));
	if (!regsArea.IsSet()) {
		ERROR("can't map registers\n");
		return regsArea.Get();
	}
	bus->regsArea = regsArea.Get();

	if (bus->regs->signature != kVirtioSignature) {
		ERROR("bad signature: %#08" B_PRIx32 ", should be %#08" B_PRIx32 "\n",
			bus->regs->signature, (uint32)kVirtioSignature);
		return B_ERROR;
	}

	if (bus->regs->version == 2) {
		bus->modern = true;
	} else if (bus->regs->version == 1) {
		bus->modern = false;
	} else {
		ERROR("unsupported virtio mmio version %" B_PRIu32 "\n",
			bus->regs->version);
		return B_ERROR;
	}

	set_status(bus, VIRTIO_CONFIG_STATUS_RESET);
	set_status(bus, VIRTIO_CONFIG_STATUS_ACK);

	if (!bus->modern) {
		// legacy only register, must be written before the queues are set up
		bus->regs->guestPageSize = VIRTIO_MMIO_VRING_ALIGN;
	}

	TRACE("init_bus() %p node %p\n", bus, node);

	regsArea.Detach();
	busDeleter.Detach();
	*bus_cookie = bus;
	return B_OK;
}


static void
uninit_bus(void* bus_cookie)
{
	virtio_mmio_sim_info* bus = (virtio_mmio_sim_info*)bus_cookie;

	set_status(bus, VIRTIO_CONFIG_STATUS_RESET);

	delete_area(bus->regsArea);
	delete bus;
}


static void
bus_removed(void* bus_cookie)
{
}


//	#pragma mark - device module


static status_t
register_child_devices(void* cookie)
{
	CALLED();
	device_node* node = (device_node*)cookie;
	device_node* parent = gDeviceManager->get_parent_node(node);

	uint64 regs = 0;
	uint64 regsLen = 0;
	uint64 interrupt = 0;
	status_t status = virtio_mmio_get_resources(parent, regs, regsLen,
		interrupt);
	gDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;

	// probe the device registers for the device type and transport version
	volatile VirtioRegs* mappedRegs;
	AreaDeleter regsArea(map_physical_memory("Virtio MMIO", regs, regsLen,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)&mappedRegs));
	if (!regsArea.IsSet()) {
		ERROR("can't map registers\n");
		return B_ERROR;
	}

	if (regsLen < 16) {
		ERROR("register range too small: %#" B_PRIx64 "\n", regsLen);
		return B_ERROR;
	}

	if (mappedRegs->signature != kVirtioSignature) {
		ERROR("bad signature: %#08" B_PRIx32 ", should be %#08" B_PRIx32 "\n",
			mappedRegs->signature, (uint32)kVirtioSignature);
		return B_ERROR;
	}

	uint16 virtioDeviceId = (uint16)mappedRegs->deviceId;
	if (virtioDeviceId == 0) {
		TRACE("ignoring placeholder device\n");
		return B_OK;
	}
	uint8 virtioVersion = mappedRegs->version >= 2 ? 1 : 0;

	TRACE("  version: %#08" B_PRIx32 "\n", mappedRegs->version);
	TRACE("  deviceId: %#08" B_PRIx32 "\n", mappedRegs->deviceId);
	TRACE("  vendorId: %#08" B_PRIx32 "\n", mappedRegs->vendorId);

	char prettyName[25];
	sprintf(prettyName, "Virtio Device %" B_PRIu16, virtioDeviceId);

	device_attr attrs[] = {
		// properties of this controller for virtio bus manager
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = prettyName }},
		{ B_DEVICE_FIXED_CHILD, B_STRING_TYPE,
			{ .string = VIRTIO_FOR_CONTROLLER_MODULE_NAME }},

		// private data to identify the device
		{ VIRTIO_DEVICE_TYPE_ITEM, B_UINT16_TYPE,
			{ .ui16 = virtioDeviceId }},
		{ VIRTIO_VRING_ALIGNMENT_ITEM, B_UINT16_TYPE,
			{ .ui16 = VIRTIO_MMIO_VRING_ALIGN }},
		{ VIRTIO_VERSION_ITEM, B_UINT8_TYPE,
			{ .ui8 = virtioVersion }},
		{ NULL }
	};

	return gDeviceManager->register_node(node, VIRTIO_MMIO_SIM_MODULE_NAME,
		attrs, NULL, &node);
}


static status_t
init_device(device_node* node, void** device_cookie)
{
	CALLED();
	*device_cookie = node;
	return B_OK;
}


static status_t
register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "Virtio MMIO" } },
		{ NULL }
	};

	return gDeviceManager->register_node(parent, VIRTIO_MMIO_DEVICE_MODULE_NAME,
		attrs, NULL, NULL);
}


static float
supports_device(device_node* parent)
{
	CALLED();
	const char* bus;
	status_t status = gDeviceManager->get_attr_string(parent, B_DEVICE_BUS,
		&bus, false);
	if (status < B_OK)
		return -1.0f;

	// detect virtio device from FDT
	if (strcmp(bus, "fdt") == 0) {
		const char* compatible;
		status = gDeviceManager->get_attr_string(parent, "fdt/compatible",
			&compatible, false);
		if (status < B_OK)
			return -1.0f;

		if (strcmp(compatible, "virtio,mmio") != 0)
			return 0.0f;

		return 0.8f;
	}

	// detect virtio device from ACPI
	if (strcmp(bus, "acpi") == 0) {
		const char* hid;
		status = gDeviceManager->get_attr_string(parent, "acpi/hid", &hid,
			false);
		if (status < B_OK)
			return -1.0f;

		if (strcmp(hid, "LNRO0005") != 0)
			return 0.0f;

		return 0.8f;
	}

	return 0.0f;
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{ VIRTIO_FOR_CONTROLLER_MODULE_NAME, (module_info**)&gVirtio },
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{ NULL }
};


static virtio_sim_interface gVirtioMMIOSimModule = {
	{
		{
			VIRTIO_MMIO_SIM_MODULE_NAME,
			0,
			NULL
		},

		NULL,	// supports device
		NULL,	// register device
		init_bus,
		uninit_bus,
		NULL,	// register child devices
		NULL,	// rescan
		bus_removed,
	},

	set_sim,
	read_host_features,
	write_guest_features,
	get_status,
	set_status,
	read_device_config,
	write_device_config,
	get_queue_ring_size,
	setup_queue,
	setup_interrupt,
	free_interrupt,
	notify_queue
};


static driver_module_info sVirtioMMIODeviceModule = {
	{
		VIRTIO_MMIO_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	supports_device,
	register_device,
	init_device,
	NULL,	// uninit
	register_child_devices,
	NULL,	// rescan
	NULL,	// device removed
};


module_info* modules[] = {
	(module_info*)&sVirtioMMIODeviceModule,
	(module_info*)&gVirtioMMIOSimModule,
	NULL
};
