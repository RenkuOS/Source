/*
 * Copyright 2011-2021, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Augustin Cavalier <waddlesplash>
 *		Jian Chiang <j.jian.chiang@gmail.com>
 *		Jérôme Duval <jerome.duval@gmail.com>
 *		Akshay Jaggi <akshay1994.leo@gmail.com>
 *		Michael Lotz <mmlr@mlotz.ch>
 *		Alexander von Gluck <kallisti5@unixzen.com>
 */


#include <stdio.h>

#include <bus/PCI.h>
#include <ACPI.h>
#include "acpi.h"
#include <USB3.h>
#include <KernelExport.h>

#include <ByteOrder.h>
#include <util/AutoLock.h>
#include <debug.h>
#include <kdevice_manager.h>
#include <vm/vm.h>

#include "xhci.h"
#include "usb_suspend_state.h"
#include "PhysicalMemoryAllocator.h"
#ifdef __riscv
#include "xhci_jh7110.h"
#define XHCI_FDT_COMPATIBLE	"starfive,jh7110-usb"
#define xhci_fdt_init		jh7110_usb_init
#elif defined(__aarch64__)
#include "xhci_meson.h"
#define XHCI_FDT_COMPATIBLE	"snps,dwc3"
#define xhci_fdt_init		meson_usb_init
#endif
#include "xhci_isochronous.h"
#include "xhci_route.h"


#define CALLED(x...)	TRACE_MODULE("CALLED %s\n", __PRETTY_FUNCTION__)


#define USB_MODULE_NAME	"xhci"


// The controller may not be cache coherent with the CPU (e.g. the VL805 on
// the Raspberry Pi 4, whose rings live in uncached memory). Stores to the
// rings must be visible to the whole system before the controller is told
// about them, and ring contents written by the controller must not be read
// before the cycle bit that marks them valid.
static inline void
xhci_dma_write_barrier()
{
#if defined(__aarch64__)
	__asm__ __volatile__("dsb st" : : : "memory");
#else
	memory_write_barrier();
#endif
}


static inline void
xhci_dma_read_barrier()
{
#if defined(__aarch64__)
	__asm__ __volatile__("dsb ld" : : : "memory");
#else
	memory_read_barrier();
#endif
}


/*!	Transfers on physical vectors (usb_disk) DMA straight to and from the
	caller's memory. If the controller isn't cache coherent, that memory must
	be written back before the controller reads it (OUT) and must not have
	stale lines when the CPU reads what the controller wrote (IN). A clean and
	invalidate before the transfer and an invalidate after an IN transfer
	cover both.
*/
static void
xhci_sync_physical_vectors(const generic_io_vec* vecs, size_t count)
{
#if defined(__aarch64__)
	if (debug_debugger_running())
		return;

	uint64 ctr;
	__asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
	const addr_t line = 4 << ((ctr >> 16) & 0xf);

	for (size_t i = 0; i < count; i++) {
		phys_addr_t address = vecs[i].base;
		generic_size_t left = vecs[i].length;
		while (left > 0) {
			phys_addr_t page = address & ~(phys_addr_t)(B_PAGE_SIZE - 1);
			size_t offset = address - page;
			size_t chunk = B_PAGE_SIZE - offset;
			if (chunk > left)
				chunk = left;

			addr_t virtualPage;
			void* handle;
			if (vm_get_physical_page(page, &virtualPage, &handle) == B_OK) {
				addr_t start = (virtualPage + offset) & ~(line - 1);
				addr_t end = virtualPage + offset + chunk;
				for (addr_t p = start; p < end; p += line)
					__asm__ __volatile__("dc civac, %0" : : "r"(p) : "memory");
				vm_put_physical_page(virtualPage, handle);
			}

			address += chunk;
			left -= chunk;
		}
	}
	__asm__ __volatile__("dsb sy" : : : "memory");
#else
	(void)vecs;
	(void)count;
#endif
}

device_manager_info* gDeviceManager;
static usb_for_controller_interface* gUSB;


#define XHCI_PCI_DEVICE_MODULE_NAME "busses/usb/xhci/pci/driver_v1"
#define XHCI_PCI_USB_BUS_MODULE_NAME "busses/usb/xhci/device_v1"


typedef struct {
	XHCI* xhci;
	pci_device_module_info* pci;
	pci_device* device;

	pci_info pciinfo;
	bool trb_prefetch_quirk;
	phys_addr_t dma_high_address;

	device_node* node;
	device_node* driver_node;
} xhci_pci_sim_info;


// ACPI attachment ("PNP0D10", generic xHCI), used for example by the
// Raspberry Pi 4 UEFI firmware. We describe the controller with a synthetic
// pci_info so that the rest of the driver does not need to care.
struct xhci_acpi_crs {
	phys_addr_t	address;
	uint64		length;
	uint32		irq;
};


static acpi_status
xhci_acpi_parse_crs(ACPI_RESOURCE* resource, void* context)
{
	xhci_acpi_crs* crs = (xhci_acpi_crs*)context;
	switch (resource->Type) {
		case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
			if (crs->address == 0) {
				crs->address = resource->Data.FixedMemory32.Address;
				crs->length = resource->Data.FixedMemory32.AddressLength;
			}
			break;
		case ACPI_RESOURCE_TYPE_ADDRESS32:
			if (crs->address == 0
				&& resource->Data.Address32.ResourceType == ACPI_MEMORY_RANGE) {
				crs->address = resource->Data.Address32.Address.Minimum;
				crs->length = resource->Data.Address32.Address.AddressLength;
			}
			break;
		case ACPI_RESOURCE_TYPE_ADDRESS64:
			if (crs->address == 0
				&& resource->Data.Address64.ResourceType == ACPI_MEMORY_RANGE) {
				crs->address = resource->Data.Address64.Address.Minimum;
				crs->length = resource->Data.Address64.Address.AddressLength;
			}
			break;
		case ACPI_RESOURCE_TYPE_IRQ:
			if (crs->irq == 0 && resource->Data.Irq.InterruptCount > 0)
				crs->irq = resource->Data.Irq.Interrupts[0];
			break;
		case ACPI_RESOURCE_TYPE_EXTENDED_IRQ:
			if (crs->irq == 0 && resource->Data.ExtendedIrq.InterruptCount > 0)
				crs->irq = resource->Data.ExtendedIrq.Interrupts[0];
			break;
	}
	return B_OK;
}


// The _DMA object of the controller's ACPI parent: the part of the CPU's
// physical address space the controller can reach. On the Raspberry Pi 4
// (SCB0) that is the first 3 GiB.
struct xhci_acpi_dma {
	uint32		count;
	uint64		minimum;
	uint64		translation;
	uint64		length;
};


static acpi_status
xhci_acpi_parse_dma(ACPI_RESOURCE* resource, void* context)
{
	xhci_acpi_dma* dma = (xhci_acpi_dma*)context;
	switch (resource->Type) {
		case ACPI_RESOURCE_TYPE_ADDRESS32:
			if (resource->Data.Address32.ResourceType != ACPI_MEMORY_RANGE)
				break;
			dma->minimum = resource->Data.Address32.Address.Minimum;
			dma->translation
				= resource->Data.Address32.Address.TranslationOffset;
			dma->length = resource->Data.Address32.Address.AddressLength;
			dma->count++;
			break;
		case ACPI_RESOURCE_TYPE_ADDRESS64:
			if (resource->Data.Address64.ResourceType != ACPI_MEMORY_RANGE)
				break;
			dma->minimum = resource->Data.Address64.Address.Minimum;
			dma->translation
				= resource->Data.Address64.Address.TranslationOffset;
			dma->length = resource->Data.Address64.Address.AddressLength;
			dma->count++;
			break;
	}
	return B_OK;
}


/*!	Reads the DMA window of the controller from the _DMA object of its ACPI
	parent. \a _highAddress is set to the exclusive end of the window, or to 0
	if there is no _DMA or the window covers the 4 GiB this driver uses anyway.
	The driver writes CPU physical addresses into the TRBs and contexts, so
	only a single window starting at 0 without translation can be honoured;
	for anything else it fails rather than risk DMA to the wrong memory.
*/
static status_t
xhci_acpi_dma_high_address(device_node* acpiNode, phys_addr_t* _highAddress)
{
	*_highAddress = 0;

	const char* path;
	if (gDeviceManager->get_attr_string(acpiNode, ACPI_DEVICE_PATH_ITEM, &path,
			false) != B_OK) {
		return B_OK;
	}
	char parentPath[256];
	strlcpy(parentPath, path, sizeof(parentPath));
	char* last = strrchr(parentPath, '.');
	if (last == NULL)
		return B_OK;
	*last = '\0';

	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return B_OK;
	xhci_acpi_dma dma = {};
	acpi_handle parent;
	if (acpi->get_handle(NULL, parentPath, &parent) != B_OK
		|| acpi->walk_resources(parent, (char*)"_DMA", xhci_acpi_parse_dma,
			&dma) != B_OK) {
		dma.count = 0;
	}
	put_module(B_ACPI_MODULE_NAME);
	if (dma.count == 0)
		return B_OK;

	if (dma.count > 1 || dma.minimum != 0 || dma.translation != 0
		|| dma.length == 0) {
		TRACE_MODULE_ERROR("ACPI: unsupported DMA window in %s._DMA (%"
			B_PRIu32 " ranges, minimum %#" B_PRIx64 ", translation %#" B_PRIx64
			", length %#" B_PRIx64 ")\n", parentPath, dma.count, dma.minimum,
			dma.translation, dma.length);
		return B_NOT_SUPPORTED;
	}

	dprintf("xhci: DMA window 0 - %#" B_PRIx64 " (%s._DMA)\n",
		dma.length - 1, parentPath);
	if (dma.length < ((uint64)1 << 32))
		*_highAddress = dma.length;
	return B_OK;
}


static status_t
init_device_acpi(device_node* node, xhci_pci_sim_info* bus)
{
	acpi_device_module_info* acpi;
	acpi_device device;
	device_node* acpiParent = gDeviceManager->get_parent_node(node);
	gDeviceManager->get_driver(acpiParent, (driver_module_info**)&acpi,
		(void**)&device);
	status_t status = xhci_acpi_dma_high_address(acpiParent,
		&bus->dma_high_address);
	gDeviceManager->put_node(acpiParent);
	if (status != B_OK)
		return B_DEVICE_NOT_FOUND;

	xhci_acpi_crs crs = {};
	if (acpi->walk_resources(device, (ACPI_STRING)"_CRS", xhci_acpi_parse_crs,
			&crs) != B_OK || crs.address == 0 || crs.irq == 0) {
		TRACE_MODULE_ERROR("ACPI: missing xHCI resources\n");
		return B_DEVICE_NOT_FOUND;
	}
	if (crs.irq > 0xff) {
		TRACE_MODULE_ERROR("ACPI: interrupt %" B_PRIu32 " out of range\n",
			crs.irq);
		return B_DEVICE_NOT_FOUND;
	}

	dprintf("xhci: ACPI controller at %#" B_PRIxPHYSADDR ", length %#"
		B_PRIx64 ", irq %" B_PRIu32 "\n", crs.address, crs.length, crs.irq);

	pci_info* info = &bus->pciinfo;
	memset(info, 0, sizeof(pci_info));
	info->vendor_id = 0xffff;
	info->device_id = 0xffff;
	info->class_base = PCI_serial_bus;
	info->class_sub = PCI_usb;
	info->class_api = PCI_usb_xhci;
	info->u.h0.base_registers[0] = (uint32)crs.address;
	info->u.h0.base_registers[1] = (uint32)(crs.address >> 32);
	info->u.h0.base_register_flags[0] = PCI_address_type_64;
	info->u.h0.base_register_sizes[0] = crs.length != 0 ? crs.length : 0x10000;
	info->u.h0.interrupt_line = crs.irq;

	// The Raspberry Pi 4 UEFI firmware describes its VIA VL805 by this ACPI
	// node only, so its PCI IDs are not visible here; the node does declare
	// it as not cache coherent (_CCA = 0). Apply the VL805's TRB prefetch
	// workaround to non-coherent ACPI controllers.
	acpi_object_type object;
	acpi_data buffer;
	buffer.pointer = &object;
	buffer.length = sizeof(object);
	bus->trb_prefetch_quirk = false;
	if (acpi->evaluate_method(device, "_CCA", NULL, &buffer) == B_OK
		&& object.object_type == ACPI_TYPE_INTEGER
		&& object.integer.integer == 0) {
		bus->trb_prefetch_quirk = true;
	}

	bus->pci = NULL;
	bus->device = NULL;
	return B_OK;
}


#ifdef XHCI_FDT_COMPATIBLE
/*!	Device tree attachment: the USB controller of the StarFive JH7110 or the
	Amlogic S905X, whose glue (xhci_jh7110.cpp, xhci_meson.cpp) prepares it and
	tells where its xHCI registers are. Like the ACPI one, it is described by a
	synthetic pci_info.
*/
static status_t
init_device_fdt(device_node* node, xhci_pci_sim_info* bus)
{
	device_node* fdtNode = gDeviceManager->get_parent_node(node);
	phys_addr_t address;
	uint64 length;
	uint32 irq;
	status_t status = xhci_fdt_init(fdtNode, &address, &length, &irq);
	gDeviceManager->put_node(fdtNode);
	if (status != B_OK)
		return status;
	if (irq == 0 || irq > 0xff) {
		TRACE_MODULE_ERROR("FDT: interrupt %" B_PRIu32 " out of range\n", irq);
		return B_DEVICE_NOT_FOUND;
	}

	pci_info* info = &bus->pciinfo;
	memset(info, 0, sizeof(pci_info));
	info->vendor_id = 0xffff;
	info->device_id = 0xffff;
	info->class_base = PCI_serial_bus;
	info->class_sub = PCI_usb;
	info->class_api = PCI_usb_xhci;
	info->u.h0.base_registers[0] = (uint32)address;
	info->u.h0.base_registers[1] = (uint32)(address >> 32);
	info->u.h0.base_register_flags[0] = PCI_address_type_64;
	info->u.h0.base_register_sizes[0] = length != 0 ? length : 0x10000;
	info->u.h0.interrupt_line = irq;

	bus->trb_prefetch_quirk = false;
	bus->pci = NULL;
	bus->device = NULL;
	return B_OK;
}
#endif


//	#pragma mark -


static status_t
init_bus(device_node* node, void** bus_cookie)
{
	CALLED();

	driver_module_info* driver;
	xhci_pci_sim_info* bus;
	device_node* parent = gDeviceManager->get_parent_node(node);
	gDeviceManager->get_driver(parent, &driver, (void**)&bus);
	gDeviceManager->put_node(parent);

	Stack *stack;
	if (gUSB->get_stack((void**)&stack) != B_OK)
		return B_ERROR;

	XHCI *xhci = new(std::nothrow) XHCI(&bus->pciinfo, bus->pci, bus->device,
		stack, node, bus->trb_prefetch_quirk, bus->dma_high_address);
	if (xhci == NULL) {
		return B_NO_MEMORY;
	}

	if (xhci->InitCheck() < B_OK) {
		TRACE_MODULE_ERROR("bus failed init check\n");
		delete xhci;
		return B_ERROR;
	}

	if (xhci->Start() != B_OK) {
		delete xhci;
		return B_ERROR;
	}

	*bus_cookie = xhci;

	return B_OK;
}


static void
uninit_bus(void* bus_cookie)
{
	CALLED();
	XHCI* xhci = (XHCI*)bus_cookie;
	delete xhci;
}


static status_t
register_child_devices(void* cookie)
{
	CALLED();
	xhci_pci_sim_info* bus = (xhci_pci_sim_info*)cookie;
	device_node* node = bus->driver_node;

	char prettyName[25];
	sprintf(prettyName, "XHCI Controller %" B_PRIu16, 0);

	device_attr attrs[] = {
		// properties of this controller for the usb bus manager
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = prettyName }},
		{ B_DEVICE_FIXED_CHILD, B_STRING_TYPE,
			{ .string = USB_FOR_CONTROLLER_MODULE_NAME }},

		// private data to identify the device
		{ NULL }
	};

	return gDeviceManager->register_node(node, XHCI_PCI_USB_BUS_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
init_device(device_node* node, void** device_cookie)
{
	CALLED();
	xhci_pci_sim_info* bus = (xhci_pci_sim_info*)calloc(1,
		sizeof(xhci_pci_sim_info));
	if (bus == NULL)
		return B_NO_MEMORY;

	bus->driver_node = node;

	{
		const char* busName = NULL;
		device_node* parent = gDeviceManager->get_parent_node(node);
		gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &busName, false);
		bool isACPI = busName != NULL && strcmp(busName, "acpi") == 0;
		bool isFDT = busName != NULL && strcmp(busName, "fdt") == 0;
		gDeviceManager->put_node(parent);
#ifdef XHCI_FDT_COMPATIBLE
		if (isFDT) {
			status_t status = init_device_fdt(node, bus);
			if (status != B_OK) {
				free(bus);
				return status;
			}
			*device_cookie = bus;
			return B_OK;
		}
#else
		(void)isFDT;
#endif
		if (isACPI) {
			status_t status = init_device_acpi(node, bus);
			if (status != B_OK) {
				free(bus);
				return status;
			}
			*device_cookie = bus;
			return B_OK;
		}
	}

	pci_device_module_info* pci;
	pci_device* device;
	{
		device_node* pciParent = gDeviceManager->get_parent_node(node);
		gDeviceManager->get_driver(pciParent, (driver_module_info**)&pci,
			(void**)&device);
		gDeviceManager->put_node(pciParent);
	}

	bus->pci = pci;
	bus->device = device;
	bus->driver_node = node;

	pci_info *pciInfo = &bus->pciinfo;
	pci->get_pci_info(device, pciInfo);

	*device_cookie = bus;
	return B_OK;
}


static void
uninit_device(void* device_cookie)
{
	CALLED();
	xhci_pci_sim_info* bus = (xhci_pci_sim_info*)device_cookie;
	free(bus);
}


static status_t
register_device(device_node* parent)
{
	CALLED();
	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "XHCI PCI"}},
		{}
	};

	return gDeviceManager->register_node(parent,
		XHCI_PCI_DEVICE_MODULE_NAME, attrs, NULL, NULL);
}


static float
supports_device(device_node* parent)
{
	CALLED();
	const char* bus;
	uint16 type, subType, api;

	// make sure parent is a XHCI PCI device node
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
		< B_OK) {
		return -1;
	}

	if (strcmp(bus, "acpi") == 0) {
#ifdef __aarch64__
		// Only xHCI controllers that firmware describes exclusively through
		// ACPI. A node with an _ADR is the ACPI description of a device on
		// PCI (or another enumerable bus), which the PCI path below attaches
		// already; claiming it here as well would attach it twice.
		const char* hid;
		uint32 type;
		uint32 address;
		if (gDeviceManager->get_attr_uint32(parent, ACPI_DEVICE_TYPE_ITEM,
				&type, false) == B_OK && type == ACPI_TYPE_DEVICE
			&& gDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM,
				&hid, false) == B_OK && strcmp(hid, "PNP0D10") == 0
			&& gDeviceManager->get_attr_uint32(parent, ACPI_DEVICE_ADDR_ITEM,
				&address, false) != B_OK) {
			TRACE_MODULE("XHCI ACPI device found!\n");
			return 0.8f;
		}
#endif
		// Elsewhere xHCI controllers are only attached through PCI.
		return 0.0f;
	}

#ifdef XHCI_FDT_COMPATIBLE
	if (strcmp(bus, "fdt") == 0) {
		const char* compatible;
		if (gDeviceManager->get_attr_string(parent, "fdt/compatible",
				&compatible, false) == B_OK
			&& strcmp(compatible, XHCI_FDT_COMPATIBLE) == 0
#ifdef __aarch64__
			&& meson_usb_supported(parent)
#endif
			) {
			TRACE_MODULE("%s USB controller found!\n", compatible);
			return 0.8f;
		}
		return 0.0f;
	}
#endif

	if (strcmp(bus, "pci") != 0)
		return 0.0f;

	if (gDeviceManager->get_attr_uint16(parent, B_DEVICE_SUB_TYPE, &subType,
			false) < B_OK
		|| gDeviceManager->get_attr_uint16(parent, B_DEVICE_TYPE, &type,
			false) < B_OK
		|| gDeviceManager->get_attr_uint16(parent, B_DEVICE_INTERFACE, &api,
			false) < B_OK) {
		TRACE_MODULE("Could not find type/subtype/interface attributes\n");
		return -1;
	}

	if (type == PCI_serial_bus && subType == PCI_usb && api == PCI_usb_xhci) {
		pci_device_module_info* pci;
		pci_device* device;
		gDeviceManager->get_driver(parent, (driver_module_info**)&pci,
			(void**)&device);
		TRACE_MODULE("XHCI Device found!\n");

		return 0.8f;
	}

	return 0.0f;
}


static const char*
xhci_error_string(uint32 error)
{
	switch (error) {
		case COMP_INVALID: return "Invalid";
		case COMP_SUCCESS: return "Success";
		case COMP_DATA_BUFFER: return "Data buffer";
		case COMP_BABBLE: return "Babble detected";
		case COMP_USB_TRANSACTION: return "USB transaction";
		case COMP_TRB: return "TRB";
		case COMP_STALL: return "Stall";
		case COMP_RESOURCE: return "Resource";
		case COMP_BANDWIDTH: return "Bandwidth";
		case COMP_NO_SLOTS: return "No slots";
		case COMP_INVALID_STREAM: return "Invalid stream";
		case COMP_SLOT_NOT_ENABLED: return "Slot not enabled";
		case COMP_ENDPOINT_NOT_ENABLED: return "Endpoint not enabled";
		case COMP_SHORT_PACKET: return "Short packet";
		case COMP_RING_UNDERRUN: return "Ring underrun";
		case COMP_RING_OVERRUN: return "Ring overrun";
		case COMP_VF_RING_FULL: return "VF Event Ring Full";
		case COMP_PARAMETER: return "Parameter";
		case COMP_BANDWIDTH_OVERRUN: return "Bandwidth overrun";
		case COMP_CONTEXT_STATE: return "Context state";
		case COMP_NO_PING_RESPONSE: return "No ping response";
		case COMP_EVENT_RING_FULL: return "Event ring full";
		case COMP_INCOMPATIBLE_DEVICE: return "Incompatible device";
		case COMP_MISSED_SERVICE: return "Missed service";
		case COMP_COMMAND_RING_STOPPED: return "Command ring stopped";
		case COMP_COMMAND_ABORTED: return "Command aborted";
		case COMP_STOPPED: return "Stopped";
		case COMP_STOPPED_LENGTH_INVALID: return "Stopped (length invalid)";
		case COMP_MAX_EXIT_LATENCY: return "Max exit latency too large";
		case COMP_ISOC_OVERRUN: return "Isoch buffer overrun";
		case COMP_EVENT_LOST: return "Event lost";
		case COMP_UNDEFINED: return "Undefined";
		case COMP_INVALID_STREAM_ID: return "Invalid stream ID";
		case COMP_SECONDARY_BANDWIDTH: return "Secondary bandwidth";
		case COMP_SPLIT_TRANSACTION: return "Split transaction";

		default: return "Undefined";
	}
}


/*!	Length of the next Normal TRB of a physical transfer, starting at
	\a address, \a tdOffset bytes into the TD, with \a vecLeft bytes left
	in its vector and \a fragmentLeft left in the fragment. A TRB must not
	cross a max_burst_payload boundary of the TD (TD Fragment rule, XHCI 1.2
	§ 4.11.7.1) nor a 64 KiB boundary in memory (§ 6.4.1.1). Once a TRB has
	been cut short at a vector end or a 64 KiB boundary, the following ones
	are cut at the next max_burst_payload boundary to line up again.
*/
static generic_size_t
xhci_physical_trb_length(generic_addr_t address, generic_size_t tdOffset,
	generic_size_t vecLeft, generic_size_t fragmentLeft,
	generic_size_t maxBurstPayload)
{
	generic_size_t length = min_c(vecLeft, fragmentLeft);
	length = min_c(length, maxBurstPayload - tdOffset % maxBurstPayload);
	const generic_size_t toBoundary = 0x10000 - (address & 0xffff);
	return min_c(length, toBoundary);
}


