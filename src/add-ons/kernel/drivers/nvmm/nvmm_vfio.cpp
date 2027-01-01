/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * VFIO-lite PCIe passthrough & in-kernel MSI/MSI-X forwarding for NVMM.
 */

#include <KernelExport.h>
#include <OS.h>
#include <PCI.h>

#include <debug.h>
#include <frame_buffer_console.h>
#include <kernel.h>
#include <lock.h>
#include <team.h>
#include <thread.h>
#include <vm/vm.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "nvmm_pt.h"
#include "nvmm_dma_recovery.h"
#include "nvmm_igd_display.h"
#include "nvmm_kdl_fb.h"
#include "nvmm_irqchip.h"
#include "nvmm_s3_logic.h"
#include "nvmm_vtd_logic.h"
}

#define NVMM_PT_MAX_DEVICES		8U
#define NVMM_PT_MAX_MSI_VECTORS		32U
#define NVMM_PT_MAX_MMIO_MAPS		32U
#define NVMM_PT_MAX_PINNED_RANGES	32U
#define NVMM_PT_KDL_FB_SLOTS		2U

#define PCI_CAP_ID_PCIE			0x10U
#define PCIE_DEVCAP_FLR			(1U << 28)
#define PCIE_DEVCTL_INIT_FLR		(1U << 15)
#define PCIE_DEVSTA_TRANS_PENDING	(1U << 5)

#define PCI_CAP_ID_AF			0x13U
#define PCI_AF_CAP_TP			(1U << 0)
#define PCI_AF_CAP_FLR			(1U << 1)
#define PCI_AF_CTRL_FLR			(1U << 0)
#define PCI_AF_STATUS_TP		(1U << 0)

#define PCI_EXT_CAP_ID_ACS		0x000DU
#define PCI_ACS_CAP_OFF			0x04U
#define PCI_ACS_CTRL_OFF		0x06U
#define PCI_ACS_CTRL_SV			(1U << 0)
#define PCI_ACS_CTRL_RR			(1U << 2)
#define PCI_ACS_CTRL_CR			(1U << 3)
#define PCI_ACS_CTRL_UF			(1U << 4)
#define PCI_ACS_ISOLATION_MASK \
	(PCI_ACS_CTRL_SV | PCI_ACS_CTRL_RR | PCI_ACS_CTRL_CR | PCI_ACS_CTRL_UF)

#define PCIE_CAPS_PORT_TYPE_MASK	0x00F0U
#define PCIE_CAPS_PORT_TYPE_SHIFT	4U
#define PCIE_PORT_TYPE_ROOT_PORT	0x4U
#define PCIE_PORT_TYPE_DOWNSTREAM	0x6U
#define PCIE_PORT_TYPE_PCIE_TO_PCI	0x7U

struct nvmm_pt_msi_entry {
	bool active;
	uint32_t seq;		/* Seqlock (odd = writer updating addr/data) */
	uint32_t host_vector;
	struct nvmm_machine *mach;
	uint64_t guest_msi_addr;
	uint32_t guest_msi_data;
};

struct nvmm_pt_kdl_fb_slot {
	bool valid;
	area_id area;
	void *kva;
	uint32_t bar_index;
	uint64_t bar_offset;
	uint64_t map_size;
};

struct nvmm_pt_device {
	bool present;
	uint32_t handle;
	uint16_t segment;
	uint8_t bus;
	uint8_t dev;
	uint8_t func;
	bool reserved_pci;
	bool vtd_attached;
	bool is_intel_igd;
	bool is_display;
	bool has_flr;
	uint8_t pcie_cap_off;
	bool has_af_flr;
	uint8_t af_cap_off;
	bool msi_configured;
	bool msix_configured;
	uint32_t msi_start_vector;
	uint32_t msi_vector_count;
	bool s3_saved;
	uint32_t saved_pci_header[16];
	bool saved_msi_valid;
	struct nvmm_s3_msi_state saved_msi;
	bool kdl_fb_active;
	uint32_t kdl_fb_lru;
	uint32_t kdl_last_width;
	uint32_t kdl_last_height;
	uint32_t kdl_last_depth;
	bigtime_t kdl_miss_window_start;
	uint32_t kdl_miss_count;
	struct nvmm_pt_kdl_fb_slot kdl_slots[NVMM_PT_KDL_FB_SLOTS];
	struct nvmm_pt_bar_desc bars[6];
	bool has_msix_table;
	uint64_t msix_table_hpa;
	uint64_t msix_table_size;
	bool has_msix_pba;
	uint64_t msix_pba_hpa;
	uint64_t msix_pba_size;
	struct nvmm_pt_msi_entry msi_entries[NVMM_PT_MAX_MSI_VECTORS];
};

struct nvmm_pt_mmio_map {
	bool present;
	uint32_t pt_handle;
	gpaddr_t gpa;
	paddr_t hpa;
	size_t size;
	uint32_t memtype;
};

struct nvmm_pt_pinned_range {
	bool present;
	uintptr_t hva;
	gpaddr_t gpa;
	size_t size;
	void **pages;
	size_t page_count;
};

struct nvmm_pt_state {
	mutex lock;
	bool quarantined;
	int driver_fd;
	struct nvmm_vtd_domain *vtd_domain;
	uint32_t next_handle;
	struct nvmm_pt_device devices[NVMM_PT_MAX_DEVICES];
	struct nvmm_pt_mmio_map mmio_maps[NVMM_PT_MAX_MMIO_MAPS];
	struct nvmm_pt_pinned_range pinned[NVMM_PT_MAX_PINNED_RANGES];
};

// A fault can affect more than one requester on a shared unit. Do not admit
// new PCI or DMA-map work after an unconfirmed transition on this boot.
static bool sDmaUncertain;
static bool sShuttingDown;
// Once activated, unit-global tables (including host passthrough contexts)
// stay live even after the last VM is destroyed. Hold the driver until reset.
static int sUnitDriverFd = -1;
// Global ownership lock for frame_buffer_console so multi-VM / multi-device
// teardown can never clobber another VM's active KDL console.
static mutex sKdlFbLock = MUTEX_INITIALIZER("nvmm_kdl_fb");
static struct nvmm_pt_device *sKdlFbOwner = NULL;

static void nvmm_pt_kdl_fb_release_locked(struct nvmm_pt_device *device);


extern "C" void
nvmm_pt_begin_shutdown(void)
{
	__atomic_store_n(&sShuttingDown, true, __ATOMIC_RELEASE);
}


static inline bool
nvmm_pt_is_shutting_down(void)
{
	return __atomic_load_n(&sShuttingDown, __ATOMIC_ACQUIRE) || gKernelShutdown;
}


extern "C" bool
nvmm_pt_dma_uncertain(void)
{
	return __atomic_load_n(&sDmaUncertain, __ATOMIC_ACQUIRE);
}


extern "C" bool
nvmm_pt_machine_is_quarantined(struct nvmm_machine *mach)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	return pt != NULL && __atomic_load_n(&pt->quarantined, __ATOMIC_ACQUIRE);
}


static int
nvmm_pt_hold_driver_locked(struct nvmm_pt_state *pt)
{
	if (pt->driver_fd >= 0 || __atomic_load_n(&sUnitDriverFd, __ATOMIC_ACQUIRE) >= 0)
		return 0;
	int fd = os_nvmm_hold_driver();
	if (fd < 0)
		return fd;
	pt->driver_fd = fd;
	return 0;
}


