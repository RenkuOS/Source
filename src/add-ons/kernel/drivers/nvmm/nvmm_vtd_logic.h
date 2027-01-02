/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure, testable Intel VT-d (DMA Remapping) specification logic:
 *   - ACPI DMAR table parser (DRHD, RMRR, PCI endpoint/bridge scopes)
 *   - Root Table & Context Table entry encoding/decoding (translated & PT)
 *   - 3-level (39-bit) and 4-level (48-bit) 2nd-level page table (SLPT)
 *     GPA -> HPA mapping, lookup, unmapping, and page-table reclamation
 *   - Capability/ECAP register & Fault Recording (FRCD) decoding
 *   - PCI passthrough BAR validation and config-space write sanitization
 */

#ifndef _NVMM_VTD_LOGIC_H_
#define _NVMM_VTD_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Intel VT-d Register Offsets & Bit Definitions (VT-d Spec Rev 4.1)          */
/* -------------------------------------------------------------------------- */

#define VTD_REG_VER		0x000U	/* 32-bit Version */
#define VTD_REG_CAP		0x008U	/* 64-bit Capability */
#define VTD_REG_ECAP		0x010U	/* 64-bit Extended Capability */
#define VTD_REG_GCMD		0x018U	/* 32-bit Global Command */
#define VTD_REG_GSTS		0x01CU	/* 32-bit Global Status */
#define VTD_REG_RTADDR		0x020U	/* 64-bit Root Table Address */
#define VTD_REG_CCMD		0x028U	/* 64-bit Context Command */
#define VTD_REG_FSTS		0x034U	/* 32-bit Fault Status */
#define VTD_REG_FECTL		0x038U	/* 32-bit Fault Event Control */

/* Global Command / Global Status bits */
#define VTD_GCMD_TE		(1U << 31)	/* Translation Enable */
#define VTD_GCMD_SRTP		(1U << 30)	/* Set Root Table Pointer */
#define VTD_GCMD_SFL		(1U << 29)	/* Set Fault Log */
#define VTD_GCMD_EAFL		(1U << 28)	/* Enable Advanced Fault Log */
#define VTD_GCMD_WBF		(1U << 27)	/* Write Buffer Flush */
#define VTD_GCMD_QIE		(1U << 26)	/* Queued Invalidation Enable */
#define VTD_GCMD_IRE		(1U << 25)	/* Interrupt Remapping Enable */
#define VTD_GCMD_SIRTP		(1U << 24)	/* Set Interrupt Remap Table */
#define VTD_GCMD_CFI		(1U << 23)	/* Compatibility Format Int */

/* Preserved enable bits when issuing a single-transition GCMD write */
#define VTD_GSTS_PRESERVE_MASK	(VTD_GCMD_TE | VTD_GCMD_EAFL | VTD_GCMD_QIE \
				 | VTD_GCMD_IRE | VTD_GCMD_CFI)

/* Context Command (CCMD) bits */
#define VTD_CCMD_ICC		(1ULL << 63)	/* Invalidate Context-Cache */
#define VTD_CCMD_CIRG_GLOBAL	(1ULL << 61)
#define VTD_CCMD_CIRG_DOMAIN	(2ULL << 61)
#define VTD_CCMD_CIRG_DEVICE	(3ULL << 61)
#define VTD_CCMD_DID(did)	((uint64_t)(did) & 0xFFFFULL)
#define VTD_CCMD_SID(sid)	(((uint64_t)(sid) & 0xFFFFULL) << 16)

/* IOTLB Register (at ECAP.IRO * 16 + 8) bits */
#define VTD_IOTLB_IVT		(1ULL << 63)	/* Invalidate IOTLB */
#define VTD_IOTLB_IIRG_GLOBAL	(1ULL << 60)
#define VTD_IOTLB_IIRG_DOMAIN	(2ULL << 60)
#define VTD_IOTLB_IIRG_PAGE	(3ULL << 60)
#define VTD_IOTLB_DRAIN_READS	(1ULL << 49)
#define VTD_IOTLB_DRAIN_WRITES	(1ULL << 48)
#define VTD_IOTLB_DID(did)	(((uint64_t)(did) & 0xFFFFULL) << 32)

