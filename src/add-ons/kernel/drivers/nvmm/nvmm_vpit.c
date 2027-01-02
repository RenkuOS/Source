/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Clean-room Intel 8254 Programmable Interval Timer (vPIT) kernel wrapper
 * for NVMM.
 *
 * Locking & timer discipline:
 *   - cancel_timer() and add_timer() are NEVER called while holding vpit->lock
 *     because Haiku's cancel_timer() synchronously waits for an in-flight
 *     timer callback to return.
 *   - nvmm_vpit_destroy() stops the timer and joins the worker thread BEFORE
 *     vPIC, vIOAPIC, or vCPUs are torn down.
 */

#include <sys/types.h>
#include <errno.h>
#include <string.h>

#include <OS.h>
#include <kernel/timer.h>

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_ioctl.h"
#include "nvmm_irqchip.h"

/* Floor host timer period at 100 us (10 kHz) to prevent timer-storm DoS. */
#define NVMM_VPIT_MIN_PERIOD_US		100

static void
nvmm_vpit_wake_worker(struct nvmm_vpit *vpit)
{
	int32 count = 0;

	/* Coalesce pending wakeups so the semaphore never grows unbounded. */
	if (get_sem_count(vpit->sem, &count) == B_OK && count < 1)
		release_sem_etc(vpit->sem, 1, B_DO_NOT_RESCHEDULE);
}

static int32
nvmm_vpit_timer_hook(timer *t)
{
	struct nvmm_vpit *vpit = (struct nvmm_vpit *)t->user_data;

	if (vpit == NULL || __atomic_load_n(&vpit->dying, __ATOMIC_ACQUIRE))
		return B_HANDLED_INTERRUPT;

	__atomic_store_n(&vpit->tick_pending, true, __ATOMIC_RELEASE);
	nvmm_vpit_wake_worker(vpit);

	return B_HANDLED_INTERRUPT;
}

static int32
nvmm_vpit_worker(void *arg)
{
	struct nvmm_vpit *vpit = (struct nvmm_vpit *)arg;
	struct nvmm_machine *mach = vpit->mach;

	while (!__atomic_load_n(&vpit->exit_thread, __ATOMIC_ACQUIRE)) {
		status_t status = acquire_sem(vpit->sem);
		if (status != B_OK)
			break;
		if (__atomic_load_n(&vpit->exit_thread, __ATOMIC_ACQUIRE))
			break;

		/*
		 * Perform all cancel_timer()/add_timer() calls exclusively in
		 * this preemptible worker thread (never in preempt-disabled
		 * VMX/SVM *_exit_io handlers).
		 */
		os_irq_state_t st;
		bool do_rearm = false;
		bool do_disarm = false;
		bool periodic = false;
		bigtime_t period_us = NVMM_VPIT_MIN_PERIOD_US;

		os_spinlock_lock(&vpit->lock, st);
		if (!vpit->dying) {
			do_rearm = vpit->rearm_pending;
			do_disarm = vpit->disarm_pending;
			periodic = vpit->pending_periodic;
			period_us = vpit->pending_period_us;
			vpit->rearm_pending = false;
			vpit->disarm_pending = false;
		}
		os_spinlock_unlock(&vpit->lock, st);

		if (do_disarm || do_rearm) {
			if (vpit->timer_armed) {
				cancel_timer(&vpit->timer);
				vpit->timer_armed = false;
			}
			if (do_rearm
			    && !__atomic_load_n(&vpit->dying, __ATOMIC_ACQUIRE)) {
				uint32 flags = periodic ? B_PERIODIC_TIMER
				    : B_ONE_SHOT_RELATIVE_TIMER;
				vpit->timer.user_data = vpit;
				if (add_timer(&vpit->timer, nvmm_vpit_timer_hook,
				    period_us, flags) == B_OK) {
					vpit->timer_armed = true;
				}
			}
		}

		if (__atomic_exchange_n(&vpit->tick_pending, false,
		    __ATOMIC_ACQ_REL)) {
			/*
			 * Pulse ISA IRQ 0 (PIC pin 0; IOAPIC GSI 2 per standard
			 * PC/AT MADT interrupt source override).
			 */
			if (mach->vpic != NULL) {
				nvmm_vpic_set_irq(mach, 0, true);
				nvmm_vpic_set_irq(mach, 0, false);
			}
			if (mach->vioapic != NULL) {
				nvmm_vioapic_set_irq(mach, 2, true);
				nvmm_vioapic_set_irq(mach, 2, false);
			}
		}
	}

	return 0;
}

