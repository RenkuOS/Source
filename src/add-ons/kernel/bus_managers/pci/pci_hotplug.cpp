/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * PCI Express hot plug: devices appearing behind, or vanishing from, hot
 * plug capable root and switch downstream ports. The firmware leaves bus
 * numbers and address windows on such ports for whatever gets plugged in;
 * we number the bridges found behind them, size and assign their windows
 * and BARs out of that space and publish the new devices.
 */


#include <new>
#include <string.h>

#include <AutoDeleter.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <util/atomic.h>

#include <drivers/pci_hotplug.h>
#include <fs/devfs.h>
#include <kdevice_manager.h>

#include "pci.h"
#include "pci_private.h"


#define PCIE_CAPABILITIES		0x02
#define PCIE_DEVICE_CAPABILITIES	0x04
#define PCIE_DEVICE_CONTROL		0x08
#define PCIE_LINK_CAPABILITIES	0x0c
#define PCIE_LINK_STATUS		0x12
#define PCIE_SLOT_CAPABILITIES	0x14
#define PCIE_SLOT_CONTROL		0x18
#define PCIE_SLOT_STATUS		0x1a

#define PCIE_FUNCTION_LEVEL_RESET	(1 << 28)
	// in the device capabilities
#define PCIE_START_FUNCTION_RESET	(1 << 15)
	// in the device control
#define PM_NO_SOFT_RESET		(1 << 3)
	// in the power management status: keeps its state from D3 to D0

#define PCIE_TYPE_ROOT_PORT		0x4
#define PCIE_TYPE_DOWNSTREAM	0x6

#define HOTPLUG_MEMORY_SLACK	(2 * 1024 * 1024)
	// what a hot plug port below another one gets for its own devices

#define MB						(1024 * 1024)

static const int kMaxBridgeDepth = 16;
	// Everything that walks the buses recurses. Six Thunderbolt devices in a
	// chain, the most there can be, have twelve bridges in a row.

static const bigtime_t kFirmwareStartTimeout = 2000000;
static const bigtime_t kFirmwareQuietTime = 300000;
static const bigtime_t kFirmwareTimeout = 5000000;
	// how long the firmware gets to start numbering the bridges behind a port,
	// to leave them alone again, and in all (on a Dell XPS 15 9560, the last
	// change came up to one second after the device answered)
static const bigtime_t kFirmwareResetTimeout = 12000000;
	// how long it gets to start after the bus was reset (the same machine took
	// up to 10.5 seconds then)
static const uint8 kQuickFirmwareRestarts = 3;
	// how often what is behind a port is set up again at once because the
	// firmware changed it, until the next unplug (one within
	// kRestartSettleTime of a restart does not count); after that, less and
	// less often, in case the restarts are what makes the firmware do it
static const uint8 kMaxFirmwareRestarts = 254;
static const uint8 kNoFirmwareRestart = 255;
	// it cannot be set up again
static const bigtime_t kRestartSettleTime = 20000000;
	// how long after such a restart a lost link may be due to it: the firmware
	// may still start over within kFirmwareResetTimeout, and the link come back
	// late
static const bigtime_t kRestartForgetTime = 600000000;
	// how long after the last one the restarts no longer count


static mutex sHotplugLock = MUTEX_INITIALIZER("pci hotplug");

// The watcher looks at the link of the hot plug ports: nothing else tells us
// when a device behind one comes or goes where the firmware runs the
// Thunderbolt connection manager (Intel), and the port's hot plug interrupt
// belongs to the firmware unless it handed it over through _OSC.
static const bigtime_t kWatchPopulatedInterval = 100000;
	// a docked machine: an undocked one should use its other network soon
static const bigtime_t kWatchEmptyInterval = 500000;
static const bigtime_t kWatchConfirmInterval = 50000;
static const bigtime_t kWatchRetryInterval = 5000000;
static const bigtime_t kWatchMaxRetryInterval = 60000000;
static const bigtime_t kWatchResumeDelay = 1000000;
	// the drivers resume after the bus, and with them a device that went
	// away during the sleep; leave them that time
static const int32 kMaxOrphans = 32;
static PCIBus* sOrphans[kMaxOrphans];
static int32 sNextOrphan;
	// the devices behind hot plug ports that went away: their drivers still
	// tear down what they set up (MSI vectors), which looks them up
static mutex sReservingDriversLock = MUTEX_INITIALIZER("pci legacy drivers");
static char sReservingDrivers[16][B_OS_NAME_LENGTH];
static int32 sReservingDriverCount;
	// the legacy drivers that reserved PCI devices: those are asked first
	// when a network device comes
static thread_id sWatchThread = -1;
static sem_id sWatchSem = -1;
static int32 sWatchStarted;
static int32 sWatchSuspended;
static int32 sRescans;
	// how many RescanHotplug() calls are under way, with the driver calls
	// they make after they let go of the lock
static int64 sWatchResumeTime;


// More than any bus can have. Keeps the sums of what devices ask for, which
// can be anything, from overflowing.
static const uint64 kMaxAddressSpace = 1ULL << 52;


static uint64
round_up_power_of_two(uint64 value)
{
	if (value == 0)
		return 0;
	uint64 result = 1;
	while (result < value)
		result <<= 1;
	return result;
}


static uint64
round_up(uint64 value, uint64 alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}


static bool
is_pci_bridge(PCIDev* dev)
{
	return dev->info.class_base == PCI_bridge
		&& dev->info.class_sub == PCI_pci
		&& (dev->info.header_type & PCI_header_type_mask)
			== PCI_header_type_PCI_to_PCI_bridge;
}


struct bar_info {
	uint32	flags;
	uint64	size;
	int		next;
		// the index of the BAR that follows
};


static int
count_bars(const PCIDev* dev)
{
	switch (dev->info.header_type & PCI_header_type_mask) {
		case PCI_header_type_generic:
			return 6;
		case PCI_header_type_PCI_to_PCI_bridge:
			return 2;
		default:
			return 0;
	}
}


/*!	Returns what the BAR at \a index asks for. A 64 bit BAR takes two
	registers; one that claims to start in the last register is ignored.
*/
static bar_info
get_bar_info(const PCIDev* dev, int index)
{
	bool bridge = (dev->info.header_type & PCI_header_type_mask)
		== PCI_header_type_PCI_to_PCI_bridge;
	const uint8* flags = bridge ? dev->info.u.h1.base_register_flags
		: dev->info.u.h0.base_register_flags;
	const uint32* sizes = bridge ? dev->info.u.h1.base_register_sizes
		: dev->info.u.h0.base_register_sizes;

	bar_info info = { flags[index], sizes[index], index + 1 };
	if ((info.flags & PCI_address_space) != 0)
		return info;

	if ((info.flags & PCI_address_type) == PCI_address_type_64) {
		info.next++;
		if (index + 1 < count_bars(dev))
			info.size |= (uint64)sizes[index + 1] << 32;
		else
			info.size = 0;
	} else {
		// A prefetchable bridge window can lie above 4 GB, where a 32 bit
		// BAR cannot go.
		info.flags &= ~PCI_address_prefetchable;
	}
	return info;
}


bool
PCI::_IsHotplugPort(PCIDev* dev, uint8* _capability)
{
	if (dev->child == NULL || !is_pci_bridge(dev))
		return false;

	uint8 capability;
	if (FindCapability(dev, PCI_cap_id_pcie, &capability) != B_OK)
		return false;

	uint16 flags = ReadConfig(dev, capability + PCIE_CAPABILITIES, 2);
	uint8 type = (flags >> 4) & 0xf;
	if (type != PCIE_TYPE_ROOT_PORT && type != PCIE_TYPE_DOWNSTREAM)
		return false;
	if ((flags & (1 << 8)) == 0)
		return false;

	uint32 slot = ReadConfig(dev, capability + PCIE_SLOT_CAPABILITIES, 4);
	if ((slot & (1 << 6)) == 0)
		return false;

	if (_capability != NULL)
		*_capability = capability;
	return true;
}


