/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Intel VT-d (DMAR) kernel IOMMU driver for NVMM PCIe passthrough.
 */

#include <ACPI.h>
#include <KernelExport.h>
#include <OS.h>
#include <PCI.h>

#include <lock.h>
#include <vm/vm.h>
#include <vm/VMAddressSpace.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "nvmm_pt.h"
#include "nvmm_vtd_logic.h"
}

#define VTD_SPIN_TIMEOUT_US	100000
#define VTD_PA_MAP_INIT_CAP	256U

struct vtd_page_pool {
	struct vtd_pa_slot *slots;
	uint32_t capacity;
	uint32_t count;
	bool coherent;
};

struct vtd_unit {
	bool present;
	bool translation_enabled;
	bool suspended_translation;
	bool faulted;
	uint16_t segment;
	uint8_t flags;
	phys_addr_t reg_pa;
	size_t reg_size;
	area_id reg_area;
	volatile uint8_t *regs;
	struct vtd_caps caps;

	/* Root table (1 page = 256 bus entries) + per-bus context tables */
	area_id root_area;
	struct vtd_root_entry *root_va;
	phys_addr_t root_pa;
	area_id ctx_areas[256];
	struct vtd_context_entry *ctx_va[256];
	phys_addr_t ctx_pa[256];
	uint32_t attached_devices;
};

struct nvmm_vtd_domain {
	bool is_amdvi;
	struct nvmm_amdvi_domain *amdvi_dom;
	uint16_t domain_id;
	uint32_t attached_devices;
	mutex lock;
	struct vtd_page_pool pool;
	struct vtd_slpt slpt;
};

static mutex sVtdInitLock = MUTEX_INITIALIZER("nvmm_vtd_init");
static mutex sVtdLock = MUTEX_INITIALIZER("nvmm_vtd");
static bool sVtdInitialized = false;
static bool sVtdAvailable = false;
static bool sUseAmdvi = false;
static struct vtd_dmar_info sDmarInfo;
static struct vtd_unit sUnits[VTD_DMAR_MAX_DRHD];
static uint32_t sUnitCount = 0;
static uint32_t sFaultCount = 0;


static inline uint32_t
vtd_mmio_read32(const struct vtd_unit *u, uint32_t off)
{
	return *(const volatile uint32_t *)(u->regs + off);
}


static inline uint64_t
vtd_mmio_read64(const struct vtd_unit *u, uint32_t off)
{
	return *(const volatile uint64_t *)(u->regs + off);
}


static inline void
vtd_mmio_write32(struct vtd_unit *u, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(u->regs + off) = val;
}


static inline void
vtd_mmio_write64(struct vtd_unit *u, uint32_t off, uint64_t val)
{
	*(volatile uint64_t *)(u->regs + off) = val;
}


static void
vtd_clflush_range(void *va, size_t len)
{
	uintptr_t start = (uintptr_t)va & ~63ULL;
	uintptr_t end = (uintptr_t)va + len;
	for (uintptr_t p = start; p < end; p += 64) {
		asm volatile("clflush (%0)" :: "r"(p) : "memory");
	}
	asm volatile("mfence" ::: "memory");
}


