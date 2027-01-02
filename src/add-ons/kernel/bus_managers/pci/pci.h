/*
 * Copyright 2003-2008, Marcus Overhagen. All rights reserved.
 * Copyright 2005-2008, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 *
 * Distributed under the terms of the MIT License.
 */
#ifndef __PCI_H__
#define __PCI_H__

#include <bus/PCI.h>

#include <VectorMap.h>

#include "pci_msi.h"


#define TRACE_PCI
#ifndef TRACE_PCI
#	define TRACE(x)
#else
#	define TRACE(x) dprintf x
#endif

struct PCIDev;


class PCIResourceWindow {
public:
	status_t		AllocateResource(uint64 size, uint64 alignment, pci_resource_range& out, uint8 flags);
	void			FreeResource(pci_resource_range resource);
	status_t		ReserveResource(uint64 start, uint64 size, pci_resource_range& out);
	bool			IsEmpty() const { return fResources.Count() == 0; }
	void			MakeEmpty() { fResources.MakeEmpty(); }

private:
	void			_MergeResourcesAt(int lower, int upper);

	Vector<pci_resource_range> fResources;
};


struct PCIBus {
	PCIDev *			parent;
	PCIDev *			child;
	uint8				domain;
	uint8				bus;

	PCIResourceWindow	io_window;
	PCIResourceWindow	memory_window;
};


struct PCIDev {
	PCIDev *			next;
	PCIBus *			parent;
	PCIBus *			child;
	uint8				domain;
	uint8				bus;
	uint8				device;
	uint8				function;
	pci_info			info;

	msi_info			msi;
	msix_info			msix;
	ht_mapping_info		ht_mapping;

	pci_resource_range	bar[6];
	pci_resource_range	window[3];
		// bridge windows, as they were taken from the parent bus:
		// memory, prefetchable, I/O
	uint64				window_size[3];

	bool				no_address;
		// hot plugged, and there was no room for its memory: its registers
		// are nowhere, drivers must not get it

	// for hot plug ports, protected by the hot plug lock
	bool				windows_known;
		// the bus behind it has all windows that the port decodes
	bigtime_t			retry_interval;
	bigtime_t			retry_time;
		// what is behind it could not be used: leave it alone until then
	uint8				firmware_restarts;
	bigtime_t			firmware_restart_time;
		// how often it was set up again since the last unplug that was not
		// shortly after that, or in the last minutes, and when last
		// (kNoFirmwareRestart: it cannot be)
	bigtime_t			bus_reset_time;
		// when the bus behind it was reset for that, until it is set up again

	// protected by the device manager's lock
	bool				removed;
		// it has left the bus
	void				(*removal_hook)(void* cookie);
	void*				removal_cookie;
	bool				has_users;
		// a driver uses it through its device node
	bool				left_alone;
		// its driver was told that it is gone, and does not touch it anymore
	int32				reserved;
		// a legacy driver reserved it, and uses it until it lets go of it;
		// atomic, as it is also cleared without the lock

	// protected by the hot plug lock
	PCIDev*				held;
		// for hot plug ports: devices that went away, but whose addresses a
		// driver still uses, linked through next_held
	PCIDev*				next_held;

	// config space saved by PCI::SaveState() for a suspend to RAM
	uint32				saved_header[16];
	uint8				saved_pcie_offset;
	uint16				saved_pcie_control[4];
	uint32*				saved_msix_table;
};


struct bridge_bus_windows;

struct PCIBridgeResourceRequirements {
	uint64				memorySize;
	uint64				memoryAlignment;
	uint64				ioSize;
	uint64				ioAlignment;
	bool				overflow;
};

struct domain_data {
	~domain_data()
	{
#if !(defined(__i386__) || defined(__x86_64__))
		if (io_port_area >= 0)
			delete_area(io_port_area);
#endif
	}

	// These two are set in PCI::AddController:
	pci_controller_module_info *controller;
	void *				controller_cookie;
	device_node *		root_node;
	PCIBus *			bus;
	int32				hotplug_ready = 0;
		// all devices are registered, the hot plug watcher may look at it