static void
nvmm_pt_hold_units_until_reset(struct nvmm_pt_state *pt)
{
	if (pt->driver_fd < 0)
		return;
	int empty = -1;
	if (__atomic_compare_exchange_n(&sUnitDriverFd, &empty, pt->driver_fd,
			false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		pt->driver_fd = -1;
	}
}


/* -------------------------------------------------------------------------- */
/* Fast In-Kernel Hardware MSI/MSI-X Forwarding ISR                           */
/* -------------------------------------------------------------------------- */

static int32
nvmm_pt_msi_isr(void *data)
{
	struct nvmm_pt_msi_entry *ent = (struct nvmm_pt_msi_entry *)data;
	if (!__atomic_load_n(&ent->active, __ATOMIC_ACQUIRE))
		return B_UNHANDLED_INTERRUPT;

	/* Tear-free seqlock read of (guest_msi_addr, guest_msi_data) */
	uint64_t addr = 0;
	uint32_t mdata = 0;
	for (int retry = 0; retry < 16; retry++) {
		uint32_t s1 = __atomic_load_n(&ent->seq, __ATOMIC_ACQUIRE);
		if ((s1 & 1U) != 0)
			continue;
		addr = __atomic_load_n(&ent->guest_msi_addr, __ATOMIC_RELAXED);
		mdata = __atomic_load_n(&ent->guest_msi_data, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint32_t s2 = __atomic_load_n(&ent->seq, __ATOMIC_RELAXED);
		if (s1 == s2) {
			(void)nvmm_vlapic_msi_inject(ent->mach, addr, mdata);
			return B_HANDLED_INTERRUPT;
		}
	}
	return B_HANDLED_INTERRUPT;
}


/* -------------------------------------------------------------------------- */
/* PCI Helpers (FLR Reset, BAR Discovery, MSI Cleanup)                        */
/* -------------------------------------------------------------------------- */

static void
nvmm_pt_do_flr(pci_module_info *pci, uint8_t bus, uint8_t dev, uint8_t func,
	bool has_flr, uint8_t pcie_off, bool has_af_flr, uint8_t af_off)
{
	/* Always disable Bus Master & INTx before reset/detach */
	uint16_t orig_cmd = (uint16_t)pci->read_pci_config(bus, dev, func,
		PCI_command, 2);
	if (orig_cmd == UINT16_MAX)
		return;
	uint16_t safe_cmd = (uint16_t)((orig_cmd & ~PCI_command_master)
		| PCI_command_int_disable);
	pci->write_pci_config(bus, dev, func, PCI_command, 2, safe_cmd);

	bool do_pcie_flr = (has_flr && pcie_off != 0);
	bool do_af_flr = (!do_pcie_flr && has_af_flr && af_off != 0);
	if (!do_pcie_flr && !do_af_flr)
		return;

	/* Save BAR0..BAR5 because PCIe/AF FLR resets BAR registers */
	uint32_t saved_bars[6];
	for (int i = 0; i < 6; i++) {
		saved_bars[i] = pci->read_pci_config(bus, dev, func,
			(uint16_t)(PCI_base_registers + i * 4), 4);
	}

	if (do_pcie_flr) {
		/* Wait briefly for pending transactions to drain */
		for (int i = 0; i < 100; i++) {
			uint16_t devsta = (uint16_t)pci->read_pci_config(bus, dev, func,
				(uint16_t)(pcie_off + 0x0A), 2);
			if ((devsta & PCIE_DEVSTA_TRANS_PENDING) == 0)
				break;
			snooze(1000);
		}

		uint16_t devctl = (uint16_t)pci->read_pci_config(bus, dev, func,
			(uint16_t)(pcie_off + 0x08), 2);
		pci->write_pci_config(bus, dev, func, (uint16_t)(pcie_off + 0x08), 2,
			devctl | PCIE_DEVCTL_INIT_FLR);
	} else {
		/* PCI Advanced Features (AF) FLR (used by Intel Root-Complex IGD) */
		for (int i = 0; i < 100; i++) {
			uint8_t afsta = (uint8_t)pci->read_pci_config(bus, dev, func,
				(uint16_t)(af_off + 0x05), 1);
			if ((afsta & PCI_AF_STATUS_TP) == 0)
				break;
			snooze(1000);
		}
		pci->write_pci_config(bus, dev, func, (uint16_t)(af_off + 0x04), 1,
			PCI_AF_CTRL_FLR);
	}

	/* PCIe / AF spec requires at least 100 ms after FLR initiation, plus
	 * CRS polling (PCI_vendor_id != 0xFFFF) up to 1s before BAR restore. */
	snooze(100000);
	for (int i = 0; i < 100; i++) {
		uint16_t vid = (uint16_t)pci->read_pci_config(bus, dev, func,
			PCI_vendor_id, 2);
		if (vid != UINT16_MAX && vid != 0)
			break;
		snooze(10000);
	}

	/* Restore host-assigned BARs while keeping Bus Master OFF and INTx masked */
	for (int i = 0; i < 6; i++) {
		pci->write_pci_config(bus, dev, func,
			(uint16_t)(PCI_base_registers + i * 4), 4, saved_bars[i]);
	}
	pci->write_pci_config(bus, dev, func, PCI_command, 2, safe_cmd);
}


struct nvmm_igd_display_snapshot {
	area_id area;
	volatile uint32_t *mmio;
	struct nvmm_igd_display_state state;
};


static void
nvmm_pt_release_igd_snapshot(struct nvmm_igd_display_snapshot *snapshot,
	bool restore)
{
	if (snapshot->area < 0)
		return;
	if (restore)
		nvmm_igd_restore(snapshot->mmio, &snapshot->state);
	delete_area(snapshot->area);
	snapshot->area = -1;
}


/*
 * Quiesce active Intel IGD UEFI GOP / i915 primary/cursor display planes BEFORE
 * disabling Bus Master or transitioning VT-d remapping on DRHD[0]. Otherwise
 * the live display engine keeps issuing DMA reads to stolen/guest RAM across
 * the VT-d transition, causing DMA faults and scrambled screen noise.
 */
static int
nvmm_pt_quiesce_igd_display(pci_module_info *pci, uint8_t bus, uint8_t dev,
	uint8_t func, const struct nvmm_pt_bar_desc bars[6],
	struct nvmm_igd_display_snapshot *snapshot = NULL)
{
	uint16_t cmd = (uint16_t)pci->read_pci_config(bus, dev, func,
		PCI_command, 2);
	if (cmd == UINT16_MAX)
		return EIO;
	if ((cmd & PCI_command_memory) == 0)
		return 0;
	if (bars[0].hpa == 0 || (bars[0].flags & NVMM_PT_BAR_IO) != 0 ||
	    bars[0].size < 0x80000ULL || (bars[0].hpa & (B_PAGE_SIZE - 1)) != 0 ||
	    bars[0].hpa > UINT64_MAX - 0x74000ULL) {
		return EINVAL;
	}

	void *va = NULL;
	area_id area = map_physical_memory("nvmm_igd_quiesce",
		(phys_addr_t)(bars[0].hpa + 0x70000ULL), 0x4000,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &va);
	if (area < 0)
		return EIO;
	if (va == NULL) {
		delete_area(area);
		return EIO;
	}

	volatile uint32_t *mmio = (volatile uint32_t *)va;
	bool disabled_any = nvmm_igd_quiesce(mmio,
		snapshot != NULL ? &snapshot->state : NULL);
	if (snapshot != NULL && disabled_any) {
		snapshot->area = area;
		snapshot->mmio = mmio;
	} else
		delete_area(area);

	/* Allow ~1.5 VBlanks (at 60 Hz) for double-buffered plane disable to latch */
	if (disabled_any) {
		dprintf("nvmm_vfio: quiesced active Intel IGD boot display planes\n");
		snooze(25000);
	}
	return 0;
}


static int
nvmm_pt_disable_msi(pci_module_info *pci, const struct nvmm_pt_device *device)
{
	if (pci == NULL)
		return ENODEV;
	int error = pci->disable_msi(device->bus, device->dev, device->func);
	if (error != B_OK)
		return error;

	uint8_t capability = device->msix_configured ? PCI_cap_id_msix : PCI_cap_id_msi;
	uint8_t offset;
	if (pci->find_pci_capability(device->bus, device->dev, device->func,
			capability, &offset) != B_OK) {
		return EIO;
	}
	uint16_t control_offset = device->msix_configured ? PCI_msix_control : PCI_msi_control;
	uint16_t enable = device->msix_configured ? PCI_msix_control_enable : PCI_msi_control_enable;
	uint16_t control = (uint16_t)pci->read_pci_config(device->bus, device->dev,
		device->func, (uint16_t)(offset + control_offset), 2);
	return (control & enable) == 0 ? 0 : EIO;
}


static int
nvmm_pt_unmap_msi_locked(pci_module_info *pci, struct nvmm_pt_device *ptd,
	bool release_vectors = true)
{
	bool configured = ptd->msi_configured || ptd->msix_configured;
	int error = 0;
	if (configured)
		error = nvmm_pt_disable_msi(pci, ptd);

	for (uint32_t i = 0; i < NVMM_PT_MAX_MSI_VECTORS; i++) {
		if (!ptd->msi_entries[i].active)
			continue;
		__atomic_store_n(&ptd->msi_entries[i].active, false, __ATOMIC_RELEASE);
		status_t status = remove_io_interrupt_handler(
			(long)ptd->msi_entries[i].host_vector, nvmm_pt_msi_isr, &ptd->msi_entries[i]);
		if (error == 0 && status != B_OK)
			error = status;
	}

	// Do not recycle vectors while the function may still target them.
	if (release_vectors && error == 0 && configured) {
		error = pci->unconfigure_msi(ptd->bus, ptd->dev, ptd->func);
		if (error == 0) {
			ptd->msi_configured = false;
			ptd->msix_configured = false;
			ptd->msi_start_vector = 0;
			ptd->msi_vector_count = 0;
		}
	}
	return error;
}


static bool
nvmm_pt_find_pci_info(pci_module_info *pci, uint8_t bus, uint8_t dev,
	uint8_t func, pci_info *out_info)
{
	for (long idx = 0; pci->get_nth_pci_info(idx, out_info) == B_OK; idx++) {
		if (out_info->bus == bus && out_info->device == dev &&
		    out_info->function == func)
			return true;
	}
	return false;
}


static void
nvmm_pt_read_bars(pci_module_info *pci, const pci_info *pinfo,
	struct nvmm_pt_bar_desc bars[6])
{
	memset(bars, 0, sizeof(struct nvmm_pt_bar_desc) * 6);
	if ((pinfo->header_type & PCI_header_type_mask) != PCI_header_type_generic)
		return;

	for (int i = 0; i < 6; i++) {
		uint32_t raw_size = pinfo->u.h0.base_register_sizes[i];
		uint8_t raw_flags = pinfo->u.h0.base_register_flags[i];

		if ((raw_flags & PCI_address_space) != 0) {
			if (raw_size == 0)
				continue;
			bars[i].hpa = pinfo->u.h0.base_registers[i];
			bars[i].size = raw_size;
			bars[i].flags = NVMM_PT_BAR_IO;
			continue;
		}

		uint64_t hpa = (uint64_t)pinfo->u.h0.base_registers[i];
		uint64_t size = (uint64_t)raw_size;
		uint32_t bflags = 0;
		if ((raw_flags & PCI_address_prefetchable) != 0)
			bflags |= NVMM_PT_BAR_PREFETCH;

		if ((raw_flags & PCI_address_type) == PCI_address_type_64 && i < 5) {
			bflags |= NVMM_PT_BAR_64BIT;
			uint32_t hi = pci->read_pci_config(pinfo->bus, pinfo->device,
				pinfo->function, (uint16_t)(PCI_base_registers + (i + 1) * 4), 4);
			if (hi == UINT32_MAX) {
				i++; /* Skip upper 32-bit BAR slot */
				continue;
			}
			hpa |= ((uint64_t)hi << 32);
			size |= ((uint64_t)pinfo->u.h0.base_register_sizes[i + 1] << 32);
			if (hpa != 0 && size >= B_PAGE_SIZE &&
			    (size & (size - 1ULL)) == 0 && hpa + size > hpa) {
				bars[i].hpa = hpa;
				bars[i].size = size;
				bars[i].flags = bflags;
			}
			i++; /* Skip upper 32-bit BAR slot */
		} else if (hpa != 0 && size >= B_PAGE_SIZE &&
		    (size & (size - 1ULL)) == 0 && hpa + size > hpa) {
			bars[i].hpa = hpa;
			bars[i].size = size;
			bars[i].flags = bflags;
		}
	}
}


static struct nvmm_pt_device *
nvmm_pt_find_device_locked(struct nvmm_pt_state *pt, uint32_t handle)
{
	if (handle == 0 || pt->quarantined)
		return NULL;
	for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
		if (pt->devices[i].present && pt->devices[i].handle == handle)
			return &pt->devices[i];
	}
	return NULL;
}


static void
nvmm_pt_drop_mmio_locked(struct nvmm_machine *mach, struct nvmm_pt_state *pt,
	uint32_t handle)
{
	for (uint32_t i = 0; i < NVMM_PT_MAX_MMIO_MAPS; i++) {
		struct nvmm_pt_mmio_map *map = &pt->mmio_maps[i];
		if (!map->present || (handle != 0 && map->pt_handle != handle))
			continue;
		os_vmspace_unmap_mmio(mach->vm, map->gpa, map->size);
		map->present = false;
	}
}


static int
nvmm_pt_mask_dma(pci_module_info *pci, const struct nvmm_pt_device *device)
{
	if (pci == NULL)
		return ENODEV;
	uint16_t command = (uint16_t)pci->read_pci_config(device->bus, device->dev,
		device->func, PCI_command, 2);
	if (command == UINT16_MAX)
		return EIO;
	pci->write_pci_config(device->bus, device->dev, device->func, PCI_command, 2,
		(command & ~PCI_command_master) | PCI_command_int_disable);
	command = (uint16_t)pci->read_pci_config(device->bus, device->dev,
		device->func, PCI_command, 2);
	return (command & PCI_command_master) == 0 ? 0 : EIO;
}


static void
nvmm_pt_quarantine_locked(struct nvmm_machine *mach, struct nvmm_pt_state *pt,
	pci_module_info *pci, int error)
{
	if (pt->quarantined)
		return;

	__atomic_store_n(&pt->quarantined, true, __ATOMIC_RELEASE);
	__atomic_store_n(&sDmaUncertain, true, __ATOMIC_RELEASE);
	dprintf("nvmm: VM %u DMA state uncertain (%d); retaining PCI and VM resources until reboot\n",
		mach->machid, error);

	bool acquired_pci = false;
	if (pci == NULL) {
		acquired_pci = get_module(B_PCI_MODULE_NAME, (module_info **)&pci) == B_OK;
		if (!acquired_pci)
			pci = NULL;
	}
	for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
		struct nvmm_pt_device *device = &pt->devices[i];
		if (!device->present)
			continue;
		nvmm_pt_kdl_fb_release_locked(device);
		(void)nvmm_pt_mask_dma(pci, device);
		(void)nvmm_pt_unmap_msi_locked(pci, device, false);
	}
	if (acquired_pci)
		put_module(B_PCI_MODULE_NAME);
	nvmm_pt_drop_mmio_locked(mach, pt, 0);
	os_ipi_kick(mach->vm);
}


static int nvmm_pt_wait_for_dma(const struct nvmm_pt_device *device,
	pci_module_info *pci);


static void
nvmm_pt_kdl_fb_release_locked(struct nvmm_pt_device *device)
{
	if (device == NULL)
		return;
	/*
	 * Stop on-screen debug output and restore/clear frame_buffer_console
	 * under sKdlFbLock BEFORE deleting our WC kernel areas so
	 * sConsole.frame_buffer can never dangle if another CPU is inside
	 * console_put_glyph() (SEC-38).
	 */
	mutex_lock(&sKdlFbLock);
	if (sKdlFbOwner == device) {
		debug_stop_screen_debug_output();
		(void)frame_buffer_update(0, 0, 0, 0, 0);
		sKdlFbOwner = NULL;
	}
	mutex_unlock(&sKdlFbLock);

	device->kdl_fb_active = false;
	device->kdl_last_width = 0;
	device->kdl_last_height = 0;
	device->kdl_last_depth = 0;
	for (uint32_t i = 0; i < NVMM_PT_KDL_FB_SLOTS; i++) {
		if (device->kdl_slots[i].valid) {
			delete_area(device->kdl_slots[i].area);
			memset(&device->kdl_slots[i], 0, sizeof(device->kdl_slots[i]));
		}
	}
}


