/*
 * SPDX-License-Identifier: MIT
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

/* Virtual LAPIC */
#define VLAPIC_BASE			0xFEE00000
#define VLAPIC_SIZE			0x400

#define VLAPIC_TPR			0x0080
#define VLAPIC_PPR			0x00A0
#define VLAPIC_EOI			0x00B0
#define VLAPIC_SVR			0x00F0
#define VLAPIC_ICRL			0x0300
#define VLAPIC_ICRH			0x0310
#define VLAPIC_LVT_TIMER		0x0320
#define VLAPIC_LVT_LINT0		0x0350
#define VLAPIC_TMICT			0x0380
#define VLAPIC_TMCCT			0x0390
#define VLAPIC_TDCR			0x03E0

#define VLAPIC_ISR_BASE			0x0100
#define VLAPIC_IRR_BASE			0x0200

struct nvmm_vlapic {
	bool present;
	bool dying;
	bool timer_periodic;
	bool timer_oneshot_done;
	os_spinlock_t lock;
	uint8_t regs[PAGE_SIZE];
	uint32_t isr[8];		/* In-Service Register (256 bits) */

	/* Timer state */
	timer timer;
	bigtime_t count_load_time;
	uint32_t tmict;
	struct nvmm_cpu *vcpu;
};

/* -------------------------------------------------------------------------- */

/*
 * Virtual IOAPIC
 */

#define VIOAPIC_BASE			0xFEC00000
#define VIOAPIC_SIZE			0x44

#define VIOAPIC_IOREGSEL		0x00
#define VIOAPIC_IOWIN			0x10
#define VIOAPIC_EOIR			0x40

#define VIOAPIC_REG_ID			0x00
#define VIOAPIC_REG_VER			0x01
#define VIOAPIC_REG_ARB			0x02
#define VIOAPIC_REG_RTE_BASE		0x10

#define VIOAPIC_RTE_CNT			24
#define VIOAPIC_RTE_VECTOR		NVMM_VIOAPIC_RTE_VECTOR_MASK
#define VIOAPIC_RTE_DELMODE		NVMM_VIOAPIC_RTE_DELMODE_MASK
#define VIOAPIC_RTE_DESTMODE		NVMM_VIOAPIC_RTE_DESTMODE
#define VIOAPIC_RTE_DELIVS		NVMM_VIOAPIC_RTE_DELIVS
#define VIOAPIC_RTE_POLARITY		NVMM_VIOAPIC_RTE_POLARITY
#define VIOAPIC_RTE_REMOTE_IRR		NVMM_VIOAPIC_RTE_REMOTE_IRR
#define VIOAPIC_RTE_TRIGMODE		NVMM_VIOAPIC_RTE_TRIGMODE
#define VIOAPIC_RTE_MASK		NVMM_VIOAPIC_RTE_MASK
#define VIOAPIC_RTE_DEST		__BITS(63, 56)

struct nvmm_vioapic {
	bool present;
	os_spinlock_t lock;
	uint32_t ioregsel;
	uint32_t id;
	uint32_t irr;			/* current input pin level bitmap */
	uint64_t rtes[VIOAPIC_RTE_CNT];
};

/* -------------------------------------------------------------------------- */

/*
 * Virtual PIC (dual Intel 8259A)
 */

#define VPIC_MASTER_CMD			0x20
#define VPIC_MASTER_DATA		0x21
#define VPIC_SLAVE_CMD			0xA0
#define VPIC_SLAVE_DATA			0xA1
#define VPIC_ELCR_MASTER		0x4D0
#define VPIC_ELCR_SLAVE			0x4D1

#define VPIC_NUM_PINS			16

struct nvmm_vpic {
	bool present;
	os_spinlock_t lock;
	struct nvmm_machine *mach;
	struct nvmm_pic_core core;
};

/* -------------------------------------------------------------------------- */

/*
 * Virtual PIT (Intel 8254)
 */

struct nvmm_vpit {
	bool present;
	bool dying;
	bool timer_armed;
	bool tick_pending;
	bool rearm_pending;
	bool disarm_pending;
	bool pending_periodic;
	bigtime_t pending_period_us;
	os_spinlock_t lock;
	struct nvmm_machine *mach;
	struct nvmm_pit_core core;
	timer timer;
	sem_id sem;
	thread_id thread;
	volatile bool exit_thread;
};

/* vLAPIC */
int nvmm_vlapic_create(struct nvmm_machine *, struct nvmm_cpu *);
void nvmm_vlapic_destroy(struct nvmm_machine *, struct nvmm_cpu *);
int nvmm_vlapic_ioctl(struct nvmm_cpu *, unsigned long, void *);
void nvmm_vlapic_set_irr(struct nvmm_cpu *, uint8_t);
bool nvmm_vlapic_set_irr_locked(struct nvmm_vlapic *, uint8_t);
void nvmm_vlapic_interrupt_accepted(struct nvmm_vlapic *, uint8_t);
bool nvmm_vlapic_has_pending_irr(const struct nvmm_vlapic *);
bool nvmm_vlapic_has_pending_work(struct nvmm_cpu *);
bool nvmm_vlapic_sync_interrupts(struct nvmm_cpu *, uint8_t *, bool *);
int nvmm_vlapic_msi_inject(struct nvmm_machine *, uint64_t, uint32_t);
int nvmm_vlapic_handle_mmio(struct nvmm_cpu *, gpaddr_t, bool, void *, size_t);

/* vIOAPIC */
struct nvmm_vioapic *nvmm_vioapic_create(struct nvmm_machine *);
void nvmm_vioapic_destroy(struct nvmm_vioapic *);
int nvmm_vioapic_ioctl(struct nvmm_machine *, unsigned long, void *);
int nvmm_vioapic_set_irq(struct nvmm_machine *, int, bool);
void nvmm_vioapic_eoi(struct nvmm_machine *, struct nvmm_cpu *, uint8_t);
int nvmm_vioapic_handle_mmio(struct nvmm_machine *, gpaddr_t, bool, void *,
    size_t);

/* vPIC */
struct nvmm_vpic *nvmm_vpic_create(struct nvmm_machine *);
void nvmm_vpic_destroy(struct nvmm_vpic *);
int nvmm_vpic_handle_io(struct nvmm_machine *, uint16_t, bool, void *, size_t);
int nvmm_vpic_ioctl(struct nvmm_machine *, unsigned long, void *);
int nvmm_vpic_set_irq(struct nvmm_machine *, int, bool);
int nvmm_vpic_get_intr(struct nvmm_machine *);
bool nvmm_vpic_has_pending(struct nvmm_machine *);

/* vPIT */
struct nvmm_vpit *nvmm_vpit_create(struct nvmm_machine *);
void nvmm_vpit_destroy(struct nvmm_vpit *);
int nvmm_vpit_handle_io(struct nvmm_machine *, uint16_t, bool, void *, size_t);

#endif /* _NVMM_IRQCHIP_H_ */