/* Fault Status (FSTS) bits */
#define VTD_FSTS_PFO		(1U << 0)	/* Primary Fault Overflow */
#define VTD_FSTS_PPF		(1U << 1)	/* Primary Pending Fault */
#define VTD_FSTS_FRI(fsts)	(((fsts) >> 8) & 0xFFU)

/* Root Entry & Context Entry bits */
#define VTD_ROOT_PRESENT	(1ULL << 0)
#define VTD_CTX_PRESENT		(1ULL << 0)
#define VTD_CTX_FPD		(1ULL << 1)
#define VTD_CTX_TT_UNTRANS	(0ULL << 2)	/* 2nd-level translation */
#define VTD_CTX_TT_DEV_IOTLB	(1ULL << 2)
#define VTD_CTX_TT_PASSTHROUGH	(2ULL << 2)	/* Pass-Through (ECAP.PT=1) */
#define VTD_CTX_AW_39BIT	1ULL		/* 3-level SLPT (39-bit AGAW) */
#define VTD_CTX_AW_48BIT	2ULL		/* 4-level SLPT (48-bit AGAW) */
#define VTD_CTX_DID_SHIFT	8U

/* 2nd-Level Page Table Entry (SL-PTE) bits */
#define VTD_SL_READ		(1ULL << 0)
#define VTD_SL_WRITE		(1ULL << 1)
#define VTD_SL_SUPERPAGE	(1ULL << 7)
#define VTD_SL_SNP		(1ULL << 11)
#define VTD_SL_ADDR_MASK	0x000FFFFFFFFFF000ULL

#define VTD_PAGE_SIZE		4096ULL
#define VTD_PAGE_SHIFT		12U
#define VTD_PT_ENTRIES		512U
#define VTD_MAX_REG_WINDOW	65536U	/* 64 KiB cap for DRHD MMIO mapping */

/* Reserved Domain IDs */
#define VTD_DOMAIN_ID_PASSTHROUGH	1U	/* Host non-passthrough devices */
#define VTD_DOMAIN_ID_FIRST_VM		2U

/* -------------------------------------------------------------------------- */
/* Capability & Fault Decoding Helpers                                        */
/* -------------------------------------------------------------------------- */

struct vtd_caps {
	uint32_t max_domains;		/* 16..65536 */
	uint8_t mgaw;			/* Max Guest Address Width (bits) */
	uint8_t sagaw_mask;		/* Bit 1=39b(3L), Bit 2=48b(4L) */
	uint8_t levels;			/* Chosen SLPT levels: 3 or 4 (0=unsupported) */
	uint8_t aw_code;		/* VTD_CTX_AW_39BIT or VTD_CTX_AW_48BIT */
	uint16_t fro_offset;		/* Fault Recording reg byte offset */
	uint16_t nfr;			/* Number of fault recording regs */
	uint16_t iro_offset;		/* IOTLB reg byte offset */
	bool rwbf;			/* Required Write-Buffer Flushing */
	bool coherent;			/* ECAP.C: page-walk coherency */
	bool queued_inv;		/* ECAP.QI: queued invalidation */
	bool passthrough;		/* ECAP.PT: pass-through TT supported */
	bool snoop_control;		/* ECAP.SC: SL-PTE SNP bit valid */
};

static inline uint8_t
vtd_level_from_sagaw(uint8_t mask)
{
	if ((mask & (1U << 2)) != 0)
		return 4;
	return (mask & (1U << 1)) != 0 ? 3 : 0;
}