static status_t
xhci_error_status(uint32 error, bool directionIn)
{
	switch (error) {
		case COMP_SHORT_PACKET:
		case COMP_SUCCESS:
			return B_OK;
		case COMP_DATA_BUFFER:
			return directionIn ? B_DEV_WRITE_ERROR : B_DEV_READ_ERROR;
		case COMP_BABBLE:
			return directionIn ? B_DEV_DATA_OVERRUN : B_DEV_DATA_UNDERRUN;
		case COMP_RING_UNDERRUN:
			return B_DEV_FIFO_UNDERRUN;
		case COMP_RING_OVERRUN:
			return B_DEV_FIFO_OVERRUN;
		case COMP_MISSED_SERVICE:
			return B_DEV_TOO_LATE;
		case COMP_USB_TRANSACTION:
			return B_DEV_CRC_ERROR;
		case COMP_STALL:
			return B_DEV_STALLED;
		default:
			return B_DEV_STALLED;
	}
}


module_dependency module_dependencies[] = {
	{ USB_FOR_CONTROLLER_MODULE_NAME, (module_info**)&gUSB },
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{}
};


static usb_bus_interface gXHCIPCIDeviceModule = {
	{
		{
			XHCI_PCI_USB_BUS_MODULE_NAME,
			0,
			NULL
		},
		NULL,  // supports device
		NULL,  // register device
		init_bus,
		uninit_bus,
		NULL,  // register child devices
		NULL,  // rescan
		NULL,  // device removed
	},
};

// Root device that binds to the PCI bus. It will register an usb_bus_interface
// node for each device.
static driver_module_info sXHCIDevice = {
	{
		XHCI_PCI_DEVICE_MODULE_NAME,
		0,
		NULL
	},
	supports_device,
	register_device,
	init_device,
	uninit_device,
	register_child_devices,
	NULL, // rescan
	NULL, // device removed
};

module_info* modules[] = {
	(module_info* )&sXHCIDevice,
	(module_info* )&gXHCIPCIDeviceModule,
	NULL
};


XHCI::XHCI(pci_info *info, 	pci_device_module_info* pci, pci_device* device, Stack *stack,
	device_node* node, bool trbPrefetchQuirk, phys_addr_t dmaHighAddress)
	:	BusManager(stack, node),
		fRegisterArea(-1),
		fRegisters(NULL),
		fPCIInfo(info),
		fPci(pci),
		fDevice(device),
		fStack(stack),
		fIRQ(0),
		fUseMSI(false),
		fBayTrail(info->vendor_id == PCI_VENDOR_INTEL
			&& info->device_id == PCI_DEVICE_INTEL_BAYTRAIL_XHCI),
		fTrbPad(trbPrefetchQuirk
			|| (info->vendor_id == PCI_VENDOR_VIA
				&& info->device_id == PCI_DEVICE_VIA_VL805_XHCI)
			? XHCI_TRB_PREFETCH_PAD : 0),
		fRingStride(XHCI_ENDPOINT_RING_SIZE + fTrbPad),
		fDmaHighAddress(dmaHighAddress),
		fAllocator(NULL),
		fErstArea(-1),
		fErstPhys(0),
		fCmdRingPhys(0),
		fDcbaArea(-1),
		fDcbaPhys(0),
		fCmdCompSem(-1),
		fStopThreads(false),
		fGone(0),
		fSuspending(false),
		fSuspended(0),
		fSleepRegistered(false),
		fSavedCmd(0),
		fRootHub(NULL),
		fPortCount(0),
		fSlotCount(0),
		fScratchpadCount(0),
		fContextSizeShift(0),
		fFinishTransfersSem(-1),
		fFinishThread(-1),
		fEventSem(-1),
		fEventThread(-1),
		fEventIdx(0),
		fCmdIdx(0),
		fEventCcs(1),
		fCmdCcs(1),
		fRecoverySem(-1),
		fRecoveryThread(-1),
		fRecoveryHead(0),
		fRecoveryCount(0),
		fRecoveryRunning(NULL),
		fLastTransferErrorLog(0),
		fSuppressedTransferErrors(0),
		fLastTransferErrorCode(COMP_INVALID)
{
	B_INITIALIZE_SPINLOCK(&fSpinlock);
	mutex_init(&fFinishedLock, "XHCI finished transfers");
	mutex_init(&fEventLock, "XHCI event handler");
	mutex_init(&fRecoveryLock, "XHCI endpoint recovery");
	mutex_init(&fRecoveryCommandLock, "XHCI endpoint recovery commands");
	mutex_init(&fSuspendLock, "xhci suspend");

	if (BusManager::InitCheck() < B_OK) {
		TRACE_ERROR("bus manager failed to init\n");
		return;
	}

	TRACE("constructing new XHCI host controller driver\n");
	fInitOK = false;
	SetDMAHighAddress(fDmaHighAddress);

	// enable busmaster and memory mapped access
	if (fPci != NULL) {
		uint16 command = fPci->read_pci_config(fDevice, PCI_command, 2);
		command &= ~(PCI_command_io | PCI_command_int_disable);
		command |= PCI_command_master | PCI_command_memory;

		fPci->write_pci_config(fDevice, PCI_command, 2, command);
	}

	// map the registers (low + high for 64-bit when requested)
	phys_addr_t physicalAddress = fPCIInfo->u.h0.base_registers[0];
	if ((fPCIInfo->u.h0.base_register_flags[0] & PCI_address_type)
			== PCI_address_type_64) {
		physicalAddress |= (uint64)fPCIInfo->u.h0.base_registers[1] << 32;
	}

	size_t mapSize = fPCIInfo->u.h0.base_register_sizes[0];

	TRACE("map registers %08" B_PRIxPHYSADDR ", size: %" B_PRIuSIZE "\n",
		physicalAddress, mapSize);

	fRegisterArea = map_physical_memory("XHCI memory mapped registers",
		physicalAddress, mapSize, B_ANY_KERNEL_BLOCK_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void **)&fRegisters);
	if (fRegisterArea < B_OK) {
		TRACE_ERROR("failed to map register memory\n");
		return;
	}

	// determine the register offsets
	fCapabilityRegisterOffset = 0;
	fOperationalRegisterOffset = HCI_CAPLENGTH(ReadCapReg32(XHCI_HCI_CAPLENGTH));
	fRuntimeRegisterOffset = ReadCapReg32(XHCI_RTSOFF) & ~0x1F;
	fDoorbellRegisterOffset = ReadCapReg32(XHCI_DBOFF) & ~0x3;

	TRACE("mapped registers: %p\n", fRegisters);
	TRACE("operational register offset: %" B_PRId32 "\n", fOperationalRegisterOffset);
	TRACE("runtime register offset: %" B_PRId32 "\n", fRuntimeRegisterOffset);
	TRACE("doorbell register offset: %" B_PRId32 "\n", fDoorbellRegisterOffset);

	int32 interfaceVersion = HCI_VERSION(ReadCapReg32(XHCI_HCI_VERSION));
	if (interfaceVersion < 0x0090 || interfaceVersion > 0x0120) {
		TRACE_ERROR("unsupported interface version: 0x%04" B_PRIx32 "\n",
			interfaceVersion);
		return;
	}
	TRACE_ALWAYS("interface version: 0x%04" B_PRIx32 "\n", interfaceVersion);

	TRACE_ALWAYS("structural parameters: 1:0x%08" B_PRIx32 " 2:0x%08"
		B_PRIx32 " 3:0x%08" B_PRIx32 "\n", ReadCapReg32(XHCI_HCSPARAMS1),
		ReadCapReg32(XHCI_HCSPARAMS2), ReadCapReg32(XHCI_HCSPARAMS3));

	uint32 cparams = ReadCapReg32(XHCI_HCCPARAMS);
	if (cparams == 0xffffffff)
		return;
	TRACE_ALWAYS("capability parameters: 0x%08" B_PRIx32 "\n", cparams);

	// if 64 bytes context structures, then 1
	fContextSizeShift = HCC_CSZ(cparams);

	// Assume ownership of the controller from the BIOS.
	uint32 eec = 0xffffffff;
	uint32 eecp = HCS0_XECP(cparams) << 2;
	for (; eecp != 0 && XECP_NEXT(eec) != 0; eecp += XECP_NEXT(eec) << 2) {
		TRACE("eecp register: 0x%08" B_PRIx32 "\n", eecp);

		eec = ReadCapReg32(eecp);
		if (eec == 0xffffffff)
			break;
		if (XECP_ID(eec) != XHCI_LEGSUP_CAPID)
			continue;

		if (eec & XHCI_LEGSUP_BIOSOWNED) {
			TRACE_ALWAYS("the host controller is bios owned, claiming"
				" ownership\n");
			WriteCapReg32(eecp, eec | XHCI_LEGSUP_OSOWNED);

			for (int32 i = 0; i < 20; i++) {
				eec = ReadCapReg32(eecp);

				if ((eec & XHCI_LEGSUP_BIOSOWNED) == 0)
					break;

				TRACE_ALWAYS("controller is still bios owned, waiting\n");
				snooze(50000);
			}

			if (eec & XHCI_LEGSUP_BIOSOWNED) {
				TRACE_ERROR("bios won't give up control over the host "
					"controller (ignoring)\n");
			} else if (eec & XHCI_LEGSUP_OSOWNED) {
				TRACE_ALWAYS("successfully took ownership of the host "
					"controller\n");
			}

			// Force off the BIOS owned flag, and clear all SMIs. Some BIOSes
			// do indicate a successful handover but do not remove their SMIs
			// and then freeze the system when interrupts are generated.
			WriteCapReg32(eecp, eec & ~XHCI_LEGSUP_BIOSOWNED);
		}

		uint32 legctlsts = ReadCapReg32(eecp + XHCI_LEGCTLSTS);
		legctlsts &= (XHCI_LEGCTLSTS_RESERVED_BITS | XHCI_LEGCTLSTS_READONLY_BITS);
		WriteCapReg32(eecp + XHCI_LEGCTLSTS, legctlsts);
		break;
	}

	// We need to explicitly take ownership of EHCI ports on earlier Intel chipsets.
	if (fPCIInfo->vendor_id == PCI_VENDOR_INTEL) {
		switch (fPCIInfo->device_id) {
			case PCI_DEVICE_INTEL_PANTHER_POINT_XHCI:
			case PCI_DEVICE_INTEL_LYNX_POINT_XHCI:
			case PCI_DEVICE_INTEL_LYNX_POINT_LP_XHCI:
			case PCI_DEVICE_INTEL_BAYTRAIL_XHCI:
			case PCI_DEVICE_INTEL_WILDCAT_POINT_XHCI:
			case PCI_DEVICE_INTEL_WILDCAT_POINT_LP_XHCI:
				_SwitchIntelPorts();
				break;
		}
	}

	// halt the host controller
	if (ControllerHalt() < B_OK) {
		return;
	}

	// reset the host controller
	if (ControllerReset() < B_OK) {
		TRACE_ERROR("host controller failed to reset\n");
		return;
	}

	if (fDmaHighAddress != 0) {
		// The stack's chunk allocator is shared by all controllers and was
		// not created with this controller's DMA window in mind: use our own.
		fAllocator = new(std::nothrow) PhysicalMemoryAllocator(
			"XHCI DMA window allocator", 8, B_PAGE_SIZE * 32, 64,
			fDmaHighAddress);
		if (fAllocator == NULL || fAllocator->InitCheck() != B_OK) {
			TRACE_ERROR("failed to create the DMA window allocator\n");
			return;
		}
	}

	fCmdCompSem = create_sem(0, "XHCI Command Complete");
	fFinishTransfersSem = create_sem(0, "XHCI Finish Transfers");
	fEventSem = create_sem(0, "XHCI Event");
	fRecoverySem = create_sem(0, "XHCI Endpoint Recovery");
	if (fFinishTransfersSem < B_OK || fCmdCompSem < B_OK || fEventSem < B_OK
			|| fRecoverySem < B_OK) {
		TRACE_ERROR("failed to create semaphores\n");
		return;
	}

	// create event handler thread
	fEventThread = spawn_kernel_thread(EventThread, "xhci event thread",
		B_URGENT_PRIORITY, (void *)this);
	resume_thread(fEventThread);

	// create finisher service thread
	fFinishThread = spawn_kernel_thread(FinishThread, "xhci finish thread",
		B_URGENT_PRIORITY - 1, (void *)this);
	resume_thread(fFinishThread);

	if (fBayTrail) {
		// Recovery commands wait for command completion, so they must run
		// outside the event thread.
		fRecoveryThread = spawn_kernel_thread(RecoveryThread,
			"xhci endpoint recovery", B_URGENT_PRIORITY - 2, (void *)this);
		resume_thread(fRecoveryThread);
	}

	// Find the right interrupt vector, using MSIs if available.
	fIRQ = fPCIInfo->u.h0.interrupt_line;
	if (fIRQ == 0xFF)
		fIRQ = 0;

#if 0
	if (fPci->get_msix_count(fDevice) >= 1) {
		uint8 msiVector = 0;
		if (fPci->configure_msix(fDevice, 1, &msiVector) == B_OK
			&& fPci->enable_msix(fDevice) == B_OK) {
			TRACE_ALWAYS("using MSI-X\n");
			fIRQ = msiVector;
			fUseMSI = true;
		}
	} else
#endif
	if (fBayTrail) {
		// Bay Trail xHCI stays on its firmware-assigned legacy PCI IRQ.
		TRACE_ALWAYS("Bay Trail xHCI: using legacy PCI IRQ %" B_PRIu32 "\n", fIRQ);
	} else if (fPci != NULL && fPci->get_msi_count(fDevice) >= 1) {
		uint32 msiVector = 0;
		if (fPci->configure_msi(fDevice, 1, &msiVector) == B_OK
			&& fPci->enable_msi(fDevice) == B_OK) {
			TRACE_ALWAYS("using message signaled interrupts\n");
			fIRQ = msiVector;
			fUseMSI = true;
		}
	}

	if (fIRQ == 0) {
		TRACE_MODULE_ERROR("device PCI:%d:%d:%d was assigned an invalid IRQ\n",
			fPCIInfo->bus, fPCIInfo->device, fPCIInfo->function);
		return;
	}

	// Install the interrupt handler
	TRACE("installing interrupt handler\n");
	install_io_interrupt_handler(fIRQ, InterruptHandler, (void *)this, 0);

	memset(fPortSpeeds, 0, sizeof(fPortSpeeds));
	memset(fPortGoneChange, 0, sizeof(fPortGoneChange));
	memset((void*)fDevices, 0, sizeof(fDevices));

	fInitOK = true;
	TRACE("driver construction successful\n");
}


XHCI::~XHCI()
{
	TRACE("tear down XHCI host controller driver\n");

	if (fSleepRegistered) {
		device_manager_unregister_sleep_device(this);
		fSleepRegistered = false;
	}

	WriteOpReg(XHCI_CMD, 0);

	int32 result = 0;
	fStopThreads = true;
	delete_sem(fRecoverySem);
	delete_sem(fCmdCompSem);
	delete_sem(fFinishTransfersSem);
	delete_sem(fEventSem);
	if (fRecoveryThread >= 0)
		wait_for_thread(fRecoveryThread, &result);
	wait_for_thread(fFinishThread, &result);
	wait_for_thread(fEventThread, &result);

	mutex_destroy(&fSuspendLock);
	mutex_destroy(&fRecoveryCommandLock);
	mutex_destroy(&fRecoveryLock);
	mutex_destroy(&fFinishedLock);
	mutex_destroy(&fEventLock);

	remove_io_interrupt_handler(fIRQ, InterruptHandler, (void *)this);

	delete_area(fRegisterArea);
	delete_area(fErstArea);
	for (uint32 i = 0; i < fScratchpadCount; i++)
		delete_area(fScratchpadArea[i]);
	delete_area(fDcbaArea);

	if (fUseMSI && fPci != NULL) {
		fPci->disable_msi(fDevice);
		fPci->unconfigure_msi(fDevice);
	}

	delete fAllocator;
}


void
XHCI::_SwitchIntelPorts()
{
	if (fPci == NULL)
		return;
	TRACE("Looking for EHCI owned ports\n");
	uint32 ports = fPci->read_pci_config(fDevice, XHCI_INTEL_USB3PRM, 4);
	TRACE("Superspeed Ports: 0x%" B_PRIx32 "\n", ports);
	fPci->write_pci_config(fDevice, XHCI_INTEL_USB3_PSSEN, 4, ports);
	ports = fPci->read_pci_config(fDevice, XHCI_INTEL_USB3_PSSEN, 4);
	TRACE("Superspeed ports now under XHCI : 0x%" B_PRIx32 "\n", ports);
	ports = fPci->read_pci_config(fDevice, XHCI_INTEL_USB2PRM, 4);
	TRACE("USB 2.0 Ports : 0x%" B_PRIx32 "\n", ports);
	fPci->write_pci_config(fDevice, XHCI_INTEL_XUSB2PR, 4, ports);
	ports = fPci->read_pci_config(fDevice, XHCI_INTEL_XUSB2PR, 4);
	TRACE("USB 2.0 ports now under XHCI: 0x%" B_PRIx32 "\n", ports);
}


status_t
XHCI::Start()
{
	TRACE_ALWAYS("starting XHCI host controller\n");
	TRACE("usbcmd: 0x%08" B_PRIx32 "; usbsts: 0x%08" B_PRIx32 "\n",
		ReadOpReg(XHCI_CMD), ReadOpReg(XHCI_STS));

	if (WaitOpBits(XHCI_STS, STS_CNR, 0) != B_OK) {
		TRACE("Start() failed STS_CNR\n");
	}

	if ((ReadOpReg(XHCI_CMD) & CMD_RUN) != 0) {
		TRACE_ERROR("Start() warning, starting running XHCI controller!\n");
	}

	if ((ReadOpReg(XHCI_PAGESIZE) & (1 << 0)) == 0) {
		TRACE_ERROR("controller does not support 4K page size\n");
		return B_ERROR;
	}

	// read port count from capability register
	uint32 capabilities = ReadCapReg32(XHCI_HCSPARAMS1);
	fPortCount = HCS_MAX_PORTS(capabilities);
	if (fPortCount == 0) {
		TRACE_ERROR("invalid number of ports: %u\n", fPortCount);
		return B_ERROR;
	}

	fSlotCount = HCS_MAX_SLOTS(capabilities);
	if (fSlotCount > XHCI_MAX_DEVICES)
		fSlotCount = XHCI_MAX_DEVICES;
	WriteOpReg(XHCI_CONFIG, fSlotCount);

	// find out which protocol is used for each port
	uint8 portFound = 0;
	uint32 cparams = ReadCapReg32(XHCI_HCCPARAMS);
	uint32 eec = 0xffffffff;
	uint32 eecp = HCS0_XECP(cparams) << 2;
	for (; eecp != 0 && XECP_NEXT(eec) && portFound < fPortCount;
		eecp += XECP_NEXT(eec) << 2) {
		eec = ReadCapReg32(eecp);
		if (XECP_ID(eec) != XHCI_SUPPORTED_PROTOCOLS_CAPID)
			continue;
		if (XHCI_SUPPORTED_PROTOCOLS_0_MAJOR(eec) > 3)
			continue;
		uint32 temp = ReadCapReg32(eecp + 8);
		uint32 offset = XHCI_SUPPORTED_PROTOCOLS_1_OFFSET(temp);
		uint32 count = XHCI_SUPPORTED_PROTOCOLS_1_COUNT(temp);
		if (offset == 0 || count == 0)
			continue;
		offset--;
		for (uint32 i = offset; i < offset + count; i++) {
			if (XHCI_SUPPORTED_PROTOCOLS_0_MAJOR(eec) == 0x3)
				fPortSpeeds[i] = USB_SPEED_SUPERSPEED;
			else
				fPortSpeeds[i] = USB_SPEED_HIGHSPEED;

			TRACE("speed for port %" B_PRId32 " is %s\n", i,
				fPortSpeeds[i] == USB_SPEED_SUPERSPEED ? "super" : "high");
		}
		portFound += count;
	}

	uint32 params2 = ReadCapReg32(XHCI_HCSPARAMS2);
	fScratchpadCount = HCS_MAX_SC_BUFFERS(params2);
	if (fScratchpadCount > XHCI_MAX_SCRATCHPADS) {
		TRACE_ERROR("invalid number of scratchpads: %" B_PRIu32 "\n",
			fScratchpadCount);
		return B_ERROR;
	}

	uint32 params3 = ReadCapReg32(XHCI_HCSPARAMS3);
	fExitLatMax = HCS_U1_DEVICE_LATENCY(params3)
		+ HCS_U2_DEVICE_LATENCY(params3);

	// clear interrupts & disable device notifications
	WriteOpReg(XHCI_STS, ReadOpReg(XHCI_STS));
	WriteOpReg(XHCI_DNCTRL, 0);

	// allocate Device Context Base Address array
	phys_addr_t dmaAddress;
	fDcbaArea = fStack->AllocateArea((void **)&fDcba, &dmaAddress,
		sizeof(*fDcba), "DCBA Area", fDmaHighAddress);
	if (fDcbaArea < B_OK) {
		TRACE_ERROR("unable to create the DCBA area\n");
		return B_ERROR;
	}
	memset(fDcba, 0, sizeof(*fDcba));
	memset(fScratchpadArea, 0, sizeof(fScratchpadArea));
	memset(fScratchpad, 0, sizeof(fScratchpad));

	// setting the first address to the scratchpad array address
	fDcba->baseAddress[0] = dmaAddress
		+ offsetof(struct xhci_device_context_array, scratchpad);

	// fill up the scratchpad array with scratchpad pages
	for (uint32 i = 0; i < fScratchpadCount; i++) {
		phys_addr_t scratchDmaAddress;
		fScratchpadArea[i] = fStack->AllocateArea((void **)&fScratchpad[i],
			&scratchDmaAddress, B_PAGE_SIZE, "Scratchpad Area",
			fDmaHighAddress);
		if (fScratchpadArea[i] < B_OK) {
			TRACE_ERROR("unable to create the scratchpad area\n");
			return B_ERROR;
		}
		fDcba->scratchpad[i] = scratchDmaAddress;
	}

	TRACE("setting DCBAAP %" B_PRIxPHYSADDR "\n", dmaAddress);
	fDcbaPhys = dmaAddress;
	WriteOpReg(XHCI_DCBAAP_LO, (uint32)dmaAddress);
	WriteOpReg(XHCI_DCBAAP_HI, (uint32)(dmaAddress >> 32));

	// allocate Event Ring Segment Table
	uint8 *addr;
	fErstArea = fStack->AllocateArea((void **)&addr, &dmaAddress,
		(XHCI_MAX_COMMANDS + XHCI_MAX_EVENTS) * sizeof(xhci_trb)
		+ sizeof(xhci_erst_element),
		"USB XHCI ERST CMD_RING and EVENT_RING Area", fDmaHighAddress);

	if (fErstArea < B_OK) {
		TRACE_ERROR("unable to create the ERST AND RING area\n");
		delete_area(fDcbaArea);
		return B_ERROR;
	}
	fErst = (xhci_erst_element *)addr;
	memset(fErst, 0, (XHCI_MAX_COMMANDS + XHCI_MAX_EVENTS) * sizeof(xhci_trb)
		+ sizeof(xhci_erst_element));

	// fill with Event Ring Segment Base Address and Event Ring Segment Size
	fErst->rs_addr = dmaAddress + sizeof(xhci_erst_element);
	fErst->rs_size = XHCI_MAX_EVENTS;
	fErst->rsvdz = 0;

	addr += sizeof(xhci_erst_element);
	fEventRing = (xhci_trb *)addr;
	addr += XHCI_MAX_EVENTS * sizeof(xhci_trb);
	fCmdRing = (xhci_trb *)addr;

	TRACE("setting ERST size\n");
	WriteRunReg32(XHCI_ERSTSZ(0), XHCI_ERSTS_SET(1));

	TRACE("setting ERDP addr = 0x%" B_PRIx64 "\n", fErst->rs_addr);
	WriteRunReg32(XHCI_ERDP_LO(0), (uint32)fErst->rs_addr);
	WriteRunReg32(XHCI_ERDP_HI(0), (uint32)(fErst->rs_addr >> 32));

	TRACE("setting ERST base addr = 0x%" B_PRIxPHYSADDR "\n", dmaAddress);
	fErstPhys = dmaAddress;
	WriteRunReg32(XHCI_ERSTBA_LO(0), (uint32)dmaAddress);
	WriteRunReg32(XHCI_ERSTBA_HI(0), (uint32)(dmaAddress >> 32));

	dmaAddress += sizeof(xhci_erst_element) + XHCI_MAX_EVENTS
		* sizeof(xhci_trb);
	fCmdRingPhys = dmaAddress;

	// Make sure the Command Ring is stopped
	if ((ReadOpReg(XHCI_CRCR_LO) & CRCR_CRR) != 0) {
		TRACE_ALWAYS("Command Ring is running, send stop/cancel\n");
		WriteOpReg(XHCI_CRCR_LO, CRCR_CS);
		WriteOpReg(XHCI_CRCR_HI, 0);
		WriteOpReg(XHCI_CRCR_LO, CRCR_CA);
		WriteOpReg(XHCI_CRCR_HI, 0);
		snooze(1000);
		if ((ReadOpReg(XHCI_CRCR_LO) & CRCR_CRR) != 0) {
			TRACE_ERROR("Command Ring still running after stop/cancel\n");
		}
	}
	TRACE("setting CRCR addr = 0x%" B_PRIxPHYSADDR "\n", dmaAddress);
	WriteOpReg(XHCI_CRCR_LO, (uint32)dmaAddress | CRCR_RCS);
	WriteOpReg(XHCI_CRCR_HI, (uint32)(dmaAddress >> 32));
	// link trb
	fCmdRing[XHCI_MAX_COMMANDS - 1].address = dmaAddress;

	TRACE("setting interrupt rate\n");

	// Setting IMOD below 0x3F8 on Intel Lynx Point can cause IRQ lockups
	if (_IsIntelLynxPointOrSimilar()) {
		WriteRunReg32(XHCI_IMOD(0), 0x000003f8); // 4000 irq/s
	} else {
		WriteRunReg32(XHCI_IMOD(0), 0x000001f4); // 8000 irq/s
	}

	TRACE("enabling interrupt\n");
	WriteRunReg32(XHCI_IMAN(0), ReadRunReg32(XHCI_IMAN(0)) | IMAN_INTR_ENA);

	WriteOpReg(XHCI_CMD, CMD_RUN | CMD_INTE | CMD_HSEE);

	// wait for start up state
	if (WaitOpBits(XHCI_STS, STS_HCH, 0) != B_OK) {
		TRACE_ERROR("HCH start up timeout\n");
	}

	fRootHub = new(std::nothrow) XHCIRootHub(RootObject(), 1);
	if (!fRootHub) {
		TRACE_ERROR("no memory to allocate root hub\n");
		return B_NO_MEMORY;
	}

	if (fRootHub->InitCheck() < B_OK) {
		TRACE_ERROR("root hub failed init check\n");
		return fRootHub->InitCheck();
	}

	SetRootHub(fRootHub);

	fRootHub->RegisterNode(Node());

	TRACE_ALWAYS("successfully started the controller\n");

#ifdef TRACE_USB
	TRACE("No-Op test...\n");
	Noop();
#endif

	status_t status = BusManager::Start();
	if (status == B_OK && !fSleepRegistered) {
		if (device_manager_register_sleep_device("usb_xhci",
				_SuspendCallback, _ResumeCallback, this) == B_OK) {
			fSleepRegistered = true;
		}
	}
	return status;
}


