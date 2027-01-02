/*
 * Copyright 2003-2008, Marcus Overhagen. All rights reserved.
 * Copyright 2005-2008, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 *
 * Distributed under the terms of the MIT License.
 */


#include <debug.h>
#include <stdlib.h>
#include <string.h>
#include <KernelExport.h>
#include <kdevice_manager.h>
#include <util/kernel_cpp.h>
#include <util/AutoLock.h>

#define __HAIKU_PCI_BUS_MANAGER_TESTING 1
#include <PCI.h>
#include <arch/generic/msi.h>
#if defined(__i386__) || defined(__x86_64__)
#include <arch/x86/msi.h>
#include "../../busses/pci/x86/PCI_x86.h"
#endif

#include "pci_fixup.h"
#include "pci_info.h"
#include "pci_private.h"
#include <ACPI.h>
#include <safemode.h>
#include <safemode_defs.h>

#include "pci.h"
#include "pci_aspm_logic.h"


#define TRACE_CAP(x...) dprintf(x)
#define FLOW(x...)
//#define FLOW(x...) dprintf(x)

#define PCI_MAX_ENUMERATION_DEPTH 16


PCI *gPCI;

#if defined(__i386__) || defined(__x86_64__)
static spinlock sEarlyConfigAccessLock = B_SPINLOCK_INITIALIZER;
#endif


static inline bool
bus_number_used(const uint32 *usedBuses, uint32 bus)
{
	return (usedBuses[bus / 32] & (1UL << (bus % 32))) != 0;
}


static inline void
mark_bus_number_used(uint32 *usedBuses, uint32 bus)
{
	usedBuses[bus / 32] |= 1UL << (bus % 32);
}


struct bridge_bus_windows {
	bool present[256];
	uint8 subordinate[256];
};


static bool
is_valid_bridge_bus_window(uint8 bus, uint8 secondaryBus,
	uint8 subordinateBus)
{
	return secondaryBus > bus && secondaryBus <= subordinateBus;
}


// #pragma mark bus manager exports


long
pci_get_nth_pci_info(long index, pci_info *outInfo)
{
	return gPCI->GetNthInfo(index, outInfo);
}


uint32
pci_read_config(uint8 virtualBus, uint8 device, uint8 function, uint16 offset,
	uint8 size)
{
#if defined(__i386__) || defined(__x86_64__)
	// On some x86 machines, ACPI initialization accesses PCI configuration space,
	// but PCI won't be initialized then, as ECAM depends on ACPI being initialized.
	// To break the circular dependency, access config space directly.
	if (gPCI->_GetDomainData(0) == NULL) {
		if (offset > 0xff)
			return (uint32)-1;

		InterruptsSpinLocker _(sEarlyConfigAccessLock);
		pci_write_io_32(PCI_MECH1_REQ_PORT,
			PCI_MECH1_REQ_DATA(virtualBus, device, function, offset));
		switch (size) {
			case 1:
				return pci_read_io_8(PCI_MECH1_DATA_PORT + (offset & 3));
			case 2:
				return pci_read_io_16(PCI_MECH1_DATA_PORT + (offset & 3));
			case 4:
				return pci_read_io_32(PCI_MECH1_DATA_PORT);
		}
		return (uint32)-1;
	}
#endif

	uint8 bus;
	uint8 domain;
	uint32 value;
	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return (uint32)-1;

	if (gPCI->ReadConfig(domain, bus, device, function, offset, size,
			&value) != B_OK)
		return (uint32)-1;

	return value;
}


void
pci_write_config(uint8 virtualBus, uint8 device, uint8 function, uint16 offset,
	uint8 size, uint32 value)
{
#if defined(__i386__) || defined(__x86_64__)
	if (gPCI->_GetDomainData(0) == NULL) {
		if (offset > 0xff)
			return;

		InterruptsSpinLocker _(sEarlyConfigAccessLock);
		pci_write_io_32(PCI_MECH1_REQ_PORT,
			PCI_MECH1_REQ_DATA(virtualBus, device, function, offset));
		switch (size) {
			case 1:
				pci_write_io_8(PCI_MECH1_DATA_PORT + (offset & 3), value);
				break;
			case 2:
				pci_write_io_16(PCI_MECH1_DATA_PORT + (offset & 3), value);
				break;
			case 4:
				pci_write_io_32(PCI_MECH1_DATA_PORT, value);
				break;
		}
		return;
	}
#endif

	uint8 bus;
	uint8 domain;
	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return;

	gPCI->WriteConfig(domain, bus, device, function, offset, size, value);
}


phys_addr_t
pci_ram_address(phys_addr_t childAdr)
{
	phys_addr_t hostAdr = 0;
#if defined(__i386__) || defined(__x86_64__)
	hostAdr = childAdr;
#else
	uint8 domain;
	pci_resource_range range;
	if (gPCI->LookupRange(B_IO_MEMORY, childAdr, domain, range) >= B_OK)
		hostAdr = childAdr - range.pci_address + range.host_address;
#endif
	//dprintf("pci_ram_address(%#" B_PRIx64 ") -> %#" B_PRIx64 "\n", childAdr, hostAdr);
	return hostAdr;
}


status_t
pci_find_capability(uint8 virtualBus, uint8 device, uint8 function,
	uint8 capID, uint8 *offset)
{
	uint8 bus;
	uint8 domain;
	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return B_ERROR;

	return gPCI->FindCapability(domain, bus, device, function, capID, offset);
}


status_t
pci_find_extended_capability(uint8 virtualBus, uint8 device, uint8 function,
	uint16 capID, uint16 *offset)
{
	uint8 bus;
	uint8 domain;
	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return B_ERROR;

	return gPCI->FindExtendedCapability(domain, bus, device, function, capID,
		offset);
}


status_t
pci_reserve_device(uchar virtualBus, uchar device, uchar function,
	const char *driverName, void *nodeCookie)
{
	status_t status;
	uint8 bus;
	uint8 domain;
	TRACE(("pci_reserve_device(%d, %d, %d, %s)\n", virtualBus, device, function,
		driverName));

	/*
	 * we add 2 nodes to the PCI devices, one with constant attributes,
	 * so adding for another driver fails, and a subnode with the
	 * driver-provided informations.
	 */

	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return B_ERROR;

	//TRACE(("%s(%d [%d:%d], %d, %d, %s, %p)\n", __FUNCTION__, virtualBus,
	//	domain, bus, device, function, driverName, nodeCookie));

	device_attr matchThis[] = {
		// info about device
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "pci"}},

		// location on PCI bus
		{B_PCI_DEVICE_DOMAIN, B_UINT8_TYPE, {.ui8 = domain}},
		{B_PCI_DEVICE_BUS, B_UINT8_TYPE, {.ui8 = bus}},
		{B_PCI_DEVICE_DEVICE, B_UINT8_TYPE, {.ui8 = device}},
		{B_PCI_DEVICE_FUNCTION, B_UINT8_TYPE, {.ui8 = function}},
		{NULL}
	};
	device_attr legacyAttrs[] = {
		// info about device
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "legacy_driver"}},
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "Legacy Driver Reservation"}},
		{NULL}
	};
	device_attr drvAttrs[] = {
		// info about device
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "legacy_driver"}},
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = driverName}},
		{"legacy_driver", B_STRING_TYPE, {.string = driverName}},
		{"legacy_driver_cookie", B_UINT64_TYPE, {.ui64 = (uint64)nodeCookie}},
		{NULL}
	};
	device_node *node, *legacy;

	// the device must not leave between its reservation and the note of it
	RecursiveLocker locker(device_manager_get_lock());

	status = B_DEVICE_NOT_FOUND;
	device_node *root_pci_node = gPCI->_GetDomainData(domain)->root_node;

	node = NULL;
	if (gDeviceManager->get_next_child_node(root_pci_node,
		matchThis, &node) < B_OK) {
		goto err1;
	}

	// common API for all legacy modules ?
	//status = legacy_driver_register(node, driverName, nodeCookie, PCI_LEGACY_DRIVER_MODULE_NAME);

	status = gDeviceManager->register_node(node, PCI_LEGACY_DRIVER_MODULE_NAME,
		legacyAttrs, NULL, &legacy);
	if (status < B_OK)
		goto err2;

	status = gDeviceManager->register_node(legacy, PCI_LEGACY_DRIVER_MODULE_NAME,
		drvAttrs, NULL, NULL);
	if (status < B_OK)
		goto err3;

	gDeviceManager->put_node(node);

	{
		PCIDev* dev = gPCI->FindDevice(domain, bus, device, function);
		if (dev != NULL) {
			atomic_set(&dev->reserved, 1);
			if (dev->info.class_base == PCI_network)
				pci_note_reserving_driver(driverName);
		}
	}
	return B_OK;

err3:
	gDeviceManager->unregister_node(legacy);
err2:
	gDeviceManager->put_node(node);
err1:
	TRACE(("pci_reserve_device for driver %s failed: %s\n", driverName,
		strerror(status)));
	return status;
}


status_t
pci_unreserve_device(uchar virtualBus, uchar device, uchar function,
	const char *driverName, void *nodeCookie)
{
	status_t status;
	uint8 bus;
	uint8 domain;
	TRACE(("pci_unreserve_device(%d, %d, %d, %s)\n", virtualBus, device,
		function, driverName));

	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return B_ERROR;

	//TRACE(("%s(%d [%d:%d], %d, %d, %s, %p)\n", __FUNCTION__, virtualBus,
	//	domain, bus, device, function, driverName, nodeCookie));

	device_attr matchThis[] = {
		// info about device
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "pci"}},

		// location on PCI bus
		{B_PCI_DEVICE_DOMAIN, B_UINT8_TYPE, {.ui8 = domain}},
		{B_PCI_DEVICE_BUS, B_UINT8_TYPE, {.ui8 = bus}},
		{B_PCI_DEVICE_DEVICE, B_UINT8_TYPE, {.ui8 = device}},
		{B_PCI_DEVICE_FUNCTION, B_UINT8_TYPE, {.ui8 = function}},
		{NULL}
	};
	device_attr legacyAttrs[] = {
		// info about device
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "legacy_driver"}},
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "Legacy Driver Reservation"}},
		{NULL}
	};
	device_attr drvAttrs[] = {
		// info about device
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "legacy_driver"}},
		{"legacy_driver", B_STRING_TYPE, {.string = driverName}},
		{"legacy_driver_cookie", B_UINT64_TYPE, {.ui64 = (uint64)nodeCookie}},
		{NULL}
	};
	device_node *pci, *node, *legacy, *drv;

	// the next device must not take its place in between
	RecursiveLocker locker(device_manager_get_lock());

	status = B_DEVICE_NOT_FOUND;

	pci = gPCI->_GetDomainData(domain)->root_node;

	node = NULL;
	if (gDeviceManager->get_next_child_node(pci, matchThis, &node) < B_OK)
		goto err1;

	// common API for all legacy modules ?
	//status = legacy_driver_unregister(node, driverName, nodeCookie);

	legacy = NULL;
	if (gDeviceManager->get_next_child_node(node, legacyAttrs, &legacy) < B_OK)
		goto err2;

	drv = NULL;
	if (gDeviceManager->get_next_child_node(legacy, drvAttrs, &drv) < B_OK)
		goto err3;

	gDeviceManager->put_node(drv);
	status = gDeviceManager->unregister_node(drv);
	//dprintf("unreg:drv:%s\n", strerror(status));

	gDeviceManager->put_node(legacy);
	status = gDeviceManager->unregister_node(legacy);
	//dprintf("unreg:legacy:%s\n", strerror(status));
	// we'll get EBUSY here anyway...

	gDeviceManager->put_node(node);

	{
		PCIDev* dev = gPCI->FindDevice(domain, bus, device, function);
		if (dev != NULL)
			atomic_set(&dev->reserved, 0);
	}
	return B_OK;

err3:
	gDeviceManager->put_node(legacy);
err2:
	gDeviceManager->put_node(node);
err1:
	// the reservation of a device that went away left with its node
	if (pci_unreserve_removed_device(virtualBus, device, function) == B_OK)
		return B_OK;

	TRACE(("pci_unreserve_device for driver %s failed: %s\n", driverName,
		strerror(status)));
	return status;
}


status_t
pci_update_interrupt_line(uchar virtualBus, uchar device, uchar function,
	uchar newInterruptLineValue)
{
	uint8 bus;
	uint8 domain;
	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return B_ERROR;

	return gPCI->UpdateInterruptLine(domain, bus, device, function,
		newInterruptLineValue);
}


status_t
pci_get_powerstate(uchar virtualBus, uint8 device, uint8 function, uint8* state)
{
	uint8 bus;
	uint8 domain;
	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return B_ERROR;

	return gPCI->GetPowerstate(domain, bus, device, function, state);
}


status_t
pci_set_powerstate(uchar virtualBus, uint8 device, uint8 function, uint8 newState)
{
	uint8 bus;
	uint8 domain;
	if (gPCI->ResolveVirtualBus(virtualBus, &domain, &bus) != B_OK)
		return B_ERROR;

	return gPCI->SetPowerstate(domain, bus, device, function, newState);
}


// used by pci_info.cpp print_info_basic()
void
__pci_resolve_virtual_bus(uint8 virtualBus, uint8 *domain, uint8 *bus)
{
	if (gPCI->ResolveVirtualBus(virtualBus, domain, bus) < B_OK)
		panic("ResolveVirtualBus failed");
}


// #pragma mark kernel debugger commands


static int
display_io(int argc, char **argv)
{
	int32 displayWidth;
	int32 itemSize;
	int32 num = 1;
	int address;
	int i = 1, j;

	switch (argc) {
	case 3:
		num = atoi(argv[2]);
	case 2:
		address = strtoul(argv[1], NULL, 0);
		break;
	default:
		kprintf("usage: %s <address> [num]\n", argv[0]);
		return 0;
	}

	// build the format string
	if (strcmp(argv[0], "inb") == 0 || strcmp(argv[0], "in8") == 0) {
		itemSize = 1;
		displayWidth = 16;
	} else if (strcmp(argv[0], "ins") == 0 || strcmp(argv[0], "in16") == 0) {
		itemSize = 2;
		displayWidth = 8;
	} else if (strcmp(argv[0], "inw") == 0 || strcmp(argv[0], "in32") == 0) {
		itemSize = 4;
		displayWidth = 4;
	} else {
		kprintf("display_io called in an invalid way!\n");
		return 0;
	}

	for (i = 0; i < num; i++) {
		if ((i % displayWidth) == 0) {
			int32 displayed = min_c(displayWidth, (num-i)) * itemSize;
			if (i != 0)
				kprintf("\n");

			kprintf("[0x%" B_PRIx32 "]  ", address + i * itemSize);

			if (num > displayWidth) {
				// make sure the spacing in the last line is correct
				for (j = displayed; j < displayWidth * itemSize; j++)
					kprintf(" ");
			}
			kprintf("  ");
		}

		switch (itemSize) {
			case 1:
				kprintf(" %02" B_PRIx8, pci_read_io_8(address + i * itemSize));
				break;
			case 2:
				kprintf(" %04" B_PRIx16, pci_read_io_16(address + i * itemSize));
				break;
			case 4:
				kprintf(" %08" B_PRIx32, pci_read_io_32(address + i * itemSize));
				break;
		}
	}

	kprintf("\n");
	return 0;
}


static int
write_io(int argc, char **argv)
{
	int32 itemSize;
	uint32 value;
	int address;
	int i = 1;

	if (argc < 3) {
		kprintf("usage: %s <address> <value> [value [...]]\n", argv[0]);
		return 0;
	}

	address = strtoul(argv[1], NULL, 0);

	if (strcmp(argv[0], "outb") == 0 || strcmp(argv[0], "out8") == 0) {
		itemSize = 1;
	} else if (strcmp(argv[0], "outs") == 0 || strcmp(argv[0], "out16") == 0) {
		itemSize = 2;
	} else if (strcmp(argv[0], "outw") == 0 || strcmp(argv[0], "out32") == 0) {
		itemSize = 4;
	} else {
		kprintf("write_io called in an invalid way!\n");
		return 0;
	}

	// skip cmd name and address
	argv += 2;
	argc -= 2;

	for (i = 0; i < argc; i++) {
		value = strtoul(argv[i], NULL, 0);
		switch (itemSize) {
			case 1:
				pci_write_io_8(address + i * itemSize, value);
				break;
			case 2:
				pci_write_io_16(address + i * itemSize, value);
				break;
			case 4:
				pci_write_io_32(address + i * itemSize, value);
				break;
		}
	}

	return 0;
}


