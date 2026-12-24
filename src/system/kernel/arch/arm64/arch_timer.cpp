/*
 * Copyright 2019-2026 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#include <arm64_system_time.h>
#include <boot/stage2.h>
#include <interrupts.h>

#include <timer.h>
#include <arch/timer.h>

#include "arch_timer.h"
#include "soc.h"


static uint64 sTimerTicksUS;
static bigtime_t sTimerMaxInterval;

#define TIMER_DISABLED (0)
#define TIMER_ENABLE (1)
#define TIMER_IMASK (2)
#define TIMER_ISTATUS (4)

// Virtual timer PPI: from the ACPI GTDT when the loader found one, else the
// usual 27 (QEMU virt, device tree boot)
#define TIMER_IRQ_DEFAULT 27
static int32 sTimerIrq = TIMER_IRQ_DEFAULT;


void
arch_timer_set_hardware_timer(bigtime_t timeout)
{
	if (timeout > sTimerMaxInterval)
		timeout = sTimerMaxInterval;

	// Program the compare value from a filtered counter read rather than
	// TVAL, which the hardware adds to the raw counter (A64 erratum UNKNOWN1,
	// see arm64_read_counter_filtered()).
	asm volatile("isb" ::: "memory");
	WRITE_SPECIALREG(CNTV_CVAL_EL0,
		arm64_read_counter(__arm64_system_time_conversion.counter_erratum != 0)
			+ timeout * sTimerTicksUS);
	WRITE_SPECIALREG(CNTV_CTL_EL0, TIMER_ENABLE);
}


void
arch_timer_clear_hardware_timer()
{
	WRITE_SPECIALREG(CNTV_CTL_EL0, TIMER_DISABLED);
}


int32
arch_timer_interrupt(void *data)
{
	WRITE_SPECIALREG(CNTV_CTL_EL0, TIMER_DISABLED);
	return timer_interrupt();
}


int
arch_init_timer(kernel_args *args)
{
	sTimerTicksUS = READ_SPECIALREG(CNTFRQ_EL0) / 1000000;
	sTimerMaxInterval = INT32_MAX / sTimerTicksUS;

	if (args->arch_args.timer_interrupt != 0)
		sTimerIrq = args->arch_args.timer_interrupt;
	dprintf("arm64 timer: virtual timer interrupt %" B_PRId32 "\n", sTimerIrq);

	WRITE_SPECIALREG(CNTV_CTL_EL0, TIMER_DISABLED);
	install_io_interrupt_handler(sTimerIrq, &arch_timer_interrupt, NULL, 0);

	return B_OK;
}


status_t
arm64_timer_per_cpu_init()
{
	InterruptController* ic = InterruptController::Get();

	if (ic == NULL)
		return B_ERROR;

	WRITE_SPECIALREG(CNTV_CTL_EL0, TIMER_DISABLED);
	ic->EnableInterrupt(sTimerIrq);

	return B_OK;
}