static inline void
vtd_decode_caps(uint64_t cap, uint64_t ecap, struct vtd_caps *out)
{
	static const uint32_t nd_table[8] = {
		16, 64, 256, 1024, 4096, 16384, 65536, 65536
	};
	memset(out, 0, sizeof(*out));
	out->max_domains = nd_table[cap & 7ULL];
	out->rwbf = ((cap >> 4) & 1ULL) != 0;
	out->sagaw_mask = (uint8_t)((cap >> 8) & 0x1FULL);
	out->mgaw = (uint8_t)(((cap >> 16) & 0x3FULL) + 1ULL);
	out->fro_offset = (uint16_t)(((cap >> 24) & 0x3FFULL) * 16ULL);
	out->nfr = (uint16_t)(((cap >> 40) & 0xFFULL) + 1ULL);

	out->coherent = (ecap & 1ULL) != 0;
	out->queued_inv = ((ecap >> 1) & 1ULL) != 0;
	out->passthrough = ((ecap >> 6) & 1ULL) != 0;
	out->snoop_control = ((ecap >> 7) & 1ULL) != 0;
	out->iro_offset = (uint16_t)(((ecap >> 8) & 0x3FFULL) * 16ULL);

	/* Prefer 4-level (48-bit) when supported, else 3-level (39-bit). */
	out->levels = vtd_level_from_sagaw(out->sagaw_mask);
	out->aw_code = out->levels == 4 ? VTD_CTX_AW_48BIT
		: out->levels == 3 ? VTD_CTX_AW_39BIT : 0;
}

/* CAP.SAGAW is a bit mask, not a maximum number of levels. */
static inline bool
vtd_caps_supports_level(const struct vtd_caps *caps, uint8_t levels)
{
	return (levels == 3 || levels == 4)
		&& (caps->sagaw_mask & (1U << (levels - 2))) != 0;
}

/*
 * Validate VT-d register offsets (IRO and FRO + NFR*16) and compute the
 * page-aligned MMIO window size required to cover all registers safely.
 * Returns true if valid and within VTD_MAX_REG_WINDOW.
 */
static inline bool
vtd_caps_required_reg_size(const struct vtd_caps *caps, size_t *out_size)
{
	if (caps == NULL || caps->levels == 0 || caps->nfr == 0)
		return false;
	/* Core architectural registers occupy 0x00..0x3F; QEMU & Intel use >= 0xA0 */
	if (caps->iro_offset < 0x40U || caps->fro_offset < 0x40U)
		return false;

	uint32_t iro_end = (uint32_t)caps->iro_offset + 16U;
	uint32_t fro_end = (uint32_t)caps->fro_offset + (uint32_t)caps->nfr * 16U;
	uint32_t max_end = (iro_end > fro_end) ? iro_end : fro_end;
	if (max_end < VTD_PAGE_SIZE)
		max_end = (uint32_t)VTD_PAGE_SIZE;
	if (max_end > VTD_MAX_REG_WINDOW)
		return false;

	size_t aligned = ((size_t)max_end + (size_t)VTD_PAGE_SIZE - 1U)
		& ~((size_t)VTD_PAGE_SIZE - 1U);
	if (aligned > VTD_MAX_REG_WINDOW)
		return false;
	if (out_size != NULL)
		*out_size = aligned;
	return true;
}

struct vtd_fault_info {
	bool valid;
	bool is_read;			/* true=read fault, false=write fault */
	uint8_t reason;			/* VT-d fault reason code */
	uint16_t source_id;		/* PCI bus:dev.func */
	uint64_t fault_addr;		/* Faulting DMA address (4 KiB aligned) */
};

static inline void
vtd_decode_frcd(uint64_t frcd_lo, uint64_t frcd_hi, struct vtd_fault_info *out)
{
	memset(out, 0, sizeof(*out));
	out->valid = ((frcd_hi >> 63) & 1ULL) != 0;
	if (!out->valid)
		return;
	out->is_read = ((frcd_hi >> 62) & 1ULL) != 0;
	out->reason = (uint8_t)((frcd_hi >> 32) & 0xFFULL);
	out->source_id = (uint16_t)(frcd_hi & 0xFFFFULL);
	out->fault_addr = frcd_lo & ~0xFFFULL;
}

/* -------------------------------------------------------------------------- */
/* Root & Context Table Encoding                                              */
/* -------------------------------------------------------------------------- */

struct vtd_root_entry {
	uint64_t lo;
	uint64_t hi;
};

struct vtd_context_entry {
	uint64_t lo;
	uint64_t hi;
};

static inline uint16_t
vtd_make_bdf(uint8_t bus, uint8_t dev, uint8_t func)
{
	return (uint16_t)(((uint16_t)bus << 8)
		| (((uint16_t)dev & 0x1FU) << 3)
		| ((uint16_t)func & 0x07U));
}