static int
pcistatus(int argc, char **argv)
{
	for (uint32 domain = 0; ; domain++) {
		domain_data *data = gPCI->_GetDomainData(domain);
		if (data == NULL)
			break;

		gPCI->ClearDeviceStatus(data->bus, true);
	}

	return 0;
}


static int
pcirefresh(int argc, char **argv)
{
	gPCI->RefreshDeviceInfo();
	pci_print_info();
	return 0;
}


// #pragma mark bus manager init/uninit


status_t
pci_init(void)
{
	gPCI = new PCI;

	add_debugger_command("inw", &display_io, "dump io words (32-bit)");
	add_debugger_command("in32", &display_io, "dump io words (32-bit)");
	add_debugger_command("ins", &display_io, "dump io shorts (16-bit)");
	add_debugger_command("in16", &display_io, "dump io shorts (16-bit)");
	add_debugger_command("inb", &display_io, "dump io bytes (8-bit)");
	add_debugger_command("in8", &display_io, "dump io bytes (8-bit)");

	add_debugger_command("outw", &write_io, "write io words (32-bit)");
	add_debugger_command("out32", &write_io, "write io words (32-bit)");
	add_debugger_command("outs", &write_io, "write io shorts (16-bit)");
	add_debugger_command("out16", &write_io, "write io shorts (16-bit)");
	add_debugger_command("outb", &write_io, "write io bytes (8-bit)");
	add_debugger_command("out8", &write_io, "write io bytes (8-bit)");

	add_debugger_command("pcistatus", &pcistatus, "dump and clear pci device status registers");
	add_debugger_command("pcirefresh", &pcirefresh, "refresh and print all pci_info");

	return B_OK;
}


void
pci_uninit(void)
{
	delete gPCI;

	remove_debugger_command("outw", &write_io);
	remove_debugger_command("out32", &write_io);
	remove_debugger_command("outs", &write_io);
	remove_debugger_command("out16", &write_io);
	remove_debugger_command("outb", &write_io);
	remove_debugger_command("out8", &write_io);

	remove_debugger_command("inw", &display_io);
	remove_debugger_command("in32", &display_io);
	remove_debugger_command("ins", &display_io);
	remove_debugger_command("in16", &display_io);
	remove_debugger_command("inb", &display_io);
	remove_debugger_command("in8", &display_io);

	remove_debugger_command("pcistatus", &pcistatus);
	remove_debugger_command("pcirefresh", &pcirefresh);
}


// #pragma mark PCI class


PCI::PCI()
	:
	fDomainCount(0),
	fBusEnumeration(false),
	fVirtualBusMap(),
	fNextVirtualBus(0)
{
	#if defined(__POWERPC__) || defined(__M68K__)
		fBusEnumeration = true;
	#endif
}


void
PCI::InitBus(PCIBus *bus)
{
	if (fBusEnumeration) {
		_EnumerateBus(bus->domain, 0, NULL, 0,
			_GetDomainData(bus->domain)->end_bus);
	} else {
		bridge_bus_windows windows = {};
		if (_ScanBridgeTopology(bus->domain, 0, false, &windows)) {
			dprintf("PCI: firmware left PCI bridges unassigned or circular, "
				"repairing bus assignments\n");
			_ScanBridgeTopology(bus->domain, 0, true, &windows);
		}
	}

	if (1) {
		_FixupDevices(bus->domain, 0);
	}

	_DiscoverBus(bus);
	_ConfigureBridges(bus);
	ClearDeviceStatus(bus, false);
	_RefreshDeviceInfo(bus);
	_ReserveBARs(bus);
	_AssignBARs(bus);
	_RefreshDeviceInfo(bus);
	_ConfigureASPM(bus);
}


PCI::~PCI()
{
}


status_t
PCI::_CreateVirtualBus(uint8 domain, uint8 bus, uint8 *virtualBus)
{
#if defined(__i386__) || defined(__x86_64__)

	// IA32 doesn't use domains
	if (domain)
		panic("PCI::CreateVirtualBus domain != 0");
	*virtualBus = bus;
	return B_OK;

#else

	if (fNextVirtualBus > 0xff)
		panic("PCI::CreateVirtualBus: virtual bus number space exhausted");

	uint16 value = domain << 8 | bus;

	for (VirtualBusMap::Iterator it = fVirtualBusMap.Begin();
		it != fVirtualBusMap.End(); ++it) {
		if (it->Value() == value) {
			*virtualBus = it->Key();
			FLOW("PCI::CreateVirtualBus: domain %d, bus %d already in map => "
				"virtualBus %d\n", domain, bus, *virtualBus);
			return B_OK;
		}
	}

	*virtualBus = fNextVirtualBus++;

	FLOW("PCI::CreateVirtualBus: domain %d, bus %d => virtualBus %d\n", domain,
		bus, *virtualBus);

	return fVirtualBusMap.Insert(*virtualBus, value);

#endif
}


status_t
PCI::ResolveVirtualBus(uint8 virtualBus, uint8 *domain, uint8 *bus)
{
#if defined(__i386__) || defined(__x86_64__)

	// IA32 doesn't use domains
	*bus = virtualBus;
	*domain = 0;
	return B_OK;

#else

	if (virtualBus >= fNextVirtualBus)
		return B_ERROR;

	uint16 value = fVirtualBusMap.Get(virtualBus);
	*domain = value >> 8;
	*bus = value & 0xff;
	return B_OK;

#endif
}


status_t
PCI::AddController(pci_controller_module_info *controller,
	void *controllerCookie, device_node *rootNode, domain_data **domainData)
{
	if (fDomainCount == MAX_PCI_DOMAINS)
		return B_ERROR;

	uint8 domain = fDomainCount;
	domain_data& data = fDomainData[domain];

	data.controller = controller;
	data.controller_cookie = controllerCookie;
	data.root_node = rootNode;

	data.bus = new(std::nothrow) PCIBus {
		.domain = domain,
		.io_window = PCIResourceWindow(),
		.memory_window = PCIResourceWindow(),
	};
	if (data.bus == NULL)
		return B_NO_MEMORY;

	// initialized later to avoid call back into controller at this point
	data.max_bus_devices = -1;

	fDomainCount++;

	InitDomainData(data);

	// Add resource ranges provided by the PCI controller
	// to bus 0. These ranges will later be split up and given to
	// devices in _ReserveBARs and _AssignBARs.
	for (int32 i = 0; i < data.ranges.Count(); i++) {
		const pci_resource_range curResource = data.ranges[i];

		PCIResourceWindow* window;
		if (curResource.type == B_IO_PORT)
			window = &data.bus->io_window;
		else
			window = &data.bus->memory_window;

		window->FreeResource(curResource);
	}

	InitBus(data.bus);
	if (data.controller->finalize != NULL)
		data.controller->finalize(data.controller_cookie);
	_RefreshDeviceInfo(data.bus);

	pci_print_info();

	*domainData = &data;
	return B_OK;
}


status_t
PCI::LookupRange(uint32 type, phys_addr_t pciAddr,
	uint8 &domain, pci_resource_range &range, uint8 **mappedAdr)
{
	for (uint8 curDomain = 0; curDomain < fDomainCount; curDomain++) {
		const auto &ranges = fDomainData[curDomain].ranges;

		for (int32 i = 0; i < ranges.Count(); i++) {
			const pci_resource_range curRange = ranges[i];
			if (curRange.type != type)
				continue;

			if (pciAddr >= curRange.pci_address
					&& pciAddr < (curRange.pci_address + curRange.size)) {
				domain = curDomain;
				range = curRange;
#if !(defined(__i386__) || defined(__x86_64__))
				if (type == B_IO_PORT && mappedAdr != NULL)
					*mappedAdr = fDomainData[curDomain].io_port_adr;
#endif
				return B_OK;
			}
		}
	}

	return B_ENTRY_NOT_FOUND;
}


void
PCI::InitDomainData(domain_data &data)
{
	int32 count;
	status_t status;

	pci_controller_module_info *ctrl = data.controller;
	void *ctrlCookie = data.controller_cookie;

	status = ctrl->get_max_bus_devices(ctrlCookie, &count);
	data.max_bus_devices = (status == B_OK) ? count : 0;
	data.start_bus = 0;
	data.end_bus = 0xff;
	if (ctrl->get_bus_range != NULL
		&& ctrl->get_bus_range(ctrlCookie, &data.start_bus, &data.end_bus) == B_OK
		&& data.start_bus > data.end_bus) {
		data.start_bus = 0;
		data.end_bus = 0xff;
	}

	pci_resource_range range;
	for (uint32 j = 0; ctrl->get_range(ctrlCookie, j, &range) >= B_OK; j++)
		data.ranges.Add(range);

#if !(defined(__i386__) || defined(__x86_64__))
	for (int32 i = 0; i < data.ranges.Count(); i++) {
		pci_resource_range &ioPortRange = data.ranges[i];
		if (ioPortRange.type != B_IO_PORT)
			continue;

		if (ioPortRange.size > 0) {
			data.io_port_area = map_physical_memory("PCI IO Ports",
				ioPortRange.host_address, ioPortRange.size, B_ANY_KERNEL_ADDRESS,
				B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void **)&data.io_port_adr);

			if (data.io_port_area < B_OK)
				data.io_port_adr = NULL;

			// TODO: Map other IO ports (if any.)
			break;
		}
	}
#endif
}


domain_data *
PCI::_GetDomainData(uint8 domain)
{
	if (domain >= fDomainCount)
		return NULL;

	return &fDomainData[domain];
}


int
PCI::_NumFunctions(uint8 domain, uint8 bus, uint8 device)
{
	uint8 type = ReadConfig(domain, bus, device,
		0, PCI_header_type, 1);
	return (type & PCI_multifunction) != 0 ? 8 : 1;
}


status_t
PCI::GetNthInfo(long index, pci_info *outInfo)
{
	long currentIndex = 0;

	for (uint32 domain = 0; domain < fDomainCount; domain++) {
		if (_GetNthInfo(fDomainData[domain].bus, &currentIndex, index, outInfo) >= B_OK)
			return B_OK;
	}

	return B_ERROR;
}


status_t
PCI::_GetNthInfo(PCIBus *bus, long *currentIndex, long wantIndex,
	pci_info *outInfo)
{
	// maps tree structure to linear indexed view
	PCIDev *dev = bus->child;
	while (dev) {
		if (!dev->no_address) {
			if (*currentIndex == wantIndex) {
				*outInfo = dev->info;
				return B_OK;
			}
			*currentIndex += 1;
		}
		if (dev->child && B_OK == _GetNthInfo(dev->child, currentIndex,
				wantIndex, outInfo))
			return B_OK;
		dev = dev->next;
	}

	return B_ERROR;
}


bool
PCI::_ScanBridgeTopology(uint8 domain, uint8 bus, bool assignInvalid,
	bridge_bus_windows *windows)
{
	uint8 busQueue[256];
	uint8 parentBus[256];
	uint8 parentDevice[256];
	uint8 parentFunction[256];
	bool hasParent[256] = {};
	uint32 queuedBuses[8] = {};
	int queueHead = 0;
	int queueTail = 0;
	bool invalidTopology = false;

	busQueue[queueTail++] = bus;
	mark_bus_number_used(queuedBuses, bus);

	while (queueHead < queueTail) {
		uint8 currentBus = busQueue[queueHead++];
		int maxBusDevices = _GetDomainData(domain)->max_bus_devices;

		for (int dev = 0; dev < maxBusDevices; dev++) {
			uint16 vendorID = ReadConfig(domain, currentBus, dev, 0,
				PCI_vendor_id, 2);
			if (vendorID == 0xffff)
				continue;

			int numFunctions = _NumFunctions(domain, currentBus, dev);
			for (int function = 0; function < numFunctions; function++) {
				uint16 deviceID = ReadConfig(domain, currentBus, dev, function,
					PCI_device_id, 2);
				if (deviceID == 0xffff)
					continue;

				uint8 baseClass = ReadConfig(domain, currentBus, dev, function,
					PCI_class_base, 1);
				uint8 subClass = ReadConfig(domain, currentBus, dev, function,
					PCI_class_sub, 1);
				uint8 headerType = ReadConfig(domain, currentBus, dev, function,
					PCI_header_type, 1) & PCI_header_type_mask;
				if (baseClass != PCI_bridge || subClass != PCI_pci
					|| headerType != PCI_header_type_PCI_to_PCI_bridge) {
					continue;
				}

				uint8 secondaryBus = ReadConfig(domain, currentBus, dev,
					function, PCI_secondary_bus, 1);
				uint8 subordinateBus = ReadConfig(domain, currentBus, dev,
					function, PCI_subordinate_bus, 1);
				bool valid = is_valid_bridge_bus_window(currentBus,
					secondaryBus, subordinateBus);
				bool duplicate = bus_number_used(queuedBuses, secondaryBus);
				if (valid && duplicate)
					valid = false;

				if (!valid) {
					invalidTopology = true;
					if (!assignInvalid) {
						dprintf("PCI: bridge %u:%u:%u has invalid bus window "
							"[%u-%u] on bus %u\n", currentBus, dev, function,
							secondaryBus, subordinateBus, currentBus);
						continue;
					}

					uint8 limit = _GetDomainData(domain)->end_bus;
					uint8 walkBus = currentBus;
					for (int level = 0; level < 256 && hasParent[walkBus];
							level++) {
						uint8 ancestorSubordinate = ReadConfig(domain,
							parentBus[walkBus], parentDevice[walkBus],
							parentFunction[walkBus], PCI_subordinate_bus, 1);
						if (ancestorSubordinate < limit)
							limit = ancestorSubordinate;
						walkBus = parentBus[walkBus];
					}

					uint32 unavailableBuses[8] = {};
					if (windows != NULL) {
						for (uint32 secondary = 1; secondary < 256;
								secondary++) {
							if (!windows->present[secondary])
								continue;
							uint8 end = windows->subordinate[secondary];
							if (secondary <= currentBus && currentBus <= end)
								continue;
							for (uint32 number = secondary; number <= end;
									number++) {
								mark_bus_number_used(unavailableBuses, number);
							}
						}
					}

					uint32 childBusNumber = (uint32)currentBus + 1;
					while (childBusNumber <= limit
							&& bus_number_used(unavailableBuses, childBusNumber)) {
						childBusNumber++;
					}

					uint32 availableEnd = childBusNumber;
					while (availableEnd < limit
							&& !bus_number_used(unavailableBuses, availableEnd + 1)) {
						availableEnd++;
					}

					if (childBusNumber > limit || childBusNumber > 0xff) {
						dprintf("PCI: no unused bus number inside bridge ancestors "
							"for bridge %u:%u:%u\n", currentBus, dev, function);
						continue;
					}

					uint8 childBus = (uint8)childBusNumber;
					uint16 command = ReadConfig(domain, currentBus, dev,
						function, PCI_command, 2);
					WriteConfig(domain, currentBus, dev, function, PCI_command,
						2, command & ~(PCI_command_io | PCI_command_memory
							| PCI_command_master));
					WriteConfig(domain, currentBus, dev, function,
						PCI_primary_bus, 1, currentBus);
					WriteConfig(domain, currentBus, dev, function,
						PCI_secondary_bus, 1, childBus);
					WriteConfig(domain, currentBus, dev, function,
						PCI_subordinate_bus, 1, (uint8)availableEnd);
					WriteConfig(domain, currentBus, dev, function, PCI_command,
						2, command);

					uint8 lastUsedBus = childBus;
					_EnumerateBus(domain, childBus, &lastUsedBus, 0,
						(uint8)availableEnd);
					WriteConfig(domain, currentBus, dev, function,
						PCI_subordinate_bus, 1, lastUsedBus);

					if (windows != NULL) {
						windows->present[childBus] = true;
						windows->subordinate[childBus] = lastUsedBus;
					}

					dprintf("PCI: assigned bus window [%u-%u] to bridge "
						"%u:%u:%u within available range [%u-%u]\n", childBus,
						lastUsedBus, currentBus, dev, function, childBus,
						(uint8)availableEnd);
					continue;
				}

				if (windows != NULL) {
					windows->present[secondaryBus] = true;
					windows->subordinate[secondaryBus] = subordinateBus;
				}

				if (queueTail >= 256)
					return true;
				mark_bus_number_used(queuedBuses, secondaryBus);
				busQueue[queueTail++] = secondaryBus;
				parentBus[secondaryBus] = currentBus;
				parentDevice[secondaryBus] = dev;
				parentFunction[secondaryBus] = function;
				hasParent[secondaryBus] = true;
			}
		}
	}

	return invalidTopology;
}


