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
// virtual memory (Gmc); without it, the engine works in VMID 0 only.
//
// Locking: the caller (the render node's engine lock) serializes every
// method, except those marked "without the caller's lock". Inside, the
// engine has its own lock (fLock, a recursive lock taken inside the
// caller's): every method that puts packets on the ring or touches the CP
// takes it, and so does WaitSequence() to recover from a hang, so that a
// recovery from a waiter cannot run in the middle of a Submit().


#include <PCI.h>
#include <kernel/lock.h>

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

	// --- Client address spaces (milestone 4a) ---------------------------
	// The caller (the render node) holds the engine lock for all of these.
	// Each client's GpuVm is built on GetGpu() with VaSize(), so that every
	// context shares the one VA range Gmc allows.

	// The first VMID clients get; VMID 1 stays with VmTest().
	enum { kFirstClientVmid = 2 };

	// The part of a client's address space it may map buffer objects into,
	// [kClientVaStart, kClientVaEnd) (radeon_gpu_info::va_start/va_end).
	// Below it, the first MB stays unmapped so that NULL-based accesses
	// fault (Linux keeps 64 KB, AMDGPU_VA_RESERVED_BOTTOM). Above it, the
	// top 2 MB (one page table) of VaSize() belong to the kernel, since an
	// IB runs in the VMID of its INDIRECT_BUFFER packet and must be mapped
	// in it: BindVm() maps the engine's copy IB page, shared by every
	// client, at kKernelVa, and the client's own fence IB page (from its
	// VM, freed with it) at kFenceIbVa, both read and execute only.
	static const uint64			kClientVaStart = 1024 * 1024;
	static const uint64			kKernelVaSize = 2 * 1024 * 1024;
	static const uint64			kClientVaEnd
									= GpuVm::kDefaultVaSize - kKernelVaSize;
	static const uint64			kKernelVa = kClientVaEnd;
	static const uint64			kFenceIbVa = kKernelVa + B_PAGE_SIZE;

			Gpu&				GetGpu() { return fGpu; }
			uint64				VramSize() const { return fVramSize; }
	// The VA size of every context, the test VM's included.
	static	uint64				VaSize() { return GpuVm::kDefaultVaSize; }

	// Brings the engine up as IrqTest() does if needed, maps the engine's
	// copy IB page at kKernelVa in `vm` and a fence IB page of `vm`'s own
	// (GpuVm::AllocateKernelPage()) at kFenceIbVa (read and execute; the
	// page table comes from `vm`'s allocator), then reserves a free VMID
	// (kFirstClientVmid-15) and points it at `vm`'s directory. `vm` must
	// have been made with VaSize(), bound only once, and stay alive until
	// UnbindVm(). B_BUSY if no VMID is free, B_DEV_NOT_READY if the GMC or
	// the IH isn't running or the engine is dead.
			status_t			BindVm(GpuVm& vm, uint32& vmid);
	// Points `vmid` back at the empty directory, invalidates its TLB and
	// frees it. The caller makes sure the GPU no longer runs work for it.
			void				UnbindVm(uint32 vmid);
	// Invalidates `vmid`'s TLB after its page tables changed (a timeout of
	// the ack is only logged). UnbindVm() and FlushVm() also work on a dead
	// engine: they only touch the memory controller.
			void				FlushVm(uint32 vmid);
	// How many client VMIDs are free (0 once the engine is dead).
			uint32				FreeVmids() const;

	// Runs one IB in `vmid` (bound with BindVm()) that copies `size` bytes
	// (a multiple of 4, at most kCopyTestMaxSize, the ranges not
	// overlapping) from VA `src` to VA `dst` with CP DMA (DMA_DATA, in
	// pieces of at most 1 MB), and waits for its fence by interrupt. The
	// caller has checked the ranges are mapped. Brings the engine up again
	// if someone else took it over. B_BAD_VALUE for bad arguments, B_ERROR
	// if the copy raised a VM fault; a fence timeout makes the engine dead.
	// The copy's writes are visible to the CPU when it returns B_OK.
	static const uint64			kCopyTestMaxSize = 16 * 1024 * 1024;
			status_t			CopyTest(uint32 vmid, uint64 src, uint64 dst,
									uint64 size, bigtime_t& latency);

	// --- Command submission (milestone 4b) ------------------------------

	struct SubmitIb {
		uint64			va;			// in the client's VMID
		uint32			dwords;
	};

	// Under the caller's lock. Puts `count` IBs on gfx ring 0 for `vmid`
	// (bound with BindVm()): pipeline sync, VM flush, the IBs with the
	// VMID in their INDIRECT_BUFFER packets, then, if `userFenceVa` is not
	// 0, the fence IB (from the VMID's fence IB page, also in `vmid`) that
	// writes the 64-bit sequence to that VA of `vmid` (8-aligned; the
	// caller has checked it is mapped writeable) at end of pipe, then the
	// kernel fence with interrupt. Returns the device-wide 64-bit
	// sequence. Waits for ring space at most until the hang timeout (then
	// runs hang recovery and fails: B_BUSY if the engine survived and
	// `vmid` isn't the guilty one). B_NOT_ALLOWED if `vmid` is guilty
	// since its BindVm(), B_DEV_NOT_READY once dead, B_BAD_VALUE for an
	// unbound VMID, a count of 0 or more than kMaxSubmitIbs, an IB of 0 or
	// more than 0xfffff dwords or not 4-byte aligned, or a user fence not
	// 8-aligned. B_BUSY also if kFenceSlots sequences are outstanding (the
	// ring holds fewer). At most 2^31 sequences may be outstanding.
	enum { kMaxSubmitIbs = 4 };
			status_t			Submit(uint32 vmid, const SubmitIb* ibs,
									uint32 count, uint64 userFenceVa,
									uint64& sequence);

	// The fence IB page holds kFenceSlots IBs of kFenceSlotDwords dwords;
	// sequence s uses slot s % kFenceSlots.
	enum {
		kFenceSlotDwords	= 16,
		kFenceSlots			= B_PAGE_SIZE / (kFenceSlotDwords * 4)
	};

	// Under the caller's lock. Brings the engine up as BindVm() does if
	// needed, then returns what StartGfx() last read back and the firmware
	// the SMU load put in place (`firmware` points into the engine, valid
	// for its lifetime; the header fields of each image stay).
			status_t			QueryConfig(GfxConfig& config,
									const SmuMemory*& firmware);

	// Without the caller's lock (it takes fLock itself only to recover
	// from a hang); not interruptible by signals. Waits until `sequence`
	// (64-bit, issued) has signalled or `deadline` (absolute
	// system_time()) passes; B_OK or B_TIMED_OUT, at once for a deadline
	// already past. Sequence 0 is B_OK; one not yet issued B_BAD_VALUE.
	// Before each wait slice (at most kWaitSlice) it checks for a hang:
	// the ring made no progress for kHangTimeout while work was
	// outstanding, or the CP raised a privileged-access fault. Recovery
	// (one thread at a time; the others re-check after it) marks the
	// VMID of the hung (or faulting) submission guilty, kills its waves
	// (SQ_CMD), and if that doesn't let the ring finish within 10 ms,
	// stops the engine cleanly (halts the CP, signals every sequence,
	// wakes everyone; dead from then on). Then it returns B_OK.
	static const bigtime_t		kWaitSlice = 100000;
			status_t			WaitSequence(uint64 sequence,
									bigtime_t deadline);
	// These five work with or without the caller's lock (lock-free).
	// The last signalled and the last issued sequence; LastSignalled64()
	// is LastSubmitted64() once the engine is dead.
			uint64				LastSignalled64();
			uint64				LastSubmitted64() const;
	// The VMID whose work hung or faulted, sticky until the VMID is next
	// bound: true if `vmid` was guilty since its last BindVm().
			bool				IsGuilty(uint32 vmid) const;
	// Counts engine stops (and, later, resets) since boot; a client
	// compares it with the value at open for RADEON_GPU_CLIENT_RESET.
			uint32				ResetCount() const;
			bool				IsDead() const { return fDead; }

	// Without the caller's lock. Captures and reads the GPU clock counter
	// (RLC_GPU_CLOCK_COUNT, as Linux's gfx_v8_0_get_gpu_clock_counter()),
	// with system_time() read just before and after, interrupts off.
	// B_DEV_NOT_READY unless the engine is running and alive (the caller
	// brings it up first, e.g. with QueryConfig()).
			status_t			ReadGpuClock(uint64& counter,
									bigtime_t& before, bigtime_t& after);

	// The frequency of that counter in kHz: Linux's vi_get_xclk() * 10 for
	// Stoney (100 MHz, although the VBIOS says 48 MHz).
	static const uint32			kGpuCounterFrequency = 100000;

	// How long the ring may make no progress with work outstanding.
	static const bigtime_t		kHangTimeout = 5000000;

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

	// What the engine knows of each outstanding fence, to blame a hang
	// on a VMID. The ring holds at most 64 commits (each is padded to 256
	// dwords), so older entries have always signalled.
	struct Submission {
		uint64			sequence;
		bigtime_t		time;
		uint32			vmid;		// 0: a kernel fence
	};
	enum { kSubmissionLogSize = 128 };

			status_t			_Start(uint32& steps);
			status_t			_BringUp(const char* what);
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

			void				_Submitted(uint32 vmid, bool wasIdle);
			const Submission*	_FindSubmission(uint64 sequence) const;
			const Submission*	_OldestOutstanding(uint64 signalled) const;
			void				_NoteProgress(uint64 signalled);
			void				_NoteRecovered();
			bool				_HangSuspected(uint64 signalled);
			void				_Recover(const char* why);
	static	void				_PrivFaultHook(void* cookie, uint32 source);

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
			GpuMemory			fCopyIb;
			GpuVm::Memory		fFencePages[Gmc::kVmidCount];
				// each bound client VMID's fence IB page (BindVm())
			GfxConfig			fConfig;
			uint32				fClientVmids;	// bit n: VMID n is bound
			uint32				fFlushTimeouts;
			area_id				fTestSystemArea;
			volatile uint32*	fTestSystem;
			phys_addr_t			fTestSystemPhys;
			pci_info*			fPci;
			pci_module_info*	fPciModule;
			recursive_lock		fLock;
			spinlock			fClockLock;
				// ReadGpuClock()'s capture and reads
			Submission			fSubmissions[kSubmissionLogSize];
			uint32				fSubmissionNext;
			int64				fProgressSequence;	// atomic
			int64				fProgressTime;		// atomic
			int32				fPrivFault;			// atomic: source or 0
			int64				fPrivFaultSequence;	// atomic
			int32				fGuiltyVmids;		// atomic: bit n
			int32				fResetCount;		// atomic
			bool				fRunning;
	volatile bool				fDead;
			bool				fIhRunning;
			bool				fGmcReady;
};


}	// namespace gfx8


#endif	// GFX8_ENGINE_H
