/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure, testable Intel VT-d PA->VA hash map, 3/4-level Second-Level Page
 * Table (SLPT) allocator/mapper, and PCI passthrough BAR/MSI validation.
 */

#ifndef _NVMM_VTD_SLPT_H_
#define _NVMM_VTD_SLPT_H_

#include "nvmm_vtd_dmar.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Open-Addressing PA -> VA Hash Table with Knuth Backward-Shift Deletion     */
/* -------------------------------------------------------------------------- */

struct vtd_pa_slot {
	uint64_t pa;
	void *va;
	int64_t cookie;
};

static inline uint32_t
vtd_pa_hash(uint64_t pa, uint32_t cap)
{
	uint64_t k = pa >> VTD_PAGE_SHIFT;
	k ^= k >> 16;
	k *= 0x45d9f3bULL;
	k ^= k >> 16;
	return (uint32_t)k & (cap - 1U);
}

static inline bool
vtd_pa_table_insert(struct vtd_pa_slot *slots, uint32_t cap,
	uint64_t pa, void *va, int64_t cookie)
{
	if (slots == NULL || cap == 0 || va == NULL)
		return false;
	uint32_t mask = cap - 1U;
	uint32_t idx = vtd_pa_hash(pa, cap);
	for (uint32_t probes = 0; probes < cap; probes++) {
		if (slots[idx].va == NULL) {
			slots[idx].pa = pa;
			slots[idx].va = va;
			slots[idx].cookie = cookie;
			return true;
		}
		idx = (idx + 1U) & mask;
	}
	return false;
}

static inline void *
vtd_pa_table_lookup(const struct vtd_pa_slot *slots, uint32_t cap, uint64_t pa)
{
	if (slots == NULL || cap == 0)
		return NULL;
	uint32_t mask = cap - 1U;
	uint32_t idx = vtd_pa_hash(pa, cap);
	for (uint32_t probes = 0; probes < cap; probes++) {
		if (slots[idx].va == NULL)
			return NULL;
		if (slots[idx].pa == pa)
			return slots[idx].va;
		idx = (idx + 1U) & mask;
	}
	return NULL;
}

/*
 * Remove an entry by physical address using Knuth backward-shift deletion so
 * linear-probing chains for colliding entries remain intact.
 */
static inline bool
vtd_pa_table_remove(struct vtd_pa_slot *slots, uint32_t cap, uint64_t pa,
	int64_t *cookie_out)
{
	if (slots == NULL || cap == 0)
		return false;
	uint32_t mask = cap - 1U;
	uint32_t idx = vtd_pa_hash(pa, cap);
	uint32_t probes;

	for (probes = 0; probes < cap; probes++) {
		if (slots[idx].va == NULL)
			return false;
		if (slots[idx].pa == pa)
			break;
		idx = (idx + 1U) & mask;
	}
	if (probes == cap)
		return false;

	if (cookie_out != NULL)
		*cookie_out = slots[idx].cookie;

	uint32_t hole = idx;
	uint32_t cur = (hole + 1U) & mask;
	while (slots[cur].va != NULL) {
		uint32_t home = vtd_pa_hash(slots[cur].pa, cap);
		/*
		 * Move slots[cur] into hole iff hole lies cyclically between
		 * home and cur (inclusive of home, exclusive of cur).
		 */
		uint32_t dist_cur = (cur - home) & mask;
		uint32_t dist_hole = (hole - home) & mask;
		if (dist_hole < dist_cur) {
			slots[hole] = slots[cur];
			hole = cur;
		}
		cur = (cur + 1U) & mask;
	}

	slots[hole].pa = 0;
	slots[hole].va = NULL;
	slots[hole].cookie = -1;
	return true;
}

/* -------------------------------------------------------------------------- */
/* Pure 2nd-Level Page Table (SLPT) Engine (3-Level 39-bit / 4-Level 48-bit)  */
/* -------------------------------------------------------------------------- */

struct vtd_page_ops {
	/* Allocate one zeroed 4 KiB page; return VA and physical address. */
	void *(*alloc_page)(void *ctx, uint64_t *pa_out);
	void (*free_page)(void *ctx, void *va, uint64_t pa);
	/* Translate a page-table physical address back to a writable VA. */
	void *(*pa_to_va)(void *ctx, uint64_t pa);
	/* Flush cache line for non-coherent VT-d (ECAP.C == 0); may be NULL. */
	void (*clflush)(void *ctx, void *va, size_t len);
	void *ctx;
};

