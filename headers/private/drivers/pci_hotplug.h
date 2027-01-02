/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _PCI_HOTPLUG_H
#define _PCI_HOTPLUG_H


#include <bus/PCI.h>
#include <module.h>


#define B_PCI_HOTPLUG_MODULE_NAME	"bus_managers/pci/hotplug/v1"


/*!	PCI Express hot plug: devices that appear behind, or vanish from, the
	hot plug capable ports (root ports and switch downstream ports with a
	hot plug slot, such as the PCIe tunnels of USB4 and Thunderbolt).
*/
typedef struct pci_hotplug_module_info {
	module_info	info;

	// Looks at every hot plug port: enumerates, configures and publishes
	// the devices behind a port whose link came up, and removes those
	// behind a port whose link went down. Devices behind bridges that the
	// firmware changed are removed, and added again by a later call.
	status_t	(*rescan)(uint32* _added, uint32* _removed);

	// Sets the function to call when the device has left the bus or was
	// reset to be set up again, before its device nodes go away; NULL clears
	// it. For drivers that cannot give up what they published from their
	// uninit_driver() hook: that one is called with the device manager's lock
	// held, this one without it. The driver must not touch the registers of
	// the device after the hook returned: the next device may get them.
	// Must be called from the driver's init_driver() or uninit_driver() hook.
	// Fails with B_DEV_NOT_READY if the device has left already.
	status_t	(*set_removal_hook)(pci_device* device,
					void (*hook)(void* cookie), void* cookie);

	// For legacy drivers that reserved a device (reserve_device() of the PCI
	// module) which then left the bus: finds the last one that left from
	// there and was not released. To be called as soon as the driver notices,
	// since the next device at the same place can leave as well.
	// This and the functions below take no locks.
	status_t	(*get_removed_device)(uint8 bus, uint8 device,
					uint8 function, void** _removedDevice);

	// The driver does not use the device anymore: its addresses can go to the
	// next one.
	void		(*release_removed_device)(void* removedDevice);

	// Frees the MSI or MSI-X vectors of the device, before it is released:
	// unconfigure_msi() of the PCI module may mean the next device there.
	status_t	(*unconfigure_removed_msi)(void* removedDevice);
} pci_hotplug_module_info;


#endif	// _PCI_HOTPLUG_H
