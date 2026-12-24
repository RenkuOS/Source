/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 *
 * Parts are ported from Linux, which carries this notice:
 *
 * Copyright 2014 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */


// GPU virtual memory for VMIDs 1-15, following Linux's
// gmc_v8_0_gart_enable() for the L1 TLB, the L2 and contexts 1-15, its
// set_fault_enable_default() and vm_fault_interrupt_state() for the fault
// handling, flush_gpu_tlb() and process_interrupt(). The userland test
// (src/tests/add-ons/accelerants/radeon_hd/gfx8/Vm.cpp) proved the same
// register settings on Stoney with a one-level table; here the contexts
// have Linux's two levels (PAGE_TABLE_DEPTH 1).
//
// Left alone, because the display and VMID 0 (the gfx ring, the IH, the
// fences) depend on them: VM context 0 (VM_CONTEXT0_*), the system aperture
// (MC_VM_SYSTEM_APERTURE_*), MC_VM_FB_LOCATION/FB_OFFSET, the AGP aperture
// (MC_VM_AGP_*) and context 0's half of VM_L2_CNTL4. VM_L2_CNTL3 (L2 bank
// select and big-K fragment size, a tuning register) also stays as the
// firmware left it, as in Vm.cpp. MC_VM_MX_L1_TLB_CNTL is shared with
// VMID 0; Vm.cpp showed that its Linux setting leaves the display and the
// ring working, since their accesses stay inside the system aperture.
//
// Ported-from: Linux v6.12 drivers/gpu/drm/amd/amdgpu/gmc_v8_0.c
// Ported-from-license: MIT


#include "Gmc.h"

#include <KernelExport.h>

#include "RingInternal.h"

#include "vid.h"
#include "gmc_8_1_d.h"


// clflush, as inline assembly: 32-bit x86 builds without SSE2 have no
// __builtin_ia32_clflush, but every CPU with a GFX8 GPU has the instruction.
// GFX8 APUs only exist in x86 machines; radeon_hd is also built for other
// architectures, where this is never reached.
static inline void
flush_cache_line(const void* address)
{
#if defined(__i386__) || defined(__x86_64__)
	asm volatile("clflush %0" : "+m" (*(volatile char*)address));
#else
	(void)address;
	__sync_synchronize();
#endif
}


// gfx8/amd has only gmc_8_1_d.h; the fields used here, from
// Linux v6.12 include/asic_reg/gmc/gmc_8_1_sh_mask.h:
#define MC_VM_MX_L1_TLB_CNTL__ENABLE_L1_TLB_MASK					0x1
#define MC_VM_MX_L1_TLB_CNTL__ENABLE_L1_FRAGMENT_PROCESSING_MASK	0x2
#define MC_VM_MX_L1_TLB_CNTL__SYSTEM_ACCESS_MODE_MASK				0x18
#define MC_VM_MX_L1_TLB_CNTL__SYSTEM_ACCESS_MODE__SHIFT				0x3
#define MC_VM_MX_L1_TLB_CNTL__SYSTEM_APERTURE_UNMAPPED_ACCESS_MASK	0x20
#define MC_VM_MX_L1_TLB_CNTL__ENABLE_ADVANCED_DRIVER_MODEL_MASK		0x40
#define VM_L2_CNTL__ENABLE_L2_CACHE_MASK							0x1
#define VM_L2_CNTL__ENABLE_L2_FRAGMENT_PROCESSING_MASK				0x2
#define VM_L2_CNTL__ENABLE_L2_PTE_CACHE_LRU_UPDATE_BY_WRITE_MASK	0x200
#define VM_L2_CNTL__ENABLE_L2_PDE0_CACHE_LRU_UPDATE_BY_WRITE_MASK	0x400
#define VM_L2_CNTL__ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY_MASK	0x800
#define VM_L2_CNTL__EFFECTIVE_L2_QUEUE_SIZE_MASK					0x38000
#define VM_L2_CNTL__EFFECTIVE_L2_QUEUE_SIZE__SHIFT					0xf
#define VM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE_MASK				0x180000
#define VM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE__SHIFT			0x13
#define VM_L2_CNTL2__INVALIDATE_ALL_L1_TLBS_MASK					0x1
#define VM_L2_CNTL2__INVALIDATE_L2_CACHE_MASK						0x2
#define VM_L2_CNTL4__VMC_TAP_CONTEXT1_PDE_REQUEST_PHYSICAL_MASK		0x1000
#define VM_L2_CNTL4__VMC_TAP_CONTEXT1_PDE_REQUEST_SHARED_MASK		0x2000
#define VM_L2_CNTL4__VMC_TAP_CONTEXT1_PDE_REQUEST_SNOOP_MASK		0x4000
#define VM_L2_CNTL4__VMC_TAP_CONTEXT1_PTE_REQUEST_PHYSICAL_MASK		0x8000
#define VM_L2_CNTL4__VMC_TAP_CONTEXT1_PTE_REQUEST_SHARED_MASK		0x10000
#define VM_L2_CNTL4__VMC_TAP_CONTEXT1_PTE_REQUEST_SNOOP_MASK		0x20000
#define VM_CONTEXT1_CNTL__ENABLE_CONTEXT_MASK						0x1
#define VM_CONTEXT1_CNTL__PAGE_TABLE_DEPTH__SHIFT					0x1
#define VM_CONTEXT1_CNTL__RANGE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK 0x8
#define VM_CONTEXT1_CNTL__RANGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK 0x10
#define VM_CONTEXT1_CNTL__DUMMY_PAGE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK \
	0x40