void
PCI::_EnumerateBus(uint8 domain, uint8 bus, uint8 *subordinateBus,
	uint8 depth, uint8 maxBus)
{
	TRACE(("PCI: EnumerateBus: domain %u, bus %u\n", domain, bus));

	int maxBusDevices = _GetDomainData(domain)->max_bus_devices;

	// step 1: disable all bridges on this bus
	for (int dev = 0; dev < maxBusDevices; dev++) {
		uint16 vendor_id = ReadConfig(domain, bus, dev, 0, PCI_vendor_id, 2);
		if (vendor_id == 0xffff)
			continue;

		int numFunctions = _NumFunctions(domain, bus, dev);
		for (int function = 0; function < numFunctions; function++) {
			uint16 device_id = ReadConfig(domain, bus, dev, function,
				PCI_device_id, 2);
			if (device_id == 0xffff)
				continue;

			uint8 baseClass = ReadConfig(domain, bus, dev, function,
				PCI_class_base, 1);
			uint8 subClass = ReadConfig(domain, bus, dev, function,
				PCI_class_sub, 1);
			if (baseClass != PCI_bridge || subClass != PCI_pci)
				continue;

			// skip incorrectly configured devices
			uint8 headerType = ReadConfig(domain, bus, dev, function,
				PCI_header_type, 1) & PCI_header_type_mask;
			if (headerType != PCI_header_type_PCI_to_PCI_bridge)
				continue;

			TRACE(("PCI: found PCI-PCI bridge: domain %u, bus %u, dev %u, func %u\n",
				domain, bus, dev, function));
			TRACE(("PCI: original settings: pcicmd %04" B_PRIx32 ", primary-bus "
				"%" B_PRIu32 ", secondary-bus %" B_PRIu32 ", subordinate-bus "
				"%" B_PRIu32 "\n",
				ReadConfig(domain, bus, dev, function, PCI_command, 2),
				ReadConfig(domain, bus, dev, function, PCI_primary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_secondary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_subordinate_bus, 1)));

			// disable decoding
			uint16 pcicmd;
			pcicmd = ReadConfig(domain, bus, dev, function, PCI_command, 2);
			pcicmd &= ~(PCI_command_io | PCI_command_memory
				| PCI_command_master);
			WriteConfig(domain, bus, dev, function, PCI_command, 2, pcicmd);

			// disable busses
			WriteConfig(domain, bus, dev, function, PCI_primary_bus, 1, 0);
			WriteConfig(domain, bus, dev, function, PCI_secondary_bus, 1, 0);
			WriteConfig(domain, bus, dev, function, PCI_subordinate_bus, 1, 0);

			TRACE(("PCI: disabled settings: pcicmd %04" B_PRIx32 ", primary-bus "
				"%" B_PRIu32 ", secondary-bus %" B_PRIu32 ", subordinate-bus "
				"%" B_PRIu32 "\n",
				ReadConfig(domain, bus, dev, function, PCI_command, 2),
				ReadConfig(domain, bus, dev, function, PCI_primary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_secondary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_subordinate_bus, 1)));
		}
	}

	uint8 lastUsedBusNumber = bus;

	// step 2: assign busses to all bridges, and enable them again
	for (int dev = 0; dev < maxBusDevices; dev++) {
		uint16 vendor_id = ReadConfig(domain, bus, dev, 0, PCI_vendor_id, 2);
		if (vendor_id == 0xffff)
			continue;

		int numFunctions = _NumFunctions(domain, bus, dev);
		for (int function = 0; function < numFunctions; function++) {
			uint16 deviceID = ReadConfig(domain, bus, dev, function,
				PCI_device_id, 2);
			if (deviceID == 0xffff)
				continue;

			uint8 baseClass = ReadConfig(domain, bus, dev, function,
				PCI_class_base, 1);
			uint8 subClass = ReadConfig(domain, bus, dev, function,
				PCI_class_sub, 1);
			if (baseClass != PCI_bridge || subClass != PCI_pci)
				continue;

			// skip incorrectly configured devices
			uint8 headerType = ReadConfig(domain, bus, dev, function,
				PCI_header_type, 1) & PCI_header_type_mask;
			if (headerType != PCI_header_type_PCI_to_PCI_bridge)
				continue;

			TRACE(("PCI: configuring PCI-PCI bridge: domain %u, bus %u, dev %u, func %u\n",
				domain, bus, dev, function));

			if (lastUsedBusNumber == 0xff || lastUsedBusNumber >= maxBus) {
				dprintf("PCI: no bus number available for bridge %u:%u:%u\n",
					bus, dev, function);
				continue;
			}

			if (depth >= PCI_MAX_ENUMERATION_DEPTH) {
				dprintf("PCI: enumeration depth limit reached at bridge %u:%u:%u\n",
					bus, dev, function);
				continue;
			}

			// open Scheunentor for enumerating the bus behind the bridge
			WriteConfig(domain, bus, dev, function, PCI_primary_bus, 1, bus);
			WriteConfig(domain, bus, dev, function, PCI_secondary_bus, 1,
				lastUsedBusNumber + 1);
			WriteConfig(domain, bus, dev, function, PCI_subordinate_bus, 1,
				maxBus);

			TRACE(("PCI: probing settings: pcicmd %04" B_PRIx32 ", primary-bus "
				"%" B_PRIu32 ", secondary-bus %" B_PRIu32 ", subordinate-bus "
				"%" B_PRIu32 "\n",
				ReadConfig(domain, bus, dev, function, PCI_command, 2),
				ReadConfig(domain, bus, dev, function, PCI_primary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_secondary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_subordinate_bus, 1)));

			// enumerate bus
			_EnumerateBus(domain, lastUsedBusNumber + 1, &lastUsedBusNumber,
				depth + 1, maxBus);

			// close Scheunentor
			WriteConfig(domain, bus, dev, function, PCI_subordinate_bus, 1, lastUsedBusNumber);

			TRACE(("PCI: configured settings: pcicmd %04" B_PRIx32 ", primary-bus "
				"%" B_PRIu32 ", secondary-bus %" B_PRIu32 ", subordinate-bus "
				"%" B_PRIu32 "\n",
				ReadConfig(domain, bus, dev, function, PCI_command, 2),
				ReadConfig(domain, bus, dev, function, PCI_primary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_secondary_bus, 1),
				ReadConfig(domain, bus, dev, function, PCI_subordinate_bus, 1)));
			}
	}
	if (subordinateBus)
		*subordinateBus = lastUsedBusNumber;

	TRACE(("PCI: EnumerateBus done: domain %u, bus %u, last used bus number %u\n", domain, bus, lastUsedBusNumber));
}


void
PCI::_FixupDevices(uint8 domain, uint8 bus)
{
	FLOW("PCI: FixupDevices domain %u, bus %u\n", domain, bus);

	int maxBusDevices = _GetDomainData(domain)->max_bus_devices;
	static int recursed = 0;

	if (recursed++ > 10) {
		// guard against buggy chipsets
		// XXX: is there any official limit ?
		dprintf("PCI: FixupDevices: too many recursions (buggy chipset?)\n");
		recursed--;
		return;
	}

	for (int dev = 0; dev < maxBusDevices; dev++) {
		uint16 vendorId = ReadConfig(domain, bus, dev, 0, PCI_vendor_id, 2);
		if (vendorId == 0xffff)
			continue;

		int numFunctions = _NumFunctions(domain, bus, dev);
		for (int function = 0; function < numFunctions; function++) {
			uint16 deviceId = ReadConfig(domain, bus, dev, function,
				PCI_device_id, 2);
			if (deviceId == 0xffff)
				continue;

			pci_fixup_device(this, domain, bus, dev, function);

			uint8 baseClass = ReadConfig(domain, bus, dev, function,
				PCI_class_base, 1);
			if (baseClass != PCI_bridge)
				continue;
			uint8 subClass = ReadConfig(domain, bus, dev, function,
				PCI_class_sub, 1);
			if (subClass != PCI_pci)
				continue;

			// some FIC motherboards have a buggy BIOS...
			// make sure the header type is correct for a bridge,
			uint8 headerType = ReadConfig(domain, bus, dev, function,
				PCI_header_type, 1) & PCI_header_type_mask;
			if (headerType != PCI_header_type_PCI_to_PCI_bridge) {
				dprintf("PCI: dom %u, bus %u, dev %2u, func %u, PCI bridge"
					" class but wrong header type 0x%02x, ignoring.\n",
					domain, bus, dev, function, headerType);
				continue;
			}


			int busBehindBridge = ReadConfig(domain, bus, dev, function,
				PCI_secondary_bus, 1);
			int subordinateBus = ReadConfig(domain, bus, dev, function,
				PCI_subordinate_bus, 1);
			if (!is_valid_bridge_bus_window(bus, busBehindBridge,
					subordinateBus)) {
				dprintf("PCI: FixupDevices: ignoring bridge %u:%u:%u with invalid "
					"bus window [%u-%u]\n", bus, dev, function, busBehindBridge,
					subordinateBus);
				continue;
			}

			TRACE(("PCI: FixupDevices: checking bus %d behind %04x:%04x\n",
				busBehindBridge, vendorId, deviceId));
			_FixupDevices(domain, busBehindBridge);
		}
	}
	recursed--;
}


static bool
pci_is_aspm_allowed()
{
	if (get_safemode_boolean(B_SAFEMODE_SAFE_MODE, false)
		|| get_safemode_boolean(B_SAFEMODE_DISABLE_ASPM, false)) {
		dprintf("PCI: ASPM disabled via safemode\n");
		return false;
	}

	// Respect ACPI FADT IA-PC Boot Architecture Flags bit 4 (NO_ASPM).
	// Fail closed if ACPI or FADT is unavailable so firmware opt-outs cannot
	// be bypassed.
	acpi_module_info* acpi = NULL;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK
		|| acpi == NULL) {
		dprintf("PCI: ASPM skipped (ACPI module unavailable)\n");
		return false;
	}

	void* fadt = NULL;
	bool allowed = false;
	if (acpi->get_table("FACP", 0, &fadt) == B_OK && fadt != NULL) {
		const uint8* bytes = (const uint8*)fadt;
		uint32 length = (uint32)bytes[4] | ((uint32)bytes[5] << 8)
			| ((uint32)bytes[6] << 16) | ((uint32)bytes[7] << 24);
		if (length >= 111) {
			uint16 bootFlags = (uint16)bytes[109]
				| ((uint16)bytes[110] << 8);
			if ((bootFlags & 0x0010u) != 0)
				dprintf("PCI: ASPM disabled by ACPI FADT NO_ASPM flag\n");
			else
				allowed = true;
		}
	}
	put_module(B_ACPI_MODULE_NAME);
	return allowed;
}


void
PCI::_ConfigureASPM(PCIBus *bus)
{
	if (bus == NULL)
		return;

	if (bus->parent == NULL && !pci_is_aspm_allowed())
		return;

	bool allowL1 = get_safemode_boolean(B_SAFEMODE_ENABLE_ASPM_L1, false);

	for (PCIDev *dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->child == NULL)
			continue;

		uint8 parentCap = 0;
		if (FindCapability(dev, PCI_cap_id_pcie, &parentCap) == B_OK
			&& parentCap <= PCIE_CAP_MAX_OFFSET
			&& dev->child->child != NULL) {
			uint16 parentPcieCaps = ReadConfig(dev,
				parentCap + PCIE_CAP_REG_FLAGS, 2);
			uint32 parentLnkCap = ReadConfig(dev,
				parentCap + PCIE_CAP_REG_LNKCAP, 4);
			uint16 parentLnkCtl = ReadConfig(dev,
				parentCap + PCIE_CAP_REG_LNKCTL, 2);

			// Per PCIe Base Spec §5.4.1.2, multi-function links require all
			// downstream functions to agree on ASPM L1, L0s support, and
			// CLKPM. Any function with a no-ASPM quirk disables both on the
			// link.
			bool allSupportL1 = allowL1;
			bool allSupportL0s = true;
			bool allSupportClkpm = true;
			bool hasAnyPcieChild = false;
			for (PCIDev *child = dev->child->child; child != NULL;
				child = child->next) {
				if (pci_aspm_device_has_quirk(child->info.vendor_id,
						child->info.device_id)) {
					allSupportL1 = false;
					allSupportL0s = false;
					allSupportClkpm = false;
					continue;
				}
				uint8 childCap = 0;
				if (FindCapability(child, PCI_cap_id_pcie, &childCap) != B_OK
					|| childCap > PCIE_CAP_MAX_OFFSET) {
					allSupportL1 = false;
					allSupportL0s = false;
					allSupportClkpm = false;
					continue;
				}
				hasAnyPcieChild = true;
				uint16 childPcieCaps = ReadConfig(child,
					childCap + PCIE_CAP_REG_FLAGS, 2);
				uint32 childDevCap = ReadConfig(child,
					childCap + PCIE_CAP_REG_DEVCAP, 4);
				uint32 childLnkCap = ReadConfig(child,
					childCap + PCIE_CAP_REG_LNKCAP, 4);
				uint16 childLnkCtl = ReadConfig(child,
					childCap + PCIE_CAP_REG_LNKCTL, 2);

				pci_aspm_link_plan plan;
				pci_aspm_compute_link(parentPcieCaps, parentLnkCap,
					parentLnkCtl, childPcieCaps, childDevCap,
					childLnkCap, childLnkCtl, allowL1, &plan);
				if (!plan.enable_l1)
					allSupportL1 = false;
				if (!plan.supports_l0s)
					allSupportL0s = false;
				if (!plan.enable_clkpm)
					allSupportClkpm = false;
			}

			if (hasAnyPcieChild && (allSupportL1 || allSupportClkpm)) {
				uint16 newParentCtl = pci_aspm_apply_parent_ctl(parentLnkCtl,
					allSupportL1, allSupportL0s);
				if (newParentCtl != parentLnkCtl) {
					// PCIe Base Spec §5.4.1.2: enable upstream port first
					WriteConfig(dev, parentCap + PCIE_CAP_REG_LNKCTL, 2,
						newParentCtl);
				}

				for (PCIDev *child = dev->child->child; child != NULL;
					child = child->next) {
					uint8 childCap = 0;
					if (FindCapability(child, PCI_cap_id_pcie, &childCap)
						!= B_OK || childCap > PCIE_CAP_MAX_OFFSET) {
						continue;
					}
					uint16 childLnkCtl = ReadConfig(child,
						childCap + PCIE_CAP_REG_LNKCTL, 2);
					uint16 newChildCtl = pci_aspm_apply_child_ctl(childLnkCtl,
						allSupportL1, allSupportL0s, allSupportClkpm);

					if (newChildCtl != childLnkCtl) {
						WriteConfig(child, childCap + PCIE_CAP_REG_LNKCTL, 2,
							newChildCtl);
					}

					if (newParentCtl != parentLnkCtl
						|| newChildCtl != childLnkCtl) {
						dprintf("PCI: ASPM %02x:%02x.%u (%04x:%04x) -> "
							"%02x:%02x.%u (%04x:%04x) LNKCTL 0x%04x->0x%04x / "
							"0x%04x->0x%04x\n",
							dev->bus, dev->device, dev->function,
							dev->info.vendor_id, dev->info.device_id,
							child->bus, child->device, child->function,
							child->info.vendor_id, child->info.device_id,
							parentLnkCtl, newParentCtl,
							childLnkCtl, newChildCtl);
					}
				}
			}
		}

		_ConfigureASPM(dev->child);
	}
}