static status_t
vtd_alloc_dma_page(const char *name, area_id *area_out, void **va_out,
	phys_addr_t *pa_out)
{
	void *va = NULL;
	area_id area = create_area(name, &va, B_ANY_KERNEL_ADDRESS,
		B_PAGE_SIZE, B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (area < 0)
		return area;

	memset(va, 0, B_PAGE_SIZE);

	physical_entry entry;
	status_t st = get_memory_map(va, B_PAGE_SIZE, &entry, 1);
	if (st != B_OK) {
		delete_area(area);
		return st;
	}

	*area_out = area;
	*va_out = va;
	*pa_out = entry.address;
	return B_OK;
}


/* -------------------------------------------------------------------------- */
/* Page Pool (PA <-> VA lookup for vtd_slpt via backward-shift hash table)    */
/* -------------------------------------------------------------------------- */

static bool
vtd_pool_grow(struct vtd_page_pool *pool)
{
	uint32_t new_cap = (pool->capacity == 0) ? VTD_PA_MAP_INIT_CAP
		: (pool->capacity * 2U);
	struct vtd_pa_slot *ns = (struct vtd_pa_slot *)calloc(new_cap,
		sizeof(struct vtd_pa_slot));
	if (ns == NULL)
		return false;

	for (uint32_t i = 0; i < pool->capacity; i++) {
		if (pool->slots[i].va == NULL)
			continue;
		(void)vtd_pa_table_insert(ns, new_cap, pool->slots[i].pa,
			pool->slots[i].va, pool->slots[i].cookie);
	}

	free(pool->slots);
	pool->slots = ns;
	pool->capacity = new_cap;
	return true;
}


static void *
vtd_pool_alloc_page(void *ctx, uint64_t *pa_out)
{
	struct vtd_page_pool *pool = (struct vtd_page_pool *)ctx;
	if (pool->count * 2U >= pool->capacity) {
		if (!vtd_pool_grow(pool))
			return NULL;
	}

	area_id area = -1;
	void *va = NULL;
	phys_addr_t pa = 0;
	if (vtd_alloc_dma_page("nvmm_vtd_slpt", &area, &va, &pa) != B_OK)
		return NULL;

	if (!vtd_pa_table_insert(pool->slots, pool->capacity, (uint64_t)pa,
	    va, (int64_t)area)) {
		delete_area(area);
		return NULL;
	}
	pool->count++;
	*pa_out = (uint64_t)pa;
	return va;
}


static void *
vtd_pool_pa_to_va(void *ctx, uint64_t pa)
{
	struct vtd_page_pool *pool = (struct vtd_page_pool *)ctx;
	return vtd_pa_table_lookup(pool->slots, pool->capacity, pa);
}


static void
vtd_pool_free_page(void *ctx, void *va, uint64_t pa)
{
	struct vtd_page_pool *pool = (struct vtd_page_pool *)ctx;
	(void)va;
	int64_t area = -1;
	if (vtd_pa_table_remove(pool->slots, pool->capacity, pa, &area)) {
		if (area >= 0)
			delete_area((area_id)area);
		if (pool->count > 0)
			pool->count--;
	}
}


static void
vtd_pool_clflush(void *ctx, void *va, size_t len)
{
	struct vtd_page_pool *pool = (struct vtd_page_pool *)ctx;
	if (!pool->coherent)
		vtd_clflush_range(va, len);
}


/* -------------------------------------------------------------------------- */
/* VT-d Hardware Commands & Cache Invalidation                                */
/* -------------------------------------------------------------------------- */

static int
vtd_wait_gsts(const struct vtd_unit *u, uint32_t mask, uint32_t expected)
{
	for (int i = 0; i < VTD_SPIN_TIMEOUT_US / 10; i++) {
		uint32_t status = vtd_mmio_read32(u, VTD_REG_GSTS);
		if (status == UINT32_MAX)
			return EIO;
		if ((status & mask) == expected)
			return 0;
		spin(10);
	}
	return ETIMEDOUT;
}


static int
vtd_write_buffer_flush(struct vtd_unit *u)
{
	if (!u->caps.rwbf)
		return 0;
	int error = vtd_wait_gsts(u, VTD_GCMD_WBF, 0);
	if (error != 0)
		return error;
	uint32_t gsts = vtd_mmio_read32(u, VTD_REG_GSTS) & VTD_GSTS_PRESERVE_MASK;
	vtd_mmio_write32(u, VTD_REG_GCMD, gsts | VTD_GCMD_WBF);
	return vtd_wait_gsts(u, VTD_GCMD_WBF, 0);
}


static int
vtd_wait_command(const struct vtd_unit *u, uint32_t reg, uint64_t pending,
	uint64_t *result)
{
	for (int i = 0; i < VTD_SPIN_TIMEOUT_US / 10; i++) {
		uint64_t value = vtd_mmio_read64(u, reg);
		if (value == UINT64_MAX)
			return EIO;
		if ((value & pending) == 0) {
			*result = value;
			return 0;
		}
		spin(10);
	}
	return ETIMEDOUT;
}


static int
vtd_invalidate(struct vtd_unit *u, uint32_t reg, uint64_t pending,
	uint64_t command, unsigned int requested, unsigned int actual_shift)
{
	if (u->faulted)
		return EIO;

	uint64_t result;
	int error = vtd_wait_command(u, reg, pending, &result);
	if (error == 0)
		error = vtd_write_buffer_flush(u);
	if (error == 0) {
		vtd_mmio_write64(u, reg, command | pending);
		error = vtd_wait_command(u, reg, pending, &result);
		if (error == 0) {
			// A broader invalidation is valid; a zero or narrower one is not.
			unsigned int actual = (result >> actual_shift) & 3U;
			if (actual == 0 || actual > requested)
				error = EIO;
		}
	}
	if (error != 0) {
		u->faulted = true;
		dprintf("nvmm_vtd: unconfirmed invalidation on unit pa=%#" B_PRIxPHYSADDR
			" reg=%#" B_PRIx32 " error=%d\n", u->reg_pa, reg, error);
	}
	return error;
}


static int
vtd_invalidate_context_cache(struct vtd_unit *u, uint64_t command)
{
	return vtd_invalidate(u, VTD_REG_CCMD, VTD_CCMD_ICC,
		command, (unsigned int)((command >> 61) & 3U), 59);
}


static int
vtd_invalidate_iotlb(struct vtd_unit *u, uint64_t command)
{
	uint32_t reg = (uint32_t)u->caps.iro_offset + 8U;
	if (reg + 8U > u->reg_size) {
		u->faulted = true;
		return EIO;
	}
	return vtd_invalidate(u, reg, VTD_IOTLB_IVT,
		command | VTD_IOTLB_DRAIN_READS | VTD_IOTLB_DRAIN_WRITES,
		(unsigned int)((command >> 60) & 3U), 57);
}


static int
vtd_ensure_bus_context_table(struct vtd_unit *u, uint8_t bus)
{
	if (u->ctx_va[bus] != NULL)
		return 0;

	void *va = NULL;
	phys_addr_t pa = 0;
	area_id area = -1;
	if (vtd_alloc_dma_page("nvmm_vtd_ctx", &area, &va, &pa) != B_OK)
		return ENOMEM;

	struct vtd_context_entry *ctx = (struct vtd_context_entry *)va;

	/*
	 * Pre-populate every devfn on this bus with Pass-Through (TT=0b10) when
	 * ECAP.PT is supported so host-owned PCI devices sharing this DRHD keep
	 * full DMA access once GCMD.TE is enabled. Dedicated single-device DRHDs
	 * without ECAP.PT (such as Intel IGD IOMMUs) leave other entries absent.
	 */
	if (u->caps.passthrough) {
		struct vtd_context_entry pt_ent = vtd_encode_context_passthrough(
			VTD_DOMAIN_ID_PASSTHROUGH, u->caps.aw_code);
		for (uint32_t devfn = 0; devfn < 256; devfn++)
			ctx[devfn] = pt_ent;
	}

	if (!u->caps.coherent)
		vtd_clflush_range(ctx, B_PAGE_SIZE);

	u->ctx_areas[bus] = area;
	u->ctx_va[bus] = ctx;
	u->ctx_pa[bus] = pa;

	u->root_va[bus] = vtd_encode_root_entry((uint64_t)pa);
	if (!u->caps.coherent)
		vtd_clflush_range(&u->root_va[bus], sizeof(u->root_va[bus]));

	return 0;
}


static int
vtd_program_and_enable_unit(struct vtd_unit *u)
{
	/* Program Root Table Pointer & issue SRTP */
	vtd_mmio_write64(u, VTD_REG_RTADDR, (uint64_t)u->root_pa);
	uint32_t gsts = vtd_mmio_read32(u, VTD_REG_GSTS) & VTD_GSTS_PRESERVE_MASK;
	vtd_mmio_write32(u, VTD_REG_GCMD, gsts | VTD_GCMD_SRTP);
	int err = vtd_wait_gsts(u, VTD_GCMD_SRTP, VTD_GCMD_SRTP);
	if (err != 0) {
		u->faulted = true;
		return err;
	}

	/* Global Context-Cache & IOTLB flush per VT-d spec before TE=1 */
	err = vtd_invalidate_context_cache(u, VTD_CCMD_CIRG_GLOBAL);
	if (err == 0)
		err = vtd_invalidate_iotlb(u, VTD_IOTLB_IIRG_GLOBAL);
	if (err != 0)
		return err;

	/* Enable DMA Remapping (TE=1) */
	gsts = vtd_mmio_read32(u, VTD_REG_GSTS) & VTD_GSTS_PRESERVE_MASK;
	vtd_mmio_write32(u, VTD_REG_GCMD, gsts | VTD_GCMD_TE);
	err = vtd_wait_gsts(u, VTD_GCMD_TE, VTD_GCMD_TE);
	if (err != 0) {
		u->faulted = true;
		return err;
	}

	u->translation_enabled = true;
	return 0;
}


static int
vtd_enable_unit_translation(struct vtd_unit *u, bool dedicated_single_device)
{
	if (u->faulted)
		return EIO;
	uint32_t status = vtd_mmio_read32(u, VTD_REG_GSTS);
	if (status == UINT32_MAX)
		return EIO;
	if ((status & VTD_GCMD_QIE) != 0)
		return ENOTSUP; // This driver uses register-based invalidations.
	if (u->translation_enabled)
		return 0;

	if (!u->caps.passthrough && !dedicated_single_device) {
		dprintf("nvmm_vtd: unit pa=%#" B_PRIxPHYSADDR
			" lacks ECAP.PT pass-through; refusing to enable TE safely\n",
			u->reg_pa);
		return ENOTSUP;
	}

	/* Refuse to stomp an already-active firmware/pre-boot DMA remapping table */
	if ((status & VTD_GCMD_TE) != 0) {
		dprintf("nvmm_vtd: unit pa=%#" B_PRIxPHYSADDR
			" already has GSTS.TE enabled by firmware; refusing takeover\n",
			u->reg_pa);
		return EBUSY;
	}

	int err = vtd_program_and_enable_unit(u);
	if (err != 0)
		return err;

	dprintf("nvmm_vtd: enabled DMA remapping on DRHD pa=%#" B_PRIxPHYSADDR
		" (levels=%u, PT=%d, coherent=%d)\n",
		u->reg_pa, u->caps.levels, u->caps.passthrough ? 1 : 0,
		u->caps.coherent ? 1 : 0);
	return 0;
}


static void
vtd_log_unit_faults(struct vtd_unit *u)
{
	uint32_t fsts = vtd_mmio_read32(u, VTD_REG_FSTS);
	if ((fsts & (VTD_FSTS_PPF | VTD_FSTS_PFO)) == 0)
		return;

	for (uint16_t i = 0; i < u->caps.nfr; i++) {
		uint32_t off = (uint32_t)u->caps.fro_offset + (uint32_t)i * 16U;
		if (off + 16U > u->reg_size)
			break;
		uint64_t lo = vtd_mmio_read64(u, off);
		uint64_t hi = vtd_mmio_read64(u, off + 8U);
		struct vtd_fault_info fi;
		vtd_decode_frcd(lo, hi, &fi);
		if (!fi.valid)
			continue;
		sFaultCount++;
		dprintf("nvmm_vtd: DMA FAULT sid=%02x:%02x.%u %s addr=%#"
			B_PRIx64 " reason=0x%02x\n",
			fi.source_id >> 8, (fi.source_id >> 3) & 0x1FU,
			fi.source_id & 7U, fi.is_read ? "READ" : "WRITE",
			fi.fault_addr, fi.reason);
		/* Clear Fault bit (bit 63 of FRCD_HI, RW1C) */
		vtd_mmio_write64(u, off + 8U, (1ULL << 63));
	}
	if ((fsts & VTD_FSTS_PFO) != 0)
		vtd_mmio_write32(u, VTD_REG_FSTS, VTD_FSTS_PFO);
}


static bool
vtd_pci_lookup_bridge_buses(void *ctx, uint16_t segment, uint8_t bus,
	uint8_t dev, uint8_t func, uint8_t *sec_bus_out, uint8_t *sub_bus_out)
{
	pci_module_info *pci = (pci_module_info *)ctx;
	if (pci == NULL || segment != 0 || dev >= 32U || func >= 8U)
		return false;

	uint32_t vendor = pci->read_pci_config(bus, dev, func, PCI_vendor_id, 2);
	if (vendor == 0xFFFFU || vendor == 0x0000U)
		return false;
	uint8_t hdr = (uint8_t)pci->read_pci_config(bus, dev, func,
		PCI_header_type, 1);
	if ((hdr & PCI_header_type_mask) != PCI_header_type_PCI_to_PCI_bridge)
		return false;

	*sec_bus_out = (uint8_t)pci->read_pci_config(bus, dev, func,
		PCI_secondary_bus, 1);
	*sub_bus_out = (uint8_t)pci->read_pci_config(bus, dev, func,
		PCI_subordinate_bus, 1);
	return true;
}


/* -------------------------------------------------------------------------- */
/* Public Kernel VT-d API                                                     */
/* -------------------------------------------------------------------------- */

extern "C" int
nvmm_vtd_init(void)
{
	mutex_lock(&sVtdInitLock);
	mutex_lock(&sVtdLock);
	if (sVtdInitialized) {
		mutex_unlock(&sVtdLock);
		mutex_unlock(&sVtdInitLock);
		return 0;
	}
	sVtdAvailable = false;
	sUseAmdvi = false;
	sUnitCount = 0;
	memset(&sDmarInfo, 0, sizeof(sDmarInfo));
	memset(sUnits, 0, sizeof(sUnits));

	acpi_module_info *acpi = NULL;
	if (get_module(B_ACPI_MODULE_NAME, (module_info **)&acpi) != B_OK ||
	    acpi == NULL) {
		dprintf("nvmm_vtd: ACPI module unavailable; VT-d disabled\n");
		sVtdInitialized = true;
		mutex_unlock(&sVtdLock);
		mutex_unlock(&sVtdInitLock);
		return 0;
	}

	void *dmarTable = NULL;
	status_t st = acpi->get_table("DMAR", 0, &dmarTable);
	put_module(B_ACPI_MODULE_NAME);
	if (st != B_OK || dmarTable == NULL) {
		dprintf("nvmm_vtd: no ACPI DMAR table found; probing AMD-Vi IVRS\n");
		mutex_unlock(&sVtdLock);
		nvmm_amdvi_init();
		mutex_lock(&sVtdLock);
		sUseAmdvi = nvmm_amdvi_is_available();
		sVtdInitialized = true;
		mutex_unlock(&sVtdLock);
		mutex_unlock(&sVtdInitLock);
		return 0;
	}

	/* Read ACPI table length from header bytes 4..7 */
	uint32_t tableLen = vtd_rd32((const uint8_t *)dmarTable + 4);
	if (tableLen < 48 || tableLen > 65536 ||
	    vtd_parse_dmar(dmarTable, tableLen, &sDmarInfo) != 0) {
		dprintf("nvmm_vtd: invalid ACPI DMAR table; probing AMD-Vi IVRS\n");
		mutex_unlock(&sVtdLock);
		nvmm_amdvi_init();
		mutex_lock(&sVtdLock);
		sUseAmdvi = nvmm_amdvi_is_available();
		sVtdInitialized = true;
		mutex_unlock(&sVtdLock);
		mutex_unlock(&sVtdInitLock);
		return 0;
	}

	/* Resolve multi-hop and PCI sub-hierarchy DMAR scopes via live PCI bridges. */
	pci_module_info *pci = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&pci) == B_OK
		&& pci != NULL) {
		vtd_resolve_dmar_scopes(&sDmarInfo, vtd_pci_lookup_bridge_buses, pci);
		put_module(B_PCI_MODULE_NAME);
	}

	for (uint32_t i = 0; i < sDmarInfo.drhd_count; i++) {
		struct vtd_unit *u = &sUnits[i];
		u->segment = sDmarInfo.drhds[i].segment;
		u->flags = sDmarInfo.drhds[i].flags;
		u->reg_pa = (phys_addr_t)sDmarInfo.drhds[i].reg_base;
		u->reg_area = -1;
		u->root_area = -1;
		for (uint32_t b = 0; b < 256; b++)
			u->ctx_areas[b] = -1;

		void *regVa = NULL;
		u->reg_area = map_physical_memory("nvmm_vtd_regs", u->reg_pa,
			B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &regVa);
		if (u->reg_area < 0) {
			dprintf("nvmm_vtd: DRHD %u map_physical_memory(%#" B_PRIxPHYSADDR
				") failed: %" B_PRId32 "\n", i, u->reg_pa, u->reg_area);
			continue;
		}
		u->regs = (volatile uint8_t *)regVa;
		u->reg_size = B_PAGE_SIZE;

		uint32_t ver = vtd_mmio_read32(u, VTD_REG_VER);
		uint64_t cap = vtd_mmio_read64(u, VTD_REG_CAP);
		uint64_t ecap = vtd_mmio_read64(u, VTD_REG_ECAP);
		if (ver == 0 || ver == 0xFFFFFFFFU ||
		    cap == 0 || cap == ~0ULL || ecap == ~0ULL) {
			dprintf("nvmm_vtd: DRHD %u invalid MMIO ver=%#x cap=%#" B_PRIx64
				" ecap=%#" B_PRIx64 "\n", i, ver, cap, ecap);
			delete_area(u->reg_area);
			u->reg_area = -1;
			u->regs = NULL;
			u->reg_size = 0;
			continue;
		}
		vtd_decode_caps(cap, ecap, &u->caps);

		size_t reqRegSize = 0;
		if (!vtd_caps_required_reg_size(&u->caps, &reqRegSize)) {
			dprintf("nvmm_vtd: DRHD %u rejected caps levels=%u iro=%#x "
				"fro=%#x nfr=%u\n", i, u->caps.levels, u->caps.iro_offset,
				u->caps.fro_offset, u->caps.nfr);
			delete_area(u->reg_area);
			u->reg_area = -1;
			u->regs = NULL;
			u->reg_size = 0;
			continue;
		}
		if (reqRegSize > B_PAGE_SIZE) {
			delete_area(u->reg_area);
			u->reg_area = -1;
			u->regs = NULL;
			u->reg_size = 0;
			u->reg_area = map_physical_memory("nvmm_vtd_regs", u->reg_pa,
				reqRegSize, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
				B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &regVa);
			if (u->reg_area < 0)
				continue;
			u->regs = (volatile uint8_t *)regVa;
			u->reg_size = reqRegSize;
		}

		void *rootVa = NULL;
		if (vtd_alloc_dma_page("nvmm_vtd_root", &u->root_area,
			&rootVa, &u->root_pa) != B_OK) {
			delete_area(u->reg_area);
			u->reg_area = -1;
			continue;
		}
		u->root_va = (struct vtd_root_entry *)rootVa;
		u->present = true;
		sUnitCount++;
		dprintf("nvmm_vtd: DRHD[%u] seg=%u pa=%#" B_PRIxPHYSADDR
			" flags=0x%02x scopes=%u levels=%u PT=%d C=%d SC=%d TE=%d\n",
			i, u->segment, u->reg_pa, u->flags,
			sDmarInfo.drhds[i].scope_count, u->caps.levels,
			u->caps.passthrough ? 1 : 0, u->caps.coherent ? 1 : 0,
			u->caps.snoop_control ? 1 : 0,
			(vtd_mmio_read32(u, VTD_REG_GSTS) & VTD_GCMD_TE) ? 1 : 0);
	}

	for (uint32_t i = 0; i < sDmarInfo.rmrr_count; i++) {
		dprintf("nvmm_vtd: RMRR[%u] seg=%u [%#" B_PRIx64 "..%#" B_PRIx64
			"] scopes=%u\n",
			i, sDmarInfo.rmrrs[i].segment, sDmarInfo.rmrrs[i].base_addr,
			sDmarInfo.rmrrs[i].limit_addr, sDmarInfo.rmrrs[i].scope_count);
	}

	sVtdAvailable = (sUnitCount > 0);
	if (sVtdAvailable) {
		dprintf("nvmm_vtd: discovered %u Intel VT-d DRHD unit(s) (HAW=%u bits)\n",
			sUnitCount, sDmarInfo.host_addr_width);
		sVtdInitialized = true;
		mutex_unlock(&sVtdLock);
	} else {
		mutex_unlock(&sVtdLock);
		nvmm_amdvi_init();
		mutex_lock(&sVtdLock);
		sUseAmdvi = nvmm_amdvi_is_available();
		sVtdInitialized = true;
		mutex_unlock(&sVtdLock);
	}
	mutex_unlock(&sVtdInitLock);
	return 0;
}


