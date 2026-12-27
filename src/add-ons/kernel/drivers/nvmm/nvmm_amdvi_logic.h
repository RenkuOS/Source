/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure, testable AMD-Vi (AMD I/O Virtualization Technology / IOMMU Rev 3.09)
 * specification logic:
 *   - ACPI IVRS table parser (IVHD 0x10 / 0x11 / 0x40 with deduplication,
 *     device entries ALL/SELECT/START..END/ALIAS, and IVMD 0x20..0x22)
 *   - 256-bit Device Table Entry (DTE) encoding/decoding (Pass-Through &
 *     4-level 48-bit Translated)
 *   - 4-level (48-bit) AMD-Vi I/O Page Table (IOPT) GPA -> HPA mapping,
 *     lookup, unmapping, and page-table reclamation
 *   - 128-bit Command Buffer command encoding (COMPLETION_WAIT,
 *     INVALIDATE_DEVTAB_ENTRY, INVALIDATE_IOMMU_PAGES, INVALIDATE_IOMMU_ALL)
 *   - 128-bit Event Log entry decoding
 */

#ifndef _NVMM_AMDVI_LOGIC_H_
#define _NVMM_AMDVI_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* AMD-Vi MMIO Register Offsets & Bit Definitions (AMD IOMMU Spec Rev 3.09)   */
/* -------------------------------------------------------------------------- */

#define AMDVI_REG_DEVTAB_BASE		0x0000U	/* 64-bit Device Table Base */
#define AMDVI_REG_CMDBUF_BASE		0x0008U	/* 64-bit Command Buffer Base */
#define AMDVI_REG_EVTLOG_BASE		0x0010U	/* 64-bit Event Log Base */
#define AMDVI_REG_CONTROL		0x0018U	/* 64-bit IOMMU Control */
#define AMDVI_REG_EXCL_BASE		0x0020U	/* 64-bit Exclusion Base */
#define AMDVI_REG_EXCL_LIMIT		0x0028U	/* 64-bit Exclusion Limit */
#define AMDVI_REG_EFR			0x0030U	/* 64-bit Extended Feature */
#define AMDVI_REG_CMDBUF_HEAD		0x2000U	/* 64-bit Command Buffer Head */
#define AMDVI_REG_CMDBUF_TAIL		0x2008U	/* 64-bit Command Buffer Tail */
#define AMDVI_REG_EVTLOG_HEAD		0x2010U	/* 64-bit Event Log Head */
#define AMDVI_REG_EVTLOG_TAIL		0x2018U	/* 64-bit Event Log Tail */
#define AMDVI_REG_STATUS		0x2020U	/* 64-bit IOMMU Status */

#define AMDVI_MMIO_SIZE			0x4000U	/* 16 KiB standard MMIO window */

/* Control Register (0x0018) bits */
#define AMDVI_CTRL_IOMMU_EN		(1ULL << 0)
#define AMDVI_CTRL_HT_TUN_EN		(1ULL << 1)
#define AMDVI_CTRL_EVT_LOG_EN		(1ULL << 2)
#define AMDVI_CTRL_EVT_INT_EN		(1ULL << 3)
#define AMDVI_CTRL_COMWAIT_INT_EN	(1ULL << 4)
#define AMDVI_CTRL_CMD_BUF_EN		(1ULL << 12)
#define AMDVI_CTRL_COHERENT		(1ULL << 16)

/* Exclusion Base Register (0x0020) bits */
#define AMDVI_EXCL_BASE_EN		(1ULL << 0)
#define AMDVI_EXCL_BASE_ALLOW		(1ULL << 1)

/* IVHD header flags (byte 1) */
#define AMDVI_IVHD_FLAG_COHERENT	(1U << 5)

/* Status Register (0x2020) bits */
#define AMDVI_STS_EVT_OVERFLOW		(1ULL << 0)
#define AMDVI_STS_EVT_LOG_INT		(1ULL << 1)
#define AMDVI_STS_COMWAIT_INT		(1ULL << 2)
#define AMDVI_STS_EVT_LOG_RUN		(1ULL << 3)
#define AMDVI_STS_CMD_BUF_RUN		(1ULL << 4)

/* Extended Feature Register (0x0030) bits */
#define AMDVI_EFR_HATS_SHIFT		10U
#define AMDVI_EFR_HATS_MASK		(3ULL << AMDVI_EFR_HATS_SHIFT)
#define AMDVI_EFR_GATS_SHIFT		12U
#define AMDVI_EFR_GATS_MASK		(3ULL << AMDVI_EFR_GATS_SHIFT)
#define AMDVI_EFR_IASUP			(1ULL << 6)
#define AMDVI_EFR_NXSUP			(1ULL << 9)

/* Base register sizing helpers */
#define AMDVI_DEVTAB_ENTRIES		65536U	/* Full 16-bit PCI DeviceID space */
#define AMDVI_DEVTAB_ENTRY_SIZE		32U	/* 256-bit DTE */
#define AMDVI_DEVTAB_BYTES		(AMDVI_DEVTAB_ENTRIES * AMDVI_DEVTAB_ENTRY_SIZE)
#define AMDVI_DEVTAB_SIZE_FIELD		((AMDVI_DEVTAB_BYTES / 4096U) - 1U) /* 511 */