	// All the rest is set in PCI::InitDomainData
	int					max_bus_devices;
	uint8				start_bus;
	uint8				end_bus;
	Vector<pci_resource_range> ranges;

#if !(defined(__i386__) || defined(__x86_64__))
	area_id				io_port_area = -1;
	uint8 *				io_port_adr = NULL;
#endif
};


class PCI {
public:
							PCI();
							~PCI();

			void			InitDomainData(domain_data &data);
			void			InitBus(PCIBus *bus);

			status_t		AddController(pci_controller_module_info *controller,
								void *controllerCookie, device_node *rootNode,
								domain_data **domainData);

			status_t		LookupRange(uint32 type, phys_addr_t pciAddr,
								uint8 &domain, pci_resource_range &range, uint8 **mappedAdr = NULL);

			status_t		GetNthInfo(long index, pci_info *outInfo);

			status_t		ReadConfig(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint16 offset, uint8 size,
								uint32 *value);
			uint32			ReadConfig(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint16 offset, uint8 size);
			uint32			ReadConfig(PCIDev *device, uint16 offset,
								uint8 size);

			status_t		WriteConfig(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint16 offset, uint8 size,
								uint32 value);
			status_t		WriteConfig(PCIDev *device, uint16 offset,
								uint8 size, uint32 value);

			status_t		FindCapability(uint8 domain, uint8 bus,
								uint8 device, uint8 function, uint8 capID,
								uint8 *offset = NULL);
			status_t		FindCapability(PCIDev *device, uint8 capID,
								uint8 *offset = NULL);
			status_t		FindExtendedCapability(uint8 domain, uint8 bus,
								uint8 device, uint8 function, uint16 capID,
								uint16 *offset = NULL);
			status_t		FindExtendedCapability(PCIDev *device,
								uint16 capID, uint16 *offset = NULL);
			status_t		FindHTCapability(uint8 domain, uint8 bus,
								uint8 device, uint8 function, uint16 capID,
								uint8 *offset);
			status_t		FindHTCapability(PCIDev *device,
								uint16 capID, uint8 *offset = NULL);

			status_t		ResolveVirtualBus(uint8 virtualBus, uint8 *domain,
								uint8 *bus);

			PCIDev *		FindDevice(uint8 domain, uint8 bus, uint8 device,
								uint8 function);
			PCIDev *		FindReservedOrphan(uint8 domain, uint8 bus,
								uint8 device, uint8 function);

			void			ClearDeviceStatus(PCIBus *bus, bool dumpStatus);

			uint8			GetPowerstate(PCIDev *device);
			status_t		GetPowerstate(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint8* state);
			void			SetPowerstate(PCIDev *device, uint8 state);
			status_t		SetPowerstate(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint8 newState);

			void			RefreshDeviceInfo();

			status_t		UpdateInterruptLine(uint8 domain, uint8 bus,
								uint8 device, uint8 function,
								uint8 newInterruptLineValue);

			uint32			GetMSICount(PCIDev *device);
			status_t		ConfigureMSI(PCIDev *device, uint32 count, uint32 *startVector);
			status_t		UnconfigureMSI(PCIDev *device);
			status_t		EnableMSI(PCIDev *device);
			status_t		DisableMSI(PCIDev *device);
			uint32			GetMSIXCount(PCIDev *device);
			status_t		ConfigureMSIX(PCIDev *device, uint32 count, uint32 *startVector);
			status_t		EnableMSIX(PCIDev *device);

			status_t		SaveState(PCIBus *bus);
			void			RestoreState(PCIBus *bus);