void
PCI::_ConfigureBridges(PCIBus *bus)
{
	for (PCIDev *dev = bus->child; dev; dev = dev->next) {
		if (dev->info.class_base == PCI_bridge
			&& dev->info.class_sub == PCI_pci
			&& (dev->info.header_type & PCI_header_type_mask)
			== PCI_header_type_PCI_to_PCI_bridge) {
			uint16 bridgeControlOld = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_bridge_control, 2);
			uint16 bridgeControlNew = bridgeControlOld;
			// Enable: Parity Error Response, SERR, Master Abort Mode, Discard
			// Timer SERR
			// Clear: Discard Timer Status
			bridgeControlNew |= PCI_bridge_parity_error_response
				| PCI_bridge_serr | PCI_bridge_master_abort
				| PCI_bridge_discard_timer_status
				| PCI_bridge_discard_timer_serr;
			// Set discard timer to 2^15 PCI clocks
			bridgeControlNew &= ~(PCI_bridge_primary_discard_timeout
				| PCI_bridge_secondary_discard_timeout);
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				PCI_bridge_control, 2, bridgeControlNew);
			bridgeControlNew = ReadConfig(dev->domain, dev->bus, dev->device,
				dev->function, PCI_bridge_control, 2);
			dprintf("PCI: dom %u, bus %u, dev %2u, func %u, changed PCI bridge"
				" control from 0x%04x to 0x%04x\n", dev->domain, dev->bus,
				dev->device, dev->function, bridgeControlOld,
				bridgeControlNew);
		}

		if (dev->child)
			_ConfigureBridges(dev->child);
	}
}


void
PCI::ClearDeviceStatus(PCIBus *bus, bool dumpStatus)
{
	for (PCIDev *dev = bus->child; dev; dev = dev->next) {
		// Clear and dump PCI device status
		uint16 status = ReadConfig(dev->domain, dev->bus, dev->device,
			dev->function, PCI_status, 2);
		WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
			PCI_status, 2, status);
		if (dumpStatus) {
			kprintf("domain %u, bus %u, dev %2u, func %u, PCI device status "
				"0x%04x\n", dev->domain, dev->bus, dev->device, dev->function,
				status);
			if (status & PCI_status_parity_error_detected)
				kprintf("  Detected Parity Error\n");
			if (status & PCI_status_serr_signalled)
				kprintf("  Signalled System Error\n");
			if (status & PCI_status_master_abort_received)
				kprintf("  Received Master-Abort\n");
			if (status & PCI_status_target_abort_received)
				kprintf("  Received Target-Abort\n");
			if (status & PCI_status_target_abort_signalled)
				kprintf("  Signalled Target-Abort\n");
			if (status & PCI_status_parity_signalled)
				kprintf("  Master Data Parity Error\n");
		}

		if (dev->info.class_base == PCI_bridge
			&& dev->info.class_sub == PCI_pci) {
			// Clear and dump PCI bridge secondary status
			uint16 secondaryStatus = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_secondary_status, 2);
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				PCI_secondary_status, 2, secondaryStatus);
			if (dumpStatus) {
				kprintf("domain %u, bus %u, dev %2u, func %u, PCI bridge "
					"secondary status 0x%04x\n", dev->domain, dev->bus,
					dev->device, dev->function, secondaryStatus);
				if (secondaryStatus & PCI_status_parity_error_detected)
					kprintf("  Detected Parity Error\n");
				if (secondaryStatus & PCI_status_serr_signalled)
					kprintf("  Received System Error\n");
				if (secondaryStatus & PCI_status_master_abort_received)
					kprintf("  Received Master-Abort\n");
				if (secondaryStatus & PCI_status_target_abort_received)
					kprintf("  Received Target-Abort\n");
				if (secondaryStatus & PCI_status_target_abort_signalled)
					kprintf("  Signalled Target-Abort\n");
				if (secondaryStatus & PCI_status_parity_signalled)
					kprintf("  Data Parity Reported\n");
			}

			// Clear and dump the discard-timer error bit located in bridge-control register
			uint16 bridgeControl = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_bridge_control, 2);
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				PCI_bridge_control, 2, bridgeControl);
			if (dumpStatus) {
				kprintf("domain %u, bus %u, dev %2u, func %u, PCI bridge "
					"control 0x%04x\n", dev->domain, dev->bus, dev->device,
					dev->function, bridgeControl);
				if (bridgeControl & PCI_bridge_discard_timer_status) {
					kprintf("  bridge-control: Discard Timer Error\n");
				}
			}
		}

		if (dev->child)
			ClearDeviceStatus(dev->child, dumpStatus);
	}
}


bool
bridge_memory_window_empty(const PCIDev* dev)
{
	uint32 base = (uint32)(dev->info.u.h1.memory_base & 0xfff0) << 16;
	uint32 limit = (uint32)(dev->info.u.h1.memory_limit & 0xfff0) << 16;
	return base == 0 || base > limit;
}


bool
bridge_prefetchable_memory_window_empty(const PCIDev* dev)
{
	uint64 base = (((uint64)dev->info.u.h1.prefetchable_memory_base
			& 0xfff0) << 16)
		| (((uint64)dev->info.u.h1.prefetchable_memory_base_upper32) << 32);
	uint64 limit = (((uint64)dev->info.u.h1.prefetchable_memory_limit
			& 0xfff0) << 16)
		| ((uint64)dev->info.u.h1.prefetchable_memory_limit_upper32 << 32);
	return base == 0 || base > limit;
}


bool
bridge_io_window_empty(const PCIDev* dev)
{
	uint32 base = (((uint32)(dev->info.u.h1.io_base & 0xf0)) << 8)
		| (((uint32)dev->info.u.h1.io_base_upper16) << 16);
	uint32 limit = (((uint32)(dev->info.u.h1.io_limit & 0xf0)) << 8)
		| (((uint32)dev->info.u.h1.io_limit_upper16) << 16);
	return base == 0 || base > limit;
}


void
PCI::_ReserveBARs(PCIBus *bus)
{
	for (PCIDev* dev = bus->child; dev; dev = dev->next) {
		// Find ranges pre-allocated by system firmware and
		// reserve them so we won't try to assign them
		// again later in _AssignBARs.
		int nbars = (dev->child != NULL) ? 2 : 6;
		for (int i = 0, next = 1; i < nbars; i = next, next++) {
			uint32 flags;
			uint64 addr, size;
			if (dev->child == NULL) {
				flags = dev->info.u.h0.base_register_flags[i];
				addr = dev->info.u.h0.base_registers_pci[i];
				size = dev->info.u.h0.base_register_sizes[i];

				if ((flags & PCI_address_type) == PCI_address_type_64) {
					addr |= (uint64)dev->info.u.h0.base_registers_pci[i + 1] << 32;
					size |= (uint64)dev->info.u.h0.base_register_sizes[i + 1] << 32;
					next++;
				}
			} else {
				flags = dev->info.u.h1.base_register_flags[i];
				addr = dev->info.u.h1.base_registers_pci[i];
				size = dev->info.u.h1.base_register_sizes[i];

				if ((flags & PCI_address_type) == PCI_address_type_64) {
					addr |= (uint64)dev->info.u.h1.base_registers_pci[i + 1] << 32;
					size |= (uint64)dev->info.u.h1.base_register_sizes[i + 1] << 32;
					next++;
				}
			}

			if (size == 0)
				continue;

			PCIResourceWindow* window;
			if ((flags & PCI_address_space) == 1)
				window = &bus->io_window;
			else
				window = &bus->memory_window;

			window->ReserveResource(addr, size, dev->bar[i]);
		}

		if (dev->child != NULL) {
			// PCI-to-PCI bridges each have three ranges of address space
			// (I/O ports, memory, prefetchable memory) which determine
			// when memory accesses will be forwarded to a bridge's children.
			//
			// For each of these ranges, we reserve the range in the bridge's
			// parent's PCIResourceWindow (as we do with BARs above), then
			// add the range to the bridge's PCIResourceWindows. These ranges
			// can then be reserved or allocated for the bridge's children.
			uint32 ioBase = (((uint32)(dev->info.u.h1.io_base & 0xf0)) << 8)
				| (((uint32)dev->info.u.h1.io_base_upper16) << 16);
			uint32 ioLimit = (((((uint32)(dev->info.u.h1.io_limit & 0xf0)) << 8)
				| (((uint32)dev->info.u.h1.io_limit_upper16) << 16)))
				+ 0xfff;
			uint32 ioSize = ioLimit + 1 - ioBase;
			// Unprogrammed windows either have base > limit or remain zeroed.
			// Use the same emptiness test as the window-assignment path, so
			// a zeroed window is not both reserved here and replaced later.
			if (!bridge_io_window_empty(dev)) {
				pci_resource_range range = {};
				if (dev->parent->io_window.ReserveResource(ioBase, ioSize, range)
						== B_OK) {
					dev->child->io_window.FreeResource(range);
					dev->window[2] = range;
						// given back when a hot plug port loses the bridge
				}
			}

			uint32 memBase = (((uint32)(dev->info.u.h1.memory_base & 0xfff0)) << 16);
			uint32 memLimit = (((uint32)(dev->info.u.h1.memory_limit & 0xfff0)) << 16)
				+ 0xfffff;
			uint32 memSize = memLimit + 1 - memBase;
			if (!bridge_memory_window_empty(dev)) {
				pci_resource_range range = {};
				if (dev->parent->memory_window.ReserveResource(
						memBase, memSize, range) == B_OK) {
					dev->window[0] = range;
					range.address_type &= ~PCI_address_prefetchable;
					dev->child->memory_window.FreeResource(range);
				}
			}

			uint64 prefetchBase = (((uint64)dev->info.u.h1.prefetchable_memory_base
					& 0xfff0) << 16)
				| (((uint64)dev->info.u.h1.prefetchable_memory_base_upper32) << 32);
			uint64 prefetchLimit = ((((uint64)dev->info.u.h1.prefetchable_memory_limit
					& 0xfff0) << 16)
				| ((uint64)dev->info.u.h1.prefetchable_memory_limit_upper32 << 32))
				+ 0xfffff;
			uint64 prefetchSize = prefetchLimit + 1 - prefetchBase;
			if (!bridge_prefetchable_memory_window_empty(dev)) {
				pci_resource_range range = {};
				if (dev->parent->memory_window.ReserveResource(
						prefetchBase, prefetchSize, range) == B_OK) {
					dev->window[1] = range;
					range.address_type |= PCI_address_prefetchable;
					dev->child->memory_window.FreeResource(range);
				}
			}

			_ReserveBARs(dev->child);
		}
	}
}


static const uint64 kBridgeMemoryAlignment = 1ULL << 20;
static const uint64 kBridgeIOAlignment = 1ULL << 12;


static void
add_bridge_requirement(uint64 &totalSize, uint64 &maxAlignment, uint64 size,
	uint64 alignment, bool &overflow)
{
	if (overflow)
		return;

	uint64 mask = alignment - 1;
	uint64 padding = (alignment - (totalSize & mask)) & mask;
	if (~0ULL - totalSize < padding
		|| ~0ULL - totalSize - padding < size) {
		overflow = true;
		totalSize = ~0ULL;
		return;
	}

	totalSize += padding + size;
	if (alignment > maxAlignment)
		maxAlignment = alignment;
}


static bool
round_up_to_alignment(uint64 value, uint64 alignment, uint64 &result)
{
	uint64 mask = alignment - 1;
	if (~0ULL - value < mask)
		return false;

	result = (value + mask) & ~mask;
	return true;
}


// Compute the bridge window size and base alignment needed for all
// unassigned BARs below a bus. Resources are laid out in the same preorder
// in which _AssignBARs() will later allocate them. Nested bridge windows
// are included as single naturally aligned resources.
void
PCI::_ComputeBridgeRequirements(PCIBus *bus,
	PCIBridgeResourceRequirements &requirements)
{
	requirements.memorySize = 0;
	requirements.memoryAlignment = kBridgeMemoryAlignment;
	requirements.ioSize = 0;
	requirements.ioAlignment = kBridgeIOAlignment;
	requirements.overflow = false;

	for (PCIDev* dev = bus->child; dev; dev = dev->next) {
		if (dev->child != NULL) {
			PCIBridgeResourceRequirements childRequirements;
			_ComputeBridgeRequirements(dev->child, childRequirements);
			if (childRequirements.overflow)
				requirements.overflow = true;

			if (childRequirements.memorySize != 0
				&& bridge_memory_window_empty(dev)) {
				uint64 windowSize;
				if (!round_up_to_alignment(childRequirements.memorySize,
						kBridgeMemoryAlignment, windowSize)) {
					requirements.overflow = true;
				} else {
					add_bridge_requirement(requirements.memorySize,
						requirements.memoryAlignment, windowSize,
						childRequirements.memoryAlignment,
						requirements.overflow);
				}
			}

			if (childRequirements.ioSize != 0
				&& bridge_io_window_empty(dev)) {
				uint64 windowSize;
				if (!round_up_to_alignment(childRequirements.ioSize,
						kBridgeIOAlignment, windowSize)) {
					requirements.overflow = true;
				} else {
					add_bridge_requirement(requirements.ioSize,
						requirements.ioAlignment, windowSize,
						childRequirements.ioAlignment,
						requirements.overflow);
				}
			}
			continue;
		}

		if ((dev->info.header_type & PCI_header_type_mask)
				!= PCI_header_type_generic) {
			// Only type-0 headers use the six h0 BARs. A CardBus bridge
			// without a discovered child bus must not be read through them.
			continue;
		}

		for (int i = 0, next = 1; i < 6; i = next, next++) {
			uint32 flags = dev->info.u.h0.base_register_flags[i];
			uint64 address = dev->info.u.h0.base_registers_pci[i];
			uint64 size = dev->info.u.h0.base_register_sizes[i];

			if ((flags & PCI_address_type) == PCI_address_type_64) {
				if (i + 1 >= 6)
					continue;
				address |= (uint64)dev->info.u.h0.base_registers_pci[i + 1] << 32;
				size |= (uint64)dev->info.u.h0.base_register_sizes[i + 1] << 32;
				next++;
			}

			if (dev->bar[i].type != 0 || size == 0 || address != 0)
				continue;

			if ((flags & PCI_address_space) == 1) {
				add_bridge_requirement(requirements.ioSize,
					requirements.ioAlignment, size, size,
					requirements.overflow);
			} else {
				add_bridge_requirement(requirements.memorySize,
					requirements.memoryAlignment, size, size,
					requirements.overflow);
			}
		}
	}
}


