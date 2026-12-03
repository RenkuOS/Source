/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_RING_INTERNAL_H
#define GFX8_RING_INTERNAL_H


// GfxRing.cpp's ring helpers, for the steps in other files that put packets
// on gfx ring 0.


#include "Steps.h"


namespace gfx8 {


class Gmc;


static inline uint32
ring_mask(const Ring& ring)
{
	return ring.buffer.size / 4 - 1;
}


static inline void
ring_write(Ring& ring, uint32 value)
{
	((volatile uint32*)ring.buffer.cpu)[ring.wptr] = value;
	ring.wptr = (ring.wptr + 1) & ring_mask(ring);
}


// CPU writes through the BAR go through the HDP; make them visible to the
// GPU (vi_flush_hdp) or drop stale HDP read data (vi_invalidate_hdp).
void flush_hdp(Gpu& gpu);
void invalidate_hdp(Gpu& gpu);

// Logs the CP, RLC and VM state that explains a stuck ring.
void dump_state(Gpu& gpu, Ring& ring, const char* why);

// Waits until `count` dwords (plus the commit padding) fit in the ring.
status_t ring_alloc(Gpu& gpu, Ring& ring, uint32 count);

// Pads the ring with NOPs and hands the new wptr to the CP.
void ring_commit(Gpu& gpu, Ring& ring);

// Emits an end-of-pipe fence that flushes and invalidates the CB/DB and TC
// caches, commits, and waits for it; optionally returns how long that took.
status_t fence_and_wait(Gpu& gpu, Ring& ring, const char* what,
	bigtime_t* _elapsed = NULL);


// Emits an end-of-pipe fence like fence_and_wait() and commits it, without
// waiting; with `interrupt`, the CP raises an EOP interrupt once the
// sequence number is written. Returns the sequence number.
status_t submit_fence(Gpu& gpu, Ring& ring, bool interrupt,
	uint32& _sequence);

// Emits gfx_v8_0_ring_emit_vm_flush(): the PFP writes the page table base
// of VM context `vmid` and invalidates its TLB entries, waits for that and
// syncs with the ME (19 dwords).
void emit_vm_flush(Ring& ring, uint32 vmid, uint64 pageDirectoryMc);

// Emits a PACKET3_INDIRECT_BUFFER (4 dwords) that runs `dwords` dwords at
// `address`, an MC address for VMID 0 or a virtual one in VM context
// `vmid`.
void emit_indirect_buffer(Ring& ring, uint64 address, uint32 dwords,
	uint32 vmid);

// Pads an IB of `count` dwords with NOPs to a multiple of 8 dwords; returns
// the new count. The buffer must have room for it.
uint32 pad_ib(uint32* ib, uint32 count);

// Runs an IB of `dwords` (padded) dwords at `address` in VMID `vmid`:
// for a VMID other than 0, a pipeline sync on the last fence and a VM flush
// to the VMID's page directory (Gmc::DirectoryFor()) first; then the IB and
// an end-of-pipe fence with an interrupt. Commits without waiting and
// returns the fence's sequence number. B_BAD_VALUE for a VMID that has no
// address space.
status_t submit_indirect_buffer(Gpu& gpu, Ring& ring, Gmc& gmc, uint32 vmid,
	uint64 address, uint32 dwords, uint32& _sequence);

// The write-back dword the fences write their sequence number to.
volatile uint32* fence_address(Ring& ring);

// Switches the CP's gfx ring EOP (TIME_STAMP) interrupt on, and every other
// CP_INT_CNTL_RING0 source off; or switches it off.
void enable_eop_interrupt(Gpu& gpu, bool enable);

}	// namespace gfx8


#endif	// GFX8_RING_INTERNAL_H
