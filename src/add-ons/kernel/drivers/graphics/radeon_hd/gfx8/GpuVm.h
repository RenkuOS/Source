/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_GPU_VM_H
#define GFX8_GPU_VM_H


// One GPU address space: a page directory and the page tables under it, in
// GPU memory, in the two-level format of VI (gmc_v8_0.c, amdgpu_vm.c):
//
//	VA bits 39:21	index into the directory; a PDE is the MC address of a
//					page table | VALID
//	VA bits 20:12	index into that page table (512 entries, one 4 KB page,
//					Gmc::kBlockBits); a PTE is a 40-bit page address and
//					flags
//	VA bits 11:0	offset into the 4 KB page
//
// The valid VA range is [0, VaPages() * 4096): Gmc gives the context the
// range starting at VA 0. Mapping page 0 is allowed; Linux keeps the lowest
// 64 KB (AMDGPU_VA_RESERVED_BOTTOM) unmapped so that NULL accesses fault,
// and clients should do the same. Page tables are allocated on first use
// and kept until the address space goes away.
//
// Not thread-safe: the caller serializes Map(), Unmap() and the GPU's use
// (a TLB invalidation of the VMID after Map()/Unmap() before the GPU uses
// the change). A page the GPU may be using is remapped with Unmap(), a TLB
// invalidation, then Map(): never by mapping over a live PTE.


#include "Gpu.h"


namespace gfx8 {


class GpuVm {
public:
	struct Memory {
		void*			cpu;
		uint64			mc;		// MC address (in the carve-out)
		size_t			size;
	};

	// Where the directory and the page tables come from: zeroing is
	// GpuVm's job; the memory must be in the carve-out ("VRAM"), mapped for
	// the CPU, and not freed before Free().
	class Allocator {
	public:
		virtual					~Allocator() {}
		virtual	status_t		Allocate(size_t size, size_t alignment,
									Memory& memory) = 0;
		virtual	void			Free(const Memory& memory) = 0;
	};

	// Linux's first VI default, 4 GB ("start with 4G" in
	// gmc_v8_0_gart_enable()); also Gmc::kMaxVaPages. With 4 KB page
	// tables that is a 16 KB directory.
	static const uint64			kDefaultVaSize = 4ULL << 30;

	// `vramSize` is the usable size of the carve-out (radeon_hd's
	// vramSize: the smallest of the MC range, CONFIG_MEMSIZE and the BAR);
	// kVram mappings must stay below it.
								GpuVm(Gpu& gpu, Allocator& allocator,
									uint64 vramSize);
	// Frees the directory and tables through the allocator. The caller
	// makes sure that the GPU no longer uses them: context disabled, TLB
	// invalidated, the engine idle for this VMID.
								~GpuVm();

	// Allocates the directory, zeroed (all entries invalid). `vaSize` is
	// rounded up to 2 MB (what a page table covers); 0 means
	// kDefaultVaSize. At most Gmc::kMaxVaPages pages.
			status_t			Init(uint64 vaSize = kDefaultVaSize);

	enum {
		kVram		= 1,	// `address` is an offset into the carve-out
		kSystem		= 2,	// `address` is a physical address
		kSnooped	= 4,	// coherent with the CPU caches (system memory)
		kReadable	= 8,
		kWriteable	= 16,
		kExecutable	= 32	// shader code and IBs (AMDGPU_PTE_EXECUTABLE;
							// Vm.cpp set it for the page its IB ran from)
	};

	// Maps [va, va + size) to [address, address + size) in 4 KB pages; all
	// three must be page aligned. Exactly one of kVram and kSystem.
	// Allocates the page tables it needs; on failure, what was mapped
	// before the failing table stays mapped. Writes through the HDP and
	// flushes it, but does not invalidate the TLB.
			status_t			Map(uint64 va, uint64 address, uint64 size,
									uint32 flags);

	// Makes the PTEs of [va, va + size) invalid (accesses fault to the
	// dummy page once the TLB is invalidated); page tables are kept.
			status_t			Unmap(uint64 va, uint64 size);

	// Allocates one zeroed 4 KB page from the allocator for the kernel's
	// own use in this address space (Engine's fence IB page); the
	// destructor frees it, so it lives exactly as long as the address
	// space. Mapping it is up to the caller. B_BUSY for a second call.
			status_t			AllocateKernelPage(Memory& page);

			uint64				PageDirectoryMc() const
									{ return fDirectory.mc; }
			uint64				VaPages() const { return fVaPages; }

private:
			status_t			_CheckRange(uint64 va, uint64 size) const;
			status_t			_TableFor(uint64 pde, bool allocate,
									volatile uint64*& table);

			Gpu&				fGpu;
			Allocator&			fAllocator;
			Memory				fDirectory;
			Memory				fKernelPage;	// size 0 if none
			Memory*				fTables;		// one per PDE, size 0 if none
			uint64				fVaPages;
			uint64				fVramBase;		// system address of VRAM 0
			uint64				fVramSize;
};


}	// namespace gfx8


#endif	// GFX8_GPU_VM_H