void
PCI::_AssignBridgeWindows(PCIDev *dev)
{
	PCIBridgeResourceRequirements requirements;
	_ComputeBridgeRequirements(dev->child, requirements);
	if (requirements.overflow) {
		dprintf("PCI: bridge %02x:%02x.%u resource requirements overflow\n",
			dev->bus, dev->device, dev->function);
		return;
	}

	uint64 memoryWindowSize = 0;
	uint64 ioWindowSize = 0;
	if (requirements.memorySize != 0
		&& bridge_memory_window_empty(dev)
		&& !round_up_to_alignment(requirements.memorySize,
			kBridgeMemoryAlignment, memoryWindowSize)) {
		requirements.memorySize = 0;
	}
	if (requirements.ioSize != 0
		&& bridge_io_window_empty(dev)
		&& !round_up_to_alignment(requirements.ioSize,
			kBridgeIOAlignment, ioWindowSize)) {
		requirements.ioSize = 0;
	}

	// Allocate only a non-prefetchable memory window. Prefetchable memory
	// remains usable through it, while the reverse is not true. Programming
	// a separate prefetchable window is an optimization that requires a
	// two-pass resource assignment.
	pci_resource_range memoryRange = {};
	bool memoryAllocated = false;
	if (requirements.memorySize != 0
		&& bridge_memory_window_empty(dev)) {
		memoryAllocated = dev->parent->memory_window.AllocateResource(
			memoryWindowSize, requirements.memoryAlignment, memoryRange, 0) == B_OK;
		if (memoryAllocated) {
			uint64 end = memoryRange.pci_address + memoryRange.size - 1;
			if (end > 0xffffffff) {
				dev->parent->memory_window.FreeResource(memoryRange);
				memoryAllocated = false;
			}
		}
		if (!memoryAllocated) {
			dprintf("PCI: could not allocate %" B_PRIu64 " bytes for memory "
				"window of bridge %02x:%02x.%u\n", memoryWindowSize,
				dev->bus, dev->device, dev->function);
		}
	}

	pci_resource_range ioRange = {};
	bool ioAllocated = false;
	if (requirements.ioSize != 0
		&& bridge_io_window_empty(dev)) {
		ioAllocated = dev->parent->io_window.AllocateResource(
			ioWindowSize, requirements.ioAlignment, ioRange, 0) == B_OK;
		if (ioAllocated) {
			uint64 end = ioRange.pci_address + ioRange.size - 1;
			uint64 maximumEnd = (ReadConfig(dev, PCI_io_base, 1) & 0x0f) == 1
				? 0xffffffff : 0xffff;
			if (end > maximumEnd) {
				dev->parent->io_window.FreeResource(ioRange);
				ioAllocated = false;
			}
		}
		if (!ioAllocated) {
			dprintf("PCI: could not allocate %" B_PRIu64 " bytes for I/O "
				"window of bridge %02x:%02x.%u\n", ioWindowSize,
				dev->bus, dev->device, dev->function);
		}
	}

	// Every empty window is written below, either with an allocated range
	// or with a base > limit disable pattern. When all windows are
	// firmware-configured nothing is written at all, so the decode bits are
	// left untouched as well: briefly turning off decoding on a working
	// bridge would disturb whatever sits behind it, such as a boot
	// framebuffer.
	bool writesWindow = bridge_memory_window_empty(dev)
		|| bridge_prefetchable_memory_window_empty(dev)
		|| bridge_io_window_empty(dev);

	uint16 command = ReadConfig(dev, PCI_command, 2);
	if (writesWindow) {
		WriteConfig(dev, PCI_command, 2,
			command & ~(PCI_command_io | PCI_command_memory));
	}

	if (!memoryAllocated && bridge_memory_window_empty(dev)) {
		// A base equal to the limit is not a disabled type-1 window: once
		// decoding is enabled it matches a window at zero. Write base > limit
		// instead, as other operating systems do for unused bridge windows.
		WriteConfig(dev, PCI_memory_base, 2, 0xfff0);
		WriteConfig(dev, PCI_memory_limit, 2, 0x0000);
	}

	if (bridge_prefetchable_memory_window_empty(dev)) {
		uint8 baseType = ReadConfig(dev, PCI_prefetchable_memory_base, 1) & 0x0f;
		WriteConfig(dev, PCI_prefetchable_memory_base, 2, 0xfff0 | baseType);
		WriteConfig(dev, PCI_prefetchable_memory_limit, 2, baseType);
		if (baseType == 1) {
			WriteConfig(dev, PCI_prefetchable_memory_base_upper32, 4, 0);
			WriteConfig(dev, PCI_prefetchable_memory_limit_upper32, 4, 0);
		}
	}

	if (!ioAllocated && bridge_io_window_empty(dev)) {
		uint8 baseType = ReadConfig(dev, PCI_io_base, 1) & 0x0f;
		WriteConfig(dev, PCI_io_base, 1, 0xf0 | baseType);
		WriteConfig(dev, PCI_io_limit, 1, baseType);
		WriteConfig(dev, PCI_io_base_upper16, 2, 0);
		WriteConfig(dev, PCI_io_limit_upper16, 2, 0);
	}

	bool ioWindowAssigned = false;

	if (memoryAllocated) {
		uint64 end = memoryRange.pci_address + memoryRange.size - 1;
		WriteConfig(dev, PCI_memory_base, 2,
			(memoryRange.pci_address >> 16) & 0xfff0);
		WriteConfig(dev, PCI_memory_limit, 2, (end >> 16) & 0xfff0);
		dev->child->memory_window.FreeResource(memoryRange);
		dev->window[0] = memoryRange;
		dprintf("PCI: assigned memory window 0x%" B_PRIx64 "-0x%" B_PRIx64
			" to bridge %02x:%02x.%u\n", memoryRange.pci_address, end,
			dev->bus, dev->device, dev->function);
	}

	if (ioAllocated) {
		uint64 end = ioRange.pci_address + ioRange.size - 1;
		uint8 baseType = ReadConfig(dev, PCI_io_base, 1) & 0x0f;
		uint8 limitType = ReadConfig(dev, PCI_io_limit, 1) & 0x0f;
		uint8 baseValue = ((ioRange.pci_address >> 8) & 0xf0) | baseType;
		uint8 limitValue = ((end >> 8) & 0xf0) | limitType;
		uint16 baseUpperValue = (uint16)(ioRange.pci_address >> 16);
		uint16 limitUpperValue = (uint16)(end >> 16);
		WriteConfig(dev, PCI_io_base, 1, baseValue);
		WriteConfig(dev, PCI_io_limit, 1, limitValue);
		WriteConfig(dev, PCI_io_base_upper16, 2, baseUpperValue);
		WriteConfig(dev, PCI_io_limit_upper16, 2, limitUpperValue);

		if (ReadConfig(dev, PCI_io_base, 1) == baseValue
			&& ReadConfig(dev, PCI_io_limit, 1) == limitValue
			&& ReadConfig(dev, PCI_io_base_upper16, 2) == baseUpperValue
			&& ReadConfig(dev, PCI_io_limit_upper16, 2) == limitUpperValue) {
			ioWindowAssigned = true;
			dev->child->io_window.FreeResource(ioRange);
			dev->window[2] = ioRange;
			dprintf("PCI: assigned I/O window 0x%" B_PRIx64 "-0x%" B_PRIx64
				" to bridge %02x:%02x.%u\n", ioRange.pci_address, end,
				dev->bus, dev->device, dev->function);
		} else {
			dev->parent->io_window.FreeResource(ioRange);
			dprintf("PCI: bridge %02x:%02x.%u does not implement an I/O "
				"window\n", dev->bus, dev->device, dev->function);
		}
	}

	// Firmware may never have enabled decoding on an unassigned bridge.
	// Enable the decoder for every window this function actually programmed,
	// while preserving the other original command bits.
	uint16 newCommand = command;
	if (memoryAllocated)
		newCommand |= PCI_command_memory;
	if (ioWindowAssigned)
		newCommand |= PCI_command_io;
	if (writesWindow)
		WriteConfig(dev, PCI_command, 2, newCommand);
}


void
PCI::_AssignBARs(PCIBus *bus)
{
	for (PCIDev* dev = bus->child; dev; dev = dev->next) {
		if (dev->child != NULL) {
			// This is a bridge. We don't currently try to allocate
			// resources for the bridge itself, so continue on
			// to the bridge's children.
			_AssignBridgeWindows(dev);
			_AssignBARs(dev->child);
			continue;
		}

		if ((dev->info.header_type & PCI_header_type_mask)
				!= PCI_header_type_generic) {
			continue;
		}

		for (int i = 0, next = 1; i < 6; i = next, next++) {
			uint32 flags = dev->info.u.h0.base_register_flags[i];
			uint64 address = dev->info.u.h0.base_registers_pci[i];
			uint64 size = dev->info.u.h0.base_register_sizes[i];
			pci_resource_range& resource = dev->bar[i];

			if ((flags & PCI_address_type) == PCI_address_type_64) {
				if (i + 1 >= 6)
					continue;
				address |= (uint64)dev->info.u.h0.base_registers_pci[i + 1] << 32;
				size |= (uint64)dev->info.u.h0.base_register_sizes[i + 1] << 32;
				next++;
			}

			// BAR was already assigned or does not need any space allocated
			if (resource.type != 0 || size == 0)
				continue;

			// The firmware programmed this BAR outside the windows of the
			// host bridge, so _ReserveBARs could not reserve it. Leave it
			// where it is: it can be a fixed platform resource that the
			// firmware itself keeps using, like the SPI flash controller of
			// Intel PCHs.
			if (address != 0) {
				dprintf("PCI: BAR %d of %02x:%02x.%u at 0x%" B_PRIx64
					" is outside the host bridge windows, keeping it\n",
					i, dev->bus, dev->device, dev->function, address);
				continue;
			}

			PCIResourceWindow* window;
			if ((flags & PCI_address_space) == 1)
				window = &bus->io_window;
			else
				window = &bus->memory_window;

			// Size (which is a power of two) is also used for alignment
			// per PCI Local Bus Specification Revision 3.0, p. 226:
			// "all address spaces used are a power of 
			// two in size and are naturally aligned"
			if (window->AllocateResource(size, size, resource, flags) == B_OK) {
				dprintf("PCI: Assigned BAR %d of %02x:%02x.%u address 0x%" B_PRIxPHYSADDR"\n",
					i, dev->bus, dev->device, dev->function, resource.pci_address);
				WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
					i * 4 + PCI_base_registers, 4, resource.pci_address);
				if ((flags & PCI_address_type) == PCI_address_type_64) {
					WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
						(i + 1) * 4 + PCI_base_registers, 4, resource.pci_address >> 32);
				}
			}
		}
	}
}


void
PCI::_DiscoverBus(PCIBus *bus)
{
	FLOW("PCI: DiscoverBus, domain %u, bus %u\n", bus->domain, bus->bus);

	int maxBusDevices = _GetDomainData(bus->domain)->max_bus_devices;
	static int recursed = 0;

	if (recursed++ > 10) {
		// guard against buggy chipsets
		// XXX: is there any official limit ?
		dprintf("PCI: DiscoverBus: too many recursions (buggy chipset?)\n");
		recursed--;
		return;
	}

	for (int dev = 0; dev < maxBusDevices; dev++) {
		uint16 vendorID = ReadConfig(bus->domain, bus->bus, dev, 0,
			PCI_vendor_id, 2);
		if (vendorID == 0xffff)
			continue;

		int numFunctions = _NumFunctions(bus->domain, bus->bus, dev);
		for (int function = 0; function < numFunctions; function++)
			_DiscoverDevice(bus, dev, function);
	}

	recursed--;
}


void
PCI::_DiscoverDevice(PCIBus *bus, uint8 dev, uint8 function)
{
	FLOW("PCI: DiscoverDevice, domain %u, bus %u, dev %u, func %u\n", bus->domain, bus->bus, dev, function);

	uint16 deviceID = ReadConfig(bus->domain, bus->bus, dev, function,
		PCI_device_id, 2);
	if (deviceID == 0xffff)
		return;

	PCIDev *newDev = _CreateDevice(bus, dev, function);

	uint8 baseClass = ReadConfig(bus->domain, bus->bus, dev, function,
		PCI_class_base, 1);
	uint8 subClass = ReadConfig(bus->domain, bus->bus, dev, function,
		PCI_class_sub, 1);
	uint8 headerType = ReadConfig(bus->domain, bus->bus, dev, function,
		PCI_header_type, 1) & PCI_header_type_mask;
	if (baseClass == PCI_bridge && subClass == PCI_pci
		&& headerType == PCI_header_type_PCI_to_PCI_bridge) {
		uint8 secondaryBus = ReadConfig(bus->domain, bus->bus, dev, function,
			PCI_secondary_bus, 1);
		uint8 subordinateBus = ReadConfig(bus->domain, bus->bus, dev, function,
			PCI_subordinate_bus, 1);
		if (!is_valid_bridge_bus_window(bus->bus, secondaryBus,
				subordinateBus)) {
			dprintf("PCI: DiscoverDevice: ignoring bridge %u:%u:%u with invalid "
				"bus window [%u-%u]\n", bus->bus, dev, function, secondaryBus,
				subordinateBus);
			return;
		}
		PCIBus *newBus = _CreateBus(newDev, bus->domain, secondaryBus);
		_DiscoverBus(newBus);
	}
}


PCIBus *
PCI::_CreateBus(PCIDev *parent, uint8 domain, uint8 bus)
{
	PCIBus *newBus = new(std::nothrow) PCIBus {
		.parent = parent,
		.child = NULL,
		.domain = domain,
		.bus = bus,
		.io_window = PCIResourceWindow(),
		.memory_window = PCIResourceWindow(),
	};
	if (newBus == NULL)
		return NULL;

	// append
	parent->child = newBus;

	return newBus;
}


PCIDev *
PCI::_CreateDevice(PCIBus *parent, uint8 device, uint8 function)
{
	FLOW("PCI: CreateDevice, domain %u, bus %u, dev %u, func %u:\n", parent->domain,
		parent->bus, device, function);

	PCIDev *newDev = new(std::nothrow) PCIDev();
	if (newDev == NULL)
		return NULL;

	newDev->next = NULL;
	newDev->parent = parent;
	newDev->child = NULL;
	newDev->domain = parent->domain;
	newDev->bus = parent->bus;
	newDev->device = device;
	newDev->function = function;
	memset(&newDev->info, 0, sizeof(newDev->info));

	_ReadBasicInfo(newDev);

	FLOW("PCI: CreateDevice, vendor 0x%04x, device 0x%04x, class_base 0x%02x, "
		"class_sub 0x%02x\n", newDev->info.vendor_id, newDev->info.device_id,
		newDev->info.class_base, newDev->info.class_sub);

	// append
	if (parent->child == NULL) {
		parent->child = newDev;
	} else {
		PCIDev *sub = parent->child;
		while (sub->next)
			sub = sub->next;
		sub->next = newDev;
	}

	return newDev;
}


uint64
PCI::_BarSize(uint64 bits)
{
	if (!bits)
		return 0;

	uint64 size = 1;
	while ((bits & size) == 0)
		size <<= 1;

	return size;
}


size_t
PCI::_GetBarInfo(PCIDev *dev, uint8 offset, uint32 &_ramAddress,
	uint32 &_pciAddress, uint32 &_size, uint8 &flags, uint32 *_highRAMAddress,
	uint32 *_highPCIAddress, uint32 *_highSize)
{
	uint64 pciAddress = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, offset, 4);
	WriteConfig(dev->domain, dev->bus, dev->device, dev->function, offset, 4,
		0xffffffff);
	uint64 size = ReadConfig(dev->domain, dev->bus, dev->device, dev->function,
		offset, 4);
	WriteConfig(dev->domain, dev->bus, dev->device, dev->function, offset, 4,
		pciAddress);

	uint32 mask = PCI_address_memory_32_mask;
	bool is64bit = false;
	if ((pciAddress & PCI_address_space) != 0)
		mask = PCI_address_io_mask;
	else {
		is64bit = (pciAddress & PCI_address_type) == PCI_address_type_64;

		if (is64bit && _highRAMAddress != NULL) {
			uint64 highPCIAddress = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, offset + 4, 4);
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				offset + 4, 4, 0xffffffff);
			uint64 highSize = ReadConfig(dev->domain, dev->bus, dev->device,
				dev->function, offset + 4, 4);
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				offset + 4, 4, highPCIAddress);

			pciAddress |= highPCIAddress << 32;
			size |= highSize << 32;
		}
	}

	flags = (uint32)pciAddress & ~mask;
	pciAddress &= ((uint64)0xffffffff << 32) | mask;
	size &= ((uint64)0xffffffff << 32) | mask;

	size = _BarSize(size);
	// An I/O BAR holds a port number, which pci_read_io_*() and friends map
	// through the I/O port range themselves; pci_ram_address() only knows
	// memory ranges and turned every port into 0, so all legacy devices
	// shared port 0 on arm64.
	uint64 ramAddress = (flags & PCI_address_space) != 0
		? pciAddress : pci_ram_address(pciAddress);

	_ramAddress = ramAddress;
	_pciAddress = pciAddress;
	_size = size;
	if (!is64bit)
		return 1;

	if (_highRAMAddress == NULL || _highPCIAddress == NULL || _highSize == NULL)
		panic("64 bit PCI BAR but no space to store high values\n");
	else {
		*_highRAMAddress = ramAddress >> 32;
		*_highPCIAddress = pciAddress >> 32;
		*_highSize = size >> 32;
	}

	return 2;
}


void
PCI::_GetRomBarInfo(PCIDev *dev, uint8 offset, uint32 &_address, uint32 *_size,
	uint8 *_flags)
{
	uint32 oldValue = ReadConfig(dev->domain, dev->bus, dev->device, dev->function,
		offset, 4);
	WriteConfig(dev->domain, dev->bus, dev->device, dev->function, offset, 4,
		0xfffffffe); // LSB must be 0
	uint32 newValue = ReadConfig(dev->domain, dev->bus, dev->device, dev->function,
		offset, 4);
	WriteConfig(dev->domain, dev->bus, dev->device, dev->function, offset, 4,
		oldValue);

	_address = oldValue & PCI_rom_address_mask;
	if (_size != NULL)
		*_size = _BarSize(newValue & PCI_rom_address_mask);
	if (_flags != NULL)
		*_flags = newValue & 0xf;
}