/* 256 entries x 16 bytes = 4096 bytes (1 contiguous 4 KiB page), len code 8 */
#define AMDVI_RING_LEN_CODE		8U
#define AMDVI_RING_ENTRIES		256U
#define AMDVI_RING_BYTES		(AMDVI_RING_ENTRIES * 16U)
#define AMDVI_RING_MASK			(AMDVI_RING_BYTES - 1U)

/* 256-bit Device Table Entry (DTE) bits */
#define AMDVI_DTE0_V			(1ULL << 0)	/* Entry Valid */
#define AMDVI_DTE0_TV			(1ULL << 1)	/* Translation Valid */
#define AMDVI_DTE0_MODE_SHIFT		9U
#define AMDVI_DTE0_MODE_MASK		(7ULL << AMDVI_DTE0_MODE_SHIFT)
#define AMDVI_DTE0_MODE_PASSTHROUGH	(0ULL << AMDVI_DTE0_MODE_SHIFT)
#define AMDVI_DTE0_MODE_4LEVEL		(4ULL << AMDVI_DTE0_MODE_SHIFT)
#define AMDVI_DTE0_PTROOT_MASK		0x000FFFFFFFFFF000ULL
#define AMDVI_DTE0_IR			(1ULL << 61)	/* Host I/O Read */
#define AMDVI_DTE0_IW			(1ULL << 62)	/* Host I/O Write */

#define AMDVI_DTE1_DOMID_MASK		0xFFFFULL
/* Pass-through legacy bus/interrupt control bits in q[1] (bits 127:64) */
#define AMDVI_DTE1_IOCTL_PASSTHROUGH	(1ULL << 35)	/* bits 100:99 = 01b */
#define AMDVI_DTE1_SYSMGT_ALL		(3ULL << 40)	/* bits 105:104 = 11b */
#define AMDVI_DTE1_INIT_PASS		(1ULL << 56)	/* bit 120 */
#define AMDVI_DTE1_EINT_PASS		(1ULL << 57)	/* bit 121 */
#define AMDVI_DTE1_NMI_PASS		(1ULL << 58)	/* bit 122 */
#define AMDVI_DTE1_LINT0_PASS		(1ULL << 62)	/* bit 126 */
#define AMDVI_DTE1_LINT1_PASS		(1ULL << 63)	/* bit 127 */

/* 4-level AMD-Vi I/O Page Table Entry (IOPT) bits */
#define AMDVI_PTE_PR			(1ULL << 0)	/* Present */
#define AMDVI_PTE_NEXT_SHIFT		9U
#define AMDVI_PTE_NEXT_MASK		(7ULL << AMDVI_PTE_NEXT_SHIFT)
#define AMDVI_PTE_ADDR_MASK		0x000FFFFFFFFFF000ULL
#define AMDVI_PTE_FC			(1ULL << 60)	/* Force Coherent */
#define AMDVI_PTE_IR			(1ULL << 61)	/* Read Permission */
#define AMDVI_PTE_IW			(1ULL << 62)	/* Write Permission */

#define AMDVI_PAGE_SIZE			4096ULL
#define AMDVI_PAGE_SHIFT		12U
#define AMDVI_PT_ENTRIES		512U

/* Reserved Domain IDs (aligned with VT-d policy) */
#define AMDVI_DOMAIN_ID_PASSTHROUGH	1U
#define AMDVI_DOMAIN_ID_FIRST_VM	2U
#define AMDVI_MAX_DOMAINS		65536U

/* Command Buffer opcodes (bits 63:60 of q[0]) */
#define AMDVI_CMD_COMPLETION_WAIT	0x01U
#define AMDVI_CMD_INV_DEVTAB_ENTRY	0x02U
#define AMDVI_CMD_INV_IOMMU_PAGES	0x03U
#define AMDVI_CMD_INV_IOMMU_ALL		0x08U

/* Event Log codes (bits 63:60 of q[0]) */
#define AMDVI_EVT_ILLEGAL_DTE		0x01U
#define AMDVI_EVT_IO_PAGE_FAULT		0x02U
#define AMDVI_EVT_DEVTAB_HW_ERROR	0x03U
#define AMDVI_EVT_PAGETAB_HW_ERROR	0x04U
#define AMDVI_EVT_ILLEGAL_CMD_ERROR	0x05U
#define AMDVI_EVT_CMD_HW_ERROR		0x06U
#define AMDVI_EVT_IOTLB_INV_TIMEOUT	0x07U
#define AMDVI_EVT_INVALID_DEV_REQ	0x08U

/* ACPI IVRS constants */
#define AMDVI_IVRS_HDR_SIZE		48U
#define AMDVI_IVRS_TYPE_IVHD_10		0x10U
#define AMDVI_IVRS_TYPE_IVHD_11		0x11U
#define AMDVI_IVRS_TYPE_IVHD_40		0x40U
#define AMDVI_IVRS_TYPE_IVMD_ALL	0x20U
#define AMDVI_IVRS_TYPE_IVMD_SPEC	0x21U
#define AMDVI_IVRS_TYPE_IVMD_RANGE	0x22U

#define AMDVI_IVHD_DE_PAD4		0U
#define AMDVI_IVHD_DE_ALL		1U
#define AMDVI_IVHD_DE_SELECT		2U
#define AMDVI_IVHD_DE_START		3U
#define AMDVI_IVHD_DE_END		4U
#define AMDVI_IVHD_DE_PAD8		64U
#define AMDVI_IVHD_DE_ALIAS_SELECT	66U
#define AMDVI_IVHD_DE_ALIAS_START	67U
#define AMDVI_IVHD_DE_EXT_SELECT	70U
#define AMDVI_IVHD_DE_EXT_START		71U
#define AMDVI_IVHD_DE_SPECIAL		72U
#define AMDVI_IVHD_DE_HID		240U

