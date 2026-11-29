/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_STEPS_H
#define GFX8_STEPS_H


// The bring-up steps, each in its own file. Every step logs what it did and
// returns B_OK, or an error after logging the registers that explain it.


#include "Gpu.h"


namespace gfx8 {


// Smu8.cpp: a firmware image in GPU memory; fw.data is freed after the
// copy, its header fields stay.
struct SmuImage {
	Firmware	fw;
	GpuMemory	memory;
	bool		loaded;
};

static const uint32 kSmuImageCount = 6;

// What the SMU load leaves in GPU memory, for the rest of the boot: the
// SMU, the MEC and the RLC keep these addresses. Zeroed before the first
// load; a later load reuses what is there.
struct SmuMemory {
	SmuImage	images[kSmuImageCount];	// ce, pfp, me, mec, rlc, sdma
	GpuMemory	toc;
	GpuMemory	scratch;
};

// Smu8.cpp: loads the CP (ce, pfp, me, mec), RLC and SDMA firmware through
// the SMU, as Linux's smu8_smumgr does for Stoney (AMDGPU_FW_LOAD_SMU):
// builds the table of contents in GPU memory and runs its jobs. If the SMU
// reports the firmware loaded already, it only puts the images in place
// and points the MEC at its own. smuContacted tells whether the SMU was
// asked to do anything (after which a failure leaves it in an unknown
// state).
status_t LoadFirmwareThroughSmu(Gpu& gpu, SmuMemory& memory,
	bool& smuContacted);

// GfxRing.cpp: the 3D engine.
struct Ring {
	GpuMemory	buffer;			// the ring itself (power of two dwords)
	GpuMemory	writeBack;		// rptr write-back and fence dwords
	GpuMemory	clearState;		// the RLC's clear state buffer
	uint32		wptr;			// in dwords
	uint32		fenceSequence;	// the last fence emitted, (uint32)emitted
	int64		emitted;		// the same as a 64-bit count that never
								// wraps nor restarts; changed with
								// atomic_set64() under the engine lock,
								// before the fence is committed, and read
								// with atomic_get64() without it
};

// Golden registers for Stoney, then RLC start and CP gfx ring 0. Allocates
// the ring's memory on the first call and reuses it on later ones.
status_t StartGfx(Gpu& gpu, Ring& ring);

// Whether the CP runs gfx ring 0 from `ring` and the RLC uses its clear
// state buffer (someone else, such as gfx8test, may have restarted them on
// its own memory). Logs what differs.
bool GfxIsOurs(Gpu& gpu, const Ring& ring);

// Writes 0xDEADBEEF to a scratch register through the ring and reads it
// back (as Linux's gfx_v8_0_ring_test_ring).
status_t TestRing(Gpu& gpu, Ring& ring);

// WRITE_DATA to memory, then an end-of-pipe fence; waits for both.
// Optionally returns how long the fence took.
status_t TestFence(Gpu& gpu, Ring& ring, bigtime_t* _fenceTime = NULL);

// Waits (briefly) for the CP to finish the ring, halts it (CP_ME_CNTL ME,
// PFP and CE halt bits) and stops the RLC, as gfx_v8_0_hw_fini() does.
void StopGfx(Gpu& gpu, Ring& ring);


}	// namespace gfx8


#endif	// GFX8_STEPS_H
