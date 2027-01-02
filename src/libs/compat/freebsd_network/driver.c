/*
 * Copyright 2007-2010, Axel Dörfler. All rights reserved.
 * Copyright 2009-2022, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "device.h"
#include "sysinit.h"

#include <stdlib.h>
#include <sys/sockio.h>

#include <Drivers.h>
#include <ether_driver.h>

#include <compat/sys/haiku-module.h>

#include <compat/sys/bus.h>
#include <compat/sys/mbuf.h>
#include <compat/net/ethernet.h>

#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>
#include <dev/usb/usb_device.h>


//#define TRACE_DRIVER
#ifdef TRACE_DRIVER
#	define TRACE(x) dprintf x
#else
#	define TRACE(x)
#endif


static struct {
	driver_t* driver;
	int bus;
	struct pci_info pci_info;

	void* compat_device;
	void (*prepare_attach)(void*, device_t);
	void (*free_compat_device)(void*);
} sProbedDevices[MAX_DEVICES];

const char* gDeviceNameList[MAX_DEVICES + 1];
struct ifnet* gDevices[MAX_DEVICES];
int32 gDeviceCount;

static driver_t* sPCIDrivers[8];
	// the driver's PCI drivers, for the devices that are plugged in later
mutex gHotplugLock = MUTEX_INITIALIZER("fbsd hot plug");
	// serializes attaching and detaching after the driver was loaded


status_t
init_root_device(device_t *_root, int bus_type)
{
	static driver_t sRootDriverPCI = {
		"pci",
		NULL,
		sizeof(struct root_device_softc),
	};
	static driver_t sRootDriverUSB = {
		"uhub",
		NULL,
		sizeof(struct root_device_softc),
	};
	static driver_t sRootDriverSDIO = {
		"sdio",
		NULL,
		sizeof(struct root_device_softc),
	};

	device_t root = device_add_child(NULL, NULL, 0);
	if (root == NULL)
		return B_NO_MEMORY;

	root->softc = malloc(sizeof(struct root_device_softc));
	if (root->softc == NULL) {
		device_delete_child(NULL, root);
		return B_NO_MEMORY;
	}

	bzero(root->softc, sizeof(struct root_device_softc));

	if (bus_type == BUS_pci)
		root->driver = &sRootDriverPCI;
	else if (bus_type == BUS_uhub)
		root->driver = &sRootDriverUSB;
	else if (bus_type == BUS_sdio)
		root->driver = &sRootDriverSDIO;
	else
		panic("unknown bus type");
	((struct root_device_softc*)root->softc)->bus = bus_type;

	root->root = root;

	if (_root != NULL)
		*_root = root;

	return B_OK;
}


static status_t
add_child_device(driver_t* driver, device_t root, device_t* _child)
{
	device_t child = device_add_child(root, NULL, 0);
	if (child == NULL)
		return B_ERROR;

	strlcpy(child->device_name, driver->name, sizeof(child->device_name));
	if (device_set_driver(child, driver) != 0)
		return B_ERROR;

	if (_child != NULL)
		*_child = child;

	return B_OK;
}


static void
uninit_probed_devices()
{
	for (int p = 0; sProbedDevices[p].bus != BUS_INVALID; p++) {
		if (sProbedDevices[p].bus == BUS_pci) {
			gPci->unreserve_device(sProbedDevices[p].pci_info.bus,
				sProbedDevices[p].pci_info.device, sProbedDevices[p].pci_info.function,
				gDriverName, NULL);
		} else {
			sProbedDevices[p].free_compat_device(sProbedDevices[p].compat_device);
		}
	}
}


void
report_probed_device(int bus, void* compat_device, driver_t* driver,
	void (*prepare_attach)(void*, device_t), void (*free_compat_device)(void*))
{
	int p = 0;
	while (sProbedDevices[p].bus != BUS_INVALID && p < MAX_DEVICES)
		p++;
	if (p == MAX_DEVICES) {
		free_compat_device(compat_device);
		return;
	}

	sProbedDevices[p].bus = bus;
	sProbedDevices[p].driver = driver;
	sProbedDevices[p].compat_device = compat_device;
	sProbedDevices[p].prepare_attach = prepare_attach;
	sProbedDevices[p].free_compat_device = free_compat_device;

	if ((p + 1) < MAX_DEVICES)
		sProbedDevices[p + 1].bus = BUS_INVALID;
}


/*!	Keeps the reservation of a PCI device that was plugged in later, to be
	let go with the others when the driver is unloaded.
*/
static bool
remember_probed_pci_device(driver_t* driver, const pci_info* info)
{
	int p = 0;
	while (p < MAX_DEVICES && sProbedDevices[p].bus != BUS_INVALID)
		p++;
	if (p >= MAX_DEVICES - 1)
		return false;

	memset(&sProbedDevices[p], 0, sizeof(sProbedDevices[p]));
	sProbedDevices[p].bus = BUS_pci;
	sProbedDevices[p].driver = driver;
	sProbedDevices[p].pci_info = *info;
	sProbedDevices[p + 1].bus = BUS_INVALID;
	return true;
}