bool
XHCI::_IsIntelPortSwitchController() const
{
	return _IsIntelLynxPointOrSimilar()
		|| (fPCIInfo->vendor_id == PCI_VENDOR_INTEL
			&& fPCIInfo->device_id == PCI_DEVICE_INTEL_WILDCAT_POINT_LP_XHCI);
}


bool
XHCI::_IsIntelLynxPointOrSimilar() const
{
	return fPCIInfo->vendor_id == PCI_VENDOR_INTEL
		&& (fPCIInfo->device_id == PCI_DEVICE_INTEL_PANTHER_POINT_XHCI
			|| fPCIInfo->device_id == PCI_DEVICE_INTEL_LYNX_POINT_XHCI
			|| fPCIInfo->device_id == PCI_DEVICE_INTEL_LYNX_POINT_LP_XHCI
			|| fPCIInfo->device_id == PCI_DEVICE_INTEL_BAYTRAIL_XHCI
			|| fPCIInfo->device_id == PCI_DEVICE_INTEL_WILDCAT_POINT_XHCI);
}


status_t
XHCI::_SuspendCallback(void* cookie, int32 state)
{
	return static_cast<XHCI*>(cookie)->Suspend(state);
}


status_t
XHCI::_ResumeCallback(void* cookie)
{
	return static_cast<XHCI*>(cookie)->Resume();
}


bool
XHCI::_OpsHasController(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	return self->fRegisters != NULL && self->fDcba != NULL
		&& self->fErst != NULL && atomic_get(&self->fGone) == 0;
}


bool
XHCI::_OpsBeginSuspend(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	MutexLocker locker(self->fSuspendLock);
	if (!_OpsHasController(self) || atomic_get(&self->fSuspended) != 0
		|| self->fSuspending) {
		return false;
	}
	self->fSuspending = true;
	return true;
}


int
XHCI::_OpsHalt(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	uint32 cmd = self->ReadOpReg(XHCI_CMD);
	self->fSavedCmd = cmd;
	cmd &= ~(CMD_RUN | CMD_INTE);
	self->WriteOpReg(XHCI_CMD, cmd);
	if (self->WaitOpBits(XHCI_STS, STS_HCH, STS_HCH, 100000) != B_OK) {
		dprintf("xhci: Suspend: controller did not halt\n");
		return -1;
	}
	return 0;
}


void
XHCI::_OpsDisableInterrupts(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	cpu_status status = disable_interrupts();
	acquire_spinlock(&self->fSpinlock);
	self->WriteRunReg32(XHCI_IMAN(0),
		self->ReadRunReg32(XHCI_IMAN(0)) & ~IMAN_INTR_ENA);
	self->WriteOpReg(XHCI_STS, self->ReadOpReg(XHCI_STS));
	release_spinlock(&self->fSpinlock);
	restore_interrupts(status);
}


void
XHCI::_OpsAbortSuspend(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	if (self->fSavedCmd != 0)
		self->WriteOpReg(XHCI_CMD, self->fSavedCmd);
	MutexLocker locker(self->fSuspendLock);
	self->fSuspending = false;
}


void
XHCI::_OpsCommitSuspend(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	MutexLocker locker(self->fSuspendLock);
	self->fSuspending = false;
	atomic_set(&self->fSuspended, 1);
}


bool
XHCI::_OpsBeginResume(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	MutexLocker locker(self->fSuspendLock);
	return atomic_get(&self->fSuspended) != 0;
}


int
XHCI::_OpsResetAndReprogram(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	if (self->ReadOpReg(XHCI_STS) == 0xffffffff) {
		dprintf("xhci: Resume: controller vanished (0xffffffff)\n");
		self->_ControllerGone();
		return -1;
	}

	if (self->_IsIntelPortSwitchController())
		self->_SwitchIntelPorts();

	MutexLocker recoveryLocker(self->fRecoveryCommandLock);
	MutexLocker eventLocker(self->fEventLock);
	if (!self->Lock()) {
		dprintf("xhci: Resume: unable to acquire bus lock\n");
		return -1;
	}

	if (self->ControllerReset() != B_OK) {
		dprintf("xhci: Resume: ControllerReset() failed\n");
		self->Unlock();
		return -1;
	}

	self->WriteOpReg(XHCI_STS, self->ReadOpReg(XHCI_STS));
	self->WriteOpReg(XHCI_DNCTRL, 0);
	self->WriteOpReg(XHCI_CONFIG, self->fSlotCount);

	// Reset ring software state while keeping scratchpad pointers intact.
	memset(self->fEventRing, 0, XHCI_MAX_EVENTS * sizeof(xhci_trb));
	memset(self->fCmdRing, 0, XHCI_MAX_COMMANDS * sizeof(xhci_trb));
	self->fCmdRing[XHCI_MAX_COMMANDS - 1].address = self->fCmdRingPhys;
	for (uint32 i = 1; i <= self->fSlotCount && i < XHCI_MAX_DEVICES + 1; i++)
		self->fDcba->baseAddress[i] = 0;

	self->fEventIdx = 0;
	self->fCmdIdx = 0;
	self->fEventCcs = 1;
	self->fCmdCcs = 1;
	self->fCmdAddr = 0;

	self->fErst->rs_addr = self->fErstPhys + sizeof(xhci_erst_element);
	self->fErst->rs_size = XHCI_MAX_EVENTS;
	self->fErst->rsvdz = 0;

	// Ensure ring/DCBA/ERST zeroing reaches memory before DMA starts.
	xhci_dma_write_barrier();

	self->WriteOpReg(XHCI_DCBAAP_LO, (uint32)self->fDcbaPhys);
	self->WriteOpReg(XHCI_DCBAAP_HI, (uint32)(self->fDcbaPhys >> 32));
	self->WriteRunReg32(XHCI_ERSTSZ(0), XHCI_ERSTS_SET(1));
	self->WriteRunReg32(XHCI_ERDP_LO(0), (uint32)self->fErst->rs_addr);
	self->WriteRunReg32(XHCI_ERDP_HI(0), (uint32)(self->fErst->rs_addr >> 32));
	self->WriteRunReg32(XHCI_ERSTBA_LO(0), (uint32)self->fErstPhys);
	self->WriteRunReg32(XHCI_ERSTBA_HI(0), (uint32)(self->fErstPhys >> 32));
	self->WriteOpReg(XHCI_CRCR_LO, (uint32)self->fCmdRingPhys | CRCR_RCS);
	self->WriteOpReg(XHCI_CRCR_HI, (uint32)(self->fCmdRingPhys >> 32));

	self->WriteRunReg32(XHCI_IMOD(0),
		self->_IsIntelLynxPointOrSimilar() ? 0x000003f8 : 0x000001f4);

	// Clear fSuspended under fSpinlock before enabling hardware IRQs so
	// level-triggered interrupts cannot storm while STS goes unacknowledged.
	cpu_status irqs = disable_interrupts();
	acquire_spinlock(&self->fSpinlock);
	atomic_set(&self->fSuspended, 0);
	self->WriteOpReg(XHCI_STS, self->ReadOpReg(XHCI_STS));
	self->WriteRunReg32(XHCI_IMAN(0),
		self->ReadRunReg32(XHCI_IMAN(0)) | IMAN_INTR_ENA);
	self->WriteOpReg(XHCI_CMD, CMD_RUN | CMD_INTE | CMD_HSEE);
	release_spinlock(&self->fSpinlock);
	restore_interrupts(irqs);

	if (self->WaitOpBits(XHCI_STS, STS_HCH, 0, 100000) != B_OK) {
		dprintf("xhci: Resume: HCH start up timeout\n");
		irqs = disable_interrupts();
		acquire_spinlock(&self->fSpinlock);
		self->WriteRunReg32(XHCI_IMAN(0),
			self->ReadRunReg32(XHCI_IMAN(0)) & ~IMAN_INTR_ENA);
		atomic_set(&self->fSuspended, 1);
		release_spinlock(&self->fSpinlock);
		restore_interrupts(irqs);
		self->Unlock();
		return -1;
	}

	self->Unlock();
	return 0;
}


void
XHCI::_OpsNotifyPorts(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	if (self->fRootHub != NULL) {
		for (uint8 i = 0; i < self->fPortCount; i++)
			self->fRootHub->RequestReenumerate(i);
		self->fStack->TriggerExplore();
	}
}


void
XHCI::_OpsFinishResume(void* cookie)
{
	XHCI* self = static_cast<XHCI*>(cookie);
	MutexLocker locker(self->fSuspendLock);
	atomic_set(&self->fSuspended, 0);
}


UsbHcSuspendOps
XHCI::_MakeSuspendOps()
{
	UsbHcSuspendOps ops = {
		this,
		_OpsHasController,
		_OpsBeginSuspend,
		_OpsHalt,
		_OpsDisableInterrupts,
		_OpsAbortSuspend,
		_OpsCommitSuspend,
		_OpsBeginResume,
		_OpsResetAndReprogram,
		_OpsNotifyPorts,
		_OpsFinishResume
	};
	return ops;
}


status_t
XHCI::Suspend(int32 /*state*/)
{
	UsbHcSuspendOps ops = _MakeSuspendOps();
	return usb_hc_suspend_sequence(&ops);
}


status_t
XHCI::Resume()
{
	UsbHcSuspendOps ops = _MakeSuspendOps();
	return usb_hc_resume_sequence(&ops);
}


status_t
XHCI::SubmitTransfer(Transfer *transfer)
{
	// short circuit the root hub
	if (transfer->TransferPipe()->DeviceAddress() == 1)
		return fRootHub->ProcessTransfer(this, transfer);

	if (atomic_get(&fGone) != 0 || atomic_get(&fSuspended) != 0)
		return B_DEV_NOT_READY;

	TRACE("SubmitTransfer(%p)\n", transfer);
	Pipe *pipe = transfer->TransferPipe();
	if ((pipe->Type() & USB_OBJECT_CONTROL_PIPE) != 0)
		return SubmitControlRequest(transfer);
	return SubmitNormalRequest(transfer);
}


status_t
XHCI::SubmitControlRequest(Transfer *transfer)
{
	Pipe *pipe = transfer->TransferPipe();
	usb_request_data *requestData = transfer->RequestData();
	bool directionIn = (requestData->RequestType & USB_REQTYPE_DEVICE_IN) != 0;

	TRACE("SubmitControlRequest() length %d\n", requestData->Length);

	xhci_endpoint *endpoint = (xhci_endpoint *)pipe->ControllerCookie();
	if (endpoint == NULL) {
		TRACE_ERROR("control pipe has no endpoint!\n");
		return B_BAD_VALUE;
	}
	if (endpoint->device == NULL) {
		panic("endpoint is not initialized!");
		return B_NO_INIT;
	}

	if (transfer->IsPhysical()) {
		// We don't handle this case.
		return B_NOT_SUPPORTED;
	}

	status_t status = transfer->InitKernelAccess();
	if (status != B_OK)
		return status;

	xhci_td *descriptor = CreateDescriptor(3, 1, requestData->Length);
	if (descriptor == NULL)
		return B_NO_MEMORY;
	descriptor->transfer = transfer;

	// Setup Stage
	uint8 index = 0;
	memcpy(&descriptor->trbs[index].address, requestData,
		sizeof(usb_request_data));
	descriptor->trbs[index].status = TRB_2_IRQ(0) | TRB_2_BYTES(8);
	descriptor->trbs[index].flags
		= TRB_3_TYPE(TRB_TYPE_SETUP_STAGE) | TRB_3_IDT_BIT | TRB_3_CYCLE_BIT;
	if (requestData->Length > 0) {
		descriptor->trbs[index].flags |=
			directionIn ? TRB_3_TRT_IN : TRB_3_TRT_OUT;
	}

	index++;

	// Data Stage (if any)
	if (requestData->Length > 0) {
		descriptor->trbs[index].address = descriptor->buffer_addrs[0];
		descriptor->trbs[index].status = TRB_2_IRQ(0)
			| TRB_2_BYTES(requestData->Length)
			| TRB_2_TD_SIZE(0);
		descriptor->trbs[index].flags = TRB_3_TYPE(TRB_TYPE_DATA_STAGE)
			| (directionIn ? TRB_3_DIR_IN : 0)
			| TRB_3_CYCLE_BIT;

		if (!directionIn) {
			transfer->PrepareKernelAccess();
			memcpy(descriptor->buffers[0],
				(uint8 *)transfer->Vector()[0].base, requestData->Length);
		}

		index++;
	}

	// Status Stage
	descriptor->trbs[index].address = 0;
	descriptor->trbs[index].status = TRB_2_IRQ(0);
	descriptor->trbs[index].flags = TRB_3_TYPE(TRB_TYPE_STATUS_STAGE)
			| TRB_3_CHAIN_BIT | TRB_3_ENT_BIT | TRB_3_CYCLE_BIT;
		// The CHAIN bit must be set when using an Event Data TRB
		// (XHCI 1.2 § 6.4.1.2.3 Table 6-31 p472).

	// Status Stage is an OUT transfer when the device is sending data
	// (XHCI 1.2 § 4.11.2.2 Table 4-7 p213), otherwise set the IN bit.
	if (requestData->Length == 0 || !directionIn)
		descriptor->trbs[index].flags |= TRB_3_DIR_IN;

	descriptor->trb_used = index + 1;

	status = _LinkDescriptorForPipe(descriptor, endpoint);
	if (status != B_OK) {
		FreeDescriptor(descriptor);
		return status;
	}

	return B_OK;
}


status_t
XHCI::SubmitNormalRequest(Transfer *transfer)
{
	// FragmentLength() walks every vector; the fragment does not change
	// while the TD is built, so read it once.
	const generic_size_t fragmentLength = transfer->FragmentLength();
	TRACE("SubmitNormalRequest() length %" B_PRIuSIZE "\n", fragmentLength);

	Pipe *pipe = transfer->TransferPipe();
	usb_isochronous_data *isochronousData = transfer->IsochronousData();
	bool directionIn = (pipe->Direction() == Pipe::In);

	xhci_endpoint *endpoint = (xhci_endpoint *)pipe->ControllerCookie();
	if (endpoint == NULL) {
		TRACE_ERROR("pipe has no endpoint!\n");
		return B_BAD_VALUE;
	}
	if (endpoint->device == NULL) {
		panic("endpoint is not initialized!");
		return B_NO_INIT;
	}
	if (isochronousData != NULL && transfer->IsPhysical())
		return B_NOT_SUPPORTED;

	status_t status = transfer->InitKernelAccess();
	if (status != B_OK)
		return status;

	// TRBs within a TD must be "grouped" into TD Fragments, which mostly means
	// that a max_burst_payload boundary cannot be crossed within a TRB, but
	// only between TRBs. More than one TRB can be in a TD Fragment, but we keep
	// things simple by setting trbSize to the MBP. (XHCI 1.2 § 4.11.7.1 p235.)
	size_t trbSize = endpoint->max_burst_payload;

	if (isochronousData != NULL) {
		if (isochronousData->packet_count == 0)
			return B_BAD_VALUE;

		// Each isochronous packet is a separate TD and may be shorter than the
		// endpoint's max_burst_payload or max packet size. It may also be
		// longer than one packet, up to the max_burst_payload the endpoint
		// context was configured with: a high speed endpoint moves up to
		// three packets in a microframe.
		trbSize = 0;
		size_t totalLength = 0;
		for (uint32 i = 0; i < isochronousData->packet_count; i++) {
			size_t packetLength = isochronousData->packet_descriptors[i].request_length;
			if (packetLength == 0 || packetLength > endpoint->max_burst_payload)
				return B_BAD_VALUE;

			totalLength += packetLength;
			trbSize = max_c(trbSize, packetLength);
		}
		if (totalLength != fragmentLength)
			return B_BAD_VALUE;
	}

	// Now that we know trbSize, compute the count.
	int32 trbCount;
	if (isochronousData != NULL)
		trbCount = isochronousData->packet_count;
	else
		trbCount = (fragmentLength + trbSize - 1) / trbSize;

	generic_io_vec* transferVec = transfer->Vector();
	generic_size_t transferVecOffset = 0;
	if (transfer->IsPhysical()) {
		trbSize = 0;
		trbCount = 0;
		const generic_addr_t dmaLimit
			= fDmaHighAddress != 0 ? fDmaHighAddress : UINT32_MAX;

		// Only this fragment goes into the TD (USB_MAX_FRAGMENT_SIZE caps
		// it; FinishTransfers() submits the rest). Vectors already consumed
		// by AdvanceByFragment() are left with length 0 and must be skipped.
		// Count exactly the TRBs the loop below will build.
		generic_size_t left = fragmentLength;
		for (size_t i = 0; i < transfer->VectorCount() && left > 0; i++) {
			// There's an XHCI context parameter to indicate if the controller is
			// 64-bit capable, but for consistency we require 32-bit DMA, and
			// the platform may restrict it further (_DMA). The caller has to
			// bounce anything outside (usb_disk's DMAResource does).
			if ((transferVec[i].base + transferVec[i].length) > dmaLimit)
				return B_BAD_VALUE;

			generic_size_t offset = 0;
			while (offset < transferVec[i].length && left > 0) {
				generic_size_t length = xhci_physical_trb_length(
					transferVec[i].base + offset,
					fragmentLength - left,
					transferVec[i].length - offset, left,
					endpoint->max_burst_payload);
				offset += length;
				left -= length;
				trbCount++;
			}
		}
		if (trbCount == 0)
			return B_BAD_VALUE;
	}

	// Isochronous packets may differ in size, but WriteDescriptor() and
	// ReadDescriptor() fill the TD's buffers linearly at a fixed stride. With
	// one buffer per packet, every packet shorter than trbSize would leave a
	// gap that the stride skips over, shifting all later packets' data. So
	// give an isochronous transfer one contiguous buffer instead, and point
	// each packet's TRB into it at its cumulative offset.
	xhci_td* td;
	if (isochronousData != NULL)
		td = CreateDescriptor(trbCount, 1, fragmentLength);
	else
		td = CreateDescriptor(trbCount, trbCount, trbSize);
	if (td == NULL)
		return B_NO_MEMORY;

	// Normal Stage
	const size_t maxPacketSize = pipe->MaxPacketSize();
	size_t remaining = fragmentLength;
	size_t isochronousOffset = 0;
	for (int32 i = 0; i < trbCount; i++) {
		phys_addr_t address;
		generic_size_t trbLength;
		if (!transfer->IsPhysical()) {
			if (isochronousData != NULL) {
				address = td->buffer_addrs[0] + isochronousOffset;
				trbLength = isochronousData->packet_descriptors[i].request_length;
				isochronousOffset += trbLength;
			} else {
				address = td->buffer_addrs[i];
				trbLength = (remaining < trbSize) ? remaining : trbSize;
			}
		} else {
			while (transferVec->length == 0)
				transferVec++;
			address = transferVec->base + transferVecOffset;
			trbLength = xhci_physical_trb_length(address,
				fragmentLength - remaining,
				transferVec->length - transferVecOffset, remaining,
				endpoint->max_burst_payload);

			transferVecOffset += trbLength;
			if (transferVecOffset == transferVec->length) {
				transferVec++;
				transferVecOffset = 0;
			}
		}

		remaining -= trbLength;

		// The "TD Size" field of a transfer TRB indicates the number of
		// remaining maximum-size *packets* in this TD, *not* including the
		// packets in the current TRB, and capped at 31 if there are more
		// than 31 packets remaining in the TD. (XHCI 1.2 § 4.11.2.4 p218.)
		int32 tdSize = 0;
		if (isochronousData == NULL) {
			tdSize = (remaining + maxPacketSize - 1) / maxPacketSize;
			if (tdSize > 31)
				tdSize = 31;
		}

		td->trbs[i].address = address;
		td->trbs[i].status = TRB_2_IRQ(0)
			| TRB_2_BYTES(trbLength)
			| TRB_2_TD_SIZE(tdSize);
		td->trbs[i].flags = TRB_3_TYPE(TRB_TYPE_NORMAL)
			| TRB_3_CYCLE_BIT | TRB_3_CHAIN_BIT;

		td->trb_used++;
	}

	// Isochronous-specific.
	if (isochronousData != NULL) {
		// This is an isochronous transfer; it should have one TD per packet.
		for (uint32 i = 0; i < isochronousData->packet_count; i++) {
			td->trbs[i].flags &= ~(TRB_3_TYPE(TRB_TYPE_NORMAL));
			td->trbs[i].flags |= TRB_3_TYPE(TRB_TYPE_ISOCH);

			if (i != (isochronousData->packet_count - 1)) {
				// For all but the last TD, generate events (but not interrupts) on short packets.
				// (The last TD uses the regular Event Data TRB.)
				td->trbs[i].flags |= TRB_3_ISP_BIT | TRB_3_BEI_BIT;
				td->trbs[i].flags &= ~TRB_3_CHAIN_BIT;
			}
		}

		// Tell the controller how many packets and bursts this interval's
		// TRB moves, otherwise it takes it for a single packet and a camera
		// that sends two or three per microframe gets errors.
		const uint32 packetSize = xhci_isochronous_packet_size(maxPacketSize);
		const uint32 burstPackets = packetSize != 0
			? endpoint->max_burst_payload / packetSize : 1;
		for (uint32 i = 0; i < isochronousData->packet_count; i++) {
			uint32 burstCount, lastBurstPackets;
			xhci_isochronous_burst(TRB_2_BYTES_GET(td->trbs[i].status),
				packetSize, burstPackets, &burstCount, &lastBurstPackets);
			td->trbs[i].flags |= TRB_3_TBC(burstCount)
				| TRB_3_TLBPC(lastBurstPackets);
		}

		// TODO: Mult of SuperSpeed Plus endpoints is not handled.

		// Determine the (starting) frame number: if ISO_ASAP is set,
		// we are queueing this "right away", and so want to reset
		// the starting_frame_number. Otherwise we use the passed one.
		uint32 frame;
		if ((isochronousData->flags & USB_ISO_ASAP) != 0
				|| isochronousData->starting_frame_number == NULL) {
			// All reads from the microframe index register must be
			// incremented by 1. (XHCI 1.2 § 4.14.2.1.4 p265.)
			frame = (ReadRunReg32(XHCI_MFINDEX) + 1) >> 3;
			for (uint32 i = 0; i < isochronousData->packet_count; i++)
				td->trbs[i].flags |= TRB_3_ISO_SIA_BIT;
		} else {
			// TODO: We likely to apply FRIDs to each TD. (XHCI 1.2 § 4.11.2.5 p219.)
			/*	Never queue into a frame the controller has passed.

				This used to take the caller's starting frame as given.
				usb_audio chains full-speed transfers on explicit frames
				(fNextStartFrame = fStartingFrame + fPacketsPerBuffer), so if
				one re-queue arrives after its frame has gone by, this TD's
				Frame ID is in the past, and the write-back below hands
				usb_audio that same frame to chain the NEXT transfer from:
				the stream can never catch up. OHCI had the same gap, where it
				was measured: 10 errored transfers, a parked stream, a stale
				time source, and the mixer stopped in debugger(). uhci.cpp has
				always had this guard. Found by code reading; not yet
				reproduced on xHCI.

				Fall back to a frame safely ahead of the controller and write
				that back, so the chain carries on from it. "Safely ahead"
				must clear the Isochronous Scheduling Threshold (HCSPARAMS2
				bits 3:0; bit 3 set = whole frames, else microframes, so round
				up to one frame). Frame IDs are 11 bits, so a frame more than
				half the space "ahead" is really behind. A fallback breaks
				stream continuity (a gap of a few ms, audible), so it is
				logged -- rate-limited, since this runs in the re-queue path
				from the completion callback. */
			frame = *isochronousData->starting_frame_number;
			uint32 ist = ReadCapReg32(XHCI_HCSPARAMS2) & 0xf;
			uint32 istFrames = (ist & 0x8) != 0 ? (ist & 0x7) : 1;
			uint32 hcFrame = ((ReadRunReg32(XHCI_MFINDEX) + 1) >> 3) & 0x7ff;
			uint32 ahead = (frame - hcFrame) & 0x7ff;
			if (ahead <= istFrames || ahead > 0x400) {
				static int32 sChainFallbacks = 0;
				static bigtime_t sChainFallbackLastLog = 0;
				int32 count = atomic_add(&sChainFallbacks, 1) + 1;
				bigtime_t now = system_time();
				if (now - sChainFallbackLastLog >= 10000000) {
					sChainFallbackLastLog = now;
					dprintf("xhci: iso chain fallback #%" B_PRId32 " (requested"
						" frame %" B_PRIu32 ", hc frame %" B_PRIu32 ", ahead %"
						B_PRIu32 ", ist %#" B_PRIx32 ")\n", count, frame & 0x7ff,
						hcFrame, ahead, ist);
				}
				uint32 margin = istFrames + 2;
				if (margin < 5)
					margin = 5;
				frame = (hcFrame + margin) & 0x7ff;
			}
			td->trbs[0].flags |= TRB_3_FRID(frame);
		}
		if (isochronousData->starting_frame_number != NULL)
			*isochronousData->starting_frame_number = frame;
	}

	// Set the ENT (Evaluate Next TRB) bit, so that the HC will not switch
	// contexts before evaluating the Link TRB that _LinkDescriptorForPipe
	// will insert, as otherwise there would be a race between us freeing
	// and unlinking the descriptor, and the controller evaluating the Link TRB
	// and thus getting back onto the main ring and executing the Event Data
	// TRB that generates the interrupt for this transfer.
	//
	// Note that we *do not* unset the CHAIN bit in this TRB, thus including
	// the Link TRB in this TD formally, which is required when using the
	// ENT bit. (XHCI 1.2 § 4.12.3 p250.)
	td->trbs[td->trb_used - 1].flags |= TRB_3_ENT_BIT;

	if (!directionIn && !transfer->IsPhysical()) {
		TRACE("copying out iov count %ld\n", transfer->VectorCount());
		status_t status = transfer->PrepareKernelAccess();
		if (status != B_OK) {
			FreeDescriptor(td);
			return status;
		}
		WriteDescriptor(td, transfer->Vector(),
			transfer->VectorCount(), transfer->IsPhysical());
	}

	if (transfer->IsPhysical())
		xhci_sync_physical_vectors(transfer->Vector(), transfer->VectorCount());

	td->transfer = transfer;
	status = _LinkDescriptorForPipe(td, endpoint);
	if (status != B_OK) {
		FreeDescriptor(td);
		return status;
	}

	return B_OK;
}