static inline uint8_t
vtd_make_devfn(uint8_t dev, uint8_t func)
{
	return (uint8_t)((((uint8_t)dev & 0x1FU) << 3) | ((uint8_t)func & 0x07U));
}

static inline struct vtd_root_entry
vtd_encode_root_entry(uint64_t ctx_table_pa)
{
	struct vtd_root_entry re;
	re.lo = (ctx_table_pa & VTD_SL_ADDR_MASK) | VTD_ROOT_PRESENT;
	re.hi = 0;
	return re;
}

static inline struct vtd_context_entry
vtd_encode_context_translated(uint64_t slpt_root_pa, uint16_t domain_id,
	uint8_t aw_code)
{
	struct vtd_context_entry ce;
	ce.lo = (slpt_root_pa & VTD_SL_ADDR_MASK) | VTD_CTX_TT_UNTRANS
		| VTD_CTX_PRESENT;
	ce.hi = (((uint64_t)domain_id & 0xFFFFULL) << VTD_CTX_DID_SHIFT)
		| ((uint64_t)aw_code & 0x7ULL);
	return ce;
}

static inline struct vtd_context_entry
vtd_encode_context_passthrough(uint16_t domain_id, uint8_t aw_code)
{
	struct vtd_context_entry ce;
	ce.lo = VTD_CTX_TT_PASSTHROUGH | VTD_CTX_PRESENT;
	ce.hi = (((uint64_t)domain_id & 0xFFFFULL) << VTD_CTX_DID_SHIFT)
		| ((uint64_t)aw_code & 0x7ULL);
	return ce;
}

/* -------------------------------------------------------------------------- */
/* ACPI DMAR Table Parser                                                     */
/* -------------------------------------------------------------------------- */

#define VTD_DMAR_MAX_DRHD	8U
#define VTD_DMAR_MAX_SCOPES	32U
#define VTD_DMAR_MAX_RMRR	16U
#define VTD_DMAR_MAX_PATH_HOPS	8U

#define VTD_DMAR_TYPE_DRHD	0U
#define VTD_DMAR_TYPE_RMRR	1U

#define VTD_DRHD_INCLUDE_ALL	(1U << 0)

#define VTD_SCOPE_PCI_ENDPOINT	1U
#define VTD_SCOPE_PCI_SUBHIER	2U

struct vtd_dmar_scope_hop {
	uint8_t dev;
	uint8_t func;
};

struct vtd_dmar_scope {
	uint8_t type;
	uint8_t bus;
	uint8_t dev;
	uint8_t func;
	uint8_t path_hops;		/* Number of (dev, func) hops; 1 = root bus */
	uint8_t start_bus;		/* DMAR start bus number */
	bool resolved;			/* True once multi-hop / SUBHIER resolved */
	uint8_t resolved_bus;		/* Endpoint bus or SUBHIER secondary bus */
	uint8_t resolved_dev;		/* Endpoint dev (for PCI_ENDPOINT) */
	uint8_t resolved_func;		/* Endpoint func (for PCI_ENDPOINT) */
	uint8_t sub_bus_end;		/* Subordinate bus (for PCI_SUBHIER) */
	struct vtd_dmar_scope_hop hops[VTD_DMAR_MAX_PATH_HOPS];
};

struct vtd_dmar_drhd {
	uint8_t flags;
	uint16_t segment;
	uint64_t reg_base;
	uint32_t scope_count;
	struct vtd_dmar_scope scopes[VTD_DMAR_MAX_SCOPES];
};

struct vtd_dmar_rmrr {
	uint16_t segment;
	uint64_t base_addr;
	uint64_t limit_addr;
	uint32_t scope_count;
	struct vtd_dmar_scope scopes[VTD_DMAR_MAX_SCOPES];
};

struct vtd_dmar_info {
	uint8_t host_addr_width;	/* Actual bits (raw width + 1) */
	uint8_t flags;
	uint32_t drhd_count;
	struct vtd_dmar_drhd drhds[VTD_DMAR_MAX_DRHD];
	uint32_t rmrr_count;
	struct vtd_dmar_rmrr rmrrs[VTD_DMAR_MAX_RMRR];
};

static inline uint16_t
vtd_rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t
vtd_rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
		| ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