static int
nvmm_pt_detach_locked(struct nvmm_machine *mach, struct nvmm_pt_state *pt,
	pci_module_info *pci, struct nvmm_pt_device *device)
{
	nvmm_pt_kdl_fb_release_locked(device);
	nvmm_pt_drop_mmio_locked(mach, pt, device->handle);
	int error = nvmm_pt_unmap_msi_locked(pci, device, false);
	if (error == 0 && pci == NULL)
		error = ENODEV;
	if (error == 0 && device->is_intel_igd) {
		error = nvmm_pt_quiesce_igd_display(pci, device->bus, device->dev,
			device->func, device->bars);
	}
	if (error == 0)
		error = nvmm_pt_mask_dma(pci, device);
	if (error == 0)
		error = nvmm_pt_wait_for_dma(device, pci);
	if (error == 0) {
		nvmm_pt_do_flr(pci, device->bus, device->dev, device->func,
			device->has_flr, device->pcie_cap_off, device->has_af_flr,
			device->af_cap_off);
		error = nvmm_pt_mask_dma(pci, device);
	}
	if (error == 0 && device->vtd_attached) {
		error = nvmm_vtd_detach_device(pt->vtd_domain, device->segment,
			device->bus, device->dev, device->func);
	}
	if (error == 0)
		error = nvmm_pt_unmap_msi_locked(pci, device);
	if (error == 0 && device->reserved_pci) {
		error = pci->unreserve_device(device->bus, device->dev, device->func,
			"nvmm_vfio", mach);
	}
	if (error != 0) {
		nvmm_pt_quarantine_locked(mach, pt, pci, error);
		return error;
	}

	memset(device, 0, sizeof(*device));
	return 0;
}


/* -------------------------------------------------------------------------- */
/* Machine Lifecycle Hooks                                                    */
/* -------------------------------------------------------------------------- */

extern "C" void
nvmm_pt_machine_init(struct nvmm_machine *mach)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)calloc(1, sizeof(*pt));
	if (pt != NULL) {
		mutex_init(&pt->lock, "nvmm_pt");
		pt->driver_fd = -1;
	}
	mach->pt = pt;
}


struct nvmm_pt_retire_context {
	struct nvmm_machine *mach;
	struct nvmm_pt_state *pt;
	pci_module_info *pci;
};


static int
nvmm_pt_revoke_devices(void *cookie)
{
	struct nvmm_pt_retire_context *context = (struct nvmm_pt_retire_context *)cookie;
	struct nvmm_pt_state *pt = context->pt;
	for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
		if (!pt->devices[i].present)
			continue;
		int error = nvmm_pt_detach_locked(context->mach, pt, context->pci,
			&pt->devices[i]);
		if (error != 0)
			return error;
	}
	return 0;
}


static void
nvmm_pt_release_backing(void *cookie)
{
	struct nvmm_pt_retire_context *context = (struct nvmm_pt_retire_context *)cookie;
	struct nvmm_pt_state *pt = context->pt;
	nvmm_pt_drop_mmio_locked(context->mach, pt, 0);
	if (pt->vtd_domain != NULL)
		nvmm_vtd_domain_destroy(pt->vtd_domain);
	for (uint32_t i = 0; i < NVMM_PT_MAX_PINNED_RANGES; i++) {
		if (pt->pinned[i].present)
			os_vmspace_unpin_pages(pt->pinned[i].pages, pt->pinned[i].page_count);
	}
}


extern "C" int
nvmm_pt_machine_destroy(struct nvmm_machine *mach)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return 0;

	pci_module_info *pci = NULL;
	bool have_pci = get_module(B_PCI_MODULE_NAME, (module_info **)&pci) == B_OK;
	if (!have_pci)
		pci = NULL;

	mutex_lock(&pt->lock);
	struct nvmm_pt_retire_context context = {mach, pt, pci};
	int error = nvmm_dma_retire(pt->quarantined, &context, nvmm_pt_revoke_devices,
		nvmm_pt_release_backing);
	if (error != 0) {
		mutex_unlock(&pt->lock);
		if (have_pci)
			put_module(B_PCI_MODULE_NAME);
		return error;
	}

	int driver_fd = pt->driver_fd;
	mutex_unlock(&pt->lock);
	if (have_pci)
		put_module(B_PCI_MODULE_NAME);

	__atomic_store_n(&mach->pt, NULL, __ATOMIC_RELEASE);
	mutex_destroy(&pt->lock);
	free(pt);
	if (driver_fd >= 0)
		os_nvmm_release_driver(driver_fd);
	return 0;
}


extern "C" int
nvmm_pt_machine_suspend(struct nvmm_machine *mach)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return 0;
	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK)
		return ENODEV;

	if (mutex_lock_with_timeout(&pt->lock, B_RELATIVE_TIMEOUT, 2000000)
		!= B_OK) {
		put_module(B_PCI_MODULE_NAME);
		return EBUSY;
	}
	for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
		struct nvmm_pt_device *ptd = &pt->devices[i];
		if (!ptd->present || ptd->s3_saved)
			continue;
		for (uint8_t d = 0; d < 16; d++) {
			ptd->saved_pci_header[d] = pci->read_pci_config(
				ptd->bus, ptd->dev, ptd->func, (uint8_t)(d * 4U), 4);
		}
		ptd->saved_msi_valid = false;
		if (ptd->msi_configured) {
			uint8_t off = 0;
			if (pci->find_pci_capability(ptd->bus, ptd->dev, ptd->func,
					PCI_cap_id_msi, &off) == B_OK
				&& off >= NVMM_S3_PCI_CAP_MIN_OFF
				&& (off & 3U) == 0 && off <= 0xF6U) {
				uint16_t ctrl = (uint16_t)pci->read_pci_config(
					ptd->bus, ptd->dev, ptd->func,
					(uint8_t)(off + PCI_msi_control), 2);
				bool is_64 = (ctrl & PCI_msi_control_64bit) != 0;
				if (ctrl != UINT16_MAX && nvmm_s3_msi_cap_valid(off, is_64)) {
					uint32_t addr_lo = pci->read_pci_config(
						ptd->bus, ptd->dev, ptd->func,
						(uint8_t)(off + PCI_msi_address), 4);
					uint32_t addr_hi = 0;
					uint16_t data = 0;
					if (is_64) {
						addr_hi = pci->read_pci_config(
							ptd->bus, ptd->dev, ptd->func,
							(uint8_t)(off + PCI_msi_address_high), 4);
						data = (uint16_t)pci->read_pci_config(
							ptd->bus, ptd->dev, ptd->func,
							(uint8_t)(off + PCI_msi_data_64bit), 2);
					} else {
						data = (uint16_t)pci->read_pci_config(
							ptd->bus, ptd->dev, ptd->func,
							(uint8_t)(off + PCI_msi_data), 2);
					}
					ptd->saved_msi.cap_off = off;
					ptd->saved_msi.ctrl = ctrl;
					ptd->saved_msi.addr_lo = addr_lo;
					ptd->saved_msi.addr_hi = addr_hi;
					ptd->saved_msi.data = data;
					ptd->saved_msi_valid = true;
				}
			}
		}
		uint16_t cmd = (uint16_t)pci->read_pci_config(
			ptd->bus, ptd->dev, ptd->func, PCI_command, 2);
		if (cmd != UINT16_MAX && (cmd & PCI_command_master) != 0) {
			pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
				PCI_command, 2, (uint32_t)(cmd & ~PCI_command_master));
			/* Read back to flush posted config write before VT-d TE=0. */
			(void)pci->read_pci_config(ptd->bus, ptd->dev, ptd->func,
				PCI_command, 2);
		}
		ptd->s3_saved = true;
		dprintf("nvmm_vfio: saved S3 PCI state for %02x:%02x.%u (msi=%d)\n",
			ptd->bus, ptd->dev, ptd->func, ptd->saved_msi_valid ? 1 : 0);
	}
	mutex_unlock(&pt->lock);
	put_module(B_PCI_MODULE_NAME);
	return 0;
}


extern "C" void
nvmm_pt_machine_resume(struct nvmm_machine *mach, bool vtd_ok)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return;
	if (!vtd_ok) {
		/* Fail closed: never re-enable Bus Master DMA when VT-d TE!=1. */
		__atomic_store_n(&pt->quarantined, true, __ATOMIC_RELEASE);
		__atomic_store_n(&sDmaUncertain, true, __ATOMIC_RELEASE);
		dprintf("nvmm_vfio: VT-d resume failed; quarantining VM & keeping BME off\n");
		return;
	}
	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK)
		return;

	if (mutex_lock_with_timeout(&pt->lock, B_RELATIVE_TIMEOUT, 2000000)
		!= B_OK) {
		put_module(B_PCI_MODULE_NAME);
		return;
	}
	for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
		struct nvmm_pt_device *ptd = &pt->devices[i];
		if (!ptd->present || !ptd->s3_saved)
			continue;
		uint16_t cur_cmd = (uint16_t)pci->read_pci_config(
			ptd->bus, ptd->dev, ptd->func, PCI_command, 2);
		if (cur_cmd != UINT16_MAX
			&& (cur_cmd & (PCI_command_io | PCI_command_memory
				| PCI_command_master)) != 0) {
			pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
				PCI_command, 2,
				(uint32_t)(cur_cmd & ~(PCI_command_io | PCI_command_memory
					| PCI_command_master)));
		}
		for (uint8_t d = 4; d <= 9; d++) {
			if (ptd->saved_pci_header[d] != UINT32_MAX) {
				pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
					(uint8_t)(d * 4U), 4, ptd->saved_pci_header[d]);
			}
		}
		if (ptd->saved_pci_header[3] != UINT32_MAX) {
			pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
				0x0C, 2, ptd->saved_pci_header[3] & 0xFFFFU);
		}
		if (ptd->saved_pci_header[15] != UINT32_MAX) {
			pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
				0x3C, 1, ptd->saved_pci_header[15] & 0xFFU);
		}
		if (ptd->saved_msi_valid) {
			struct nvmm_s3_msi_write ops[5];
			size_t n = nvmm_s3_build_msi_restore_ops(&ptd->saved_msi, ops, 5);
			for (size_t k = 0; k < n; k++) {
				pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
					ops[k].offset, ops[k].size, ops[k].value);
			}
		}
		uint16_t cmd = (uint16_t)(ptd->saved_pci_header[1] & 0xFFFFU);
		if (cmd != UINT16_MAX) {
			pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
				PCI_command, 2, cmd);
		}
		ptd->s3_saved = false;
		ptd->saved_msi_valid = false;
		dprintf("nvmm_vfio: restored S3 PCI state for %02x:%02x.%u\n",
			ptd->bus, ptd->dev, ptd->func);
	}
	mutex_unlock(&pt->lock);
	put_module(B_PCI_MODULE_NAME);
}


extern "C" void
nvmm_pt_machine_quiesce(struct nvmm_machine *mach)
{
	// The caller holds the machine read lock, which protects pt's lifetime.
	// Use a bounded lock wait (200 ms) so an active ioctl finishes before
	// we quiesce hardware DMA (SEC-39).
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return;
	if (mutex_lock_with_timeout(&pt->lock, B_RELATIVE_TIMEOUT, 2000000) != B_OK) {
		dprintf("nvmm_vfio: shutdown quiesce lock timeout; marking DMA uncertain\n");
		__atomic_store_n(&sDmaUncertain, true, __ATOMIC_RELEASE);
		return;
	}

	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) == B_OK) {
		for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
			struct nvmm_pt_device *device = &pt->devices[i];
			if (!device->present)
				continue;
			nvmm_pt_kdl_fb_release_locked(device);
			if (device->is_intel_igd) {
				(void)nvmm_pt_quiesce_igd_display(pci, device->bus,
					device->dev, device->func, device->bars);
			}
			(void)nvmm_pt_mask_dma(pci, device);
			(void)nvmm_pt_wait_for_dma(device, pci);
			if (device->msi_configured || device->msix_configured)
				(void)nvmm_pt_disable_msi(pci, device);
		}
		put_module(B_PCI_MODULE_NAME);
	}
	mutex_unlock(&pt->lock);
}