extern "C" int
nvmm_vtd_suspend(void)
{
	int rc = 0;
	mutex_lock(&sVtdLock);
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		struct vtd_unit *u = &sUnits[i];
		if (!u->present || !u->translation_enabled)
			continue;
		(void)vtd_write_buffer_flush(u);
		uint32_t gsts = vtd_mmio_read32(u, VTD_REG_GSTS)
			& VTD_GSTS_PRESERVE_MASK;
		vtd_mmio_write32(u, VTD_REG_GCMD, gsts & ~VTD_GCMD_TE);
		if (vtd_wait_gsts(u, VTD_GCMD_TE, 0) == 0) {
			u->translation_enabled = false;
			u->suspended_translation = true;
			dprintf("nvmm_vtd: suspended DMA remapping on DRHD pa=%#"
				B_PRIxPHYSADDR "\n", u->reg_pa);
		} else {
			dprintf("nvmm_vtd: failed to disable TE on DRHD pa=%#"
				B_PRIxPHYSADDR " before suspend\n", u->reg_pa);
			rc = EIO;
		}
	}
	mutex_unlock(&sVtdLock);
	return rc;
}


extern "C" int
nvmm_vtd_resume(void)
{
	int rc = 0;
	mutex_lock(&sVtdLock);
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		struct vtd_unit *u = &sUnits[i];
		if (!u->present || !u->suspended_translation)
			continue;
		u->suspended_translation = false;
		if (!u->caps.coherent && u->root_va != NULL)
			vtd_clflush_range(u->root_va, B_PAGE_SIZE);
		int err = vtd_program_and_enable_unit(u);
		if (err == 0) {
			dprintf("nvmm_vtd: resumed DMA remapping on DRHD pa=%#"
				B_PRIxPHYSADDR "\n", u->reg_pa);
		} else {
			dprintf("nvmm_vtd: failed to resume DRHD pa=%#"
				B_PRIxPHYSADDR ": err=%d\n", u->reg_pa, err);
			rc = EIO;
		}
	}
	mutex_unlock(&sVtdLock);
	return rc;
}


