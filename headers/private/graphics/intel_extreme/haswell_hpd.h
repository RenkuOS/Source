/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure Haswell (Gen 7.5) LPT PCH hot-plug interrupt register helpers shared
 * between the intel_extreme kernel driver and unit tests.
 */
#ifndef HASWELL_HPD_H
#define HASWELL_HPD_H


#include <SupportDefs.h>


#define HSW_DE_IIR_REG					0x44008u
#define HSW_SDE_IMR_REG					0xc4004u
#define HSW_SDE_IIR_REG					0xc4008u
#define HSW_SDE_IER_REG					0xc400cu
#define HSW_SHOTPLUG_CTL_DDI_REG		0xc4030u

#define HSW_DE_PCH_EVENT_BIT			(1u << 28)
#define HSW_SDE_HOTPLUG_MASK			((1u << 21) | (1u << 22) | (1u << 23))
#define HSW_SHOTPLUG_CTL_ENABLE_MASK	((1u << 4) | (1u << 12) | (1u << 20))
#define HSW_SHOTPLUG_CTL_STATUS_MASK	0x00030303u


typedef struct hsw_hpd_reg_ops {
	uint32	(*read32)(void* ctx, uint32 reg);
	void	(*write32)(void* ctx, uint32 reg, uint32 value);
	void*	ctx;
} hsw_hpd_reg_ops;


static inline void
hsw_hpd_irq_enable(const hsw_hpd_reg_ops* ops)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL)
		return;

	uint32 ctl = ops->read32(ops->ctx, HSW_SHOTPLUG_CTL_DDI_REG);
	ops->write32(ops->ctx, HSW_SHOTPLUG_CTL_DDI_REG,
		ctl | HSW_SHOTPLUG_CTL_ENABLE_MASK | HSW_SHOTPLUG_CTL_STATUS_MASK);
	ops->read32(ops->ctx, HSW_SHOTPLUG_CTL_DDI_REG);

	ops->write32(ops->ctx, HSW_SDE_IIR_REG, ~0u);
	ops->read32(ops->ctx, HSW_SDE_IIR_REG);

	ops->write32(ops->ctx, HSW_SDE_IER_REG, HSW_SDE_HOTPLUG_MASK);
	ops->write32(ops->ctx, HSW_SDE_IMR_REG, ~HSW_SDE_HOTPLUG_MASK);
	ops->read32(ops->ctx, HSW_SDE_IMR_REG);
}


static inline void
hsw_hpd_irq_disable(const hsw_hpd_reg_ops* ops)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL)
		return;

	ops->write32(ops->ctx, HSW_SDE_IER_REG, 0u);
	ops->write32(ops->ctx, HSW_SDE_IMR_REG, ~0u);
	ops->write32(ops->ctx, HSW_SDE_IIR_REG, ~0u);
	ops->read32(ops->ctx, HSW_SDE_IIR_REG);
}


static inline bool
hsw_hpd_irq_handle(const hsw_hpd_reg_ops* ops)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL)
		return false;

	uint32 sdeIir = ops->read32(ops->ctx, HSW_SDE_IIR_REG);
	bool hotplug = (sdeIir & HSW_SDE_HOTPLUG_MASK) != 0;

	if (hotplug) {
		uint32 ctl = ops->read32(ops->ctx, HSW_SHOTPLUG_CTL_DDI_REG);
		ops->write32(ops->ctx, HSW_SHOTPLUG_CTL_DDI_REG, ctl);
		ops->read32(ops->ctx, HSW_SHOTPLUG_CTL_DDI_REG);
	}

	if (sdeIir != 0) {
		ops->write32(ops->ctx, HSW_SDE_IIR_REG, sdeIir);
		ops->read32(ops->ctx, HSW_SDE_IIR_REG);
	}

	ops->write32(ops->ctx, HSW_DE_IIR_REG, HSW_DE_PCH_EVENT_BIT);
	ops->read32(ops->ctx, HSW_DE_IIR_REG);
	return hotplug;
}


#endif	/* HASWELL_HPD_H */