#define AMDVI_IVRS_MAX_IVHD		8U
#define AMDVI_IVRS_MAX_RANGES		64U
#define AMDVI_IVRS_MAX_IVMD		16U

/* -------------------------------------------------------------------------- */
/* Structures                                                                 */
/* -------------------------------------------------------------------------- */

struct amdvi_dte {
	uint64_t q[4];
};

struct amdvi_cmd {
	uint64_t q[2];
};

struct amdvi_event {
	uint64_t q[2];
};

struct amdvi_event_decoded {
	uint8_t code;
	uint16_t devid;
	uint16_t domain_id;
	uint16_t flags;
	bool is_write;
	bool is_present;
	bool is_interrupt;
	uint64_t address;
};

struct amdvi_dev_range {
	uint16_t start_devid;
	uint16_t end_devid;
	uint16_t alias_devid;
	bool has_alias;
};

struct amdvi_ivhd_unit {
	uint8_t ivhd_type;		/* 0x10, 0x11, or 0x40 */
	uint8_t flags;
	uint16_t iommu_devid;
	uint16_t cap_offset;
	uint16_t segment;
	uint16_t info;
	uint64_t mmio_base;
	uint64_t efr_image;
	bool covers_all;
	uint32_t range_count;
	struct amdvi_dev_range ranges[AMDVI_IVRS_MAX_RANGES];
};

struct amdvi_ivmd_region {
	uint8_t type;			/* 0x20, 0x21, or 0x22 */
	uint8_t flags;
	uint16_t segment;
	uint16_t start_devid;
	uint16_t end_devid;
	uint64_t base;
	uint64_t length;
};

struct amdvi_ivrs_info {
	uint8_t pa_size;		/* Physical address width in bits (e.g. 48) */
	uint8_t va_size;		/* Virtual address width in bits (e.g. 48) */
	bool ats_reserved;
	uint32_t ivhd_count;
	struct amdvi_ivhd_unit ivhds[AMDVI_IVRS_MAX_IVHD];
	uint32_t ivmd_count;
	struct amdvi_ivmd_region ivmds[AMDVI_IVRS_MAX_IVMD];
};

struct amdvi_page_ops {
	int (*alloc_page)(void *ctx, uint64_t *pa_out, void **va_out);
	void (*free_page)(void *ctx, uint64_t pa, void *va);
	void *(*pa_to_va)(void *ctx, uint64_t pa);
	void (*clflush)(void *ctx, void *va, size_t len);
	void *ctx;
};

struct amdvi_iopt {
	uint64_t root_pa;
	uint64_t mapped_pages;
	uint64_t table_pages;
	bool force_coherent;
	struct amdvi_page_ops ops;
};

/* -------------------------------------------------------------------------- */
/* Endian-Safe Unaligned Readers & DeviceID Helpers                           */
/* -------------------------------------------------------------------------- */

static inline uint16_t
amdvi_rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t
amdvi_rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
		| ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
amdvi_rd64(const uint8_t *p)
{
	return (uint64_t)amdvi_rd32(p) | ((uint64_t)amdvi_rd32(p + 4) << 32);
}

static inline uint16_t
amdvi_make_devid(uint8_t bus, uint8_t dev, uint8_t func)
{
	return (uint16_t)(((uint16_t)bus << 8) | (((uint16_t)dev & 0x1FU) << 3)
		| ((uint16_t)func & 0x07U));
}

static inline int
amdvi_ivhd_priority(uint8_t type)
{
	if (type == AMDVI_IVRS_TYPE_IVHD_40)
		return 3;
	if (type == AMDVI_IVRS_TYPE_IVHD_11)
		return 2;
	if (type == AMDVI_IVRS_TYPE_IVHD_10)
		return 1;
	return 0;
}

/* -------------------------------------------------------------------------- */
/* ACPI IVRS Table Parser                                                     */
/* -------------------------------------------------------------------------- */

static inline int
amdvi_parse_ivhd_devices(const uint8_t *buf, size_t len,
	struct amdvi_ivhd_unit *unit)
{
	size_t off = 0;
	bool in_range = false;
	uint16_t range_start = 0;
	uint16_t range_alias = 0;
	bool range_has_alias = false;