int
nvmm_vpit_handle_io(struct nvmm_machine *mach, uint16_t port, bool is_in,
    void *data, size_t size)
{
	struct nvmm_vpit *vpit;
	os_irq_state_t st;
	bigtime_t now;
	uint64_t now_ns;
	uint8_t val = 0;
	bool arm_timer = false;
	bool disarm_timer = false;
	bool periodic = false;
	uint64_t period_ns = 0;

	if (mach == NULL || mach->vpit == NULL || !mach->vpit->present)
		return ENOENT;
	if (!nvmm_pit_owns_port(port))
		return ENOENT;
	if (data == NULL || size != 1)
		return EINVAL;

	vpit = mach->vpit;
	now = system_time();
	now_ns = (now > 0) ? (uint64_t)now * 1000ULL : 0;

	if (is_in) {
		os_spinlock_lock(&vpit->lock, st);
		if (!vpit->dying)
			val = nvmm_pit_core_read(&vpit->core, port, now_ns);
		os_spinlock_unlock(&vpit->lock, st);
		memcpy(data, &val, 1);
		return 0;
	}

	memcpy(&val, data, 1);
	if (port == 0x43U && ((val >> 6) & 0x3U) == 0U
	    && ((val >> 4) & 0x3U) != 0U) {
		/* Reprogramming channel 0 control word stops any active timer. */
		disarm_timer = true;
	}

	os_spinlock_lock(&vpit->lock, st);
	if (!vpit->dying) {
		nvmm_pit_core_write(&vpit->core, port, val, now_ns,
		    &arm_timer, &periodic, &period_ns);
		if (arm_timer) {
			bigtime_t period_us = (bigtime_t)(period_ns / 1000ULL);
			if (period_us < NVMM_VPIT_MIN_PERIOD_US)
				period_us = NVMM_VPIT_MIN_PERIOD_US;
			vpit->rearm_pending = true;
			vpit->disarm_pending = false;
			vpit->pending_periodic = periodic;
			vpit->pending_period_us = period_us;
		} else if (disarm_timer) {
			vpit->rearm_pending = false;
			vpit->disarm_pending = true;
		}
	}
	os_spinlock_unlock(&vpit->lock, st);

	if (arm_timer || disarm_timer)
		nvmm_vpit_wake_worker(vpit);

	return 0;
}

struct nvmm_vpit *
nvmm_vpit_create(struct nvmm_machine *mach)
{
	struct nvmm_vpit *vpit;

	vpit = os_mem_zalloc(sizeof(*vpit));
	if (vpit == NULL)
		return NULL;

	vpit->present = true;
	vpit->dying = false;
	vpit->timer_armed = false;
	vpit->mach = mach;
	vpit->exit_thread = false;
	os_spinlock_init(&vpit->lock);
	nvmm_pit_core_init(&vpit->core);
	vpit->timer.user_data = vpit;

	vpit->sem = create_sem(0, "nvmm_vpit_sem");
	if (vpit->sem < 0)
		goto fail_sem;

	vpit->thread = spawn_kernel_thread(nvmm_vpit_worker,
	    "nvmm_vpit_worker", B_NORMAL_PRIORITY, vpit);
	if (vpit->thread < 0)
		goto fail_thread;

	resume_thread(vpit->thread);
	return vpit;

fail_thread:
	delete_sem(vpit->sem);
fail_sem:
	os_spinlock_destroy(&vpit->lock);
	os_mem_free(vpit, sizeof(*vpit));
	return NULL;
}

void
nvmm_vpit_destroy(struct nvmm_vpit *vpit)
{
	os_irq_state_t st;
	status_t dummy;

	if (vpit == NULL)
		return;

	os_spinlock_lock(&vpit->lock, st);
	vpit->dying = true;
	os_spinlock_unlock(&vpit->lock, st);
	__atomic_store_n(&vpit->dying, true, __ATOMIC_RELEASE);

	__atomic_store_n(&vpit->exit_thread, true, __ATOMIC_RELEASE);
	delete_sem(vpit->sem);
	wait_for_thread(vpit->thread, &dummy);

	/* Worker has exited, so no concurrent add_timer() can occur. */
	if (vpit->timer_armed) {
		cancel_timer(&vpit->timer);
		vpit->timer_armed = false;
	}

	os_spinlock_destroy(&vpit->lock);
	os_mem_free(vpit, sizeof(*vpit));
}
