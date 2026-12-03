/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Engine.h"

#include <string.h>

#include "RingInternal.h"


namespace gfx8 {


static const bigtime_t kIrqFenceTimeout = 1000000;
static const bigtime_t kIrqTestDeadline = 20000000;	// 20 s


Engine::Engine(volatile uint32* registers, uint8* frameBuffer,
	uint64 vramStart, uint64 regionOffset, uint64 regionSize, pci_info* pci,
	pci_module_info* pciModule)
	:
	fGpu(registers, frameBuffer, vramStart, regionOffset, regionSize),
	fFences(fGpu),
	fIh(fGpu),
	fPci(pci),
	fPciModule(pciModule),
	fRunning(false),
	fDead(false),
	fIhRunning(false)
{
	memset(&fSmu, 0, sizeof(fSmu));
	memset(&fRing, 0, sizeof(fRing));
}


status_t
Engine::Test(uint32& steps, bigtime_t& fenceTime)
{
	steps = 0;
	fenceTime = 0;

	if (fDead) {
		Log("engine: dead since an earlier failure, not touching the GPU");
		return B_DEV_NOT_READY;
	}

	if (!fRunning) {
		Log("engine: bringing up the gfx engine");
		_StopInterrupts();
		status_t status = _Start(steps);
		if (status != B_OK)
			return status;
	} else if (!GfxIsOurs(fGpu, fRing)) {
		Log("engine: the RLC or the CP was restarted by someone else, "
			"restarting them on our memory");
		_StopInterrupts();
		status_t status = _Start(steps);
		if (status != B_OK)
			return status;
	} else {
		Log("engine: already running, re-running the ring and fence tests");
		steps |= kStepFirmware | kStepStart;
	}

	status_t status = TestRing(fGpu, fRing);
	if (status != B_OK) {
		_Die("ring test failed");
		return status;
	}
	steps |= kStepRing;

	status = TestFence(fGpu, fRing, &fenceTime);
	if (status != B_OK) {
		_Die("fence test failed");
		return status;
	}
	steps |= kStepFence;

	if (!fIhRunning)
		_StartInterrupts();
	return B_OK;
}


status_t
Engine::IrqTest(uint32 count, IrqTestResult& result)
{
	memset(&result, 0, sizeof(result));

	if (fDead) {
		Log("engine: dead since an earlier failure, not touching the GPU");
		return B_DEV_NOT_READY;
	}

	if (!fRunning || !GfxIsOurs(fGpu, fRing)) {
		uint32 steps;
		bigtime_t fenceTime;
		status_t status = Test(steps, fenceTime);
		if (status != B_OK)
			return status;
	}

	if (!fIhRunning) {
		Log("engine: irq test: the IH is not running");
		return B_DEV_NOT_READY;
	}

	status_t status = B_OK;
	bigtime_t total = 0;
	// Holds the engine lock: bound the whole run, not only each fence.
	bigtime_t deadline = system_time() + kIrqTestDeadline;
	for (uint32 i = 0; i < count; i++) {
		if (system_time() >= deadline) {
			Log("engine: irq test: stopped after %" B_PRIu32 " fences, the "
				"run's time limit passed", i);
			status = B_TIMED_OUT;
			break;
		}
		bigtime_t start = system_time();
		uint32 sequence;
		status = submit_fence(fGpu, fRing, true, sequence);
		if (status != B_OK) {
			Log("engine: irq test: cannot submit fence %" B_PRIu32 ": %s",
				i, strerror(status));
			break;
		}

		bigtime_t waited;
		status = fFences.Wait(sequence, kIrqFenceTimeout, &waited);
		bigtime_t latency = system_time() - start;
		if (status == B_OK && waited >= kIrqFenceTimeout) {
			// Signalled, but no interrupt woke us before the timeout.
			Log("engine: irq test: fence %" B_PRIu32 " signalled, but no "
				"interrupt woke the waiter", sequence);
			status = B_TIMED_OUT;
		} else if (status != B_OK) {
			Log("engine: irq test: fence %" B_PRIu32 " timed out, write-back "
				"has %" B_PRIu32, sequence, fFences.LastSignalled());
		}
		if (status != B_OK)
			break;

		if (result.completed == 0 || latency < result.latencyMin)
			result.latencyMin = latency;
		if (latency > result.latencyMax)
			result.latencyMax = latency;
		total += latency;
		result.completed++;
	}
	if (result.completed > 0)
		result.latencyAvg = total / result.completed;

	fIh.GetStats(result.stats);
	return status;
}


void
Engine::Shutdown()
{
	_StopInterrupts();

	if (!fRunning || fDead)
		return;

	Log("engine: shutting down");
	StopGfx(fGpu, fRing);
	fRunning = false;
}


status_t
Engine::_Start(uint32& steps)
{
	fRunning = false;

	bool smuContacted;
	status_t status = LoadFirmwareThroughSmu(fGpu, fSmu, smuContacted);
	if (status != B_OK) {
		// Before the SMU was asked anything (a missing file, no memory),
		// nothing changed, and the next call may try again.
		if (smuContacted)
			_Die("the SMU firmware load failed");
		return status;
	}
	steps |= kStepFirmware;

	status = StartGfx(fGpu, fRing);
	if (status != B_OK) {
		if (fRing.buffer.cpu == NULL || fRing.writeBack.cpu == NULL
			|| fRing.clearState.cpu == NULL) {
			// no memory: the CP and the RLC were not touched
			return status;
		}
		_Die("the gfx start failed");
		return status;
	}
	steps |= kStepStart;
	fRunning = true;
	return B_OK;
}


void
Engine::_StartInterrupts()
{
	fFences.SetAddress(fence_address(fRing));

	// Init() allocates on the first call only, and programs the IH afresh
	// (also after the CP was restarted).
	status_t status = fIh.Init();
	if (status == B_OK) {
		fIh.SetEopHook(&FenceTimeline::EopHook, &fFences);
		status = fIh.Start(fPci, fPciModule);
	}
	if (status != B_OK) {
		Log("engine: cannot start the IH (%s), fences stay polled",
			strerror(status));
		return;
	}

	fFences.SetInterrupts(true);
	enable_eop_interrupt(fGpu, true);
	fIhRunning = true;
	Log("engine: IH running, fences wake by interrupt");
}


void
Engine::_StopInterrupts()
{
	if (!fIhRunning)
		return;

	enable_eop_interrupt(fGpu, false);
	fFences.SetInterrupts(false);
	fIh.Stop();
	fIhRunning = false;
	Log("engine: IH stopped, fences are polled");
}


void
Engine::_Die(const char* why)
{
	Log("engine: %s; the engine is dead until the next boot", why);
	dump_state(fGpu, fRing, why);
	_StopInterrupts();
	fRunning = false;
	fDead = true;
}


}	// namespace gfx8
