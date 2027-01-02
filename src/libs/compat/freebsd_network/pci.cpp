/*
 * Copyright 2022, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

extern "C" {
#include "device.h"

#include <compat/machine/resource.h>
#include <compat/dev/pci/pcireg.h>
#include <compat/dev/pci/pcivar.h>
}

#include <PCI.h>
#include <drivers/pci_hotplug.h>


//#define DEBUG_PCI
#ifdef DEBUG_PCI
#	define TRACE_PCI(dev, format, args...) device_printf(dev, format , ##args)
#else
#	define TRACE_PCI(dev, format, args...) do { } while (0)
#endif


pci_module_info *gPci;
static pci_hotplug_module_info *sPciHotplug;


status_t
init_pci()
{
	if (gPci != NULL)
		return B_OK;

	status_t status = get_module(B_PCI_MODULE_NAME, (module_info **)&gPci);
	if (status != B_OK)
		return status;

	if (get_module(B_PCI_HOTPLUG_MODULE_NAME, (module_info **)&sPciHotplug)
			!= B_OK) {
		sPciHotplug = NULL;
	}
	return B_OK;
}


void
uninit_pci()
{
	if (sPciHotplug != NULL) {
		put_module(B_PCI_HOTPLUG_MODULE_NAME);
		sPciHotplug = NULL;
	}
	if (gPci != NULL)
		put_module(B_PCI_MODULE_NAME);
}


/*!	Finds the device that just left the bus. Its place on the bus does not
	tell it from the next ones there, which may be pulled as well.
*/
void*
get_removed_pci_device(const pci_info* info)
{
	void* removedDevice;
	if (sPciHotplug == NULL
		|| sPciHotplug->get_removed_device(info->bus, info->device,
			info->function, &removedDevice) != B_OK) {
		return NULL;
	}
	return removedDevice;
}


/*!	The driver let go of a device that had left the bus. */
void
release_removed_pci_device(void* removedDevice)
{
	if (sPciHotplug != NULL && removedDevice != NULL)
		sPciHotplug->release_removed_device(removedDevice);
}


/*!	Whether the device has left the bus. The next one may be at its place, and
	what names it by that place would reach that one.
*/
static bool
is_device_gone(device_t dev)
{
	return ((struct root_device_softc*)dev->root->softc)->gone;
}


pci_info*
get_device_pci_info(device_t device)
{
	struct root_device_softc* root_softc = (struct root_device_softc*)device->root->softc;
	if (root_softc->bus != root_device_softc::BUS_pci)
		return NULL;
	return &root_softc->pci_info;
}


uint32_t
pci_read_config(device_t dev, int offset, int size)
{
	if (is_device_gone(dev))
		return 0xffffffff >> (32 - size * 8);

	pci_info* info = get_device_pci_info(dev);

	uint32_t value = gPci->read_pci_config(info->bus, info->device,
		info->function, offset, size);
	TRACE_PCI(dev, "pci_read_config(%i, %i) = 0x%x\n", offset, size, value);
	return value;
}


void
pci_write_config(device_t dev, int offset, uint32_t value, int size)
{
	if (is_device_gone(dev))
		return;

	pci_info* info = get_device_pci_info(dev);

	TRACE_PCI(dev, "pci_write_config(%i, 0x%x, %i)\n", offset, value, size);

	gPci->write_pci_config(info->bus, info->device, info->function, offset,
		size, value);
}


uint16_t
pci_get_vendor(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return info->vendor_id;
}


uint16_t
pci_get_device(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return info->device_id;
}


uint16_t
pci_get_subvendor(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return info->u.h0.subsystem_vendor_id;
}


uint16_t
pci_get_subdevice(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return info->u.h0.subsystem_id;
}


uint8_t
pci_get_revid(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return info->revision;
}


uint32_t
pci_get_domain(device_t dev)
{
	return 0;
}

uint32_t
pci_get_devid(device_t dev)
{
	return ((uint32_t)pci_get_device(dev)) << 16 |
		pci_get_vendor(dev);
}

uint8_t
pci_get_cachelnsz(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return info->line_size;
}

uint8_t *
pci_get_ether(device_t dev)
{
	/* used in if_dc to get the MAC from CardBus CIS for Xircom card */
	return NULL; /* NULL is handled in the caller correctly */
}

uint8_t
pci_get_bus(device_t dev)
{
	pci_info *info
		= &((struct root_device_softc *)dev->root->softc)->pci_info;
	return info->bus;
}


uint8_t
pci_get_slot(device_t dev)
{
	pci_info *info
		= &((struct root_device_softc *)dev->root->softc)->pci_info;
	return info->device;
}


uint8_t
pci_get_function(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return info->function;
}


device_t
pci_find_dbsf(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t func)
{
	// We don't support that yet - if we want to support the multi port
	// feature of the Broadcom BCM 570x driver, we would have to change
	// that.
	return NULL;
}


static void
pci_set_command_bit(device_t dev, uint16_t bit)
{
	uint16_t command = pci_read_config(dev, PCI_command, 2);
	pci_write_config(dev, PCI_command, command | bit, 2);
}