bool
PCI::_IsPortLinkUp(PCIDev* dev, uint8 capability)
{
	uint32 linkCapabilities = ReadConfig(dev,
		capability + PCIE_LINK_CAPABILITIES, 4);
	if ((linkCapabilities & (1 << 20)) != 0) {
		// data link layer link active
		return (ReadConfig(dev, capability + PCIE_LINK_STATUS, 2)
			& (1 << 13)) != 0;
	}
	// presence detect
	return (ReadConfig(dev, capability + PCIE_SLOT_STATUS, 2) & (1 << 6))
		!= 0;
}


/*!	Whether the port has a power controller, and it is switched off. */
bool
PCI::_IsSlotPowerOff(PCIDev* dev, uint8 capability)
{
	return (ReadConfig(dev, capability + PCIE_SLOT_CAPABILITIES, 4)
			& (1 << 1)) != 0
		&& (ReadConfig(dev, capability + PCIE_SLOT_CONTROL, 2)
			& (1 << 10)) != 0;
}


/*!	Whether a port with nothing behind it should be looked at: its link is up,
	or a card sits in a slot without power, as empty slots usually have none.
*/
bool
PCI::_IsPortOccupied(PCIDev* dev, uint8 capability)
{
	if (_IsPortLinkUp(dev, capability))
		return true;
	return _IsSlotPowerOff(dev, capability)
		&& (ReadConfig(dev, capability + PCIE_SLOT_STATUS, 2) & (1 << 6)) != 0;
}


void
PCI::_PowerOnSlot(PCIDev* dev, uint8 capability)
{
	uint16 control = ReadConfig(dev, capability + PCIE_SLOT_CONTROL, 2);
	control &= ~(1 << 10);
	if ((ReadConfig(dev, capability + PCIE_SLOT_CAPABILITIES, 4)
			& (1 << 4)) != 0) {
		// power indicator on
		control = (control & ~(3 << 8)) | (1 << 8);
	}
	WriteConfig(dev, capability + PCIE_SLOT_CONTROL, 2, control);
	dprintf("PCI: hot plug: switched on the slot at %02x:%02x.%x\n", dev->bus,
		dev->device, dev->function);
}


/*!	Mixes the bus numbers and the memory windows of the bridges on \a bus and
	below into \a state. Looks at each bus once, whatever the numbers are.
*/
void
PCI::_HotplugReadBridges(uint8 domain, uint8 bus, uint8 limit, uint32& state,
	int depth)
{
	if (depth >= kMaxBridgeDepth)
		return;

	uint8 last = bus;
	int maxBusDevices = _GetDomainData(domain)->max_bus_devices;
	for (int dev = 0; dev < maxBusDevices; dev++) {
		if (ReadConfig(domain, bus, dev, 0, PCI_vendor_id, 2) == 0xffff
			|| (ReadConfig(domain, bus, dev, 0, PCI_header_type, 1)
				& PCI_header_type_mask) != PCI_header_type_PCI_to_PCI_bridge)
			continue;

		uint32 numbers = ReadConfig(domain, bus, dev, 0, PCI_primary_bus, 4)
			& 0xffffff;
		state = state * 31 + numbers;
		state = state * 31 + ReadConfig(domain, bus, dev, 0, PCI_memory_base,
			4);
		state = state * 31 + ReadConfig(domain, bus, dev, 0,
			PCI_prefetchable_memory_base, 4);

		uint8 secondary = numbers >> 8;
		uint8 subordinate = numbers >> 16;
		if (secondary > last && subordinate >= secondary
			&& subordinate <= limit) {
			_HotplugReadBridges(domain, secondary, subordinate, state,
				depth + 1);
			last = subordinate;
		}
	}
}


/*!	Some firmware configures what is plugged in on its own, in system management
	mode, and only then tells the system about it (Thunderbolt on Intel). It
	overwrites what it finds: wait for it to finish. It is not known whether
	it does so at all. New bridges have no bus numbers, so wait for some to
	show up, and for these and the memory windows to stay as they are.
	After a reset of the bus, at \a resetTime, the firmware may start late.
	Returns false when the system wants to sleep: it may not be done then.
*/
bool
PCI::_HotplugWaitForFirmware(uint8 domain, uint8 bus, bigtime_t resetTime)
{
	if (ReadConfig(domain, bus, 0, 0, PCI_class_base, 1) != PCI_bridge
		|| ReadConfig(domain, bus, 0, 0, PCI_class_sub, 1) != PCI_pci)
		return true;

	bigtime_t start = system_time();
	bigtime_t startTimeout = kFirmwareStartTimeout;
	if (resetTime != 0) {
		startTimeout = max_c(startTimeout,
			resetTime + kFirmwareResetTimeout - start);
	}
	bigtime_t timeout = max_c(kFirmwareTimeout,
		startTimeout + kFirmwareQuietTime);
	bigtime_t lastChange = start;
	uint32 last = 0;
	while (true) {
		// primary, secondary and subordinate bus of the first bridge
		uint32 first = ReadConfig(domain, bus, 0, 0, PCI_primary_bus, 4)
			& 0xffffff;
		uint32 current = 0;
		_HotplugReadBridges(domain, bus, 0xff, current);

		bigtime_t now = system_time();
		if (current != last) {
			last = current;
			lastChange = now;
		}
		if (now - lastChange >= (first != 0 ? kFirmwareQuietTime
				: startTimeout)
			|| now - start >= timeout) {
			dprintf("PCI: hot plug: waited %" B_PRId64 " ms for the firmware, "
				"the bridge at %02x:00.0 %s bus numbers\n",
				(now - start) / 1000, bus, first != 0 ? "has" : "has no");
			return true;
		}
		if (atomic_get(&sWatchSuspended) != 0)
			return false;
		snooze(20000);
	}
}


/*!	Whether \a dev, a bridge, still has the bus number and the memory windows
	that it was given.
*/
bool
PCI::_HotplugIsBridgeUnchanged(PCIDev* dev)
{
	if (ReadConfig(dev, PCI_secondary_bus, 1) != dev->child->bus)
		return false;

	for (int i = 0; i < 2; i++) {
		const pci_resource_range& range = dev->window[i];
		if (range.size == 0)
			continue;
		uint16 offset = i == 0 ? PCI_memory_base : PCI_prefetchable_memory_base;
		uint64 end = range.pci_address + range.size - 1;
		if ((ReadConfig(dev, offset, 2) & 0xfff0)
				!= ((range.pci_address >> 16) & 0xfff0)
			|| (ReadConfig(dev, offset + 2, 2) & 0xfff0)
				!= ((end >> 16) & 0xfff0))
			return false;
		if (i == 1
			&& (ReadConfig(dev, PCI_prefetchable_memory_base_upper32, 4)
					!= (uint32)(range.pci_address >> 32)
				|| ReadConfig(dev, PCI_prefetchable_memory_limit_upper32, 4)
					!= (uint32)(end >> 32)))
			return false;
	}
	return true;
}


/*!	Whether a bridge on \a bus or below lost the bus number or a memory window
	that it had: the firmware changed them, or the bridge was reset.
	What is behind another hot plug port is left to the check of that port.
*/
bool
PCI::_HotplugWasReconfigured(PCIBus* bus)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->child == NULL)
			continue;
		if (ReadConfig(dev, PCI_vendor_id, 2) == 0xffff)
			continue;
		if (!_HotplugIsBridgeUnchanged(dev)) {
			// it may have stopped answering in between
			if (ReadConfig(dev, PCI_vendor_id, 2) == 0xffff)
				continue;
			return true;
		}
		if (!_IsHotplugPort(dev, NULL) && _HotplugWasReconfigured(dev->child))
			return true;
	}
	return false;
}


/*!	How many devices there are on \a bus and below, without the bridges. */
static int32
count_endpoints(PCIBus* bus)
{
	int32 count = 0;
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if ((dev->info.header_type & PCI_header_type_mask)
				!= PCI_header_type_PCI_to_PCI_bridge)
			count++;
		if (dev->child != NULL)
			count += count_endpoints(dev->child);
	}
	return count;
}


/*!	Forgets the restarts of \a port if the last one is longer ago than
	\a time.
*/
static void
forget_restarts(PCIDev* port, bigtime_t time)
{
	if (system_time() - port->firmware_restart_time > time)
		port->firmware_restarts = 0;
}


