/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2022 The Haiku Project
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Distributed under the terms of the MIT License.
 *
 * Lock hierarchy:
 *   vioapic->lock -> mach->irq_lock (never acquires vcpu->lock).
 */

#ifndef __HAIKU__
#include <sys/cdefs.h>
#include <sys/param.h>
#include <sys/systm.h>
#endif

#include <errno.h>
#include <string.h>

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_irqchip.h"
#include "nvmm_ioctl.h"

struct nvmm_vioapic *
nvmm_vioapic_create(struct nvmm_machine *mach)
{
	struct nvmm_vioapic *vioapic;

	(void)mach;

	vioapic = os_mem_zalloc(sizeof(*vioapic));
	if (vioapic == NULL)
		return NULL;

	vioapic->present = true;
	for (int i = 0; i < VIOAPIC_RTE_CNT; i++)
		vioapic->rtes[i] = VIOAPIC_RTE_MASK;
	os_spinlock_init(&vioapic->lock);

	return vioapic;
}

void
nvmm_vioapic_destroy(struct nvmm_vioapic *vioapic)
{
	if (vioapic == NULL)
		return;

	os_spinlock_destroy(&vioapic->lock);
	os_mem_free(vioapic, sizeof(*vioapic));
}

static void
nvmm_vioapic_inject(struct nvmm_machine *mach, struct nvmm_cpu *cur_vcpu,
    uint64_t rte)
{
	uint8_t vector = (uint8_t)(rte & NVMM_VIOAPIC_RTE_VECTOR_MASK);
	uint8_t dest = (uint8_t)(rte >> NVMM_VIOAPIC_RTE_DEST_SHIFT);
	uint8_t dest_mode = (rte & NVMM_VIOAPIC_RTE_DESTMODE) ? 1U : 0U;
	uint8_t wake_ids[NVMM_MAX_VCPUS];
	size_t nwakes = 0;
	int16_t kicks[NVMM_MAX_VCPUS];
	size_t nkicks = 0;
	os_irq_state_t irq_st;

	if (mach == NULL || vector < 16U
	    || !nvmm_vioapic_rte_delmode_supported(rte))
		return;

	os_spinlock_lock(&mach->irq_lock, irq_st);
	for (nvmm_cpuid_t i = 0; i < NVMM_MAX_VCPUS; i++) {
		struct nvmm_cpu *target = &mach->cpus[i];

		if (!target->present || target->vlapic == NULL ||
		    !target->vlapic->present || target->vlapic->dying) {
			continue;
		}

		if (!nvmm_vioapic_dest_matches(dest, dest_mode, i))
			continue;

		nvmm_vlapic_set_irr_locked(target->vlapic, vector);

		if (cur_vcpu == NULL || i != cur_vcpu->cpuid) {
			wake_ids[nwakes++] = (uint8_t)i;
			int hcpu = __atomic_load_n(&target->hcpu_last,
			    __ATOMIC_ACQUIRE);
			if (hcpu >= 0 && hcpu <= INT16_MAX)
				kicks[nkicks++] = (int16_t)hcpu;
		}

		/* Physical unicast targets a single APIC ID. */
		if (dest_mode == 0U && dest != 0xFFU)
			break;
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	for (size_t w = 0; w < nwakes; w++)
		nvmm_vcpu_wake_hlt(&mach->cpus[wake_ids[w]]);
	for (size_t k = 0; k < nkicks; k++)
		nvmm_vcpu_kick_hcpu(kicks[k]);
}

static bool
nvmm_vioapic_write_locked(struct nvmm_vioapic *vioapic, uint32_t reg,
    uint32_t val, uint64_t *inject_rte)
{
	*inject_rte = 0;

	if (reg == VIOAPIC_REG_ID) {
		vioapic->id = val & 0x0F000000U;
		return false;
	}

	if (reg >= VIOAPIC_REG_RTE_BASE &&
	    reg < VIOAPIC_REG_RTE_BASE + (VIOAPIC_RTE_CNT * 2)) {
		uint8_t idx = (uint8_t)((reg - VIOAPIC_REG_RTE_BASE) / 2U);
		uint64_t *rte = &vioapic->rtes[idx];

		if ((reg & 1U) != 0) {
			*rte = (*rte & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
			return false;
		}

		bool should_inject = false;
		bool pin_high = (vioapic->irr & (1U << idx)) != 0;
		*rte = nvmm_vioapic_rte_write_lo(*rte, val, pin_high,
		    &should_inject);
		if (should_inject) {
			*inject_rte = *rte;
			return true;
		}
	}

	return false;
}

static uint32_t
nvmm_vioapic_read_locked(const struct nvmm_vioapic *vioapic, uint32_t reg)
{
	if (reg == VIOAPIC_REG_ID)
		return vioapic->id;
	if (reg == VIOAPIC_REG_VER)
		return 0x00170020U;	/* Version 0x20, Max RTE 23 (0x17) */
	if (reg == VIOAPIC_REG_ARB)
		return 0;

	if (reg >= VIOAPIC_REG_RTE_BASE &&
	    reg < VIOAPIC_REG_RTE_BASE + (VIOAPIC_RTE_CNT * 2)) {
		uint8_t idx = (uint8_t)((reg - VIOAPIC_REG_RTE_BASE) / 2U);
		if ((reg & 1U) != 0)
			return (uint32_t)(vioapic->rtes[idx] >> 32);
		return (uint32_t)vioapic->rtes[idx];
	}

	return 0;
}

int
nvmm_vioapic_handle_mmio(struct nvmm_machine *mach, gpaddr_t gpa, bool is_write,
    void *data, size_t size)
{
	struct nvmm_vioapic *vioapic;
	os_irq_state_t st;
	uint64_t offset;
	uint32_t val = 0;
	uint32_t out = 0;
	uint64_t inject_rte = 0;
	bool should_inject = false;

	if (mach == NULL || mach->vioapic == NULL || !mach->vioapic->present ||
	    data == NULL) {
		return EINVAL;
	}

	if (gpa < VIOAPIC_BASE || size != 4)
		return EINVAL;

	offset = gpa - VIOAPIC_BASE;
	if ((offset & 3) != 0)
		return EINVAL;

	if (is_write)
		memcpy(&val, data, sizeof(val));

	vioapic = mach->vioapic;

	if (offset == VIOAPIC_EOIR) {
		if (is_write)
			nvmm_vioapic_eoi(mach, NULL, (uint8_t)(val & 0xFFU));
		else
			memcpy(data, &out, sizeof(out));
		return 0;
	}

	os_spinlock_lock(&vioapic->lock, st);
	switch (offset) {
	case VIOAPIC_IOREGSEL:
		if (is_write)
			vioapic->ioregsel = val;
		else
			out = vioapic->ioregsel;
		break;

	case VIOAPIC_IOWIN:
		if (is_write) {
			should_inject = nvmm_vioapic_write_locked(vioapic,
			    vioapic->ioregsel, val, &inject_rte);
		} else {
			out = nvmm_vioapic_read_locked(vioapic,
			    vioapic->ioregsel);
		}
		break;

	default:
		os_spinlock_unlock(&vioapic->lock, st);
		return EINVAL;
	}
	os_spinlock_unlock(&vioapic->lock, st);

	if (!is_write)
		memcpy(data, &out, sizeof(out));

	if (should_inject)
		nvmm_vioapic_inject(mach, NULL, inject_rte);

	return 0;
}

int
nvmm_vioapic_ioctl(struct nvmm_machine *mach, unsigned long cmd, void *data)
{
	struct nvmm_ioc_ioapic_ctrl *args = data;
	struct nvmm_vioapic *vioapic;
	os_irq_state_t st;
	uint64_t inject_rte = 0;
	bool should_inject = false;

	if (cmd != NVMM_IOC_IOAPIC_CTRL || args == NULL)
		return EINVAL;

	if (mach == NULL || mach->vioapic == NULL || !mach->vioapic->present)
		return EINVAL;

	if (args->write && args->reg == VIOAPIC_EOIR) {
		nvmm_vioapic_eoi(mach, NULL, (uint8_t)(args->val & 0xFFU));
		return 0;
	}

	vioapic = mach->vioapic;
	os_spinlock_lock(&vioapic->lock, st);
	if (args->write) {
		should_inject = nvmm_vioapic_write_locked(vioapic, args->reg,
		    (uint32_t)args->val, &inject_rte);
	} else {
		args->val = nvmm_vioapic_read_locked(vioapic, args->reg);
	}
	os_spinlock_unlock(&vioapic->lock, st);

	if (should_inject)
		nvmm_vioapic_inject(mach, NULL, inject_rte);

	return 0;
}

int
nvmm_vioapic_set_irq(struct nvmm_machine *mach, int irq, bool level)
{
	struct nvmm_vioapic *vioapic;
	os_irq_state_t st;
	uint64_t inject_rte = 0;
	bool should_inject;

	if (mach == NULL || mach->vioapic == NULL || !mach->vioapic->present)
		return EINVAL;

	if (irq < 0 || irq >= VIOAPIC_RTE_CNT)
		return EINVAL;

	vioapic = mach->vioapic;
	os_spinlock_lock(&vioapic->lock, st);
	should_inject = nvmm_vioapic_set_irq_eval(&vioapic->rtes[irq],
	    &vioapic->irr, (uint8_t)irq, level);
	if (should_inject)
		inject_rte = vioapic->rtes[irq];
	os_spinlock_unlock(&vioapic->lock, st);

	if (should_inject)
		nvmm_vioapic_inject(mach, NULL, inject_rte);

	return 0;
}

void
nvmm_vioapic_eoi(struct nvmm_machine *mach, struct nvmm_cpu *cur_vcpu,
    uint8_t vector)
{
	struct nvmm_vioapic *vioapic;
	os_irq_state_t st;
	uint64_t reinject[VIOAPIC_RTE_CNT];
	int nreinject = 0;

	if (mach == NULL || mach->vioapic == NULL || !mach->vioapic->present)
		return;

	vioapic = mach->vioapic;
	os_spinlock_lock(&vioapic->lock, st);
	for (uint8_t i = 0; i < VIOAPIC_RTE_CNT; i++) {
		if (nvmm_vioapic_eoi_eval(&vioapic->rtes[i], vioapic->irr,
		    i, vector)) {
			reinject[nreinject++] = vioapic->rtes[i];
		}
	}
	os_spinlock_unlock(&vioapic->lock, st);

	for (int i = 0; i < nreinject; i++)
		nvmm_vioapic_inject(mach, cur_vcpu, reinject[i]);
}