extern "C" void
nvmm_vtd_fini(void)
{
	mutex_lock(&sVtdInitLock);
	mutex_lock(&sVtdLock);
	bool useAmdvi = sUseAmdvi;
	sUseAmdvi = false;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		struct vtd_unit *u = &sUnits[i];
		if (!u->present)
			continue;
		bool canFreeTables = (u->attached_devices == 0);
		if (u->translation_enabled) {
			uint32_t gsts = vtd_mmio_read32(u, VTD_REG_GSTS)
				& VTD_GSTS_PRESERVE_MASK;
			vtd_mmio_write32(u, VTD_REG_GCMD, gsts & ~VTD_GCMD_TE);
			if (vtd_wait_gsts(u, VTD_GCMD_TE, 0) == 0)
				u->translation_enabled = false;
			else
				canFreeTables = false;
		}
		if (canFreeTables) {
			for (uint32_t b = 0; b < 256; b++) {
				if (u->ctx_areas[b] >= 0) {
					delete_area(u->ctx_areas[b]);
					u->ctx_areas[b] = -1;
					u->ctx_va[b] = NULL;
				}
			}
			if (u->root_area >= 0) {
				delete_area(u->root_area);
				u->root_area = -1;
			}
		} else {
			dprintf("nvmm_vtd: DRHD %u retaining root/ctx tables until reset "
				"(te=%u attached=%u)\n", i, u->translation_enabled ? 1U : 0U,
				u->attached_devices);
		}
		if (u->reg_area >= 0) {
			delete_area(u->reg_area);
			u->reg_area = -1;
		}
		u->present = false;
	}
	sUnitCount = 0;
	sVtdAvailable = false;
	sVtdInitialized = false;
	mutex_unlock(&sVtdLock);

	if (useAmdvi)
		nvmm_amdvi_fini();
	mutex_unlock(&sVtdInitLock);
}