/*!	Whether what is behind \a port may be set up again now, or has to wait
	because that was done too often.
*/
static bool
is_restart_due(PCIDev* port)
{
	if (port->firmware_restarts < kQuickFirmwareRestarts)
		return true;

	int32 doublings = min_c(port->firmware_restarts - kQuickFirmwareRestarts,
		4);
	bigtime_t interval = min_c(kWatchRetryInterval << doublings,
		kWatchMaxRetryInterval);
	if (port->held != NULL) {
		// each time may cost a driver that keeps its devices another one
		interval = kWatchMaxRetryInterval;
	}
	return system_time() - port->firmware_restart_time >= interval;
}


/*!	Whether there is a USB controller on \a bus or below whose driver cannot
	let go of it.
*/
static bool
has_unremovable_controller(PCIBus* bus)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->info.class_base == PCI_serial_bus
			&& dev->info.class_sub == PCI_usb
			&& (dev->info.class_api == PCI_usb_uhci
				|| dev->info.class_api == PCI_usb_ohci
				|| dev->info.class_api == PCI_usb_ehci))
			return true;
		if (dev->child != NULL && has_unremovable_controller(dev->child))
			return true;
	}
	return false;
}


/*!	Stops the devices on \a bus and below: turns off their bus mastering and
	resets them one by one. Goes by the numbers that the bridges have now, not
	by ours, but never beyond \a limit: those belong to other ports. Adds how
	many it found to \a count. Returns false if there is a device that it could
	not reach or reset.
*/
bool
PCI::_HotplugStopDevices(uint8 domain, uint8 bus, uint8 limit, int32& count,
	int depth)
{
	if (depth >= kMaxBridgeDepth)
		return false;

	bool stopped = true;
	int maxBusDevices = _GetDomainData(domain)->max_bus_devices;
	for (int dev = 0; dev < maxBusDevices; dev++) {
		if (ReadConfig(domain, bus, dev, 0, PCI_vendor_id, 2) == 0xffff)
			continue;

		int functions = _NumFunctions(domain, bus, dev);
		for (int function = 0; function < functions; function++) {
			if (ReadConfig(domain, bus, dev, function, PCI_vendor_id, 2)
					== 0xffff)
				continue;
			if ((ReadConfig(domain, bus, dev, function, PCI_header_type, 1)
					& PCI_header_type_mask)
						== PCI_header_type_PCI_to_PCI_bridge) {
				uint8 secondary = ReadConfig(domain, bus, dev, function,
					PCI_secondary_bus, 1);
				uint8 subordinate = ReadConfig(domain, bus, dev, function,
					PCI_subordinate_bus, 1);
				if (secondary <= bus || subordinate < secondary
					|| subordinate > limit
					|| !_HotplugStopDevices(domain, secondary, subordinate,
						count, depth + 1))
					stopped = false;
				continue;
			}

			count++;
			uint16 command = ReadConfig(domain, bus, dev, function,
				PCI_command, 2);
			WriteConfig(domain, bus, dev, function, PCI_command, 2,
				command & ~PCI_command_master);

			uint8 offset;
			if (FindCapability(domain, bus, dev, function, PCI_cap_id_pcie,
					&offset) == B_OK
				&& (ReadConfig(domain, bus, dev, function,
					offset + PCIE_DEVICE_CAPABILITIES, 4)
						& PCIE_FUNCTION_LEVEL_RESET) != 0) {
				uint16 control = ReadConfig(domain, bus, dev, function,
					offset + PCIE_DEVICE_CONTROL, 2);
				WriteConfig(domain, bus, dev, function,
					offset + PCIE_DEVICE_CONTROL, 2,
					control | PCIE_START_FUNCTION_RESET);
				snooze(100000);
				continue;
			}

			uint16 status = PM_NO_SOFT_RESET;
			if (FindCapability(domain, bus, dev, function, PCI_cap_id_pm,
					&offset) == B_OK) {
				offset += PCI_pm_status;
				status = ReadConfig(domain, bus, dev, function, offset, 2);
			}
			if ((status & PM_NO_SOFT_RESET) != 0) {
				stopped = false;
				continue;
			}
			// going to D3 and back resets it; either way takes 10 ms
			status &= ~PCI_pm_mask;
			WriteConfig(domain, bus, dev, function, offset, 2,
				status | PCI_pm_state_d3);
			snooze(10000);
			WriteConfig(domain, bus, dev, function, offset, 2,
				status | PCI_pm_state_d0);
			snooze(10000);
		}
	}
	return stopped;
}


/*!	Lets go of everything behind \a port, for the next scan to set it up
	again. The devices are still there and may be running, but their drivers
	cannot reach them anymore to stop them. Stop them before the drivers free
	the memory that they write to; for the drivers, that is like an unplug.
*/
void
PCI::_HotplugRestart(PCIDev* port, pci_hotplug_changes& changes)
{
	// Nothing behind the port gets to memory without this. It is turned on
	// again with the bus mastering of the first device.
	uint16 command = ReadConfig(port, PCI_command, 2);
	WriteConfig(port, PCI_command, 2, command & ~PCI_command_master);

	// The devices must not go on writing then. Resetting the bus is the last
	// resort: the firmware of a Dell XPS 15 9560 takes any link that goes down
	// as an unplug, and configures the bridges again up to five seconds later.
	uint8 secondary = ReadConfig(port, PCI_secondary_bus, 1);
	int32 found = 0;
	if (secondary != port->child->bus
		|| !_HotplugStopDevices(port->domain, secondary,
			ReadConfig(port, PCI_subordinate_bus, 1), found)
		|| found < count_endpoints(port->child)) {
		dprintf("PCI: hot plug: resetting the bus behind %02x:%02x.%x\n",
			port->bus, port->device, port->function);
		uint16 control = ReadConfig(port, PCI_bridge_control, 2);
		WriteConfig(port, PCI_bridge_control, 2,
			control | PCI_bridge_secondary_bus_reset);
		snooze(2000);
			// the specification asks for at least 1 ms
		WriteConfig(port, PCI_bridge_control, 2, control);
		port->bus_reset_time = system_time();
	}

	_HotplugRemove(port, changes);
}


/*!	Gives every bridge below \a bus numbers out of what is left up to
	\a limit, depth first like the firmware does.
*/
void
PCI::_HotplugNumberBuses(uint8 domain, uint8 bus, uint8& last, uint8 limit,
	int depth)
{
	int maxBusDevices = _GetDomainData(domain)->max_bus_devices;
	for (int dev = 0; dev < maxBusDevices; dev++) {
		if (ReadConfig(domain, bus, dev, 0, PCI_vendor_id, 2) == 0xffff)
			continue;

		int functions = _NumFunctions(domain, bus, dev);
		for (int function = 0; function < functions; function++) {
			if (ReadConfig(domain, bus, dev, function, PCI_device_id, 2)
					== 0xffff)
				continue;
			if (ReadConfig(domain, bus, dev, function, PCI_class_base, 1)
					!= PCI_bridge
				|| ReadConfig(domain, bus, dev, function, PCI_class_sub, 1)
					!= PCI_pci
				|| (ReadConfig(domain, bus, dev, function, PCI_header_type, 1)
					& PCI_header_type_mask)
						!= PCI_header_type_PCI_to_PCI_bridge) {
				// Nothing may write to memory before its driver asks for it.
				uint16 command = ReadConfig(domain, bus, dev, function,
					PCI_command, 2);
				if ((command & PCI_command_master) != 0) {
					WriteConfig(domain, bus, dev, function, PCI_command, 2,
						command & ~PCI_command_master);
				}
				continue;
			}

			// no decoding while the numbers change
			uint16 command = ReadConfig(domain, bus, dev, function,
				PCI_command, 2);
			WriteConfig(domain, bus, dev, function, PCI_command, 2,
				command & ~(PCI_command_io | PCI_command_memory
					| PCI_command_master));

			if (last >= limit || depth >= kMaxBridgeDepth) {
				dprintf("PCI: hot plug: no bus number left for the bridge at "
					"%02x:%02x.%x\n", bus, dev, function);
				WriteConfig(domain, bus, dev, function, PCI_primary_bus, 1,
					bus);
				WriteConfig(domain, bus, dev, function, PCI_secondary_bus, 1,
					0);
				WriteConfig(domain, bus, dev, function, PCI_subordinate_bus, 1,
					0);
				continue;
			}

			uint8 secondary = ++last;
			WriteConfig(domain, bus, dev, function, PCI_primary_bus, 1, bus);
			WriteConfig(domain, bus, dev, function, PCI_secondary_bus, 1,
				secondary);
			WriteConfig(domain, bus, dev, function, PCI_subordinate_bus, 1,
				limit);

			_HotplugNumberBuses(domain, secondary, last, limit, depth + 1);

			WriteConfig(domain, bus, dev, function, PCI_subordinate_bus, 1,
				last);
		}
	}
}


