/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef RADEON_GPU_H
#define RADEON_GPU_H


// The render node of radeon_hd: /dev/gpu/radeon_hd/<n>. Each open file
// descriptor is one client; everything it allocates is freed when it is
// closed, which Haiku also does when the owning team dies.
//
// So far (milestone 1a) it only manages the GPU memory above the display's
// part of the carve-out, through debug ioctls.
//
// Clients must open the node with O_CLOEXEC: a descriptor inherited by a
// spawned or forked team keeps the client (and its allocations) alive until
// that team exits too, and only the opening team may use it.
// Use the four-argument ioctl(fd, op, &data, sizeof(data)): the length must
// match the structure exactly, and the three-argument form passes 0.


#include <Drivers.h>


#define RADEON_GPU_DEVICE_DIRECTORY	"/dev/gpu/radeon_hd"

// The first part of the carve-out ("VRAM") stays with the display and
// gfx8test; the kernel allocator owns the rest.
#define RADEON_GPU_RESERVED_BYTES	(32 * 1024 * 1024)

#define RADEON_GPU_IOCTL_VERSION	1


// The RADEON_GPU_DEBUG_* ioctls are for tests (gpunodetest). They exist only
// in a driver built with RADEON_GPU_DEBUG_IOCTLS defined (set the jam
// variable of that name, e.g. "RADEON_GPU_DEBUG_IOCTLS = 1 ;" in
// UserBuildConfig); otherwise they return B_NOT_SUPPORTED.

enum {
	RADEON_GPU_GET_INFO = B_DEVICE_OP_CODES_END + 0x1000,
	RADEON_GPU_DEBUG_ALLOC,
	RADEON_GPU_DEBUG_FREE,
	RADEON_GPU_DEBUG_STATS,
};


// RADEON_GPU_GET_INFO
struct radeon_gpu_info {
	uint32	version;			// out: RADEON_GPU_IOCTL_VERSION
	uint32	pci_device_id;		// out
	uint64	vram_size;			// out: whole carve-out, bytes
	uint64	vram_gpu_base;		// out: MC address of the carve-out
	uint64	managed_offset;		// out: start of the kernel-managed part
	uint64	managed_size;		// out
};


// RADEON_GPU_DEBUG_ALLOC: page-granular; size and alignment are rounded up
// to 4 KB, alignment must be a power of two up to 16 MB (0 means 4 KB).
struct radeon_gpu_debug_alloc {
	uint64	size;				// in
	uint64	alignment;			// in
	uint32	handle;				// out: per client, never 0
	uint32	_reserved;
	uint64	offset;				// out: from the start of the carve-out
	uint64	gpu_address;		// out: MC address
};


// RADEON_GPU_DEBUG_FREE
struct radeon_gpu_debug_free {
	uint32	handle;				// in
};


// RADEON_GPU_DEBUG_STATS
struct radeon_gpu_debug_stats {
	uint64	managed_size;		// out: bytes the allocator manages
	uint64	free_bytes;			// out
	uint64	largest_free;		// out: largest free run, bytes
	uint32	allocations;		// out: live allocations, all clients
	uint32	client_allocations;	// out: live allocations of this client
	uint32	clients;			// out: open render-node descriptors
	uint32	_reserved;
};


#endif	// RADEON_GPU_H