			status_t		RescanHotplug(uint32* added, uint32* removed,
								bool retryAll);
			void			StartHotplugWatch(domain_data* domainData);
			status_t		SuspendHotplugWatch();
			void			ResumeHotplugWatch();

private:
	static	status_t		_HotplugWatchThread(void* data);
			void			_HotplugWatch();
			void			_HotplugCheck(PCIBus* bus, bool& populated,
								bool& changed);
			bool			_HasHotplugPort(PCIBus* bus);
			PCIDev*			_FindOrphanDevice(uint8 domain, uint8 bus,
								uint8 device, uint8 function,
								bool reserved = false);
			bool			_IsHotplugPort(PCIDev* dev, uint8* capability);
			bool			_IsPortLinkUp(PCIDev* dev, uint8 capability);
			bool			_IsSlotPowerOff(PCIDev* dev, uint8 capability);
			bool			_IsPortOccupied(PCIDev* dev, uint8 capability);
			void			_PowerOnSlot(PCIDev* dev, uint8 capability);
			void			_HotplugNumberBuses(uint8 domain, uint8 bus,
								uint8& last, uint8 limit, int depth = 0);
			void			_HotplugReadBridges(uint8 domain, uint8 bus,
								uint8 limit, uint32& state, int depth = 0);
			bool			_HotplugWaitForFirmware(uint8 domain, uint8 bus,
								bigtime_t resetTime);
			bool			_HotplugIsBridgeUnchanged(PCIDev* dev);
			bool			_HotplugWasReconfigured(PCIBus* bus);
			void			_HotplugDiscoverBus(PCIBus* bus);
			int32			_HotplugLayOut(PCIBus* bus, bool smallestWindows);
			void			_HotplugSizeBus(PCIBus* bus, bool smallestWindows,
								struct bus_needs& needs);
			void			_HotplugAssignBus(PCIBus* bus,
								bool smallestWindows);
			void			_HotplugInitWindows(PCIDev* port);
			status_t		_HotplugAdd(PCIDev* port, uint8 capability,
								struct pci_hotplug_changes& changes);
			void			_HotplugReleaseDevice(PCIBus* bus, PCIDev* dev);
			void			_HotplugRelease(PCIBus* bus);
			void			_HotplugReleaseHeld(PCIDev* port);
			void			_HotplugRemove(PCIDev* port,
								struct pci_hotplug_changes& changes);
			bool			_HotplugStopDevices(uint8 domain, uint8 bus,
								uint8 limit, int32& count, int depth = 0);
			void			_HotplugRestart(PCIDev* port,
								struct pci_hotplug_changes& changes);
			void			_HotplugScan(PCIBus* bus, bool retryAll,
								uint32& added, uint32& removed,
								struct pci_hotplug_changes& changes);

			void			_EnumerateBus(uint8 domain, uint8 bus,
								uint8 *subordinateBus = NULL, uint8 depth = 0,
								uint8 maxBus = 0xff);
			bool			_ScanBridgeTopology(uint8 domain, uint8 bus,
								bool assignInvalid, bridge_bus_windows *windows);

			void			_FixupDevices(uint8 domain, uint8 bus);

			void			_DiscoverBus(PCIBus *bus);
			void			_DiscoverDevice(PCIBus *bus, uint8 dev,
								uint8 function);

			PCIDev *		_CreateDevice(PCIBus *parent, uint8 dev,
								uint8 function);
			PCIBus *		_CreateBus(PCIDev *parent, uint8 domain,
								uint8 bus);

			status_t		_GetNthInfo(PCIBus *bus, long *currentIndex,
								long wantIndex, pci_info *outInfo);
			void			_ReadBasicInfo(PCIDev *dev);
			void			_ReadHeaderInfo(PCIDev *dev);

			void			_ConfigureBridges(PCIBus *bus);
			void			_ConfigureASPM(PCIBus *bus);
			void			_ReserveBARs(PCIBus *bus);
			void			_AssignBARs(PCIBus *bus);
			void			_ComputeBridgeRequirements(PCIBus *bus,
								PCIBridgeResourceRequirements &requirements);
			void			_AssignBridgeWindows(PCIDev *dev);
			void			_RefreshDeviceInfo(PCIBus *bus);