extern "C" bool
nvmm_pt_hva_is_pinned(struct nvmm_machine *mach, uintptr_t hva, size_t size)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL || size == 0 || hva + size < hva)
		return false;

	uintptr_t end = hva + size;
	bool pinned = false;
	mutex_lock(&pt->lock);
	for (uint32_t i = 0; i < NVMM_PT_MAX_PINNED_RANGES; i++) {
		if (!pt->pinned[i].present)
			continue;
		uintptr_t p_start = pt->pinned[i].hva;
		uintptr_t p_end = p_start + pt->pinned[i].size;
		if (hva < p_end && end > p_start) {
			pinned = true;
			break;
		}
	}
	mutex_unlock(&pt->lock);
	return pinned;
}


extern "C" bool
nvmm_pt_gpa_is_pinned(struct nvmm_machine *mach, gpaddr_t gpa, size_t size)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL || size == 0 || gpa + size < gpa)
		return false;

	gpaddr_t end = gpa + size;
	bool pinned = false;
	mutex_lock(&pt->lock);
	for (uint32_t i = 0; i < NVMM_PT_MAX_PINNED_RANGES; i++) {
		if (!pt->pinned[i].present)
			continue;
		gpaddr_t p_start = pt->pinned[i].gpa;
		gpaddr_t p_end = p_start + pt->pinned[i].size;
		if (gpa < p_end && end > p_start) {
			pinned = true;
			break;
		}
	}
	mutex_unlock(&pt->lock);
	return pinned;
}


extern "C" bool
nvmm_pt_gpa_is_mmio(struct nvmm_machine *mach, gpaddr_t gpa, size_t size)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL || size == 0 || gpa + size < gpa)
		return false;

	bool overlaps = false;
	mutex_lock(&pt->lock);
	for (uint32_t i = 0; i < NVMM_PT_MAX_MMIO_MAPS; i++) {
		if (!pt->mmio_maps[i].present)
			continue;
		if (nvmm_pt_ranges_overlap(gpa, size,
			pt->mmio_maps[i].gpa, pt->mmio_maps[i].size)) {
			overlaps = true;
			break;
		}
	}
	mutex_unlock(&pt->lock);
	return overlaps;
}


/* -------------------------------------------------------------------------- */
/* IOCTL Implementations                                                      */
/* -------------------------------------------------------------------------- */

static inline int
nvmm_pt_check_privilege(void)
{
	if (geteuid() != 0 || team_current_is_jailed())
		return EPERM;
	return 0;
}


static bool
nvmm_pt_is_intel_igd(const pci_info &info)
{
	if (info.bus != 0 || info.device != 2 || info.function != 0
		|| info.vendor_id != 0x8086U || info.class_base != PCI_display) {
		return false;
	}

	/*
	 * Restrict IGD register quiesce / RMRR exemption to verified
	 * Haswell, Broadwell, and Gen9 (Skylake/KabyLake/CoffeeLake) IGDs
	 * whose display pipe registers match nvmm_igd_display.h.
	 */
	switch (info.device_id) {
	/* Haswell (incl. Iris Pro P5200 0x0d26) */
	case 0x0412U: case 0x0416U: case 0x041EU: case 0x0426U:
	case 0x0A16U: case 0x0A26U: case 0x0A2EU:
	case 0x0D16U: case 0x0D22U: case 0x0D26U:
	/* Broadwell */
	case 0x1612U: case 0x1616U: case 0x161EU: case 0x1622U:
	case 0x1626U: case 0x162BU:
	/* Skylake */
	case 0x1912U: case 0x1916U: case 0x191BU: case 0x1926U:
	case 0x1927U: case 0x193BU:
	/* Kaby Lake / Amber Lake */
	case 0x5912U: case 0x5916U: case 0x5917U: case 0x591BU:
	case 0x5926U: case 0x5927U:
	/* Coffee Lake / Whiskey Lake / Comet Lake */
	case 0x3E92U: case 0x3E9BU: case 0x3EA0U: case 0x3EA5U:
	case 0x9BC5U: case 0x9BC8U:
		return true;
	default:
		return false;
	}
}


static bool
nvmm_pt_class_allowed(const pci_info &info)
{
	if (info.class_base == PCI_display)
		return true;
	if (info.class_base == PCI_multimedia && info.class_sub == PCI_hd_audio)
		return true;
	return false;
}


static bool
nvmm_pt_device_has_acs_isolation(pci_module_info *pci, uint8_t bus,
	uint8_t dev, uint8_t func)
{
	uint16_t acs_off = 0;
	if (pci->find_pci_extended_capability == NULL)
		return false;
	if (pci->find_pci_extended_capability(bus, dev, func,
		PCI_EXT_CAP_ID_ACS, &acs_off) != B_OK || acs_off < 0x100U) {
		return false;
	}
	uint16_t ctrl = (uint16_t)pci->read_pci_config(bus, dev, func,
		(uint16_t)(acs_off + PCI_ACS_CTRL_OFF), 2);
	if (ctrl == UINT16_MAX)
		return false;
	if ((ctrl & PCI_ACS_ISOLATION_MASK) == PCI_ACS_ISOLATION_MASK)
		return true;

	/*
	 * Firmware (UEFI/BIOS) often leaves PCI_ACS_CTRL cleared at cold boot
	 * even when the Root Port or Switch Downstream Port advertises full
	 * ACS isolation in PCI_ACS_CAP. Enable it here (matching Linux's
	 * pci_enable_acs()) and verify hardware latched the isolation bits.
	 */
	uint16_t cap = (uint16_t)pci->read_pci_config(bus, dev, func,
		(uint16_t)(acs_off + PCI_ACS_CAP_OFF), 2);
	if (cap == UINT16_MAX
		|| (cap & PCI_ACS_ISOLATION_MASK) != PCI_ACS_ISOLATION_MASK) {
		return false;
	}
	pci->write_pci_config(bus, dev, func,
		(uint16_t)(acs_off + PCI_ACS_CTRL_OFF), 2,
		(uint32_t)(ctrl | PCI_ACS_ISOLATION_MASK));
	uint16_t readback = (uint16_t)pci->read_pci_config(bus, dev, func,
		(uint16_t)(acs_off + PCI_ACS_CTRL_OFF), 2);
	if (readback == UINT16_MAX)
		return false;
	if ((readback & PCI_ACS_ISOLATION_MASK) == PCI_ACS_ISOLATION_MASK) {
		dprintf("nvmm_pt: enabled PCIe ACS isolation on %02x:%02x.%u "
			"(cap=0x%04x ctrl=0x%04x->0x%04x)\n",
			bus, dev, func, cap, ctrl, readback);
		return true;
	}
	return false;
}


static bool
nvmm_pt_find_parent_bridge(pci_module_info *pci, uint8_t target_bus,
	pci_info *parent_out)
{
	bool found = false;
	uint8_t best_sec = 0;
	pci_info cur;
	for (long idx = 0; pci->get_nth_pci_info(idx, &cur) == B_OK; idx++) {
		if ((cur.header_type & PCI_header_type_mask)
			!= PCI_header_type_PCI_to_PCI_bridge) {
			continue;
		}
		uint8_t sec = cur.u.h1.secondary_bus;
		uint8_t sub = cur.u.h1.subordinate_bus;
		if (sec == 0 || target_bus < sec || target_bus > sub)
			continue;
		if (!found || sec > best_sec) {
			*parent_out = cur;
			best_sec = sec;
			found = true;
		}
	}
	return found;
}


static bool
nvmm_pt_is_amd_vendor(uint16_t vendor_id)
{
	return vendor_id == 0x1002U || vendor_id == 0x1022U;
}


/*
 * AMD Ryzen APU internal SoC functions (e.g. Radeon iGPU + HDMI HDA + PSP +
 * xHCI sharing 11:00.x behind an AMD Internal GPP Root Port such as 00:08.1)
 * sit on AMD's internal NBIO fabric with no peer-to-peer DMA, so their PCIe
 * ACS capability/control bits read 0 (matching Linux's AMD multifunction ACS
 * quirk). Treat those siblings as isolated only when both endpoints are
 * AMD/ATI and their immediate parent is a bus-0 AMD PCIe Root Port with full
 * PCIe ACS isolation enabled.
 */
static bool
nvmm_pt_is_amd_nbio_root_port(uint16_t device_id)
{
	switch (device_id) {
	case 0x1453U: /* Zeppelin/Summit Ridge GPP */
	case 0x1483U: /* Starship/Matisse GPP */
	case 0x14A4U: /* Genoa/Raphael internal GPP */
	case 0x14B7U: /* Rembrandt internal GPP */
	case 0x14DBU: /* Phoenix/Hawk Point internal GPP */
	case 0x14EDU: /* Phoenix2 internal GPP */
	case 0x1508U: /* Strix Point internal GPP */
	case 0x15D3U: /* Raven/Picasso internal GPP */
	case 0x1635U: /* Renoir/Cezanne internal GPP */
	case 0x163FU: /* VanGogh internal GPP */
		return true;
	default:
		return false;
	}
}


static bool
nvmm_pt_is_amd_soc_root_port_isolated(pci_module_info *pci,
	const pci_info &info)
{
	if (info.bus == 0 || !nvmm_pt_is_amd_vendor(info.vendor_id))
		return false;

	pci_info br;
	if (!nvmm_pt_find_parent_bridge(pci, info.bus, &br))
		return false;
	if (br.bus != 0 || br.vendor_id != 0x1022U
		|| !nvmm_pt_is_amd_nbio_root_port(br.device_id)) {
		return false;
	}

	uint8_t pcie_off = 0;
	if (pci->find_pci_capability(br.bus, br.device, br.function,
		PCI_CAP_ID_PCIE, &pcie_off) != B_OK || pcie_off == 0) {
		return false;
	}
	uint16_t pcie_caps = (uint16_t)pci->read_pci_config(br.bus,
		br.device, br.function, (uint16_t)(pcie_off + 2), 2);
	if (pcie_caps == UINT16_MAX)
		return false;
	uint8_t port_type = (uint8_t)((pcie_caps & PCIE_CAPS_PORT_TYPE_MASK)
		>> PCIE_CAPS_PORT_TYPE_SHIFT);
	if (port_type != PCIE_PORT_TYPE_ROOT_PORT)
		return false;

	return nvmm_pt_device_has_acs_isolation(pci, br.bus, br.device,
		br.function);
}