/*!	A PCI device that went away: its reservation went with its device node. */
static void
forget_probed_pci_device(const pci_info* info)
{
	for (int p = 0; p < MAX_DEVICES && sProbedDevices[p].bus != BUS_INVALID;
			p++) {
		if (sProbedDevices[p].bus != BUS_pci
			|| sProbedDevices[p].pci_info.bus != info->bus
			|| sProbedDevices[p].pci_info.device != info->device
			|| sProbedDevices[p].pci_info.function != info->function) {
			continue;
		}

		int last = p;
		while (last + 1 < MAX_DEVICES
			&& sProbedDevices[last + 1].bus != BUS_INVALID) {
			last++;
		}
		memmove(&sProbedDevices[p], &sProbedDevices[p + 1],
			(last - p) * sizeof(sProbedDevices[0]));
		sProbedDevices[last].bus = BUS_INVALID;
		return;
	}
}


//	#pragma mark - Haiku Driver API


status_t
_fbsd_init_hardware_pci(driver_t* drivers[])
{
	status_t status;
	int i = 0;
	pci_info* info;
	device_t root;

	int p = 0;
	while (sProbedDevices[p].bus != BUS_INVALID)
		p++;

	for (int d = 0; drivers[d] != NULL
			&& d < (int)B_COUNT_OF(sPCIDrivers) - 1; d++) {
		sPCIDrivers[d] = drivers[d];
	}

	status = init_pci();
	if (status != B_OK)
		return status;

	status = init_root_device(&root, BUS_pci);
	if (status != B_OK)
		return status;

	bool found = false;
	for (info = get_device_pci_info(root); gPci->get_nth_pci_info(i, info) == B_OK; i++) {
		int best = 0;
		driver_t* driver = NULL;

		struct device device = {};
		device.parent = root;
		device.root = root;

		driver = __haiku_probe_drivers(&device, drivers);
		if (driver == NULL)
			continue;

		// We've found a driver; now try to reserve the device and store it
		if (gPci->reserve_device(info->bus, info->device, info->function,
				gDriverName, NULL) != B_OK) {
			dprintf("%s: Failed to reserve PCI:%d:%d:%d\n",
				gDriverName, info->bus, info->device, info->function);
			continue;
		}
		sProbedDevices[p].bus = BUS_pci;
		sProbedDevices[p].driver = driver;
		sProbedDevices[p].pci_info = *info;
		found = true;
		p++;
	}
	sProbedDevices[p].bus = BUS_INVALID;

	device_delete_child(NULL, root);

	if (found)
		return B_OK;

	uninit_pci();
	return B_NOT_SUPPORTED;
}


status_t
_fbsd_init_hardware()
{
	sProbedDevices[0].bus = BUS_INVALID;

	__haiku_init_hardware();

	return (sProbedDevices[0].bus != BUS_INVALID) ? B_OK : B_NOT_SUPPORTED;
}


//	#pragma mark - PCI hot plug


