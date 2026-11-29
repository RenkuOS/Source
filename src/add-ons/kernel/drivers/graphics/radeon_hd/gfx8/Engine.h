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
// until the next boot. Not thread-safe: the caller locks.


#include "Gpu.h"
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

	// The region is [regionOffset, regionOffset + regionSize) of the
	// carve-out, which the CPU sees at frameBuffer and the GPU at
	// vramStart. Both mappings must stay valid while the Engine exists.
								Engine(volatile uint32* registers,
									uint8* frameBuffer, uint64 vramStart,
									uint64 regionOffset, uint64 regionSize);

	// Brings the engine up if it isn't running, or restarts the RLC and
	// the CP on our memory if someone else took them over, then runs the
	// ring and fence tests. Returns B_DEV_NOT_READY without touching the
	// hardware once the engine is dead.
			status_t			Test(uint32& steps, bigtime_t& fenceTime);

	// For driver unload: waits briefly for the CP, halts it and stops the
	// RLC. The memory stays as it is.
			void				Shutdown();

			bool				IsRunning() const { return fRunning; }

private:
			status_t			_Start(uint32& steps);
			void				_Die(const char* why);

			Gpu					fGpu;
			SmuMemory			fSmu;
			Ring				fRing;
			bool				fRunning;
			bool				fDead;
};


}	// namespace gfx8


#endif	// GFX8_ENGINE_H