static int
nvmm_pt_validate_isolation(pci_module_info *pci, const pci_info &info)
{
	/*
	 * 1. Check multifunction siblings on (bus, dev). If a sibling exists
	 *    without PCIe ACS isolation on both functions, only allow co-located
	 *    display + companion HDA functions (e.g. dGPU 01:00.0 + HDMI HDA
	 *    01:00.1) or AMD Ryzen APU internal SoC multifunction siblings behind
	 *    an ACS-isolated bus-0 AMD Root Port. Reject any unisolated
	 *    non-companion sibling (e.g. PCH devices or ivshmem sharing a slot).
	 */
	bool self_acs = nvmm_pt_device_has_acs_isolation(pci, info.bus,
		info.device, info.function);
	bool amd_soc_isolated = !self_acs
		&& nvmm_pt_is_amd_soc_root_port_isolated(pci, info);
	pci_info peer;
	for (long idx = 0; pci->get_nth_pci_info(idx, &peer) == B_OK; idx++) {
		if (peer.bus != info.bus || peer.device != info.device
			|| peer.function == info.function) {
			continue;
		}
		bool peer_acs = nvmm_pt_device_has_acs_isolation(pci, peer.bus,
			peer.device, peer.function);
		if (self_acs && peer_acs)
			continue;
		if (amd_soc_isolated && nvmm_pt_is_amd_vendor(peer.vendor_id))
			continue;
		if (!nvmm_pt_class_allowed(peer))
			return EPERM;
	}

	/*
	 * 2. Walk upstream PCI bridges to the Root Complex. Reject endpoints
	 *    behind conventional PCI-to-PCI or PCIe-to-PCI bridges (whose bridge
	 *    BDF aliases child DMA requester IDs under VT-d), and require ACS
	 *    isolation on PCIe switch downstream ports shared with peer devices.
	 */
	uint8_t cur_bus = info.bus;
	for (int depth = 0; depth < 32 && cur_bus != 0; depth++) {
		pci_info br;
		if (!nvmm_pt_find_parent_bridge(pci, cur_bus, &br))
			return EPERM;
		if (br.bus >= cur_bus)
			return EPERM;

		uint8_t pcie_off = 0;
		if (pci->find_pci_capability(br.bus, br.device, br.function,
			PCI_CAP_ID_PCIE, &pcie_off) != B_OK || pcie_off == 0) {
			/* Conventional PCI-to-PCI bridge: requester ID aliasing! */
			return EPERM;
		}
		uint16_t pcie_caps = (uint16_t)pci->read_pci_config(br.bus,
			br.device, br.function, (uint16_t)(pcie_off + 2), 2);
		if (pcie_caps == UINT16_MAX)
			return EIO;
		uint8_t port_type = (uint8_t)((pcie_caps & PCIE_CAPS_PORT_TYPE_MASK)
			>> PCIE_CAPS_PORT_TYPE_SHIFT);
		if (port_type == PCIE_PORT_TYPE_PCIE_TO_PCI)
			return EPERM;
		if ((port_type == PCIE_PORT_TYPE_DOWNSTREAM
			|| (port_type == PCIE_PORT_TYPE_ROOT_PORT
				&& (br.header_type & 0x80) != 0))
			&& !nvmm_pt_device_has_acs_isolation(pci, br.bus, br.device,
				br.function)) {
			return EPERM;
		}
		cur_bus = br.bus;
	}
	if (cur_bus != 0)
		return EPERM;

	return 0;
}


static void
nvmm_pt_read_msix_ranges(pci_module_info *pci, uint8_t bus, uint8_t dev,
	uint8_t func, struct nvmm_pt_device *slot)
{
	uint8_t msix_off = 0;
	if (pci->find_pci_capability(bus, dev, func, PCI_cap_id_msix, &msix_off)
		!= B_OK || msix_off == 0) {
		return;
	}

	uint16_t ctrl = (uint16_t)pci->read_pci_config(bus, dev, func,
		(uint16_t)(msix_off + PCI_msix_control), 2);
	uint32_t tbl_reg = pci->read_pci_config(bus, dev, func,
		(uint16_t)(msix_off + PCI_msix_table), 4);
	uint32_t pba_reg = pci->read_pci_config(bus, dev, func,
		(uint16_t)(msix_off + PCI_msix_pba), 4);
	if (ctrl == UINT16_MAX || tbl_reg == UINT32_MAX || pba_reg == UINT32_MAX)
		return;

	uint64_t entries = (uint64_t)(ctrl & 0x07FFU) + 1ULL;
	uint32_t tbl_bir = tbl_reg & 0x7U;
	uint64_t tbl_off = (uint64_t)(tbl_reg & ~0x7U);
	uint64_t tbl_bytes = entries * 16ULL;

	if (tbl_bir < 6U && slot->bars[tbl_bir].hpa != 0
		&& (slot->bars[tbl_bir].flags & NVMM_PT_BAR_IO) == 0
		&& tbl_off < slot->bars[tbl_bir].size) {
		uint64_t raw_start = slot->bars[tbl_bir].hpa + tbl_off;
		uint64_t raw_end = raw_start + tbl_bytes;
		if (raw_end > raw_start) {
			uint64_t pg_start = raw_start & ~(uint64_t)(B_PAGE_SIZE - 1);
			uint64_t pg_end = (raw_end + B_PAGE_SIZE - 1)
				& ~(uint64_t)(B_PAGE_SIZE - 1);
			if (pg_end > pg_start) {
				slot->has_msix_table = true;
				slot->msix_table_hpa = pg_start;
				slot->msix_table_size = pg_end - pg_start;
			}
		}
	}

	uint32_t pba_bir = pba_reg & 0x7U;
	uint64_t pba_off = (uint64_t)(pba_reg & ~0x7U);
	uint64_t pba_bytes = ((entries + 63ULL) / 64ULL) * 8ULL;

	if (pba_bir < 6U && slot->bars[pba_bir].hpa != 0
		&& (slot->bars[pba_bir].flags & NVMM_PT_BAR_IO) == 0
		&& pba_off < slot->bars[pba_bir].size) {
		uint64_t raw_start = slot->bars[pba_bir].hpa + pba_off;
		uint64_t raw_end = raw_start + pba_bytes;
		if (raw_end > raw_start) {
			uint64_t pg_start = raw_start & ~(uint64_t)(B_PAGE_SIZE - 1);
			uint64_t pg_end = (raw_end + B_PAGE_SIZE - 1)
				& ~(uint64_t)(B_PAGE_SIZE - 1);
			if (pg_end > pg_start) {
				slot->has_msix_pba = true;
				slot->msix_pba_hpa = pg_start;
				slot->msix_pba_size = pg_end - pg_start;
			}
		}
	}
}


static int
nvmm_pt_read_endpoint(pci_module_info *pci, uint16_t segment, uint8_t bus,
	uint8_t dev, uint8_t func, pci_info *info)
{
	if (segment != 0)
		return ENOTSUP;
	if (dev >= 32 || func >= 8)
		return EINVAL;
	if (!nvmm_pt_find_pci_info(pci, bus, dev, func, info))
		return ENOENT;
	if ((info->header_type & PCI_header_type_mask) != PCI_header_type_generic
		|| info->class_base == PCI_bridge) {
		return EPERM;
	}
	if (!nvmm_pt_class_allowed(*info))
		return EPERM;
	return nvmm_pt_validate_isolation(pci, *info);
}


extern "C" int
nvmm_pt_pci_check(const struct nvmm_ioc_pci_check *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	if (nvmm_pt_dma_uncertain())
		return EIO;
	if (args->reserved[0] != 0 || args->reserved[1] != 0 || args->reserved[2] != 0)
		return EINVAL;
	pci_module_info *pci;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK)
		return ENODEV;

	pci_info info;
	int error = nvmm_pt_read_endpoint(pci, args->segment, args->bus, args->dev,
		args->func, &info);
	if (error == 0) {
		uint32_t flags = nvmm_pt_is_intel_igd(info) ? NVMM_VTD_ATTACH_IGD_RMRR_OK : 0;
		error = nvmm_vtd_check_device(args->segment, args->bus, args->dev,
			args->func, flags);
	}
	put_module(B_PCI_MODULE_NAME);
	return error;
}


struct nvmm_pt_quiesce_context {
	pci_module_info *pci;
	struct nvmm_pt_device *device;
};


static int
nvmm_pt_wait_for_dma(const struct nvmm_pt_device *device, pci_module_info *pci)
{
	// For legacy endpoints without PCIe or AF TP status, retain the manual
	// attach behavior after BME is masked. This is not a confirmed drain.
	for (int i = 0; i < 100; i++) {
		bool pending = false;
		// A PCIe function can have outstanding requests even without FLR.
		if (device->pcie_cap_off != 0) {
			uint16_t status = (uint16_t)pci->read_pci_config(device->bus,
				device->dev, device->func, (uint16_t)(device->pcie_cap_off + 0x0A), 2);
			if (status == UINT16_MAX)
				return EIO;
			pending = (status & PCIE_DEVSTA_TRANS_PENDING) != 0;
		}
		if (device->af_cap_off != 0) {
			uint8_t status = (uint8_t)pci->read_pci_config(device->bus,
				device->dev, device->func, (uint16_t)(device->af_cap_off + 0x05), 1);
			if (status == UINT8_MAX)
				return EIO;
			pending |= (status & PCI_AF_STATUS_TP) != 0;
		}
		if (!pending)
			return 0;
		snooze(1000);
	}
	return ETIMEDOUT;
}


static int
nvmm_pt_quiesce_for_attach(void *cookie)
{
	struct nvmm_pt_quiesce_context *context = (struct nvmm_pt_quiesce_context *)cookie;
	pci_module_info *pci = context->pci;
	const struct nvmm_pt_device *device = context->device;
	uint16_t command = (uint16_t)pci->read_pci_config(device->bus, device->dev,
		device->func, PCI_command, 2);
	if (command == UINT16_MAX)
		return EIO;

	struct nvmm_igd_display_snapshot snapshot = {};
	snapshot.area = -1;
	if (device->is_intel_igd) {
		int error = nvmm_pt_quiesce_igd_display(pci, device->bus, device->dev,
			device->func, device->bars, &snapshot);
		if (error != 0)
			return error;
	}
	pci->write_pci_config(device->bus, device->dev, device->func, PCI_command, 2,
		(command & ~PCI_command_master) | PCI_command_int_disable);
	uint16_t current = (uint16_t)pci->read_pci_config(device->bus, device->dev,
		device->func, PCI_command, 2);
	int error = (current & PCI_command_master) != 0
		? EIO : nvmm_pt_wait_for_dma(device, pci);
	if (error != 0) {
		// The caller has not changed this requester's DMA context yet.
		pci->write_pci_config(device->bus, device->dev, device->func,
			PCI_command, 2, command);
	}
	nvmm_pt_release_igd_snapshot(&snapshot, error != 0);
	return error;
}