/*!	Whether the PCI bus manager still has the device: it lets the devices go
	that were behind a hot plug port whose link went down (a Thunderbolt dock
	that was unplugged).
*/
static bool
pci_device_present(const pci_info* info)
{
	// When another device leaves during the walk, the indexes of those behind
	// it change, and this one can be skipped. Only believe a second look.
	for (int32 tries = 0; tries < 2; tries++) {
		pci_info current;
		for (int32 i = 0; gPci->get_nth_pci_info(i, &current) == B_OK; i++) {
			if (current.bus == info->bus && current.device == info->device
				&& current.function == info->function) {
				return current.vendor_id == info->vendor_id
					&& current.device_id == info->device_id;
			}
		}
	}
	return false;
}


/*!	Called with the hot plug lock held. */
static bool
pci_device_attached(const pci_info* info, device_t except)
{
	device_t root = NULL;
	while ((root = next_root_device(root)) != NULL) {
		struct root_device_softc* softc
			= (struct root_device_softc*)root->softc;
		if (root == except || softc == NULL
			|| softc->bus != BUS_pci || softc->gone) {
			continue;
		}
		if (softc->pci_info.bus == info->bus
			&& softc->pci_info.device == info->device
			&& softc->pci_info.function == info->function) {
			return true;
		}
	}
	return false;
}


static bool
root_device_open(device_t root)
{
	for (int32 i = 0; i < MAX_DEVICES; i++) {
		struct ifnet* ifp = gDevices[i];
		if (ifp != NULL && ifp->root_device == root && ifp->open_count != 0)
			return true;
	}
	return false;
}


/*!	Whether the driver of the device below \a root can let go of it. Some
	drivers have no detach method: their interface, timers and interrupt
	handler would go on using what was freed.
*/
static bool
root_device_can_detach(device_t root)
{
	device_t child = NULL;
	while ((child = list_get_next_item(&root->children, child)) != NULL) {
		if ((child->flags & DEVICE_ATTACHED) != 0
			&& child->methods.device_detach == NULL) {
			return false;
		}
	}
	return true;
}


/*!	The hardware below \a root went away: its interfaces leave the stack.
	Their reads fail as those of a removed device do, so the stack lets the
	interfaces go at once, and their routes with them: another interface
	(Wi-Fi) carries the traffic then. Their names are no longer published,
	unless the driver cannot detach: devfs would unload a driver without any
	names, while its interrupt handler is still installed. They cannot be
	opened anymore.
*/
static void
root_device_gone(device_t root)
{
	struct root_device_softc* softc = (struct root_device_softc*)root->softc;
	softc->gone = true;
	softc->removed_device = get_removed_pci_device(&softc->pci_info);
	bool canDetach = root_device_can_detach(root);
	dprintf("%s: PCI %d:%d:%d is gone\n", gDriverName, softc->pci_info.bus,
		softc->pci_info.device, softc->pci_info.function);

	for (int32 i = 0; i < MAX_DEVICES; i++) {
		struct ifnet* ifp = gDevices[i];
		if (ifp == NULL || ifp->root_device != root)
			continue;

		atomic_or(&ifp->flags, DEVICE_GONE);
		if (canDetach)
			remove_from_device_name_list(ifp);
		release_sem_etc(ifp->receive_sem, 1, B_RELEASE_ALL);
		release_sem_etc(ifp->receive_sem, 1, B_DO_NOT_RESCHEDULE);
			// for a reader that is about to wait
		if (ifp->link_state_sem >= 0)
			release_sem_etc(ifp->link_state_sem, 1, B_DO_NOT_RESCHEDULE);
	}
}


/*!	Frees a device whose hardware went away. Another device may be at its
	place by now, so its reservation is given back with what was remembered.
*/
static void
delete_gone_root_device(device_t root)
{
	struct root_device_softc* softc = (struct root_device_softc*)root->softc;
	void* removedDevice = softc->removed_device;
	forget_probed_pci_device(&softc->pci_info);
	device_delete_child(NULL, root);
	release_removed_pci_device(removedDevice);
}