vtd_rd64(const uint8_t *p)
{
	return (uint64_t)vtd_rd32(p) | ((uint64_t)vtd_rd32(p + 4) << 32);
}

static inline uint8_t
vtd_acpi_sum(const uint8_t *buf, size_t len)
{
	uint8_t s = 0;
	size_t i;
	for (i = 0; i < len; i++)
		s = (uint8_t)(s + buf[i]);
	return s;
}

static inline int
vtd_parse_scopes(const uint8_t *buf, size_t len,
	struct vtd_dmar_scope *scopes, uint32_t *count_io)
{
	size_t off = 0;
	while (off < len) {
		if (off + 6U > len)
			return -71;
		uint8_t stype = buf[off + 0];
		uint8_t slen = buf[off + 1];
		uint8_t start_bus = buf[off + 5];
		if (slen < 8U || ((slen - 6U) & 1U) != 0 || off + slen > len)
			return -71;
		if (stype == VTD_SCOPE_PCI_ENDPOINT || stype == VTD_SCOPE_PCI_SUBHIER) {
			uint8_t nhops = (uint8_t)((slen - 6U) / 2U);
			if (nhops == 0U || nhops > VTD_DMAR_MAX_PATH_HOPS)
				return -71;
			if (*count_io >= VTD_DMAR_MAX_SCOPES)
				return -28;
			struct vtd_dmar_scope *sc = &scopes[*count_io];
			memset(sc, 0, sizeof(*sc));
			sc->type = stype;
			sc->start_bus = start_bus;
			sc->bus = start_bus;
			sc->dev = buf[off + 6];
			sc->func = buf[off + 7];
			sc->path_hops = nhops;
			for (uint8_t h = 0; h < nhops; h++) {
				sc->hops[h].dev = buf[off + 6U + (size_t)h * 2U];
				sc->hops[h].func = buf[off + 7U + (size_t)h * 2U];
			}
			if (stype == VTD_SCOPE_PCI_ENDPOINT && nhops == 1U) {
				sc->resolved = true;
				sc->resolved_bus = start_bus;
				sc->resolved_dev = sc->hops[0].dev;
				sc->resolved_func = sc->hops[0].func;
			}
			(*count_io)++;
		}
		off += slen;
	}
	return 0;
}

typedef bool (*vtd_bridge_bus_lookup_fn)(void *ctx, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func, uint8_t *sec_bus_out,
	uint8_t *sub_bus_out);

static inline void
vtd_resolve_scope_list(uint16_t segment, struct vtd_dmar_scope *scopes,
	uint32_t scope_count, vtd_bridge_bus_lookup_fn lookup, void *ctx)
{
	if (lookup == NULL)
		return;
	for (uint32_t s = 0; s < scope_count; s++) {
		struct vtd_dmar_scope *sc = &scopes[s];
		if (sc->resolved || sc->path_hops == 0U)
			continue;
		uint8_t cur_bus = sc->start_bus;
		if (sc->type == VTD_SCOPE_PCI_ENDPOINT) {
			bool ok = true;
			for (uint8_t h = 0; h + 1U < sc->path_hops; h++) {
				uint8_t sec = 0, sub = 0;
				if (!lookup(ctx, segment, cur_bus, sc->hops[h].dev,
					sc->hops[h].func, &sec, &sub) || sec == 0U || sec <= cur_bus) {
					ok = false;
					break;
				}
				cur_bus = sec;
			}
			if (ok) {
				const struct vtd_dmar_scope_hop *last = &sc->hops[sc->path_hops - 1U];
				sc->resolved = true;
				sc->resolved_bus = cur_bus;
				sc->resolved_dev = last->dev;
				sc->resolved_func = last->func;
			}
		} else if (sc->type == VTD_SCOPE_PCI_SUBHIER) {
			bool ok = true;
			uint8_t sec = 0, sub = 0;
			for (uint8_t h = 0; h < sc->path_hops; h++) {
				if (!lookup(ctx, segment, cur_bus, sc->hops[h].dev,
					sc->hops[h].func, &sec, &sub) || sec == 0U || sub < sec) {
					ok = false;
					break;
				}
				if (h + 1U < sc->path_hops) {
					if (sec <= cur_bus) {
						ok = false;
						break;
					}
					cur_bus = sec;
				}
			}
			if (ok) {
				sc->resolved = true;
				sc->resolved_bus = sec;
				sc->sub_bus_end = sub;
			}
		}
	}
}