struct vtd_slpt {
	uint8_t levels;		/* 3 (39-bit) or 4 (48-bit) */
	bool snoop;		/* Set VTD_SL_SNP on leaf PTEs */
	uint64_t root_pa;
	uint64_t *root_va;
	uint64_t mapped_pages;
	uint64_t table_pages;
	struct vtd_page_ops ops;
};

static inline uint64_t
vtd_slpt_max_iova(uint8_t levels)
{
	if (levels == 4)
		return (1ULL << 48);
	if (levels == 3)
		return (1ULL << 39);
	return 0;
}

static inline void
vtd_slpt_flush_entry(const struct vtd_slpt *pt, void *entry)
{
	if (pt->ops.clflush != NULL)
		pt->ops.clflush(pt->ops.ctx, entry, sizeof(uint64_t));
}

static inline int
vtd_slpt_init(struct vtd_slpt *pt, uint8_t levels, bool snoop,
	const struct vtd_page_ops *ops)
{
	if (pt == NULL || ops == NULL || ops->alloc_page == NULL ||
	    ops->free_page == NULL || ops->pa_to_va == NULL)
		return -22;
	if (levels != 3 && levels != 4)
		return -22;

	memset(pt, 0, sizeof(*pt));
	pt->levels = levels;
	pt->snoop = snoop;
	pt->ops = *ops;

	pt->root_va = (uint64_t *)pt->ops.alloc_page(pt->ops.ctx, &pt->root_pa);
	if (pt->root_va == NULL)
		return -12;
	memset(pt->root_va, 0, VTD_PAGE_SIZE);
	if (pt->ops.clflush != NULL)
		pt->ops.clflush(pt->ops.ctx, pt->root_va, VTD_PAGE_SIZE);
	pt->table_pages = 1;
	return 0;
}

static inline void
vtd_slpt_free_subtree(struct vtd_slpt *pt, uint64_t *table_va,
	uint64_t table_pa, uint8_t level)
{
	if (level > 1) {
		uint32_t i;
		for (i = 0; i < VTD_PT_ENTRIES; i++) {
			uint64_t entry = table_va[i];
			if ((entry & (VTD_SL_READ | VTD_SL_WRITE)) == 0)
				continue;
			if ((entry & VTD_SL_SUPERPAGE) != 0)
				continue;
			uint64_t child_pa = entry & VTD_SL_ADDR_MASK;
			uint64_t *child_va = (uint64_t *)pt->ops.pa_to_va(
				pt->ops.ctx, child_pa);
			if (child_va != NULL)
				vtd_slpt_free_subtree(pt, child_va, child_pa,
					(uint8_t)(level - 1U));
		}
	}
	pt->ops.free_page(pt->ops.ctx, table_va, table_pa);
	if (pt->table_pages > 0)
		pt->table_pages--;
}

static inline void
vtd_slpt_destroy(struct vtd_slpt *pt)
{
	if (pt == NULL || pt->root_va == NULL)
		return;
	vtd_slpt_free_subtree(pt, pt->root_va, pt->root_pa, pt->levels);
	pt->root_va = NULL;
	pt->root_pa = 0;
	pt->mapped_pages = 0;
}