void
PCI::_ReadBasicInfo(PCIDev *dev)
{
	uint8 virtualBus;

	if (_CreateVirtualBus(dev->domain, dev->bus, &virtualBus) != B_OK) {
		dprintf("PCI: CreateVirtualBus failed, domain %u, bus %u\n", dev->domain, dev->bus);
		return;
	}

	dev->info.vendor_id = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_vendor_id, 2);
	dev->info.device_id = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_device_id, 2);
	dev->info.bus = virtualBus;
	dev->info.device = dev->device;
	dev->info.function = dev->function;
	dev->info.revision = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_revision, 1);
	dev->info.class_api = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_class_api, 1);
	dev->info.class_sub = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_class_sub, 1);
	dev->info.class_base = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_class_base, 1);
	dev->info.line_size = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_line_size, 1);
	dev->info.latency = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_latency, 1);
	// BeOS does not mask off the multifunction bit, developer must use
	// (header_type & PCI_header_type_mask)
	dev->info.header_type = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_header_type, 1);
	dev->info.bist = ReadConfig(dev->domain, dev->bus, dev->device,
		dev->function, PCI_bist, 1);
	dev->info.reserved = 0;
}


void
PCI::_ReadHeaderInfo(PCIDev *dev)
{
	switch (dev->info.header_type & PCI_header_type_mask) {
		case PCI_header_type_generic:
		{
			// disable PCI device address decoding (io and memory) while BARs
			// are modified
			uint16 pcicmd = ReadConfig(dev->domain, dev->bus, dev->device,
				dev->function, PCI_command, 2);
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				PCI_command, 2,
				pcicmd & ~(PCI_command_io | PCI_command_memory));

			// get BAR size infos
			_GetRomBarInfo(dev, PCI_rom_base, dev->info.u.h0.rom_base_pci,
				&dev->info.u.h0.rom_size);
			for (int i = 0; i < 6;) {
				i += _GetBarInfo(dev, PCI_base_registers + 4 * i,
					dev->info.u.h0.base_registers[i],
					dev->info.u.h0.base_registers_pci[i],
					dev->info.u.h0.base_register_sizes[i],
					dev->info.u.h0.base_register_flags[i],
					i < 5 ? &dev->info.u.h0.base_registers[i + 1] : NULL,
					i < 5 ? &dev->info.u.h0.base_registers_pci[i + 1] : NULL,
					i < 5 ? &dev->info.u.h0.base_register_sizes[i + 1] : NULL);
			}

			// restore PCI device address decoding
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				PCI_command, 2, pcicmd);

			dev->info.u.h0.rom_base = (uint32)pci_ram_address(
				dev->info.u.h0.rom_base_pci);

			dev->info.u.h0.cardbus_cis = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_cardbus_cis, 4);
			dev->info.u.h0.subsystem_id = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_subsystem_id, 2);
			dev->info.u.h0.subsystem_vendor_id = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_subsystem_vendor_id,
				2);
			dev->info.u.h0.interrupt_line = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_interrupt_line, 1);
			dev->info.u.h0.interrupt_pin = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_interrupt_pin, 1);
			dev->info.u.h0.min_grant = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_min_grant, 1);
			dev->info.u.h0.max_latency = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_max_latency, 1);
			break;
		}

		case PCI_header_type_PCI_to_PCI_bridge:
		{
			// disable PCI device address decoding (io and memory) while BARs
			// are modified
			uint16 pcicmd = ReadConfig(dev->domain, dev->bus, dev->device,
				dev->function, PCI_command, 2);
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				PCI_command, 2,
				pcicmd & ~(PCI_command_io | PCI_command_memory));

			_GetRomBarInfo(dev, PCI_bridge_rom_base,
				dev->info.u.h1.rom_base_pci);
			for (int i = 0; i < 2;) {
				i += _GetBarInfo(dev, PCI_base_registers + 4 * i,
					dev->info.u.h1.base_registers[i],
					dev->info.u.h1.base_registers_pci[i],
					dev->info.u.h1.base_register_sizes[i],
					dev->info.u.h1.base_register_flags[i],
					i < 1 ? &dev->info.u.h1.base_registers[i + 1] : NULL,
					i < 1 ? &dev->info.u.h1.base_registers_pci[i + 1] : NULL,
					i < 1 ? &dev->info.u.h1.base_register_sizes[i + 1] : NULL);
			}

			// restore PCI device address decoding
			WriteConfig(dev->domain, dev->bus, dev->device, dev->function,
				PCI_command, 2, pcicmd);

			dev->info.u.h1.rom_base = (uint32)pci_ram_address(
				dev->info.u.h1.rom_base_pci);

			dev->info.u.h1.primary_bus = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_primary_bus, 1);
			dev->info.u.h1.secondary_bus = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_secondary_bus, 1);
			dev->info.u.h1.subordinate_bus = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_subordinate_bus, 1);
			dev->info.u.h1.secondary_latency = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_secondary_latency, 1);
			dev->info.u.h1.io_base = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_io_base, 1);
			dev->info.u.h1.io_limit = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_io_limit, 1);
			dev->info.u.h1.secondary_status = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_secondary_status, 2);
			dev->info.u.h1.memory_base = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_memory_base, 2);
			dev->info.u.h1.memory_limit = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_memory_limit, 2);
			dev->info.u.h1.prefetchable_memory_base = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function,
				PCI_prefetchable_memory_base, 2);
			dev->info.u.h1.prefetchable_memory_limit = ReadConfig(
				dev->domain, dev->bus, dev->device, dev->function,
				PCI_prefetchable_memory_limit, 2);
			dev->info.u.h1.prefetchable_memory_base_upper32 = ReadConfig(
				dev->domain, dev->bus, dev->device, dev->function,
				PCI_prefetchable_memory_base_upper32, 4);
			dev->info.u.h1.prefetchable_memory_limit_upper32 = ReadConfig(
				dev->domain, dev->bus, dev->device, dev->function,
				PCI_prefetchable_memory_limit_upper32, 4);
			dev->info.u.h1.io_base_upper16 = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_io_base_upper16, 2);
			dev->info.u.h1.io_limit_upper16 = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_io_limit_upper16, 2);
			dev->info.u.h1.interrupt_line = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_interrupt_line, 1);
			dev->info.u.h1.interrupt_pin = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_interrupt_pin, 1);
			dev->info.u.h1.bridge_control = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_bridge_control, 2);
			dev->info.u.h1.subsystem_id = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_sub_device_id_1, 2);
			dev->info.u.h1.subsystem_vendor_id = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_sub_vendor_id_1, 2);
			break;
		}

		case PCI_header_type_cardbus:
		{
			// for testing only, not final:
			dev->info.u.h2.subsystem_id = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_sub_device_id_2, 2);
			dev->info.u.h2.subsystem_vendor_id = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_sub_vendor_id_2, 2);
			dev->info.u.h2.primary_bus = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_primary_bus_2, 1);
			dev->info.u.h2.secondary_bus = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_secondary_bus_2, 1);
			dev->info.u.h2.subordinate_bus = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_subordinate_bus_2, 1);
			dev->info.u.h2.secondary_latency = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_secondary_latency_2, 1);
			dev->info.u.h2.reserved = 0;
			dev->info.u.h2.memory_base = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_memory_base0_2, 4);
			dev->info.u.h2.memory_limit = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_memory_limit0_2, 4);
			dev->info.u.h2.memory_base_upper32 = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_memory_base1_2, 4);
			dev->info.u.h2.memory_limit_upper32 = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_memory_limit1_2, 4);
			dev->info.u.h2.io_base = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_io_base0_2, 4);
			dev->info.u.h2.io_limit = ReadConfig(dev->domain, dev->bus,
				dev->device, dev->function, PCI_io_limit0_2, 4);
			dev->info.u.h2.io_base_upper32 = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_io_base1_2, 4);
			dev->info.u.h2.io_limit_upper32 = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_io_limit1_2, 4);
			dev->info.u.h2.secondary_status = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_secondary_status_2, 2);
			dev->info.u.h2.bridge_control = ReadConfig(dev->domain,
				dev->bus, dev->device, dev->function, PCI_bridge_control_2, 2);
			break;
		}

		default:
			TRACE(("PCI: Header type unknown (0x%02x)\n", dev->info.header_type));
			break;
	}
}


void
PCI::RefreshDeviceInfo()
{
	for (uint32 domain = 0; domain < fDomainCount; domain++)
		_RefreshDeviceInfo(fDomainData[domain].bus);
}


void
PCI::_RefreshDeviceInfo(PCIBus *bus)
{
	for (PCIDev *dev = bus->child; dev; dev = dev->next) {
		_ReadBasicInfo(dev);
		_ReadHeaderInfo(dev);
		_ReadMSIInfo(dev);
		_ReadMSIXInfo(dev);
		_ReadHtMappingInfo(dev);
		if (dev->child)
			_RefreshDeviceInfo(dev->child);
	}
}


status_t
PCI::ReadConfig(uint8 domain, uint8 bus, uint8 device, uint8 function,
	uint16 offset, uint8 size, uint32 *value)
{
	domain_data *info = _GetDomainData(domain);
	if (info == NULL) {
		KDEBUG_ONLY(panic("PCI: can't read config: domain %d does not exist!",
			 domain));
		return B_ERROR;
	}

	if (device > (info->max_bus_devices - 1)
		|| function > 7
		|| (size != 1 && size != 2 && size != 4)
		|| (size == 2 && (offset & 3) == 3)
		|| (size == 4 && (offset & 3) != 0)) {
		dprintf("PCI: can't read config for domain %d, %u:%u:%u, offset %u, size %u\n",
			 domain, bus, device, function, offset, size);
		return B_ERROR;
	}

	status_t status = (*info->controller->read_pci_config)(info->controller_cookie,
		bus, device, function, offset, size, value);
	if (status != B_OK) {
		dprintf("PCI: failed to read config for domain %d, %u:%u:%u, offset %u, size %u\n",
			domain, bus, device, function, offset, size);
	}
	return status;
}


uint32
PCI::ReadConfig(uint8 domain, uint8 bus, uint8 device, uint8 function,
	uint16 offset, uint8 size)
{
	uint32 value;
	if (ReadConfig(domain, bus, device, function, offset, size, &value)
			!= B_OK)
		return 0xffffffff;

	return value;
}


uint32
PCI::ReadConfig(PCIDev *device, uint16 offset, uint8 size)
{
	// another device may be in its place already
	if (device->removed)
		return 0xffffffff;

	uint32 value;
	if (ReadConfig(device->domain, device->bus, device->device,
			device->function, offset, size, &value) != B_OK)
		return 0xffffffff;

	return value;
}


status_t
PCI::WriteConfig(uint8 domain, uint8 bus, uint8 device, uint8 function,
	uint16 offset, uint8 size, uint32 value)
{
	domain_data *info = _GetDomainData(domain);
	if (info == NULL) {
		KDEBUG_ONLY(panic("PCI: can't write config: domain %d does not exist!",
			 domain));
		return B_ERROR;
	}

	if (device > (info->max_bus_devices - 1)
		|| function > 7
		|| (size != 1 && size != 2 && size != 4)
		|| (size == 2 && (offset & 3) == 3)
		|| (size == 4 && (offset & 3) != 0)) {
		dprintf("PCI: can't write config for domain %d, bus %u, device %u, function %u, offset %u, size %u\n",
			 domain, bus, device, function, offset, size);
		return B_ERROR;
	}

	status_t status = (*info->controller->write_pci_config)(
		info->controller_cookie, bus, device, function, offset, size, value);

	// When a driver turns on bus mastering on an endpoint, propagate it
	// upstream: the DMA/MSI path only works if every PCI-to-PCI bridge
	// between the endpoint and the host also has bus master enabled.
	// Restrict to generic (type 0) devices so the bridge writes issued by
	// _EnableBusMasterOnBridges() itself and by _EnumerateBus() do not
	// re-enter this path.
	if (status == B_OK && offset == PCI_command && size == 2
			&& (value & PCI_command_master) != 0) {
		PCIDev *dev = FindDevice(domain, bus, device, function);
		if (dev != NULL
			&& (dev->info.header_type & PCI_header_type_mask)
				== PCI_header_type_generic) {
			_EnableBusMasterOnBridges(dev);
		}
	}

	return status;
}


status_t
PCI::WriteConfig(PCIDev *device, uint16 offset, uint8 size, uint32 value)
{
	if (device->removed)
		return B_DEV_NOT_READY;

	return WriteConfig(device->domain, device->bus, device->device,
		device->function, offset, size, value);
}


status_t
PCI::FindCapability(uint8 domain, uint8 bus, uint8 device, uint8 function,
	uint8 capID, uint8 *offset)
{
	uint16 status = ReadConfig(domain, bus, device, function, PCI_status, 2);
	if (!(status & PCI_status_capabilities)) {
		FLOW("PCI: find_pci_capability ERROR %u:%u:%u capability %#02x "
			"not supported\n", bus, device, function, capID);
		return B_ERROR;
	}

	uint8 headerType = ReadConfig(domain, bus, device, function,
		PCI_header_type, 1);
	uint8 capPointer;

	switch (headerType & PCI_header_type_mask) {
		case PCI_header_type_generic:
		case PCI_header_type_PCI_to_PCI_bridge:
			capPointer = PCI_capabilities_ptr;
			break;
		case PCI_header_type_cardbus:
			capPointer = PCI_capabilities_ptr_2;
			break;
		default:
			TRACE_CAP("PCI: find_pci_capability ERROR %u:%u:%u capability "
				"%#02x unknown header type\n", bus, device, function, capID);
			return B_ERROR;
	}

	capPointer = ReadConfig(domain, bus, device, function, capPointer, 1);
	capPointer &= ~3;
	if (capPointer == 0) {
		TRACE_CAP("PCI: find_pci_capability ERROR %u:%u:%u capability %#02x "
			"empty list\n", bus, device, function, capID);
		return B_NAME_NOT_FOUND;
	}

	for (int i = 0; i < 48; i++) {
		if (ReadConfig(domain, bus, device, function, capPointer, 1) == capID) {
			if (offset != NULL)
				*offset = capPointer;
			return B_OK;
		}

		capPointer = ReadConfig(domain, bus, device, function, capPointer + 1,
			1);
		capPointer &= ~3;

		if (capPointer == 0)
			return B_NAME_NOT_FOUND;
	}

	TRACE_CAP("PCI: find_pci_capability ERROR %u:%u:%u capability %#02x circular list\n", bus, device, function, capID);
	return B_ERROR;
}


status_t
PCI::FindCapability(PCIDev *device, uint8 capID, uint8 *offset)
{
	if (device->removed)
		return B_DEV_NOT_READY;

	return FindCapability(device->domain, device->bus, device->device,
		device->function, capID, offset);
}


status_t
PCI::FindExtendedCapability(uint8 domain, uint8 bus, uint8 device,
	uint8 function, uint16 capID, uint16 *offset)
{
	if (FindCapability(domain, bus, device, function, PCI_cap_id_pcie)
		!= B_OK) {
		FLOW("PCI:FindExtendedCapability ERROR %u:%u:%u capability %#02x "
			"not supported\n", bus, device, function, capID);
		return B_ERROR;
	}
	uint16 capPointer = PCI_extended_capability;
	uint32 capability = ReadConfig(domain, bus, device, function,
		capPointer, 4);

	if (capability == 0 || capability == 0xffffffff)
			return B_NAME_NOT_FOUND;

	for (int i = 0; i < 48; i++) {
		if (PCI_extcap_id(capability) == capID) {
			if (offset != NULL)
				*offset = capPointer;
			return B_OK;
		}

		capPointer = PCI_extcap_next_ptr(capability) & ~3;
		if (capPointer < PCI_extended_capability)
			return B_NAME_NOT_FOUND;
		capability = ReadConfig(domain, bus, device, function,
			capPointer, 4);
	}

	TRACE_CAP("PCI:FindExtendedCapability ERROR %u:%u:%u capability %#04x "
		"circular list\n", bus, device, function, capID);
	return B_ERROR;
}