/*!	Enables bus mastering on every bridge between \a bus and the root complex.

	A bridge with bus mastering disabled does not forward its secondary side's
	memory requests upstream, so a device behind it sees every DMA transfer
	end in a master abort. Firmware does not always enable it: on shredder
	(Supermicro X11SSH-LN4F) root port 00:1d.0 was left at 0x0003 with an
	MT7920 behind it. Linux enables it along the whole path in pci_set_master().
*/
static void
pci_enable_busmaster_upstream(uint8 bus)
{
	for (int depth = 0; bus != 0 && depth < 256; depth++) {
		pci_info bridge;
		bool found = false;

		for (long i = 0; gPci->get_nth_pci_info(i, &bridge) == B_OK; i++) {
			if ((bridge.header_type & PCI_header_type_mask)
					!= PCI_header_type_PCI_to_PCI_bridge
				|| bridge.u.h1.secondary_bus != bus) {
				continue;
			}

			uint16 command = gPci->read_pci_config(bridge.bus, bridge.device,
				bridge.function, PCI_command, 2);
			if ((command & PCI_command_master) == 0) {
				gPci->write_pci_config(bridge.bus, bridge.device,
					bridge.function, PCI_command, 2,
					command | PCI_command_master);
				dprintf("pci_enable_busmaster: enabled bus mastering on "
					"bridge %u:%u:%u\n", bridge.bus, bridge.device,
					bridge.function);
			}

			bus = bridge.bus;
			found = true;
			break;
		}

		if (!found)
			break;
	}
}


int
pci_enable_busmaster(device_t dev)
{
	// We do this a bit later than FreeBSD does.
	if (pci_get_powerstate(dev) != PCI_POWERSTATE_D0)
		pci_set_powerstate(dev, PCI_POWERSTATE_D0);

	pci_enable_busmaster_upstream(get_device_pci_info(dev)->bus);
	pci_set_command_bit(dev, PCI_command_master);
	return 0;
}


int
pci_enable_io(device_t dev, int space)
{
	/* adapted from FreeBSD's pci_enable_io_method */
	int bit = 0;

	switch (space) {
		case SYS_RES_IOPORT:
			bit = PCI_command_io;
			break;
		case SYS_RES_MEMORY:
			bit = PCI_command_memory;
			break;
		default:
			return EINVAL;
	}

	pci_set_command_bit(dev, bit);
	if (pci_read_config(dev, PCI_command, 2) & bit)
		return 0;

	device_printf(dev, "pci_enable_io(%d) failed.\n", space);

	return ENXIO;
}


int
pci_find_cap(device_t dev, int capability, int *capreg)
{
	pci_info* info = get_device_pci_info(dev);
	uint8 offset;
	status_t status;

	if (is_device_gone(dev))
		return ENXIO;

	status = gPci->find_pci_capability(info->bus, info->device, info->function,
		capability, &offset);
	*capreg = offset;
	return status;
}


int
pci_find_extcap(device_t dev, int capability, int *capreg)
{
	pci_info* info = get_device_pci_info(dev);
	uint16 offset;
	status_t status;

	if (is_device_gone(dev))
		return ENXIO;

	status = gPci->find_pci_extended_capability(info->bus, info->device, info->function,
		capability, &offset);
	*capreg = offset;
	return status;
}


int
pci_msi_count(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return gPci->get_msi_count(info->bus, info->device, info->function);
}


int
pci_alloc_msi(device_t dev, int *count)
{
	pci_info* info = get_device_pci_info(dev);
	uint32 startVector = 0;
	if (gPci->configure_msi(info->bus, info->device, info->function, *count,
			&startVector) != B_OK) {
		return ENODEV;
	}

	((struct root_device_softc *)dev->root->softc)->is_msi = true;
	info->u.h0.interrupt_line = startVector;
	return EOK;
}


int
pci_release_msi(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	struct root_device_softc* root
		= (struct root_device_softc*)dev->root->softc;
	if (!root->gone)
		gPci->unconfigure_msi(info->bus, info->device, info->function);
	else if (sPciHotplug != NULL && root->removed_device != NULL)
		sPciHotplug->unconfigure_removed_msi(root->removed_device);
	root->is_msi = false;
	root->is_msix = false;
	return EOK;
}


int
pci_msix_table_bar(device_t dev)
{
	if (is_device_gone(dev))
		return -1;

	pci_info* info = get_device_pci_info(dev);

	uint8 capability_offset;
	if (gPci->find_pci_capability(info->bus, info->device, info->function,
			PCI_cap_id_msix, &capability_offset) != B_OK)
		return -1;

	uint32 table_value = gPci->read_pci_config(info->bus, info->device, info->function,
		capability_offset + PCI_msix_table, 4);

	uint32 bar = table_value & PCI_msix_bir_mask;
	return PCIR_BAR(bar);
}