/*!	Detaches the devices whose hardware went away, once the stack has closed
	them. Those whose driver cannot detach stay until the driver is unloaded,
	and so do their addresses. Called with the hot plug lock held.
*/
static void
detach_gone_root_devices(void)
{
	device_t root = NULL;
	while ((root = next_root_device(root)) != NULL) {
		struct root_device_softc* softc
			= (struct root_device_softc*)root->softc;
		if (softc == NULL || !softc->gone || root_device_open(root)
			|| !root_device_can_detach(root)) {
			continue;
		}

		dprintf("%s: detaching PCI %d:%d:%d\n", gDriverName,
			softc->pci_info.bus, softc->pci_info.device,
			softc->pci_info.function);
		delete_gone_root_device(root);
		root = NULL;
			// the list changed: look at it from the start again
	}
}


/*!	The stack is done with the interface. If its hardware went away, this frees
	it; that can happen as soon as it does not count as open anymore.
*/
void
_fbsd_device_freed(struct ifnet* ifp)
{
	mutex_lock(&gHotplugLock);
	atomic_and(&ifp->open_count, 0);
	if ((ifp->flags & DEVICE_GONE) != 0)
		detach_gone_root_devices();
	mutex_unlock(&gHotplugLock);
}


static void
attach_pci_device(driver_t* driver, const pci_info* info)
{
	mutex_lock(&gHotplugLock);
	mtx_lock(&Giant);

	device_t root, device = NULL;
	bool attached = false;
	if (!remember_probed_pci_device(driver, info)) {
		dprintf("%s: too many devices\n", gDriverName);
	} else if (init_root_device(&root, BUS_pci) == B_OK) {
		if (add_child_device(driver, root, &device) == B_OK) {
			*get_device_pci_info(root) = *info;
			attached = device->methods.device_probe(device) >= 0
				&& device_attach(device) == 0;
		}
		if (!attached) {
			device_delete_child(NULL, root);
			forget_probed_pci_device(info);
		}
	} else
		forget_probed_pci_device(info);

	mtx_unlock(&Giant);
	mutex_unlock(&gHotplugLock);

	dprintf("%s: PCI %d:%d:%d was plugged in: %s\n", gDriverName, info->bus,
		info->device, info->function, attached ? "attached" : "attach failed");
	if (!attached) {
		gPci->unreserve_device(info->bus, info->device, info->function,
			gDriverName, NULL);
	}
}


/*!	Attaches the devices that appeared on the PCI bus (behind a hot plug
	port) since the driver was loaded.
*/
static void
attach_new_pci_devices(void)
{
	// The lock guards the list of root devices: the stack can let go of a
	// device that went away at any time (see _fbsd_device_freed()).
	device_t probeRoot;
	mutex_lock(&gHotplugLock);
	status_t status = init_root_device(&probeRoot, BUS_pci);
	mutex_unlock(&gHotplugLock);
	if (status != B_OK)
		return;

	pci_info* info = get_device_pci_info(probeRoot);
	for (int32 i = 0; gPci->get_nth_pci_info(i, info) == B_OK; i++) {
		mutex_lock(&gHotplugLock);
		bool known = pci_device_attached(info, probeRoot);
		mutex_unlock(&gHotplugLock);
		if (known)
			continue;

		struct device device = {};
		device.parent = probeRoot;
		device.root = probeRoot;
		driver_t* driver = __haiku_probe_drivers(&device, sPCIDrivers);
		if (driver == NULL)
			continue;

		// The reservation takes the device manager's lock: never take it
		// under ours.
		if (gPci->reserve_device(info->bus, info->device, info->function,
				gDriverName, NULL) != B_OK) {
			continue;
		}

		pci_info found = *info;
		attach_pci_device(driver, &found);
	}

	mutex_lock(&gHotplugLock);
	device_delete_child(NULL, probeRoot);
	mutex_unlock(&gHotplugLock);
}