extern "C" void
nvmm_vtd_quiesce_all(void)
{
	/* Called during kernel shutdown right before hardware reset/power-off. */
	if (sUseAmdvi) {
		nvmm_amdvi_quiesce_all();
		return;
	}
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		struct vtd_unit *u = &sUnits[i];
		if (!u->present || u->regs == NULL || !u->translation_enabled)
			continue;
		uint32_t gsts = vtd_mmio_read32(u, VTD_REG_GSTS)
			& VTD_GSTS_PRESERVE_MASK;
		vtd_mmio_write32(u, VTD_REG_GCMD, gsts & ~VTD_GCMD_TE);
		(void)vtd_wait_gsts(u, VTD_GCMD_TE, 0);
		u->translation_enabled = false;
	}
}


extern "C" uint32_t
nvmm_vtd_get_kind(void)
{
	mutex_lock(&sVtdLock);
	uint32_t kind = NVMM_IOMMU_NONE;
	if (sUseAmdvi)
		kind = NVMM_IOMMU_AMD_VI;
	else if (sVtdAvailable)
		kind = NVMM_IOMMU_INTEL_VTD;
	mutex_unlock(&sVtdLock);
	return kind;
}


extern "C" void
nvmm_vtd_get_info(struct nvmm_ioc_iommu_info *info)
{
	memset(info, 0, sizeof(*info));
	mutex_lock(&sVtdLock);
	if (sUseAmdvi) {
		mutex_unlock(&sVtdLock);
		nvmm_amdvi_get_info(info);
		return;
	}
	info->available = sVtdAvailable ? NVMM_IOMMU_INTEL_VTD : NVMM_IOMMU_NONE;
	info->drhd_count = sUnitCount;
	info->host_addr_width = sDmarInfo.host_addr_width;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		if (!sUnits[i].present)
			continue;
		if (sUnits[i].translation_enabled)
			info->enabled = 1U;
		if (info->agaw_bits == 0)
			info->agaw_bits = (sUnits[i].caps.levels == 4) ? 48U : 39U;
		if (sUnits[i].caps.coherent)
			info->snoop_coherent = 1U;
		if (sUnits[i].caps.passthrough)
			info->passthrough_supported = 1U;
	}
	info->fault_count = sFaultCount;
	mutex_unlock(&sVtdLock);
}