			uint64			_BarSize(uint64 bits);
			size_t			_GetBarInfo(PCIDev *dev, uint8 offset,
								uint32 &ramAddress, uint32 &pciAddress,
								uint32 &size, uint8 &flags,
								uint32 *highRAMAddress = NULL,
								uint32 *highPCIAddress = NULL,
								uint32 *highSize = NULL);
			void			_GetRomBarInfo(PCIDev *dev, uint8 offset,
								uint32 &address, uint32 *size = NULL,
								uint8 *flags = NULL);

public:
			domain_data *	_GetDomainData(uint8 domain);

private:
			status_t		_CreateVirtualBus(uint8 domain, uint8 bus,
								uint8 *virtualBus);

			int				_NumFunctions(uint8 domain, uint8 bus,
								uint8 device);
			PCIDev *		_FindDevice(PCIBus *current, uint8 domain,
								uint8 bus, uint8 device, uint8 function);

			void			_HtMSIMap(PCIDev *device, uint64 address);
			void			_ReadMSIInfo(PCIDev *device);
			void			_ReadMSIXInfo(PCIDev *device);
			void			_ReadHtMappingInfo(PCIDev *device);
			status_t		_UnconfigureMSIX(PCIDev *device);
			status_t		_DisableMSIX(PCIDev *device);

			void			_EnableBusMasterOnBridges(PCIDev *device);
			status_t		_SaveDeviceState(PCIDev *device);
			void			_RestoreDeviceState(PCIDev *device);

private:
	enum { MAX_PCI_DOMAINS = 8 };

	domain_data				fDomainData[MAX_PCI_DOMAINS];
	uint8					fDomainCount;
	bool					fBusEnumeration;

	typedef VectorMap<uint8, uint16> VirtualBusMap;

	VirtualBusMap			fVirtualBusMap;
	int						fNextVirtualBus;
};

extern PCI *gPCI;

/*!	What a hot plug rescan changed, for what has to follow outside of the
	hot plug lock: the legacy drivers that held a device that went away, and
	whether network devices came.
*/
struct pci_hotplug_changes {
	enum { MAX_LEGACY_DRIVERS = 8, MAX_NETWORK_DEVICES = 8 };

	char	legacy_drivers[MAX_LEGACY_DRIVERS][B_OS_NAME_LENGTH];
	int32	legacy_driver_count;
	bool	network_added;
	PCIDev*	network_devices[MAX_NETWORK_DEVICES];
	int32	network_device_count;

	pci_hotplug_changes()
		:
		legacy_driver_count(0),
		network_added(false),
		network_device_count(0)
	{
	}

	void AddLegacyDriver(const char* name);
};

void pci_note_reserving_driver(const char* name);
status_t pci_unreserve_removed_device(uint8 virtualBus, uint8 device,
	uint8 function);
bool pci_device_claimed(PCIDev* device);

bool bridge_memory_window_empty(const PCIDev* dev);
bool bridge_prefetchable_memory_window_empty(const PCIDev* dev);
bool bridge_io_window_empty(const PCIDev* dev);

void pci_register_devices(device_node* root, PCIBus* bus);
status_t pci_device_set_removal_hook(pci_device* device,
	void (*hook)(void* cookie), void* cookie);
void pci_unregister_devices(device_node* root, PCIBus* bus,
	pci_hotplug_changes* changes = NULL);



extern "C" {

status_t	pci_init(void);
status_t	pci_init_deferred(void);
void		pci_uninit(void);

long		pci_get_nth_pci_info(long index, pci_info *outInfo);

uint32		pci_read_config(uint8 virtualBus, uint8 device, uint8 function,
				uint16 offset, uint8 size);
void		pci_write_config(uint8 virtualBus, uint8 device, uint8 function,
				uint16 offset, uint8 size, uint32 value);

void		__pci_resolve_virtual_bus(uint8 virtualBus, uint8 *domain, uint8 *bus);

}

#endif	/* __PCI_H__ */
