/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_FENCE_H
#define GFX8_FENCE_H


// The fence timeline of gfx ring 0: the last signalled sequence number is
// the write-back dword the ring's EOP fences write; waiters sleep until an
// EOP interrupt (IhRing's EOP hook) wakes them, or poll that dword while
// interrupts are off. Sequence numbers are 32 bits and wrap; at most 2^31
// fences may be outstanding.


#include <condition_variable.h>

#include "Gpu.h"


namespace gfx8 {


class FenceTimeline {
public:
								FenceTimeline(Gpu& gpu);

	// The fence dword; must be set before Wait().
			void				SetAddress(volatile uint32* address)
									{ fAddress = address; }

	// Whether EOP interrupts wake the waiters. Without them, Wait() polls.
			void				SetInterrupts(bool enabled);
			bool				InterruptsEnabled() const;

	// For IhRing::SetEopHook(): runs in interrupt context, wakes every
	// waiter.
	static	void				EopHook(void* cookie);
	// Wakes every waiter (they re-check); safe in interrupt context.
			void				NotifyAll() { fCondition.NotifyAll(); }

	static	bool				HasPassed(uint32 signalled, uint32 sequence)
									{ return (int32)(signalled - sequence)
										>= 0; }

			uint32				LastSignalled();
			bool				IsSignalled(uint32 sequence)
									{ return HasPassed(LastSignalled(),
										sequence); }

	// Waits until `sequence` is signalled or `timeout` (microseconds)
	// passes; returns B_OK or B_TIMED_OUT, and optionally how long it
	// waited. With `abort`, it also returns B_INTERRUPTED once *abort is
	// not 0 (checked after every wake; set it, then NotifyAll()). Not from
	// interrupt context.
			status_t			Wait(uint32 sequence, bigtime_t timeout,
									bigtime_t* _waited = NULL,
									int32* abort = NULL);

private:
			Gpu&				fGpu;
			volatile uint32*	fAddress;
			int32				fInterrupts;
			ConditionVariable	fCondition;
};


}	// namespace gfx8


#endif	// GFX8_FENCE_H
