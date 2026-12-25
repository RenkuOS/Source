/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _V3D_HAIKU_H
#define _V3D_HAIKU_H


/*	The interface of the V3D render node of the Raspberry Pi 4
	(/dev/gpu/bcm2711_v3d, driver bcm2711_v3d).

	The requests carry the structures of the DRM V3D interface (v3d_drm.h,
	MIT licensed, from Mesa's sources), so Mesa's v3d and v3dv drivers need
	no translation. What differs:

	- Use the four-argument ioctl(fd, op, &request, sizeof(request)): the
	  length must match the request's structure exactly. Open the node with
	  O_CLOEXEC: each open file descriptor is one client, and everything it
	  created is freed when it is closed.
	- Buffers are mapped by the driver: V3D_HAIKU_MMAP_BO clones the buffer
	  into the calling team and returns the address in drm_v3d_mmap_bo's
	  "offset". Unmap with delete_area(area_for(address)).
	- There are no DRM sync objects or sync files. Jobs run strictly in the
	  order they were submitted and every job has a sequence number; a
	  "sync object" here just remembers the number of the last job it was
	  given as out_sync (also through the multi-sync extension), or that it
	  was signalled or reset by hand. in_sync handles are accepted and
	  ignored: the order already guarantees what they ask for.
	- No PRIME/dma-buf, and no import of other memory as buffer objects
	  (V3D_HAIKU_IMPORT_BO is reserved and fails with B_NOT_SUPPORTED).

	Isolation, as with Linux's v3d driver: all clients share one GPU address
	space (V3D 4.2 has one MMU context), and a job may use any GPU address,
	not only those of the buffers it names. So any client can read and write
	every other client's buffer objects through the GPU. The GPU can reach
	only buffer objects (kernel-allocated, locked memory), never other
	memory of a team or the kernel: its page table maps nothing else, and
	faulting accesses go to a scratch page.

	Limits: the buffer objects of one team (all its open files, including
	buffers that only its queued jobs still hold) may lock at most a quarter
	of the RAM, those of all teams together half of it, and an open file
	may hold at most 65536 sync objects; beyond that the requests fail with
	B_NO_MEMORY. These limits cover the memory the GPU can reach: a buffer
	the client still has mapped (MMAP_BO) after closing it lives on in that
	mapping, as any memory of the team. An open file may have at most 64
	jobs queued or running, all files together 256; beyond that a submit
	fails with B_WOULD_BLOCK (wait for one of the file's jobs and retry).
	After a reset that the core did not survive, requests that need it fail
	with B_DEVICE_NOT_FOUND. */


#include <Drivers.h>
#include <SupportDefs.h>


#define V3D_HAIKU_DEVICE_PATH	"/dev/gpu/bcm2711_v3d"

enum {
	V3D_HAIKU_FIRST_OP = B_DEVICE_OP_CODES_END + 0x7600,

	// struct drm_v3d_*
	V3D_HAIKU_GET_PARAM = V3D_HAIKU_FIRST_OP,
	V3D_HAIKU_CREATE_BO,
	V3D_HAIKU_MMAP_BO,
	V3D_HAIKU_GET_BO_OFFSET,
	V3D_HAIKU_WAIT_BO,
	V3D_HAIKU_SUBMIT_CL,
	V3D_HAIKU_SUBMIT_TFU,
	V3D_HAIKU_SUBMIT_CSD,

	// struct v3d_haiku_handle
	V3D_HAIKU_CLOSE_BO,
	V3D_HAIKU_SYNC_CREATE,
	V3D_HAIKU_SYNC_DESTROY,

	// struct v3d_haiku_sync
	V3D_HAIKU_SYNC_WAIT,
		// waits for the job a sync object stands for
	V3D_HAIKU_SYNC_GET,
		// returns that job's sequence number
	V3D_HAIKU_SEQNO_WAIT,
		// waits for a job by its sequence number
	V3D_HAIKU_SYNC_RESET,
		// back to "not signalled, no job"
	V3D_HAIKU_SYNC_SIGNAL,
		// signalled without a job
	V3D_HAIKU_SYNC_TRANSFER,
		// takes over the state of the sync object named in "seqno"
	V3D_HAIKU_CPU_PREPARE,
		// v3d_haiku_handle: wait for GPU ownership, then synchronize for CPU