	while (off < len) {
		if (off + 4U > len)
			return -1;
		uint8_t dtype = buf[off];
		uint16_t devid = amdvi_rd16(buf + off + 1);
		size_t elen = 0;

		if (dtype == AMDVI_IVHD_DE_HID) {
			if (off + 22U > len)
				return -1;
			uint8_t uid_len = buf[off + 21];
			elen = 22U + (size_t)uid_len;
		} else {
			elen = (size_t)4U << ((dtype >> 6) & 3U);
		}
		if (elen < 4U || off + elen > len)
			return -1;

		switch (dtype) {
			case AMDVI_IVHD_DE_ALL:
				unit->covers_all = true;
				break;
			case AMDVI_IVHD_DE_SELECT:
			case AMDVI_IVHD_DE_EXT_SELECT:
				if (unit->range_count >= AMDVI_IVRS_MAX_RANGES)
					return -1;
				{
					struct amdvi_dev_range *r = &unit->ranges[unit->range_count++];
					r->start_devid = devid;
					r->end_devid = devid;
					r->alias_devid = devid;
					r->has_alias = false;
				}
				break;
			case AMDVI_IVHD_DE_ALIAS_SELECT:
				if (elen < 8U || unit->range_count >= AMDVI_IVRS_MAX_RANGES)
					return -1;
				{
					struct amdvi_dev_range *r = &unit->ranges[unit->range_count++];
					r->start_devid = devid;
					r->end_devid = devid;
					r->alias_devid = amdvi_rd16(buf + off + 5);
					r->has_alias = true;
				}
				break;
			case AMDVI_IVHD_DE_START:
			case AMDVI_IVHD_DE_EXT_START:
				in_range = true;
				range_start = devid;
				range_alias = devid;
				range_has_alias = false;
				break;
			case AMDVI_IVHD_DE_ALIAS_START:
				if (elen < 8U)
					return -1;
				in_range = true;
				range_start = devid;
				range_alias = amdvi_rd16(buf + off + 5);
				range_has_alias = true;
				break;
			case AMDVI_IVHD_DE_END:
				if (!in_range || devid < range_start)
					return -1;
				if (unit->range_count >= AMDVI_IVRS_MAX_RANGES)
					return -1;
				{
					struct amdvi_dev_range *r = &unit->ranges[unit->range_count++];
					r->start_devid = range_start;
					r->end_devid = devid;
					r->alias_devid = range_alias;
					r->has_alias = range_has_alias;
				}
				in_range = false;
				break;
			default:
				/* PAD4, PAD8, SPECIAL (IOAPIC/HPET), HID: skip */
				break;
		}
		off += elen;
	}

	return in_range ? -1 : 0;
}

static inline int
amdvi_parse_ivrs(const void *table, size_t len, struct amdvi_ivrs_info *out)
{
	if (table == NULL || out == NULL || len < AMDVI_IVRS_HDR_SIZE)
		return -1;

	memset(out, 0, sizeof(*out));
	const uint8_t *b = (const uint8_t *)table;
	if (memcmp(b, "IVRS", 4) != 0)
		return -1;

	uint32_t tbl_len = amdvi_rd32(b + 4);
	if (tbl_len < AMDVI_IVRS_HDR_SIZE || tbl_len > len)
		return -1;

	uint8_t csum = 0;
	for (uint32_t i = 0; i < tbl_len; i++)
		csum = (uint8_t)(csum + b[i]);
	if (csum != 0)
		return -1;

	uint32_t ivinfo = amdvi_rd32(b + 36);
	out->pa_size = (uint8_t)((ivinfo >> 8) & 0x7FU);
	out->va_size = (uint8_t)((ivinfo >> 15) & 0x7FU);
	out->ats_reserved = ((ivinfo & 0x00400000U) != 0);

	size_t off = AMDVI_IVRS_HDR_SIZE;
	while (off + 6U <= tbl_len) {
		uint8_t stype = b[off];
		uint8_t sflags = b[off + 1];
		uint16_t slen = amdvi_rd16(b + off + 2);
		uint16_t sdevid = amdvi_rd16(b + off + 4);
		if (slen < 6U || off + slen > tbl_len)
			return -1;

		if (stype == AMDVI_IVRS_TYPE_IVHD_10 ||
		    stype == AMDVI_IVRS_TYPE_IVHD_11 ||
		    stype == AMDVI_IVRS_TYPE_IVHD_40) {
			size_t hdr_size = (stype == AMDVI_IVRS_TYPE_IVHD_10) ? 24U : 40U;
			if (slen < hdr_size)
				return -1;

			uint16_t cap_off = amdvi_rd16(b + off + 6);
			uint64_t mmio_base = amdvi_rd64(b + off + 8);
			uint16_t segment = amdvi_rd16(b + off + 16);
			uint16_t info = amdvi_rd16(b + off + 18);
			uint64_t efr_img = (stype == AMDVI_IVRS_TYPE_IVHD_10)
				? (uint64_t)amdvi_rd32(b + off + 20)
				: amdvi_rd64(b + off + 24);

			if (mmio_base == 0 || (mmio_base & 0x3FFFULL) != 0)
				return -1;

			/* Deduplicate IVHD entries for same (segment, mmio_base),
			 * preferring higher-revision IVHD (0x40 > 0x11 > 0x10). */
			int slot = -1;
			for (uint32_t i = 0; i < out->ivhd_count; i++) {
				if (out->ivhds[i].segment == segment &&
				    out->ivhds[i].mmio_base == mmio_base) {
					slot = (int)i;
					break;
				}
			}

			bool should_populate = false;
			if (slot >= 0) {
				if (amdvi_ivhd_priority(stype) >
				    amdvi_ivhd_priority(out->ivhds[slot].ivhd_type)) {
					should_populate = true;
				}
			} else {
				if (out->ivhd_count >= AMDVI_IVRS_MAX_IVHD)
					return -1;
				slot = (int)out->ivhd_count++;
				should_populate = true;
			}

			if (should_populate && slot >= 0) {
				struct amdvi_ivhd_unit *u = &out->ivhds[slot];
				memset(u, 0, sizeof(*u));
				u->ivhd_type = stype;
				u->flags = sflags;
				u->iommu_devid = sdevid;
				u->cap_offset = cap_off;
				u->segment = segment;
				u->info = info;
				u->mmio_base = mmio_base;
				u->efr_image = efr_img;

				if (amdvi_parse_ivhd_devices(b + off + hdr_size,
					slen - hdr_size, u) != 0)
					return -1;
			}
		} else if (stype == AMDVI_IVRS_TYPE_IVMD_ALL ||
		    stype == AMDVI_IVRS_TYPE_IVMD_SPEC ||
		    stype == AMDVI_IVRS_TYPE_IVMD_RANGE ||
		    stype == 0x23U) {
			if (slen < 32U)
				return -1;
			if (out->ivmd_count >= AMDVI_IVRS_MAX_IVMD)
				return -1;
			struct amdvi_ivmd_region *m = &out->ivmds[out->ivmd_count++];
			/* Fail closed on IVMD_IOMMU (0x23) by treating as IVMD_ALL. */
			m->type = (stype == 0x23U) ? AMDVI_IVRS_TYPE_IVMD_ALL : stype;
			m->flags = sflags;
			m->segment = amdvi_rd16(b + off + 8);
			m->start_devid = sdevid;
			m->end_devid = (stype == AMDVI_IVRS_TYPE_IVMD_RANGE)
				? amdvi_rd16(b + off + 6) : sdevid;
			m->base = amdvi_rd64(b + off + 16);
			m->length = amdvi_rd64(b + off + 24);
			if (stype == AMDVI_IVRS_TYPE_IVMD_RANGE
				&& m->end_devid < m->start_devid) {
				return -1;
			}
			if (m->base + m->length < m->base)
				return -1;
		}

		off += slen;
	}

	return (out->ivhd_count > 0) ? 0 : -1;
}