void
PCI::_HotplugDiscoverBus(PCIBus* bus)
{
	int maxBusDevices = _GetDomainData(bus->domain)->max_bus_devices;
	for (int dev = 0; dev < maxBusDevices; dev++) {
		if (ReadConfig(bus->domain, bus->bus, dev, 0, PCI_vendor_id, 2)
				== 0xffff)
			continue;

		int functions = _NumFunctions(bus->domain, bus->bus, dev);
		for (int function = 0; function < functions; function++) {
			if (ReadConfig(bus->domain, bus->bus, dev, function,
					PCI_device_id, 2) == 0xffff)
				continue;
			PCIDev* newDev = _CreateDevice(bus, dev, function);
			if (newDev == NULL)
				continue;
			memset(newDev->window, 0, sizeof(newDev->window));
			memset(newDev->bar, 0, sizeof(newDev->bar));

			if (!is_pci_bridge(newDev))
				continue;
			uint8 secondary = ReadConfig(bus->domain, bus->bus, dev, function,
				PCI_secondary_bus, 1);
			if (secondary == 0 || secondary <= bus->bus)
				continue;
			PCIBus* newBus = _CreateBus(newDev, bus->domain, secondary);
			if (newBus != NULL)
				_HotplugDiscoverBus(newBus);
		}
	}
}


struct bus_needs {
	uint64	memory;
	uint64	prefetchable;
	uint64	io;
};


static void
add_need(uint64& need, uint64 size)
{
	need = min_c(need + min_c(size, kMaxAddressSpace), kMaxAddressSpace);
}


/*!	What the devices on \a bus need of each kind of address space. Bridge
	windows are sized to powers of two so that, allocated largest first, all
	items of a bus pack without gaps.
	With \a smallestWindows, prefetchable memory that has to go through the
	other memory window of a bridge is not counted.
*/
void
PCI::_HotplugSizeBus(PCIBus* bus, bool smallestWindows, bus_needs& needs)
{
	needs.memory = needs.prefetchable = needs.io = 0;

	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->child != NULL) {
			bus_needs child;
			_HotplugSizeBus(dev->child, smallestWindows, child);
			if (_IsHotplugPort(dev, NULL)) {
				child.memory = max_c(child.memory, HOTPLUG_MEMORY_SLACK);
				child.prefetchable = max_c(child.prefetchable,
					HOTPLUG_MEMORY_SLACK);
			}
			if ((ReadConfig(dev, PCI_prefetchable_memory_base, 1) & 0x0f)
					!= 0x01) {
				// The bridge has no prefetchable window, or only one below
				// 4 GB. Everything goes through its other memory window,
				// which has to lie below 4 GB.
				uint64 all = child.memory + child.prefetchable;
				if (!smallestWindows
					&& round_up_power_of_two(round_up(all, MB))
						< 0x100000000ULL)
					child.memory = all;
				child.prefetchable = 0;
			}
			dev->window_size[0] = child.memory != 0
				? round_up_power_of_two(round_up(child.memory, MB)) : 0;
			dev->window_size[1] = child.prefetchable != 0
				? round_up_power_of_two(round_up(child.prefetchable, MB)) : 0;
			dev->window_size[2] = child.io != 0
				? round_up_power_of_two(round_up(child.io, 4096)) : 0;
			add_need(needs.memory, dev->window_size[0]);
			add_need(needs.prefetchable, dev->window_size[1]);
			add_need(needs.io, dev->window_size[2]);
		}

		// bridges can have BARs of their own, too
		for (int i = 0; i < count_bars(dev);) {
			bar_info bar = get_bar_info(dev, i);
			i = bar.next;
			if ((bar.flags & PCI_address_space) != 0)
				add_need(needs.io, bar.size);
			else if ((bar.flags & PCI_address_prefetchable) != 0)
				add_need(needs.prefetchable, bar.size);
			else
				add_need(needs.memory, bar.size);
		}
	}
}


struct hotplug_item {
	PCIDev*	dev;
	int		index;
		// BAR, or for bridges 0 memory, 1 prefetchable, 2 I/O window
	bool	window;
	uint64	size;
	uint32	flags;
};


static void
mark_no_address(PCIBus* bus)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		dev->no_address = true;
		if (dev->child != NULL)
			mark_no_address(dev->child);
	}
}


/*!	Returns how many devices were marked, and clears the marks if \a clear is
	set. Bridges are not counted: what is behind them works without their BARs.
*/
static int32
count_no_address(PCIBus* bus, bool clear)
{
	int32 count = 0;
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->no_address && !is_pci_bridge(dev))
			count++;
		if (clear)
			dev->no_address = false;
		if (dev->child != NULL)
			count += count_no_address(dev->child, clear);
	}
	return count;
}


static void
program_bridge_window(PCI* pci, PCIDev* dev, int index,
	const pci_resource_range* range)
{
	switch (index) {
		case 0:
			if (range == NULL) {
				pci->WriteConfig(dev, PCI_memory_base, 2, 0xfff0);
				pci->WriteConfig(dev, PCI_memory_limit, 2, 0);
			} else {
				uint64 end = range->pci_address + range->size - 1;
				pci->WriteConfig(dev, PCI_memory_base, 2,
					(range->pci_address >> 16) & 0xfff0);
				pci->WriteConfig(dev, PCI_memory_limit, 2,
					(end >> 16) & 0xfff0);
			}
			break;
		case 1:
			if (range == NULL) {
				pci->WriteConfig(dev, PCI_prefetchable_memory_base, 2, 0xfff0);
				pci->WriteConfig(dev, PCI_prefetchable_memory_limit, 2, 0);
				pci->WriteConfig(dev, PCI_prefetchable_memory_base_upper32, 4,
					0);
				pci->WriteConfig(dev, PCI_prefetchable_memory_limit_upper32, 4,
					0);
			} else {
				uint64 end = range->pci_address + range->size - 1;
				pci->WriteConfig(dev, PCI_prefetchable_memory_base_upper32, 4,
					range->pci_address >> 32);
				pci->WriteConfig(dev, PCI_prefetchable_memory_limit_upper32, 4,
					end >> 32);
				pci->WriteConfig(dev, PCI_prefetchable_memory_base, 2,
					(range->pci_address >> 16) & 0xfff0);
				pci->WriteConfig(dev, PCI_prefetchable_memory_limit, 2,
					(end >> 16) & 0xfff0);
			}
			break;
		case 2:
			if (range == NULL) {
				pci->WriteConfig(dev, PCI_io_base, 1, 0xf0);
				pci->WriteConfig(dev, PCI_io_limit, 1, 0);
				pci->WriteConfig(dev, PCI_io_base_upper16, 2, 0);
				pci->WriteConfig(dev, PCI_io_limit_upper16, 2, 0);
			} else {
				uint64 end = range->pci_address + range->size - 1;
				pci->WriteConfig(dev, PCI_io_base_upper16, 2,
					range->pci_address >> 16);
				pci->WriteConfig(dev, PCI_io_limit_upper16, 2, end >> 16);
				pci->WriteConfig(dev, PCI_io_base, 1,
					(range->pci_address >> 8) & 0xf0);
				pci->WriteConfig(dev, PCI_io_limit, 1, (end >> 8) & 0xf0);
			}
			break;
	}
}


