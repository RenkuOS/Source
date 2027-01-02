/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * AMD-Vi (IVRS) kernel IOMMU driver for NVMM PCIe passthrough.
 */

#include <ACPI.h>
#include <KernelExport.h>
#include <OS.h>

#include <cpu.h>
#include <lock.h>
#include <vm/vm.h>
#include <vm/VMAddressSpace.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "nvmm_pt.h"
#include "nvmm_vtd_logic.h"
#include "nvmm_amdvi_logic.h"
}

#define AMDVI_SPIN_TIMEOUT_US	100000
#define AMDVI_PA_MAP_INIT_CAP	256U

struct amdvi_page_pool {
	struct vtd_pa_slot *slots;
	uint32_t capacity;
	uint32_t count;
	bool coherent;
};

struct amdvi_unit {
	bool present;
	bool translation_enabled;
	bool faulted;
	bool coherent;
	uint16_t segment;
	phys_addr_t reg_pa;
	area_id reg_area;
	volatile uint8_t *regs;
	uint64_t efr;
	uint8_t hats;

	/* Contiguous 2 MiB Device Table (65536 x 32-byte DTEs) */
	area_id devtab_area;
	struct amdvi_dte *devtab_va;
	phys_addr_t devtab_pa;

	/* 4 KiB Command Buffer + 4 KiB Event Log + 4 KiB Completion scratch */
	area_id cmd_area;
	struct amdvi_cmd *cmd_va;
	phys_addr_t cmd_pa;
	uint32_t cmd_tail;

	area_id evt_area;
	struct amdvi_event *evt_va;
	phys_addr_t evt_pa;
	uint32_t evt_head;

	area_id comp_area;
	volatile uint64_t *comp_va;
	phys_addr_t comp_pa;
	uint64_t comp_seq;

	uint32_t attached_devices;
};

struct nvmm_amdvi_domain {
	uint16_t domain_id;
	uint32_t attached_devices;
	mutex lock;
	struct amdvi_page_pool pool;
	struct amdvi_iopt iopt;
};

static mutex sAmdviLock = MUTEX_INITIALIZER("nvmm_amdvi");
static bool sAmdviInitialized = false;
static bool sAmdviAvailable = false;
static struct amdvi_ivrs_info sIvrsInfo;
static struct amdvi_unit sUnits[AMDVI_IVRS_MAX_IVHD];
static uint32_t sUnitCount = 0;
static uint32_t sAmdviFaultCount = 0;


static inline uint64_t
amdvi_mmio_read64(const struct amdvi_unit *u, uint32_t off)
{
	return *(const volatile uint64_t *)(u->regs + off);
}


static inline void
amdvi_mmio_write64(struct amdvi_unit *u, uint32_t off, uint64_t val)
{
	*(volatile uint64_t *)(u->regs + off) = val;
}


