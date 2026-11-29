/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_ENGINE_H
#define GFX8_ENGINE_H


// The 3D engine of a GFX8 APU as radeon_hd owns it: brought up on first use
// (firmware through the SMU, golden registers, RLC, CP gfx ring 0) and kept
// up for the rest of the boot, like Linux's driver keeps it. Its memory
// comes from a region of the carve-out that nothing else uses and is never
// freed, since the SMU, the RLC and the CP keep its addresses. After a
// failure that leaves the hardware in an unknown state, the engine is dead
// until the next boot. Once the engine passed its tests, it starts the
// interrupt handler ring (IH) and its fences wake their waiters by
// interrupt; without the IH they are polled. Not thread-safe: the caller
// locks.


#include <PCI.h>

#include "Fence.h"
#include "Gpu.h"
#include "IhRing.h"
#include "Steps.h"


namespace gfx8 {


class Engine {
public:
	// What Test() reports as passed (radeon_gpu_debug_gfx_test::
	// result_steps).
	enum {
		kStepFirmware	= 0x01,
		kStepStart		= 0x02,
		kStepRing		= 0x04,
		kStepFence		= 0x08
	};

	// What IrqTest() reports.
	struct IrqTestResult {
		uint32			completed;
		bigtime_t		latencyMin;		// submit to wake
		bigtime_t		latencyAvg;
		bigtime_t		latencyMax;
		IhRing::Stats	stats;
	};

	// The region is [regionOffset, regionOffset + regionSize) of the
	// carve-out, which the CPU sees at frameBuffer and the GPU at
	// vramStart. Both mappings, pci and the PCI module must stay valid
	// while the Engine exists.
								Engine(volatile uint32* registers,
									uint8* frameBuffer, uint64 vramStart,
									uint64 regionOffset, uint64 regionSize,
									pci_info* pci,
									pci_module_info* pciModule);

	// Brings the engine up if it isn't running, or restarts the RLC and
	// the CP on our memory if someone else took them over, then runs the
	// ring and fence tests. Returns B_DEV_NOT_READY without touching the
	// hardware once the engine is dead.
			status_t			Test(uint32& steps, bigtime_t& fenceTime);

	// Brings the engine up as Test() does if it isn't running (or isn't
	// ours), then submits `count` fences one at a time and waits for each
	// by interrupt (1 s each, stopping at the first timeout). Returns
	// B_DEV_NOT_READY if the IH isn't running. The stats are filled in
	// whenever the IH runs, also for count 0 and after a timeout.
			status_t			IrqTest(uint32 count, IrqTestResult& result);

	// For driver unload: stops the IH, waits briefly for the CP, halts it
	// and stops the RLC. The memory stays as it is.
			void				Shutdown();

			bool				IsRunning() const { return fRunning; }
			bool				InterruptsRunning() const
									{ return fIhRunning; }

private:
			status_t			_Start(uint32& steps);
			void				_StartInterrupts();
			void				_StopInterrupts();
			void				_Die(const char* why);

			Gpu					fGpu;
			SmuMemory			fSmu;
			Ring				fRing;
			FenceTimeline		fFences;
			IhRing				fIh;
			pci_info*			fPci;
			pci_module_info*	fPciModule;
			bool				fRunning;
			bool				fDead;
			bool				fIhRunning;
};


}	// namespace gfx8


#endif	// GFX8_ENGINE_H