int
pci_msix_count(device_t dev)
{
	pci_info* info = get_device_pci_info(dev);
	return gPci->get_msix_count(info->bus, info->device, info->function);
}


int
pci_alloc_msix(device_t dev, int *count)
{
	pci_info* info = get_device_pci_info(dev);
	uint32 startVector = 0;
	if (gPci->configure_msix(info->bus, info->device, info->function, *count,
			&startVector) != B_OK) {
		return ENODEV;
	}

	((struct root_device_softc *)dev->root->softc)->is_msix = true;
	info->u.h0.interrupt_line = startVector;
	return EOK;
}


int
pci_get_max_read_req(device_t dev)
{
	int cap;
	uint16_t val;

	if (pci_find_extcap(dev, PCIY_EXPRESS, &cap) != 0)
		return (0);
	val = pci_read_config(dev, cap + PCIR_EXPRESS_DEVICE_CTL, 2);
	val &= PCIM_EXP_CTL_MAX_READ_REQUEST;
	val >>= 12;
	return (1 << (val + 7));
}


int
pci_set_max_read_req(device_t dev, int size)
{
	int cap;
	uint16_t val;

	if (pci_find_extcap(dev, PCIY_EXPRESS, &cap) != 0)
		return (0);
	if (size < 128)
		size = 128;
	if (size > 4096)
		size = 4096;
	size = (1 << (fls(size) - 1));
	val = pci_read_config(dev, cap + PCIR_EXPRESS_DEVICE_CTL, 2);
	val &= ~PCIM_EXP_CTL_MAX_READ_REQUEST;
	val |= (fls(size) - 8) << 12;
	pci_write_config(dev, cap + PCIR_EXPRESS_DEVICE_CTL, val, 2);
	return (size);
}


int
pci_get_powerstate(device_t dev)
{
	int capabilityRegister;
	uint16 status;
	int powerState = PCI_POWERSTATE_D0;

	if (pci_find_extcap(dev, PCIY_PMG, &capabilityRegister) != EOK)
		return powerState;

	status = pci_read_config(dev, capabilityRegister + PCIR_POWER_STATUS, 2);
	switch (status & PCI_pm_mask) {
		case PCI_pm_state_d0:
			break;
		case PCI_pm_state_d1:
			powerState = PCI_POWERSTATE_D1;
			break;
		case PCI_pm_state_d2:
			powerState = PCI_POWERSTATE_D2;
			break;
		case PCI_pm_state_d3:
			powerState = PCI_POWERSTATE_D3;
			break;
		default:
			powerState = PCI_POWERSTATE_UNKNOWN;
			break;
	}

	TRACE_PCI(dev, "%s: D%i\n", __func__, powerState);
	return powerState;
}


int
pci_set_powerstate(device_t dev, int newPowerState)
{
	int capabilityRegister;
	int oldPowerState;
	uint8 currentPowerManagementStatus;
	uint8 newPowerManagementStatus;
	uint16 powerManagementCapabilities;
	bigtime_t stateTransitionDelayInUs = 0;

	if (pci_find_extcap(dev, PCIY_PMG, &capabilityRegister) != EOK)
		return EOPNOTSUPP;

	oldPowerState = pci_get_powerstate(dev);
	if (oldPowerState == newPowerState)
		return EOK;

	switch (max_c(oldPowerState, newPowerState)) {
		case PCI_POWERSTATE_D2:
			stateTransitionDelayInUs = 200;
			break;
		case PCI_POWERSTATE_D3:
			stateTransitionDelayInUs = 10000;
			break;
	}

	currentPowerManagementStatus = pci_read_config(dev, capabilityRegister
		+ PCIR_POWER_STATUS, 2);
	newPowerManagementStatus = currentPowerManagementStatus & ~PCI_pm_mask;
	powerManagementCapabilities = pci_read_config(dev, capabilityRegister
		+ PCIR_POWER_CAP, 2);

	switch (newPowerState) {
		case PCI_POWERSTATE_D0:
			newPowerManagementStatus |= PCIM_PSTAT_D0;
			break;
		case PCI_POWERSTATE_D1:
			if ((powerManagementCapabilities & PCI_pm_d1supp) == 0)
				return EOPNOTSUPP;
			newPowerManagementStatus |= PCIM_PSTAT_D1;
			break;
		case PCI_POWERSTATE_D2:
			if ((powerManagementCapabilities & PCI_pm_d2supp) == 0)
				return EOPNOTSUPP;
			newPowerManagementStatus |= PCIM_PSTAT_D2;
			break;
		case PCI_POWERSTATE_D3:
			newPowerManagementStatus |= PCIM_PSTAT_D3;
			break;
		default:
			return EINVAL;
	}

	TRACE_PCI(dev, "%s: D%i -> D%i\n", __func__, oldPowerState, newPowerState);
	pci_write_config(dev, capabilityRegister + PCIR_POWER_STATUS,
		newPowerManagementStatus, 2);
	if (stateTransitionDelayInUs != 0)
		snooze(stateTransitionDelayInUs);

	return EOK;
}
