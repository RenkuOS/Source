/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Intel VT-d (DMAR) kernel IOMMU driver: DMA domain lifecycle,
 * GPA->HPA mapping, and PCI device attach/detach.
 */

#include <KernelExport.h>
#include <OS.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "nvmm_vtd_priv.h"

static uint8_t
vtd_domain_levels_locked(void)
{
	uint8_t sagaw = (1U << 1) | (1U << 2);
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		if (gVtdUnits[i].present)
			sagaw &= gVtdUnits[i].caps.sagaw_mask;
	}
	return vtd_level_from_sagaw(sagaw);
}


extern "C" struct nvmm_vtd_domain *
nvmm_vtd_domain_create(uint16_t domain_id)
{
	mutex_lock(&gVtdLock);
	if (gUseAmdvi) {
		mutex_unlock(&gVtdLock);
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
	if (!gVtdAvailable) {
		mutex_unlock(&gVtdLock);
		return NULL;
	}

	uint8_t levels = vtd_domain_levels_locked();
	bool coherent = true;
	bool snoop = true;
	uint32_t min_max_domains = 65536U;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		if (!gVtdUnits[i].present)
			continue;
		if (!gVtdUnits[i].caps.coherent)
			coherent = false;
		if (!gVtdUnits[i].caps.snoop_control)
			snoop = false;
		if (gVtdUnits[i].caps.max_domains < min_max_domains)
			min_max_domains = gVtdUnits[i].caps.max_domains;
	}
	mutex_unlock(&gVtdLock);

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
	mutex_lock(&gVtdLock);
	uint32_t attached = dom->attached_devices;
	mutex_unlock(&gVtdLock);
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
	if (gDmarInfo.host_addr_width > 0 && gDmarInfo.host_addr_width < 64
		&& (uint64_t)hpa >= (1ULL << gDmarInfo.host_addr_width)) {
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

	mutex_lock(&gVtdLock);
	int error = 0;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD; i++) {
		if (!gVtdUnits[i].present)
			continue;
		if (gVtdUnits[i].faulted) {
			error = EIO;
			break;
		}
		if (gVtdUnits[i].translation_enabled) {
			error = vtd_invalidate_iotlb(&gVtdUnits[i],
				VTD_IOTLB_IIRG_DOMAIN | VTD_IOTLB_DID(dom->domain_id));
			if (error != 0)
				break;
		}
	}
	mutex_unlock(&gVtdLock);
	return error;
}

static int
vtd_check_device_locked(uint16_t segment, uint8_t bus, uint8_t dev,
	uint8_t func, uint32_t flags, struct vtd_unit **unit, bool *dedicated)
{
	if (!gVtdAvailable)
		return ENODEV;

	int index = vtd_find_drhd_for_device(&gDmarInfo, segment, bus, dev, func);
	if (index < 0 || !gVtdUnits[index].present)
		return ENODEV;
	if (vtd_device_has_rmrr(&gDmarInfo, segment, bus, dev, func)
		&& (flags & NVMM_VTD_ATTACH_IGD_RMRR_OK) == 0) {
		return EPERM;
	}

	struct vtd_unit *u = &gVtdUnits[index];
	if (u->faulted)
		return EIO;
	*dedicated = vtd_drhd_is_dedicated_device(&gDmarInfo.drhds[index],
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
	mutex_lock(&gVtdLock);
	int error = vtd_check_device_locked(segment, bus, dev, func, flags,
		&unit, &dedicated);
	if (error == 0 && vtd_domain_levels_locked() == 0)
		error = ENOTSUP;
	mutex_unlock(&gVtdLock);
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

	mutex_lock(&gVtdLock);
	struct vtd_unit *u;
	bool dedicated;
	int err = vtd_check_device_locked(segment, bus, dev, func, flags, &u,
		&dedicated);
	if (err != 0) {
		mutex_unlock(&gVtdLock);
		return err;
	}
	if (!vtd_caps_supports_level(&u->caps, dom->slpt.levels)) {
		mutex_unlock(&gVtdLock);
		return ENOTSUP;
	}
	if (vtd_device_has_rmrr(&gDmarInfo, segment, bus, dev, func)) {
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
		mutex_unlock(&gVtdLock);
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
	mutex_unlock(&gVtdLock);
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

	mutex_lock(&gVtdLock);
	int unitIdx = vtd_find_drhd_for_device(&gDmarInfo, segment, bus, dev, func);
	if (unitIdx < 0 || !gVtdUnits[unitIdx].present ||
	    gVtdUnits[unitIdx].ctx_va[bus] == NULL) {
		mutex_unlock(&gVtdLock);
		return ENODEV;
	}

	struct vtd_unit *u = &gVtdUnits[unitIdx];
	if (u->faulted || !u->translation_enabled) {
		mutex_unlock(&gVtdLock);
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
		mutex_unlock(&gVtdLock);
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
			mutex_unlock(&gVtdLock);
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
	mutex_unlock(&gVtdLock);
	return 0;
}