/*!	Hands out the address space of \a bus. With \a smallestWindows, memory
	that is not prefetchable comes first, as the rest may not fit.
*/
void
PCI::_HotplugAssignBus(PCIBus* bus, bool smallestWindows)
{
	// at most three windows and two BARs for a bridge, six BARs for the rest
	int maxCount = 0;
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next)
		maxCount += 6;
	if (maxCount == 0)
		return;

	// on the heap: this function recurses
	hotplug_item* items = new(std::nothrow) hotplug_item[maxCount];
	if (items == NULL) {
		mark_no_address(bus);
		return;
	}
	ArrayDeleter<hotplug_item> itemsDeleter(items);
	int count = 0;

	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->child != NULL) {
			static const uint32 kWindowFlags[3] = {
				0,
				PCI_address_prefetchable | PCI_address_type_64,
				PCI_address_space
			};
			for (int i = 0; i < 3; i++) {
				program_bridge_window(this, dev, i, NULL);
				if (dev->window_size[i] == 0)
					continue;
				items[count++] = { dev, i, true, dev->window_size[i],
					kWindowFlags[i] };
			}
		}

		for (int i = 0; i < count_bars(dev);) {
			bar_info bar = get_bar_info(dev, i);
			if (bar.size != 0)
				items[count++] = { dev, i, false, bar.size, bar.flags };
			i = bar.next;
		}
	}

	// largest first, but what may not fit after everything else
	for (int i = 1; i < count; i++) {
		hotplug_item item = items[i];
		bool last = smallestWindows
			&& (item.flags & PCI_address_prefetchable) != 0;
		int j = i - 1;
		while (j >= 0) {
			bool otherLast = smallestWindows
				&& (items[j].flags & PCI_address_prefetchable) != 0;
			if (last != otherLast ? last : items[j].size >= item.size)
				break;
			items[j + 1] = items[j];
			j--;
		}
		items[j + 1] = item;
	}

	for (int i = 0; i < count; i++) {
		hotplug_item& item = items[i];
		bool io = (item.flags & PCI_address_space) != 0;
		PCIResourceWindow& window = io ? bus->io_window : bus->memory_window;
		uint64 alignment = item.window ? (io ? 4096 : MB) : item.size;
		alignment = max_c(alignment, item.size);

		pci_resource_range range = {};
		if (window.AllocateResource(item.size, alignment, range,
				item.flags & (PCI_address_prefetchable | PCI_address_type_64
					| PCI_address_space)) != B_OK) {
			dprintf("PCI: hot plug: no room for %s %d of %02x:%02x.%x (%#"
				B_PRIx64 " bytes)\n", item.window ? "window" : "BAR",
				item.index, item.dev->bus, item.dev->device,
				item.dev->function, item.size);
			// Without I/O ports most devices work. Without their memory,
			// drivers would use whatever is at the address in the BAR.
			if (!item.window && !io)
				item.dev->no_address = true;
			if (!item.window) {
				// an earlier layout may have left an address there
				WriteConfig(item.dev, PCI_base_registers + item.index * 4, 4,
					0);
				if (!io && (item.flags & PCI_address_type)
						== PCI_address_type_64) {
					WriteConfig(item.dev,
						PCI_base_registers + (item.index + 1) * 4, 4, 0);
				}
			}
			continue;
		}

		PCIDev* dev = item.dev;
		if (item.window) {
			dev->window[item.index] = range;
			program_bridge_window(this, dev, item.index, &range);
			PCIResourceWindow& childWindow = io ? dev->child->io_window
				: dev->child->memory_window;
			// keep the prefetchable window apart from the other one, so that
			// the devices below get the kind of memory they asked for
			pci_resource_range childRange = range;
			if (item.index == 1) {
				childRange.address_type
					|= PCI_address_prefetchable | PCI_address_type_64;
			} else if (item.index == 0)
				childRange.address_type &= ~PCI_address_prefetchable;
			childWindow.FreeResource(childRange);
			dprintf("PCI: hot plug: %02x:%02x.%x window %d at %#" B_PRIx64
				", %#" B_PRIx64 " bytes\n", dev->bus, dev->device,
				dev->function, item.index, (uint64)range.pci_address,
				item.size);
		} else {
			dev->bar[item.index] = range;
			WriteConfig(dev, PCI_base_registers + item.index * 4, 4,
				(uint32)range.pci_address);
			if ((item.flags & PCI_address_type) == PCI_address_type_64) {
				WriteConfig(dev, PCI_base_registers + (item.index + 1) * 4, 4,
					(uint32)((uint64)range.pci_address >> 32));
			}
			dprintf("PCI: hot plug: %02x:%02x.%x BAR %d at %#" B_PRIx64
				", %#" B_PRIx64 " bytes\n", dev->bus, dev->device,
				dev->function, item.index, (uint64)range.pci_address,
				item.size);
		}
	}
	itemsDeleter.Delete();

	// bridges decode their windows; the devices below wait for their
	// drivers
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->child == NULL)
			continue;
		uint16 command = ReadConfig(dev, PCI_command, 2);
		command |= PCI_command_memory | PCI_command_master;
		if (dev->window_size[2] != 0)
			command |= PCI_command_io;
		WriteConfig(dev, PCI_command, 2, command);
		_HotplugAssignBus(dev->child, smallestWindows);
	}
}


/*!	Gives the devices on \a bus and below their address space, after taking
	back what an earlier call gave them. Returns how many devices cannot be
	used because there was none for them.
*/
int32
PCI::_HotplugLayOut(PCIBus* bus, bool smallestWindows)
{
	_HotplugRelease(bus);
	count_no_address(bus, true);

	bus_needs needs;
	_HotplugSizeBus(bus, smallestWindows, needs);
	dprintf("PCI: hot plug: devices need memory %#" B_PRIx64 ", prefetchable %#"
		B_PRIx64 ", I/O %#" B_PRIx64 "\n", needs.memory, needs.prefetchable,
		needs.io);
	_HotplugAssignBus(bus, smallestWindows);
	return count_no_address(bus, false);
}


//!	Makes sure the bus behind \a port knows the windows the port decodes.
void
PCI::_HotplugInitWindows(PCIDev* port)
{
	PCIBus* bus = port->child;
	if (port->windows_known)
		return;
	port->windows_known = true;

	// The firmware programmed the port. The windows that could not be
	// reserved at boot are taken as they are.
	_ReadHeaderInfo(port);
	pci_info& info = port->info;

	uint32 memoryBase = ((uint32)info.u.h1.memory_base & 0xfff0) << 16;
	uint32 memoryLimit = (((uint32)info.u.h1.memory_limit & 0xfff0) << 16)
		+ 0xfffff;
	if (port->window[0].size == 0 && !bridge_memory_window_empty(port)) {
		pci_resource_range range = {};
		range.type = B_IO_MEMORY;
		range.pci_address = memoryBase;
		range.host_address = pci_ram_address(memoryBase);
		range.size = (uint64)memoryLimit + 1 - memoryBase;
		bus->memory_window.FreeResource(range);
	}

	uint64 prefetchBase = (((uint64)info.u.h1.prefetchable_memory_base
			& 0xfff0) << 16)
		| ((uint64)info.u.h1.prefetchable_memory_base_upper32 << 32);
	uint64 prefetchLimit = ((((uint64)info.u.h1.prefetchable_memory_limit
			& 0xfff0) << 16)
		| ((uint64)info.u.h1.prefetchable_memory_limit_upper32 << 32))
		+ 0xfffff;
	if (port->window[1].size == 0
		&& !bridge_prefetchable_memory_window_empty(port)) {
		pci_resource_range range = {};
		range.type = B_IO_MEMORY;
		range.address_type = PCI_address_prefetchable | PCI_address_type_64;
		range.pci_address = prefetchBase;
		range.host_address = pci_ram_address(prefetchBase);
		range.size = prefetchLimit + 1 - prefetchBase;
		bus->memory_window.FreeResource(range);
	}

	uint32 ioBase = (((uint32)info.u.h1.io_base & 0xf0) << 8)
		| ((uint32)info.u.h1.io_base_upper16 << 16);
	uint32 ioLimit = ((((uint32)info.u.h1.io_limit & 0xf0) << 8)
		| ((uint32)info.u.h1.io_limit_upper16 << 16)) + 0xfff;
	if (port->window[2].size == 0 && !bridge_io_window_empty(port)) {
		pci_resource_range range = {};
		range.type = B_IO_PORT;
		range.pci_address = ioBase;
		range.host_address = ioBase;
		range.size = ioLimit + 1 - ioBase;
		bus->io_window.FreeResource(range);
	}

	dprintf("PCI: hot plug: %02x:%02x.%x windows from the firmware: memory %#"
		B_PRIx32 "-%#" B_PRIx32 ", prefetchable %#" B_PRIx64 "-%#" B_PRIx64
		", I/O %#" B_PRIx32 "-%#" B_PRIx32 "\n", port->bus, port->device,
		port->function, memoryBase, memoryLimit, prefetchBase, prefetchLimit,
		ioBase, ioLimit);
}