extern "C" int
nvmm_pt_pci_attach(struct nvmm_machine *mach, struct nvmm_ioc_pci_attach *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return ENOMEM;

	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK)
		return ENODEV;

	pci_info pinfo;
	int error = nvmm_pt_read_endpoint(pci, args->segment, args->bus, args->dev,
		args->func, &pinfo);
	if (error != 0) {
		put_module(B_PCI_MODULE_NAME);
		return error;
	}

	mutex_lock(&pt->lock);
	if (nvmm_pt_is_shutting_down()) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return ESHUTDOWN;
	}
	if (pt->quarantined || nvmm_pt_dma_uncertain()) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return EIO;
	}
	error = nvmm_pt_hold_driver_locked(pt);
	if (error != 0) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return error;
	}

	/* Ensure VT-d domain exists (require IOMMU isolation for DMA safety) */
	if (pt->vtd_domain == NULL) {
		if (mach->machid >= NVMM_MAX_MACHINES) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EINVAL;
		}
		pt->vtd_domain = nvmm_vtd_domain_create(
			(uint16_t)(VTD_DOMAIN_ID_FIRST_VM + mach->machid));
		if (pt->vtd_domain == NULL) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return ENODEV;
		}
	}

	/* Find free slot and reject duplicate attach */
	struct nvmm_pt_device *slot = NULL;
	for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
		if (pt->devices[i].present &&
		    pt->devices[i].segment == args->segment &&
		    pt->devices[i].bus == args->bus &&
		    pt->devices[i].dev == args->dev &&
		    pt->devices[i].func == args->func) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EBUSY;
		}
		if (!pt->devices[i].present && slot == NULL)
			slot = &pt->devices[i];
	}
	if (slot == NULL) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return ENOBUFS;
	}

	/* Claim exclusive ownership from Haiku PCI bus manager */
	if (pci->reserve_device(args->bus, args->dev, args->func,
		"nvmm_vfio", mach) != B_OK) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return EBUSY;
	}

	memset(slot, 0, sizeof(*slot));
	slot->segment = args->segment;
	slot->bus = args->bus;
	slot->dev = args->dev;
	slot->func = args->func;
	slot->reserved_pci = true;

	slot->is_intel_igd = nvmm_pt_is_intel_igd(pinfo);
	slot->is_display = (pinfo.class_base == PCI_display);
	uint32_t attach_flags = slot->is_intel_igd ? NVMM_VTD_ATTACH_IGD_RMRR_OK : 0;

	/* Detect PCIe FLR or PCI Advanced Features (AF) FLR capability.
	 * Skip AF FLR on Intel IGD (0000:00:02.0): Haswell/Broadwell/Skylake
	 * integrated graphics advertise cap 0x13 but hang when AF FLR is
	 * executed (matches Linux PCI_DEV_FLAGS_NO_FLR_RESET). Display plane
	 * quiesce + kept-armed VT-d DRHD[0] isolate IGD DMA safely instead. */
	uint8_t pcie_off = 0;
	if (pci->find_pci_capability(args->bus, args->dev, args->func,
		PCI_CAP_ID_PCIE, &pcie_off) == B_OK && pcie_off != 0) {
		uint32_t devcap = pci->read_pci_config(args->bus, args->dev,
			args->func, (uint16_t)(pcie_off + 0x04), 4);
		slot->has_flr = (devcap & PCIE_DEVCAP_FLR) != 0;
		slot->pcie_cap_off = pcie_off;
	}
	uint8_t af_off = 0;
	if (pci->find_pci_capability(args->bus, args->dev, args->func,
			PCI_CAP_ID_AF, &af_off) == B_OK && af_off != 0) {
		uint8_t afcap = (uint8_t)pci->read_pci_config(args->bus, args->dev,
			args->func, (uint16_t)(af_off + 0x03), 1);
		// AF Transactions Pending is independent of whether FLR is safe.
		if (afcap != UINT8_MAX && (afcap & PCI_AF_CAP_TP) != 0) {
			slot->af_cap_off = af_off;
			slot->has_af_flr = !slot->has_flr && !slot->is_intel_igd
				&& (afcap & PCI_AF_CAP_FLR) != 0;
			if (slot->has_af_flr) {
				dprintf("nvmm_vfio: detected PCI AF FLR on %02x:%02x.%u (cap=0x%02x)\n",
					args->bus, args->dev, args->func, af_off);
			}
		}
	}

	nvmm_pt_read_bars(pci, &pinfo, slot->bars);
	nvmm_pt_read_msix_ranges(pci, args->bus, args->dev, args->func, slot);

	// Validate the requester and prepare the IOMMU before the quiesce callback.
	// FLR is irreversible, so leave it until after the isolated bind succeeds.
	struct nvmm_pt_quiesce_context context = {pci, slot};
	bool uncertain;
	int vtd_err = nvmm_vtd_attach_device(pt->vtd_domain, args->segment,
		args->bus, args->dev, args->func, attach_flags,
		nvmm_pt_quiesce_for_attach, &context, &uncertain);
	if (vtd_err == 0 || uncertain)
		nvmm_pt_hold_units_until_reset(pt);
	if (vtd_err != 0) {
		if (!uncertain) {
			uncertain = pci->unreserve_device(args->bus, args->dev, args->func,
				"nvmm_vfio", mach) != B_OK;
		}
		if (uncertain) {
			// No guest-visible handle, but retain the reservation and slot.
			slot->present = true;
			nvmm_pt_quarantine_locked(mach, pt, pci, vtd_err);
		} else
			slot->reserved_pci = false;
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return vtd_err;
	}

	nvmm_pt_do_flr(pci, args->bus, args->dev, args->func,
		slot->has_flr, slot->pcie_cap_off, slot->has_af_flr, slot->af_cap_off);

	slot->vtd_attached = true;
	slot->handle = ++pt->next_handle;
	slot->present = true;

	/* Populate output device descriptor */
	args->pt_handle = slot->handle;
	args->vendor_id = pinfo.vendor_id;
	args->device_id = pinfo.device_id;
	args->subsys_vendor_id = pinfo.u.h0.subsystem_vendor_id;
	args->subsys_id = pinfo.u.h0.subsystem_id;
	args->class_code = ((uint32_t)pinfo.class_base << 16)
		| ((uint32_t)pinfo.class_sub << 8)
		| (uint32_t)pinfo.class_api;
	args->revision = pinfo.revision;
	args->irq_line = pinfo.u.h0.interrupt_line;
	args->irq_pin = pinfo.u.h0.interrupt_pin;
	args->has_flr = (slot->has_flr || slot->has_af_flr) ? 1U : 0U;
	args->msi_count = pci->get_msi_count(args->bus, args->dev, args->func);
	args->msix_count = pci->get_msix_count(args->bus, args->dev, args->func);
	for (int i = 0; i < 6; i++) {
		args->bars[i].hpa = slot->bars[i].hpa;
		args->bars[i].size = slot->bars[i].size;
		args->bars[i].flags = slot->bars[i].flags;
		args->bars[i].reserved = 0;
	}

	mutex_unlock(&pt->lock);
	put_module(B_PCI_MODULE_NAME);
	return 0;
}


extern "C" int
nvmm_pt_pci_detach(struct nvmm_machine *mach, struct nvmm_ioc_pci_detach *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;

	pci_module_info *pci = NULL;
	bool have_pci = get_module(B_PCI_MODULE_NAME, (module_info **)&pci) == B_OK;
	if (!have_pci)
		pci = NULL;

	mutex_lock(&pt->lock);
	struct nvmm_pt_device *device = nvmm_pt_find_device_locked(pt, args->pt_handle);
	int error = pt->quarantined ? EIO : ENOENT;
	if (device != NULL)
		error = nvmm_pt_detach_locked(mach, pt, pci, device);
	mutex_unlock(&pt->lock);
	if (have_pci)
		put_module(B_PCI_MODULE_NAME);
	return error;
}


extern "C" int
nvmm_pt_pci_config(struct nvmm_machine *mach, struct nvmm_ioc_pci_config *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;
	if (args->size != 1 && args->size != 2 && args->size != 4)
		return EINVAL;
	if ((args->offset & (args->size - 1U)) != 0 ||
	    (uint32_t)args->offset + args->size > 4096U)
		return EINVAL;
	if (args->write && !nvmm_pt_config_write_allowed(args->offset, args->size))
		return EPERM;

	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK)
		return ENODEV;

	mutex_lock(&pt->lock);
	struct nvmm_pt_device *ptd = nvmm_pt_find_device_locked(pt, args->pt_handle);
	if (ptd == NULL) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return ENOENT;
	}

	if (args->write) {
		if (nvmm_pt_is_shutting_down()) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return ESHUTDOWN;
		}
		/*
		 * Only 16-bit PCI Command (0x04) writes reach here, and we sanitize
		 * the bits so Memory Space / Bus Master can be toggled while INTx
		 * remains disabled and I/O Space stays off.
		 */
		uint16_t cur_cmd = (uint16_t)pci->read_pci_config(ptd->bus,
			ptd->dev, ptd->func, PCI_command, 2);
		if (cur_cmd == UINT16_MAX) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EIO;
		}
		uint16_t safe_cmd = nvmm_pt_sanitize_pci_command(cur_cmd,
			(uint16_t)args->val);
		if (ptd->kdl_fb_active && (safe_cmd & (PCI_command_memory
			| PCI_command_master)) != (PCI_command_memory | PCI_command_master)) {
			nvmm_pt_kdl_fb_release_locked(ptd);
		}
		pci->write_pci_config(ptd->bus, ptd->dev, ptd->func,
			PCI_command, 2, safe_cmd);
	} else {
		args->val = pci->read_pci_config(ptd->bus, ptd->dev, ptd->func,
			args->offset, args->size);
	}

	mutex_unlock(&pt->lock);
	put_module(B_PCI_MODULE_NAME);
	return 0;
}


extern "C" int
nvmm_pt_pci_reset(struct nvmm_machine *mach, struct nvmm_ioc_pci_reset *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;

	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK)
		return ENODEV;

	mutex_lock(&pt->lock);
	if (nvmm_pt_is_shutting_down()) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return ESHUTDOWN;
	}
	struct nvmm_pt_device *ptd = nvmm_pt_find_device_locked(pt, args->pt_handle);
	if (ptd == NULL) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return ENOENT;
	}

	nvmm_pt_kdl_fb_release_locked(ptd);
	int unmap_err = nvmm_pt_unmap_msi_locked(pci, ptd);
	if (unmap_err != 0) {
		nvmm_pt_quarantine_locked(mach, pt, pci, unmap_err);
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return unmap_err;
	}
	nvmm_pt_do_flr(pci, ptd->bus, ptd->dev, ptd->func,
		ptd->has_flr, ptd->pcie_cap_off,
		ptd->has_af_flr, ptd->af_cap_off);

	mutex_unlock(&pt->lock);
	put_module(B_PCI_MODULE_NAME);
	return 0;
}


extern "C" int
nvmm_pt_pci_msi_map(struct nvmm_machine *mach, struct nvmm_ioc_pci_msi_map *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL || args->vector_index >= NVMM_PT_MAX_MSI_VECTORS)
		return EINVAL;
	if (args->use_msix != 0)
		return ENOTSUP;
	if (!nvmm_pt_msi_addr_valid(args->guest_msi_addr))
		return EINVAL;

	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK)
		return ENODEV;

	mutex_lock(&pt->lock);
	if (nvmm_pt_is_shutting_down()) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return ESHUTDOWN;
	}
	struct nvmm_pt_device *ptd = nvmm_pt_find_device_locked(pt, args->pt_handle);
	if (ptd == NULL) {
		mutex_unlock(&pt->lock);
		put_module(B_PCI_MODULE_NAME);
		return ENOENT;
	}

	bool newly_configured = false;
	uint32_t startVec = ptd->msi_start_vector;
	uint32_t reqVec = ptd->msi_vector_count;
	if (!ptd->msi_configured && !ptd->msix_configured) {
		uint32_t maxVec = pci->get_msi_count(ptd->bus, ptd->dev, ptd->func);
		if (maxVec == 0) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return ENOTSUP;
		}
		/*
		 * For legacy MSI, allocate a single vector matching the guest's
		 * 1-vector MSI capability (vector_index == 0) so the device never
		 * fires unserviced secondary vectors. Validate vector_index BEFORE
		 * touching hardware MSI state (SEC-40).
		 */
		reqVec = 1U;
		if (args->vector_index >= reqVec) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EINVAL;
		}

		status_t st = pci->configure_msi(ptd->bus, ptd->dev, ptd->func,
			reqVec, &startVec);
		if (st != B_OK) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EIO;
		}
		newly_configured = true;
	} else {
		if (ptd->msix_configured) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EBUSY;
		}
		if (args->vector_index >= ptd->msi_vector_count) {
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EINVAL;
		}
	}

	struct nvmm_pt_msi_entry *ent = &ptd->msi_entries[args->vector_index];
	uint32_t s = __atomic_load_n(&ent->seq, __ATOMIC_RELAXED);
	__atomic_store_n(&ent->seq, s + 1U, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&ent->guest_msi_addr, args->guest_msi_addr, __ATOMIC_RELAXED);
	__atomic_store_n(&ent->guest_msi_data, args->guest_msi_data, __ATOMIC_RELAXED);
	__atomic_store_n(&ent->seq, s + 2U, __ATOMIC_RELEASE);

	bool installed_now = false;
	if (!ent->active) {
		ent->mach = mach;
		ent->host_vector = startVec + args->vector_index;
		__atomic_store_n(&ent->active, true, __ATOMIC_RELEASE);
		status_t st = install_io_interrupt_handler((long)ent->host_vector,
			nvmm_pt_msi_isr, ent, 0);
		if (st != B_OK) {
			__atomic_store_n(&ent->active, false, __ATOMIC_RELEASE);
			if (newly_configured)
				(void)pci->unconfigure_msi(ptd->bus, ptd->dev, ptd->func);
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EIO;
		}
		installed_now = true;
	}

	if (newly_configured) {
		/* Enable hardware MSI only AFTER the ISR is installed (SEC-40). */
		status_t st = pci->enable_msi(ptd->bus, ptd->dev, ptd->func);
		if (st != B_OK) {
			if (installed_now) {
				__atomic_store_n(&ent->active, false, __ATOMIC_RELEASE);
				(void)remove_io_interrupt_handler((long)ent->host_vector,
					nvmm_pt_msi_isr, ent);
			}
			(void)pci->unconfigure_msi(ptd->bus, ptd->dev, ptd->func);
			mutex_unlock(&pt->lock);
			put_module(B_PCI_MODULE_NAME);
			return EIO;
		}
		ptd->msi_start_vector = startVec;
		ptd->msi_vector_count = reqVec;
		ptd->msi_configured = true;
		ptd->msix_configured = false;
	}

	mutex_unlock(&pt->lock);
	put_module(B_PCI_MODULE_NAME);
	return 0;
}