/* A VM domain may map devices from more than one active DRHD. */
static uint8_t
vtd_domain_levels_locked(void)
{
	uint8_t sagaw = (1U << 1) | (1U << 2);
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		if (sUnits[i].present)
			sagaw &= sUnits[i].caps.sagaw_mask;
	}
	return vtd_level_from_sagaw(sagaw);
}


extern "C" struct nvmm_vtd_domain *
nvmm_vtd_domain_create(uint16_t domain_id)
{
	mutex_lock(&sVtdLock);
	if (sUseAmdvi) {
		mutex_unlock(&sVtdLock);
		struct nvmm_amdvi_domain *adom = nvmm_amdvi_domain_create(domain_id);
		if (adom == NULL)
			return NULL;
		struct nvmm_vtd_domain *dom = (struct nvmm_vtd_domain *)calloc(1,
			sizeof(*dom));
		if (dom == NULL) {
			nvmm_amdvi_domain_destroy(adom);
			return NULL;
		}
		dom->is_amdvi = true;
		dom->amdvi_dom = adom;
		dom->domain_id = domain_id;
		return dom;
	}
	if (!sVtdAvailable) {
		mutex_unlock(&sVtdLock);
		return NULL;
	}

	uint8_t levels = vtd_domain_levels_locked();
	bool coherent = true;
	bool snoop = true;
	uint32_t min_max_domains = 65536U;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		if (!sUnits[i].present)
			continue;
		if (!sUnits[i].caps.coherent)
			coherent = false;
		if (!sUnits[i].caps.snoop_control)
			snoop = false;
		if (sUnits[i].caps.max_domains < min_max_domains)
			min_max_domains = sUnits[i].caps.max_domains;
	}
	mutex_unlock(&sVtdLock);

	if (levels == 0 || domain_id < VTD_DOMAIN_ID_FIRST_VM ||
	    (uint32_t)domain_id >= min_max_domains)
		return NULL;

	struct nvmm_vtd_domain *dom = (struct nvmm_vtd_domain *)calloc(1,
		sizeof(*dom));
	if (dom == NULL)
		return NULL;

	dom->domain_id = domain_id;
	mutex_init(&dom->lock, "nvmm_vtd_domain");
	dom->pool.coherent = coherent;

	struct vtd_page_ops ops;
	ops.alloc_page = vtd_pool_alloc_page;
	ops.free_page = vtd_pool_free_page;
	ops.pa_to_va = vtd_pool_pa_to_va;
	ops.clflush = coherent ? NULL : vtd_pool_clflush;
	ops.ctx = &dom->pool;

	if (vtd_slpt_init(&dom->slpt, levels, snoop, &ops) != 0) {
		free(dom->pool.slots);
		mutex_destroy(&dom->lock);
		free(dom);
		return NULL;
	}

	return dom;
}


extern "C" void
nvmm_vtd_domain_destroy(struct nvmm_vtd_domain *dom)
{
	if (dom == NULL)
		return;
	if (dom->is_amdvi) {
		nvmm_amdvi_domain_destroy(dom->amdvi_dom);
		free(dom);
		return;
	}
	mutex_lock(&sVtdLock);
	uint32_t attached = dom->attached_devices;
	mutex_unlock(&sVtdLock);
	if (attached != 0) {
		dprintf("nvmm_vtd: refusing to free SLPT for domain %u with %u "
			"attached device(s); retaining until reset\n",
			dom->domain_id, attached);
		return;
	}
	(void)nvmm_vtd_domain_flush(dom);
	mutex_lock(&dom->lock);
	vtd_slpt_destroy(&dom->slpt);
	free(dom->pool.slots);
	dom->pool.slots = NULL;
	mutex_unlock(&dom->lock);
	mutex_destroy(&dom->lock);
	free(dom);
}


extern "C" int
nvmm_vtd_domain_map_page(struct nvmm_vtd_domain *dom, gpaddr_t gpa,
	paddr_t hpa, bool read_ok, bool write_ok)
{
	if (dom == NULL)
		return EINVAL;
	if (dom->is_amdvi) {
		return nvmm_amdvi_domain_map_page(dom->amdvi_dom, gpa, hpa,
			read_ok, write_ok);
	}
	if (sDmarInfo.host_addr_width > 0 && sDmarInfo.host_addr_width < 64
		&& (uint64_t)hpa >= (1ULL << sDmarInfo.host_addr_width)) {
		return EINVAL;
	}
	mutex_lock(&dom->lock);
	int rc = vtd_slpt_map_page(&dom->slpt, (uint64_t)gpa, (uint64_t)hpa,
		read_ok, write_ok);
	mutex_unlock(&dom->lock);
	if (rc == 0)
		return 0;
	if (rc == -12)
		return ENOMEM;
	if (rc == -17)
		return EEXIST;
	return EINVAL;
}