/*!	Remembers a legacy driver that reserved a PCI device (see
	pci_reserve_device()).
*/
void
pci_note_reserving_driver(const char* name)
{
	MutexLocker locker(sReservingDriversLock);
	for (int32 i = 0; i < sReservingDriverCount; i++) {
		if (strcmp(sReservingDrivers[i], name) == 0)
			return;
	}
	if (sReservingDriverCount < (int32)B_COUNT_OF(sReservingDrivers)) {
		strlcpy(sReservingDrivers[sReservingDriverCount++], name,
			B_OS_NAME_LENGTH);
	}
}


/*!	Whether a driver took the device: a legacy driver reserved it, or a
	device manager driver attached below its node.
*/
bool
pci_device_claimed(PCIDev* device)
{
	device_attr matchThis[] = {
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "pci"}},
		{B_PCI_DEVICE_DOMAIN, B_UINT8_TYPE, {.ui8 = device->domain}},
		{B_PCI_DEVICE_BUS, B_UINT8_TYPE, {.ui8 = device->bus}},
		{B_PCI_DEVICE_DEVICE, B_UINT8_TYPE, {.ui8 = device->device}},
		{B_PCI_DEVICE_FUNCTION, B_UINT8_TYPE, {.ui8 = device->function}},
		{NULL}
	};
	device_node* root = gPCI->_GetDomainData(device->domain)->root_node;
	device_node* node = NULL;
	if (gDeviceManager->get_next_child_node(root, matchThis, &node) != B_OK)
		return false;

	device_attr any[] = { {NULL} };
	device_node* child = NULL;
	bool claimed = gDeviceManager->get_next_child_node(node, any, &child)
		== B_OK;
	if (child != NULL)
		gDeviceManager->put_node(child);
	gDeviceManager->put_node(node);
	return claimed;
}


static void
note_added_classes(PCIBus* bus, pci_hotplug_changes& changes)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->no_address) {
			dprintf("PCI: hot plug: %02x:%02x.%x cannot be used, it has no "
				"address space\n", dev->bus, dev->device, dev->function);
		} else if (dev->info.class_base == PCI_network) {
			changes.network_added = true;
			if (changes.network_device_count
					< pci_hotplug_changes::MAX_NETWORK_DEVICES) {
				changes.network_devices[changes.network_device_count++] = dev;
			}
		}
		if (dev->child != NULL)
			note_added_classes(dev->child, changes);
	}
}


status_t
PCI::_HotplugAdd(PCIDev* port, uint8 capability,
	pci_hotplug_changes& changes)
{
	PCIBus* bus = port->child;
	uint8 secondary = ReadConfig(port, PCI_secondary_bus, 1);
	uint8 subordinate = ReadConfig(port, PCI_subordinate_bus, 1);
	if (secondary == 0 || secondary != bus->bus) {
		dprintf("PCI: hot plug: %02x:%02x.%x has no usable bus number\n",
			port->bus, port->device, port->function);
		return B_BAD_VALUE;
	}

	if (_IsSlotPowerOff(port, capability))
		_PowerOnSlot(port, capability);

	// the link may take a while to come up after the power
	bigtime_t deadline = system_time() + 1000000;
	while (!_IsPortLinkUp(port, capability)) {
		if (system_time() > deadline) {
			dprintf("PCI: hot plug: no link behind %02x:%02x.%x\n",
				port->bus, port->device, port->function);
			return B_TIMED_OUT;
		}
		snooze(20000);
	}

	// The device must be left alone for 100 ms once the link is up (PCIe base
	// specification, 6.6.1), and may take up to a second to answer.
	snooze(100000);
	deadline = system_time() + 1000000;
	while (true) {
		uint16 vendor = ReadConfig(port->domain, secondary, 0, 0,
			PCI_vendor_id, 2);
		if (vendor != 0xffff && vendor != 0x0001)
			break;
		if (system_time() > deadline) {
			dprintf("PCI: hot plug: nothing answers behind %02x:%02x.%x\n",
				port->bus, port->device, port->function);
			return B_TIMED_OUT;
		}
		snooze(20000);
	}

	if (!_HotplugWaitForFirmware(port->domain, secondary,
			port->bus_reset_time))
		return B_BUSY;
	port->bus_reset_time = 0;
	if (ReadConfig(port->domain, secondary, 0, 0, PCI_vendor_id, 2) == 0xffff) {
		dprintf("PCI: hot plug: the device behind %02x:%02x.%x went away\n",
			port->bus, port->device, port->function);
		return B_TIMED_OUT;
	}

	dprintf("PCI: hot plug: link up behind %02x:%02x.%x, buses %u-%u\n",
		port->bus, port->device, port->function, secondary, subordinate);

	uint8 last = secondary;
	_HotplugNumberBuses(port->domain, secondary, last, subordinate);
	_HotplugDiscoverBus(bus);
	_ConfigureBridges(bus);
	_RefreshDeviceInfo(bus);

	_HotplugInitWindows(port);
	_HotplugReleaseHeld(port);
	int32 unusable = _HotplugLayOut(bus, false);
	if (unusable != 0) {
		// Prefetchable memory may have been too much for the other window of
		// a bridge. See if windows without it leave out fewer devices.
		dprintf("PCI: hot plug: no address space for %" B_PRId32 " device(s), "
			"trying smaller windows\n", unusable);
		if (_HotplugLayOut(bus, true) > unusable)
			_HotplugLayOut(bus, false);
	}
	_RefreshDeviceInfo(bus);

	// make the devices known to the device manager
	pci_register_devices(_GetDomainData(port->domain)->root_node, bus);
	note_added_classes(bus, changes);
	return B_OK;
}


//!	Gives the address space of \a dev and of what is below it back to \a bus.
void
PCI::_HotplugReleaseDevice(PCIBus* bus, PCIDev* dev)
{
	if (dev->child != NULL) {
		_HotplugRelease(dev->child);
		dev->child->io_window.MakeEmpty();
		dev->child->memory_window.MakeEmpty();
		for (int i = 0; i < 3; i++) {
			if (dev->window[i].size == 0)
				continue;
			PCIResourceWindow& window = i == 2 ? bus->io_window
				: bus->memory_window;
			window.FreeResource(dev->window[i]);
			dev->window[i] = {};
		}
	}
	for (int i = 0; i < 6; i++) {
		if (dev->bar[i].size == 0)
			continue;
		PCIResourceWindow& window = dev->bar[i].type == B_IO_PORT
			? bus->io_window : bus->memory_window;
		window.FreeResource(dev->bar[i]);
		dev->bar[i] = {};
	}
}


void
PCI::_HotplugRelease(PCIBus* bus)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next)
		_HotplugReleaseDevice(bus, dev);
}


/*!	Whether a driver may still use the addresses of \a dev, which went away, or
	of a device that is or was below it. Called with the device manager's lock.
*/
static bool
is_still_used(PCIDev* dev)
{
	if (dev->has_users && !dev->left_alone)
		return true;
	if (atomic_get(&dev->reserved) != 0)
		return true;
	for (PCIDev* held = dev->held; held != NULL; held = held->next_held) {
		if (is_still_used(held))
			return true;
	}
	if (dev->child == NULL)
		return false;
	for (PCIDev* child = dev->child->child; child != NULL;
			child = child->next) {
		if (is_still_used(child))
			return true;
	}
	return false;
}


/*!	Gives back the address space of the devices that were behind \a port and
	whose drivers let go of them in the meantime.
*/
void
PCI::_HotplugReleaseHeld(PCIDev* port)
{
	RecursiveLocker locker(device_manager_get_lock());
	PCIDev** link = &port->held;
	while (*link != NULL) {
		PCIDev* dev = *link;
		if (is_still_used(dev)) {
			dprintf("PCI: hot plug: a driver still uses %02x:%02x.%x, which "
				"went away, or a device behind it: its addresses stay "
				"taken\n", dev->bus, dev->device, dev->function);
			link = &dev->next_held;
			continue;
		}
		*link = dev->next_held;
		dev->next_held = NULL;
		_HotplugReleaseDevice(port->child, dev);
	}
}


