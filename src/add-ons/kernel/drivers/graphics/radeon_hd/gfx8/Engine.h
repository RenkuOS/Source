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
// interrupt; without the IH they are polled. It also sets up the GPU's
// virtual memory (Gmc); without it, the engine works in VMID 0 only. Not
// thread-safe: the caller locks.


#include <PCI.h>

#include "Fence.h"
#include "Gmc.h"
#include "Gpu.h"
#include "GpuVm.h"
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

	// What VmTest() reports as passed (radeon_gpu_debug_vm_test::result).
	enum {
		kVmStepGmc			= 0x01,
		kVmStepVramWrite	= 0x02,
		kVmStepSystemWrite	= 0x04,
		kVmStepFaultRaised	= 0x08,
		kVmStepNoStall		= 0x10,
		kVmStepFaultCleared	= 0x20
	};

	struct VmTestResult {
		uint32			steps;
		uint64			faultVa;
		uint32			faultVmid;
		uint32			faultStatus;
		uint64			vmFaults;		// IhRing's count after the test
		bigtime_t		latency;		// mapped IB: submit to wake
	};

	// The region is [regionOffset, regionOffset + regionSize) of the
	// carve-out, which the CPU sees at frameBuffer and the GPU at
	// vramStart, and whose usable size is vramSize. Both mappings, pci and
	// the PCI module must stay valid while the Engine exists.
								Engine(volatile uint32* registers,
									uint8* frameBuffer, uint64 vramStart,
									uint64 vramSize, uint64 regionOffset,
									uint64 regionSize,
									pci_info* pci,
									pci_module_info* pciModule);
								~Engine();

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

	// Brings the engine up as IrqTest() does, then runs IBs in VM context 1
	// on a test VM (made once per boot, from the engine's region): one that
	// writes to a VRAM and a system page through their mappings, and two
	// that write to unmapped addresses, which must each raise a fault
	// (read and cleared by the IH) without stalling the CP. VMID 1 points
	// back at the empty directory afterwards. Returns B_DEV_NOT_READY if
	// the IH or the GMC isn't running.
			status_t			VmTest(VmTestResult& result);

	// For driver unload: stops the IH, waits briefly for the CP, halts it
	// and stops the RLC. The memory stays as it is.
			void				Shutdown();

			bool				IsRunning() const { return fRunning; }
			bool				InterruptsRunning() const
									{ return fIhRunning; }

private:
	// GpuVm's memory from the engine's region, which is never freed.
	class RegionAllocator : public GpuVm::Allocator {
	public:
								RegionAllocator(Gpu& gpu) : fGpu(gpu) {}
		virtual	status_t		Allocate(size_t size, size_t alignment,
									GpuVm::Memory& memory);
		virtual	void			Free(const GpuVm::Memory& memory);

	private:
				Gpu&			fGpu;
	};

			status_t			_Start(uint32& steps);
			void				_InitGmc();
			status_t			_SetUpVmTest();
			status_t			_RunVmIb(const uint32* packets, uint32 count,
									uint32 offset, const char* what,
									bigtime_t* _latency = NULL);
			status_t			_RunFaultIb(uint64 va, uint32 offset,
									const char* what, bool& _recorded);
			void				_StartInterrupts();
			void				_StopInterrupts();
			void				_Die(const char* why);

			Gpu					fGpu;
			SmuMemory			fSmu;
			Ring				fRing;
			FenceTimeline		fFences;
			IhRing				fIh;
			uint64				fVramSize;
			Gmc					fGmc;
			RegionAllocator		fVmAllocator;
			GpuVm*				fTestVm;
			status_t			fTestVmStatus;	// 1 until the first try
			GpuMemory			fTestVram;
			GpuMemory			fTestIb;
			area_id				fTestSystemArea;
			volatile uint32*	fTestSystem;
			phys_addr_t			fTestSystemPhys;
			pci_info*			fPci;
			pci_module_info*	fPciModule;
			bool				fRunning;
			bool				fDead;
			bool				fIhRunning;
			bool				fGmcReady;
};


}	// namespace gfx8


#endif	// GFX8_ENGINE_H