/*!	Takes the transfers from the TDs of an endpoint, whose lock must be held.
	The caller finishes them once it has released the lock.
*/
static void
take_transfers(xhci_endpoint* endpoint, Transfer** transfers, int32& count)
{
	for (xhci_td* td = endpoint->td_list.Head(); td != NULL;
			td = endpoint->td_list.GetNext(td)) {
		if (td->transfer == NULL)
			continue;

		transfers[count++] = td->transfer;
		td->transfer = NULL;
	}
}


/*!	Empties the ring of a stopped endpoint, whose lock must be held. */
static void
clear_ring(xhci_endpoint* endpoint)
{
	memset(endpoint->trbs, 0, sizeof(xhci_trb) * XHCI_ENDPOINT_RING_SIZE);
	endpoint->used = 0;
	endpoint->next = 0;
}


status_t
XHCI::CancelQueuedTransfers(Pipe *pipe, bool force)
{
	xhci_endpoint* endpoint = (xhci_endpoint*)pipe->ControllerCookie();
	if (endpoint == NULL || endpoint->trbs == NULL) {
		// Someone's de-allocated this pipe or endpoint in the meantime.
		// (Possibly AllocateDevice failed, and we were the temporary pipe.)
		return B_NO_INIT;
	}

#ifndef TRACE_USB
	if (force)
#endif
	{
		TRACE_ALWAYS("cancel queued transfers (%" B_PRId8 ") for pipe %p (%d)\n",
			endpoint->used, pipe, pipe->EndpointAddress());
	}

	// The finisher thread may be recovering this endpoint from a halt.
	MutexLocker resyncLocker(endpoint->resyncLock);
	MutexLocker endpointLocker(endpoint->lock);

	// A doorbell would start the endpoint again before its ring is reset.
	endpoint->resyncing = true;

	// Calling the callbacks while holding the endpoint lock could potentially
	// cause deadlocks, so we instead store them in a pointer array. We need
	// to do this separately from freeing the TDs, for in the case we fail
	// to stop the endpoint, we cancel the transfers but do not free the TDs.
	// Twice as many as fit on the ring: it is emptied, and may be filled again
	// before the dequeue pointer is set.
	Transfer* transfers[XHCI_MAX_TRANSFERS * 2];
	int32 transfersCount = 0;
	take_transfers(endpoint, transfers, transfersCount);

	// It is possible that while waiting for the stop-endpoint command to
	// complete, one of the queued transfers posts a completion event, so in
	// order to avoid a deadlock, we must unlock the endpoint.
	endpointLocker.Unlock();
	status_t status = StopEndpoint(false, endpoint);
	if (status != B_OK && status != B_DEV_STALLED) {
		// It is possible that the endpoint was stopped by the controller at the
		// same time our STOP command was in progress, causing a "Context State"
		// error. In that case, try again; if the endpoint is already stopped,
		// StopEndpoint will notice this. (XHCI 1.2 § 4.6.9 p137.)
		status = StopEndpoint(false, endpoint);
	}
	if (status == B_DEV_STALLED) {
		// Only exit from a Halted state is a RESET. (XHCI 1.2 § 4.8.3 p163.)
		TRACE_ERROR("cancel queued transfers: halted endpoint, reset!\n");
		status = ResetEndpoint(false, endpoint);
	}
	endpointLocker.Lock();

	// Remove all TDs from the endpoint.
	DoublyLinkedList<xhci_td> tdList;
	tdList.TakeFrom(&endpoint->td_list);

	if (status == B_OK) {
		clear_ring(endpoint);

		// Set dequeue pointer location to the beginning of the ring. The event
		// thread takes the endpoint's lock for each transfer event, and could
		// not get to the completion of the command if we held it here.
		endpointLocker.Unlock();
		status = _SetEndpointDequeue(endpoint, endpoint->trb_addr);
		endpointLocker.Lock();
		if (status != B_OK) {
			// The dequeue pointer may still be in one of the TDs freed below,
			// so what was linked in the meantime cannot be started.
			take_transfers(endpoint, transfers, transfersCount);
			tdList.TakeFrom(&endpoint->td_list);
			clear_ring(endpoint);
		}

		// We don't need to do anything else to restart the ring, as it will resume
		// operation as normal upon the next doorbell. (XHCI 1.2 § 4.6.9 p136.)
	} else if (atomic_get(&fGone) != 0) {
		// The controller has left the bus and will not touch the ring again:
		// the TDs are freed below.
	} else {
		// We couldn't stop the endpoint. Most likely the device has been
		// removed and the endpoint was stopped by the hardware, or is
		// for some reason busy and cannot be stopped.
		TRACE_ERROR("cancel queued transfers: could not stop endpoint: %s!\n",
			strerror(status));

		// Instead of freeing the TDs, we want to leave them in the endpoint
		// so that when/if the hardware returns, they can be properly unlinked,
		// as otherwise the endpoint could get "stuck" by having the "used"
		// slowly accumulate due to "dead" transfers.
		endpoint->td_list.TakeFrom(&tdList);
	}

	endpoint->resyncing = false;
	if (!endpoint->td_list.IsEmpty()
		&& endpoint->td_list.Tail()->transfer != NULL) {
		// linked while the lock was dropped for the commands
		Ring(endpoint->device->slot, endpoint->id + 1);
	}

	endpointLocker.Unlock();
	resyncLocker.Unlock();

	for (int32 i = 0; i < transfersCount; i++) {
		// If the transfer is canceled by force, the one causing the
		// cancel is possibly not the one who initiated the transfer
		// and the callback is likely not safe anymore.
		if (!force)
			transfers[i]->Finished(B_CANCELED, 0);

		delete transfers[i];
	}

	xhci_td* td;
	while ((td = tdList.RemoveHead()) != NULL) {
		// A TD linked while the endpoint was being stopped still has its
		// transfer (it isn't in transfers[]). Nothing else will finish it once
		// its TD is gone, so cancel it like the others.
		if (td->transfer != NULL) {
			if (!force)
				td->transfer->Finished(B_CANCELED, 0);
			delete td->transfer;
			td->transfer = NULL;
		}
		FreeDescriptor(td);
	}

	return B_OK;
}


status_t
XHCI::StartDebugTransfer(Transfer *transfer)
{
	Pipe *pipe = transfer->TransferPipe();
	xhci_endpoint *endpoint = (xhci_endpoint *)pipe->ControllerCookie();
	if (endpoint == NULL)
		return B_BAD_VALUE;

	// Check all locks that we are going to hit when running transfers.
	if (mutex_trylock(&endpoint->lock) != B_OK)
		return B_WOULD_BLOCK;
	if (endpoint->resyncing) {
		// The interrupted thread is the one that would start the transfer.
		mutex_unlock(&endpoint->lock);
		return B_WOULD_BLOCK;
	}
	if (mutex_trylock(&fFinishedLock) != B_OK) {
		mutex_unlock(&endpoint->lock);
		return B_WOULD_BLOCK;
	}
	if (mutex_trylock(&fEventLock) != B_OK) {
		mutex_unlock(&endpoint->lock);
		mutex_unlock(&fFinishedLock);
		return B_WOULD_BLOCK;
	}
	mutex_unlock(&endpoint->lock);
	mutex_unlock(&fFinishedLock);
	mutex_unlock(&fEventLock);

	status_t status = SubmitTransfer(transfer);
	if (status != B_OK)
		return status;

	// The endpoint's last TD is the TD of the just-submitted transfer.
	// Just like EHCI, abuse the callback cookie to hold the TD pointer.
	transfer->SetCallback(NULL, endpoint->td_list.Last());

	return B_OK;
}


status_t
XHCI::CheckDebugTransfer(Transfer *transfer)
{
	xhci_td *transfer_td = (xhci_td *)transfer->CallbackCookie();
	if (transfer_td == NULL)
		return B_NO_INIT;

	// Process events once, and then look for it in the finished list.
	ProcessEvents();
	for (xhci_td *td = fFinishedList.Head(); td != NULL; td = fFinishedList.GetNext(td)) {
		if (td != transfer_td)
			continue;

		// We've found it!
		fFinishedList.Remove(td);

		bool directionIn = (transfer->TransferPipe()->Direction() != Pipe::Out);
		status_t status = (td->trb_completion_code == COMP_SUCCESS
			|| td->trb_completion_code == COMP_SHORT_PACKET) ? B_OK : B_ERROR;

		if (status == B_OK && directionIn && !transfer->IsPhysical()) {
			ReadDescriptor(td, transfer->Vector(), transfer->VectorCount(),
				transfer->IsPhysical());
		}

		FreeDescriptor(td);
		transfer->SetCallback(NULL, NULL);
		return status;
	}

	// We didn't find it.
	spin(75);
	return B_DEV_PENDING;
}


void
XHCI::CancelDebugTransfer(Transfer *transfer)
{
	while (CheckDebugTransfer(transfer) == B_DEV_PENDING)
		spin(100);
}


status_t
XHCI::NotifyPipeChange(Pipe *pipe, usb_change change)
{
	TRACE("pipe change %d for pipe %p (%d)\n", change, pipe,
		pipe->EndpointAddress());

	switch (change) {
	case USB_CHANGE_CREATED:
		return _InsertEndpointForPipe(pipe);
	case USB_CHANGE_DESTROYED:
		return _RemoveEndpointForPipe(pipe);

	case USB_CHANGE_PIPE_POLICY_CHANGED:
		// We don't care about these, at least for now.
		return B_OK;
	}

	TRACE_ERROR("unknown pipe change!\n");
	return B_UNSUPPORTED;
}


/*!	Chunks of memory shared with the controller: from our own allocator if
	the controller's DMA window is restricted, otherwise from the stack's.
*/
status_t
XHCI::_AllocateChunk(void** logicalAddress, phys_addr_t* physicalAddress,
	size_t size)
{
	if (fAllocator != NULL)
		return fAllocator->Allocate(size, logicalAddress, physicalAddress);
	return fStack->AllocateChunk(logicalAddress, physicalAddress, size);
}


status_t
XHCI::_FreeChunk(void* logicalAddress, phys_addr_t physicalAddress,
	size_t size)
{
	if (fAllocator != NULL)
		return fAllocator->Deallocate(size, logicalAddress, physicalAddress);
	return fStack->FreeChunk(logicalAddress, physicalAddress, size);
}


xhci_td *
XHCI::CreateDescriptor(uint32 trbCount, uint32 bufferCount, size_t bufferSize)
{
	const bool inKDL = debug_debugger_running();

	xhci_td *result;
	if (!inKDL) {
		result = (xhci_td*)calloc(1, sizeof(xhci_td));
	} else {
		// Just use the physical memory allocator while in KDL; it's less
		// secure than using the regular heap, but it's easier to deal with.
		phys_addr_t dummy;
		_AllocateChunk((void **)&result, &dummy, sizeof(xhci_td));
	}

	if (result == NULL) {
		TRACE_ERROR("failed to allocate a transfer descriptor\n");
		return NULL;
	}

	// We always allocate 1 more TRB than requested, so that
	// _LinkDescriptorForPipe() has room to insert a link TRB.
	trbCount++;
	if (_AllocateChunk((void **)&result->trbs, &result->trb_addr,
			((trbCount + fTrbPad) * sizeof(xhci_trb))) < B_OK) {
		TRACE_ERROR("failed to allocate TRBs\n");
		FreeDescriptor(result);
		return NULL;
	}
	memset(result->trbs, 0,
		(trbCount + fTrbPad) * sizeof(xhci_trb));
	result->trb_count = trbCount;
	result->trb_used = 0;

	if (bufferSize > 0) {
		// Due to how the USB stack allocates physical memory, we can't just
		// request one large chunk the size of the transfer, and so instead we
		// create a series of buffers as requested by our caller.

		// We store the buffer pointers and addresses in one memory block.
		if (!inKDL) {
			result->buffers = (void**)calloc(bufferCount,
				(sizeof(void*) + sizeof(phys_addr_t)));
		} else {
			phys_addr_t dummy;
			_AllocateChunk((void **)&result->buffers, &dummy,
				bufferCount * (sizeof(void*) + sizeof(phys_addr_t)));
		}
		if (result->buffers == NULL) {
			TRACE_ERROR("unable to allocate space for buffer infos\n");
			FreeDescriptor(result);
			return NULL;
		}
		result->buffer_addrs = (phys_addr_t*)&result->buffers[bufferCount];
		result->buffer_size = bufferSize;
		result->buffer_count = bufferCount;

		// Optimization: If the requested total size of all buffers is less
		// than 32*B_PAGE_SIZE (the maximum size that the physical memory
		// allocator can handle), we allocate only one buffer and segment it.
		size_t totalSize = bufferSize * bufferCount;
		if (totalSize < (32 * B_PAGE_SIZE)) {
			if (_AllocateChunk(&result->buffers[0],
					&result->buffer_addrs[0], totalSize) < B_OK) {
				TRACE_ERROR("unable to allocate space for large buffer (size %ld)\n",
					totalSize);
				FreeDescriptor(result);
				return NULL;
			}
			for (uint32 i = 1; i < bufferCount; i++) {
				result->buffers[i] = (void*)((addr_t)(result->buffers[i - 1])
					+ bufferSize);
				result->buffer_addrs[i] = result->buffer_addrs[i - 1]
					+ bufferSize;
			}
		} else {
			// Otherwise, we allocate each buffer individually.
			for (uint32 i = 0; i < bufferCount; i++) {
				if (_AllocateChunk(&result->buffers[i],
						&result->buffer_addrs[i], bufferSize) < B_OK) {
					TRACE_ERROR("unable to allocate space for a buffer (size "
						"%" B_PRIuSIZE ", count %" B_PRIu32 ")\n",
						bufferSize, bufferCount);
					FreeDescriptor(result);
					return NULL;
				}
			}
		}
	} else {
		result->buffers = NULL;
		result->buffer_addrs = NULL;
	}

	// Initialize all other fields.
	result->transfer = NULL;
	result->trb_completion_code = 0;
	result->trb_left = 0;

	TRACE("CreateDescriptor allocated %p, buffer_size %ld, buffer_count %" B_PRIu32 "\n",
		result, result->buffer_size, result->buffer_count);

	return result;
}


void
XHCI::FreeDescriptor(xhci_td *descriptor)
{
	if (descriptor == NULL)
		return;

	const bool inKDL = debug_debugger_running();

	if (descriptor->trbs != NULL) {
		_FreeChunk(descriptor->trbs, descriptor->trb_addr,
			((descriptor->trb_count + fTrbPad)
				* sizeof(xhci_trb)));
	}
	if (descriptor->buffers != NULL) {
		size_t totalSize = descriptor->buffer_size * descriptor->buffer_count;
		if (totalSize < (32 * B_PAGE_SIZE)) {
			// This was allocated as one contiguous buffer.
			_FreeChunk(descriptor->buffers[0], descriptor->buffer_addrs[0],
				totalSize);
		} else {
			for (uint32 i = 0; i < descriptor->buffer_count; i++) {
				if (descriptor->buffers[i] == NULL)
					continue;
				_FreeChunk(descriptor->buffers[i], descriptor->buffer_addrs[i],
					descriptor->buffer_size);
			}
		}

		if (!inKDL) {
			free(descriptor->buffers);
		} else {
			_FreeChunk(descriptor->buffers, 0,
				descriptor->buffer_count * (sizeof(void*) + sizeof(phys_addr_t)));
		}
	}

	if (!inKDL)
		free(descriptor);
	else
		_FreeChunk(descriptor, 0, sizeof(xhci_td));
}


size_t
XHCI::WriteDescriptor(xhci_td *descriptor, generic_io_vec *vector, size_t vectorCount, bool physical)
{
	size_t written = 0;

	size_t bufIdx = 0, bufUsed = 0;
	for (size_t vecIdx = 0; vecIdx < vectorCount; vecIdx++) {
		size_t length = vector[vecIdx].length;

		while (length > 0 && bufIdx < descriptor->buffer_count) {
			size_t toCopy = min_c(length, descriptor->buffer_size - bufUsed);
			status_t status = generic_memcpy(
				(generic_addr_t)descriptor->buffers[bufIdx] + bufUsed, false,
				vector[vecIdx].base + (vector[vecIdx].length - length), physical,
				toCopy);
			ASSERT_ALWAYS(status == B_OK);

			written += toCopy;
			bufUsed += toCopy;
			length -= toCopy;
			if (bufUsed == descriptor->buffer_size) {
				bufIdx++;
				bufUsed = 0;
			}
		}
	}

	TRACE("wrote descriptor (%" B_PRIuSIZE " bytes)\n", written);
	return written;
}


size_t
XHCI::ReadDescriptor(xhci_td *descriptor, generic_io_vec *vector, size_t vectorCount, bool physical)
{
	size_t read = 0;

	size_t bufIdx = 0, bufUsed = 0;
	for (size_t vecIdx = 0; vecIdx < vectorCount; vecIdx++) {
		size_t length = vector[vecIdx].length;

		while (length > 0 && bufIdx < descriptor->buffer_count) {
			size_t toCopy = min_c(length, descriptor->buffer_size - bufUsed);
			status_t status = generic_memcpy(
				vector[vecIdx].base + (vector[vecIdx].length - length), physical,
				(generic_addr_t)descriptor->buffers[bufIdx] + bufUsed, false, toCopy);
			ASSERT_ALWAYS(status == B_OK);

			read += toCopy;
			bufUsed += toCopy;
			length -= toCopy;
			if (bufUsed == descriptor->buffer_size) {
				bufIdx++;
				bufUsed = 0;
			}
		}
	}

	TRACE("read descriptor (%" B_PRIuSIZE " bytes)\n", read);
	return read;
}


