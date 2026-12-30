/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure, testable Intel VT-d (DMA Remapping) register, capability, root/context
 * entry, fault decoding, and ACPI DMAR parser logic.
 */

#ifndef _NVMM_VTD_DMAR_H_
#define _NVMM_VTD_DMAR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Intel VT-d Register Offsets & Bit Definitions (VT-d Spec Rev 4.1) */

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

/* Capability & Fault Decoding Helpers */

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
	if (cap == ~0ULL || ecap == ~0ULL)
		return;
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
	/* Core fixed registers occupy 0x00..0x3F (QEMU/Intel use >= 0xA0) */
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

/* Root & Context Table Encoding */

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

/* ACPI DMAR Table Parser */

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
					sc->hops[h].func, &sec, &sub) || sec == 0U
					|| sec <= cur_bus) {
					ok = false;
					break;
				}
				cur_bus = sec;
			}
			if (ok) {
				const struct vtd_dmar_scope_hop *last
					= &sc->hops[sc->path_hops - 1U];
				sc->resolved = true;
				sc->resolved_bus = cur_bus;
				sc->resolved_dev = last->dev;
				sc->resolved_func = last->func;
			}
		} else if (sc->type == VTD_SCOPE_PCI_SUBHIER) {
			bool ok = true;
			uint8_t sec = 0, sub = 0, bridge_bus = cur_bus;
			for (uint8_t h = 0; h < sc->path_hops; h++) {
				if (!lookup(ctx, segment, cur_bus, sc->hops[h].dev,
					sc->hops[h].func, &sec, &sub) || sec == 0U
					|| sec <= cur_bus || sub < sec) {
					ok = false;
					break;
				}
				bridge_bus = cur_bus;
				if (h + 1U < sc->path_hops)
					cur_bus = sec;
			}
			if (ok) {
				const struct vtd_dmar_scope_hop *last
					= &sc->hops[sc->path_hops - 1U];
				sc->resolved = true;
				sc->bus = bridge_bus;
				sc->resolved_dev = last->dev;
				sc->resolved_func = last->func;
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
		return (bus == sc->bus && dev == sc->resolved_dev
			&& func == sc->resolved_func)
			|| (bus >= sc->resolved_bus && bus <= sc->sub_bus_end);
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
	return sc->type == VTD_SCOPE_PCI_ENDPOINT
		&& vtd_scope_matches_device(sc, bus, dev, func);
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

#ifdef __cplusplus
}
#endif

#endif /* _NVMM_VTD_DMAR_H_ */