/*!	Tells the drivers that asked for it that their devices are gone, while
	the device nodes still exist. Called without the device manager's lock.
*/
static void
call_removal_hooks(PCIBus* bus)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->child != NULL)
			call_removal_hooks(dev->child);

		RecursiveLocker locker(device_manager_get_lock());
		dev->removed = true;
		void (*hook)(void*) = dev->removal_hook;
		void* cookie = dev->removal_cookie;
		dev->removal_hook = NULL;
		dev->left_alone = hook != NULL;
		locker.Unlock();

		if (hook != NULL)
			hook(cookie);
	}
}


void
PCI::_HotplugRemove(PCIDev* port, pci_hotplug_changes& changes)
{
	PCIBus* bus = port->child;

	if (!port->windows_known
		&& ReadConfig(port, PCI_vendor_id, 2) != 0xffff) {
		// What could not be reserved at boot, as the window was not known, is
		// taken now: otherwise it would look free while a driver still uses it.
		_HotplugInitWindows(port);
		_ReserveBARs(bus);
	}

	call_removal_hooks(bus);
	pci_unregister_devices(_GetDomainData(port->domain)->root_node, bus,
		&changes);

	// A driver that is still in use, like that of a disk with a mounted volume,
	// goes on writing to the registers. They must not become those of the next
	// device.
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		dev->next_held = port->held;
		port->held = dev;
	}
	_HotplugReleaseHeld(port);

	PCIBus* orphan = new(std::nothrow) PCIBus;
	if (orphan != NULL) {
		orphan->parent = NULL;
		orphan->child = bus->child;
		orphan->domain = bus->domain;
		orphan->bus = bus->bus;
		// the oldest ones are long detached; their devices stay allocated
		atomic_pointer_set(&sOrphans[sNextOrphan], orphan);
		atomic_set(&sNextOrphan, (sNextOrphan + 1) % kMaxOrphans);
	}

	// The device structures stay allocated: drivers and device nodes that
	// still hold them must not touch freed memory.
	bus->child = NULL;
}


/*!	Ports where the last attempt failed are left out until their time comes,
	unless \a retryAll is set.
*/
void
PCI::_HotplugScan(PCIBus* bus, bool retryAll, uint32& added, uint32& removed,
	pci_hotplug_changes& changes)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		uint8 capability;
		if (_IsHotplugPort(dev, &capability)) {
			if (dev->child->child == NULL) {
				if (_IsPortOccupied(dev, capability)
					&& (retryAll || system_time() >= dev->retry_time)) {
					status_t status = _HotplugAdd(dev, capability, changes);
					if (status == B_OK && dev->child->child != NULL) {
						added++;
						dev->retry_interval = dev->retry_time = 0;
					} else if (!retryAll && status != B_BUSY) {
						// a link without a device that answers: try again
						// less and less often
						dev->retry_interval = dev->retry_interval == 0
							? kWatchRetryInterval
							: min_c(dev->retry_interval * 2,
								kWatchMaxRetryInterval);
						dev->retry_time = system_time() + dev->retry_interval;
					}
				}
			} else if (!_IsPortLinkUp(dev, capability)
				&& ReadConfig(dev->child->child, PCI_vendor_id, 2) == 0xffff) {
				// (a link that only retrains leaves the devices alone)
				dprintf("PCI: hot plug: link down behind %02x:%02x.%x\n",
					dev->bus, dev->device, dev->function);
				if (dev->firmware_restarts == kNoFirmwareRestart)
					dev->firmware_restarts = 0;
				forget_restarts(dev, kRestartSettleTime);
				_HotplugRemove(dev, changes);
				removed++;
				continue;
			} else if (dev->firmware_restarts != kNoFirmwareRestart
				&& _HotplugWasReconfigured(dev->child)) {
				// While it has to wait, leave the ports further down alone:
				// they may not be where we look for them anymore.
				if (!is_restart_due(dev))
					continue;
				if (has_unremovable_controller(dev->child)) {
					dprintf("PCI: hot plug: the bridges behind %02x:%02x.%x "
						"changed, but a USB controller there cannot be "
						"removed\n", dev->bus, dev->device, dev->function);
					dev->firmware_restarts = kNoFirmwareRestart;
					dev->firmware_restart_time = system_time();
					continue;
				}
				// the devices can only be reached once the bridges have numbers
				if (!_HotplugWaitForFirmware(dev->domain, dev->child->bus, 0))
					continue;
				if (dev->firmware_restarts < kMaxFirmwareRestarts)
					dev->firmware_restarts++;
				dprintf("PCI: hot plug: the bridges behind %02x:%02x.%x "
					"changed, starting over (%u)\n", dev->bus, dev->device,
					dev->function, dev->firmware_restarts);
				_HotplugRestart(dev, changes);
				dev->firmware_restart_time = system_time();
				removed++;
				continue;
			}
		}
		if (dev->child != NULL)
			_HotplugScan(dev->child, retryAll, added, removed, changes);
	}
}


/*!	Finds a device that went away behind a hot plug port. Without the hot
	plug lock, which callers of FindDevice() may hold: the entries are only
	ever set, and what they point to is never freed.
	With \a reserved, only finds one that a legacy driver still holds.
*/
PCIDev*
PCI::_FindOrphanDevice(uint8 domain, uint8 bus, uint8 device, uint8 function,
	bool reserved)
{
	int32 next = atomic_get(&sNextOrphan);
	for (int32 i = 0; i < kMaxOrphans; i++) {
		int32 index = (next + kMaxOrphans - 1 - i) % kMaxOrphans;
		PCIBus* orphan = atomic_pointer_get(&sOrphans[index]);
		if (orphan == NULL)
			continue;
		PCIDev* found = _FindDevice(orphan, domain, bus, device, function);
		if (found != NULL && (!reserved || atomic_get(&found->reserved) != 0))
			return found;
	}
	return NULL;
}


PCIDev*
PCI::FindReservedOrphan(uint8 domain, uint8 bus, uint8 device, uint8 function)
{
	return _FindOrphanDevice(domain, bus, device, function, true);
}


/*!	Finds the last device that left from there and that a legacy driver still
	holds. Takes no locks: the FreeBSD layer calls this with its own held.
*/
static status_t
pci_get_removed_device(uint8 virtualBus, uint8 device, uint8 function,
	void** _removedDevice)
{
	uint8 domain, bus;
	status_t status = gPCI->ResolveVirtualBus(virtualBus, &domain, &bus);
	if (status != B_OK)
		return status;

	PCIDev* dev = gPCI->FindReservedOrphan(domain, bus, device, function);
	if (dev == NULL)
		return B_ENTRY_NOT_FOUND;
	*_removedDevice = dev;
	return B_OK;
}


static void
pci_release_removed_device(void* removedDevice)
{
	atomic_set(&((PCIDev*)removedDevice)->reserved, 0);
}


static status_t
pci_unconfigure_removed_msi(void* removedDevice)
{
	return gPCI->UnconfigureMSI((PCIDev*)removedDevice);
}


/*!	A legacy driver gave a device back that has left the bus. */
status_t
pci_unreserve_removed_device(uint8 virtualBus, uint8 device, uint8 function)
{
	void* removedDevice;
	status_t status = pci_get_removed_device(virtualBus, device, function,
		&removedDevice);
	if (status == B_OK)
		pci_release_removed_device(removedDevice);
	return status;
}