Device *
XHCI::AllocateDevice(Hub *parent, int8 hubAddress, uint8 hubPort,
	uint8 parentPort, usb_speed speed)
{
	TRACE("AllocateDevice hubAddress %d hubPort %d parentPort %d speed %d\n",
		hubAddress, hubPort, parentPort, speed);

	// The route string names the port of every hub on the way from the root
	// hub port to the device. hubAddress and hubPort cannot be used for it:
	// behind a full or low speed hub they are those of the hub that holds
	// the transaction translator, and not the hub and port the device is
	// attached to.
	uint8 rhPort = parentPort;
	uint32 route = 0;
	if (parent->Parent() != RootObject()) {
		struct xhci_device *parentDevice
			= (struct xhci_device *)parent->ControllerCookie();
		if (parentDevice == NULL
			|| !xhci_child_route(parentDevice->route, parentPort, &route)) {
			TRACE_ERROR("AllocateDevice: no route to port %d of hub %d\n",
				parentPort, parent->DeviceAddress());
			return NULL;
		}
		rhPort = parentDevice->rh_port;
	}

	uint8 slot = XHCI_MAX_SLOTS;
	status_t status = EnableSlot(&slot);
	if (status != B_OK) {
		TRACE_ERROR("failed to enable slot: %s\n", strerror(status));
		return NULL;
	}

	if (slot == 0 || slot > fSlotCount) {
		TRACE_ERROR("AllocateDevice: bad slot\n");
		return NULL;
	}

	if (fDevices[slot].slot != 0) {
		TRACE_ERROR("AllocateDevice: slot already used\n");
		return NULL;
	}

	struct xhci_device *device = &fDevices[slot];
	device->slot = slot;

	device->input_ctx_area = fStack->AllocateArea((void **)&device->input_ctx,
		&device->input_ctx_addr, sizeof(*device->input_ctx) << fContextSizeShift,
		"XHCI input context", fDmaHighAddress);
	if (device->input_ctx_area < B_OK) {
		TRACE_ERROR("unable to create a input context area\n");
		CleanupDevice(device);
		return NULL;
	}
	if (fContextSizeShift == 1) {
		// 64-byte contexts have to be page-aligned in order for
		// _OffsetContextAddr to function properly.
		ASSERT((((addr_t)device->input_ctx) % B_PAGE_SIZE) == 0);
	}

	memset(device->input_ctx, 0, sizeof(*device->input_ctx) << fContextSizeShift);
	_WriteContext(&device->input_ctx->input.dropFlags, 0);
	_WriteContext(&device->input_ctx->input.addFlags, 3);

	device->rh_port = rhPort;
	device->route = route;

	uint32 dwslot0 = SLOT_0_NUM_ENTRIES(1) | SLOT_0_ROUTE(route);

	// Get speed of port, only if device connected to root hub port
	// else we have to rely on value reported by the Hub Explore thread
	if (route == 0) {
		GetPortSpeed(rhPort - 1, &speed);
		TRACE("speed updated %d\n", speed);
	}

	// add the speed
	switch (speed) {
	case USB_SPEED_LOWSPEED:
		dwslot0 |= SLOT_0_SPEED(2);
		break;
	case USB_SPEED_FULLSPEED:
		dwslot0 |= SLOT_0_SPEED(1);
		break;
	case USB_SPEED_HIGHSPEED:
		dwslot0 |= SLOT_0_SPEED(3);
		break;
	case USB_SPEED_SUPERSPEED:
		dwslot0 |= SLOT_0_SPEED(4);
		break;
	case USB_SPEED_SUPERSPEEDPLUS:
		dwslot0 |= SLOT_0_SPEED(5);
		break;
	default:
		TRACE_ERROR("unknown usb speed\n");
		break;
	}

	_WriteContext(&device->input_ctx->slot.dwslot0, dwslot0);
	// TODO enable power save
	_WriteContext(&device->input_ctx->slot.dwslot1, SLOT_1_RH_PORT(rhPort));
	uint32 dwslot2 = SLOT_2_IRQ_TARGET(0);

	// If LS/FS device is connected to a non-root HS device. This includes a LS/FS
	// device connected to a full speed hub which is itself connected
	// to a non-root HS device
	if (route != 0 && (speed == USB_SPEED_LOWSPEED || speed == USB_SPEED_FULLSPEED)) {
		// Parent Port Number and Parent Hub Slot ID pertain to the
		// "parent High-speed hub", which is the high speed hub above this LS/FS
		// device. It may not be this device's direct parent (if this device is
		// connected to a full speed hub), so we need to look at all of our parent
		// devices to find the high speed hub.
		Device *parentHighSpeedHub = NULL;
		// The first full speed hub looking at this device's parents from the root hub
		// down. If this device is directly beneath a high speed hub, there will be
		// no full speed hub involved
		Device *firstFullSpeedHub = NULL;
		for (Device *hub = parent; hub != RootObject(); firstFullSpeedHub = hub,
			hub = (Device *)hub->Parent()) {
			if (hub->Speed() == USB_SPEED_HIGHSPEED) {
				parentHighSpeedHub = hub;
				break;
			}
		}
		if (parentHighSpeedHub != NULL && parentHighSpeedHub != RootObject()) {
			struct xhci_device *parentHSHub = (struct xhci_device *)
				parentHighSpeedHub->ControllerCookie();

			dwslot2 |= SLOT_2_TT_HUB_SLOT(parentHSHub->slot);
			if (firstFullSpeedHub == NULL)
				dwslot2 |= SLOT_2_PORT_NUM(hubPort);
			else
				dwslot2 |= SLOT_2_PORT_NUM(firstFullSpeedHub->HubPort());
		}
	}

	_WriteContext(&device->input_ctx->slot.dwslot2, dwslot2);

	_WriteContext(&device->input_ctx->slot.dwslot3, SLOT_3_SLOT_STATE(0)
		| SLOT_3_DEVICE_ADDRESS(0));

	TRACE("slot 0x%08" B_PRIx32 " 0x%08" B_PRIx32 " 0x%08" B_PRIx32 " 0x%08" B_PRIx32
		"\n", _ReadContext(&device->input_ctx->slot.dwslot0),
		_ReadContext(&device->input_ctx->slot.dwslot1),
		_ReadContext(&device->input_ctx->slot.dwslot2),
		_ReadContext(&device->input_ctx->slot.dwslot3));

	device->device_ctx_area = fStack->AllocateArea((void **)&device->device_ctx,
		&device->device_ctx_addr, sizeof(*device->device_ctx) << fContextSizeShift,
		"XHCI device context", fDmaHighAddress);
	if (device->device_ctx_area < B_OK) {
		TRACE_ERROR("unable to create a device context area\n");
		CleanupDevice(device);
		return NULL;
	}
	memset(device->device_ctx, 0, sizeof(*device->device_ctx) << fContextSizeShift);

	device->trb_area = fStack->AllocateArea((void **)&device->trbs,
		&device->trb_addr, sizeof(xhci_trb) * (XHCI_MAX_ENDPOINTS - 1)
			* fRingStride, "XHCI endpoint trbs", fDmaHighAddress);
	if (device->trb_area < B_OK) {
		TRACE_ERROR("unable to create a device trbs area\n");
		CleanupDevice(device);
		return NULL;
	}

	// set up slot pointer to device context
	fDcba->baseAddress[slot] = device->device_ctx_addr;

	size_t maxPacketSize;
	switch (speed) {
	case USB_SPEED_LOWSPEED:
	case USB_SPEED_FULLSPEED:
		maxPacketSize = 8;
		break;
	case USB_SPEED_HIGHSPEED:
		maxPacketSize = 64;
		break;
	default:
		maxPacketSize = 512;
		break;
	}

	xhci_endpoint* endpoint0 = &device->endpoints[0];
	mutex_init(&endpoint0->lock, "xhci endpoint lock");
	mutex_init(&endpoint0->resyncLock, "xhci endpoint resync");
	endpoint0->device = device;
	endpoint0->id = 0;
	endpoint0->status = 0;
	ASSERT(endpoint0->td_list.IsEmpty());
	endpoint0->used = 0;
	endpoint0->next = 0;
	endpoint0->halt_errors = 0;
	endpoint0->last_halt_recovery = 0;
	device->recovery_timed_out = false;
	endpoint0->trbs = device->trbs;
	endpoint0->trb_addr = device->trb_addr;

	// configure the Control endpoint 0
	if (ConfigureEndpoint(endpoint0, slot, 0, USB_OBJECT_CONTROL_PIPE, false,
			0, maxPacketSize, speed, 0, 0) != B_OK) {
		TRACE_ERROR("unable to configure default control endpoint\n");
		CleanupDevice(device);
		return NULL;
	}

	// device should get to addressed state (bsr = 0)
	status = SetAddress(device->input_ctx_addr, false, slot);
	if (status != B_OK) {
		TRACE_ERROR("unable to set address: %s\n", strerror(status));
		CleanupDevice(device);
		return NULL;
	}

	device->address = SLOT_3_DEVICE_ADDRESS_GET(_ReadContext(
		&device->device_ctx->slot.dwslot3));

	TRACE("device: address 0x%x state 0x%08" B_PRIx32 "\n", device->address,
		SLOT_3_SLOT_STATE_GET(_ReadContext(
			&device->device_ctx->slot.dwslot3)));
	TRACE("endpoint0 state 0x%08" B_PRIx32 "\n",
		ENDPOINT_0_STATE_GET(_ReadContext(
			&device->device_ctx->endpoints[0].dwendpoint0)));

	// Wait a bit for the device to complete addressing
	snooze(USB_DELAY_SET_ADDRESS);

	// Create a temporary pipe with the new address
	ControlPipe pipe(parent);
	pipe.SetControllerCookie(endpoint0);
	pipe.InitCommon(device->address + 1, 0, speed, Pipe::Default, maxPacketSize, 0,
		hubAddress, hubPort);

	// Get the device descriptor
	// Just retrieve the first 8 bytes of the descriptor -> minimum supported
	// size of any device. It is enough because it includes the device type.

	size_t actualLength = 0;
	usb_device_descriptor deviceDescriptor;

	TRACE("getting the device descriptor\n");
	status = pipe.SendRequest(
		USB_REQTYPE_DEVICE_IN | USB_REQTYPE_STANDARD,		// type
		USB_REQUEST_GET_DESCRIPTOR,							// request
		USB_DESCRIPTOR_DEVICE << 8,							// value
		0,													// index
		8,													// length
		(void *)&deviceDescriptor,							// buffer
		8,													// buffer length
		&actualLength);										// actual length

	if (actualLength != 8) {
		TRACE_ERROR("failed to get the device descriptor: %s\n",
			strerror(status));
		CleanupDevice(device);
		return NULL;
	}

	TRACE("device_class: %d device_subclass %d device_protocol %d\n",
		deviceDescriptor.device_class, deviceDescriptor.device_subclass,
		deviceDescriptor.device_protocol);

	if (speed == USB_SPEED_FULLSPEED && deviceDescriptor.max_packet_size_0 != 8) {
		TRACE("Full speed device with different max packet size for Endpoint 0\n");
		uint32 dwendpoint1 = _ReadContext(
			&device->input_ctx->endpoints[0].dwendpoint1);
		dwendpoint1 &= ~ENDPOINT_1_MAXPACKETSIZE(0xffff);
		dwendpoint1 |= ENDPOINT_1_MAXPACKETSIZE(
			deviceDescriptor.max_packet_size_0);
		_WriteContext(&device->input_ctx->endpoints[0].dwendpoint1,
			dwendpoint1);
		_WriteContext(&device->input_ctx->input.dropFlags, 0);
		_WriteContext(&device->input_ctx->input.addFlags, (1 << 1));
		EvaluateContext(device->input_ctx_addr, device->slot);
	}

	Device *deviceObject = NULL;
	if (deviceDescriptor.device_class == 0x09) {
		TRACE("creating new Hub\n");
		TRACE("getting the hub descriptor\n");
		size_t actualLength = 0;
		usb_hub_descriptor hubDescriptor;
		// A SuperSpeed hub answers descriptor type 0x2A and must STALL a
		// request for the 2.0 type (USB 3 spec), so asking for the wrong one
		// fails enumeration and the hub is lost -- its USB 2.0 half still
		// works, so the visible symptom is a USB 3 hub silently running at
		// 480 Mbps. The two layouts share their first seven bytes, which is
		// everything read below.
		uint8 hubDescriptorType = (speed >= USB_SPEED_SUPERSPEED)
			? USB_DESCRIPTOR_SS_HUB : USB_DESCRIPTOR_HUB;
		status = pipe.SendRequest(
			USB_REQTYPE_DEVICE_IN | USB_REQTYPE_CLASS,			// type
			USB_REQUEST_GET_DESCRIPTOR,							// request
			hubDescriptorType << 8,								// value
			0,													// index
			sizeof(usb_hub_descriptor),							// length
			(void *)&hubDescriptor,								// buffer
			sizeof(usb_hub_descriptor),							// buffer length
			&actualLength);

		if (actualLength != sizeof(usb_hub_descriptor)) {
			TRACE_ERROR("error while getting the hub descriptor: %s\n",
				strerror(status));
			CleanupDevice(device);
			return NULL;
		}

		uint32 dwslot0 = _ReadContext(&device->input_ctx->slot.dwslot0);
		dwslot0 |= SLOT_0_HUB_BIT;
		_WriteContext(&device->input_ctx->slot.dwslot0, dwslot0);
		uint32 dwslot1 = _ReadContext(&device->input_ctx->slot.dwslot1);
		dwslot1 |= SLOT_1_NUM_PORTS(hubDescriptor.num_ports);
		_WriteContext(&device->input_ctx->slot.dwslot1, dwslot1);
		if (speed == USB_SPEED_HIGHSPEED) {
			uint32 dwslot2 = _ReadContext(&device->input_ctx->slot.dwslot2);
			dwslot2 |= SLOT_2_TT_TIME(HUB_TTT_GET(hubDescriptor.characteristics));
			_WriteContext(&device->input_ctx->slot.dwslot2, dwslot2);
		}

		deviceObject = new(std::nothrow) Hub(parent, hubAddress, hubPort,
			deviceDescriptor, device->address + 1, speed, false, device);
	} else {
		TRACE("creating new device\n");
		deviceObject = new(std::nothrow) Device(parent, hubAddress, hubPort,
			deviceDescriptor, device->address + 1, speed, false, device);
	}
	if (deviceObject == NULL || deviceObject->InitCheck() != B_OK) {
		if (deviceObject == NULL) {
			TRACE_ERROR("no memory to allocate device\n");
		} else {
			TRACE_ERROR("device object failed to initialize\n");
			delete deviceObject;
		}
		CleanupDevice(device);
		return NULL;
	}

	// We don't want to disable the default endpoint, naturally, which would
	// otherwise happen when this Pipe object is destroyed.
	pipe.SetControllerCookie(NULL);

	deviceObject->RegisterNode();

	TRACE("AllocateDevice() port %d slot %d\n", hubPort, slot);
	return deviceObject;
}


void
XHCI::FreeDevice(Device *usbDevice)
{
	xhci_device* device = (xhci_device*)usbDevice->ControllerCookie();
	TRACE("FreeDevice() slot %d\n", device->slot);

	// Delete the device first, so it cleans up its pipes and tells us
	// what we need to destroy before we tear down our internal state.
	delete usbDevice;

	CleanupDevice(device);
}


void
XHCI::CleanupDevice(xhci_device *device)
{
	// Endpoint 0 is never removed through _RemoveEndpointForPipe(), and the
	// recovery queue holds raw pointers into this structure, which is about to
	// be zeroed and reused for the next device in this slot.
	for (uint32 i = 0; i < XHCI_MAX_ENDPOINTS - 1; i++)
		PurgeEndpointRecovery(&device->endpoints[i]);

	if (device->slot != 0) {
		DisableSlot(device->slot);
		fDcba->baseAddress[device->slot] = 0;
	}

	if (device->trb_addr != 0)
		delete_area(device->trb_area);
	if (device->input_ctx_addr != 0)
		delete_area(device->input_ctx_area);
	if (device->device_ctx_addr != 0)
		delete_area(device->device_ctx_area);

	memset((void*)device, 0, sizeof(xhci_device));
}


uint8
XHCI::_GetEndpointState(xhci_endpoint* endpoint)
{
	struct xhci_device_ctx* device_ctx = endpoint->device->device_ctx;
	return ENDPOINT_0_STATE_GET(
		_ReadContext(&device_ctx->endpoints[endpoint->id].dwendpoint0));
}


status_t
XHCI::_InsertEndpointForPipe(Pipe *pipe)
{
	TRACE("insert endpoint for pipe %p (%d)\n", pipe, pipe->EndpointAddress());

	if (pipe->ControllerCookie() != NULL
			|| pipe->Parent()->Type() != USB_OBJECT_DEVICE) {
		// default pipe is already referenced
		return B_OK;
	}

	Device* usbDevice = (Device *)pipe->Parent();
	if (usbDevice->Parent() == RootObject()) {
		// root hub needs no initialization
		return B_OK;
	}

	struct xhci_device *device = (struct xhci_device *)
		usbDevice->ControllerCookie();
	if (device == NULL) {
		panic("device is NULL\n");
		return B_NO_INIT;
	}

	const uint8 id = (2 * pipe->EndpointAddress()
		+ (pipe->Direction() != Pipe::Out ? 1 : 0)) - 1;
	if (id >= XHCI_MAX_ENDPOINTS - 1)
		return B_BAD_VALUE;

	if (id > 0) {
		// The default alternate setting of an interface with isochronous
		// endpoints reserves no bandwidth, so they have a wMaxPacketSize
		// of 0 (USB 2.0 § 5.6.3). They cannot move data, so they get no
		// endpoint context and no controller cookie: transfers queued on
		// them fail at once, and an alternate setting with bandwidth on
		// the same endpoint is configured normally when selected.
		if ((pipe->Type() & USB_OBJECT_ISO_PIPE) != 0
			&& xhci_isochronous_packet_size(pipe->MaxPacketSize()) == 0) {
			TRACE("endpoint %d has no bandwidth, not configuring it\n", id);
			return B_OK;
		}

		uint32 devicedwslot0 = _ReadContext(&device->device_ctx->slot.dwslot0);
		if (SLOT_0_NUM_ENTRIES_GET(devicedwslot0) == 1) {
			uint32 inputdwslot0 = _ReadContext(&device->input_ctx->slot.dwslot0);
			inputdwslot0 &= ~(SLOT_0_NUM_ENTRIES(0x1f));
			inputdwslot0 |= SLOT_0_NUM_ENTRIES(XHCI_MAX_ENDPOINTS - 1);
			_WriteContext(&device->input_ctx->slot.dwslot0, inputdwslot0);
			// The flags are still those of the last command, and the controller
			// refuses this one if any drop flag is set (XHCI 1.2 p127).
			_WriteContext(&device->input_ctx->input.dropFlags, 0);
			_WriteContext(&device->input_ctx->input.addFlags, (1 << 0));
			EvaluateContext(device->input_ctx_addr, device->slot);
		}

		xhci_endpoint* endpoint = &device->endpoints[id];
		mutex_init(&endpoint->lock, "xhci endpoint lock");
		mutex_init(&endpoint->resyncLock, "xhci endpoint resync");
		MutexLocker endpointLocker(endpoint->lock);

		endpoint->device = device;
		endpoint->id = id;
		ASSERT(endpoint->td_list.IsEmpty());
		endpoint->used = 0;
		endpoint->next = 0;

		endpoint->quarantined = false;
		endpoint->tearingDown = false;
		endpoint->recoveryAttempted = false;
		endpoint->firstFailTime = 0;
		endpoint->failureWindowStart = 0;
		endpoint->lastFailedTrb = 0;
		endpoint->failureCount = 0;
		endpoint->validationCount = 0;
		endpoint->halt_errors = 0;
		endpoint->last_halt_recovery = 0;

		endpoint->trbs = device->trbs + id * fRingStride;
		endpoint->trb_addr = device->trb_addr
			+ id * fRingStride * sizeof(xhci_trb);
		memset(endpoint->trbs, 0,
			sizeof(xhci_trb) * XHCI_ENDPOINT_RING_SIZE);

		TRACE("insert endpoint for pipe: trbs, device %p endpoint %p\n",
			device->trbs, endpoint->trbs);
		TRACE("insert endpoint for pipe: trb_addr, device 0x%" B_PRIxPHYSADDR
			" endpoint 0x%" B_PRIxPHYSADDR "\n", device->trb_addr,
			endpoint->trb_addr);

		const uint8 endpointNum = id + 1;

		status_t status = ConfigureEndpoint(endpoint, device->slot, id, pipe->Type(),
			pipe->Direction() == Pipe::In, pipe->Interval(), pipe->MaxPacketSize(),
			usbDevice->Speed(), pipe->MaxBurst(), pipe->BytesPerInterval());
		if (status != B_OK) {
			TRACE_ERROR("unable to configure endpoint: %s\n", strerror(status));
			return status;
		}

		_WriteContext(&device->input_ctx->input.dropFlags, 0);
		_WriteContext(&device->input_ctx->input.addFlags,
			(1 << endpointNum) | (1 << 0));

		// The controller may refuse the endpoint, for example for lack of
		// bandwidth. Without a controller cookie, transfers on this pipe fail
		// right away instead of waiting for an endpoint that never runs.
		status = ConfigureEndpoint(device->input_ctx_addr, false, device->slot);
		if (status != B_OK) {
			TRACE_ERROR("unable to enable endpoint %d: %s\n", id,
				strerror(status));
			endpointLocker.Unlock();
			mutex_destroy(&endpoint->lock);
			mutex_destroy(&endpoint->resyncLock);
			memset((void*)endpoint, 0, sizeof(xhci_endpoint));
			return status;
		}

		TRACE("device: address 0x%x state 0x%08" B_PRIx32 "\n",
			device->address, SLOT_3_SLOT_STATE_GET(_ReadContext(
				&device->device_ctx->slot.dwslot3)));
		TRACE("endpoint[0] state 0x%08" B_PRIx32 "\n",
			ENDPOINT_0_STATE_GET(_ReadContext(
				&device->device_ctx->endpoints[0].dwendpoint0)));
		TRACE("endpoint[%d] state 0x%08" B_PRIx32 "\n", id,
			ENDPOINT_0_STATE_GET(_ReadContext(
				&device->device_ctx->endpoints[id].dwendpoint0)));
	}
	pipe->SetControllerCookie(&device->endpoints[id]);

	return B_OK;
}


status_t
XHCI::_RemoveEndpointForPipe(Pipe *pipe)
{
	TRACE("remove endpoint for pipe %p (%d)\n", pipe, pipe->EndpointAddress());

	if (pipe->Parent()->Type() != USB_OBJECT_DEVICE)
		return B_OK;
	Device* usbDevice = (Device *)pipe->Parent();
	if (usbDevice->Parent() == RootObject())
		return B_BAD_VALUE;

	xhci_endpoint *endpoint = (xhci_endpoint *)pipe->ControllerCookie();
	if (endpoint == NULL || endpoint->trbs == NULL)
		return B_NO_INIT;

	pipe->SetControllerCookie(NULL);

	if (endpoint->id > 0) {
		// Don't destroy the endpoint while deferred recovery may still use it,
		// and make sure the StopEndpoint() below cannot queue a new one.
		PurgeEndpointRecovery(endpoint);

		xhci_device *device = endpoint->device;
		uint8 epNumber = endpoint->id + 1;
		StopEndpoint(true, endpoint);

		mutex_lock(&endpoint->lock);

		xhci_td* td;
		while ((td = endpoint->td_list.RemoveHead()) != NULL)
			FreeDescriptor(td);

		mutex_destroy(&endpoint->lock);
		mutex_destroy(&endpoint->resyncLock);
		memset((void*)endpoint, 0, sizeof(xhci_endpoint));

		_WriteContext(&device->input_ctx->input.dropFlags, (1 << epNumber));
		_WriteContext(&device->input_ctx->input.addFlags, (1 << 0));

		// The Deconfigure bit in the Configure Endpoint command indicates
		// that *all* endpoints are to be deconfigured, and not just the ones
		// specified in the context flags. (XHCI 1.2 § 4.6.6 p115.)
		ConfigureEndpoint(device->input_ctx_addr, false, device->slot);
	}

	return B_OK;
}