static inline void
vtd_resolve_dmar_scopes(struct vtd_dmar_info *dmar,
	vtd_bridge_bus_lookup_fn lookup, void *ctx)
{
	if (dmar == NULL || lookup == NULL)
		return;
	for (uint32_t i = 0; i < dmar->drhd_count; i++) {
		vtd_resolve_scope_list(dmar->drhds[i].segment, dmar->drhds[i].scopes,
			dmar->drhds[i].scope_count, lookup, ctx);
	}
	for (uint32_t i = 0; i < dmar->rmrr_count; i++) {
		vtd_resolve_scope_list(dmar->rmrrs[i].segment, dmar->rmrrs[i].scopes,
			dmar->rmrrs[i].scope_count, lookup, ctx);
	}
}

/*
 * Parse a raw ACPI DMAR table buffer.
 * Returns 0 on success, negative error code on invalid/corrupted table.
 */
static inline int
vtd_parse_dmar(const void *table_ptr, size_t buf_len, struct vtd_dmar_info *out)
{
	const uint8_t *p = (const uint8_t *)table_ptr;

	if (p == NULL || out == NULL || buf_len < 48)
		return -22;
	if (memcmp(p, "DMAR", 4) != 0)
		return -22;

	uint32_t table_len = vtd_rd32(p + 4);
	if (table_len < 48 || table_len > buf_len)
		return -22;
	if (vtd_acpi_sum(p, table_len) != 0)
		return -71;

	memset(out, 0, sizeof(*out));
	out->host_addr_width = (uint8_t)(p[36] + 1U);
	out->flags = p[37];

	size_t off = 48;
	while (off + 4 <= table_len) {
		uint16_t rtype = vtd_rd16(p + off);
		uint16_t rlen = vtd_rd16(p + off + 2);
		if (rlen < 4 || off + rlen > table_len)
			return -71;

		if (rtype == VTD_DMAR_TYPE_DRHD) {
			if (rlen < 16)
				return -71;
			if (out->drhd_count >= VTD_DMAR_MAX_DRHD)
				return -28;
			struct vtd_dmar_drhd *d = &out->drhds[out->drhd_count++];
			d->flags = p[off + 4];
			d->segment = vtd_rd16(p + off + 6);
			d->reg_base = vtd_rd64(p + off + 8);
			if (d->reg_base == 0 || (d->reg_base & 0xFFFULL) != 0)
				return -71;
			if (rlen > 16) {
				int sc_rc = vtd_parse_scopes(p + off + 16, rlen - 16,
					d->scopes, &d->scope_count);
				if (sc_rc != 0)
					return sc_rc;
			}
		} else if (rtype == VTD_DMAR_TYPE_RMRR) {
			if (rlen < 24)
				return -71;
			uint64_t base_addr = vtd_rd64(p + off + 8);
			uint64_t limit_addr = vtd_rd64(p + off + 16);
			if (limit_addr < base_addr)
				return -71;
			if (out->rmrr_count >= VTD_DMAR_MAX_RMRR)
				return -28;
			struct vtd_dmar_rmrr *r = &out->rmrrs[out->rmrr_count++];
			r->segment = vtd_rd16(p + off + 6);
			r->base_addr = base_addr;
			r->limit_addr = limit_addr;
			if (rlen > 24) {
				int sc_rc = vtd_parse_scopes(p + off + 24, rlen - 24,
					r->scopes, &r->scope_count);
				if (sc_rc != 0)
					return sc_rc;
			}
		}
		off += rlen;
	}

	return (out->drhd_count > 0) ? 0 : -2;
}

static inline bool
vtd_scope_matches_device(const struct vtd_dmar_scope *sc, uint8_t bus,
	uint8_t dev, uint8_t func)
{
	if (!sc->resolved)
		return false;
	if (sc->type == VTD_SCOPE_PCI_ENDPOINT) {
		return sc->resolved_bus == bus && sc->resolved_dev == dev
			&& sc->resolved_func == func;
	}
	if (sc->type == VTD_SCOPE_PCI_SUBHIER) {
		return bus >= sc->resolved_bus && bus <= sc->sub_bus_end;
	}
	return false;
}