extern "C" int
nvmm_vtd_domain_unmap_page(struct nvmm_vtd_domain *dom, gpaddr_t gpa)
{
	if (dom == NULL)
		return EINVAL;
	if (dom->is_amdvi)
		return nvmm_amdvi_domain_unmap_page(dom->amdvi_dom, gpa);
	mutex_lock(&dom->lock);
	int rc = vtd_slpt_unmap_page(&dom->slpt, (uint64_t)gpa);
	mutex_unlock(&dom->lock);
	return (rc == 0) ? 0 : ENOENT;
}


extern "C" int
nvmm_vtd_domain_flush(struct nvmm_vtd_domain *dom)
{
	if (dom == NULL)
		return EINVAL;
	if (dom->is_amdvi)
		return nvmm_amdvi_domain_flush(dom->amdvi_dom);

	mutex_lock(&sVtdLock);
	int error = 0;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		if (!sUnits[i].present)
			continue;
		if (sUnits[i].faulted) {
			error = EIO;
			break;
		}
		if (sUnits[i].translation_enabled) {
			error = vtd_invalidate_iotlb(&sUnits[i],
				VTD_IOTLB_IIRG_DOMAIN | VTD_IOTLB_DID(dom->domain_id));
			if (error != 0)
				break;
		}
	}
	mutex_unlock(&sVtdLock);
	return error;
}

static int
vtd_check_device_locked(uint16_t segment, uint8_t bus, uint8_t dev,
	uint8_t func, uint32_t flags, struct vtd_unit **unit, bool *dedicated)
{
	if (!sVtdAvailable)
		return ENODEV;

	int index = vtd_find_drhd_for_device(&sDmarInfo, segment, bus, dev, func);
	if (index < 0 || !sUnits[index].present)
		return ENODEV;
	if (vtd_device_has_rmrr(&sDmarInfo, segment, bus, dev, func)
		&& (flags & NVMM_VTD_ATTACH_IGD_RMRR_OK) == 0) {
		return EPERM;
	}

	struct vtd_unit *u = &sUnits[index];
	if (u->faulted)
		return EIO;
	*dedicated = vtd_drhd_is_dedicated_device(&sDmarInfo.drhds[index],
		segment, bus, dev, func);
	if (!u->caps.passthrough && !*dedicated)
		return ENOTSUP;
	uint32_t status = vtd_mmio_read32(u, VTD_REG_GSTS);
	if (status == UINT32_MAX)
		return EIO;
	if ((status & VTD_GCMD_QIE) != 0)
		return ENOTSUP;
	if (!u->translation_enabled && (status & VTD_GCMD_TE) != 0)
		return EBUSY; // Firmware or another driver owns this unit.
	if (u->ctx_va[bus] != NULL) {
		uint64_t lo = u->ctx_va[bus][vtd_make_devfn(dev, func)].lo;
		if ((lo & VTD_CTX_PRESENT) != 0
			&& (lo & (3ULL << 2)) != VTD_CTX_TT_PASSTHROUGH) {
			return EBUSY;
		}
	}
	*unit = u;
	return 0;
}


extern "C" int
nvmm_vtd_check_device(uint16_t segment, uint8_t bus, uint8_t dev,
	uint8_t func, uint32_t flags)
{
	if (nvmm_vtd_get_kind() == NVMM_IOMMU_AMD_VI)
		return nvmm_amdvi_check_device(segment, bus, dev, func);

	struct vtd_unit *unit;
	bool dedicated;
	mutex_lock(&sVtdLock);
	int error = vtd_check_device_locked(segment, bus, dev, func, flags,
		&unit, &dedicated);
	if (error == 0 && vtd_domain_levels_locked() == 0)
		error = ENOTSUP;
	mutex_unlock(&sVtdLock);
	return error;
}