status_t
XHCI::_LinkDescriptorForPipe(xhci_td *descriptor, xhci_endpoint *endpoint)
{
	TRACE("link descriptor for pipe\n");

	// Use mutex_trylock first, in case we are in KDL.
	MutexLocker endpointLocker(&endpoint->lock, mutex_trylock(&endpoint->lock) == B_OK);

	// Checked under the lock: _QuarantineEndpoint() sets the flag with it held.
	if (endpoint->quarantined)
		return B_DEV_STALLED;

	// The pipe's teardown marks it closing before CancelQueuedTransfers()
	// takes this lock to collect the queued TDs: one linked after that would
	// be left behind, holding a reference to the pipe.
	if (descriptor->transfer != NULL
		&& descriptor->transfer->TransferPipe()->IsClosing())
		return B_DEV_NOT_READY;

	// "used" refers to the number of currently linked TDs, not the number of
	// used TRBs on the ring (we use 2 TRBs on the ring per transfer.)
	// Furthermore, we have to leave an empty item between the head and tail.
	if (endpoint->used >= (XHCI_MAX_TRANSFERS - 1)) {
		TRACE_ERROR("link descriptor for pipe: max transfers count exceeded\n");
		return B_BAD_VALUE;
	}

	// We do not support queuing other transfers in tandem with a fragmented one.
	if (!endpoint->td_list.IsEmpty() && endpoint->td_list.Tail()->transfer != NULL
			&& endpoint->td_list.Tail()->transfer->IsFragmented()) {
		TRACE_ERROR("cannot submit transfer: a fragmented transfer is queued\n");
		return B_DEV_RESOURCE_CONFLICT;
	}

	endpoint->used++;
	endpoint->td_list.Add(descriptor);

	uint32 link = endpoint->next, eventdata = link + 1, next = eventdata + 1;
	if (eventdata == XHCI_ENDPOINT_RING_SIZE || next == XHCI_ENDPOINT_RING_SIZE) {
		// If it's "next" not "eventdata" that got us here, we will be leaving
		// one TRB at the end of the ring unused.
		eventdata = 0;
		next = 1;
	}

	TRACE("link descriptor for pipe: link %d, next %d\n", link, next);

	// Add a Link TRB to the end of the descriptor.
	phys_addr_t addr = endpoint->trb_addr + (eventdata * sizeof(xhci_trb));
	descriptor->trbs[descriptor->trb_used].address = addr;
	descriptor->trbs[descriptor->trb_used].status = TRB_2_IRQ(0);
	descriptor->trbs[descriptor->trb_used].flags = TRB_3_TYPE(TRB_TYPE_LINK)
		| TRB_3_CHAIN_BIT | TRB_3_CYCLE_BIT;
		// It is specified that (XHCI 1.2 § 4.12.3 Note 2 p251) if the TRB
		// following one with the ENT bit set is a Link TRB, the Link TRB
		// shall be evaluated *and* the subsequent TRB shall be. Thus a
		// TRB_3_ENT_BIT is unnecessary here; and from testing seems to
		// break all transfers on a (very) small number of controllers.

#if !B_HOST_IS_LENDIAN
	// Convert endianness.
	for (uint32 i = 0; i <= descriptor->trb_used; i++) {
		descriptor->trbs[i].address =
			B_HOST_TO_LENDIAN_INT64(descriptor->trbs[i].address);
		descriptor->trbs[i].status =
			B_HOST_TO_LENDIAN_INT32(descriptor->trbs[i].status);
		descriptor->trbs[i].flags =
			B_HOST_TO_LENDIAN_INT32(descriptor->trbs[i].flags);
	}
#endif

	// Link the descriptor.
	endpoint->trbs[link].address =
		B_HOST_TO_LENDIAN_INT64(descriptor->trb_addr);
	endpoint->trbs[link].status =
		B_HOST_TO_LENDIAN_INT32(TRB_2_IRQ(0));
	endpoint->trbs[link].flags =
		B_HOST_TO_LENDIAN_INT32(TRB_3_TYPE(TRB_TYPE_LINK));

	// Set up the Event Data TRB (XHCI 1.2 § 4.11.5.2 p230.)
	//
	// We do this on the main ring for two reasons: first, to avoid a small
	// potential race between the interrupt and the controller evaluating
	// the link TRB to get back onto the ring; and second, because many
	// controllers throw errors if the target of a Link TRB is not valid
	// (i.e. does not have its Cycle Bit set.)
	//
	// We also set the "address" field, which the controller will copy
	// verbatim into the TRB it posts to the event ring, to be the last
	// "real" TRB in the TD; this will allow us to determine what transfer
	// the resulting Transfer Event TRB refers to.
	endpoint->trbs[eventdata].address =
		B_HOST_TO_LENDIAN_INT64(descriptor->trb_addr
			+ (descriptor->trb_used - 1) * sizeof(xhci_trb));
	endpoint->trbs[eventdata].status =
		B_HOST_TO_LENDIAN_INT32(TRB_2_IRQ(0));
	endpoint->trbs[eventdata].flags =
		B_HOST_TO_LENDIAN_INT32(TRB_3_TYPE(TRB_TYPE_EVENT_DATA)
			| TRB_3_IOC_BIT | TRB_3_CYCLE_BIT);

	endpoint->trbs[next].address = 0;
	endpoint->trbs[next].status = 0;
	endpoint->trbs[next].flags = 0;

	xhci_dma_write_barrier();

	// Everything is ready, so write the cycle bit.
	endpoint->trbs[link].flags |= B_HOST_TO_LENDIAN_INT32(TRB_3_CYCLE_BIT);

	TRACE("_LinkDescriptorForPipe pLink %p phys 0x%" B_PRIxPHYSADDR
		" 0x%" B_PRIxPHYSADDR " 0x%08" B_PRIx32 "\n", &endpoint->trbs[link],
		endpoint->trb_addr + link * sizeof(struct xhci_trb),
		endpoint->trbs[link].address,
		B_LENDIAN_TO_HOST_INT32(endpoint->trbs[link].flags));

	endpoint->next = next;

	TRACE("Endpoint status 0x%08" B_PRIx32 " 0x%08" B_PRIx32 " 0x%016" B_PRIx64 "\n",
		_ReadContext(&endpoint->device->device_ctx->endpoints[endpoint->id].dwendpoint0),
		_ReadContext(&endpoint->device->device_ctx->endpoints[endpoint->id].dwendpoint1),
		_ReadContext(&endpoint->device->device_ctx->endpoints[endpoint->id].qwendpoint2));

	// Under the lock, or it could undo the stop of a cancel.
	if (!endpoint->resyncing)
		Ring(endpoint->device->slot, endpoint->id + 1);

	TRACE("Endpoint status 0x%08" B_PRIx32 " 0x%08" B_PRIx32 " 0x%016" B_PRIx64 "\n",
		_ReadContext(&endpoint->device->device_ctx->endpoints[endpoint->id].dwendpoint0),
		_ReadContext(&endpoint->device->device_ctx->endpoints[endpoint->id].dwendpoint1),
		_ReadContext(&endpoint->device->device_ctx->endpoints[endpoint->id].qwendpoint2));

	return B_OK;
}


status_t
XHCI::_UnlinkDescriptorForPipe(xhci_td *descriptor, xhci_endpoint *endpoint)
{
	TRACE("unlink descriptor for pipe\n");
	ASSERT_LOCKED_MUTEX(&endpoint->lock);

	endpoint->td_list.Remove(descriptor);
	endpoint->used--;
	return B_OK;
}


status_t
XHCI::ConfigureEndpoint(xhci_endpoint* ep, uint8 slot, uint8 number, uint8 type,
	bool directionIn, uint16 interval, uint16 maxPacketSize, usb_speed speed,
	uint8 maxBurst, uint16 bytesPerInterval)
{
	struct xhci_device* device = &fDevices[slot];

	uint32 dwendpoint0 = 0;
	uint32 dwendpoint1 = 0;
	uint64 qwendpoint2 = 0;
	uint32 dwendpoint4 = 0;

	// Compute and assign the endpoint type. (XHCI 1.2 § 6.2.3 Table 6-9 p452.)
	uint8 xhciType = 4;
	if ((type & USB_OBJECT_INTERRUPT_PIPE) != 0)
		xhciType = 3;
	if ((type & USB_OBJECT_BULK_PIPE) != 0)
		xhciType = 2;
	if ((type & USB_OBJECT_ISO_PIPE) != 0)
		xhciType = 1;
	xhciType |= directionIn ? (1 << 2) : 0;
	dwendpoint1 |= ENDPOINT_1_EPTYPE(xhciType);

	// Compute and assign interval. (XHCI 1.2 § 6.2.3.6 p456.)
	uint16 calcInterval;
	if ((type & USB_OBJECT_BULK_PIPE) != 0
			|| (type & USB_OBJECT_CONTROL_PIPE) != 0) {
		// Bulk and Control endpoints never issue NAKs.
		calcInterval = 0;
	} else {
		switch (speed) {
		case USB_SPEED_FULLSPEED:
			if ((type & USB_OBJECT_ISO_PIPE) != 0) {
				// Convert 1-16 into 3-18.
				calcInterval = min_c(max_c(interval, 1), 16) + 2;
				break;
			}

			// fall through
		case USB_SPEED_LOWSPEED: {
			// Convert 1ms-255ms into 3-10.

			// Find the index of the highest set bit in "interval".
			uint32 temp = min_c(max_c(interval, 1), 255);
			for (calcInterval = 0; temp != 1; calcInterval++)
				temp = temp >> 1;
			calcInterval += 3;
			break;
		}

		case USB_SPEED_HIGHSPEED:
		case USB_SPEED_SUPERSPEED:
		case USB_SPEED_SUPERSPEEDPLUS:
		default:
			// Convert 1-16 into 0-15.
			calcInterval = min_c(max_c(interval, 1), 16) - 1;
			break;
		}
	}
	dwendpoint0 |= ENDPOINT_0_INTERVAL(calcInterval);

	// For non-isochronous endpoints, we want the controller to retry failed
	// transfers, if possible. (XHCI 1.2 § 4.10.2.3 p197.)
	if ((type & USB_OBJECT_ISO_PIPE) == 0)
		dwendpoint1 |= ENDPOINT_1_CERR(3);

	// Assign maximum burst size. (XHCI 1.2 § 4.8.2 p161.)
	dwendpoint1 |= ENDPOINT_1_MAXBURST(maxBurst);

	// Assign maximum packet size, set the ring address, and set the
	// "Dequeue Cycle State" bit. (XHCI 1.2 § 6.2.3 Table 6-10 p453.)
	dwendpoint1 |= ENDPOINT_1_MAXPACKETSIZE(maxPacketSize);
	qwendpoint2 |= ENDPOINT_2_DCS_BIT | ep->trb_addr;

	// The Max Burst Payload is the number of bytes moved by a
	// maximum sized burst. (XHCI 1.2 § 4.11.7.1 p236.)
	ep->max_burst_payload = (maxBurst + 1) * maxPacketSize;
	if (ep->max_burst_payload == 0) {
		TRACE_ERROR("ConfigureEndpoint() failed invalid max_burst_payload\n");
		return B_BAD_VALUE;
	}

	// Assign average TRB length.
	if ((type & USB_OBJECT_CONTROL_PIPE) != 0) {
		// Control pipes are a special case, as they rarely have
		// outbound transfers of any substantial size.
		dwendpoint4 |= ENDPOINT_4_AVGTRBLENGTH(8);
	} else if ((type & USB_OBJECT_ISO_PIPE) != 0) {
		// Isochronous pipes are another special case: the TRB size will be
		// one packet (which is normally smaller than the max packet size,
		// but we don't know what it is here.)
		dwendpoint4 |= ENDPOINT_4_AVGTRBLENGTH(maxPacketSize);
	} else {
		// Under all other circumstances, we put max_burst_payload in a TRB.
		dwendpoint4 |= ENDPOINT_4_AVGTRBLENGTH(ep->max_burst_payload);
	}

	// Assign maximum ESIT payload. (XHCI 1.2 § 4.14.2 p259.)
	if ((type & (USB_OBJECT_INTERRUPT_PIPE | USB_OBJECT_ISO_PIPE)) != 0) {
		// TODO: For SuperSpeedPlus endpoints, there is yet another descriptor
		// for isochronous endpoints that specifies the maximum ESIT payload.
		// We don't fetch this yet, so just fall back to the USB2 computation
		// method if bytesPerInterval is 0.
		//
		// Full- and low-speed endpoints need it as well: left at 0, the
		// controller may reserve no bandwidth for them. The VIA VL805 then
		// fails every packet of a full-speed isochronous IN endpoint with
		// "Bandwidth overrun" and sends nothing to an OUT one (a USB headset
		// stays silent).
		//
		// The Mult of a SuperSpeed isochronous endpoint is not programmed
		// yet, so one burst per service interval is all it gets: more bytes
		// per interval would not match the context.
		if (speed >= USB_SPEED_SUPERSPEED && bytesPerInterval != 0) {
			dwendpoint4 |= ENDPOINT_4_MAXESITPAYLOAD(
				min_c(bytesPerInterval, ep->max_burst_payload));
		} else
			dwendpoint4 |= ENDPOINT_4_MAXESITPAYLOAD((maxBurst + 1) * maxPacketSize);
	}

	_WriteContext(&device->input_ctx->endpoints[number].dwendpoint0,
		dwendpoint0);
	_WriteContext(&device->input_ctx->endpoints[number].dwendpoint1,
		dwendpoint1);
	_WriteContext(&device->input_ctx->endpoints[number].qwendpoint2,
		qwendpoint2);
	_WriteContext(&device->input_ctx->endpoints[number].dwendpoint4,
		dwendpoint4);

	TRACE("endpoint 0x%" B_PRIx32 " 0x%" B_PRIx32 " 0x%" B_PRIx64 " 0x%"
		B_PRIx32 "\n",
		_ReadContext(&device->input_ctx->endpoints[number].dwendpoint0),
		_ReadContext(&device->input_ctx->endpoints[number].dwendpoint1),
		_ReadContext(&device->input_ctx->endpoints[number].qwendpoint2),
		_ReadContext(&device->input_ctx->endpoints[number].dwendpoint4));

	return B_OK;
}


status_t
XHCI::GetPortSpeed(uint8 index, usb_speed* speed)
{
	if (index >= fPortCount)
		return B_BAD_INDEX;

	uint32 portStatus = ReadOpReg(XHCI_PORTSC(index));

	switch (PS_SPEED_GET(portStatus)) {
	case 2:
		*speed = USB_SPEED_LOWSPEED;
		break;
	case 1:
		*speed = USB_SPEED_FULLSPEED;
		break;
	case 3:
		*speed = USB_SPEED_HIGHSPEED;
		break;
	case 4:
		*speed = USB_SPEED_SUPERSPEED;
		break;
	case 5:
		*speed = USB_SPEED_SUPERSPEEDPLUS;
		break;
	default:
		TRACE_ALWAYS("nonstandard port speed %" B_PRId32 ", assuming SuperSpeed\n",
			PS_SPEED_GET(portStatus));
		*speed = USB_SPEED_SUPERSPEED;
		break;
	}

	return B_OK;
}


status_t
XHCI::GetPortStatus(uint8 index, usb_port_status* status)
{
	if (index >= fPortCount)
		return B_BAD_INDEX;

	if (atomic_get(&fSuspended) != 0)
		return B_DEV_NOT_READY;

	status->status = status->change = 0;
	uint32 portStatus = ReadOpReg(XHCI_PORTSC(index));
	TRACE("port %" B_PRId8 " status=0x%08" B_PRIx32 "\n", index, portStatus);

	if (atomic_get(&fGone) != 0
		|| (portStatus == 0xffffffff && _ControllerGone())) {
		// All ones would read as connected, enabled and over current, with
		// every change bit set. Report the port as empty instead, with one
		// connection change, so that the hub removes the device on it.
		if (fPortGoneChange[index]) {
			fPortGoneChange[index] = false;
			status->change = PORT_STATUS_CONNECTION;
		}
		return B_OK;
	}

	// build the status
	switch (PS_SPEED_GET(portStatus)) {
	case 3:
		status->status |= PORT_STATUS_HIGH_SPEED;
		break;
	case 2:
		status->status |= PORT_STATUS_LOW_SPEED;
		break;
	default:
		break;
	}

	if (portStatus & PS_CCS)
		status->status |= PORT_STATUS_CONNECTION;
	if (portStatus & PS_PED)
		status->status |= PORT_STATUS_ENABLE;
	if (portStatus & PS_OCA)
		status->status |= PORT_STATUS_OVER_CURRENT;
	if (portStatus & PS_PR)
		status->status |= PORT_STATUS_RESET;
	if (portStatus & PS_PP) {
		if (fPortSpeeds[index] >= USB_SPEED_SUPERSPEED)
			status->status |= PORT_STATUS_SS_POWER;
		else
			status->status |= PORT_STATUS_POWER;
	}
	if (fPortSpeeds[index] >= USB_SPEED_SUPERSPEED)
		status->status |= portStatus & PS_PLS_MASK;

	// build the change
	if (portStatus & PS_CSC)
		status->change |= PORT_STATUS_CONNECTION;
	if (portStatus & PS_PEC)
		status->change |= PORT_STATUS_ENABLE;
	if (portStatus & PS_OCC)
		status->change |= PORT_STATUS_OVER_CURRENT;
	if (portStatus & PS_PRC)
		status->change |= PORT_STATUS_RESET;

	if (fPortSpeeds[index] >= USB_SPEED_SUPERSPEED) {
		if (portStatus & PS_PLC)
			status->change |= PORT_CHANGE_LINK_STATE;
		if (portStatus & PS_WRC)
			status->change |= PORT_CHANGE_BH_PORT_RESET;
	}

	return B_OK;
}


status_t
XHCI::SetPortFeature(uint8 index, uint16 feature)
{
	TRACE("set port feature index %u feature %u\n", index, feature);
	if (index >= fPortCount)
		return B_BAD_INDEX;
	if (atomic_get(&fGone) != 0 || atomic_get(&fSuspended) != 0)
		return B_DEV_NOT_READY;

	uint32 portRegister = XHCI_PORTSC(index);
	uint32 portStatus = ReadOpReg(portRegister) & ~PS_CLEAR;

	switch (feature) {
	case PORT_SUSPEND:
		if ((portStatus & PS_PED) == 0 || (portStatus & PS_PR)
			|| (portStatus & PS_PLS_MASK) >= PS_XDEV_U3) {
			TRACE_ERROR("USB core suspending device not in U0/U1/U2.\n");
			return B_BAD_VALUE;
		}
		portStatus &= ~PS_PLS_MASK;
		WriteOpReg(portRegister, portStatus | PS_LWS | PS_XDEV_U3);
		break;

	case PORT_RESET:
		WriteOpReg(portRegister, portStatus | PS_PR);
		break;

	case PORT_POWER:
		WriteOpReg(portRegister, portStatus | PS_PP);
		break;
	default:
		return B_BAD_VALUE;
	}
	ReadOpReg(portRegister);
	return B_OK;
}


status_t
XHCI::ClearPortFeature(uint8 index, uint16 feature)
{
	TRACE("clear port feature index %u feature %u\n", index, feature);
	if (index >= fPortCount)
		return B_BAD_INDEX;
	if (atomic_get(&fGone) != 0 || atomic_get(&fSuspended) != 0)
		return B_DEV_NOT_READY;

	uint32 portRegister = XHCI_PORTSC(index);
	uint32 portStatus = ReadOpReg(portRegister) & ~PS_CLEAR;

	switch (feature) {
	case PORT_SUSPEND:
		portStatus = ReadOpReg(portRegister);
		if (portStatus & PS_PR)
			return B_BAD_VALUE;
		if (portStatus & PS_XDEV_U3) {
			if ((portStatus & PS_PED) == 0)
				return B_BAD_VALUE;
			portStatus &= ~PS_PLS_MASK;
			WriteOpReg(portRegister, portStatus | PS_XDEV_U0 | PS_LWS);
		}
		break;
	case PORT_ENABLE:
		WriteOpReg(portRegister, portStatus | PS_PED);
		break;
	case PORT_POWER:
		WriteOpReg(portRegister, portStatus & ~PS_PP);
		break;
	case C_PORT_CONNECTION:
		WriteOpReg(portRegister, portStatus | PS_CSC);
		break;
	case C_PORT_ENABLE:
		WriteOpReg(portRegister, portStatus | PS_PEC);
		break;
	case C_PORT_OVER_CURRENT:
		WriteOpReg(portRegister, portStatus | PS_OCC);
		break;
	case C_PORT_RESET:
		WriteOpReg(portRegister, portStatus | PS_PRC);
		break;
	case C_PORT_BH_PORT_RESET:
		WriteOpReg(portRegister, portStatus | PS_WRC);
		break;
	case C_PORT_LINK_STATE:
		WriteOpReg(portRegister, portStatus | PS_PLC);
		break;
	default:
		return B_BAD_VALUE;
	}

	ReadOpReg(portRegister);
	return B_OK;
}


status_t
XHCI::ControllerHalt()
{
	// Mask off run state
	WriteOpReg(XHCI_CMD, ReadOpReg(XHCI_CMD) & ~CMD_RUN);

	// wait for shutdown state
	if (WaitOpBits(XHCI_STS, STS_HCH, STS_HCH) != B_OK) {
		TRACE_ERROR("HCH shutdown timeout\n");
		return B_ERROR;
	}
	return B_OK;
}


static const bigtime_t kResetTimeout = 10000000;


status_t
XHCI::ControllerReset()
{
	TRACE("ControllerReset() cmd: 0x%" B_PRIx32 " sts: 0x%" B_PRIx32 "\n",
		ReadOpReg(XHCI_CMD), ReadOpReg(XHCI_STS));
	WriteOpReg(XHCI_CMD, ReadOpReg(XHCI_CMD) | CMD_HCRST);

	// The specification sets no limit for the reset; Linux waits up to
	// 10 seconds for HCRST and for CNR.
	if (WaitOpBits(XHCI_CMD, CMD_HCRST, 0, kResetTimeout) != B_OK) {
		TRACE_ERROR("ControllerReset() failed CMD_HCRST, sts: 0x%" B_PRIx32
			"\n", ReadOpReg(XHCI_STS));
		return B_ERROR;
	}

	if (WaitOpBits(XHCI_STS, STS_CNR, 0, kResetTimeout) != B_OK) {
		TRACE_ERROR("ControllerReset() failed STS_CNR\n");
		return B_ERROR;
	}

	return B_OK;
}


/*!	Returns whether the controller has left the bus. A controller behind a
	Thunderbolt bridge is powered off by the firmware when the last device is
	unplugged from its port, and its registers then read as all ones, which
	no real status register holds. Without this, the root hub reports all its
	ports as connected and over current over and over, and every command and
	transfer waits for its timeout. Once the controller is gone, the root hub
	reports each port as disconnected once, so that the devices behind it are
	removed, and commands and transfers fail at once.
*/
bool
XHCI::_ControllerGone()
{
	if (atomic_get(&fGone) != 0)
		return true;
	if (ReadOpReg(XHCI_STS) != 0xffffffff)
		return false;

	for (uint8 i = 0; i < fPortCount; i++)
		fPortGoneChange[i] = true;
	if (atomic_get_and_set(&fGone, 1) == 0) {
		TRACE_ALWAYS("controller is gone (registers read all ones), removing "
			"its devices\n");
	}
	return true;
}


int32
XHCI::InterruptHandler(void* data)
{
	return ((XHCI*)data)->Interrupt();
}