status_t
PCI::RescanHotplug(uint32* _added, uint32* _removed, bool retryAll)
{
	MutexLocker locker(sHotplugLock);
	if (atomic_get(&sWatchSuspended) != 0)
		return B_BUSY;
	atomic_add(&sRescans, 1);

	uint32 added = 0, removed = 0;
	pci_hotplug_changes changes;
	for (uint32 domain = 0; domain < fDomainCount; domain++) {
		if (atomic_get(&fDomainData[domain].hotplug_ready) != 0) {
			_HotplugScan(fDomainData[domain].bus, retryAll, added, removed,
				changes);
		}
	}

	locker.Unlock();

	// Legacy drivers (the FreeBSD network drivers among them) took their
	// devices when they were loaded, and do not hear from the device manager:
	// asked for their devices again, they let those that went away go, and
	// find the ones that came.
	for (int32 i = 0; i < changes.legacy_driver_count; i++) {
		dprintf("PCI: hot plug: asking %s for its devices again\n",
			changes.legacy_drivers[i]);
		devfs_rescan_driver(changes.legacy_drivers[i]);
	}
	if (changes.network_added) {
		// The drivers that took PCI devices before most likely take this one
		// too (the adapter of a dock that comes back): they go first, as
		// loading every network driver takes seconds while a dock's USB
		// devices come up too.
		char names[B_COUNT_OF(sReservingDrivers)][B_OS_NAME_LENGTH];
		int32 count;
		{
			MutexLocker namesLocker(sReservingDriversLock);
			count = sReservingDriverCount;
			memcpy(names, sReservingDrivers, sizeof(names));
		}
		for (int32 i = 0; i < count; i++)
			devfs_rescan_driver(names[i]);

		bool unclaimed = false;
		for (int32 i = 0; i < changes.network_device_count; i++) {
			if (!pci_device_claimed(changes.network_devices[i]))
				unclaimed = true;
		}
		if (unclaimed || changes.network_device_count == 0) {
			dprintf("PCI: hot plug: looking for a driver for the new network "
				"device\n");
			devfs_probe_new_hardware("net");
		}
	}

	atomic_add(&sRescans, -1);

	if (_added != NULL)
		*_added = added;
	if (_removed != NULL)
		*_removed = removed;
	return B_OK;
}


/*!	Looks for hot plug ports whose link does not match what is behind them:
	a link or a card behind an empty port, or a link that went down while
	nothing answers behind the port anymore (a link that drops for a moment,
	while it retrains, leaves the devices alone). Also finds ports where the
	bridges behind were changed by the firmware.
*/
void
PCI::_HotplugCheck(PCIBus* bus, bool& populated, bool& changed)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		uint8 capability;
		if (_IsHotplugPort(dev, &capability)) {
			PCIDev* behind = dev->child->child;
			if (behind == NULL) {
				if (!_IsPortOccupied(dev, capability)) {
					dev->retry_interval = dev->retry_time = 0;
					forget_restarts(dev, kRestartSettleTime);
				} else if (system_time() >= dev->retry_time)
					changed = true;
				continue;
			}
			populated = true;
			forget_restarts(dev, kRestartForgetTime);
			if (!_IsPortLinkUp(dev, capability)
				&& ReadConfig(behind, PCI_vendor_id, 2) == 0xffff) {
				changed = true;
				continue;
			}
			if (dev->firmware_restarts != kNoFirmwareRestart
				&& _HotplugWasReconfigured(dev->child)) {
				if (is_restart_due(dev))
					changed = true;
				continue;
			}
		}
		if (dev->child != NULL)
			_HotplugCheck(dev->child, populated, changed);
	}
}


void
PCI::_HotplugWatch()
{
	int32 confirmations = 0;
	while (true) {
		bigtime_t interval = kWatchEmptyInterval;
		if (atomic_get(&sWatchSuspended) == 0
			&& system_time() >= atomic_get64(&sWatchResumeTime)) {
			bool populated = false, changed = false;
			MutexLocker locker(sHotplugLock);
			for (uint32 domain = 0; domain < fDomainCount; domain++) {
				if (atomic_get(&fDomainData[domain].hotplug_ready) != 0) {
					_HotplugCheck(fDomainData[domain].bus, populated,
						changed);
				}
			}
			locker.Unlock();

			// a change has to be seen twice
			if (changed && ++confirmations >= 2) {
				uint32 added = 0, removed = 0;
				RescanHotplug(&added, &removed, false);
				if (added != 0 || removed != 0) {
					dprintf("PCI: hot plug: %" B_PRIu32 " port(s) gained "
						"devices, %" B_PRIu32 " lost them\n", added, removed);
				}
				confirmations = 0;
			} else if (!changed)
				confirmations = 0;

			if (confirmations > 0)
				interval = kWatchConfirmInterval;
			else if (populated)
				interval = kWatchPopulatedInterval;
		} else if (atomic_get(&sWatchSuspended) == 0)
			interval = max_c(1,
				atomic_get64(&sWatchResumeTime) - system_time());
		else
			interval = B_INFINITE_TIMEOUT;

		status_t status = acquire_sem_etc(sWatchSem, 1,
			interval == B_INFINITE_TIMEOUT ? 0 : B_RELATIVE_TIMEOUT, interval);
		if (status == B_BAD_SEM_ID)
			break;
	}
}


status_t
PCI::_HotplugWatchThread(void* data)
{
	((PCI*)data)->_HotplugWatch();
	return B_OK;
}


bool
PCI::_HasHotplugPort(PCIBus* bus)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (_IsHotplugPort(dev, NULL))
			return true;
		if (dev->child != NULL && _HasHotplugPort(dev->child))
			return true;
	}
	return false;
}


/*!	Starts watching the hot plug ports of a domain, if there are any. All of
	its devices must be registered.
	The caller holds the device manager's lock. The watcher takes that one
	while it holds the hot plug lock, so this must not use the latter.
*/
void
PCI::StartHotplugWatch(domain_data* domainData)
{
	if (!_HasHotplugPort(domainData->bus))
		return;

	atomic_set(&domainData->hotplug_ready, 1);
	if (atomic_test_and_set(&sWatchStarted, 1, 0) != 0)
		return;

	sWatchSem = create_sem(0, "pci hotplug watch");
	if (sWatchSem < 0) {
		atomic_set(&sWatchStarted, 0);
		return;
	}
	sWatchThread = spawn_kernel_thread(&_HotplugWatchThread,
		"pci hotplug watch", B_NORMAL_PRIORITY, this);
	if (sWatchThread < 0) {
		delete_sem(sWatchSem);
		sWatchSem = -1;
		atomic_set(&sWatchStarted, 0);
		return;
	}
	resume_thread(sWatchThread);
	dprintf("PCI: hot plug: watching the hot plug ports\n");
}


/*!	The system sleeps: the links go down with it, that is no unplug.
	Fails when a device is being added or removed right now: its state could
	not be saved. A scan can need the device manager's lock, which our caller
	holds, so this must not wait for the scan to end.
*/
status_t
PCI::SuspendHotplugWatch()
{
	atomic_add(&sWatchSuspended, 1);

	// the watcher holds the lock for a moment whenever it looks at the links
	if (mutex_lock_with_timeout(&sHotplugLock, B_RELATIVE_TIMEOUT, 100000)
			!= B_OK) {
		ResumeHotplugWatch();
		return B_BUSY;
	}
	mutex_unlock(&sHotplugLock);

	// drivers may still be taking or leaving a device
	if (atomic_get(&sRescans) != 0) {
		ResumeHotplugWatch();
		return B_BUSY;
	}
	return B_OK;
}


void
PCI::ResumeHotplugWatch()
{
	atomic_set64(&sWatchResumeTime, system_time() + kWatchResumeDelay);
	if (atomic_add(&sWatchSuspended, -1) == 1 && sWatchSem >= 0)
		release_sem_etc(sWatchSem, 1, B_DO_NOT_RESCHEDULE);
}


// #pragma mark - module


static status_t
pci_hotplug_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		{
			module_info* pci;
			return get_module(B_PCI_MODULE_NAME, &pci);
		}
		case B_MODULE_UNINIT:
			return put_module(B_PCI_MODULE_NAME);
	}
	return B_BAD_VALUE;
}


pci_hotplug_module_info gPCIHotplugModule = {
	.info = { B_PCI_HOTPLUG_MODULE_NAME, 0, pci_hotplug_std_ops },
	.rescan = [](uint32* added, uint32* removed) {
		return gPCI->RescanHotplug(added, removed, true);
	},
	.set_removal_hook = pci_device_set_removal_hook,
	.get_removed_device = pci_get_removed_device,
	.release_removed_device = pci_release_removed_device,
	.unconfigure_removed_msi = pci_unconfigure_removed_msi,
};
