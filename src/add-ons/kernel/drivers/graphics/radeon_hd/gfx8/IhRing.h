/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_IH_RING_H
#define GFX8_IH_RING_H


// The interrupt handler ring (IH) of a GFX8 APU (OSS 3.0.1, Carrizo and
// Stoney): the GPU writes a 16-byte vector into a ring for each interrupt
// source that fires (CP end of pipe, VM faults, ...) and raises one PCI
// interrupt, MSI or the legacy line. The handler walks the new vectors,
// counts them and hands the gfx ring's end-of-pipe entries to a hook. The
// ring and its wptr write-back come from the engine's permanent memory.
// Not thread-safe: the caller serializes Init(), Start(), Stop() and
// SetEopHook().


#include <PCI.h>

#include "Gpu.h"


namespace gfx8 {


class IhRing {
public:
	struct Stats {
		uint64		interrupts;		// handler calls that found work (or MSI)
		uint64		entries;		// vectors walked
		uint64		overflows;		// ring overflows (vectors were lost)
		uint64		eop;			// CP end of pipe on gfx ring 0
		uint64		vmFaults;		// VM page/protection faults
		uint64		unknown;		// any other source
		bool		msi;			// the handler runs on an MSI vector
		// The last VM fault, as gmc_v8_0_process_interrupt() reads it:
		// VM_CONTEXT1_PROTECTION_FAULT_STATUS/_ADDR (a page number)/
		// _MCCLIENT and the vector's own fields. The handler reads and
		// clears these registers once per pass (later fault vectors of the
		// pass are only counted) and skips them if they read 0/0.
		uint32		lastFaultStatus;
		uint32		lastFaultAddr;
		uint32		lastFaultMcClient;
		uint32		lastFaultSource;	// 146 or 147
		uint32		lastFaultSrcData;
		uint32		lastFaultVmid;
		// The last vector counted as unknown, to tell a flood's source.
		uint32		lastUnknownSource;
		uint32		lastUnknownSrcData;
		// CP privileged register (184) and instruction (185) faults, and
		// the last one's vector fields (ring_id: me, pipe, queue).
		uint64		privRegFaults;
		uint64		privInstrFaults;
		uint32		lastPrivSource;
		uint32		lastPrivSrcData;
		uint32		lastPrivRingId;
	};

	// Runs in interrupt context, once per end-of-pipe vector of gfx ring 0:
	// it must not block, allocate or take a mutex (a spinlock or a
	// ConditionVariable::NotifyAll() is fine).
	typedef void (*EopHook)(void* cookie);
	// The same, once per privileged register (184) or instruction (185)
	// fault vector of the CP; `source` is the vector's source ID.
	typedef void (*FaultHook)(void* cookie, uint32 source);

	explicit					IhRing(Gpu& gpu);
								~IhRing();

	// Allocates the ring (64 KB) and its wptr write-back (on the first call
	// only) and programs the IH as cz_ih_irq_init() does, but leaves it
	// disabled. May be called again while the ring is stopped, e.g. after a
	// failed Start().
			status_t			Init();

	// Installs the interrupt handler (an MSI vector if the device has one,
	// else the shared legacy line) and enables the IH. Init() first.
			status_t			Start(pci_info* pci,
									pci_module_info* pciModule);

	// Disables the IH, removes the handler and gives the MSI vector back.
			void				Stop();

	// Call while stopped (before Start()); a NULL hook only counts.
			void				SetEopHook(EopHook hook, void* cookie);
	// Call while stopped (before Start()); a NULL hook only counts.
			void				SetFaultHook(FaultHook hook, void* cookie);

	// A snapshot; the counters may be mid-update.
			void				GetStats(Stats& stats) const;

private:
	static	int32				_Interrupt(void* data);
			int32				_Handle();
			uint32				_Wptr(uint32 wptr);
			void				_Decode();
			void				_Disable();
			void				_ResetPointers();

			Gpu&				fGpu;
			GpuMemory			fMemory;	// the ring, then the write-back
			volatile uint32*	fRing;
			volatile uint32*	fWriteBack;
			uint64				fWriteBackGpu;
			area_id				fDummyArea;
			phys_addr_t			fDummyPage;

			pci_info*			fPci;
			pci_module_info*	fPciModule;
			int32				fVector;	// -1 while stopped
			bool				fMsi;

			uint32				fRptr;		// in bytes, owned by the handler
			bool				fEopSeen;
			bool				fFaultSeen;	// in this pass
			EopHook				fEopHook;
			void*				fEopCookie;
			FaultHook			fFaultHook;
			void*				fFaultCookie;
			Stats				fStats;
};


}	// namespace gfx8


#endif	// GFX8_IH_RING_H
