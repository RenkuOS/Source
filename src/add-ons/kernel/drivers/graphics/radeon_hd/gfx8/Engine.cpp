/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Engine.h"

#include <string.h>

#include "RingInternal.h"


namespace gfx8 {


Engine::Engine(volatile uint32* registers, uint8* frameBuffer,
	uint64 vramStart, uint64 regionOffset, uint64 regionSize)
	:
	fGpu(registers, frameBuffer, vramStart, regionOffset, regionSize),
	fRunning(false),
	fDead(false)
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
		status_t status = _Start(steps);
		if (status != B_OK)
			return status;
	} else if (!GfxIsOurs(fGpu, fRing)) {
		Log("engine: the RLC or the CP was restarted by someone else, "
			"restarting them on our memory");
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
	return B_OK;
}


void
Engine::Shutdown()
{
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
Engine::_Die(const char* why)
{
	Log("engine: %s; the engine is dead until the next boot", why);
	dump_state(fGpu, fRing, why);
	fRunning = false;
	fDead = true;
}


}	// namespace gfx8