extern "C" int
nvmm_pt_pci_msi_unmap(struct nvmm_machine *mach,
	struct nvmm_ioc_pci_msi_unmap *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;

	pci_module_info *pci = NULL;
	bool have_pci = (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) == B_OK);

	mutex_lock(&pt->lock);
	struct nvmm_pt_device *ptd = nvmm_pt_find_device_locked(pt, args->pt_handle);
	if (ptd == NULL) {
		mutex_unlock(&pt->lock);
		if (have_pci)
			put_module(B_PCI_MODULE_NAME);
		return ENOENT;
	}

	int error = nvmm_pt_unmap_msi_locked(have_pci ? pci : NULL, ptd);
	if (error != 0)
		nvmm_pt_quarantine_locked(mach, pt, have_pci ? pci : NULL, error);
	mutex_unlock(&pt->lock);
	if (have_pci)
		put_module(B_PCI_MODULE_NAME);
	return error;
}


extern "C" int
nvmm_pt_gpa_map_mmio(struct nvmm_machine *mach,
	struct nvmm_ioc_gpa_map_mmio *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;
	if (args->size == 0 || (args->gpa & 0xFFFULL) != 0 ||
	    (args->hpa & 0xFFFULL) != 0 || (args->size & 0xFFFULL) != 0)
		return EINVAL;
	if (args->gpa + args->size < args->gpa ||
	    args->gpa + args->size > mach->gpa_end)
		return EINVAL;
	if (args->memtype != NVMM_MMIO_UC && args->memtype != NVMM_MMIO_WC)
		return EINVAL;

	mutex_lock(&pt->lock);
	struct nvmm_pt_device *ptd = nvmm_pt_find_device_locked(pt, args->pt_handle);
	if (ptd == NULL) {
		mutex_unlock(&pt->lock);
		return ENOENT;
	}

	/* SECURITY: only allow mapping physical addresses owned by this device's BARs */
	bool is_prefetch = false;
	if (!nvmm_pt_validate_bar_range(ptd->bars, args->hpa, args->size,
		&is_prefetch)) {
		mutex_unlock(&pt->lock);
		return EPERM;
	}

	/* SECURITY (SEC-03): never expose hardware MSI-X table/PBA BAR pages
	 * directly into guest EPT without IOMMU Interrupt Remapping. */
	if ((ptd->has_msix_table && nvmm_pt_ranges_overlap(args->hpa, args->size,
			ptd->msix_table_hpa, ptd->msix_table_size))
		|| (ptd->has_msix_pba && nvmm_pt_ranges_overlap(args->hpa, args->size,
			ptd->msix_pba_hpa, ptd->msix_pba_size))) {
		mutex_unlock(&pt->lock);
		return EPERM;
	}

	/* Only allow Write-Combining on prefetchable BARs (VRAM) */
	uint32_t memtype = (args->memtype == NVMM_MMIO_WC && is_prefetch)
		? NVMM_MMIO_WC : NVMM_MMIO_UC;

	/* SECURITY (SEC-38): prevent UC EPT vs WC host KDL KVA PAT aliasing. */
	if (memtype != NVMM_MMIO_WC) {
		for (uint32_t i = 0; i < NVMM_PT_KDL_FB_SLOTS; i++) {
			const struct nvmm_pt_kdl_fb_slot *ks = &ptd->kdl_slots[i];
			if (!ks->valid || ks->bar_index >= 6U)
				continue;
			uint64_t ks_hpa = ptd->bars[ks->bar_index].hpa + ks->bar_offset;
			if (nvmm_pt_ranges_overlap(args->hpa, args->size,
				ks_hpa, ks->map_size)) {
				mutex_unlock(&pt->lock);
				return EBUSY;
			}
		}
	}

	/*
	 * Reject GPA overlap against existing MMIO mappings or pinned DMA ranges.
	 * os_vmspace_map_mmio() also refuses to overwrite any existing GPA area
	 * in mach->vm->address_space (such as guest RAM).
	 */
	gpaddr_t req_end = args->gpa + args->size;
	for (uint32_t i = 0; i < NVMM_PT_MAX_PINNED_RANGES; i++) {
		if (!pt->pinned[i].present)
			continue;
		gpaddr_t p_start = pt->pinned[i].gpa;
		gpaddr_t p_end = p_start + pt->pinned[i].size;
		if (args->gpa < p_end && req_end > p_start) {
			mutex_unlock(&pt->lock);
			return EBUSY;
		}
	}

	struct nvmm_pt_mmio_map *slot = NULL;
	for (uint32_t i = 0; i < NVMM_PT_MAX_MMIO_MAPS; i++) {
		if (pt->mmio_maps[i].present) {
			gpaddr_t m_start = pt->mmio_maps[i].gpa;
			gpaddr_t m_end = m_start + pt->mmio_maps[i].size;
			if (args->gpa < m_end && req_end > m_start) {
				mutex_unlock(&pt->lock);
				return EBUSY;
			}
		} else if (slot == NULL) {
			slot = &pt->mmio_maps[i];
		}
	}
	if (slot == NULL) {
		mutex_unlock(&pt->lock);
		return ENOBUFS;
	}

	int err = os_vmspace_map_mmio(mach->vm, args->gpa, (paddr_t)args->hpa,
		(size_t)args->size, memtype);
	if (err == 0) {
		slot->present = true;
		slot->pt_handle = ptd->handle;
		slot->gpa = args->gpa;
		slot->hpa = (paddr_t)args->hpa;
		slot->size = (size_t)args->size;
		slot->memtype = memtype;
	}

	mutex_unlock(&pt->lock);
	return err;
}


extern "C" int
nvmm_pt_gpa_unmap_mmio(struct nvmm_machine *mach,
	struct nvmm_ioc_gpa_unmap_mmio *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;

	mutex_lock(&pt->lock);
	for (uint32_t i = 0; i < NVMM_PT_MAX_MMIO_MAPS; i++) {
		if (pt->mmio_maps[i].present &&
		    pt->mmio_maps[i].gpa == args->gpa &&
		    pt->mmio_maps[i].size == args->size) {
			os_vmspace_unmap_mmio(mach->vm, args->gpa, (size_t)args->size);
			pt->mmio_maps[i].present = false;
			mutex_unlock(&pt->lock);
			return 0;
		}
	}
	mutex_unlock(&pt->lock);
	return ENOENT;
}


extern "C" int
nvmm_pt_iommu_map(struct nvmm_machine *mach, struct nvmm_ioc_iommu_map *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;
	if (args->size == 0 || args->size > (16ULL << 30) ||
	    (args->hva & 0xFFFULL) != 0 ||
	    (args->gpa & 0xFFFULL) != 0 || (args->size & 0xFFFULL) != 0)
		return EINVAL;
	if (args->hva + args->size < args->hva ||
	    args->gpa + args->size < args->gpa ||
	    args->gpa + args->size > mach->gpa_end)
		return EINVAL;
	if ((args->flags & ~0x03U) != 0 || args->reserved != 0)
		return EINVAL;

	/* SECURITY: HVA must be strictly in user space and owned by mach->hmap[],
	 * and args->gpa must actually be backed by that exact hmap vmobj+offset
	 * (SEC-37: prevents decoy HVA bypassing nvmm_pt_hva_is_pinned). */
	if (!IS_USER_ADDRESS(args->hva) ||
	    !IS_USER_ADDRESS(args->hva + args->size - 1))
		return EPERM;

	os_vmobj_t *hmap_vmobj = NULL;
	size_t hmap_off = 0;
	for (uint32_t i = 0; i < NVMM_MAX_HMAPPINGS; i++) {
		if (!mach->hmap[i].present)
			continue;
		uintptr_t h_start = mach->hmap[i].hva;
		size_t h_size = mach->hmap[i].size;
		if (args->hva >= h_start &&
		    (args->hva - h_start) <= h_size &&
		    args->size <= h_size - (args->hva - h_start)) {
			hmap_vmobj = mach->hmap[i].vmobj;
			hmap_off = args->hva - h_start;
			break;
		}
	}
	if (hmap_vmobj == NULL)
		return EPERM;
	if (!os_vmspace_verify_gpa_backing(mach->vm, args->gpa, args->size,
		hmap_vmobj, hmap_off))
		return EINVAL;

	mutex_lock(&pt->lock);
	if (nvmm_pt_is_shutting_down()) {
		mutex_unlock(&pt->lock);
		return ESHUTDOWN;
	}
	if (pt->quarantined || nvmm_pt_dma_uncertain()) {
		mutex_unlock(&pt->lock);
		return EIO;
	}
	for (uint32_t i = 0; i < NVMM_PT_MAX_MMIO_MAPS; i++) {
		if (pt->mmio_maps[i].present
			&& nvmm_pt_ranges_overlap(args->gpa, args->size,
				pt->mmio_maps[i].gpa, pt->mmio_maps[i].size)) {
			mutex_unlock(&pt->lock);
			return EBUSY;
		}
	}
	int hold_error = nvmm_pt_hold_driver_locked(pt);
	if (hold_error != 0) {
		mutex_unlock(&pt->lock);
		return hold_error;
	}
	if (pt->vtd_domain == NULL) {
		if (mach->machid >= NVMM_MAX_MACHINES) {
			mutex_unlock(&pt->lock);
			return EINVAL;
		}
		pt->vtd_domain = nvmm_vtd_domain_create(
			(uint16_t)(VTD_DOMAIN_ID_FIRST_VM + mach->machid));
		if (pt->vtd_domain == NULL) {
			mutex_unlock(&pt->lock);
			return ENODEV;
		}
	}

	gpaddr_t req_end = args->gpa + args->size;
	struct nvmm_pt_pinned_range *slot = NULL;
	for (uint32_t i = 0; i < NVMM_PT_MAX_PINNED_RANGES; i++) {
		if (pt->pinned[i].present) {
			gpaddr_t p_start = pt->pinned[i].gpa;
			gpaddr_t p_end = p_start + pt->pinned[i].size;
			if (args->gpa < p_end && req_end > p_start) {
				mutex_unlock(&pt->lock);
				return EBUSY;
			}
		} else if (slot == NULL) {
			slot = &pt->pinned[i];
		}
	}
	if (slot == NULL) {
		mutex_unlock(&pt->lock);
		return ENOBUFS;
	}

	bool read_ok = (args->flags == 0) || ((args->flags & 0x01U) != 0);
	bool write_ok = (args->flags == 0) || ((args->flags & 0x02U) != 0);

	void **pages = NULL;
	paddr_t *hpas = NULL;
	size_t page_count = 0;
	int err = os_vmspace_pin_pages(mach->vm, args->gpa, args->size,
		write_ok, &pages, &hpas, &page_count);
	if (err != 0) {
		mutex_unlock(&pt->lock);
		return err;
	}

	// Publish the ownership record before any leaf becomes DMA-visible.
	slot->present = true;
	slot->hva = args->hva;
	slot->gpa = args->gpa;
	slot->size = args->size;
	slot->pages = pages;
	slot->page_count = page_count;

	size_t mapped_pages = 0;
	while (mapped_pages < page_count) {
		if ((mapped_pages & 0xFFU) == 0 && nvmm_pt_is_shutting_down()) {
			err = ESHUTDOWN;
			break;
		}
		err = nvmm_vtd_domain_map_page(pt->vtd_domain,
			args->gpa + mapped_pages * B_PAGE_SIZE,
			hpas[mapped_pages], read_ok, write_ok);
		if (err != 0)
			break;
		mapped_pages++;
	}
	free(hpas);

	if (err != 0) {
		int revoke = 0;
		for (size_t i = 0; i < mapped_pages && revoke == 0; i++) {
			revoke = nvmm_vtd_domain_unmap_page(pt->vtd_domain,
				args->gpa + i * B_PAGE_SIZE);
		}
		if (revoke == 0 && mapped_pages != 0)
			revoke = nvmm_vtd_domain_flush(pt->vtd_domain);
		if (revoke != 0) {
			nvmm_pt_quarantine_locked(mach, pt, NULL, revoke);
			err = revoke;
		} else {
			os_vmspace_unpin_pages(pages, page_count);
			memset(slot, 0, sizeof(*slot));
		}
	} else {
		err = nvmm_vtd_domain_flush(pt->vtd_domain);
		if (err != 0)
			nvmm_pt_quarantine_locked(mach, pt, NULL, err);
	}
	mutex_unlock(&pt->lock);
	return err;
}