static status_t
amdvi_alloc_contig(const char *name, size_t size, area_id *area_out,
	void **va_out, phys_addr_t *pa_out)
{
	void *va = NULL;
	area_id area = create_area(name, &va, B_ANY_KERNEL_ADDRESS, size,
		B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (area < 0)
		return area;

	memset(va, 0, size);

	physical_entry entry;
	status_t st = get_memory_map(va, size, &entry, 1);
	if (st != B_OK || entry.size < size) {
		delete_area(area);
		return (st != B_OK) ? st : B_NO_MEMORY;
	}

	*area_out = area;
	*va_out = va;
	*pa_out = entry.address;
	return B_OK;
}


/* -------------------------------------------------------------------------- */
/* Page Pool (PA <-> VA lookup for amdvi_iopt via backward-shift hash table)  */
/* -------------------------------------------------------------------------- */

static bool
amdvi_pool_grow(struct amdvi_page_pool *pool)
{
	uint32_t new_cap = (pool->capacity == 0) ? AMDVI_PA_MAP_INIT_CAP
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


static int
amdvi_pool_alloc_page(void *ctx, uint64_t *pa_out, void **va_out)
{
	struct amdvi_page_pool *pool = (struct amdvi_page_pool *)ctx;
	if (pool->count * 2U >= pool->capacity) {
		if (!amdvi_pool_grow(pool))
			return -12;
	}

	area_id area = -1;
	void *va = NULL;
	phys_addr_t pa = 0;
	if (amdvi_alloc_contig("nvmm_amdvi_pt", B_PAGE_SIZE, &area, &va, &pa)
		!= B_OK)
		return -12;

	if (!vtd_pa_table_insert(pool->slots, pool->capacity, (uint64_t)pa, va,
		(int64_t)area)) {
		delete_area(area);
		return -12;
	}
	pool->count++;
	*pa_out = (uint64_t)pa;
	*va_out = va;
	return 0;
}


static void
amdvi_pool_free_page(void *ctx, uint64_t pa, void *va)
{
	struct amdvi_page_pool *pool = (struct amdvi_page_pool *)ctx;
	(void)va;
	int64_t cookie = -1;
	if (vtd_pa_table_remove(pool->slots, pool->capacity, pa, &cookie)) {
		if (pool->count > 0)
			pool->count--;
		if (cookie >= 0)
			delete_area((area_id)cookie);
	}
}


static void *
amdvi_pool_pa_to_va(void *ctx, uint64_t pa)
{
	struct amdvi_page_pool *pool = (struct amdvi_page_pool *)ctx;
	return vtd_pa_table_lookup(pool->slots, pool->capacity, pa);
}


static void
amdvi_clflush_range(const void *va, size_t len)
{
	uintptr_t start = (uintptr_t)va & ~63ULL;
	uintptr_t end = (uintptr_t)va + len;
	for (uintptr_t p = start; p < end; p += 64) {
		asm volatile("clflush (%0)" :: "r"(p) : "memory");
	}
	asm volatile("mfence" ::: "memory");
}


static void
amdvi_pool_clflush(void *ctx, void *va, size_t len)
{
	struct amdvi_page_pool *pool = (struct amdvi_page_pool *)ctx;
	if (!pool->coherent)
		amdvi_clflush_range(va, len);
}


/* -------------------------------------------------------------------------- */
/* Command Buffer Submission & Event Log Draining                             */
/* -------------------------------------------------------------------------- */

static int
amdvi_cmd_enqueue(struct amdvi_unit *u, const struct amdvi_cmd *cmd)
{
	uint32_t next_tail = amdvi_ring_next_offset(u->cmd_tail);

	/* Wait if command ring is full (next_tail == head) */
	bigtime_t deadline = system_time() + AMDVI_SPIN_TIMEOUT_US;
	for (;;) {
		uint32_t head = (uint32_t)(amdvi_mmio_read64(u, AMDVI_REG_CMDBUF_HEAD)
			& AMDVI_RING_MASK);
		if (next_tail != head)
			break;
		if (system_time() >= deadline)
			return ETIMEDOUT;
		cpu_pause();
	}

	uint32_t idx = u->cmd_tail / 16U;
	u->cmd_va[idx].q[0] = cmd->q[0];
	u->cmd_va[idx].q[1] = cmd->q[1];
	if (!u->coherent)
		amdvi_clflush_range(&u->cmd_va[idx], sizeof(u->cmd_va[idx]));
	else
		asm volatile("mfence" ::: "memory");

	u->cmd_tail = next_tail;
	amdvi_mmio_write64(u, AMDVI_REG_CMDBUF_TAIL, (uint64_t)u->cmd_tail);
	return 0;
}


static int
amdvi_cmd_wait_completion(struct amdvi_unit *u)
{
	uint64_t target = ++u->comp_seq;
	if (!u->coherent)
		amdvi_clflush_range((const void *)u->comp_va, sizeof(*u->comp_va));

	struct amdvi_cmd wait_cmd = amdvi_cmd_completion_wait(
		(uint64_t)u->comp_pa, target, true, true);
	int err = amdvi_cmd_enqueue(u, &wait_cmd);
	if (err != 0)
		return err;

	bigtime_t deadline = system_time() + AMDVI_SPIN_TIMEOUT_US;
	for (;;) {
		if (!u->coherent) {
			amdvi_clflush_range((const void *)u->comp_va,
				sizeof(*u->comp_va));
		}
		if (*u->comp_va == target)
			break;
		if (system_time() >= deadline) {
			dprintf("nvmm_amdvi: completion wait timed out (seq=%" B_PRIu64
				", got=%" B_PRIu64 ")\n", target, *u->comp_va);
			return ETIMEDOUT;
		}
		cpu_pause();
	}
	return 0;
}


static void
amdvi_drain_events(struct amdvi_unit *u)
{
	if (!u->present || !u->translation_enabled || u->evt_va == NULL)
		return;

	uint32_t tail = (uint32_t)(amdvi_mmio_read64(u, AMDVI_REG_EVTLOG_TAIL)
		& AMDVI_RING_MASK);
	uint32_t head = u->evt_head;
	uint32_t drained = 0;

	while (head != tail && drained < AMDVI_RING_ENTRIES) {
		struct amdvi_event_decoded ev;
		memset(&ev, 0, sizeof(ev));
		amdvi_decode_event(&u->evt_va[head / 16U], &ev);
		sAmdviFaultCount++;
		dprintf("nvmm_amdvi: event code=%#x devid=%02x:%02x.%u dom=%u "
			"rw=%c addr=%#" B_PRIx64 "\n",
			ev.code, (ev.devid >> 8) & 0xFFU, (ev.devid >> 3) & 0x1FU,
			ev.devid & 0x7U, ev.domain_id, ev.is_write ? 'W' : 'R',
			ev.address);
		head = amdvi_ring_next_offset(head);
		drained++;
	}

	if (drained > 0) {
		u->evt_head = head;
		amdvi_mmio_write64(u, AMDVI_REG_EVTLOG_HEAD, (uint64_t)u->evt_head);
	}

	uint64_t sts = amdvi_mmio_read64(u, AMDVI_REG_STATUS);
	if ((sts & (AMDVI_STS_EVT_OVERFLOW | AMDVI_STS_EVT_LOG_INT)) != 0) {
		amdvi_mmio_write64(u, AMDVI_REG_STATUS,
			AMDVI_STS_EVT_OVERFLOW | AMDVI_STS_EVT_LOG_INT);
	}
}


static int
amdvi_enable_unit_translation(struct amdvi_unit *u)
{
	if (u->faulted)
		return EIO;
	if (u->translation_enabled)
		return 0;

	/* Pre-populate all 65536 DTEs with Pass-Through so host DMA stays live */
	struct amdvi_dte pt = amdvi_encode_dte_passthrough(
		AMDVI_DOMAIN_ID_PASSTHROUGH);
	for (uint32_t i = 0; i < AMDVI_DEVTAB_ENTRIES; i++)
		u->devtab_va[i] = pt;
	if (!u->coherent)
		amdvi_clflush_range(u->devtab_va, AMDVI_DEVTAB_BYTES);
	else
		asm volatile("mfence" ::: "memory");

	/* Disable control bits before programming base registers */
	amdvi_mmio_write64(u, AMDVI_REG_CONTROL, 0);

	/* Clear any firmware-programmed Exclusion Range so DMA cannot bypass IOPT */
	uint64_t excl_base = amdvi_mmio_read64(u, AMDVI_REG_EXCL_BASE);
	if ((excl_base & AMDVI_EXCL_BASE_EN) != 0) {
		dprintf("nvmm_amdvi: clearing firmware exclusion range base=%#"
			B_PRIx64 " on unit seg=%u\n", excl_base, u->segment);
		amdvi_mmio_write64(u, AMDVI_REG_EXCL_BASE, 0);
		amdvi_mmio_write64(u, AMDVI_REG_EXCL_LIMIT, 0);
		if ((amdvi_mmio_read64(u, AMDVI_REG_EXCL_BASE)
			& AMDVI_EXCL_BASE_EN) != 0) {
			dprintf("nvmm_amdvi: firmware exclusion range locked enabled; "
				"refusing passthrough\n");
			u->faulted = true;
			return EIO;
		}
	}

	uint64_t devtab_reg = ((uint64_t)u->devtab_pa & AMDVI_DTE0_PTROOT_MASK)
		| (uint64_t)AMDVI_DEVTAB_SIZE_FIELD;
	uint64_t cmd_reg = ((uint64_t)u->cmd_pa & AMDVI_DTE0_PTROOT_MASK)
		| ((uint64_t)AMDVI_RING_LEN_CODE << 56);
	uint64_t evt_reg = ((uint64_t)u->evt_pa & AMDVI_DTE0_PTROOT_MASK)
		| ((uint64_t)AMDVI_RING_LEN_CODE << 56);

	amdvi_mmio_write64(u, AMDVI_REG_DEVTAB_BASE, devtab_reg);
	amdvi_mmio_write64(u, AMDVI_REG_CMDBUF_BASE, cmd_reg);
	amdvi_mmio_write64(u, AMDVI_REG_EVTLOG_BASE, evt_reg);

	u->cmd_tail = 0;
	u->evt_head = 0;
	amdvi_mmio_write64(u, AMDVI_REG_CMDBUF_HEAD, 0);
	amdvi_mmio_write64(u, AMDVI_REG_CMDBUF_TAIL, 0);
	amdvi_mmio_write64(u, AMDVI_REG_EVTLOG_HEAD, 0);
	amdvi_mmio_write64(u, AMDVI_REG_EVTLOG_TAIL, 0);

	/* Enable IOMMU + Command Buffer + Event Log (+ Coherent only if supported) */
	uint64_t ctrl = AMDVI_CTRL_IOMMU_EN | AMDVI_CTRL_CMD_BUF_EN
		| AMDVI_CTRL_EVT_LOG_EN;
	if (u->coherent)
		ctrl |= AMDVI_CTRL_COHERENT;
	amdvi_mmio_write64(u, AMDVI_REG_CONTROL, ctrl);

	struct amdvi_cmd inv_all = amdvi_cmd_inv_iommu_all();
	int err = amdvi_cmd_enqueue(u, &inv_all);
	if (err == 0)
		err = amdvi_cmd_wait_completion(u);
	if (err != 0) {
		u->faulted = true;
		return err;
	}

	u->translation_enabled = true;
	dprintf("nvmm_amdvi: translation enabled on unit seg=%u mmio=%#"
		B_PRIxPHYSADDR "\n", u->segment, u->reg_pa);
	return 0;
}


static void
amdvi_free_unit_resources(struct amdvi_unit *u)
{
	if (u->comp_area >= 0) {
		delete_area(u->comp_area);
		u->comp_area = -1;
		u->comp_va = NULL;
	}
	if (u->evt_area >= 0) {
		delete_area(u->evt_area);
		u->evt_area = -1;
		u->evt_va = NULL;
	}
	if (u->cmd_area >= 0) {
		delete_area(u->cmd_area);
		u->cmd_area = -1;
		u->cmd_va = NULL;
	}
	if (u->devtab_area >= 0) {
		delete_area(u->devtab_area);
		u->devtab_area = -1;
		u->devtab_va = NULL;
	}
	if (u->reg_area >= 0) {
		delete_area(u->reg_area);
		u->reg_area = -1;
		u->regs = NULL;
	}
}


/* -------------------------------------------------------------------------- */
/* Public Kernel AMD-Vi API                                                   */
/* -------------------------------------------------------------------------- */

extern "C" int
nvmm_amdvi_init(void)
{
	mutex_lock(&sAmdviLock);
	if (sAmdviInitialized) {
		mutex_unlock(&sAmdviLock);
		return 0;
	}
	sAmdviInitialized = true;
	sAmdviAvailable = false;
	sUnitCount = 0;
	memset(&sIvrsInfo, 0, sizeof(sIvrsInfo));
	memset(sUnits, 0, sizeof(sUnits));
	for (uint32_t i = 0; i < AMDVI_IVRS_MAX_IVHD; i++) {
		sUnits[i].reg_area = -1;
		sUnits[i].devtab_area = -1;
		sUnits[i].cmd_area = -1;
		sUnits[i].evt_area = -1;
		sUnits[i].comp_area = -1;
	}

	acpi_module_info *acpi = NULL;
	if (get_module(B_ACPI_MODULE_NAME, (module_info **)&acpi) != B_OK ||
	    acpi == NULL) {
		mutex_unlock(&sAmdviLock);
		return 0;
	}

	void *ivrsTable = NULL;
	status_t st = acpi->get_table("IVRS", 0, &ivrsTable);
	put_module(B_ACPI_MODULE_NAME);
	if (st != B_OK || ivrsTable == NULL) {
		mutex_unlock(&sAmdviLock);
		return 0;
	}

	uint32_t tableLen = amdvi_rd32((const uint8_t *)ivrsTable + 4);
	if (tableLen < AMDVI_IVRS_HDR_SIZE || tableLen > 65536U ||
	    amdvi_parse_ivrs(ivrsTable, tableLen, &sIvrsInfo) != 0) {
		dprintf("nvmm_amdvi: invalid ACPI IVRS table\n");
		mutex_unlock(&sAmdviLock);
		return 0;
	}

	for (uint32_t i = 0; i < sIvrsInfo.ivhd_count; i++) {
		struct amdvi_unit *u = &sUnits[i];
		u->segment = sIvrsInfo.ivhds[i].segment;
		u->coherent = (sIvrsInfo.ivhds[i].flags & AMDVI_IVHD_FLAG_COHERENT) != 0;
		u->reg_pa = (phys_addr_t)sIvrsInfo.ivhds[i].mmio_base;

		void *regVa = NULL;
		u->reg_area = map_physical_memory("nvmm_amdvi_regs", u->reg_pa,
			AMDVI_MMIO_SIZE, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &regVa);
		if (u->reg_area < 0) {
			dprintf("nvmm_amdvi: IVHD %u map_physical_memory(%#"
				B_PRIxPHYSADDR ") failed: %" B_PRId32 "\n",
				i, u->reg_pa, u->reg_area);
			continue;
		}
		u->regs = (volatile uint8_t *)regVa;

		u->efr = amdvi_mmio_read64(u, AMDVI_REG_EFR);
		if (u->efr == ~0ULL) {
			amdvi_free_unit_resources(u);
			continue;
		}
		u->hats = (uint8_t)((u->efr & AMDVI_EFR_HATS_MASK)
			>> AMDVI_EFR_HATS_SHIFT);
		if (u->hats > 2U) {
			dprintf("nvmm_amdvi: IVHD %u unsupported HATS=%u; skipping\n",
				i, u->hats);
			amdvi_free_unit_resources(u);
			continue;
		}

		void *va = NULL;
		if (amdvi_alloc_contig("nvmm_amdvi_devtab", AMDVI_DEVTAB_BYTES,
				&u->devtab_area, &va, &u->devtab_pa) != B_OK) {
			amdvi_free_unit_resources(u);
			continue;
		}
		u->devtab_va = (struct amdvi_dte *)va;

		if (amdvi_alloc_contig("nvmm_amdvi_cmd", AMDVI_RING_BYTES,
				&u->cmd_area, &va, &u->cmd_pa) != B_OK) {
			amdvi_free_unit_resources(u);
			continue;
		}
		u->cmd_va = (struct amdvi_cmd *)va;

		if (amdvi_alloc_contig("nvmm_amdvi_evt", AMDVI_RING_BYTES,
				&u->evt_area, &va, &u->evt_pa) != B_OK) {
			amdvi_free_unit_resources(u);
			continue;
		}
		u->evt_va = (struct amdvi_event *)va;

		if (amdvi_alloc_contig("nvmm_amdvi_comp", B_PAGE_SIZE,
				&u->comp_area, &va, &u->comp_pa) != B_OK) {
			amdvi_free_unit_resources(u);
			continue;
		}
		u->comp_va = (volatile uint64_t *)va;
		u->present = true;
		sUnitCount++;
	}

	sAmdviAvailable = (sUnitCount > 0);
	if (sAmdviAvailable) {
		dprintf("nvmm_amdvi: discovered %u AMD-Vi IVHD unit(s) "
			"(PA=%u bits, VA=%u bits)\n",
			sUnitCount, sIvrsInfo.pa_size, sIvrsInfo.va_size);
	}
	mutex_unlock(&sAmdviLock);
	return 0;
}


extern "C" void
nvmm_amdvi_fini(void)
{
	mutex_lock(&sAmdviLock);
	for (uint32_t i = 0; i < AMDVI_IVRS_MAX_IVHD; i++) {
		struct amdvi_unit *u = &sUnits[i];
		if (!u->present)
			continue;
		bool canFree = (u->attached_devices == 0);
		if (u->translation_enabled) {
			amdvi_mmio_write64(u, AMDVI_REG_CONTROL, 0);
			bool stopped = false;
			for (uint32_t poll = 0; poll < 10000; poll++) {
				uint64_t sts = amdvi_mmio_read64(u, AMDVI_REG_STATUS);
				if ((sts & (AMDVI_STS_CMD_BUF_RUN | AMDVI_STS_EVT_LOG_RUN))
					== 0) {
					stopped = true;
					break;
				}
				spin(10);
			}
			if (stopped)
				u->translation_enabled = false;
			else
				canFree = false;
		}
		if (canFree)
			amdvi_free_unit_resources(u);
		else {
			dprintf("nvmm_amdvi: IVHD %u retaining DMA tables until reset "
				"(te=%u attached=%u)\n", i, u->translation_enabled ? 1U : 0U,
				u->attached_devices);
		}
		u->present = false;
	}
	sUnitCount = 0;
	sAmdviAvailable = false;
	sAmdviInitialized = false;
	mutex_unlock(&sAmdviLock);
}


extern "C" void
nvmm_amdvi_quiesce_all(void)
{
	for (uint32_t i = 0; i < AMDVI_IVRS_MAX_IVHD; i++) {
		struct amdvi_unit *u = &sUnits[i];
		if (!u->present || u->regs == NULL || !u->translation_enabled)
			continue;
		amdvi_mmio_write64(u, AMDVI_REG_CONTROL, 0);
		u->translation_enabled = false;
	}
}


extern "C" bool
nvmm_amdvi_is_available(void)
{
	mutex_lock(&sAmdviLock);
	bool avail = sAmdviAvailable;
	mutex_unlock(&sAmdviLock);
	return avail;
}


extern "C" void
nvmm_amdvi_get_info(struct nvmm_ioc_iommu_info *info)
{
	memset(info, 0, sizeof(*info));
	mutex_lock(&sAmdviLock);
	info->available = sAmdviAvailable ? NVMM_IOMMU_AMD_VI : NVMM_IOMMU_NONE;
	info->drhd_count = sUnitCount;
	info->host_addr_width = sIvrsInfo.pa_size;
	info->agaw_bits = 48U;
	info->snoop_coherent = (sUnitCount > 0) ? 1U : 0U;
	info->passthrough_supported = sAmdviAvailable ? 1U : 0U;
	for (uint32_t i = 0; i < AMDVI_IVRS_MAX_IVHD; i++) {
		if (!sUnits[i].present)
			continue;
		if (!sUnits[i].coherent)
			info->snoop_coherent = 0U;
		if (sUnits[i].translation_enabled)
			info->enabled = 1U;
	}
	info->fault_count = sAmdviFaultCount;
	mutex_unlock(&sAmdviLock);
}


extern "C" struct nvmm_amdvi_domain *
nvmm_amdvi_domain_create(uint16_t domain_id)
{
	mutex_lock(&sAmdviLock);
	bool avail = sAmdviAvailable;
	bool coherent = true;
	for (uint32_t i = 0; i < AMDVI_IVRS_MAX_IVHD; i++) {
		if (sUnits[i].present && !sUnits[i].coherent)
			coherent = false;
	}
	mutex_unlock(&sAmdviLock);
	if (!avail || domain_id < AMDVI_DOMAIN_ID_FIRST_VM)
		return NULL;

	struct nvmm_amdvi_domain *dom = (struct nvmm_amdvi_domain *)calloc(1,
		sizeof(*dom));
	if (dom == NULL)
		return NULL;

	dom->domain_id = domain_id;
	dom->pool.coherent = coherent;
	mutex_init(&dom->lock, "nvmm_amdvi_domain");

	struct amdvi_page_ops ops;
	ops.alloc_page = amdvi_pool_alloc_page;
	ops.free_page = amdvi_pool_free_page;
	ops.pa_to_va = amdvi_pool_pa_to_va;
	ops.clflush = coherent ? NULL : amdvi_pool_clflush;
	ops.ctx = &dom->pool;

	if (amdvi_iopt_init(&dom->iopt, true, &ops) != 0) {
		free(dom->pool.slots);
		mutex_destroy(&dom->lock);
		free(dom);
		return NULL;
	}
	return dom;
}


extern "C" void
nvmm_amdvi_domain_destroy(struct nvmm_amdvi_domain *dom)
{
	if (dom == NULL)
		return;
	mutex_lock(&sAmdviLock);
	uint32_t attached = dom->attached_devices;
	mutex_unlock(&sAmdviLock);
	if (attached != 0) {
		dprintf("nvmm_amdvi: refusing to free IOPT for domain %u with %u "
			"attached device(s); retaining until reset\n",
			dom->domain_id, attached);
		return;
	}
	(void)nvmm_amdvi_domain_flush(dom);
	mutex_lock(&dom->lock);
	amdvi_iopt_destroy(&dom->iopt);
	free(dom->pool.slots);
	dom->pool.slots = NULL;
	mutex_unlock(&dom->lock);
	mutex_destroy(&dom->lock);
	free(dom);
}


extern "C" int
nvmm_amdvi_domain_map_page(struct nvmm_amdvi_domain *dom, gpaddr_t gpa,
	paddr_t hpa, bool read_ok, bool write_ok)
{
	if (dom == NULL)
		return EINVAL;
	mutex_lock(&dom->lock);
	int rc = amdvi_iopt_map_page(&dom->iopt, (uint64_t)gpa, (uint64_t)hpa,
		read_ok, write_ok);
	mutex_unlock(&dom->lock);
	return (rc == 0) ? 0 : (rc == -12 ? ENOMEM : EINVAL);
}


extern "C" int
nvmm_amdvi_domain_unmap_page(struct nvmm_amdvi_domain *dom, gpaddr_t gpa)
{
	if (dom == NULL)
		return EINVAL;
	mutex_lock(&dom->lock);
	int rc = amdvi_iopt_unmap_page(&dom->iopt, (uint64_t)gpa);
	mutex_unlock(&dom->lock);
	return (rc == 0) ? 0 : ENOENT;
}


extern "C" int
nvmm_amdvi_domain_flush(struct nvmm_amdvi_domain *dom)
{
	if (dom == NULL)
		return EINVAL;
	mutex_lock(&sAmdviLock);
	struct amdvi_cmd inv = amdvi_cmd_inv_iommu_pages(dom->domain_id, 0,
		true, true);
	int error = 0;
	for (uint32_t i = 0; i < AMDVI_IVRS_MAX_IVHD; i++) {
		struct amdvi_unit *u = &sUnits[i];
		if (!u->present)
			continue;
		if (u->faulted) {
			error = EIO;
			break;
		}
		if (!u->translation_enabled)
			continue;
		error = amdvi_cmd_enqueue(u, &inv);
		if (error == 0)
			error = amdvi_cmd_wait_completion(u);
		if (error != 0) {
			u->faulted = true;
			break;
		}
	}
	mutex_unlock(&sAmdviLock);
	return error;
}


static void
amdvi_write_dte_safe(struct amdvi_unit *u, uint16_t devid,
	const struct amdvi_dte *dte)
{
	struct amdvi_dte *slot = &u->devtab_va[devid];
	/* Clear V bit first before updating upper qwords */
	slot->q[0] = 0;
	if (!u->coherent)
		amdvi_clflush_range(slot, sizeof(*slot));
	else
		asm volatile("mfence" ::: "memory");
	slot->q[3] = dte->q[3];
	slot->q[2] = dte->q[2];
	slot->q[1] = dte->q[1];
	if (!u->coherent)
		amdvi_clflush_range(slot, sizeof(*slot));
	else
		asm volatile("mfence" ::: "memory");
	slot->q[0] = dte->q[0];
	if (!u->coherent)
		amdvi_clflush_range(slot, sizeof(*slot));
	else
		asm volatile("mfence" ::: "memory");
}


static int
amdvi_invalidate_requester(struct amdvi_unit *u, uint16_t devid, uint16_t domain)
{
	if (u->faulted)
		return EIO;

	struct amdvi_cmd inv_dte = amdvi_cmd_inv_devtab_entry(devid);
	struct amdvi_cmd inv_pg = amdvi_cmd_inv_iommu_pages(domain, 0, true, true);
	int error = amdvi_cmd_enqueue(u, &inv_dte);
	if (error == 0)
		error = amdvi_cmd_enqueue(u, &inv_pg);
	if (error == 0)
		error = amdvi_cmd_wait_completion(u);
	if (error != 0)
		u->faulted = true;
	return error;
}


static int
amdvi_check_device_locked(uint16_t segment, uint8_t bus, uint8_t dev,
	uint8_t func, struct amdvi_unit **unit, uint16_t *effective_devid)
{
	if (!sAmdviAvailable)
		return ENODEV;

	uint16_t orig_devid = amdvi_make_devid(bus, dev, func);
	uint16_t devid = orig_devid;
	int index = amdvi_find_ivhd_for_device(&sIvrsInfo, segment, bus, dev,
		func, &devid);
	if (index < 0 || !sUnits[index].present)
		return ENODEV;
	if (amdvi_requester_has_ivmd_seg(&sIvrsInfo, segment, bus, dev, func,
		devid))
		return EPERM;
	if (devid != orig_devid && amdvi_alias_is_shared(&sIvrsInfo, segment,
		bus, dev, func, devid)) {
		return EPERM;
	}

	struct amdvi_unit *u = &sUnits[index];
	if (u->faulted)
		return EIO;
	if (!u->translation_enabled
		&& (amdvi_mmio_read64(u, AMDVI_REG_CONTROL) & AMDVI_CTRL_IOMMU_EN) != 0) {
		return EBUSY; // Do not replace firmware-owned translation.
	}
	if (u->translation_enabled && (amdvi_dte_is_translated(&u->devtab_va[devid])
		|| (devid != orig_devid
			&& amdvi_dte_is_translated(&u->devtab_va[orig_devid])))) {
		return EBUSY;
	}

	*unit = u;
	*effective_devid = devid;
	return 0;
}


extern "C" int
nvmm_amdvi_check_device(uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func)
{
	struct amdvi_unit *unit;
	uint16_t effective_devid;
	mutex_lock(&sAmdviLock);
	int error = amdvi_check_device_locked(segment, bus, dev, func, &unit,
		&effective_devid);
	mutex_unlock(&sAmdviLock);
	return error;
}


extern "C" int
nvmm_amdvi_attach_device(struct nvmm_amdvi_domain *dom, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func, nvmm_iommu_quiesce_func quiesce,
	void *cookie, bool *uncertain)
{
	*uncertain = false;
	if (dom == NULL || quiesce == NULL)
		return EINVAL;

	mutex_lock(&sAmdviLock);
	struct amdvi_unit *u;
	uint16_t eff_devid;
	int err = amdvi_check_device_locked(segment, bus, dev, func, &u, &eff_devid);
	if (err == 0)
		err = quiesce(cookie);
	if (err != 0) {
		mutex_unlock(&sAmdviLock);
		return err;
	}

	*uncertain = true;
	err = amdvi_enable_unit_translation(u);
	if (err == 0) {
		uint16_t orig_devid = amdvi_make_devid(bus, dev, func);
		struct amdvi_dte deny;
		memset(&deny, 0, sizeof(deny));
		deny.q[0] = AMDVI_DTE0_V;
		struct amdvi_dte dte = amdvi_encode_dte_translated(
			dom->iopt.root_pa, dom->domain_id);
		amdvi_write_dte_safe(u, eff_devid, &deny);
		err = amdvi_invalidate_requester(u, eff_devid,
			AMDVI_DOMAIN_ID_PASSTHROUGH);
		if (err == 0) {
			amdvi_write_dte_safe(u, eff_devid, &dte);
			err = amdvi_invalidate_requester(u, eff_devid, dom->domain_id);
		}
		if (err == 0 && eff_devid != orig_devid) {
			amdvi_write_dte_safe(u, orig_devid, &deny);
			err = amdvi_invalidate_requester(u, orig_devid,
				AMDVI_DOMAIN_ID_PASSTHROUGH);
			if (err == 0) {
				amdvi_write_dte_safe(u, orig_devid, &dte);
				err = amdvi_invalidate_requester(u, orig_devid, dom->domain_id);
			}
		}
	}
	if (err == 0) {
		u->attached_devices++;
		dom->attached_devices++;
		*uncertain = false;
	} else
		u->faulted = true;

	mutex_unlock(&sAmdviLock);
	return err;
}


extern "C" int
nvmm_amdvi_detach_device(struct nvmm_amdvi_domain *dom, uint16_t segment,
	uint8_t bus, uint8_t dev, uint8_t func)
{
	if (dom == NULL)
		return EINVAL;

	mutex_lock(&sAmdviLock);
	uint16_t eff_devid = amdvi_make_devid(bus, dev, func);
	int unitIdx = amdvi_find_ivhd_for_device(&sIvrsInfo, segment, bus, dev,
		func, &eff_devid);
	if (unitIdx < 0 || !sUnits[unitIdx].present) {
		mutex_unlock(&sAmdviLock);
		return ENODEV;
	}

	struct amdvi_unit *u = &sUnits[unitIdx];
	if (u->faulted || !u->translation_enabled) {
		mutex_unlock(&sAmdviLock);
		return EIO;
	}
	amdvi_drain_events(u);

	// Revoke and confirm the VM context before publishing host passthrough.
	uint16_t orig_devid = amdvi_make_devid(bus, dev, func);
	struct amdvi_dte deny = {};
	deny.q[0] = AMDVI_DTE0_V;
	amdvi_write_dte_safe(u, eff_devid, &deny);
	int error = amdvi_invalidate_requester(u, eff_devid, dom->domain_id);
	if (error == 0 && eff_devid != orig_devid) {
		amdvi_write_dte_safe(u, orig_devid, &deny);
		error = amdvi_invalidate_requester(u, orig_devid, dom->domain_id);
	}
	if (error == 0) {
		struct amdvi_dte pt = amdvi_encode_dte_passthrough(
			AMDVI_DOMAIN_ID_PASSTHROUGH);
		amdvi_write_dte_safe(u, eff_devid, &pt);
		error = amdvi_invalidate_requester(u, eff_devid,
			AMDVI_DOMAIN_ID_PASSTHROUGH);
		if (error == 0 && eff_devid != orig_devid) {
			amdvi_write_dte_safe(u, orig_devid, &pt);
			error = amdvi_invalidate_requester(u, orig_devid,
				AMDVI_DOMAIN_ID_PASSTHROUGH);
		}
	}
	if (error != 0) {
		mutex_unlock(&sAmdviLock);
		return error;
	}

	if (u->attached_devices > 0)
		u->attached_devices--;
	if (dom->attached_devices > 0)
		dom->attached_devices--;
	mutex_unlock(&sAmdviLock);
	return 0;
}