int32
XHCI::Interrupt()
{
	SpinLocker _(&fSpinlock);

	if (atomic_get(&fSuspended) != 0)
		return B_UNHANDLED_INTERRUPT;

	uint32 status = ReadOpReg(XHCI_STS);
	if (status == 0xffffffff) {
		// The controller has left the bus: the interrupt is not ours.
		_ControllerGone();
		return B_UNHANDLED_INTERRUPT;
	}
	uint32 temp = ReadRunReg32(XHCI_IMAN(0));
	WriteOpReg(XHCI_STS, status);
	WriteRunReg32(XHCI_IMAN(0), temp);

	int32 result = B_HANDLED_INTERRUPT;

	if ((status & STS_HCH) != 0) {
		TRACE_ERROR("Host Controller halted\n");
		return result;
	}
	if ((status & STS_HSE) != 0) {
		TRACE_ERROR("Host System Error\n");
		return result;
	}
	if ((status & STS_HCE) != 0) {
		TRACE_ERROR("Host Controller Error\n");
		return result;
	}

	if ((status & STS_EINT) == 0) {
		TRACE("STS: 0x%" B_PRIx32 " IRQ_PENDING: 0x%" B_PRIx32 "\n",
			status, temp);
		return B_UNHANDLED_INTERRUPT;
	}

	TRACE("Event Interrupt\n");
	release_sem_etc(fEventSem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


void
XHCI::Ring(uint8 slot, uint8 endpoint)
{
	TRACE("Ding Dong! slot:%d endpoint %d\n", slot, endpoint)
	if ((slot == 0 && endpoint > 0) || (slot > 0 && endpoint == 0))
		panic("Ring() invalid slot/endpoint combination\n");
	if (slot > fSlotCount || endpoint >= XHCI_MAX_ENDPOINTS)
		panic("Ring() invalid slot or endpoint\n");
	if (atomic_get(&fGone) != 0 || atomic_get(&fSuspended) != 0)
		return;

	// Make sure the controller sees the TRBs before the doorbell.
	xhci_dma_write_barrier();

	WriteDoorReg32(XHCI_DOORBELL(slot), XHCI_DOORBELL_TARGET(endpoint)
		| XHCI_DOORBELL_STREAMID(0));
	ReadDoorReg32(XHCI_DOORBELL(slot));
		// Flush PCI writes
}


void
XHCI::QueueCommand(xhci_trb* trb)
{
	uint8 i, j;
	uint32 temp;

	i = fCmdIdx;
	j = fCmdCcs;

	TRACE("command[%u] = %" B_PRId32 " (0x%016" B_PRIx64 ", 0x%08" B_PRIx32
		", 0x%08" B_PRIx32 ")\n", i, TRB_3_TYPE_GET(trb->flags), trb->address,
		trb->status, trb->flags);

	fCmdRing[i].address = trb->address;
	fCmdRing[i].status = trb->status;
	temp = trb->flags;

	if (j)
		temp |= TRB_3_CYCLE_BIT;
	else
		temp &= ~TRB_3_CYCLE_BIT;
	temp &= ~TRB_3_TC_BIT;
	xhci_dma_write_barrier();
	fCmdRing[i].flags = B_HOST_TO_LENDIAN_INT32(temp);

	fCmdAddr = fErst->rs_addr + (XHCI_MAX_EVENTS + i) * sizeof(xhci_trb);

	i++;

	if (i == (XHCI_MAX_COMMANDS - 1)) {
		temp = TRB_3_TYPE(TRB_TYPE_LINK) | TRB_3_TC_BIT;
		if (j)
			temp |= TRB_3_CYCLE_BIT;
		xhci_dma_write_barrier();
		fCmdRing[i].flags = B_HOST_TO_LENDIAN_INT32(temp);

		i = 0;
		j ^= 1;
	}

	fCmdIdx = i;
	fCmdCcs = j;
}


void
XHCI::HandleCmdComplete(xhci_trb* trb)
{
	if (fCmdAddr == trb->address) {
		TRACE("Received command event\n");
		fCmdResult[0] = trb->status;
		fCmdResult[1] = B_LENDIAN_TO_HOST_INT32(trb->flags);
		release_sem_etc(fCmdCompSem, 1, B_DO_NOT_RESCHEDULE);
	} else
		TRACE_ERROR("received command event for unknown command!\n")
}


void
XHCI::HandleTransferComplete(xhci_trb* trb)
{
	const uint32 flags = B_LENDIAN_TO_HOST_INT32(trb->flags);
	const uint8 endpointNumber = TRB_3_ENDPOINT_GET(flags),
		slot = TRB_3_SLOT_GET(flags);

	if (slot > fSlotCount) {
		TRACE_ERROR("invalid slot\n");
		return;
	}
	if (endpointNumber == 0 || endpointNumber >= XHCI_MAX_ENDPOINTS) {
		TRACE_ERROR("invalid endpoint\n");
		return;
	}

	xhci_device *device = &fDevices[slot];
	xhci_endpoint *endpoint = &device->endpoints[endpointNumber - 1];

	if (endpoint->trbs == NULL) {
		TRACE_ERROR("got TRB but endpoint is not allocated!\n");
		return;
	}

	// Use mutex_trylock first, in case we are in KDL.
	MutexLocker endpointLocker(endpoint->lock, mutex_trylock(&endpoint->lock) == B_OK);
	if (!endpointLocker.IsLocked()) {
		// We failed to get the lock. Most likely it was destroyed
		// while we were waiting for it.
		return;
	}

	TRACE("HandleTransferComplete: ed %" B_PRIu32 ", status %" B_PRId32 "\n",
		  (flags & TRB_3_EVENT_DATA_BIT), trb->status);

	uint8 completionCode = TRB_2_COMP_CODE_GET(trb->status);
	const uint8 eventCompletionCode = completionCode;

	if (completionCode == COMP_RING_OVERRUN || completionCode == COMP_RING_UNDERRUN) {
		// These occur on isochronous endpoints when there is no TRB ready to be
		// executed at the appropriate time. (XHCI 1.2 § 4.10.3.1 p204.)
		endpoint->status = completionCode;
		return;
	}

	int32 remainder = TRB_2_REM_GET(trb->status), transferred = -1;
	if ((flags & TRB_3_EVENT_DATA_BIT) != 0) {
		// In the case of an Event Data TRB, value in the status field refers
		// to the actual number of bytes transferred across the whole TD.
		// (XHCI 1.2 § 6.4.2.1 Table 6-38 p478.)
		transferred = remainder;
		remainder = -1;
	} else {
		// This should only occur under error conditions, or for isochronous transfers.
		TRACE("got transfer event for a non-Event Data TRB!\n");

		if (completionCode == COMP_STOPPED_LENGTH_INVALID)
			remainder = -1;
	}

	if (completionCode != COMP_SUCCESS && completionCode != COMP_SHORT_PACKET
			&& completionCode != COMP_STOPPED && completionCode != COMP_STOPPED_LENGTH_INVALID) {
		// This runs once per transfer event, and an isochronous endpoint raises
		// one event per packet, so a single disturbance (an unplug, or a sample
		// rate change while the ring is live) produces thousands of identical
		// lines. With serial debug output each one blocks on the UART, which is
		// enough to livelock the machine. Log a given completion code at most
		// once per 100 ms, and say how many were folded in.
		const bigtime_t now = system_time();
		if (completionCode != fLastTransferErrorCode
				|| now - fLastTransferErrorLog >= 100000) {
			if (fSuppressedTransferErrors > 0) {
				TRACE_ALWAYS("(%" B_PRIu32 " further transfer errors "
					"suppressed)\n", fSuppressedTransferErrors);
				fSuppressedTransferErrors = 0;
			}
			TRACE_ALWAYS("transfer error on slot %" B_PRId8 " endpoint %"
				B_PRId8 ": %s\n", slot, endpointNumber,
				xhci_error_string(completionCode));
			fLastTransferErrorLog = now;
			fLastTransferErrorCode = completionCode;
		} else
			fSuppressedTransferErrors++;
	}

	phys_addr_t source = B_LENDIAN_TO_HOST_INT64(trb->address);
	if (source >= endpoint->trb_addr
			&& (source - endpoint->trb_addr) < (XHCI_ENDPOINT_RING_SIZE * sizeof(xhci_trb))) {
		// The "source" address points to a TRB on the ring.
		// See if we can figure out what it really corresponds to.
		const int64 offset = (source - endpoint->trb_addr) / sizeof(xhci_trb);
		const int32 type = TRB_3_TYPE_GET(endpoint->trbs[offset].flags);
		if (type == TRB_TYPE_EVENT_DATA || type == TRB_TYPE_LINK)
			source = B_LENDIAN_TO_HOST_INT64(endpoint->trbs[offset].address);
	}

	for (xhci_td *td = endpoint->td_list.Head(); td != NULL; td = endpoint->td_list.GetNext(td)) {
		int64 offset = (source - td->trb_addr) / sizeof(xhci_trb);
		if (offset < 0 || offset >= td->trb_count)
			continue;

		TRACE("HandleTransferComplete td %p trb %" B_PRId64 " found\n",
			td, offset);

		if (td->transfer != NULL && td->transfer->IsochronousData() != NULL) {
			usb_isochronous_data* isochronousData = td->transfer->IsochronousData();
			usb_iso_packet_descriptor& descriptor = isochronousData->packet_descriptors[offset];
			if (transferred < 0)
				transferred = (TRB_2_BYTES_GET(td->trbs[offset].status) - remainder);
			descriptor.actual_length = transferred;
			descriptor.status = xhci_error_status(completionCode,
				(td->transfer->TransferPipe()->Direction() != Pipe::Out));

			// Don't double-report completion status.
			completionCode = COMP_SUCCESS;

			if (offset != (td->trb_used - 1)) {
				// We'll be sent here again.
				return;
			}

			// Compute the real transferred length.
			transferred = 0;
			for (int32 i = 0; i <= offset; i++) {
				usb_iso_packet_descriptor& descriptor = isochronousData->packet_descriptors[i];
				if (descriptor.status == B_NO_INIT) {
					// Assume success.
					descriptor.actual_length = descriptor.request_length;
					descriptor.status = B_OK;
				}
				transferred += descriptor.actual_length;
			}

			// Report the endpoint status (if any.)
			if (endpoint->status != 0) {
				completionCode = endpoint->status;
				endpoint->status = 0;
			}
		} else if (completionCode == COMP_STOPPED_LENGTH_INVALID) {
			// To determine transferred length, sum up the lengths of all TRBs
			// prior to the referenced one. (XHCI 1.2 § 4.6.9 p136.)
			transferred = 0;
			for (int32 i = 0; i < offset; i++)
				transferred += TRB_2_BYTES_GET(td->trbs[i].status);
		}

		// The TRB at offset trb_used will be the link TRB, which we do not
		// care about (and should not generate an interrupt at all.) We really
		// care about the properly last TRB, at index "count - 1", which the
		// Event Data TRB that _LinkDescriptorForPipe creates points to.
		//
		// But if we have an unsuccessful completion code, the transfer
		// likely failed midway; so just accept it anyway.
		if (offset == (td->trb_used - 1) || completionCode != COMP_SUCCESS) {
			if (fBayTrail) {
				// Only genuine successes count as proof of recovery.
				_NoteTransferResult(endpoint, eventCompletionCode == COMP_SUCCESS
					|| eventCompletionCode == COMP_SHORT_PACKET);
			}
			_UnlinkDescriptorForPipe(td, endpoint);
			endpointLocker.Unlock();

			td->trb_completion_code = completionCode;
			td->td_transferred = transferred;
			td->trb_left = remainder;

			// add descriptor to finished list
			if (mutex_trylock(&fFinishedLock) != B_OK)
				mutex_lock(&fFinishedLock);
			fFinishedList.Add(td);
			mutex_unlock(&fFinishedLock);

			release_sem_etc(fFinishTransfersSem, 1, B_DO_NOT_RESCHEDULE);
			TRACE("HandleTransferComplete td %p done\n", td);
		} else {
			TRACE_ERROR("successful TRB 0x%" B_PRIxPHYSADDR " was found, but it wasn't "
				"the last in the TD!\n", source);
		}
		return;
	}
	if (fBayTrail && fRecoveryThread >= 0) {
		_HandleUnmatchedTransfer(endpoint, endpointLocker, eventCompletionCode,
			source);
		return;
	}

	TRACE_ERROR("TRB 0x%" B_PRIxPHYSADDR " was not found in the endpoint"
		" (slot %" B_PRIu8 " endpoint %" B_PRIu8 ": %s)!\n", source, slot,
		endpointNumber, xhci_error_string(eventCompletionCode));
}


// #pragma mark - Bay Trail stale-TRB recovery
//
// On Bay Trail, the xHC can keep reporting events for a TRB address that is no
// longer on the ring (ring dequeue desync). The matching transfer is then never
// completed and callers only recover via their own timeout, hitting the same
// desync again. We detect that per endpoint, try one deferred
// STOP/RESET/SET_TR_DEQUEUE recovery, and if the same stale event survives it,
// quarantine the endpoint (failing further submissions) until its pipe is
// re-created. Quarantining stops the endpoint before any TD is failed or freed.
// Endpoints being torn down are purged from the recovery queue first. A
// phantom COMP_STOPPED with an empty ring is simply ignored.

static const bigtime_t kMaxStuckDuration = 15000000;		// 15s
static const bigtime_t kChronicCycleWindow = 60000000;		// 60s
static const uint32 kChronicCycleThreshold = 5;
static const uint32 kRecoveryValidationCompletions = 3;


bool
XHCI::_IsRecoveryPending(xhci_endpoint* endpoint)
{
	bool pending = false;

	mutex_lock(&fRecoveryLock);
	if (fRecoveryRunning == endpoint)
		pending = true;
	else {
		for (uint32 i = 0, index = fRecoveryHead; i < fRecoveryCount; i++) {
			if (fRecoveryQueue[index] == endpoint) {
				pending = true;
				break;
			}
			index = (index + 1) % XHCI_MAX_RECOVERY_REQUESTS;
		}
	}
	mutex_unlock(&fRecoveryLock);

	return pending;
}


void
XHCI::_StartEndpointRecovery(xhci_endpoint* endpoint, MutexLocker& locker,
	phys_addr_t source)
{
	TRACE_ERROR("endpoint %p: queueing deferred endpoint recovery\n", endpoint);

	endpoint->recoveryAttempted = true;
	endpoint->validationCount = 0;
	endpoint->firstFailTime = system_time();
	endpoint->lastFailedTrb = source;

	locker.Unlock();
	QueueEndpointRecovery(endpoint);
}


/*! Marks the endpoint unusable and hands it to the recovery thread. Unlocks
	*\a locker.

	The TDs are deliberately not touched here: the controller may still be
	walking the ring (and DMAing into the transfers' buffers), so they may only
	be failed and freed once the endpoint has been stopped. RecoverEndpoint()
	does that, and keeps them linked if the stop fails. The flag is set under
	the endpoint lock, so _LinkDescriptorForPipe() cannot link a TD behind the
	drain.
*/
void
XHCI::_QuarantineEndpoint(xhci_endpoint* endpoint, MutexLocker& locker)
{
	TRACE_ALWAYS("endpoint %p: stale TRB survived recovery; quarantined\n",
		endpoint);
	endpoint->quarantined = true;

	locker.Unlock();
	QueueEndpointRecovery(endpoint);
}


/*! Called with the endpoint lock held (via \a locker) for an event that
	*matched no TD. May unlock \a locker.
*/
void
XHCI::_HandleUnmatchedTransfer(xhci_endpoint* endpoint, MutexLocker& locker,
	uint8 completionCode, phys_addr_t source)
{
	if (endpoint->quarantined || endpoint->tearingDown)
		return;

	const bigtime_t now = system_time();

	if (completionCode == COMP_STOPPED
			|| completionCode == COMP_STOPPED_LENGTH_INVALID) {
		// Phantom stop for the empty-ring sentinel: endpoint is still
		// Running, nothing to do. Must be checked before the recovery state.
		if (endpoint->used == 0)
		return;

		if (!endpoint->recoveryAttempted) {
			if (endpoint->device != NULL)
				_StartEndpointRecovery(endpoint, locker, source);
			} else if (!_IsRecoveryPending(endpoint)) {
				_QuarantineEndpoint(endpoint, locker);
			}
			return;
	}

	TRACE_ERROR("TRB 0x%" B_PRIxPHYSADDR " was not found in the endpoint!\n",
		source);

	// Track the time since the FIRST unresolved failure rather than an event
	// count in a fixed window: the real failure mode is the same stale TRB
	// repeating every few seconds, which a short window misses.
	bool sameTrb = false;
	if (endpoint->firstFailTime == 0) {
		endpoint->firstFailTime = now;
		endpoint->failureWindowStart = now;
		endpoint->failureCount = 1;
	} else {
		sameTrb = endpoint->lastFailedTrb == source;
		if (endpoint->failureWindowStart == 0
				|| now - endpoint->failureWindowStart > kChronicCycleWindow) {
			endpoint->failureWindowStart = now;
			endpoint->failureCount = 1;
		} else if (sameTrb)
			endpoint->failureCount++;
		else
			endpoint->failureCount = 1;
	}
	endpoint->lastFailedTrb = source;

	if (endpoint->td_list.IsEmpty())
		return;

	if (endpoint->recoveryAttempted && sameTrb && !_IsRecoveryPending(endpoint)) {
		_QuarantineEndpoint(endpoint, locker);
		return;
	}

	const bool chronic = endpoint->failureCount >= kChronicCycleThreshold
		&& now - endpoint->failureWindowStart <= kChronicCycleWindow;
	if (now - endpoint->firstFailTime >= kMaxStuckDuration || chronic) {
		if (endpoint->recoveryAttempted)
			_QuarantineEndpoint(endpoint, locker);
		else
			_StartEndpointRecovery(endpoint, locker, source);
	}
}


/*! A TD match alone doesn't prove recovery worked; several genuine successful
	*completions are required before the failure state is cleared.
*/
void
XHCI::_NoteTransferResult(xhci_endpoint* endpoint, bool success)
{
	if (!success) {
		if (endpoint->recoveryAttempted)
			endpoint->validationCount = 0;
		return;
	}

	if (endpoint->recoveryAttempted) {
		if (++endpoint->validationCount < kRecoveryValidationCompletions)
			return;
		TRACE_ALWAYS("endpoint %p: recovery validated\n", endpoint);
		endpoint->recoveryAttempted = false;
	}

	endpoint->validationCount = 0;
	endpoint->firstFailTime = 0;
	endpoint->failureCount = 0;
	endpoint->lastFailedTrb = 0;
}


int32
XHCI::RecoveryThread(void* data)
{
	((XHCI*)data)->ProcessRecoveryRequests();
	return B_OK;
}


void
XHCI::QueueEndpointRecovery(xhci_endpoint* endpoint)
{
	if (_IsRecoveryPending(endpoint))
		return;

	mutex_lock(&fRecoveryLock);
	// tearingDown is only ever set under fRecoveryLock, so once
	// PurgeEndpointRecovery() has run nothing can be queued again.
	if (fStopThreads || endpoint->tearingDown
			|| fRecoveryCount == XHCI_MAX_RECOVERY_REQUESTS) {
		TRACE_ERROR("endpoint recovery unavailable for endpoint %p\n", endpoint);
		mutex_unlock(&fRecoveryLock);
		return;
	}

	fRecoveryQueue[(fRecoveryHead + fRecoveryCount) % XHCI_MAX_RECOVERY_REQUESTS]
		= endpoint;
	fRecoveryCount++;
	mutex_unlock(&fRecoveryLock);

	release_sem_etc(fRecoverySem, 1, B_DO_NOT_RESCHEDULE);
}


/*! Must be called before an endpoint is torn down or its device is cleaned
	up. Drops the endpoint's queued recovery requests, forbids new ones, and
	waits for one that is already running, so the recovery thread never
	touches an endpoint that is being (or has been) destroyed.
*/
void
XHCI::PurgeEndpointRecovery(xhci_endpoint* endpoint)
{
	mutex_lock(&fRecoveryLock);
	endpoint->tearingDown = true;

	uint32 kept = 0;
	for (uint32 i = 0; i < fRecoveryCount; i++) {
		xhci_endpoint* queued
			= fRecoveryQueue[(fRecoveryHead + i) % XHCI_MAX_RECOVERY_REQUESTS];
		if (queued != endpoint) {
			fRecoveryQueue[(fRecoveryHead + kept) % XHCI_MAX_RECOVERY_REQUESTS]
				= queued;
			kept++;
		}
	}
	fRecoveryCount = kept;

	// Recovery callbacks run after fRecoveryRunning is cleared, so a
	// callback-triggered teardown cannot deadlock here.
	while (fRecoveryRunning == endpoint) {
		mutex_unlock(&fRecoveryLock);
		snooze(1000);
		mutex_lock(&fRecoveryLock);
	}
	mutex_unlock(&fRecoveryLock);
	// _RecoverHaltedEndpoint() runs on the finisher thread and is not queued;
	// it checks tearingDown under this lock, so this waits out one in flight.
	mutex_lock(&fRecoveryCommandLock);
	mutex_unlock(&fRecoveryCommandLock);
	// The same for a CancelQueuedTransfers() that is still running.
	mutex_lock(&endpoint->resyncLock);
	mutex_unlock(&endpoint->resyncLock);
}


void
XHCI::ProcessRecoveryRequests()
{
	while (!fStopThreads) {
		if (acquire_sem(fRecoverySem) < B_OK)
			continue;

		for (;;) {
			xhci_endpoint* endpoint = NULL;

			mutex_lock(&fRecoveryLock);
			if (fRecoveryCount != 0) {
				endpoint = fRecoveryQueue[fRecoveryHead];
				fRecoveryHead = (fRecoveryHead + 1) % XHCI_MAX_RECOVERY_REQUESTS;
				fRecoveryCount--;
				fRecoveryRunning = endpoint;
			}
			mutex_unlock(&fRecoveryLock);

			if (endpoint == NULL)
				break;

			// as many as in CancelQueuedTransfers()
			Transfer* transfers[XHCI_MAX_TRANSFERS * 2];
			int32 transfersCount = 0;
			DoublyLinkedList<xhci_td> freedTDs;
			status_t status = RecoverEndpoint(endpoint, transfers,
				&transfersCount, freedTDs);

			// Quarantine while the endpoint is still protected from pipe
			// teardown; after clearing fRecoveryRunning it must not be touched.
			if (status != B_OK && status != B_NO_INIT) {
				TRACE_ERROR("endpoint %p recovery failed: %s; quarantining\n",
					endpoint, strerror(status));
				endpoint->quarantined = true;
			}

			mutex_lock(&fRecoveryLock);
			fRecoveryRunning = NULL;
			mutex_unlock(&fRecoveryLock);

			for (int32 i = 0; i < transfersCount; i++) {
				transfers[i]->Finished(B_CANCELED, 0);
				delete transfers[i];
			}

			// TDs linked while RecoverEndpoint() was stopping the endpoint
			// still have their transfers; cancel those as well.
			xhci_td* td;
			while ((td = freedTDs.RemoveHead()) != NULL) {
				if (td->transfer != NULL) {
					td->transfer->Finished(B_CANCELED, 0);
					delete td->transfer;
					td->transfer = NULL;
				}
				FreeDescriptor(td);
			}
		}
	}
}


/*! Like CancelQueuedTransfers(), but the transfer callbacks are left to the
	caller, and failures of the dequeue command are reported.

	\param transfers Receives the transfers queued when recovery started, and
		those linked since then if a command fails; it must have room for
		XHCI_MAX_TRANSFERS * 2.
	\param freedTDs Receives the TDs taken off the endpoint, for the caller
		to free. Those linked while the endpoint was being stopped still
		have their transfers, which the caller must cancel.
*/
status_t
XHCI::RecoverEndpoint(xhci_endpoint* endpoint, Transfer** transfers,
	int32* transfersCount, DoublyLinkedList<xhci_td>& freedTDs)
{
	if (endpoint->trbs == NULL || endpoint->device == NULL)
		return B_NO_INIT;

	MutexLocker recoveryLocker(fRecoveryCommandLock);
	MutexLocker resyncLocker(endpoint->resyncLock);
	MutexLocker endpointLocker(endpoint->lock);

	// As in CancelQueuedTransfers().
	endpoint->resyncing = true;

	*transfersCount = 0;
	take_transfers(endpoint, transfers, *transfersCount);

	endpointLocker.Unlock();

	status_t status = StopEndpoint(false, endpoint);
	if (status != B_OK && status != B_DEV_STALLED)
		status = StopEndpoint(false, endpoint);
	if (status == B_DEV_STALLED)
		status = ResetEndpoint(false, endpoint);

	endpointLocker.Lock();

	freedTDs.TakeFrom(&endpoint->td_list);

	if (status == B_OK) {
		clear_ring(endpoint);

		endpointLocker.Unlock();
		status = _SetEndpointDequeue(endpoint, endpoint->trb_addr);
		endpointLocker.Lock();
		if (status != B_OK) {
			// as in CancelQueuedTransfers()
			take_transfers(endpoint, transfers, *transfersCount);
			freedTDs.TakeFrom(&endpoint->td_list);
			clear_ring(endpoint);
		}
	} else {
		// Hardware may still reference these TDs; keep them.
		endpoint->td_list.TakeFrom(&freedTDs);
		// Those linked meanwhile still have their transfers. Nothing would
		// finish them, as the caller quarantines the endpoint.
		take_transfers(endpoint, transfers, *transfersCount);
	}

	// After a failure the caller quarantines the endpoint.
	endpoint->resyncing = false;
	if (status == B_OK && !endpoint->td_list.IsEmpty())
		Ring(endpoint->device->slot, endpoint->id + 1);

	return status;
}


void
XHCI::DumpRing(xhci_trb *trbs, uint32 size)
{
	if (!Lock()) {
		TRACE("Unable to get lock!\n");
		return;
	}

	for (uint32 i = 0; i < size; i++) {
		TRACE("command[%" B_PRId32 "] = %" B_PRId32 " (0x%016" B_PRIx64 ","
			" 0x%08" B_PRIx32 ", 0x%08" B_PRIx32 ")\n", i,
			TRB_3_TYPE_GET(B_LENDIAN_TO_HOST_INT32(trbs[i].flags)),
			trbs[i].address, trbs[i].status, trbs[i].flags);
	}

	Unlock();
}


status_t
XHCI::DoCommand(xhci_trb* trb)
{
	if (atomic_get(&fGone) != 0 || atomic_get(&fSuspended) != 0)
		return B_DEV_NOT_READY;

	if (!Lock()) {
		TRACE("Unable to get lock!\n");
		return B_ERROR;
	}
	if (atomic_get(&fGone) != 0 || atomic_get(&fSuspended) != 0) {
		Unlock();
		return B_DEV_NOT_READY;
	}

	QueueCommand(trb);
	Ring(0, 0);

	// Begin with a 50ms timeout.
	if (acquire_sem_etc(fCmdCompSem, 1, B_RELATIVE_TIMEOUT, 50 * 1000) != B_OK) {
		if (_ControllerGone()) {
			// no answer will ever come
			fCmdAddr = 0;
			Unlock();
			return B_DEV_NOT_READY;
		}

		// We've hit the timeout. In some error cases, interrupts are not
		// generated; so here we force the event ring to be polled once.
		release_sem(fEventSem);

		// Now try again, this time with a 750ms timeout.
		if (acquire_sem_etc(fCmdCompSem, 1, B_RELATIVE_TIMEOUT,
				750 * 1000) != B_OK) {
			TRACE("Unable to obtain fCmdCompSem!\n");
			fCmdAddr = 0;
			Unlock();
			return B_TIMED_OUT;
		}
	}

	// eat up sems that have been released by multiple interrupts
	int32 semCount = 0;
	get_sem_count(fCmdCompSem, &semCount);
	if (semCount > 0)
		acquire_sem_etc(fCmdCompSem, semCount, B_RELATIVE_TIMEOUT, 0);

	status_t status = B_OK;
	uint32 completionCode = TRB_2_COMP_CODE_GET(fCmdResult[0]);
	TRACE("command complete\n");
	if (completionCode != COMP_SUCCESS) {
		TRACE_ERROR("unsuccessful command %" B_PRId32 ", error %s (%" B_PRId32 ")\n",
			TRB_3_TYPE_GET(trb->flags), xhci_error_string(completionCode),
			completionCode);
		status = B_IO_ERROR;
	}

	trb->status = fCmdResult[0];
	trb->flags = fCmdResult[1];

	fCmdAddr = 0;
	Unlock();
	return status;
}


status_t
XHCI::Noop()
{
	TRACE("Issue No-Op\n");
	xhci_trb trb;
	trb.address = 0;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_CMD_NOOP);

	return DoCommand(&trb);
}


status_t
XHCI::EnableSlot(uint8* slot)
{
	TRACE("Enable Slot\n");
	xhci_trb trb;
	trb.address = 0;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_ENABLE_SLOT);

	status_t status = DoCommand(&trb);
	if (status != B_OK)
		return status;

	*slot = TRB_3_SLOT_GET(trb.flags);
	return *slot != 0 ? B_OK : B_BAD_VALUE;
}


