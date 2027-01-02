/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Internal declarations shared between nvmm_vtd.cpp (DRHD hardware units)
 * and nvmm_vtd_domain.cpp (DMA domains and device attach/detach).
 */

#ifndef _NVMM_VTD_PRIV_H_
#define _NVMM_VTD_PRIV_H_

#include <lock.h>
#include <OS.h>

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
	bool faulted;
	uint16_t segment;
	uint8_t flags;
	phys_addr_t reg_pa;
	size_t reg_size;
	area_id reg_area;
	volatile uint8_t *regs;
	struct vtd_caps caps;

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

extern mutex gVtdLock;
extern bool gVtdAvailable;
extern bool gUseAmdvi;
extern struct vtd_dmar_info gDmarInfo;
extern struct vtd_unit gVtdUnits[VTD_DMAR_MAX_DRHD];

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

void vtd_clflush_range(void *va, size_t len);
void *vtd_pool_alloc_page(void *ctx, uint64_t *out_pa);
void *vtd_pool_pa_to_va(void *ctx, uint64_t pa);
void vtd_pool_free_page(void *ctx, void *va, uint64_t pa);
void vtd_pool_clflush(void *ctx, void *va, size_t len);
int vtd_invalidate_context_cache(struct vtd_unit *u, uint64_t gran, uint16_t did, uint16_t sid);
int vtd_invalidate_iotlb(struct vtd_unit *u, uint64_t gran, uint16_t did);
int vtd_ensure_bus_context_table(struct vtd_unit *u, uint8_t bus);
void vtd_log_unit_faults(struct vtd_unit *u, uint32_t unit_idx);
int vtd_enable_unit_translation(struct vtd_unit *u, uint32_t unit_idx);

#endif /* _NVMM_VTD_PRIV_H_ */
