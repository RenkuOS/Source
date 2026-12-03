/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 *
 * Parts are ported from Linux, which carries this notice:
 *
 * Copyright 2008 Advanced Micro Devices, Inc.
 * Copyright 2008 Red Hat Inc.
 * Copyright 2009 Jerome Glisse.
 * Copyright 2014 Advanced Micro Devices, Inc.
 * Copyright 2016 Advanced Micro Devices, Inc.
 * Copyright 2018 Advanced Micro Devices, Inc.
 * Copyright 2022 Advanced Micro Devices, Inc.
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


// A GPU address space in VI's two-level page table format: the "PTE/PDE
// format on VI" comment of gmc_v8_0.c, the AMDGPU_PTE_* bits of
// amdgpu_vm.h, the level layout of amdgpu_vm_pt.c with one directory level
// (num_level 1, root AMDGPU_VM_PDB0) and amdgpu_vm_pde_update(), where a
// PDE holds the page table's MC address (amdgpu_gmc_get_pde_for_bo() for a
// VRAM BO). On an APU, a PTE for "VRAM" holds the carve-out's system
// address, MC_VM_FB_OFFSET << 22 plus the offset into it, as
// gmc_v8_0_sw_init() sets vm_manager.vram_base_offset and
// amdgpu_vm_update_range() adds it; Vm.cpp proved that on Stoney. The CPU
// writes the tables through the frame buffer BAR, i.e. through the HDP,
// which is flushed before the GPU walks them. No fragments (PTE bits 11:7
// stay 0).
//
// Ported-from: Linux v6.12 drivers/gpu/drm/amd/amdgpu/gmc_v8_0.c, amdgpu_vm.c, amdgpu_vm.h, amdgpu_vm_pt.c
// Ported-from-license: MIT


#include "GpuVm.h"

#include <stdlib.h>
#include <string.h>

#include "Gmc.h"
#include "RingInternal.h"

#include "gmc_8_1_d.h"