/*
 * Find the DRHD index governing PCI device (segment, bus, dev, func):
 * prefers explicit endpoint/sub-hierarchy scope match, then falls back to
 * INCLUDE_PCI_ALL ONLY if no specific DRHD on this segment has unresolved
 * multi-hop or sub-hierarchy scopes (fail-closed against wrong-DRHD bypass).
 * Returns index >= 0 or -1 if no DRHD covers this device or resolution is
 * ambiguous.
 */
static inline int
vtd_find_drhd_for_device(const struct vtd_dmar_info *dmar, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func)
{
	int include_all_idx = -1;
	int subhier_idx = -1;
	bool unresolved_specific = false;
	uint32_t i, s;

	if (dmar == NULL)
		return -1;

	for (i = 0; i < dmar->drhd_count; i++) {
		const struct vtd_dmar_drhd *d = &dmar->drhds[i];
		if (d->segment != segment)
			continue;
		if ((d->flags & VTD_DRHD_INCLUDE_ALL) != 0)
			include_all_idx = (int)i;
		for (s = 0; s < d->scope_count; s++) {
			const struct vtd_dmar_scope *sc = &d->scopes[s];
			if (!sc->resolved) {
				if ((d->flags & VTD_DRHD_INCLUDE_ALL) == 0)
					unresolved_specific = true;
				continue;
			}
			if (sc->type == VTD_SCOPE_PCI_ENDPOINT
				&& vtd_scope_matches_device(sc, bus, dev, func))
				return (int)i;
			if (sc->type == VTD_SCOPE_PCI_SUBHIER
				&& vtd_scope_matches_device(sc, bus, dev, func)
				&& subhier_idx < 0)
				subhier_idx = (int)i;
		}
	}

	if (subhier_idx >= 0)
		return subhier_idx;
	if (unresolved_specific)
		return -1;
	return include_all_idx;
}

/*
 * Check whether a DRHD is a dedicated single-endpoint IOMMU whose only PCI
 * scope is (segment, bus, dev, func) and which does not have INCLUDE_PCI_ALL.
 * Intel integrated graphics (00:02.0) commonly sit behind such a dedicated
 * DRHD that lacks ECAP.PT (pass-through mode) because no other host device
 * shares it.
 */
static inline bool
vtd_drhd_is_dedicated_device(const struct vtd_dmar_drhd *d, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func)
{
	if (d == NULL || d->segment != segment)
		return false;
	if ((d->flags & VTD_DRHD_INCLUDE_ALL) != 0)
		return false;
	if (d->scope_count != 1U)
		return false;
	const struct vtd_dmar_scope *sc = &d->scopes[0];
	return sc->type == VTD_SCOPE_PCI_ENDPOINT &&
		vtd_scope_matches_device(sc, bus, dev, func);
}

/*
 * Check whether a PCI device is referenced by any ACPI DMAR RMRR (firmware
 * reserved DMA region). Passing such a device without identity-mapping its
 * RMRR would break platform/UEFI DMA, so passthrough rejects it.
 * Fails closed (returns true) if any RMRR on the same segment has an
 * unresolved multi-hop or sub-hierarchy scope.
 */
static inline bool
vtd_device_has_rmrr(const struct vtd_dmar_info *dmar, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func)
{
	uint32_t i, s;
	if (dmar == NULL)
		return false;
	for (i = 0; i < dmar->rmrr_count; i++) {
		const struct vtd_dmar_rmrr *r = &dmar->rmrrs[i];
		if (r->segment != segment)
			continue;
		for (s = 0; s < r->scope_count; s++) {
			const struct vtd_dmar_scope *sc = &r->scopes[s];
			if (!sc->resolved)
				return true;
			if (vtd_scope_matches_device(sc, bus, dev, func))
				return true;
		}
	}
	return false;
}

/* -------------------------------------------------------------------------- */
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

#endif /* _NVMM_VTD_LOGIC_H_ */