status_t
PCI::FindExtendedCapability(PCIDev *device, uint16 capID, uint16 *offset)
{
	if (device->removed)
		return B_DEV_NOT_READY;

	return FindExtendedCapability(device->domain, device->bus, device->device,
		device->function, capID, offset);
}


status_t
PCI::FindHTCapability(uint8 domain, uint8 bus, uint8 device,
	uint8 function, uint16 capID, uint8 *offset)
{
	uint8 capPointer;
	// consider the passed offset as the current ht capability block pointer
	// when it's non zero
	if (offset != NULL && *offset != 0) {
		capPointer = ReadConfig(domain, bus, device, function, *offset + 1,
			1);
	} else if (FindCapability(domain, bus, device, function, PCI_cap_id_ht,
		&capPointer) != B_OK) {
		FLOW("PCI:FindHTCapability ERROR %u:%u:%u capability %#02x "
			"not supported\n", bus, device, function, capID);
		return B_NAME_NOT_FOUND;
	}

	uint16 mask = PCI_ht_command_cap_mask_5_bits;
	if (capID == PCI_ht_command_cap_slave || capID == PCI_ht_command_cap_host)
		mask = PCI_ht_command_cap_mask_3_bits;
	for (int i = 0; i < 48; i++) {
		capPointer &= ~3;
		if (capPointer == 0)
			return B_NAME_NOT_FOUND;

		uint8 capability = ReadConfig(domain, bus, device, function,
			capPointer, 1);
		if (capability == PCI_cap_id_ht) {
			if ((ReadConfig(domain, bus, device, function,
					capPointer + PCI_ht_command, 2) & mask) == capID) {
				if (offset != NULL)
					*offset = capPointer;
				return B_OK;
			}
		}

		capPointer = ReadConfig(domain, bus, device, function, capPointer + 1,
			1);
	}

	TRACE_CAP("PCI:FindHTCapability ERROR %u:%u:%u capability %#04x "
		"circular list\n", bus, device, function, capID);
	return B_ERROR;
}


status_t
PCI::FindHTCapability(PCIDev *device, uint16 capID, uint8 *offset)
{
	if (device->removed)
		return B_DEV_NOT_READY;

	return FindHTCapability(device->domain, device->bus, device->device,
		device->function, capID, offset);
}


PCIDev *
PCI::FindDevice(uint8 domain, uint8 bus, uint8 device, uint8 function)
{
	if (domain >= fDomainCount)
		return NULL;

	PCIDev* found = _FindDevice(fDomainData[domain].bus, domain, bus, device,
		function);
	if (found == NULL)
		found = _FindOrphanDevice(domain, bus, device, function);
	return found;
}


PCIDev *
PCI::_FindDevice(PCIBus *current, uint8 domain, uint8 bus, uint8 device,
	uint8 function)
{
	if (current->domain == domain) {
		// search device on this bus

		for (PCIDev *child = current->child; child != NULL;
				child = child->next) {
			if (child->bus == bus && child->device == device
				&& child->function == function)
				return child;

			if (child->child != NULL) {
				// search child busses
				PCIDev *found = _FindDevice(child->child, domain, bus, device,
					function);
				if (found != NULL)
					return found;
			}
		}
	}

	return NULL;
}


status_t
PCI::UpdateInterruptLine(uint8 domain, uint8 bus, uint8 _device, uint8 function,
	uint8 newInterruptLineValue)
{
	PCIDev *device = FindDevice(domain, bus, _device, function);
	if (device == NULL)
		return B_ERROR;

	pci_info &info = device->info;
	switch (info.header_type & PCI_header_type_mask) {
		case PCI_header_type_generic:
			info.u.h0.interrupt_line = newInterruptLineValue;
			break;

		case PCI_header_type_PCI_to_PCI_bridge:
			info.u.h1.interrupt_line = newInterruptLineValue;
			break;

		default:
			return B_ERROR;
	}

	return WriteConfig(device, PCI_interrupt_line, 1, newInterruptLineValue);
}


uint8
PCI::GetPowerstate(PCIDev *device)
{
	uint8 capabilityOffset;
	status_t res = FindCapability(device, PCI_cap_id_pm, &capabilityOffset);
	if (res == B_OK) {
		uint32 state = ReadConfig(device, capabilityOffset + PCI_pm_status, 2);
		return (state & PCI_pm_mask);
	}
	return PCI_pm_state_d0;
}


void
PCI::SetPowerstate(PCIDev *device, uint8 newState)
{
	uint8 capabilityOffset;
	status_t res = FindCapability(device, PCI_cap_id_pm, &capabilityOffset);
	if (res == B_OK) {
		uint32 state = ReadConfig(device, capabilityOffset + PCI_pm_status, 2);
		if ((state & PCI_pm_mask) != newState) {
			WriteConfig(device, capabilityOffset + PCI_pm_status, 2,
				(state & ~PCI_pm_mask) | newState);
			if ((state & PCI_pm_mask) == PCI_pm_state_d3)
				snooze(10);
		}
	}
}


status_t
PCI::GetPowerstate(uint8 domain, uint8 bus, uint8 _device, uint8 function,
	uint8* state)
{
	PCIDev *device = FindDevice(domain, bus, _device, function);
	if (device == NULL)
		return B_ERROR;

	*state = GetPowerstate(device);
	return B_OK;
}


status_t
PCI::SetPowerstate(uint8 domain, uint8 bus, uint8 _device, uint8 function,
	uint8 newState)
{
	PCIDev *device = FindDevice(domain, bus, _device, function);
	if (device == NULL)
		return B_ERROR;

	SetPowerstate(device, newState);
	return B_OK;
}


//#pragma mark - MSI

uint32
PCI::GetMSICount(PCIDev *device)
{
	if (!msi_supported())
		return 0;

	msi_info *info = &device->msi;
	if (!info->msi_capable)
		return 0;

	return info->message_count;
}


status_t
PCI::ConfigureMSI(PCIDev *device, uint32 count, uint32 *startVector)
{
	if (!msi_supported())
		return B_UNSUPPORTED;

	if (count == 0 || startVector == NULL)
		return B_BAD_VALUE;

	msi_info *info = &device->msi;
	if (!info->msi_capable)
		return B_UNSUPPORTED;

	if (count > 32 || count > info->message_count
		|| ((count - 1) & count) != 0 /* needs to be a power of 2 */) {
		return B_BAD_VALUE;
	}

	if (info->configured_count != 0)
		return B_BUSY;

	status_t result = msi_allocate_vectors(count, &info->start_vector,
		&info->address_value, &info->data_value);
	if (result != B_OK)
		return result;

	uint8 offset = info->capability_offset;
	WriteConfig(device, offset + PCI_msi_address, 4,
		info->address_value & 0xffffffff);
	if (info->control_value & PCI_msi_control_64bit) {
		WriteConfig(device, offset + PCI_msi_address_high, 4,
			info->address_value >> 32);
		WriteConfig(device, offset + PCI_msi_data_64bit, 2,
			info->data_value);
	} else
		WriteConfig(device, offset + PCI_msi_data, 2, info->data_value);

	info->control_value &= ~PCI_msi_control_mme_mask;
	info->control_value |= (ffs(count) - 1) << 4;
	WriteConfig(device, offset + PCI_msi_control, 2, info->control_value);

	info->configured_count = count;
	*startVector = info->start_vector;
	return B_OK;
}


status_t
PCI::UnconfigureMSI(PCIDev *device)
{
	if (!msi_supported())
		return B_UNSUPPORTED;

	// try MSI-X
	status_t result = _UnconfigureMSIX(device);
	if (result != B_UNSUPPORTED && result != B_NO_INIT)
		return result;

	msi_info *info =  &device->msi;
	if (!info->msi_capable)
		return B_UNSUPPORTED;

	if (info->configured_count == 0)
		return B_NO_INIT;

	msi_free_vectors(info->configured_count, info->start_vector);

	info->control_value &= ~PCI_msi_control_mme_mask;
	WriteConfig(device, info->capability_offset + PCI_msi_control, 2,
		info->control_value);

	info->configured_count = 0;
	info->address_value = 0;
	info->data_value = 0;
	return B_OK;
}


status_t
PCI::EnableMSI(PCIDev *device)
{
	if (!msi_supported())
		return B_UNSUPPORTED;

	msi_info *info =  &device->msi;
	if (!info->msi_capable)
		return B_UNSUPPORTED;

	if (info->configured_count == 0)
		return B_NO_INIT;

	// MSI delivery is a posted memory write from the endpoint; make sure
	// every upstream bridge has bus master enabled before we arm it.
	_EnableBusMasterOnBridges(device);

	// ensure the pinned interrupt is disabled
	WriteConfig(device, PCI_command, 2,
		ReadConfig(device, PCI_command, 2) | PCI_command_int_disable);

	// enable msi generation
	info->control_value |= PCI_msi_control_enable;
	WriteConfig(device, info->capability_offset + PCI_msi_control, 2,
		info->control_value);

	// enable HT msi mapping (if applicable)
	_HtMSIMap(device, info->address_value);

	dprintf("msi enabled: 0x%04" B_PRIx32 "\n",
		ReadConfig(device, info->capability_offset + PCI_msi_control, 2));
	return B_OK;
}


status_t
PCI::DisableMSI(PCIDev *device)
{
	if (!msi_supported())
		return B_UNSUPPORTED;

	// try MSI-X
	status_t result = _DisableMSIX(device);
	if (result != B_UNSUPPORTED && result != B_NO_INIT)
		return result;

	msi_info *info =  &device->msi;
	if (!info->msi_capable)
		return B_UNSUPPORTED;

	if (info->configured_count == 0)
		return B_NO_INIT;

	// disable HT msi mapping (if applicable)
	_HtMSIMap(device, 0);

	// disable msi generation
	info->control_value &= ~PCI_msi_control_enable;
	WriteConfig(device, info->capability_offset + PCI_msi_control, 2,
		info->control_value);

	return B_OK;
}


uint32
PCI::GetMSIXCount(PCIDev *device)
{
	if (!msi_supported())
		return 0;

	msix_info *info = &device->msix;
	if (!info->msix_capable)
		return 0;

	return info->message_count;
}


status_t
PCI::ConfigureMSIX(PCIDev *device, uint32 count, uint32 *startVector)
{
	if (!msi_supported())
		return B_UNSUPPORTED;

	if (count == 0 || startVector == NULL)
		return B_BAD_VALUE;

	msix_info *info = &device->msix;
	if (!info->msix_capable)
		return B_UNSUPPORTED;

	if (count > 32 || count > info->message_count) {
		return B_BAD_VALUE;
	}

	if (info->configured_count != 0)
		return B_BUSY;

	// map the table bar
	size_t tableSize = info->message_count * 16;
	addr_t address;
	phys_addr_t barAddr = device->info.u.h0.base_registers[info->table_bar];
	uchar flags = device->info.u.h0.base_register_flags[info->table_bar];
	if ((flags & PCI_address_type) == PCI_address_type_64) {
		barAddr |= (uint64)device->info.u.h0.base_registers[
			info->table_bar + 1] << 32;
	}
	area_id area = map_physical_memory("msi table map",
		barAddr, tableSize + info->table_offset,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)&address);
	if (area < 0)
		return area;
	info->table_area_id = area;
	info->table_address = address + info->table_offset;

	// and the pba bar if necessary
	if (info->table_bar != info->pba_bar) {
		barAddr = device->info.u.h0.base_registers[info->pba_bar];
		flags = device->info.u.h0.base_register_flags[info->pba_bar];
		if ((flags & PCI_address_type) == PCI_address_type_64) {
			barAddr |= (uint64)device->info.u.h0.base_registers[
				info->pba_bar + 1] << 32;
		}
		area = map_physical_memory("msi pba map",
			barAddr, tableSize + info->pba_offset,
			B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
			(void**)&address);
		if (area < 0) {
			delete_area(info->table_area_id);
			info->table_area_id = -1;
			return area;
		}
		info->pba_area_id = area;
	} else
		info->pba_area_id = -1;
	info->pba_address = address + info->pba_offset;

	status_t result = msi_allocate_vectors(count, &info->start_vector,
		&info->address_value, &info->data_value);
	if (result != B_OK) {
		delete_area(info->pba_area_id);
		delete_area(info->table_area_id);
		info->pba_area_id = -1;
		info->table_area_id = -1;
		return result;
	}

	// ensure the memory i/o is enabled
	WriteConfig(device, PCI_command, 2,
		ReadConfig(device, PCI_command, 2) | PCI_command_memory);

	uint32 data_value = info->data_value;
	for (uint32 index = 0; index < count; index++) {
		volatile uint32 *entry = (uint32*)(info->table_address + 16 * index);
		*(entry + 3) |= PCI_msix_vctrl_mask;
		*entry++ = info->address_value & 0xffffffff;
		*entry++ = info->address_value >> 32;
		*entry++ = data_value++;
		*entry &= ~PCI_msix_vctrl_mask;
	}

	info->configured_count = count;
	*startVector = info->start_vector;
	dprintf("msix configured for %" B_PRIu32 " vectors\n", count);
	return B_OK;
}


status_t
PCI::EnableMSIX(PCIDev *device)
{
	if (!msi_supported())
		return B_UNSUPPORTED;

	msix_info *info = &device->msix;
	if (!info->msix_capable)
		return B_UNSUPPORTED;

	if (info->configured_count == 0)
		return B_NO_INIT;

	// MSI-X delivery is a posted memory write from the endpoint; make sure
	// every upstream bridge has bus master enabled before we arm it.
	_EnableBusMasterOnBridges(device);

	// ensure the pinned interrupt is disabled
	WriteConfig(device, PCI_command, 2,
		ReadConfig(device, PCI_command, 2) | PCI_command_int_disable);

	// enable msi-x generation
	info->control_value |= PCI_msix_control_enable;
	WriteConfig(device, info->capability_offset + PCI_msix_control, 2,
		info->control_value);

	// enable HT msi mapping (if applicable)
	_HtMSIMap(device, info->address_value);

	dprintf("msi-x enabled: 0x%04" B_PRIx32 "\n",
		ReadConfig(device, info->capability_offset + PCI_msix_control, 2));
	return B_OK;
}


void
PCI::_EnableBusMasterOnBridges(PCIDev *device)
{
	// Walk from the device's parent bus up to the host bridge, setting bus
	// master enable on every PCI-to-PCI bridge that still has it clear.
	// Some firmwares (e.g. Lenovo T460s root ports 8086:9d12) leave BME
	// clear on bridges whose downstream slots were empty or powered off at
	// POST, which silently drops all DMA and MSI writes from any endpoint
	// later brought up behind them (Haiku ticket #19154). Linux does the
	// same from pci_enable_device() via pci_enable_bridge().
	if (device == NULL || device->parent == NULL)
		return;

	for (PCIBus *bus = device->parent; bus != NULL;
			bus = bus->parent != NULL ? bus->parent->parent : NULL) {
		PCIDev *bridge = bus->parent;
		if (bridge == NULL)
			break;
		if (bridge->info.class_base != PCI_bridge
			|| bridge->info.class_sub != PCI_pci
			|| (bridge->info.header_type & PCI_header_type_mask)
				!= PCI_header_type_PCI_to_PCI_bridge)
			continue;

		uint16 cmd = ReadConfig(bridge, PCI_command, 2);
		if ((cmd & PCI_command_master) != 0)
			continue;

		WriteConfig(bridge, PCI_command, 2, cmd | PCI_command_master);
		dprintf("PCI: dom %u, bus %u, dev %2u, func %u: set bus master on "
			"upstream bridge for %u:%2u.%u (cmd 0x%04x -> 0x%04x)\n",
			bridge->domain, bridge->bus, bridge->device, bridge->function,
			device->bus, device->device, device->function, cmd,
			static_cast<uint16>(cmd | PCI_command_master));
	}
}


//#pragma mark - suspend to RAM


// PCI Express capability: the control registers saved for a suspend
enum {
	PCIE_CAPABILITIES		= 0x02,
	PCIE_DEVICE_CONTROL		= 0x08,
	PCIE_LINK_CONTROL		= 0x10,
	PCIE_DEVICE_CONTROL_2	= 0x28,
	PCIE_LINK_CONTROL_2		= 0x30,
};


