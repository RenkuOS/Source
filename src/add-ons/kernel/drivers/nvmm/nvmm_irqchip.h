/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2022 The Haiku Project
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Distributed under the terms of the MIT License.
 */

#ifndef _NVMM_IRQCHIP_H_
#define _NVMM_IRQCHIP_H_

#include "nvmm_internal.h"
#include "nvmm_irqchip_logic.h"

/* -------------------------------------------------------------------------- */

/*
 * Virtual LAPIC
 */

#define VLAPIC_BASE			0xFEE00000
#define VLAPIC_SIZE			0x400

#define VLAPIC_ID			0x0020
#define VLAPIC_VER			0x0030
#define VLAPIC_TPR			0x0080
#define VLAPIC_EOI			0x00B0
#define VLAPIC_LDR			0x00D0
#define VLAPIC_DFR			0x00E0
#define VLAPIC_SVR			0x00F0
#define VLAPIC_ESR			0x0280
#define VLAPIC_ICRL			0x0300
#define VLAPIC_ICRH			0x0310
#define VLAPIC_LVT_TIMER		0x0320
#define VLAPIC_LVT_THERM		0x0330
#define VLAPIC_LVT_PERF			0x0340
#define VLAPIC_LVT_LINT0		0x0350
#define VLAPIC_LVT_LINT1		0x0360
#define VLAPIC_LVT_ERROR		0x0370
#define VLAPIC_TMICT			0x0380
#define VLAPIC_TMCCT			0x0390
#define VLAPIC_TDCR			0x03E0

#define MSR_IA32_TSC_DEADLINE		0x06E0

#define VLAPIC_ISR_BASE			0x0100
#define VLAPIC_TMR_BASE			0x0180
#define VLAPIC_IRR_BASE			0x0200

struct nvmm_vlapic {
	bool present;
	bool dying;
	bool timer_armed;
	os_spinlock_t lock;
	uint8_t regs[PAGE_SIZE];
	uint32_t isr[8];		/* In-Service Register (256 bits) */

	/* Timer state */
	timer timer;
	bigtime_t count_load_time;
	uint32_t tmict;
	uint64_t tsc_deadline;
	uint64_t timer_gen;
	struct nvmm_cpu *vcpu;
};

/* vLAPIC */
int nvmm_vlapic_create(struct nvmm_machine *, struct nvmm_cpu *);
void nvmm_vlapic_destroy(struct nvmm_machine *, struct nvmm_cpu *);
int nvmm_vlapic_ioctl(struct nvmm_cpu *, unsigned long, void *);
void nvmm_vlapic_set_irr(struct nvmm_cpu *, uint8_t);
void nvmm_vlapic_set_irr_locked(struct nvmm_vlapic *, uint8_t);
void nvmm_vlapic_interrupt_accepted(struct nvmm_vlapic *, uint8_t);
bool nvmm_vlapic_has_pending_irr(const struct nvmm_vlapic *);
bool nvmm_vlapic_sync_interrupts(struct nvmm_cpu *, uint8_t *, bool *);
int nvmm_vlapic_msi_inject(struct nvmm_machine *, uint64_t, uint32_t);
int nvmm_vlapic_handle_mmio(struct nvmm_cpu *, gpaddr_t, bool, void *, size_t);
uint64_t nvmm_vlapic_rdmsr_tsc_deadline(struct nvmm_cpu *);
void nvmm_vlapic_wrmsr_tsc_deadline(struct nvmm_cpu *, uint64_t, uint64_t);

#endif /* _NVMM_IRQCHIP_H_ */
