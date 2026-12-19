/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "soc_tegra.h"

#include <KernelExport.h>
#include <cpu.h>
#include <timer.h>
#include <vm/vm.h>


// Register offsets, in bytes, from the timer block base
// (see drivers/clocksource/timer-tegra.c in Linux)
#define TMR1_BASE			0x00
#define TMR2_BASE			0x08
#define TIMERUS_CNTR_1US	0x10

#define TMR_PTV				0x0
#define TMR_PTV_EN			(1U << 31)
#define TMR_PTV_PER			(1U << 30)
#define TMR_PTV_MAX			0x1fffffff
#define TMR_PCR				0x4
#define TMR_PCR_INTR_CLR	(1U << 30)

// The binding lists one interrupt per timer, TMR1 first and TMR2 next
#define TMR2_INTERRUPT_OFFSET	1

// Well below the TIMERUS wrap time of 2^32 µs (about 71 minutes)
#define WRAP_TICK_PERIOD	TMR_PTV_MAX

// Cortex-A9 private timer, offsets in bytes
#define TWD_LOAD				0x00
#define TWD_COUNTER				0x04
#define TWD_CONTROL				0x08
#define TWD_CONTROL_ENABLE		(1U << 0)
#define TWD_CONTROL_IRQ_ENABLE	(1U << 2)
#define TWD_INTERRUPT_STATUS	0x0c


static inline uint32
read_reg(volatile uint32* regs, uint32 offset)
{
	return regs[offset / sizeof(uint32)];
}


static inline void
write_reg(volatile uint32* regs, uint32 offset, uint32 value)
{
	regs[offset / sizeof(uint32)] = value;
}


TegraTimer::TegraTimer(phys_addr_t regBase, uint32 interrupt,
	phys_addr_t twdBase, uint32 twdInterrupt, uint32 twdFrequency)
	:
	fEventInterrupt(interrupt),
	fWrapInterrupt(interrupt + TMR2_INTERRUPT_OFFSET),
	fLock(B_SPINLOCK_INITIALIZER),
	fHighTime(0),
	fTWDArea(-1),
	fTWD(NULL),
	fTWDInterrupt(twdInterrupt),
	fTWDFrequency(twdFrequency)
{
	fRegArea = vm_map_physical_memory(B_SYSTEM_TEAM, "timer-tegra",
		(void**)&fRegs, B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, regBase, false);
	if (fRegArea < 0)
		panic("Cannot map Tegra timer registers!");

	// TIMERUS is already running at 1 MHz, set up by the boot firmware
	fLastCount = read_reg(fRegs, TIMERUS_CNTR_1US);

	dprintf("Tegra: timer @ %#" B_PRIxPHYSADDR ", IRQs %" B_PRId32 "/%" B_PRId32
		"\n", regBase, fEventInterrupt, fWrapInterrupt);

	if (twdBase != 0 && twdFrequency != 0) {
		fTWDArea = vm_map_physical_memory(B_SYSTEM_TEAM, "timer-a9-twd",
			(void**)&fTWD, B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
			ROUNDDOWN(twdBase, B_PAGE_SIZE), false);
		if (fTWDArea < 0)
			fTWD = NULL;
		else
			fTWD += (twdBase % B_PAGE_SIZE) / sizeof(uint32);
	}

	Clear();
	if (fTWD != NULL) {
		dprintf("Tegra: events from the private timers, IRQ %" B_PRId32 ", %"
			B_PRIu32 " Hz\n", fTWDInterrupt, fTWDFrequency);
		install_io_interrupt_handler(fTWDInterrupt,
			&TegraTimer::_HandleTWDInterrupt, this, 0);
	} else {
		install_io_interrupt_handler(fEventInterrupt,
			&TegraTimer::_HandleEventInterrupt, this, 0);
	}

	write_reg(fRegs, TMR2_BASE + TMR_PCR, TMR_PCR_INTR_CLR);
	install_io_interrupt_handler(fWrapInterrupt,
		&TegraTimer::_HandleWrapInterrupt, this, 0);
	write_reg(fRegs, TMR2_BASE + TMR_PTV,
		TMR_PTV_EN | TMR_PTV_PER | WRAP_TICK_PERIOD);
}


void
TegraTimer::SetTimeout(bigtime_t timeout)
{
	if (fTWD != NULL) {
		// one-shot on this CPU's private timer
		uint64 ticks = (uint64)timeout * fTWDFrequency / 1000000;
		if (ticks < 1)
			ticks = 1;
		if (ticks > 0xffffffff)
			ticks = 0xffffffff;
		write_reg(fTWD, TWD_CONTROL, 0);
		write_reg(fTWD, TWD_INTERRUPT_STATUS, 1);
		write_reg(fTWD, TWD_LOAD, (uint32)ticks);
		write_reg(fTWD, TWD_CONTROL,
			TWD_CONTROL_ENABLE | TWD_CONTROL_IRQ_ENABLE);
		return;
	}

	// The counter fires when it reaches zero after PTV + 1 ticks
	if (timeout < 1)
		timeout = 1;
	if (timeout > TMR_PTV_MAX + 1)
		timeout = TMR_PTV_MAX + 1;

	write_reg(fRegs, TMR1_BASE + TMR_PTV, TMR_PTV_EN | (uint32)(timeout - 1));
}


bigtime_t
TegraTimer::Time()
{
	cpu_status state = disable_interrupts();
	// Spin without handling inter-CPU interrupts, as acquire_spinlock() does:
	// callers may hold locks their handlers need (add_timer() holds the timer
	// lock that a change of the real time clock takes on every CPU), and the
	// lock is only ever held for one register read.
	while (!try_acquire_spinlock(&fLock))
		arch_cpu_pause();

	bigtime_t time = _TimeLocked();

	release_spinlock(&fLock);
	restore_interrupts(state);

	return time;
}


void
TegraTimer::Clear()
{
	if (fTWD != NULL) {
		write_reg(fTWD, TWD_CONTROL, 0);
		write_reg(fTWD, TWD_INTERRUPT_STATUS, 1);
		return;
	}

	write_reg(fRegs, TMR1_BASE + TMR_PTV, 0);
	write_reg(fRegs, TMR1_BASE + TMR_PCR, TMR_PCR_INTR_CLR);
}


/*!	The private timer and its interrupt (a PPI) are banked per CPU. */
status_t
TegraTimer::PerCpuInit()
{
	if (fTWD == NULL)
		return B_OK;

	Clear();
	InterruptController::Get()->EnableInterrupt(fTWDInterrupt);
	return B_OK;
}


bigtime_t
TegraTimer::_TimeLocked()
{
	uint32 count = read_reg(fRegs, TIMERUS_CNTR_1US);
	if (count < fLastCount)
		fHighTime += 1LL << 32;
	fLastCount = count;

	return fHighTime + count;
}


int32
TegraTimer::_HandleEventInterrupt(void* data)
{
	TegraTimer* timer = (TegraTimer*)data;

	timer->Clear();
	return timer_interrupt();
}


int32
TegraTimer::_HandleTWDInterrupt(void* data)
{
	TegraTimer* timer = (TegraTimer*)data;

	write_reg(timer->fTWD, TWD_INTERRUPT_STATUS, 1);
	return timer_interrupt();
}


int32
TegraTimer::_HandleWrapInterrupt(void* data)
{
	TegraTimer* timer = (TegraTimer*)data;

	write_reg(timer->fRegs, TMR2_BASE + TMR_PCR, TMR_PCR_INTR_CLR);

	// Only sampling the counter matters here, see _TimeLocked()
	timer->Time();
	return B_HANDLED_INTERRUPT;
}

