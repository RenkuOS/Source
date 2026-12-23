/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Fence.h"

#include "RingInternal.h"


namespace gfx8 {


FenceTimeline::FenceTimeline(Gpu& gpu)
	:
	fGpu(gpu),
	fAddress(NULL),
	fInterrupts(0)
{
	fCondition.Init(this, "radeon_hd gfx fence");
}


void
FenceTimeline::SetInterrupts(bool enabled)
{
	atomic_set(&fInterrupts, enabled ? 1 : 0);
	if (!enabled) {
		// Waiters re-check and go on polling.
		fCondition.NotifyAll();
	}
}


bool
FenceTimeline::InterruptsEnabled() const
{
	return atomic_get((int32*)&fInterrupts) != 0;
}


/*static*/ void
FenceTimeline::EopHook(void* cookie)
{
	// The member NotifyAll() only takes the variable's spinlock with
	// interrupts disabled and unblocks threads (as nvme_disk's interrupt
	// handler does); nothing here may block.
	((FenceTimeline*)cookie)->fCondition.NotifyAll();
}


uint32
FenceTimeline::LastSignalled()
{
	invalidate_hdp(fGpu);
	return *fAddress;
}


status_t
FenceTimeline::Wait(uint32 sequence, bigtime_t timeout, bigtime_t* _waited,
	int32* abort)
{
	bigtime_t start = system_time();
	bigtime_t end = start + timeout;
	status_t status = B_OK;

	while (true) {
		// Join the waiters before checking, so that an interrupt between
		// the check and the sleep still wakes us.
		ConditionVariableEntry entry;
		bool interrupts = InterruptsEnabled();
		if (interrupts)
			fCondition.Add(&entry);

		if (IsSignalled(sequence))
			break;
		if (abort != NULL && atomic_get(abort) != 0) {
			status = B_INTERRUPTED;
			break;
		}
		if (system_time() >= end) {
			status = B_TIMED_OUT;
			break;
		}

		// Wakes may be spurious (another fence's interrupt, SetInterrupts());
		// the loop checks again.
		// Not B_CAN_INTERRUPT: on the Chromebook such a wait ended early with
		// B_INTERRUPTED although the test sent no signal (Haiku also breaks
		// these waits for its internal continue-thread signal, as BeOS
		// documents for resume_thread()). Each wait is bounded by the
		// timeout, and IrqTest bounds the whole run.
		if (interrupts)
			entry.Wait(B_ABSOLUTE_TIMEOUT, end);
		else
			snooze(10);
	}

	if (_waited != NULL)
		*_waited = system_time() - start;
	return status;
}


}	// namespace gfx8