static inline int
amdvi_find_ivhd_for_device(const struct amdvi_ivrs_info *info,
	uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func,
	uint16_t *effective_devid_out)
{
	if (info == NULL)
		return -1;

	uint16_t devid = amdvi_make_devid(bus, dev, func);
	int fallback_all = -1;

	for (uint32_t i = 0; i < info->ivhd_count; i++) {
		const struct amdvi_ivhd_unit *u = &info->ivhds[i];
		if (u->segment != segment)
			continue;

		for (uint32_t r = 0; r < u->range_count; r++) {
			if (devid >= u->ranges[r].start_devid &&
			    devid <= u->ranges[r].end_devid) {
				if (effective_devid_out != NULL) {
					*effective_devid_out = u->ranges[r].has_alias
						? u->ranges[r].alias_devid : devid;
				}
				return (int)i;
			}
		}

		if (u->covers_all && fallback_all < 0)
			fallback_all = (int)i;
	}

	if (fallback_all >= 0 && effective_devid_out != NULL)
		*effective_devid_out = devid;
	return fallback_all;
}

static inline bool
amdvi_device_has_ivmd_seg(const struct amdvi_ivrs_info *info,
	uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func)
{
	if (info == NULL)
		return false;

	uint16_t devid = amdvi_make_devid(bus, dev, func);
	for (uint32_t i = 0; i < info->ivmd_count; i++) {
		const struct amdvi_ivmd_region *m = &info->ivmds[i];
		if (m->length == 0 || m->segment != segment)
			continue;
		if (m->type == AMDVI_IVRS_TYPE_IVMD_ALL)
			return true;
		if (m->type == AMDVI_IVRS_TYPE_IVMD_SPEC && devid == m->start_devid)
			return true;
		if (m->type == AMDVI_IVRS_TYPE_IVMD_RANGE &&
		    devid >= m->start_devid && devid <= m->end_devid)
			return true;
	}
	return false;
}

static inline bool
amdvi_device_has_ivmd(const struct amdvi_ivrs_info *info,
	uint8_t bus, uint8_t dev, uint8_t func)
{
	return amdvi_device_has_ivmd_seg(info, 0, bus, dev, func);
}


/* IVRS may route this BDF through an alias requester ID. Check both. */
static inline bool
amdvi_requester_has_ivmd_seg(const struct amdvi_ivrs_info *info,
	uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func,
	uint16_t effective_devid)
{
	return amdvi_device_has_ivmd_seg(info, segment, bus, dev, func)
		|| amdvi_device_has_ivmd_seg(info, segment, (uint8_t)(effective_devid >> 8),
			(uint8_t)((effective_devid >> 3) & 31U),
			(uint8_t)(effective_devid & 7U));
}

static inline bool
amdvi_requester_has_ivmd(const struct amdvi_ivrs_info *info, uint8_t bus,
	uint8_t dev, uint8_t func, uint16_t effective_devid)
{
	return amdvi_requester_has_ivmd_seg(info, 0, bus, dev, func,
		effective_devid);
}

/*
 * Check whether an aliased requester ID (eff_devid != orig_devid) is shared
 * with any other PCI DeviceID in the IVRS table (e.g. ALIAS_START..END
 * covering multiple functions, or multiple ALIAS entries targeting the same
 * eff_devid). Modifying a shared alias DTE would hijack sibling host DMA.
 */