#define VM_CONTEXT1_CNTL__DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK 0x80
#define VM_CONTEXT1_CNTL__PDE0_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK 0x200
#define VM_CONTEXT1_CNTL__PDE0_PROTECTION_FAULT_ENABLE_DEFAULT_MASK	0x400
#define VM_CONTEXT1_CNTL__VALID_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK 0x1000
#define VM_CONTEXT1_CNTL__VALID_PROTECTION_FAULT_ENABLE_DEFAULT_MASK 0x2000
#define VM_CONTEXT1_CNTL__READ_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK 0x8000
#define VM_CONTEXT1_CNTL__READ_PROTECTION_FAULT_ENABLE_DEFAULT_MASK	0x10000
#define VM_CONTEXT1_CNTL__WRITE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK \
	0x40000
#define VM_CONTEXT1_CNTL__WRITE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK 0x80000
#define VM_CONTEXT1_CNTL__EXECUTE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK \
	0x200000
#define VM_CONTEXT1_CNTL__EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK \
	0x400000
#define VM_CONTEXT1_CNTL__PAGE_TABLE_BLOCK_SIZE__SHIFT				0x18


namespace gfx8 {


// The CNTL bits gmc_v8_0_set_fault_enable_default(adev, true) sets: a
// faulting access goes to the default (dummy) page instead of stalling the
// client.
static const uint32 kFaultDefaultBits
	= VM_CONTEXT1_CNTL__RANGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
	| VM_CONTEXT1_CNTL__DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
	| VM_CONTEXT1_CNTL__PDE0_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
	| VM_CONTEXT1_CNTL__VALID_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
	| VM_CONTEXT1_CNTL__READ_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
	| VM_CONTEXT1_CNTL__WRITE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
	| VM_CONTEXT1_CNTL__EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK;

// The CNTL bits gmc_v8_0_vm_fault_interrupt_state(ENABLE) sets in context
// 1's CNTL (not in context 0's, which stays untouched): every kind of
// fault raises an interrupt, src 146/147, which IhRing counts.
static const uint32 kFaultInterruptBits
	= VM_CONTEXT1_CNTL__RANGE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK
	| VM_CONTEXT1_CNTL__DUMMY_PAGE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK
	| VM_CONTEXT1_CNTL__PDE0_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK
	| VM_CONTEXT1_CNTL__VALID_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK
	| VM_CONTEXT1_CNTL__READ_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK
	| VM_CONTEXT1_CNTL__WRITE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK
	| VM_CONTEXT1_CNTL__EXECUTE_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK;

static const bigtime_t kInvalidateTimeout = 10000;	// 10 ms


Gmc::Gmc(Gpu& gpu)
	:
	fGpu(gpu),
	fInitialized(false),
	fVramBase(0),
	fFaultPageArea(-1),
	fFaultPage(NULL),
	fFaultPagePhys(0),
	fEnabled(0),
	fVaStartPage(0),
	fVaEndPage(kMaxVaPages - 1)
{
	fDummyPage.cpu = NULL;
	fDummyPage.gpu = 0;
	fDummyPage.size = 0;
	fEmptyDirectory = fDummyPage;
	for (uint32 i = 0; i < kVmidCount; i++)
		fDirectory[i] = 0;
}


status_t
Gmc::Init()
{
	uint32 fbOffset = fGpu.Read(mmMC_VM_FB_OFFSET);
	if (fbOffset == 0) {
		Log("gmc: MC_VM_FB_OFFSET is 0: no carve-out to build VRAM PTEs for");
		return B_NOT_SUPPORTED;
	}
	uint64 vramBase = (uint64)fbOffset << 22;

	if (!fInitialized) {
		// The dummy page (adev->dummy_page_addr): where faulting accesses
		// of contexts 1-15 go. The empty directory: zeroed, so every PDE is
		// invalid and every access of a VMID pointing at it faults.
		// Engine memory is never freed, so a retry after a failure keeps
		// what the failed call got.
		status_t status = B_OK;
		if (fDummyPage.size == 0)
			status = fGpu.Allocate(4096, fDummyPage);
		if (status == B_OK && fEmptyDirectory.size == 0) {
			status = fGpu.Allocate(
				((size_t)kMaxVaPages >> kBlockBits) * sizeof(uint64),
				fEmptyDirectory);
		}
		if (status != B_OK) {
			Log("gmc: no GPU memory for the dummy page and empty directory");
			return status;
		}

		// Where faulting accesses go: a page of ordinary RAM, as Linux's
		// adev->dummy_page_addr, never freed (the area is kept for the
		// boot, like the Gmc). With ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY
		// the MC sends them there as system memory requests; a page of
		// the carve-out (as before) put them on that path into reserved
		// memory just below the GPU's BAR, the suspect of build 16's reset.
		if (fFaultPageArea < 0) {
			void* address;
			area_id area = create_area("radeon_hd gmc fault page", &address,
				B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE, B_32_BIT_CONTIGUOUS,
				B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
			physical_entry entry;
			if (area >= 0
				&& get_memory_map(address, B_PAGE_SIZE, &entry, 1) == B_OK) {
				fFaultPageArea = area;
				fFaultPage = (volatile uint32*)address;
				fFaultPagePhys = entry.address;
				for (uint32 i = 0; i < B_PAGE_SIZE / 4; i++)
					fFaultPage[i] = PACKET3(PACKET3_NOP, 0x3fff);
				// The MC may read it without snooping: into DRAM now.
				for (uint32 i = 0; i < B_PAGE_SIZE; i += 64)
					flush_cache_line((void*)((addr_t)address + i));
				__sync_synchronize();
			} else {
				if (area >= 0)
					delete_area(area);
				Log("gmc: no RAM page for faulting accesses");
				return area < 0 ? area : B_ERROR;
			}
		}
		// NOPs, as Vm.cpp proved: an IB fetch redirected here runs nothing.
		volatile uint32* dummy = (volatile uint32*)fDummyPage.cpu;
		for (size_t i = 0; i < fDummyPage.size / 4; i++)
			dummy[i] = PACKET3(PACKET3_NOP, 0x3fff);
		flush_hdp(fGpu);
		fVramBase = vramBase;
		for (uint32 i = kFirstVmid; i < kVmidCount; i++)
			fDirectory[i] = fEmptyDirectory.gpu;
		fInitialized = true;
	} else if (vramBase != fVramBase) {
		Log("gmc: MC_VM_FB_OFFSET changed from %#" B_PRIx64 " to %#" B_PRIx64,
			fVramBase >> 22, vramBase >> 22);
		return B_ERROR;
	}

	_SetUpTranslation();

	Log("gmc: L1 TLB 0x%08" B_PRIx32 " L2 0x%08" B_PRIx32 " CNTL4 0x%08"
		B_PRIx32 ", contexts 1-15 0x%08" B_PRIx32 " (VMIDs %#" B_PRIx32
		"), dummy page MC %#" B_PRIx64 ", empty directory MC %#" B_PRIx64
		"; system aperture 0x%" B_PRIx32 "-0x%" B_PRIx32 ", AGP 0x%" B_PRIx32
		"-0x%" B_PRIx32 " (not touched)", fGpu.Read(mmMC_VM_MX_L1_TLB_CNTL),
		fGpu.Read(mmVM_L2_CNTL), fGpu.Read(mmVM_L2_CNTL4),
		fGpu.Read(mmVM_CONTEXT1_CNTL), fEnabled, fDummyPage.gpu,
		fEmptyDirectory.gpu, fGpu.Read(mmMC_VM_SYSTEM_APERTURE_LOW_ADDR),
		fGpu.Read(mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR),
		fGpu.Read(mmMC_VM_AGP_BOT), fGpu.Read(mmMC_VM_AGP_TOP));
	return B_OK;
}


status_t
Gmc::EnableContext(uint32 vmid, uint64 pageDirectoryMc, uint64 vaStartPage,
	uint64 vaEndPage)
{
	if (!fInitialized)
		return B_NO_INIT;
	if (vmid < kFirstVmid || vmid >= kVmidCount || vaStartPage != 0
		|| vaStartPage > vaEndPage
		|| vaEndPage - vaStartPage >= kMaxVaPages
		|| (pageDirectoryMc & 0xfff) != 0
		|| (pageDirectoryMc >> 12) > 0xfffffff) {
		Log("gmc: VMID %" B_PRIu32 ": bad directory %#" B_PRIx64
			" or range 0x%" B_PRIx64 "-0x%" B_PRIx64, vmid, pageDirectoryMc,
			vaStartPage, vaEndPage);
		return B_BAD_VALUE;
	}

	// START/END are shared by contexts 1-15. Only while all are off (or
	// only `vmid` is on) may the range change.
	if ((fEnabled & ~(1u << vmid)) == 0) {
		fVaStartPage = vaStartPage;
		fVaEndPage = vaEndPage;
		fGpu.Write(mmVM_CONTEXT1_PAGE_TABLE_START_ADDR, (uint32)fVaStartPage);
		fGpu.Write(mmVM_CONTEXT1_PAGE_TABLE_END_ADDR, (uint32)fVaEndPage);
	} else if (vaStartPage != fVaStartPage || vaEndPage != fVaEndPage) {
		Log("gmc: VMID %" B_PRIu32 ": range 0x%" B_PRIx64 "-0x%" B_PRIx64
			" differs from the contexts' shared range 0x%" B_PRIx64 "-0x%"
			B_PRIx64, vmid, vaStartPage, vaEndPage, fVaStartPage, fVaEndPage);
		return B_BAD_VALUE;
	}

	_WriteBase(vmid, pageDirectoryMc);
	fEnabled |= 1u << vmid;
	if (InvalidateMmio(vmid) != B_OK) {
		Log("gmc: warning: VMID %" B_PRIu32 " invalidation not acknowledged "
			"after enabling it (VM_INVALIDATE_RESPONSE 0x%08" B_PRIx32 ")",
			vmid, fGpu.Read(mmVM_INVALIDATE_RESPONSE));
	}
	return B_OK;
}


void
Gmc::DisableContext(uint32 vmid)
{
	if (!fInitialized || vmid < kFirstVmid || vmid >= kVmidCount
		|| (fEnabled & (1u << vmid)) == 0) {
		return;
	}

	_WriteBase(vmid, fEmptyDirectory.gpu);
	fEnabled &= ~(1u << vmid);
	if (InvalidateMmio(vmid) != B_OK) {
		Log("gmc: warning: VMID %" B_PRIu32 " invalidation not acknowledged "
			"after disabling it (VM_INVALIDATE_RESPONSE 0x%08" B_PRIx32 ")",
			vmid, fGpu.Read(mmVM_INVALIDATE_RESPONSE));
	}
}


status_t
Gmc::InvalidateMmio(uint32 vmid)
{
	if (vmid >= kVmidCount)
		return B_BAD_VALUE;

	// gmc_v8_0_flush_gpu_tlb(): bits 0-15 are VM contexts 0-15.
	fGpu.Write(mmVM_INVALIDATE_REQUEST, 1u << vmid);
	return fGpu.Wait(mmVM_INVALIDATE_RESPONSE, 1u << vmid, 1u << vmid,
		kInvalidateTimeout);
}


void
Gmc::ReadFault(uint32& status, uint32& addrPage, uint32& mcClient)
{
	addrPage = fGpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_ADDR);
	status = fGpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_STATUS);
	mcClient = fGpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_MCCLIENT);
}


