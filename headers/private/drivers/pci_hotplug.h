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
	// held, this one without it.
	// Must be called from the driver's init_driver() or uninit_driver() hook.
	// Fails with B_DEV_NOT_READY if the device has left already.
	status_t	(*set_removal_hook)(pci_device* device,
					void (*hook)(void* cookie), void* cookie);
} pci_hotplug_module_info;


#endif	// _PCI_HOTPLUG_H