static inline bool
amdvi_alias_is_shared(const struct amdvi_ivrs_info *info, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func, uint16_t eff_devid)
{
	if (info == NULL)
		return true;
	uint16_t orig_devid = amdvi_make_devid(bus, dev, func);
	if (eff_devid == orig_devid)
		return false;

	for (uint32_t i = 0; i < info->ivhd_count; i++) {
		const struct amdvi_ivhd_unit *u = &info->ivhds[i];
		if (u->segment != segment)
			continue;
		for (uint32_t r = 0; r < u->range_count; r++) {
			const struct amdvi_dev_range *dr = &u->ranges[r];
			if (dr->has_alias && dr->alias_devid == eff_devid) {
				if (dr->start_devid != orig_devid
					|| dr->end_devid != orig_devid) {
					return true;
				}
			}
			if (!dr->has_alias && eff_devid >= dr->start_devid
				&& eff_devid <= dr->end_devid) {
				return true;
			}
		}
	}
	return false;
}

/* -------------------------------------------------------------------------- */
/* 256-bit Device Table Entry (DTE) Encoding / Decoding                       */
/* -------------------------------------------------------------------------- */

static inline struct amdvi_dte
amdvi_encode_dte_passthrough(uint16_t domain_id)
{
	struct amdvi_dte dte;
	memset(&dte, 0, sizeof(dte));
	dte.q[0] = AMDVI_DTE0_V | AMDVI_DTE0_TV | AMDVI_DTE0_MODE_PASSTHROUGH
		| AMDVI_DTE0_IR | AMDVI_DTE0_IW;
	dte.q[1] = ((uint64_t)domain_id & AMDVI_DTE1_DOMID_MASK)
		| AMDVI_DTE1_IOCTL_PASSTHROUGH | AMDVI_DTE1_SYSMGT_ALL
		| AMDVI_DTE1_INIT_PASS | AMDVI_DTE1_EINT_PASS
		| AMDVI_DTE1_NMI_PASS | AMDVI_DTE1_LINT0_PASS
		| AMDVI_DTE1_LINT1_PASS;
	return dte;
}

static inline struct amdvi_dte
amdvi_encode_dte_translated(uint64_t pt_root_pa, uint16_t domain_id)
{
	struct amdvi_dte dte;
	memset(&dte, 0, sizeof(dte));
	dte.q[0] = AMDVI_DTE0_V | AMDVI_DTE0_TV | AMDVI_DTE0_MODE_4LEVEL
		| (pt_root_pa & AMDVI_DTE0_PTROOT_MASK)
		| AMDVI_DTE0_IR | AMDVI_DTE0_IW;
	dte.q[1] = ((uint64_t)domain_id & AMDVI_DTE1_DOMID_MASK);
	return dte;
}

static inline bool
amdvi_dte_is_translated(const struct amdvi_dte *dte)
{
	if (dte == NULL)
		return false;
	if ((dte->q[0] & (AMDVI_DTE0_V | AMDVI_DTE0_TV)) !=
	    (AMDVI_DTE0_V | AMDVI_DTE0_TV))
		return false;
	return ((dte->q[0] & AMDVI_DTE0_MODE_MASK) != AMDVI_DTE0_MODE_PASSTHROUGH);
}

static inline uint16_t
amdvi_dte_domain_id(const struct amdvi_dte *dte)
{
	return (dte != NULL) ? (uint16_t)(dte->q[1] & AMDVI_DTE1_DOMID_MASK) : 0U;
}

/* -------------------------------------------------------------------------- */
/* 4-Level (48-bit) AMD-Vi I/O Page Table (IOPT)                              */
/* -------------------------------------------------------------------------- */

static inline uint64_t
amdvi_iopt_max_gpa(void)
{
	return (1ULL << 48);
}

static inline uint32_t
amdvi_iopt_level_index(uint64_t gpa, uint8_t level)
{
	/* level: 4=PML4 (bits 47:39), 3=PDPT (38:30), 2=PD (29:21), 1=PT (20:12) */
	return (uint32_t)((gpa >> (12U + (uint32_t)(level - 1U) * 9U)) & 0x1FFU);
}

static inline void
amdvi_iopt_flush_pte(const struct amdvi_iopt *pt, uint64_t *pte)
{
	if (pt->ops.clflush != NULL)
		pt->ops.clflush(pt->ops.ctx, pte, sizeof(*pte));
}

static inline int
amdvi_iopt_init(struct amdvi_iopt *pt, bool force_coherent,
	const struct amdvi_page_ops *ops)
{
	if (pt == NULL || ops == NULL || ops->alloc_page == NULL ||
	    ops->free_page == NULL || ops->pa_to_va == NULL)
		return -22;

	memset(pt, 0, sizeof(*pt));
	pt->force_coherent = force_coherent;
	pt->ops = *ops;

	uint64_t pa = 0;
	void *va = NULL;
	if (pt->ops.alloc_page(pt->ops.ctx, &pa, &va) != 0)
		return -12;
	if ((pa & 0xFFFULL) != 0 || va == NULL) {
		pt->ops.free_page(pt->ops.ctx, pa, va);
		return -22;
	}
	memset(va, 0, AMDVI_PAGE_SIZE);
	if (pt->ops.clflush != NULL)
		pt->ops.clflush(pt->ops.ctx, va, AMDVI_PAGE_SIZE);

	pt->root_pa = pa;
	pt->table_pages = 1;
	return 0;
}

