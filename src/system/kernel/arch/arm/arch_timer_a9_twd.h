/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef ARCH_ARM_TIMER_A9_TWD_H
#define ARCH_ARM_TIMER_A9_TWD_H


#include "soc.h"

#include <new>


// Private timer of the Cortex-A9 MPCore ("arm,cortex-a9-twd-timer"). It has a
// single 32-bit down counter, so it serves both as clock source and as event
// timer: the time is accumulated from the ticks consumed since the counter was
// last loaded, and the counter is reloaded for every timeout.
class A9TWDTimer : public HardwareTimer {
public:
	void SetTimeout(bigtime_t timeout);
	bigtime_t Time();
	void Clear();

	static status_t Init(phys_addr_t regBase, uint32 interrupt,
		uint32 frequency)
	{
		if (sInstance != NULL)
			return B_OK;

		A9TWDTimer* timer = new(std::nothrow) A9TWDTimer(regBase, interrupt,
			frequency);
		return timer != NULL ? B_OK : B_NO_MEMORY;
	}

private:
	A9TWDTimer(phys_addr_t regBase, uint32 interrupt, uint32 frequency);

	uint64 _TicksLocked();
	void _LoadLocked(uint32 ticks);
	uint64 _ToTicks(bigtime_t time) const;
	bigtime_t _ToTime(uint64 ticks) const;

	static int32 _HandleInterrupt(void* data);

	area_id fRegArea;
	volatile uint32* fRegs;
	int32 fInterrupt;
	uint32 fFrequency;

	spinlock fLock;
	uint64 fBaseTicks;		// ticks elapsed until the last load
	uint32 fLoaded;			// value the counter was last loaded with
	bool fEventArmed;
	uint64 fEventTicks;		// when the armed event is due
};


#endif /* ARCH_ARM_TIMER_A9_TWD_H */