	V3D_HAIKU_IMPORT_BO,
		// reserved: B_NOT_SUPPORTED (V3D_HAIKU_PARAM_IMPORT_BO answers 0)
	V3D_HAIKU_CPU_PREPARE_RANGES,
		// v3d_haiku_cpu_ranges: CPU_PREPARE for some bytes of a buffer only
		// (V3D_HAIKU_PARAM_CACHEABLE_BO >= 2)
};

// Private capability and allocation flag. Cacheable buffers require
// CPU_PREPARE before EVERY CPU access interval, including an already mapped
// buffer. Submission transfers ownership back to the GPU. They must not be
// used for persistent/coherent mappings or accessed while a job uses them.
#define V3D_HAIKU_PARAM_CACHEABLE_BO	0x10000
#define V3D_HAIKU_BO_CACHEABLE		0x80000000u
// Capability version 2 permits a read-only CPU interval and offers
// V3D_HAIKU_CPU_PREPARE_RANGES. A zero pad is read/write; CPU writes require
// that mode before the first store.
#define V3D_HAIKU_CPU_READ_ONLY		0x1

// Capability of V3D_HAIKU_IMPORT_BO: always 0 (not supported).
#define V3D_HAIKU_PARAM_IMPORT_BO	0x10001

// Bytes of a buffer: "rows" rows of "bytes" bytes each, "stride" bytes from
// one row's start to the next; 0 rows count as 1; "pad" must be 0.
struct v3d_haiku_range {
	uint64	offset;
	uint32	bytes;
	uint32	rows;
	uint32	stride;
	uint32	pad;
};

#define V3D_HAIKU_MAX_RANGES		1024

/*	V3D_HAIKU_CPU_PREPARE_RANGES: CPU_PREPARE for the ranges only. Waits for
	the buffer's last job and hands the ranges' cache lines to the CPU,
	cleaned and invalidated, so a second call in the same interval loses
	nothing; without V3D_HAIKU_CPU_READ_ONLY the next submission cleans what
	was written. On an uncached buffer it only waits. */
struct v3d_haiku_cpu_ranges {
	uint32	handle;
	uint32	flags;
		// V3D_HAIKU_CPU_READ_ONLY
	uint64	ranges;
		// user address of "count" v3d_haiku_range
	uint32	count;
	uint32	pad;
		// must be 0
};

// v3d_haiku_handle.pad of V3D_HAIKU_SYNC_CREATE: the sync object starts
// without a job and not signalled (DRM's default; Vulkan relies on it).
#define V3D_HAIKU_SYNC_UNSIGNALED		0x1
// v3d_haiku_sync.pad of V3D_HAIKU_SYNC_WAIT: a sync object without a job is
// waited for as well, instead of being an error.
#define V3D_HAIKU_SYNC_WAIT_FOR_SUBMIT	0x1

// As the handle of V3D_HAIKU_SEQNO_WAIT: "seqno" is a fence token, the low
// 31 bits of the sequence number of a job submitted earlier, by any client:
// tokens are meant to be passed between clients (a present path waits for
// another client's rendering). Any other handle must be 0: "seqno" is then
// the sequence number of one of the caller's own jobs (see SYNC_GET).
#define V3D_HAIKU_TOKEN	0xffffffffu

struct v3d_haiku_handle {
	uint32	handle;
	uint32	pad;
};

// Fields a request does not use must be 0 (pad: only the flags above).
struct v3d_haiku_sync {
	uint32	handle;
	uint32	pad;
	uint64	seqno;
	int64	timeout_ns;
		// relative; negative waits for good, 0 only asks
};


#endif	/* _V3D_HAIKU_H */