extern "C" int
nvmm_pt_iommu_unmap(struct nvmm_machine *mach, struct nvmm_ioc_iommu_unmap *args)
{
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL)
		return EINVAL;

	mutex_lock(&pt->lock);
	if (pt->quarantined) {
		mutex_unlock(&pt->lock);
		return EIO;
	}
	for (uint32_t i = 0; i < NVMM_PT_MAX_PINNED_RANGES; i++) {
		if (!pt->pinned[i].present ||
		    pt->pinned[i].gpa != args->gpa ||
		    pt->pinned[i].size != args->size)
			continue;

		int error = 0;
		size_t page_idx = 0;
		for (size_t off = 0; off < pt->pinned[i].size && error == 0;
				off += B_PAGE_SIZE, page_idx++) {
			if ((page_idx & 0xFFU) == 0 && nvmm_pt_is_shutting_down()) {
				error = ESHUTDOWN;
				break;
			}
			error = nvmm_vtd_domain_unmap_page(pt->vtd_domain,
				pt->pinned[i].gpa + off);
		}
		if (error == 0)
			error = nvmm_vtd_domain_flush(pt->vtd_domain);
		if (error != 0) {
			nvmm_pt_quarantine_locked(mach, pt, NULL, error);
			mutex_unlock(&pt->lock);
			return error;
		}
		os_vmspace_unpin_pages(pt->pinned[i].pages, pt->pinned[i].page_count);
		pt->pinned[i].pages = NULL;
		pt->pinned[i].page_count = 0;
		pt->pinned[i].present = false;
		mutex_unlock(&pt->lock);
		return 0;
	}
	mutex_unlock(&pt->lock);
	return ENOENT;
}


extern "C" int
nvmm_pt_pci_kdl_fb(struct nvmm_machine *mach,
	const struct nvmm_ioc_pci_kdl_fb *args)
{
	struct nvmm_pt_state *pt = (struct nvmm_pt_state *)mach->pt;
	if (pt == NULL || args == NULL || args->pt_handle == 0)
		return EINVAL;
	int priv = nvmm_pt_check_privilege();
	if (priv != 0)
		return priv;

	mutex_lock(&pt->lock);

	struct nvmm_pt_device *device = NULL;
	for (uint32_t i = 0; i < NVMM_PT_MAX_DEVICES; i++) {
		if (pt->devices[i].present && pt->devices[i].handle == args->pt_handle) {
			device = &pt->devices[i];
			break;
		}
	}
	if (device == NULL) {
		mutex_unlock(&pt->lock);
		return ENOENT;
	}

	/* Allow explicit disable even if the VM is quarantined. */
	if (args->enable == 0U) {
		nvmm_pt_kdl_fb_release_locked(device);
		mutex_unlock(&pt->lock);
		return 0;
	}
	if (pt->quarantined) {
		mutex_unlock(&pt->lock);
		return EIO;
	}
	if (!device->is_display) {
		mutex_unlock(&pt->lock);
		return EPERM;
	}
	if (args->enable != 1U || args->bar_index >= 6U) {
		mutex_unlock(&pt->lock);
		return EINVAL;
	}

	/* Verify Memory Space & Bus Master are actively enabled in hardware. */
	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) != B_OK) {
		mutex_unlock(&pt->lock);
		return ENODEV;
	}
	uint16_t cmd = (uint16_t)pci->read_pci_config(device->bus, device->dev,
		device->func, PCI_command, 2);
	put_module(B_PCI_MODULE_NAME);
	if (cmd == UINT16_MAX || (cmd & (PCI_command_memory | PCI_command_master))
		!= (PCI_command_memory | PCI_command_master)) {
		nvmm_pt_kdl_fb_release_locked(device);
		mutex_unlock(&pt->lock);
		return EIO;
	}

	const struct nvmm_pt_bar_desc *bar = &device->bars[args->bar_index];
	uint64_t map_size = 0;
	if (!nvmm_pt_validate_kdl_bar_fb(args->bar_index, bar->hpa, bar->size,
			(bar->flags & NVMM_PT_BAR_IO) != 0,
			(bar->flags & NVMM_PT_BAR_PREFETCH) != 0,
			args->bar_offset, args->width, args->height, args->stride,
			args->depth, B_PAGE_SIZE, &map_size)) {
		mutex_unlock(&pt->lock);
		return EINVAL;
	}

	/* SECURITY (SEC-38): enforce PAT consistency — reject mapping a WC host
	 * KDL framebuffer over physical BAR pages mapped as UC in guest EPT. */
	uint64_t kdl_hpa = bar->hpa + args->bar_offset;
	for (uint32_t i = 0; i < NVMM_PT_MAX_MMIO_MAPS; i++) {
		const struct nvmm_pt_mmio_map *mm = &pt->mmio_maps[i];
		if (!mm->present || mm->memtype == NVMM_MMIO_WC)
			continue;
		if (nvmm_pt_ranges_overlap(kdl_hpa, map_size, mm->hpa, mm->size)) {
			mutex_unlock(&pt->lock);
			return EINVAL;
		}
	}

	/* Check global KDL console ownership before allocating or switching. */
	mutex_lock(&sKdlFbLock);
	if (sKdlFbOwner != NULL && sKdlFbOwner != device) {
		mutex_unlock(&sKdlFbLock);
		mutex_unlock(&pt->lock);
		return EBUSY;
	}
	mutex_unlock(&sKdlFbLock);

	/* Check 2-slot double-buffered WC mapping cache first (zero-alloc flips). */
	void *kva = NULL;
	for (uint32_t i = 0; i < NVMM_PT_KDL_FB_SLOTS; i++) {
		struct nvmm_pt_kdl_fb_slot *slot = &device->kdl_slots[i];
		if (slot->valid && slot->bar_index == args->bar_index
			&& slot->bar_offset == args->bar_offset
			&& slot->map_size == map_size) {
			kva = slot->kva;
			device->kdl_fb_lru = (i + 1U) % NVMM_PT_KDL_FB_SLOTS;
			break;
		}
	}

	area_id old_area = -1;
	bool old_valid = false;
	if (kva == NULL) {
		/*
		 * Rate-limit cache-miss WC mappings (max 8/sec per device) so a
		 * hostile guest cycling offsets cannot force SMP TLB shootdown churn.
		 */
		bigtime_t now = system_time();
		if (device->kdl_miss_window_start == 0
			|| now - device->kdl_miss_window_start >= 1000000LL) {
			device->kdl_miss_window_start = now;
			device->kdl_miss_count = 0;
		}
		if (device->kdl_miss_count >= 8U) {
			mutex_unlock(&pt->lock);
			return EAGAIN;
		}
		device->kdl_miss_count++;

		uint32_t idx = device->kdl_fb_lru % NVMM_PT_KDL_FB_SLOTS;
		for (uint32_t i = 0; i < NVMM_PT_KDL_FB_SLOTS; i++) {
			if (!device->kdl_slots[i].valid) {
				idx = i;
				break;
			}
		}
		device->kdl_fb_lru = (idx + 1U) % NVMM_PT_KDL_FB_SLOTS;

		void *new_kva = NULL;
		area_id new_area = map_physical_memory("nvmm_kdl_fb",
			(phys_addr_t)(bar->hpa + args->bar_offset), (size_t)map_size,
			B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &new_kva);
		if (new_area < 0 || new_kva == NULL) {
			if (new_area >= 0)
				delete_area(new_area);
			mutex_unlock(&pt->lock);
			return ENOMEM;
		}

		mutex_lock(&sKdlFbLock);
		if (sKdlFbOwner != NULL && sKdlFbOwner != device) {
			mutex_unlock(&sKdlFbLock);
			delete_area(new_area);
			mutex_unlock(&pt->lock);
			return EBUSY;
		}
		/* Drain any on-screen debug dprintf() before switching console FB. */
		debug_stop_screen_debug_output();
		/*
		 * Point frame_buffer_console to new_kva BEFORE unmapping any evicted
		 * slot so sConsole.frame_buffer is always backed by a live mapping.
		 */
		status_t fb_status = frame_buffer_update((addr_t)new_kva,
			(int32)args->width, (int32)args->height, (int32)args->depth,
			(int32)args->stride);
		if (fb_status != B_OK) {
			mutex_unlock(&sKdlFbLock);
			delete_area(new_area);
			mutex_unlock(&pt->lock);
			return EIO;
		}
		sKdlFbOwner = device;
		mutex_unlock(&sKdlFbLock);

		struct nvmm_pt_kdl_fb_slot *slot = &device->kdl_slots[idx];
		if (slot->valid) {
			old_valid = true;
			old_area = slot->area;
		}
		slot->valid = true;
		slot->area = new_area;
		slot->kva = new_kva;
		slot->bar_index = args->bar_index;
		slot->bar_offset = args->bar_offset;
		slot->map_size = map_size;
		kva = new_kva;
	} else {
		mutex_lock(&sKdlFbLock);
		if (sKdlFbOwner != NULL && sKdlFbOwner != device) {
			mutex_unlock(&sKdlFbLock);
			mutex_unlock(&pt->lock);
			return EBUSY;
		}
		/* Drain any on-screen debug output before switching console FB (SEC-38). */
		debug_stop_screen_debug_output();
		status_t fb_status = frame_buffer_update((addr_t)kva,
			(int32)args->width, (int32)args->height, (int32)args->depth,
			(int32)args->stride);
		if (fb_status != B_OK) {
			mutex_unlock(&sKdlFbLock);
			mutex_unlock(&pt->lock);
			return EIO;
		}
		sKdlFbOwner = device;
		mutex_unlock(&sKdlFbLock);
	}

	if (!device->kdl_fb_active || device->kdl_last_width != args->width
		|| device->kdl_last_height != args->height
		|| device->kdl_last_depth != args->depth) {
		dprintf("nvmm_vfio: KDL live scanout registered BAR%u+0x%llx "
			"%ux%u %ubpp stride=%u\n",
			args->bar_index, (unsigned long long)args->bar_offset,
			args->width, args->height, args->depth, args->stride);
		device->kdl_last_width = args->width;
		device->kdl_last_height = args->height;
		device->kdl_last_depth = args->depth;
	}
	device->kdl_fb_active = true;

	if (old_valid)
		delete_area(old_area);

	mutex_unlock(&pt->lock);
	return 0;
}