status_t
XHCI::DisableSlot(uint8 slot)
{
	TRACE("Disable Slot\n");
	xhci_trb trb;
	trb.address = 0;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_DISABLE_SLOT) | TRB_3_SLOT(slot);

	return DoCommand(&trb);
}


status_t
XHCI::SetAddress(uint64 inputContext, bool bsr, uint8 slot)
{
	TRACE("Set Address\n");
	xhci_trb trb;
	trb.address = inputContext;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_ADDRESS_DEVICE) | TRB_3_SLOT(slot);

	if (bsr)
		trb.flags |= TRB_3_BSR_BIT;

	return DoCommand(&trb);
}


status_t
XHCI::ConfigureEndpoint(uint64 inputContext, bool deconfigure, uint8 slot)
{
	TRACE("Configure Endpoint\n");
	xhci_trb trb;
	trb.address = inputContext;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_CONFIGURE_ENDPOINT) | TRB_3_SLOT(slot);

	if (deconfigure)
		trb.flags |= TRB_3_DCEP_BIT;

	return DoCommand(&trb);
}


status_t
XHCI::EvaluateContext(uint64 inputContext, uint8 slot)
{
	TRACE("Evaluate Context\n");
	xhci_trb trb;
	trb.address = inputContext;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_EVALUATE_CONTEXT) | TRB_3_SLOT(slot);

	return DoCommand(&trb);
}


status_t
XHCI::ResetEndpoint(bool preserve, xhci_endpoint* endpoint)
{
	TRACE("Reset Endpoint\n");

	switch (_GetEndpointState(endpoint)) {
		case ENDPOINT_STATE_STOPPED:
			TRACE("Reset Endpoint: already stopped");
			return B_OK;
		case ENDPOINT_STATE_HALTED:
			TRACE("Reset Endpoint: warning, weird state!");
		default:
			break;
	}

	xhci_trb trb;
	trb.address = 0;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_RESET_ENDPOINT)
		| TRB_3_SLOT(endpoint->device->slot) | TRB_3_ENDPOINT(endpoint->id + 1);
	if (preserve)
		trb.flags |= TRB_3_PRSV_BIT;

	return DoCommand(&trb);
}


/*!	Whether an endpoint halted by an error other than a stall is worth a
	reset, see FinishTransfers().
*/
bool
XHCI::_MayRecoverHaltedEndpoint(xhci_endpoint* endpoint)
{
	xhci_device* device = endpoint->device;
	if (device == NULL || device->recovery_timed_out
		|| _GetEndpointState(endpoint) != ENDPOINT_STATE_HALTED) {
		return false;
	}

	const uint32 port = SLOT_1_RH_PORT_GET(
		_ReadContext(&device->device_ctx->slot.dwslot1));
	if (port >= 1 && port <= fPortCount
		&& (ReadOpReg(XHCI_PORTSC(port - 1)) & PS_CCS) == 0) {
		return false;
	}

	// A driver that waits before its next transfer, as usb_hid does after
	// an error, keeps its endpoint through a longer outage; one that sends
	// the next at once does not get this thread to spin.
	// The default control endpoint is exempt: its transfers time out, so it
	// cannot keep this thread busy, and a control request that fails twice
	// in a row (one error per stage) would else be left halted at once.
	const bigtime_t now = system_time();
	if (endpoint->id != 0 && endpoint->halt_errors >= XHCI_MAX_HALT_RECOVERIES
		&& now - endpoint->last_halt_recovery < XHCI_HALT_RECOVERY_INTERVAL) {
		TRACE_ALWAYS("endpoint %" B_PRIu32 " of slot %" B_PRIu8 " failed %d"
			" transfers in a row, leaving it halted\n",
			(uint32)endpoint->id + 1, device->slot, endpoint->halt_errors + 1);
		return false;
	}

	if (endpoint->halt_errors < 255)
		endpoint->halt_errors++;
	endpoint->last_halt_recovery = now;
	return true;
}


/*!	Takes an endpoint out of the Halted state right after the transfer that
	halted it has completed. Called from the finisher thread, which may wait on
	a command (the event thread may not: it is the one that processes the
	command's completion).

	A STALL -- or a babble or transaction error -- halts the endpoint, and only
	a Reset Endpoint command leaves that state (XHCI 1.2 § 4.8.3 p163). The
	failed transfer itself completes promptly with its error. If nothing resets
	the endpoint at that point, the device's NEXT transfer is queued on a halted
	endpoint, never runs, and waits out the whole control timeout (5 s,
	Pipe.cpp) before CancelQueuedTransfers() finally resets it.

	The ring is not cleared. The dequeue pointer is moved past the halted TD
	\a td, to where the next TD is (or will be) linked: after the reset it
	still points into the halted TD, whose TRBs are freed after this returns.
*/
void
XHCI::_RecoverHaltedEndpoint(xhci_endpoint* endpoint, xhci_td* td)
{
	// PurgeEndpointRecovery() takes this lock after it set tearingDown, so
	// the endpoint and its device stay while the commands run.
	MutexLocker recoveryLocker(fRecoveryCommandLock);
	xhci_device* device = endpoint->device;
	if (device == NULL || endpoint->tearingDown)
		return;

	MutexLocker resyncLocker(endpoint->resyncLock);
	MutexLocker endpointLocker(endpoint->lock);
	if (_GetEndpointState(endpoint) != ENDPOINT_STATE_HALTED)
		return;
	// The Link TRB at the end of the halted TD returns to its Event Data TRB
	// on the ring; _LinkDescriptorForPipe() put the next TD right after that.
	const phys_addr_t resume = B_LENDIAN_TO_HOST_INT64(
		td->trbs[td->trb_used].address) + sizeof(xhci_trb);
	const uint8 slot = device->slot;

	// Not held across the commands, as in CancelQueuedTransfers(). A halted
	// endpoint posts no transfer events, but a submitter may link a new TD
	// meanwhile; it goes at or after "resume", which is where the dequeue
	// pointer is set below. Its doorbell has to wait until then: after the
	// reset it would start the endpoint in the halted TD again.
	endpoint->resyncing = true;
	endpointLocker.Unlock();

	status_t status = ResetEndpoint(false, endpoint);
	if (status == B_OK)
		status = _SetEndpointDequeue(endpoint, resume);

	endpointLocker.Lock();
	endpoint->resyncing = false;
	if (status != B_OK) {
		// Leave it to the old path: the next transfer's timeout ends in
		// CancelQueuedTransfers(), which resets the endpoint as well.
		TRACE_ERROR("could not recover halted endpoint %" B_PRIu32 " on slot %"
			B_PRIu8 ": %s\n", (uint32)endpoint->id + 1, slot, strerror(status));
		if (status == B_TIMED_OUT)
			device->recovery_timed_out = true;
		return;
	}

	TRACE_ALWAYS("recovered halted endpoint %" B_PRIu32 " on slot %" B_PRIu8
		"\n", (uint32)endpoint->id + 1, slot);

	// Only ring if there is something to run. A doorbell on an empty ring
	// just moves the endpoint to Running, which the output context may not
	// show yet when the driver's CancelQueuedTransfers() that usually follows
	// a stall reads it (see _SetEndpointDequeue()).
	if (!endpoint->td_list.IsEmpty())
		Ring(slot, endpoint->id + 1);
}


/*!	Moves the dequeue pointer of an endpoint that has just been stopped or
	reset. StopEndpoint() sends no command when the output context reads
	Stopped, but on some controllers that state lags a doorbell ring by up to
	a few ms (Linux's xhci-ring.c notes the same). The endpoint is then
	Running, and Set TR Dequeue Pointer fails with a Context State Error
	(XHCI 1.2 § 4.6.10 p142). Software and controller would then disagree
	about the ring position, and the next transfer would wait out its
	timeout. So stop the endpoint for real and try again, for about 100 ms.

	The caller must not hold the endpoint's lock, or the event thread could
	not get past a transfer event to the completion of the command.
*/
status_t
XHCI::_SetEndpointDequeue(xhci_endpoint* endpoint, phys_addr_t dequeue)
{
	const uint8 slot = endpoint->device->slot;
	uint8 completionCode;
	status_t status = SetTRDequeue(dequeue, 0, endpoint->id + 1, slot,
		&completionCode);
	for (int32 i = 0; status == B_IO_ERROR
			&& completionCode == COMP_CONTEXT_STATE && i < 10; i++) {
		status_t stopStatus = StopEndpoint(false, endpoint, true);
		if (stopStatus == B_DEV_STALLED)
			stopStatus = ResetEndpoint(false, endpoint);
		if (stopStatus != B_OK) {
			// While the endpoint is still starting, Stop Endpoint fails with
			// a Context State Error as well.
			snooze(10000);
		}

		status = SetTRDequeue(dequeue, 0, endpoint->id + 1, slot,
			&completionCode);
	}

	if (status != B_OK) {
		TRACE_ERROR("could not set the dequeue pointer of endpoint %" B_PRIu32
			" on slot %" B_PRIu8 ": %s\n", (uint32)endpoint->id + 1, slot,
			strerror(status));
	}
	return status;
}


/*!	With \a force, the command is sent even if the output context reads
	Stopped, which may be stale (see _SetEndpointDequeue()).
*/
status_t
XHCI::StopEndpoint(bool suspend, xhci_endpoint* endpoint, bool force)
{
	TRACE("Stop Endpoint\n");

	switch (_GetEndpointState(endpoint)) {
		case ENDPOINT_STATE_HALTED:
			TRACE("Stop Endpoint: error, halted");
			return B_DEV_STALLED;
		case ENDPOINT_STATE_STOPPED:
			if (force)
				break;
			TRACE("Stop Endpoint: already stopped");
			return B_OK;
		default:
			break;
	}

	xhci_trb trb;
	trb.address = 0;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_STOP_ENDPOINT)
		| TRB_3_SLOT(endpoint->device->slot) | TRB_3_ENDPOINT(endpoint->id + 1);
	if (suspend)
		trb.flags |= TRB_3_SUSPEND_ENDPOINT_BIT;

	return DoCommand(&trb);
}


/*!	\a completionCode, if given, is set to the command's completion code when
	the command failed with one (B_IO_ERROR), to 0 otherwise.
*/
status_t
XHCI::SetTRDequeue(uint64 dequeue, uint16 stream, uint8 endpoint, uint8 slot,
	uint8* completionCode)
{
	TRACE("Set TR Dequeue\n");
	xhci_trb trb;
	trb.address = dequeue | ENDPOINT_2_DCS_BIT;
		// The DCS bit is copied from the address field as in ConfigureEndpoint.
		// (XHCI 1.2 § 4.6.10 p142.)
	trb.status = TRB_2_STREAM(stream);
	trb.flags = TRB_3_TYPE(TRB_TYPE_SET_TR_DEQUEUE)
		| TRB_3_SLOT(slot) | TRB_3_ENDPOINT(endpoint);

	status_t status = DoCommand(&trb);
	if (completionCode != NULL) {
		*completionCode = status == B_IO_ERROR
			? TRB_2_COMP_CODE_GET(trb.status) : 0;
	}
	return status;
}


status_t
XHCI::ResetDevice(uint8 slot)
{
	TRACE("Reset Device\n");
	xhci_trb trb;
	trb.address = 0;
	trb.status = 0;
	trb.flags = TRB_3_TYPE(TRB_TYPE_RESET_DEVICE) | TRB_3_SLOT(slot);

	return DoCommand(&trb);
}


int32
XHCI::EventThread(void* data)
{
	((XHCI *)data)->CompleteEvents();
	return B_OK;
}


void
XHCI::CompleteEvents()
{
	while (!fStopThreads) {
		if (acquire_sem(fEventSem) < B_OK)
			continue;

		// eat up sems that have been released by multiple interrupts
		int32 semCount = 0;
		get_sem_count(fEventSem, &semCount);
		if (semCount > 0)
			acquire_sem_etc(fEventSem, semCount, B_RELATIVE_TIMEOUT, 0);

		ProcessEvents();
	}
}


void
XHCI::ProcessEvents()
{
	// Use mutex_trylock first, in case we are in KDL.
	MutexLocker locker(fEventLock, mutex_trylock(&fEventLock) == B_OK);
	if (!locker.IsLocked()) {
		// We failed to get the lock. This really should not happen.
		TRACE_ERROR("failed to acquire event lock!\n");
		return;
	}

	uint16 i = fEventIdx;
	uint8 j = fEventCcs;
	uint8 t = 2;
	uint16 handled = 0;

	while (1) {
		uint32 temp = B_LENDIAN_TO_HOST_INT32(fEventRing[i].flags);
		uint8 event = TRB_3_TYPE_GET(temp);
		TRACE("event[%u] = %u (0x%016" B_PRIx64 " 0x%08" B_PRIx32 " 0x%08"
			B_PRIx32 ")\n", i, event, fEventRing[i].address,
			fEventRing[i].status, B_LENDIAN_TO_HOST_INT32(fEventRing[i].flags));
		uint8 k = (temp & TRB_3_CYCLE_BIT) ? 1 : 0;
		if (j != k)
			break;

		// The event is valid; only now read the rest of it (and the data
		// the controller wrote before posting it).
		xhci_dma_read_barrier();

		switch (event) {
		case TRB_TYPE_COMMAND_COMPLETION:
			HandleCmdComplete(&fEventRing[i]);
			break;
		case TRB_TYPE_TRANSFER:
			HandleTransferComplete(&fEventRing[i]);
			break;
		case TRB_TYPE_PORT_STATUS_CHANGE:
			TRACE("port change detected\n");
			break;
		default:
			TRACE_ERROR("Unhandled event = %u\n", event);
			break;
		}

		i++;
		if (i == XHCI_MAX_EVENTS) {
			i = 0;
			j ^= 1;
			if (!--t)
				break;
		}

		// Under load new events can arrive as fast as they are handled. Give
		// the handled ones back now and then, or the ring runs full: the
		// controller stops working then, and QEMU drops the events. The busy
		// flag stays set, this loop is not done yet.
		if (++handled == XHCI_MAX_EVENTS / 4) {
			handled = 0;
			_SetEventDequeue(i, 0);
		}
	}

	fEventIdx = i;
	fEventCcs = j;

	_SetEventDequeue(i, ERDP_BUSY);
}


/*!	Tells the controller which events have been handled. \a flags may be
	ERDP_BUSY, which clears that flag.
*/
void
XHCI::_SetEventDequeue(uint16 index, uint32 flags)
{
	const uint64 addr = fErst->rs_addr + index * sizeof(xhci_trb);
	WriteRunReg32(XHCI_ERDP_LO(0), (uint32)addr | flags);
	WriteRunReg32(XHCI_ERDP_HI(0), (uint32)(addr >> 32));
}


int32
XHCI::FinishThread(void* data)
{
	((XHCI *)data)->FinishTransfers();
	return B_OK;
}


void
XHCI::FinishTransfers()
{
	while (!fStopThreads) {
		if (acquire_sem(fFinishTransfersSem) < B_OK)
			continue;

		// eat up sems that have been released by multiple interrupts
		int32 semCount = 0;
		get_sem_count(fFinishTransfersSem, &semCount);
		if (semCount > 0)
			acquire_sem_etc(fFinishTransfersSem, semCount, B_RELATIVE_TIMEOUT, 0);

		mutex_lock(&fFinishedLock);
		TRACE("finishing transfers\n");
		while (!fFinishedList.IsEmpty()) {
			xhci_td* td = fFinishedList.RemoveHead();
			mutex_unlock(&fFinishedLock);

			TRACE("finishing transfer td %p\n", td);

			Transfer* transfer = td->transfer;
			if (transfer == NULL) {
				// No transfer? Quick way out.
				FreeDescriptor(td);
				mutex_lock(&fFinishedLock);
				continue;
			}

			bool directionIn = (transfer->TransferPipe()->Direction() != Pipe::Out);

			const uint8 completionCode = td->trb_completion_code;
			status_t callbackStatus = xhci_error_status(completionCode, directionIn);

			// A STALL halts the endpoint, and the halt must be cleared
			// before the endpoint can run anything again. This is the
			// only place that can do it in time: before the callback, so a
			// caller that immediately sends its next request finds a working
			// endpoint. See _RecoverHaltedEndpoint().
			//
			// Babble and transaction errors halt the endpoint too, and
			// usb_hid and the network drivers queue their next transfer
			// without a timeout: after one glitch on the bus the device was
			// silent until it was plugged in again. But an unplug produces
			// them as well, in a burst, and each command to a slot that is
			// gone fails only after DoCommand()'s ~800 ms of timeouts, all on
			// this thread. So they are reset only while that is worth it, see
			// _MayRecoverHaltedEndpoint().
			xhci_endpoint* endpoint = (xhci_endpoint*)
				transfer->TransferPipe()->ControllerCookie();
			if (endpoint != NULL) {
				if (completionCode == COMP_SUCCESS
					|| completionCode == COMP_SHORT_PACKET) {
					endpoint->halt_errors = 0;
				} else if (transfer->IsochronousData() == NULL
					&& (completionCode == COMP_STALL
						|| _MayRecoverHaltedEndpoint(endpoint))) {
					_RecoverHaltedEndpoint(endpoint, td);
				}
			}

			size_t actualLength = transfer->FragmentLength();
			if (completionCode != COMP_SUCCESS) {
				actualLength = td->td_transferred;
				if (td->td_transferred == -1)
					actualLength = transfer->FragmentLength() - td->trb_left;
				TRACE("transfer not successful, actualLength=%" B_PRIuSIZE "\n",
					actualLength);
			}

			if (directionIn && actualLength > 0 && transfer->IsPhysical()) {
				// drop lines the CPU may have speculatively fetched meanwhile
				xhci_sync_physical_vectors(transfer->Vector(),
					transfer->VectorCount());
			}

			if (directionIn && actualLength > 0 && !transfer->IsPhysical()) {
				TRACE("copying in iov count %ld\n", transfer->VectorCount());
				status_t status = transfer->PrepareKernelAccess();
				if (status == B_OK) {
					ReadDescriptor(td, transfer->Vector(),
						transfer->VectorCount(), transfer->IsPhysical());
				} else {
					callbackStatus = status;
				}
			}

			FreeDescriptor(td);

			// this transfer may still have data left
			bool finished = true;
			transfer->AdvanceByFragment(actualLength);
			if (completionCode == COMP_SUCCESS
					&& transfer->FragmentLength() > 0) {
				TRACE("still %" B_PRIuSIZE " bytes left on transfer\n",
					transfer->FragmentLength());
				callbackStatus = SubmitTransfer(transfer);
				finished = (callbackStatus != B_OK);
			}
			if (finished) {
				// The actualLength was already handled in AdvanceByFragment.
				transfer->Finished(callbackStatus, 0);
				delete transfer;
			}

			mutex_lock(&fFinishedLock);
		}
		mutex_unlock(&fFinishedLock);
	}
}


inline void
XHCI::WriteOpReg(uint32 reg, uint32 value)
{
	*(volatile uint32 *)(fRegisters + fOperationalRegisterOffset + reg) = value;
}


inline uint32
XHCI::ReadOpReg(uint32 reg)
{
	return *(volatile uint32 *)(fRegisters + fOperationalRegisterOffset + reg);
}


inline status_t
XHCI::WaitOpBits(uint32 reg, uint32 mask, uint32 expected, bigtime_t timeout)
{
	bigtime_t start = system_time();
	bool reported = false;
	uint32 value = ReadOpReg(reg);
	while ((value & mask) != expected) {
		snooze(1000);
		value = ReadOpReg(reg);
		bigtime_t waited = system_time() - start;
		if (!reported && waited > 100000) {
			TRACE("delay waiting on reg 0x%" B_PRIX32 " match 0x%" B_PRIX32
				" (0x%" B_PRIX32 ")\n",	reg, expected, mask);
			reported = true;
		}
		if (waited > timeout) {
			TRACE_ERROR("timeout waiting on reg 0x%" B_PRIX32
				" match 0x%" B_PRIX32 " (0x%" B_PRIX32 "), value 0x%" B_PRIX32
				"\n", reg, expected, mask, value);
			return B_ERROR;
		}
	}
	return B_OK;
}


inline uint32
XHCI::ReadCapReg32(uint32 reg)
{
	return *(volatile uint32 *)(fRegisters + fCapabilityRegisterOffset + reg);
}


inline void
XHCI::WriteCapReg32(uint32 reg, uint32 value)
{
	*(volatile uint32 *)(fRegisters + fCapabilityRegisterOffset + reg) = value;
}


inline uint32
XHCI::ReadRunReg32(uint32 reg)
{
	return *(volatile uint32 *)(fRegisters + fRuntimeRegisterOffset + reg);
}


inline void
XHCI::WriteRunReg32(uint32 reg, uint32 value)
{
	*(volatile uint32 *)(fRegisters + fRuntimeRegisterOffset + reg) = value;
}


inline uint32
XHCI::ReadDoorReg32(uint32 reg)
{
	return *(volatile uint32 *)(fRegisters + fDoorbellRegisterOffset + reg);
}


inline void
XHCI::WriteDoorReg32(uint32 reg, uint32 value)
{
	*(volatile uint32 *)(fRegisters + fDoorbellRegisterOffset + reg) = value;
}


inline addr_t
XHCI::_OffsetContextAddr(addr_t p)
{
	if (fContextSizeShift == 1) {
		// each structure is page aligned, each pointer is 32 bits aligned
		uint32 offset = p & ((B_PAGE_SIZE - 1) & ~31U);
		p += offset;
	}
	return p;
}

inline uint32
XHCI::_ReadContext(uint32* p)
{
	p = (uint32*)_OffsetContextAddr((addr_t)p);
	return *p;
}


inline void
XHCI::_WriteContext(uint32* p, uint32 value)
{
	p = (uint32*)_OffsetContextAddr((addr_t)p);
	*p = value;
}


inline uint64
XHCI::_ReadContext(uint64* p)
{
	p = (uint64*)_OffsetContextAddr((addr_t)p);
	return *p;
}


inline void
XHCI::_WriteContext(uint64* p, uint64 value)
{
	p = (uint64*)_OffsetContextAddr((addr_t)p);
	*p = value;
}