static inline void
amdvi_iopt_free_recursive(struct amdvi_iopt *pt, uint64_t table_pa,
	uint8_t level)
{
	uint64_t *tbl = (uint64_t *)pt->ops.pa_to_va(pt->ops.ctx, table_pa);
	if (tbl == NULL)
		return;

	if (level > 1U) {
		for (uint32_t i = 0; i < AMDVI_PT_ENTRIES; i++) {
			uint64_t e = tbl[i];
			if ((e & AMDVI_PTE_PR) == 0)
				continue;
			uint8_t next = (uint8_t)((e & AMDVI_PTE_NEXT_MASK)
				>> AMDVI_PTE_NEXT_SHIFT);
			if (next == 0)
				continue;
			amdvi_iopt_free_recursive(pt, e & AMDVI_PTE_ADDR_MASK,
				(uint8_t)(level - 1U));
		}
	}

	pt->ops.free_page(pt->ops.ctx, table_pa, tbl);
	if (pt->table_pages > 0)
		pt->table_pages--;
}

static inline void
amdvi_iopt_destroy(struct amdvi_iopt *pt)
{
	if (pt == NULL || pt->root_pa == 0)
		return;
	amdvi_iopt_free_recursive(pt, pt->root_pa, 4U);
	pt->root_pa = 0;
	pt->mapped_pages = 0;
}

static inline int
amdvi_iopt_map_page(struct amdvi_iopt *pt, uint64_t gpa, uint64_t hpa,
	bool read_ok, bool write_ok)
{
	if (pt == NULL || pt->root_pa == 0)
		return -22;
	if ((gpa & 0xFFFULL) != 0 || (hpa & 0xFFFULL) != 0)
		return -22;
	if (gpa >= amdvi_iopt_max_gpa() || (hpa & ~AMDVI_PTE_ADDR_MASK) != 0)
		return -22;
	if (!read_ok && !write_ok)
		return -22;

	uint64_t cur_pa = pt->root_pa;
	for (uint8_t lvl = 4U; lvl > 1U; lvl--) {
		uint64_t *tbl = (uint64_t *)pt->ops.pa_to_va(pt->ops.ctx, cur_pa);
		if (tbl == NULL)
			return -22;

		uint32_t idx = amdvi_iopt_level_index(gpa, lvl);
		uint64_t e = tbl[idx];
		if ((e & AMDVI_PTE_PR) == 0) {
			uint64_t child_pa = 0;
			void *child_va = NULL;
			if (pt->ops.alloc_page(pt->ops.ctx, &child_pa, &child_va) != 0)
				return -12;
			if ((child_pa & 0xFFFULL) != 0 || child_va == NULL) {
				pt->ops.free_page(pt->ops.ctx, child_pa, child_va);
				return -22;
			}
			memset(child_va, 0, AMDVI_PAGE_SIZE);
			if (pt->ops.clflush != NULL)
				pt->ops.clflush(pt->ops.ctx, child_va, AMDVI_PAGE_SIZE);

			/* Non-leaf PTE: PR=1, NextLevel=lvl-1, IR=1, IW=1 */
			uint64_t next_lvl = (uint64_t)(lvl - 1U) << AMDVI_PTE_NEXT_SHIFT;
			e = (child_pa & AMDVI_PTE_ADDR_MASK) | next_lvl
				| AMDVI_PTE_PR | AMDVI_PTE_IR | AMDVI_PTE_IW;
			tbl[idx] = e;
			amdvi_iopt_flush_pte(pt, &tbl[idx]);
			pt->table_pages++;
		}
		cur_pa = e & AMDVI_PTE_ADDR_MASK;
	}

	uint64_t *leaf_tbl = (uint64_t *)pt->ops.pa_to_va(pt->ops.ctx, cur_pa);
	if (leaf_tbl == NULL)
		return -22;

	uint32_t l1_idx = amdvi_iopt_level_index(gpa, 1U);
	bool was_mapped = ((leaf_tbl[l1_idx] & AMDVI_PTE_PR) != 0);
	if (was_mapped)
		return -17;

	/* Leaf 4 KiB PTE: PR=1, NextLevel=0, HPA, IR/IW, optional FC */
	uint64_t pte = (hpa & AMDVI_PTE_ADDR_MASK) | AMDVI_PTE_PR;
	if (read_ok)
		pte |= AMDVI_PTE_IR;
	if (write_ok)
		pte |= AMDVI_PTE_IW;
	if (pt->force_coherent)
		pte |= AMDVI_PTE_FC;

	leaf_tbl[l1_idx] = pte;
	amdvi_iopt_flush_pte(pt, &leaf_tbl[l1_idx]);
	if (!was_mapped)
		pt->mapped_pages++;
	return 0;
}

static inline int
amdvi_iopt_lookup(const struct amdvi_iopt *pt, uint64_t gpa,
	uint64_t *hpa_out, uint64_t *pte_out)
{
	if (pt == NULL || pt->root_pa == 0 || gpa >= amdvi_iopt_max_gpa())
		return -2;

	uint64_t cur_pa = pt->root_pa;
	for (uint8_t lvl = 4U; lvl >= 1U; lvl--) {
		const uint64_t *tbl = (const uint64_t *)pt->ops.pa_to_va(
			pt->ops.ctx, cur_pa);
		if (tbl == NULL)
			return -2;

		uint64_t e = tbl[amdvi_iopt_level_index(gpa, lvl)];
		if ((e & AMDVI_PTE_PR) == 0)
			return -2;

		uint8_t next = (uint8_t)((e & AMDVI_PTE_NEXT_MASK)
			>> AMDVI_PTE_NEXT_SHIFT);
		if (lvl == 1U) {
			if (next != 0)
				return -2;
			if (hpa_out != NULL)
				*hpa_out = (e & AMDVI_PTE_ADDR_MASK) | (gpa & 0xFFFULL);
			if (pte_out != NULL)
				*pte_out = e;
			return 0;
		}
		if (next != (uint8_t)(lvl - 1U))
			return -2;
		cur_pa = e & AMDVI_PTE_ADDR_MASK;
	}
	return -2;
}