uint64
Gmc::DirectoryFor(uint32 vmid) const
{
	if (!fInitialized || vmid < kFirstVmid || vmid >= kVmidCount
		|| (fEnabled & (1u << vmid)) == 0) {
		return 0;
	}
	return fDirectory[vmid];
}


//	#pragma mark - private


void
Gmc::_SetUpTranslation()
{
	// Contexts 1-15 off while we change what they use.
	fGpu.Write(mmVM_CONTEXT1_CNTL, _ContextControl()
		& ~VM_CONTEXT1_CNTL__ENABLE_CONTEXT_MASK);

	// The L1 TLB with the advanced driver model (the VMIDs), and accesses
	// outside the system aperture translated.
	uint32 value = fGpu.Read(mmMC_VM_MX_L1_TLB_CNTL);
	value &= ~(MC_VM_MX_L1_TLB_CNTL__SYSTEM_ACCESS_MODE_MASK
		| MC_VM_MX_L1_TLB_CNTL__SYSTEM_APERTURE_UNMAPPED_ACCESS_MASK);
	value |= MC_VM_MX_L1_TLB_CNTL__ENABLE_L1_TLB_MASK
		| MC_VM_MX_L1_TLB_CNTL__ENABLE_L1_FRAGMENT_PROCESSING_MASK
		| (3 << MC_VM_MX_L1_TLB_CNTL__SYSTEM_ACCESS_MODE__SHIFT)
		| MC_VM_MX_L1_TLB_CNTL__ENABLE_ADVANCED_DRIVER_MODEL_MASK;
	fGpu.Write(mmMC_VM_MX_L1_TLB_CNTL, value);

	// The L2, which walks the page tables.
	value = fGpu.Read(mmVM_L2_CNTL);
	value &= ~(VM_L2_CNTL__EFFECTIVE_L2_QUEUE_SIZE_MASK
		| VM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE_MASK);
	value |= VM_L2_CNTL__ENABLE_L2_CACHE_MASK
		| VM_L2_CNTL__ENABLE_L2_FRAGMENT_PROCESSING_MASK
		| VM_L2_CNTL__ENABLE_L2_PTE_CACHE_LRU_UPDATE_BY_WRITE_MASK
		| VM_L2_CNTL__ENABLE_L2_PDE0_CACHE_LRU_UPDATE_BY_WRITE_MASK
		| (7 << VM_L2_CNTL__EFFECTIVE_L2_QUEUE_SIZE__SHIFT)
		| (1 << VM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE__SHIFT)
		| VM_L2_CNTL__ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY_MASK;
	fGpu.Write(mmVM_L2_CNTL, value);
	fGpu.Write(mmVM_L2_CNTL2, fGpu.Read(mmVM_L2_CNTL2)
		| VM_L2_CNTL2__INVALIDATE_ALL_L1_TLBS_MASK
		| VM_L2_CNTL2__INVALIDATE_L2_CACHE_MASK);

	// Context 1-15's directory and table walks go through the MC (the
	// tables are in the carve-out), not as physical or snooped requests.
	fGpu.Write(mmVM_L2_CNTL4, fGpu.Read(mmVM_L2_CNTL4)
		& ~(VM_L2_CNTL4__VMC_TAP_CONTEXT1_PDE_REQUEST_PHYSICAL_MASK
			| VM_L2_CNTL4__VMC_TAP_CONTEXT1_PDE_REQUEST_SHARED_MASK
			| VM_L2_CNTL4__VMC_TAP_CONTEXT1_PDE_REQUEST_SNOOP_MASK
			| VM_L2_CNTL4__VMC_TAP_CONTEXT1_PTE_REQUEST_PHYSICAL_MASK
			| VM_L2_CNTL4__VMC_TAP_CONTEXT1_PTE_REQUEST_SHARED_MASK
			| VM_L2_CNTL4__VMC_TAP_CONTEXT1_PTE_REQUEST_SNOOP_MASK));

	// No identity aperture for context 1.
	fGpu.Write(mmVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR, 0);
	fGpu.Write(mmVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR, 0);
	fGpu.Write(mmVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET, 0);

	// The shared range and every VMID's directory: its address space's, or
	// the empty one.
	fGpu.Write(mmVM_CONTEXT1_PAGE_TABLE_START_ADDR, (uint32)fVaStartPage);
	fGpu.Write(mmVM_CONTEXT1_PAGE_TABLE_END_ADDR, (uint32)fVaEndPage);
	for (uint32 i = kFirstVmid; i < kVmidCount; i++)
		_WriteBase(i, fDirectory[i]);

	// Faults: to the dummy page (its system address, as a VRAM PTE would
	// hold it), without stalling; interrupts for every fault, not only the
	// first (kCntl2, a plain write: the IH writes the same value back).
	fGpu.Write(mmVM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR,
		(uint32)(fFaultPagePhys >> 12));
	fGpu.Write(mmVM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR,
		(uint32)(fFaultPagePhys >> 12));
	fGpu.Write(mmVM_CONTEXT1_CNTL2, kCntl2);

	// On for good: VMIDs without an address space fault on the empty
	// directory.
	fGpu.Write(mmVM_CONTEXT1_CNTL, _ContextControl());

	// gmc_v8_0_flush_gpu_tlb() for every VMID we own (VMID 0's entries
	// are left alone).
	uint32 unacknowledged = 0;
	for (uint32 i = kFirstVmid; i < kVmidCount; i++) {
		if (InvalidateMmio(i) != B_OK)
			unacknowledged |= 1u << i;
	}
	if (unacknowledged != 0) {
		Log("gmc: warning: invalidation not acknowledged for VMIDs %#"
			B_PRIx32 " (VM_INVALIDATE_RESPONSE 0x%08" B_PRIx32 ")",
			unacknowledged, fGpu.Read(mmVM_INVALIDATE_RESPONSE));
	}
}


