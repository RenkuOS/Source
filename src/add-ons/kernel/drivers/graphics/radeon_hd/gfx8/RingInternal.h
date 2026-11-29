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

// Waits until `count` dwords (plus the commit padding) fit in the ring, at
// most `timeout`; B_TIMED_OUT after it.
status_t ring_alloc(Gpu& gpu, Ring& ring, uint32 count,
	bigtime_t timeout = 1000000);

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

// Emits the next kernel fence (an end-of-pipe write of its sequence number
// to the fence dword, with the cache flushes of fence_and_wait()), without
// committing; with `interrupt`, the CP raises an EOP interrupt once it is
// written. Updates Ring::emitted. Returns the sequence number (12 dwords).
uint32 emit_ring_fence(Ring& ring, bool interrupt);

// Emits gfx_v8_0_ring_emit_fence_gfx() with AMDGPU_FENCE_FLAG_64BIT and
// without an interrupt: once everything before it has finished and the
// caches are flushed, the 64-bit `value` is written to MC `address`
// (8-aligned). Its workaround EOP first writes the low dword of value - 1
// (12 dwords).
void emit_user_fence(Ring& ring, uint64 address, uint64 value);

// Builds the IB Engine::Submit() runs in a client's VMID after its IBs:
// the two EOPs of emit_user_fence() to the client VA `va`, the real one
// sending its 64-bit data only after the write is confirmed and without an
// interrupt (INT_SEL 3, Mesa's EOP_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM, as
// RADV uses in user IBs), so that it has landed before the
// kernel's fence after it on the ring. Pads it to 8 dwords; returns the
// count (16). `ib` has room for 16 dwords.
uint32 build_fence_ib(uint32* ib, uint64 va, uint64 value);

// Emits gfx_v8_0_ring_emit_pipeline_sync(): the PFP waits until the last
// fence emitted so far has signalled (7 dwords).
void emit_pipeline_sync(Ring& ring);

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

// Switches the CP's gfx ring EOP (TIME_STAMP) and privileged register and
// instruction fault interrupts on, and every other CP_INT_CNTL_RING0 source
// off; or switches these off.
void enable_eop_interrupt(Gpu& gpu, bool enable);

// gfx_v8_0_ring_soft_recovery(): asks the SQ to kill every wave of `vmid`
// (SQ_CMD, broadcast, CHECK_VMID). Linux repeats it until the hung fence
// signals or 10 ms pass.
void kill_waves(Gpu& gpu, uint32 vmid);

}	// namespace gfx8


#endif	// GFX8_RING_INTERNAL_H
