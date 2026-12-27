/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Clean-room dual Intel 8259A Programmable Interrupt Controller (vPIC)
 * kernel wrapper for NVMM.
 *
 * Lock hierarchy: vpic->lock -> mach->irq_lock (never acquires vcpu->lock).
 */

#include <sys/types.h>
#include <errno.h>
#include <string.h>

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_ioctl.h"
#include "nvmm_irqchip.h"

/*
 * Wake the bootstrap processor (vCPU 0) without taking vcpu->lock.
 */
static void
nvmm_vpic_kick_bsp(struct nvmm_machine *mach)
{
	os_irq_state_t irq_st;
	bool wake_bsp = false;
	int hcpu = -1;

	os_spinlock_lock(&mach->irq_lock, irq_st);
	if (mach->cpus[0].present) {
		wake_bsp = true;
		hcpu = __atomic_load_n(&mach->cpus[0].hcpu_last,
		    __ATOMIC_ACQUIRE);
	}
	os_spinlock_unlock(&mach->irq_lock, irq_st);

	if (wake_bsp)
		nvmm_vcpu_wake_hlt(&mach->cpus[0]);
	nvmm_vcpu_kick_hcpu(hcpu);
}

int
nvmm_vpic_set_irq(struct nvmm_machine *mach, int irq, bool level)
{
	struct nvmm_vpic *vpic;
	os_irq_state_t st;
	bool should_kick;

	if (mach == NULL || mach->vpic == NULL || !mach->vpic->present)
		return EINVAL;
	if (irq < 0 || irq >= VPIC_NUM_PINS)
		return EINVAL;

	vpic = mach->vpic;
	os_spinlock_lock(&vpic->lock, st);
	should_kick = nvmm_pic_core_set_irq(&vpic->core, (uint8_t)irq, level);
	os_spinlock_unlock(&vpic->lock, st);

	if (should_kick)
		nvmm_vpic_kick_bsp(mach);

	return 0;
}

bool
nvmm_vpic_has_pending(struct nvmm_machine *mach)
{
	struct nvmm_vpic *vpic;
	os_irq_state_t st;
	bool pending;

	if (mach == NULL || mach->vpic == NULL || !mach->vpic->present)
		return false;

	vpic = mach->vpic;
	os_spinlock_lock(&vpic->lock, st);
	pending = vpic->core.irq_pending;
	os_spinlock_unlock(&vpic->lock, st);
	return pending;
}

int
nvmm_vpic_get_intr(struct nvmm_machine *mach)
{
	struct nvmm_vpic *vpic;
	os_irq_state_t st;
	int vector = -1;

	if (mach == NULL || mach->vpic == NULL || !mach->vpic->present)
		return -1;

	vpic = mach->vpic;
	os_spinlock_lock(&vpic->lock, st);
	if (vpic->core.irq_pending)
		vector = nvmm_pic_core_ack(&vpic->core);
	os_spinlock_unlock(&vpic->lock, st);

	return vector;
}

int
nvmm_vpic_handle_io(struct nvmm_machine *mach, uint16_t port, bool is_in,
    void *data, size_t size)
{
	struct nvmm_vpic *vpic;
	os_irq_state_t st;
	uint8_t val = 0;
	bool should_kick = false;

	if (mach == NULL || mach->vpic == NULL || !mach->vpic->present)
		return ENOENT;
	if (!nvmm_pic_owns_port(port))
		return ENOENT;
	if (data == NULL || size != 1)
		return EINVAL;

	vpic = mach->vpic;

	if (is_in) {
		os_spinlock_lock(&vpic->lock, st);
		val = nvmm_pic_core_read(&vpic->core, port);
		os_spinlock_unlock(&vpic->lock, st);
		memcpy(data, &val, 1);
	} else {
		memcpy(&val, data, 1);
		os_spinlock_lock(&vpic->lock, st);
		nvmm_pic_core_write(&vpic->core, port, val);
		should_kick = vpic->core.irq_pending;
		os_spinlock_unlock(&vpic->lock, st);

		if (should_kick)
			nvmm_vpic_kick_bsp(mach);
	}

	return 0;
}

int
nvmm_vpic_ioctl(struct nvmm_machine *mach, unsigned long cmd, void *data)
{
	struct nvmm_ioc_pic_ctrl *args = data;

	if (cmd != NVMM_IOC_PIC_CTRL || args == NULL || args->port > UINT16_MAX)
		return EINVAL;

	return nvmm_vpic_handle_io(mach, (uint16_t)args->port, !args->write,
	    &args->val, sizeof(args->val));
}

struct nvmm_vpic *
nvmm_vpic_create(struct nvmm_machine *mach)
{
	struct nvmm_vpic *vpic;

	vpic = os_mem_zalloc(sizeof(*vpic));
	if (vpic == NULL)
		return NULL;

	vpic->present = true;
	vpic->mach = mach;
	os_spinlock_init(&vpic->lock);
	nvmm_pic_core_init(&vpic->core);

	return vpic;
}

void
nvmm_vpic_destroy(struct nvmm_vpic *vpic)
{
	if (vpic == NULL)
		return;

	os_spinlock_destroy(&vpic->lock);
	os_mem_free(vpic, sizeof(*vpic));
}
