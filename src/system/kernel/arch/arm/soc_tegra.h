/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef ARCH_ARM_SOC_TEGRA_H
#define ARCH_ARM_SOC_TEGRA_H


#include "soc.h"

#include <new>

#include <lock.h>


// Timer block of NVIDIA Tegra 2 ("nvidia,tegra20-timer"): a free running
// 1 MHz counter (TIMERUS) used as clock source and the one-shot TMR1 used
// for timer events. TMR2 ticks periodically so that the 32-bit TIMERUS
// counter is sampled before it wraps.
// With several CPUs the events come from the private timer (TWD) of each
// CPU instead, as TMR1 and its interrupt are shared.
class TegraTimer : public HardwareTimer {
public:
	void SetTimeout(bigtime_t timeout);
	bigtime_t Time();
	void Clear();
	status_t PerCpuInit();

	// The private timers run at a quarter of the CPU clock: whoever changes
	// that clock tells the new rate, see tegra_twd_set_frequency()
	uint32 TWDFrequency() const { return fTWDFrequency; }
	status_t SetTWDFrequency(uint32 frequency);
	static TegraTimer* Instance() { return sTegraTimer; }

	static status_t Init(phys_addr_t regBase, uint32 interrupt,
		phys_addr_t twdBase = 0, uint32 twdInterrupt = 0,
		uint32 twdFrequency = 0)
	{
		if (sInstance != NULL)
			return B_OK;

		TegraTimer* timer = new(std::nothrow) TegraTimer(regBase, interrupt,
			twdBase, twdInterrupt, twdFrequency);
		return timer != NULL ? B_OK : B_NO_MEMORY;
	}

private:
	TegraTimer(phys_addr_t regBase, uint32 interrupt, phys_addr_t twdBase,
		uint32 twdInterrupt, uint32 twdFrequency);

	bigtime_t _TimeLocked();

	static int32 _HandleEventInterrupt(void* data);
	static int32 _HandleWrapInterrupt(void* data);
	static int32 _HandleTWDInterrupt(void* data);
	static void _RescaleTWD(void* data, int cpu);

	static TegraTimer* sTegraTimer;

	area_id fRegArea;
	volatile uint32* fRegs;
	int32 fEventInterrupt;
	int32 fWrapInterrupt;

	spinlock fLock;
	uint32 fLastCount;
	bigtime_t fHighTime;

	area_id fTWDArea;
	volatile uint32* fTWD;		// banked: each CPU sees its own timer
	int32 fTWDInterrupt;
	uint32 volatile fTWDFrequency;
};


extern "C" {
uint32 tegra_twd_frequency(void);
status_t tegra_twd_set_frequency(uint32 frequency);
}


#endif /* ARCH_ARM_SOC_TEGRA_H */