namespace gfx8 {


// PTE and PDE bits (amdgpu_vm.h AMDGPU_PTE_*); bits 39:12 are the address.
static const uint64 kPteValid = 1 << 0;
static const uint64 kPteSystem = 1 << 1;
static const uint64 kPteSnooped = 1 << 2;
static const uint64 kPteExecutable = 1 << 4;
static const uint64 kPteReadable = 1 << 5;
static const uint64 kPteWriteable = 1 << 6;
static const uint64 kPdeValid = 1 << 0;
static const uint64 kAddressMask = 0xfffffff000ULL;	// 40 bits

static const uint32 kPageShift = 12;
static const uint64 kPageSize = 1 << kPageShift;
static const uint32 kPtes = 1 << Gmc::kBlockBits;	// per page table
static const size_t kTableSize = kPtes * sizeof(uint64);	// 4 KB
static const uint64 kTableSpan = (uint64)kPtes << kPageShift;	// 2 MB


static inline void
write_entry(volatile uint64* table, uint32 index, uint64 value)
{
	// Two dword writes: the BAR mapping is write-combined, and the GPU
	// only walks the table after the HDP flush.
	volatile uint32* dwords = (volatile uint32*)(table + index);
	dwords[0] = (uint32)value;
	dwords[1] = (uint32)(value >> 32);
}


GpuVm::GpuVm(Gpu& gpu, Allocator& allocator, uint64 vramSize)
	:
	fGpu(gpu),
	fAllocator(allocator),
	fTables(NULL),
	fVaPages(0),
	fVramBase(0),
	fVramSize(vramSize)
{
	memset(&fDirectory, 0, sizeof(fDirectory));
	memset(&fKernelPage, 0, sizeof(fKernelPage));
}


GpuVm::~GpuVm()
{
	if (fTables != NULL) {
		uint64 count = fVaPages >> Gmc::kBlockBits;
		for (uint64 i = 0; i < count; i++) {
			if (fTables[i].size != 0)
				fAllocator.Free(fTables[i]);
		}
		free(fTables);
	}
	if (fDirectory.size != 0)
		fAllocator.Free(fDirectory);
	if (fKernelPage.size != 0)
		fAllocator.Free(fKernelPage);
}


status_t
GpuVm::AllocateKernelPage(Memory& page)
{
	if (fKernelPage.size != 0)
		return B_BUSY;

	status_t status = fAllocator.Allocate(kPageSize, kPageSize, fKernelPage);
	if (status != B_OK || (fKernelPage.mc & (kPageSize - 1)) != 0
		|| fKernelPage.size < kPageSize) {
		if (status == B_OK) {
			fAllocator.Free(fKernelPage);
			status = B_BAD_DATA;
		}
		memset(&fKernelPage, 0, sizeof(fKernelPage));
		return status;
	}
	memset(fKernelPage.cpu, 0, fKernelPage.size);
	flush_hdp(fGpu);

	page = fKernelPage;
	return B_OK;
}


status_t
GpuVm::Init(uint64 vaSize)
{
	if (fDirectory.size != 0)
		return B_BAD_VALUE;

	if (vaSize == 0)
		vaSize = kDefaultVaSize;
	vaSize = (vaSize + kTableSpan - 1) & ~(kTableSpan - 1);
	if (vaSize > (uint64)Gmc::kMaxVaPages << kPageShift)
		return B_BAD_VALUE;

	uint32 fbOffset = fGpu.Read(mmMC_VM_FB_OFFSET);
	if (fbOffset == 0)
		return B_NOT_SUPPORTED;
	fVramBase = (uint64)fbOffset << 22;

	uint64 pdes = vaSize >> (kPageShift + Gmc::kBlockBits);
	fTables = (Memory*)calloc(pdes, sizeof(Memory));
	if (fTables == NULL)
		return B_NO_MEMORY;

	size_t directorySize = (pdes * sizeof(uint64) + kPageSize - 1)
		& ~(kPageSize - 1);
	status_t status = fAllocator.Allocate(directorySize, kPageSize,
		fDirectory);
	if (status != B_OK || (fDirectory.mc & (kPageSize - 1)) != 0
		|| fDirectory.size < directorySize) {
		if (status == B_OK) {
			fAllocator.Free(fDirectory);
			status = B_BAD_DATA;
		}
		memset(&fDirectory, 0, sizeof(fDirectory));
		free(fTables);
		fTables = NULL;
		return status;
	}
	memset(fDirectory.cpu, 0, fDirectory.size);
	flush_hdp(fGpu);

	fVaPages = vaSize >> kPageShift;
	return B_OK;
}


status_t
GpuVm::Map(uint64 va, uint64 address, uint64 size, uint32 flags)
{
	status_t status = _CheckRange(va, size);
	if (status != B_OK)
		return status;
	if ((address & (kPageSize - 1)) != 0
		|| ((flags & kVram) != 0) == ((flags & kSystem) != 0)) {
		return B_BAD_VALUE;
	}

	uint64 base;
	if ((flags & kVram) != 0) {
		if (address >= fVramSize || size > fVramSize - address)
			return B_BAD_VALUE;
		base = fVramBase + address;
	} else
		base = address;
	if (base + size - 1 > kAddressMask)
		return B_BAD_VALUE;

	uint64 pteFlags = kPteValid;
	if ((flags & kSystem) != 0)
		pteFlags |= kPteSystem;
	if ((flags & kSnooped) != 0)
		pteFlags |= kPteSnooped;
	if ((flags & kReadable) != 0)
		pteFlags |= kPteReadable;
	if ((flags & kWriteable) != 0)
		pteFlags |= kPteWriteable;
	if ((flags & kExecutable) != 0)
		pteFlags |= kPteExecutable;

	uint64 page = va >> kPageShift;
	uint64 end = page + (size >> kPageShift);
	uint64 offset = 0;
	while (page < end) {
		volatile uint64* table;
		status = _TableFor(page >> Gmc::kBlockBits, true, table);
		if (status != B_OK)
			break;
		for (uint32 i = page & (kPtes - 1); i < kPtes && page < end; i++) {
			write_entry(table, i, ((base + offset) & kAddressMask) | pteFlags);
			page++;
			offset += kPageSize;
		}
	}

	flush_hdp(fGpu);
	return status;
}


status_t
GpuVm::Unmap(uint64 va, uint64 size)
{
	status_t status = _CheckRange(va, size);
	if (status != B_OK)
		return status;

	uint64 page = va >> kPageShift;
	uint64 end = page + (size >> kPageShift);
	while (page < end) {
		volatile uint64* table;
		if (_TableFor(page >> Gmc::kBlockBits, false, table) != B_OK) {
			// No table: nothing mapped in this 2 MB.
			page = (page | (kPtes - 1)) + 1;
			continue;
		}
		for (uint32 i = page & (kPtes - 1); i < kPtes && page < end; i++) {
			write_entry(table, i, 0);
			page++;
		}
	}

	flush_hdp(fGpu);
	return B_OK;
}


//	#pragma mark - private


status_t
GpuVm::_CheckRange(uint64 va, uint64 size) const
{
	if (fDirectory.size == 0)
		return B_NO_INIT;
	if (((va | size) & (kPageSize - 1)) != 0 || size == 0
		|| (va >> kPageShift) >= fVaPages
		|| (size >> kPageShift) > fVaPages - (va >> kPageShift)) {
		return B_BAD_VALUE;
	}
	return B_OK;
}


// The page table under directory entry `pde`, allocated (zeroed) and
// entered into the directory if `allocate` and there is none yet.
status_t
GpuVm::_TableFor(uint64 pde, bool allocate, volatile uint64*& table)
{
	Memory& memory = fTables[pde];
	if (memory.size == 0) {
		if (!allocate)
			return B_ENTRY_NOT_FOUND;

		Memory allocated;
		status_t status = fAllocator.Allocate(kTableSize, kPageSize,
			allocated);
		if (status != B_OK)
			return status;
		if ((allocated.mc & (kPageSize - 1)) != 0
			|| allocated.mc > kAddressMask || allocated.size < kTableSize) {
			fAllocator.Free(allocated);
			return B_BAD_DATA;
		}
		memset(allocated.cpu, 0, allocated.size);
		memory = allocated;

		// The table must be zero in memory before the PDE can be seen;
		// Map() flushes the HDP once more after filling it.
		flush_hdp(fGpu);
		write_entry((volatile uint64*)fDirectory.cpu, (uint32)pde,
			(memory.mc & kAddressMask) | kPdeValid);
	}

	table = (volatile uint64*)memory.cpu;
	return B_OK;
}


}	// namespace gfx8