/*!	The driver's publish_devices() hook: devfs asks for the devices when the
	driver is loaded, and again after PCI hot plug (see RescanHotplug() in
	the PCI bus manager). The devices that went away leave, those that came
	are attached.
*/
const char**
_fbsd_publish_devices(void)
{
	if (gPci == NULL || sPCIDrivers[0] == NULL)
		return gDeviceNameList;

	mutex_lock(&gHotplugLock);
	device_t root = NULL;
	while ((root = next_root_device(root)) != NULL) {
		struct root_device_softc* softc
			= (struct root_device_softc*)root->softc;
		if (softc == NULL || softc->bus != BUS_pci || softc->gone)
			continue;
		if (!pci_device_present(&softc->pci_info))
			root_device_gone(root);
	}
	detach_gone_root_devices();
	mutex_unlock(&gHotplugLock);

	attach_new_pci_devices();
	return gDeviceNameList;
}


status_t
_fbsd_init_drivers()
{
	status_t status = init_mutexes();
	if (status < B_OK)
		goto err2;

	status = init_mbufs();
	if (status < B_OK)
		goto err3;

	status = init_callout();
	if (status < B_OK)
		goto err4;

	if (HAIKU_DRIVER_REQUIRES(FBSD_TASKQUEUES)) {
		status = init_taskqueues();
		if (status < B_OK)
			goto err5;
	}

	init_sysinit();

	status = init_wlan_stack();
	if (status < B_OK)
		goto err6;

	// Always hold the giant lock during attach.
	mtx_lock(&Giant);

	for (int p = 0; sProbedDevices[p].bus != BUS_INVALID; p++) {
		device_t root, device = NULL;
		status = init_root_device(&root, sProbedDevices[p].bus);
		if (status != B_OK)
			break;

		status = add_child_device(sProbedDevices[p].driver, root, &device);
		if (status != B_OK)
			break;

		if (sProbedDevices[p].bus == BUS_pci) {
			pci_info* info = get_device_pci_info(root);
			*info = sProbedDevices[p].pci_info;
		} else {
			sProbedDevices[p].prepare_attach(sProbedDevices[p].compat_device, device);
		}

		// some drivers expect probe() to be called before attach()
		// (i.e. they set driver softc in probe(), etc.)
		if (device->methods.device_probe(device) >= 0
				&& device_attach(device) == 0) {
			dprintf("%s: init_driver(%p)\n", gDriverName,
				sProbedDevices[p].driver);
		} else
			device_delete_child(NULL, root);
	}

	mtx_unlock(&Giant);

	if (gDeviceCount > 0)
		return B_OK;

	if (status == B_OK)
		status = B_ERROR;

err7:
	uninit_wlan_stack();
err6:
	uninit_sysinit();
	if (HAIKU_DRIVER_REQUIRES(FBSD_TASKQUEUES))
		uninit_taskqueues();
err5:
	uninit_callout();
err4:
	uninit_mbufs();
err3:
	uninit_mutexes();
err2:
	uninit_probed_devices();

	if (uninit_usb != NULL)
		uninit_usb();
	if (uninit_sdio != NULL)
		uninit_sdio();
	uninit_pci();

	return status;
}


status_t
_fbsd_uninit_drivers()
{
	// every root device, also those whose hardware is gone, and once for
	// several interfaces of one device
	device_t root;
	while ((root = next_root_device(NULL)) != NULL) {
		struct root_device_softc* softc
			= (struct root_device_softc*)root->softc;
		if (softc != NULL && softc->gone)
			delete_gone_root_device(root);
		else
			device_delete_child(NULL, root);
	}

	uninit_wlan_stack();
	uninit_sysinit();
	if (HAIKU_DRIVER_REQUIRES(FBSD_TASKQUEUES))
		uninit_taskqueues();
	uninit_callout();
	uninit_mbufs();
	uninit_mutexes();

	uninit_probed_devices();

	if (uninit_usb != NULL)
		uninit_usb();
	if (uninit_sdio != NULL)
		uninit_sdio();
	uninit_pci();

	return B_OK;
}