static inline int
vtd_slpt_map_page(struct vtd_slpt *pt, uint64_t iova, uint64_t hpa,
	bool read_ok, bool write_ok)
{
	uint64_t max_addr;
	uint64_t *table;
	uint8_t level;

	if (pt == NULL || pt->root_va == NULL)
		return -22;
	if ((iova & 0xFFFULL) != 0 || (hpa & 0xFFFULL) != 0
		|| (hpa & ~VTD_SL_ADDR_MASK) != 0)
		return -22;
	max_addr = vtd_slpt_max_iova(pt->levels);
	if (iova >= max_addr)
		return -22;
	if (!read_ok && !write_ok)
		return -22;

	table = pt->root_va;
	for (level = pt->levels; level > 1; level--) {
		uint32_t shift = VTD_PAGE_SHIFT + (uint32_t)(level - 1U) * 9U;
		uint32_t idx = (uint32_t)((iova >> shift) & 0x1FFULL);
		uint64_t entry = table[idx];
		if ((entry & (VTD_SL_READ | VTD_SL_WRITE)) == 0) {
			uint64_t child_pa = 0;
			void *child_va = pt->ops.alloc_page(pt->ops.ctx, &child_pa);
			if (child_va == NULL)
				return -12;
			memset(child_va, 0, VTD_PAGE_SIZE);
			if (pt->ops.clflush != NULL)
				pt->ops.clflush(pt->ops.ctx, child_va, VTD_PAGE_SIZE);
			table[idx] = (child_pa & VTD_SL_ADDR_MASK)
				| VTD_SL_READ | VTD_SL_WRITE;
			vtd_slpt_flush_entry(pt, &table[idx]);
			pt->table_pages++;
			table = (uint64_t *)child_va;
		} else {
			if ((entry & VTD_SL_SUPERPAGE) != 0)
				return -22;
			uint64_t child_pa = entry & VTD_SL_ADDR_MASK;
			table = (uint64_t *)pt->ops.pa_to_va(pt->ops.ctx, child_pa);
			if (table == NULL)
				return -14;
		}
	}

	uint32_t pt_idx = (uint32_t)((iova >> VTD_PAGE_SHIFT) & 0x1FFULL);
	bool was_present = (table[pt_idx] & (VTD_SL_READ | VTD_SL_WRITE)) != 0;
	if (was_present)
		return -17;
	uint64_t leaf = (hpa & VTD_SL_ADDR_MASK);
	if (read_ok)
		leaf |= VTD_SL_READ;
	if (write_ok)
		leaf |= VTD_SL_WRITE;
	if (pt->snoop)
		leaf |= VTD_SL_SNP;

	table[pt_idx] = leaf;
	vtd_slpt_flush_entry(pt, &table[pt_idx]);
	if (!was_present)
		pt->mapped_pages++;
	return 0;
}

static inline int
vtd_slpt_unmap_page(struct vtd_slpt *pt, uint64_t iova)
{
	uint64_t *table;
	uint8_t level;

	if (pt == NULL || pt->root_va == NULL || (iova & 0xFFFULL) != 0)
		return -22;
	if (iova >= vtd_slpt_max_iova(pt->levels))
		return -22;

	table = pt->root_va;
	for (level = pt->levels; level > 1; level--) {
		uint32_t shift = VTD_PAGE_SHIFT + (uint32_t)(level - 1U) * 9U;
		uint32_t idx = (uint32_t)((iova >> shift) & 0x1FFULL);
		uint64_t entry = table[idx];
		if ((entry & (VTD_SL_READ | VTD_SL_WRITE)) == 0)
			return -2;
		if ((entry & VTD_SL_SUPERPAGE) != 0)
			return -22;
		table = (uint64_t *)pt->ops.pa_to_va(pt->ops.ctx,
			entry & VTD_SL_ADDR_MASK);
		if (table == NULL)
			return -14;
	}

	uint32_t pt_idx = (uint32_t)((iova >> VTD_PAGE_SHIFT) & 0x1FFULL);
	if ((table[pt_idx] & (VTD_SL_READ | VTD_SL_WRITE)) == 0)
		return -2;

	table[pt_idx] = 0;
	vtd_slpt_flush_entry(pt, &table[pt_idx]);
	if (pt->mapped_pages > 0)
		pt->mapped_pages--;
	return 0;
}

static inline bool
vtd_slpt_lookup(const struct vtd_slpt *pt, uint64_t iova,
	uint64_t *hpa_out, uint64_t *flags_out)
{
	uint64_t *table;
	uint8_t level;

	if (pt == NULL || pt->root_va == NULL)
		return false;
	if (iova >= vtd_slpt_max_iova(pt->levels))
		return false;

	table = pt->root_va;
	for (level = pt->levels; level > 1; level--) {
		uint32_t shift = VTD_PAGE_SHIFT + (uint32_t)(level - 1U) * 9U;
		uint32_t idx = (uint32_t)((iova >> shift) & 0x1FFULL);
		uint64_t entry = table[idx];
		if ((entry & (VTD_SL_READ | VTD_SL_WRITE)) == 0)
			return false;
		table = (uint64_t *)pt->ops.pa_to_va(pt->ops.ctx,
			entry & VTD_SL_ADDR_MASK);
		if (table == NULL)
			return false;
	}

	uint32_t pt_idx = (uint32_t)((iova >> VTD_PAGE_SHIFT) & 0x1FFULL);
	uint64_t leaf = table[pt_idx];
	if ((leaf & (VTD_SL_READ | VTD_SL_WRITE)) == 0)
		return false;

	if (hpa_out != NULL)
		*hpa_out = (leaf & VTD_SL_ADDR_MASK) | (iova & 0xFFFULL);
	if (flags_out != NULL)
		*flags_out = leaf & 0xFFFULL;
	return true;
}