extern "C" int
nvmm_vtd_attach_device(struct nvmm_vtd_domain *dom, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func, uint32_t flags,
	nvmm_iommu_quiesce_func quiesce, void *cookie, bool *uncertain)
{
	*uncertain = false;
	if (dom == NULL || quiesce == NULL)
		return EINVAL;
	if (dom->is_amdvi) {
		return nvmm_amdvi_attach_device(dom->amdvi_dom, segment, bus, dev, func,
			quiesce, cookie, uncertain);
	}

	mutex_lock(&sVtdLock);
	struct vtd_unit *u;
	bool dedicated;
	int err = vtd_check_device_locked(segment, bus, dev, func, flags, &u,
		&dedicated);
	if (err != 0) {
		mutex_unlock(&sVtdLock);
		return err;
	}
	if (!vtd_caps_supports_level(&u->caps, dom->slpt.levels)) {
		mutex_unlock(&sVtdLock);
		return ENOTSUP;
	}
	if (vtd_device_has_rmrr(&sDmarInfo, segment, bus, dev, func)) {
		dprintf("nvmm_vtd: allowing Intel IGD %04x:%02x:%02x.%u passthrough "
			"with firmware RMRR exemption\n", segment, bus, dev, func);
	}

	// Populate passthrough contexts for other host devices before quiescing
	// this requester. Do not arm translation until the endpoint is quiet.
	if (u->caps.passthrough && !u->translation_enabled) {
		for (uint32_t i = 0; i < 256 && err == 0; i++)
			err = vtd_ensure_bus_context_table(u, (uint8_t)i);
	} else
		err = vtd_ensure_bus_context_table(u, bus);
	if (err != 0) {
		mutex_unlock(&sVtdLock);
		return err;
	}

	uint8_t devfn = vtd_make_devfn(dev, func);
	uint16_t sid = vtd_make_bdf(bus, dev, func);

	// All deterministic eligibility and allocation failures have been checked.
	err = quiesce(cookie);
	if (err != 0)
		goto out;

	// Any failure from here on retains the reservation and DMA backing.
	*uncertain = true;
	if (u->caps.passthrough) {
		err = vtd_enable_unit_translation(u, dedicated);
		if (err != 0)
			goto out;
	}

	/* Clear context entry first before changing domain, then flush. */
	if (u->translation_enabled) {
		u->ctx_va[bus][devfn].lo = 0;
		u->ctx_va[bus][devfn].hi = 0;
		if (!u->caps.coherent) {
			vtd_clflush_range(&u->ctx_va[bus][devfn],
				sizeof(u->ctx_va[bus][devfn]));
		}
		err = vtd_invalidate_context_cache(u,
			VTD_CCMD_CIRG_DEVICE | VTD_CCMD_SID(sid)
			| VTD_CCMD_DID(VTD_DOMAIN_ID_PASSTHROUGH));
		if (err == 0)
			err = vtd_invalidate_iotlb(u, VTD_IOTLB_IIRG_GLOBAL);
		if (err != 0)
			goto out;
	}

	/* Install translated 2nd-level context entry matching dom->slpt.levels. */
	{
		uint8_t slpt_aw = dom->slpt.levels == 4
			? VTD_CTX_AW_48BIT : VTD_CTX_AW_39BIT;
		struct vtd_context_entry ce = vtd_encode_context_translated(
			dom->slpt.root_pa, dom->domain_id, slpt_aw);
		u->ctx_va[bus][devfn].hi = ce.hi;
		asm volatile("" ::: "memory");
		u->ctx_va[bus][devfn].lo = ce.lo;
		if (!u->caps.coherent) {
			vtd_clflush_range(&u->ctx_va[bus][devfn],
				sizeof(u->ctx_va[bus][devfn]));
		}
	}

	if (!u->translation_enabled)
		err = vtd_enable_unit_translation(u, dedicated);
	else {
		err = vtd_invalidate_context_cache(u,
			VTD_CCMD_CIRG_DEVICE | VTD_CCMD_SID(sid)
			| VTD_CCMD_DID(dom->domain_id));
		if (err == 0) {
			err = vtd_invalidate_iotlb(u,
				VTD_IOTLB_IIRG_DOMAIN | VTD_IOTLB_DID(dom->domain_id));
		}
	}
	if (err == 0) {
		u->attached_devices++;
		dom->attached_devices++;
		*uncertain = false;
	}

out:
	if (*uncertain)
		u->faulted = true;
	mutex_unlock(&sVtdLock);
	return err;
}


extern "C" int
nvmm_vtd_detach_device(struct nvmm_vtd_domain *dom, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func)
{
	if (dom == NULL)
		return EINVAL;
	if (dom->is_amdvi)
		return nvmm_amdvi_detach_device(dom->amdvi_dom, segment, bus, dev, func);

	mutex_lock(&sVtdLock);
	int unitIdx = vtd_find_drhd_for_device(&sDmarInfo, segment, bus, dev, func);
	if (unitIdx < 0 || !sUnits[unitIdx].present ||
	    sUnits[unitIdx].ctx_va[bus] == NULL) {
		mutex_unlock(&sVtdLock);
		return ENODEV;
	}

	struct vtd_unit *u = &sUnits[unitIdx];
	if (u->faulted || !u->translation_enabled) {
		mutex_unlock(&sVtdLock);
		return EIO;
	}
	vtd_log_unit_faults(u);
	uint8_t devfn = vtd_make_devfn(dev, func);
	uint16_t sid = vtd_make_bdf(bus, dev, func);

	/* Restore Pass-Through entry so host can reclaim device if desired */
	u->ctx_va[bus][devfn].lo = 0;
	u->ctx_va[bus][devfn].hi = 0;
	if (!u->caps.coherent)
		vtd_clflush_range(&u->ctx_va[bus][devfn], sizeof(u->ctx_va[bus][devfn]));
	int error = vtd_invalidate_context_cache(u,
		VTD_CCMD_CIRG_DEVICE | VTD_CCMD_SID(sid) | VTD_CCMD_DID(dom->domain_id));
	if (error == 0) {
		error = vtd_invalidate_iotlb(u,
			VTD_IOTLB_IIRG_DOMAIN | VTD_IOTLB_DID(dom->domain_id));
	}
	if (error != 0) {
		mutex_unlock(&sVtdLock);
		return error;
	}

	if (u->caps.passthrough) {
		struct vtd_context_entry pt = vtd_encode_context_passthrough(
			VTD_DOMAIN_ID_PASSTHROUGH, u->caps.aw_code);
		u->ctx_va[bus][devfn].hi = pt.hi;
		asm volatile("" ::: "memory");
		u->ctx_va[bus][devfn].lo = pt.lo;
		if (!u->caps.coherent)
			vtd_clflush_range(&u->ctx_va[bus][devfn],
				sizeof(u->ctx_va[bus][devfn]));
		error = vtd_invalidate_context_cache(u,
			VTD_CCMD_CIRG_DEVICE | VTD_CCMD_SID(sid)
			| VTD_CCMD_DID(VTD_DOMAIN_ID_PASSTHROUGH));
		if (error != 0) {
			mutex_unlock(&sVtdLock);
			return error;
		}
	}

	if (u->attached_devices > 0)
		u->attached_devices--;
	if (dom->attached_devices > 0)
		dom->attached_devices--;
	/*
	 * Do NOT disable VTD_GCMD_TE on dedicated (!ECAP.PT) DRHD units while
	 * detaching a device: keeping translation enabled with a cleared
	 * (non-present) context entry hardware-blocks any in-flight stray DMA
	 * until the next VM attaches or nvmm_vtd_fini() runs.
	 */
	mutex_unlock(&sVtdLock);
	return 0;
}