void
Gmc::_WriteBase(uint32 vmid, uint64 directoryMc)
{
	// The bases of contexts 0-7 and 8-15 are in two banks.
	uint32 reg = vmid < 8 ? mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + vmid
		: mmVM_CONTEXT8_PAGE_TABLE_BASE_ADDR + vmid - 8;
	fGpu.Write(reg, (uint32)(directoryMc >> 12));
	fDirectory[vmid] = directoryMc;
}


uint32
Gmc::FaultPageDword(uint32 offset) const
{
	if (fFaultPage == NULL || offset >= B_PAGE_SIZE)
		return 0;
	// The GPU writes it without snooping, as far as we know: drop the
	// cache line first.
	flush_cache_line((void*)((addr_t)fFaultPage + offset));
	__sync_synchronize();
	return fFaultPage[offset / 4];
}


void
Gmc::ResetFaultPageDword(uint32 offset)
{
	if (fFaultPage == NULL || offset >= B_PAGE_SIZE)
		return;
	fFaultPage[offset / 4] = PACKET3(PACKET3_NOP, 0x3fff);
	flush_cache_line((void*)((addr_t)fFaultPage + offset));
	__sync_synchronize();
}


void
Gmc::LogFaultRegisters(const char* when)
{
	Log("gmc: %s: DEFAULT_ADDR 0x%08" B_PRIx32 " (want 0x%08" B_PRIx32 ") "
		"VM_L2_CNTL 0x%08" B_PRIx32 " CNTL3 0x%08" B_PRIx32 " CONTEXT1_CNTL "
		"0x%08" B_PRIx32 " CNTL2 0x%08" B_PRIx32 " L1_TLB 0x%08" B_PRIx32, when,
		fGpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR),
		(uint32)(fFaultPagePhys >> 12), fGpu.Read(mmVM_L2_CNTL),
		fGpu.Read(mmVM_L2_CNTL3), fGpu.Read(mmVM_CONTEXT1_CNTL),
		fGpu.Read(mmVM_CONTEXT1_CNTL2), fGpu.Read(mmMC_VM_MX_L1_TLB_CNTL));
}


uint32
Gmc::_ContextControl() const
{
	// Enabled, two levels (PAGE_TABLE_DEPTH 1: a directory of tables), our
	// block size, faults to the dummy page and with interrupts.
	return VM_CONTEXT1_CNTL__ENABLE_CONTEXT_MASK
		| (1 << VM_CONTEXT1_CNTL__PAGE_TABLE_DEPTH__SHIFT)
		| ((kBlockBits - 9) << VM_CONTEXT1_CNTL__PAGE_TABLE_BLOCK_SIZE__SHIFT)
		| kFaultDefaultBits | kFaultInterruptBits;
}


}	// namespace gfx8
