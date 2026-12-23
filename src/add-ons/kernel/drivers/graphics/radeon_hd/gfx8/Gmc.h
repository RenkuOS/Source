/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_GMC_H
#define GFX8_GMC_H


// The GPU's virtual memory as the memory controller (GMC 8.1) sees it: the
// L1 TLB and the L2 that walks page tables, and VM contexts 1-15 (VMIDs
// 1-15), each with its own page directory (GpuVm). VM context 0 and the
// system aperture, which the display and the gfx ring (VMID 0) use, are
// left as they are.
//
// On VI, contexts 1-15 share one VM_CONTEXT1_CNTL/CNTL2, one
// VM_CONTEXT1_PAGE_TABLE_START/END_ADDR and one fault default address and
// fault status; only the page table base is per context. So all address
// spaces have the same VA range and depth, and ENABLE_CONTEXT switches all
// 15 at once: it stays on once Init() succeeded, and a VMID that has no
// address space points at an empty page directory of Gmc's own, where every
// access faults into the dummy page.
//
// The fault registers (VM_CONTEXT1_PROTECTION_FAULT_*) have one owner, the
// IH's interrupt handler, which reads and clears them; Gmc only reads them
// (ReadFault()) and programs CNTL2 to kCntl2 in Init().
//
// Not thread-safe: the caller serializes all calls. Must not be used from
// an interrupt handler (InvalidateMmio() polls with snooze()).


#include "Gpu.h"


namespace gfx8 {


class Gmc {
public:
	enum {
		kFirstVmid = 1,
		kVmidCount = 16,	// VMIDs 0-15; 0 is the system context
		// log2 of the PTEs in a page table (VM_CONTEXT1_CNTL
		// PAGE_TABLE_BLOCK_SIZE is this minus 9), shared by all contexts.
		// 9 makes a page table exactly one 4 KB page, covering 2 MB of VA:
		// the smallest legal block size, chosen because GpuVm allocates its
		// tables a page at a time. (Linux's amdgpu_vm_adjust_size() would
		// pick 13 on VI, i.e. 64 KB tables.)
		kBlockBits = 9,
		// The largest VA range a context can have: Gmc's empty page
		// directory covers this much (16 KB of directory with GpuVm's
		// block size). 4 GB is what Linux's gmc_v8_0_gart_enable() started
		// contexts 1-15 with, and plenty while engine memory comes from a
		// 2 MB region.
		kMaxVaPages = 1 << 20
	};

	// VM_CONTEXT1_CNTL2 as Init() programs it: interrupts for every fault,
	// not only the first (ENABLE_INTERRUPT_PROCESSING_FOR_SUBSEQUENT_
	// FAULTS_PER_CONTEXT, as Linux). The IH writes it back after pulsing
	// CLEAR_PROTECTION_FAULT_STATUS_ADDR (bit 0).
	static const uint32			kCntl2 = 0x4;
	static const uint32			kCntl2ClearFault = 0x1;

	explicit					Gmc(Gpu& gpu);

	// Turns on the L1 TLB and the L2 as gmc_v8_0_gart_enable() does,
	// allocates the dummy page and the empty page directory (from
	// gpu.Allocate(); the dummy page is filled with type-3 NOPs, so that an
	// IB fetch that faults runs nothing), points VMIDs 1-15 at the empty
	// directory (or their address space's) and switches contexts 1-15 on.
	// A second call re-applies the L1/L2 setup and the contexts' state
	// without allocating anything. Returns
	// B_NOT_SUPPORTED if MC_VM_FB_OFFSET is 0 (not an APU carve-out).
			status_t			Init();
			bool				IsInitialized() const
									{ return fInitialized; }

	// Gives VMID `vmid` (1-15) the page directory at MC address
	// `pageDirectoryMc` (GpuVm::PageDirectoryMc()), covering VA pages
	// [vaStartPage, vaEndPage]. The range is shared by all contexts: while
	// no VMID has an address space, the call sets it; later ones must ask
	// for the same one (else B_BAD_VALUE). A GpuVm's tables are indexed
	// from VA 0, so vaStartPage must be 0 (else B_BAD_VALUE) and vaEndPage
	// GpuVm::VaPages() - 1. Invalidates the VMID's TLB entries. Fails only
	// on its argument checks, before changing anything.
			status_t			EnableContext(uint32 vmid,
									uint64 pageDirectoryMc,
									uint64 vaStartPage, uint64 vaEndPage);

	// Points `vmid` back at the empty directory and invalidates it. The
	// contexts stay enabled.
			void				DisableContext(uint32 vmid);

	// VM_INVALIDATE_REQUEST for `vmid` (0-15) from the CPU, then polls
	// VM_INVALIDATE_RESPONSE for up to 10 ms. Returns B_TIMED_OUT if the
	// MC did not acknowledge it, without logging: callers treat that as a
	// warning (Linux never polls the response; Stoney's ack is unproven).
			status_t			InvalidateMmio(uint32 vmid);

	// The fault registers of contexts 1-15 as they are now
	// (VM_CONTEXT1_PROTECTION_FAULT_STATUS, _ADDR as a page number,
	// _MCCLIENT), for information: they are not cleared (the IH does
	// that). The STATUS holds the faulting VMID.
			void				ReadFault(uint32& status,
									uint32& addrPage, uint32& mcClient);

	// The page directory MC address of `vmid` if it has an address space
	// (EnableContext()), else 0.
			uint64				DirectoryFor(uint32 vmid) const;

			uint32				EnabledVmids() const { return fEnabled; }

	// The dword at byte `offset` of the page faulting accesses go to
	// (for the VM test: where its faulting write landed).
			uint32				FaultPageDword(uint32 offset) const;
	// Puts a NOP back there.
			void				ResetFaultPageDword(uint32 offset);
	// One log line of the fault-related MC registers as they are now.
			void				LogFaultRegisters(const char* when);

private:
			void				_SetUpTranslation();
			void				_WriteBase(uint32 vmid, uint64 directoryMc);
			uint32				_ContextControl() const;

			Gpu&				fGpu;
			bool				fInitialized;
			uint64				fVramBase;		// system address of VRAM 0
			GpuMemory			fDummyPage;
			area_id				fFaultPageArea;
			volatile uint32*	fFaultPage;
			phys_addr_t			fFaultPagePhys;
			GpuMemory			fEmptyDirectory;
			uint32				fEnabled;		// bit n: VMID n has a context
			uint64				fDirectory[kVmidCount];
			uint64				fVaStartPage;	// the shared range
			uint64				fVaEndPage;
};


}	// namespace gfx8


#endif	// GFX8_GMC_H