/* -------------------------------------------------------------------------- */
/* PCIe Passthrough BAR & Config Validation Helpers                           */
/* -------------------------------------------------------------------------- */

struct nvmm_pt_bar_desc {
	uint64_t hpa;
	uint64_t size;
	uint32_t flags;		/* bit 0=IO, bit 1=64-bit, bit 2=prefetchable */
	uint32_t reserved;
};

#define NVMM_PT_BAR_IO		(1U << 0)
#define NVMM_PT_BAR_64BIT	(1U << 1)
#define NVMM_PT_BAR_PREFETCH	(1U << 2)

/*
 * Validate that a requested physical MMIO mapping [hpa, hpa + size) falls
 * completely inside one of the attached device's MMIO BARs and is page-aligned.
 */
static inline bool
nvmm_pt_validate_bar_range(const struct nvmm_pt_bar_desc bars[6],
	uint64_t hpa, uint64_t size, bool *is_prefetch_out)
{
	uint32_t i;
	if (size == 0 || (hpa & 0xFFFULL) != 0 || (size & 0xFFFULL) != 0)
		return false;
	if (hpa + size < hpa)
		return false;

	for (i = 0; i < 6; i++) {
		if (bars[i].size == 0 || (bars[i].flags & NVMM_PT_BAR_IO) != 0)
			continue;
		if (bars[i].hpa + bars[i].size < bars[i].hpa)
			continue;
		if (hpa >= bars[i].hpa &&
		    (hpa - bars[i].hpa) <= bars[i].size &&
		    size <= bars[i].size - (hpa - bars[i].hpa)) {
			if (is_prefetch_out != NULL)
				*is_prefetch_out = (bars[i].flags & NVMM_PT_BAR_PREFETCH) != 0;
			return true;
		}
	}
	return false;
}

/* Overflow-safe half-open range overlap check for [a_start, a_start + a_size)
 * vs [b_start, b_start + b_size). Returns true on overlap or overflow. */
static inline bool
nvmm_pt_ranges_overlap(uint64_t a_start, uint64_t a_size,
	uint64_t b_start, uint64_t b_size)
{
	if (a_size == 0 || b_size == 0)
		return false;
	if (a_start + a_size < a_start || b_start + b_size < b_start)
		return true;
	return a_start < (b_start + b_size) && (a_start + a_size) > b_start;
}

/*
 * Strict allow-list for direct PCI config writes via NVMM_IOC_PCI_CONFIG.
 * Only the 16-bit PCI Command register (offset 0x04) may be written, and its
 * value is further sanitized by nvmm_pt_sanitize_pci_command(). All BARs,
 * ROM BARs, and PCI/PCIe/MSI/MSI-X/PM capabilities are blocked so a caller
 * cannot program physical MSI vectors or corrupt host bus routing.
 */
static inline bool
nvmm_pt_config_write_allowed(uint16_t offset, uint8_t size)
{
	return (offset == 0x04U && size == 2U);
}

/*
 * Sanitize writes to the physical PCI Command register: allow toggling only
 * Memory Space Enable (bit 1) and Bus Master Enable (bit 2), preserve other
 * host-managed bits, keep I/O Space disabled (bit 0 = 0), and force legacy
 * INTx Disable (bit 10 = 1) so shared host IRQ lines cannot storm.
 */
static inline uint16_t
nvmm_pt_sanitize_pci_command(uint16_t current_cmd, uint16_t requested_cmd)
{
	const uint16_t kAllowedBits = (uint16_t)(0x0002U | 0x0004U);
	const uint16_t kIoEnable = 0x0001U;
	const uint16_t kIntxDisable = 0x0400U;
	uint16_t out = (uint16_t)(current_cmd & ~kAllowedBits);
	out |= (uint16_t)(requested_cmd & kAllowedBits);
	out &= (uint16_t)~kIoEnable;
	out |= kIntxDisable;
	return out;
}

/* Validate an x86 LAPIC MSI target address (0xFEE00000..0xFEEFFFFC). */
static inline bool
nvmm_pt_msi_addr_valid(uint64_t addr)
{
	return ((addr & ~0xFFFFFULL) == 0xFEE00000ULL) && ((addr & 0x3ULL) == 0);
}

#ifdef __cplusplus
}
#endif

#endif /* _NVMM_VTD_SLPT_H_ */