static inline bool
amdvi_iopt_table_is_empty(const uint64_t *tbl)
{
	for (uint32_t i = 0; i < AMDVI_PT_ENTRIES; i++) {
		if ((tbl[i] & AMDVI_PTE_PR) != 0)
			return false;
	}
	return true;
}

static inline int
amdvi_iopt_unmap_page(struct amdvi_iopt *pt, uint64_t gpa)
{
	if (pt == NULL || pt->root_pa == 0 || (gpa & 0xFFFULL) != 0 ||
	    gpa >= amdvi_iopt_max_gpa())
		return -22;

	uint64_t cur_pa = pt->root_pa;
	for (uint8_t lvl = 4; lvl > 0; lvl--) {
		uint64_t *tbl = (uint64_t *)pt->ops.pa_to_va(pt->ops.ctx, cur_pa);
		if (tbl == NULL)
			return -2;
		uint32_t idx = amdvi_iopt_level_index(gpa, lvl);
		uint64_t entry = tbl[idx];
		if ((entry & AMDVI_PTE_PR) == 0)
			return -2;
		if (lvl == 1) {
			tbl[idx] = 0;
			amdvi_iopt_flush_pte(pt, &tbl[idx]);
			if (pt->mapped_pages > 0)
				pt->mapped_pages--;
			/* Retain intermediate tables while any IOMMU may walk them. */
			return 0;
		}
		uint8_t next = (uint8_t)((entry & AMDVI_PTE_NEXT_MASK)
			>> AMDVI_PTE_NEXT_SHIFT);
		if (next != (uint8_t)(lvl - 1U))
			return -2;
		cur_pa = entry & AMDVI_PTE_ADDR_MASK;
	}
	return -2;
}

/* -------------------------------------------------------------------------- */
/* Command Buffer Encoders & Event Log Decoder                                */
/* -------------------------------------------------------------------------- */

static inline uint32_t
amdvi_ring_next_offset(uint32_t cur_offset)
{
	return (cur_offset + 16U) & AMDVI_RING_MASK;
}

static inline struct amdvi_cmd
amdvi_cmd_completion_wait(uint64_t store_pa, uint64_t store_data,
	bool do_store, bool flush_queue)
{
	struct amdvi_cmd c;
	c.q[0] = ((uint64_t)AMDVI_CMD_COMPLETION_WAIT << 60)
		| (do_store ? (1ULL << 0) : 0ULL)
		| (flush_queue ? (1ULL << 2) : 0ULL)
		| (store_pa & 0x000FFFFFFFFFFFF8ULL);
	c.q[1] = store_data;
	return c;
}

static inline struct amdvi_cmd
amdvi_cmd_inv_devtab_entry(uint16_t devid)
{
	struct amdvi_cmd c;
	c.q[0] = ((uint64_t)AMDVI_CMD_INV_DEVTAB_ENTRY << 60) | (uint64_t)devid;
	c.q[1] = 0;
	return c;
}

static inline struct amdvi_cmd
amdvi_cmd_inv_iommu_pages(uint16_t domain_id, uint64_t addr,
	bool size_all, bool pde)
{
	struct amdvi_cmd c;
	c.q[0] = ((uint64_t)AMDVI_CMD_INV_IOMMU_PAGES << 60)
		| ((uint64_t)domain_id << 32);
	c.q[1] = (size_all ? 0x7FFFFFFFFFFFF000ULL : (addr & ~0xFFFULL))
		| (size_all ? (1ULL << 0) : 0ULL)
		| (pde ? (1ULL << 1) : 0ULL);
	return c;
}

static inline struct amdvi_cmd
amdvi_cmd_inv_iommu_all(void)
{
	struct amdvi_cmd c;
	c.q[0] = ((uint64_t)AMDVI_CMD_INV_IOMMU_ALL << 60);
	c.q[1] = 0;
	return c;
}

static inline void
amdvi_decode_event(const struct amdvi_event *ev,
	struct amdvi_event_decoded *out)
{
	if (ev == NULL || out == NULL)
		return;
	memset(out, 0, sizeof(*out));
	out->code = (uint8_t)((ev->q[0] >> 60) & 0xFU);
	out->devid = (uint16_t)(ev->q[0] & 0xFFFFU);
	out->domain_id = (uint16_t)((ev->q[0] >> 32) & 0xFFFFU);
	out->flags = (uint16_t)((ev->q[0] >> 48) & 0xFFFU);
	out->is_write = ((ev->q[0] & (1ULL << 53)) != 0);
	out->is_interrupt = ((ev->q[0] & (1ULL << 55)) != 0);
	out->is_present = ((ev->q[0] & (1ULL << 56)) != 0);
	out->address = ev->q[1];
}

#ifdef __cplusplus
}
#endif

#endif /* _NVMM_AMDVI_LOGIC_H_ */