/*!	Saves the config space of every function on \a bus and the buses below
	it, for RestoreState() after a suspend to RAM: the standard header, the
	PCI Express control registers, and the MSI-X table. MSI is restored from
	the msi_info the driver configured.
*/
status_t
PCI::SaveState(PCIBus *bus)
{
	for (PCIDev *dev = bus->child; dev != NULL; dev = dev->next) {
		status_t status = _SaveDeviceState(dev);
		if (status == B_OK && dev->child != NULL)
			status = SaveState(dev->child);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


/*!	Restores what SaveState() saved, after the wake. A bridge is restored
	before the buses below it, so that their functions can be reached.
*/
void
PCI::RestoreState(PCIBus *bus)
{
	for (PCIDev *dev = bus->child; dev != NULL; dev = dev->next) {
		_RestoreDeviceState(dev);
		if (dev->child != NULL)
			RestoreState(dev->child);
	}
}


status_t
PCI::_SaveDeviceState(PCIDev *device)
{
	for (int i = 0; i < 16; i++)
		device->saved_header[i] = ReadConfig(device, i * 4, 4);

	device->saved_pcie_offset = 0;
	uint8 offset;
	if (FindCapability(device, PCI_cap_id_pcie, &offset) == B_OK) {
		device->saved_pcie_offset = offset;
		device->saved_pcie_control[0]
			= ReadConfig(device, offset + PCIE_DEVICE_CONTROL, 2);
		device->saved_pcie_control[1]
			= ReadConfig(device, offset + PCIE_LINK_CONTROL, 2);
		if ((ReadConfig(device, offset + PCIE_CAPABILITIES, 2) & 0xf) >= 2) {
			device->saved_pcie_control[2]
				= ReadConfig(device, offset + PCIE_DEVICE_CONTROL_2, 2);
			device->saved_pcie_control[3]
				= ReadConfig(device, offset + PCIE_LINK_CONTROL_2, 2);
		}
	}

	free(device->saved_msix_table);
	device->saved_msix_table = NULL;
	msix_info *msix = &device->msix;
	if (msix->msix_capable && msix->configured_count != 0) {
		uint32 count = msix->configured_count * 4;
		device->saved_msix_table = (uint32*)malloc(count * sizeof(uint32));
		if (device->saved_msix_table == NULL)
			return B_NO_MEMORY;

		volatile uint32 *table = (uint32*)msix->table_address;
		for (uint32 i = 0; i < count; i++)
			device->saved_msix_table[i] = table[i];
	}

	return B_OK;
}


void
PCI::_RestoreDeviceState(PCIDev *device)
{
	if (ReadConfig(device, PCI_vendor_id, 2) == 0xffff) {
		dprintf("PCI: %u:%u:%u.%u is gone after the wake\n", device->domain,
			device->bus, device->device, device->function);
		return;
	}

	if (GetPowerstate(device) != PCI_pm_state_d0) {
		SetPowerstate(device, PCI_pm_state_d0);
		snooze(10000);
	}

	uint8 offset = device->saved_pcie_offset;
	if (offset != 0) {
		WriteConfig(device, offset + PCIE_DEVICE_CONTROL, 2,
			device->saved_pcie_control[0]);
		WriteConfig(device, offset + PCIE_LINK_CONTROL, 2,
			device->saved_pcie_control[1]);
		if ((ReadConfig(device, offset + PCIE_CAPABILITIES, 2) & 0xf) >= 2) {
			WriteConfig(device, offset + PCIE_DEVICE_CONTROL_2, 2,
				device->saved_pcie_control[2]);
			WriteConfig(device, offset + PCIE_LINK_CONTROL_2, 2,
				device->saved_pcie_control[3]);
		}
	}

	// The BARs, bus numbers, bridge windows, interrupt line and bridge
	// control, from the top down as Linux does. Dwords 0 to 2 are read-only
	// but for the command register, which comes last. Of dword 3, only the
	// cache line size and the latency timer are written, not BIST.
	for (int i = 15; i >= 4; i--) {
		if (ReadConfig(device, i * 4, 4) != device->saved_header[i])
			WriteConfig(device, i * 4, 4, device->saved_header[i]);
	}
	WriteConfig(device, PCI_line_size, 2, device->saved_header[3] & 0xffff);
	WriteConfig(device, PCI_command, 2, device->saved_header[1] & 0xffff);

	msi_info *msi = &device->msi;
	if (msi->msi_capable && msi->configured_count != 0) {
		offset = msi->capability_offset;
		WriteConfig(device, offset + PCI_msi_address, 4,
			msi->address_value & 0xffffffff);
		if (msi->control_value & PCI_msi_control_64bit) {
			WriteConfig(device, offset + PCI_msi_address_high, 4,
				msi->address_value >> 32);
			WriteConfig(device, offset + PCI_msi_data_64bit, 2,
				msi->data_value);
		} else
			WriteConfig(device, offset + PCI_msi_data, 2, msi->data_value);
		WriteConfig(device, offset + PCI_msi_control, 2, msi->control_value);
	}

	msix_info *msix = &device->msix;
	if (device->saved_msix_table != NULL) {
		offset = msix->capability_offset;
		WriteConfig(device, offset + PCI_msix_control, 2,
			msix->control_value | PCI_msix_control_function_mask);
		volatile uint32 *table = (uint32*)msix->table_address;
		for (uint32 i = 0; i < msix->configured_count * 4; i++)
			table[i] = device->saved_msix_table[i];
		WriteConfig(device, offset + PCI_msix_control, 2,
			msix->control_value);

		free(device->saved_msix_table);
		device->saved_msix_table = NULL;
	}

	ht_mapping_info *ht = &device->ht_mapping;
	if (ht->ht_mapping_capable) {
		WriteConfig(device, ht->capability_offset + PCI_ht_command, 2,
			ht->control_value);
	}
}


void
PCI::_HtMSIMap(PCIDev *device, uint64 address)
{
	ht_mapping_info *info = &device->ht_mapping;
	if (!info->ht_mapping_capable)
		return;

	bool enabled = (info->control_value & PCI_ht_command_msi_enable) != 0;
	if ((address != 0) != enabled) {
		if (enabled) {
			info->control_value &= ~PCI_ht_command_msi_enable;
		} else {
			if ((address >> 20) != (info->address_value >> 20))
				return;
			dprintf("ht msi mapping enabled\n");
			info->control_value |= PCI_ht_command_msi_enable;
		}
		WriteConfig(device, info->capability_offset + PCI_ht_command, 2,
			info->control_value);
	}
}


void
PCI::_ReadMSIInfo(PCIDev *device)
{
	if (!msi_supported())
		return;

	msi_info *info = &device->msi;
	info->msi_capable = false;
	status_t result = FindCapability(device->domain, device->bus,
		device->device, device->function, PCI_cap_id_msi,
		&info->capability_offset);
	if (result != B_OK)
		return;

	info->msi_capable = true;
	info->control_value = ReadConfig(device->domain, device->bus,
		device->device, device->function,
		info->capability_offset + PCI_msi_control, 2);
	info->message_count
		= 1 << ((info->control_value & PCI_msi_control_mmc_mask) >> 1);
	info->configured_count = 0;
	info->data_value = 0;
	info->address_value = 0;
}


void
PCI::_ReadMSIXInfo(PCIDev *device)
{
	if (!msi_supported())
		return;

	msix_info *info = &device->msix;
	info->msix_capable = false;
	status_t result = FindCapability(device->domain, device->bus,
		device->device, device->function, PCI_cap_id_msix,
		&info->capability_offset);
	if (result != B_OK)
		return;

	info->msix_capable = true;
	info->control_value = ReadConfig(device->domain, device->bus,
		device->device, device->function,
		info->capability_offset + PCI_msix_control, 2);
	info->message_count
		= (info->control_value & PCI_msix_control_table_size) + 1;
	info->configured_count = 0;
	info->data_value = 0;
	info->address_value = 0;
	info->table_area_id = -1;
	info->pba_area_id = -1;
	uint32 table_value = ReadConfig(device->domain, device->bus,
		device->device, device->function,
		info->capability_offset + PCI_msix_table, 4);
	uint32 pba_value = ReadConfig(device->domain, device->bus,
		device->device, device->function,
		info->capability_offset + PCI_msix_pba, 4);

	info->table_bar = table_value & PCI_msix_bir_mask;
	info->table_offset = table_value & PCI_msix_offset_mask;
	info->pba_bar = pba_value & PCI_msix_bir_mask;
	info->pba_offset = pba_value & PCI_msix_offset_mask;
}


void
PCI::_ReadHtMappingInfo(PCIDev *device)
{
	if (!msi_supported())
		return;

	ht_mapping_info *info = &device->ht_mapping;
	info->ht_mapping_capable = false;

	uint8 offset = 0;
	if (FindHTCapability(device, PCI_ht_command_cap_msi_mapping,
		&offset) == B_OK) {
		info->control_value = ReadConfig(device, offset + PCI_ht_command,
			2);
		info->capability_offset = offset;
		info->ht_mapping_capable = true;
		if ((info->control_value & PCI_ht_command_msi_fixed) != 0) {
#if defined(__i386__) || defined(__x86_64__)
			info->address_value = MSI_ADDRESS_BASE;
#else
			// TODO: investigate what should be set here for non-x86
			dprintf("PCI_ht_command_msi_fixed flag unimplemented\n");
			info->address_value = 0;
#endif
		} else {
			info->address_value = ReadConfig(device, offset
				+ PCI_ht_msi_address_high, 4);
			info->address_value <<= 32;
			info->address_value |= ReadConfig(device, offset
				+ PCI_ht_msi_address_low, 4);
		}
		dprintf("found an ht msi mapping at %#" B_PRIx64 "\n",
			info->address_value);
	}
}


status_t
PCI::_UnconfigureMSIX(PCIDev *device)
{
	msix_info *info =  &device->msix;
	if (!info->msix_capable)
		return B_UNSUPPORTED;

	if (info->configured_count == 0)
		return B_NO_INIT;

	// disable msi-x generation
	info->control_value &= ~PCI_msix_control_enable;
	WriteConfig(device, info->capability_offset + PCI_msix_control, 2,
		info->control_value);

	msi_free_vectors(info->configured_count, info->start_vector);
	for (uint8 index = 0; !device->removed && index < info->configured_count;
			index++) {
		volatile uint32 *entry = (uint32*)(info->table_address + 16 * index);
		if ((*(entry + 3) & PCI_msix_vctrl_mask) == 0)
			*(entry + 3) |= PCI_msix_vctrl_mask;
	}

	if (info->pba_area_id != -1)
		delete_area(info->pba_area_id);
	if (info->table_area_id != -1)
		delete_area(info->table_area_id);
	info->pba_area_id= -1;
	info->table_area_id = -1;

	info->configured_count = 0;
	info->address_value = 0;
	info->data_value = 0;
	return B_OK;
}


status_t
PCI::_DisableMSIX(PCIDev *device)
{
	msix_info *info =  &device->msix;
	if (!info->msix_capable)
		return B_UNSUPPORTED;

	if (info->configured_count == 0)
		return B_NO_INIT;

	// disable HT msi mapping (if applicable)
	_HtMSIMap(device, 0);

	// disable msi-x generation
	info->control_value &= ~PCI_msix_control_enable;
	gPCI->WriteConfig(device, info->capability_offset + PCI_msix_control, 2,
		info->control_value);

	return B_OK;
}


status_t
PCIResourceWindow::AllocateResource(uint64 size, uint64 alignment,
	pci_resource_range& newResource, uint8 flags)
{
	if (alignment == 0 || (alignment & (alignment - 1)) != 0)
		return B_BAD_VALUE;

	// Find an appropriately sized free range in this window
	// that matches the requested prefetchability and
	// is within the 32-bit address space (if required)
	for (int i = 0; i < fResources.Count(); i++) {
		uint64 alignmentMask = alignment - 1;
		if (~0ULL - fResources[i].pci_address < alignmentMask)
			continue;
		uint64 resourceAddrAligned = (fResources[i].pci_address + alignmentMask)
			& ~alignmentMask;
		uint64 resourcePaddingSize = resourceAddrAligned - fResources[i].pci_address;
		uint64 resourceUsableSize = fResources[i].size - resourcePaddingSize;
		if (fResources[i].size > resourcePaddingSize
			&& resourceUsableSize >= size
			&& ((flags & PCI_address_type_64) != 0
				|| (resourceAddrAligned < 0x100000000
					&& size <= 0x100000000 - resourceAddrAligned))
			&& ((flags & PCI_address_prefetchable)
				== (fResources[i].address_type & PCI_address_prefetchable)))
			return ReserveResource(resourceAddrAligned, size, newResource);
	}

	// We couldn't allocate prefetchable memory,
	// try to allocate non-prefetchable instead.
	if ((flags & PCI_address_prefetchable) != 0)
		return AllocateResource(size, alignment, newResource,
			flags & ~PCI_address_prefetchable);
	return B_NO_MEMORY;
}


void
PCIResourceWindow::FreeResource(pci_resource_range resource)
{
	// Add the given resource to the list of resources, so
	// it may be reserved or allocated later
	int i = 0;
	for (; i <= fResources.Count(); i++) {
		if (i == fResources.Count() || fResources[i].pci_address > resource.pci_address)
			break;
	}

	if (fResources.Insert(resource, i) != B_OK)
		return;

	// Try to merge the resource we just added with the
	// previous and next resource, if possible.
	if (i != fResources.Count() - 1)
		_MergeResourcesAt(i, i + 1);
	if (i != 0)
		_MergeResourcesAt(i - 1, i);
}


status_t
PCIResourceWindow::ReserveResource(uint64 start, uint64 size, pci_resource_range& resourceOut)
{
	// Find which resource contains the given start address
	bool found = false;
	int i = 0;
	for (; i < fResources.Count(); i++) {
		auto& resource = fResources[i];
		if (resource.pci_address <= start
				&& (resource.pci_address + resource.size) > start) {
			found = true;
			break;
		}
	}
	if (!found)
		return B_ENTRY_NOT_FOUND;
	if (start + size > fResources[i].pci_address + fResources[i].size) {
		dprintf("PCI: BAR/bridge window 0x%" PRIx64 "-0x%" PRIx64
			" exceeds parent window 0x%" PRIx64 "-0x%" PRIx64 "\n",
			start, start + size,
			fResources[i].pci_address, fResources[i].pci_address + fResources[i].size);
	}

	uint64 offsetWithinResource = (start - fResources[i].pci_address);
	resourceOut.type = fResources[i].type;
	resourceOut.address_type = fResources[i].address_type;
	resourceOut.pci_address = fResources[i].pci_address + offsetWithinResource;
	resourceOut.host_address = fResources[i].host_address + offsetWithinResource;
	resourceOut.size = size;

	// If reserving this range results in a hole in the middle
	// of the range owned by this PCIResourceWindow, we need
	// to add a new range after the hole
	if (fResources[i].size - offsetWithinResource > size) {
		fResources.Insert(pci_resource_range {
			.type = fResources[i].type,
			.address_type = fResources[i].address_type,
			.host_address = (phys_addr_t)(fResources[i].host_address
				+ offsetWithinResource + size),
			.pci_address = (phys_addr_t)(fResources[i].pci_address
				+ offsetWithinResource + size),
			.size = fResources[i].size - offsetWithinResource - size
		}, i + 1);
	}

	// Shrink the range we just reserved from, and delete
	// it if we reserved the whole range
	if (offsetWithinResource == 0)
		fResources.Erase(i);
	else
		fResources[i].size = offsetWithinResource;

	return B_OK;
}


void
PCIResourceWindow::_MergeResourcesAt(int lower, int upper)
{
	// Merge two resources, with the specified indices,
	// if they're adjacent and are the same type.
	auto& resourceLower = fResources[lower];
	auto& resourceUpper = fResources[upper];
	if (resourceLower.type == resourceUpper.type
			&& resourceLower.address_type == resourceUpper.address_type
			&& resourceLower.pci_address + resourceLower.size == resourceUpper.pci_address) {
		resourceLower.size += resourceUpper.size;
		fResources.Erase(upper);
	}
}
