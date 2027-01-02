/*
 * Copyright 2017-2018 Qiang Yu <yuq825@gmail.com>
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
// Ported-from: Linux v6.12, include/uapi/drm/lima_drm.h
//	Changed: only the structures and constants, with the types of the system
// Ported-from-license: MIT
#ifndef _LIMA_HAIKU_H
#define _LIMA_HAIKU_H


/*	The interface of the Mali-450 render node of the Amlogic S905X
	(/dev/gpu/meson_mali, driver meson_mali).

	The requests carry the structures of the DRM lima interface, so that Mesa's
	lima driver needs no translation. The part below is taken from
	include/uapi/drm/lima_drm.h, which is "(GPL-2.0 WITH Linux-syscall-note) OR
	MIT", under the MIT license.

	Use the four-argument ioctl(fd, op, &request, sizeof(request)): the length
	must match the structure exactly.

	Every open file has an address space of its own on the GPU, and its own
	buffers. Jobs of all files run one at a time, in the order in which they
	were submitted, so a job sees the results of all jobs before it. There are
	therefore no contexts and no sync objects: ctx, flags, out_sync and in_sync
	of a submission must be 0. A submission returns a fence instead, a number to
	wait for.
*/


#include <Drivers.h>
#include <SupportDefs.h>


#define LIMA_HAIKU_DEVICE_PATH	"/dev/gpu/meson_mali"

enum {
	LIMA_HAIKU_GET_PARAM = B_DEVICE_OP_CODES_END + 0x7700,
		// struct drm_lima_get_param
	LIMA_HAIKU_GEM_CREATE,
		// struct drm_lima_gem_create. The memory starts out zeroed and is not
		// cached by the CPU, except with LIMA_HAIKU_BO_CACHED. B_NO_MEMORY once
		// all buffers together would take more than half of the RAM.
	LIMA_HAIKU_GEM_INFO,
		// struct drm_lima_gem_info, offset is set to 0
	LIMA_HAIKU_GEM_MMAP,
		// struct drm_lima_gem_info, offset is the address of a new area of the
		// calling team, which deletes it itself. Not for heap buffers.
	LIMA_HAIKU_GEM_CLOSE,
		// struct lima_haiku_gem_close; jobs that use the buffer keep it
	LIMA_HAIKU_GEM_SUBMIT,
		// struct lima_haiku_gem_submit. B_WOULD_BLOCK if this file has 64 jobs
		// that are not done, B_DEVICE_NOT_FOUND after the GPU failed for good.
	LIMA_HAIKU_GEM_WAIT,
		// struct drm_lima_gem_wait. Waits for all jobs that use the buffer,
		// for either op. B_TIMED_OUT if they are not done in time.
	LIMA_HAIKU_FENCE_WAIT,
		// struct lima_haiku_fence_wait
	LIMA_HAIKU_GEM_SYNC,
		// struct lima_haiku_gem_sync. For buffers with LIMA_HAIKU_BO_CACHED,
		// does nothing for others. LIMA_GEM_WAIT_READ: before the CPU reads
		// what the GPU wrote. LIMA_GEM_WAIT_WRITE: after the CPU wrote, before
		// the job that uses it is submitted. Does not wait for jobs. What the
		// CPU wrote must be synced before a job writes to the buffer, or it may
		// end up over the results.
};

// All timeouts are absolute, in nanoseconds of system_time(). 0 only asks,
// INT64_MAX waits for good.


enum drm_lima_param_gpu_id {
	DRM_LIMA_PARAM_GPU_ID_UNKNOWN,
	DRM_LIMA_PARAM_GPU_ID_MALI400,
	DRM_LIMA_PARAM_GPU_ID_MALI450,
};

enum drm_lima_param {
	DRM_LIMA_PARAM_GPU_ID,
	DRM_LIMA_PARAM_NUM_PP,
	DRM_LIMA_PARAM_GP_VERSION,
	DRM_LIMA_PARAM_PP_VERSION,
};

struct drm_lima_get_param {
	uint32	param;	// in, value in enum drm_lima_param
	uint32	pad;	// must be zero
	uint64	value;	// out
};

#define LIMA_BO_FLAG_HEAP	(1 << 0)
	// for the GP's tile heap: gets its memory as the GP needs it, up to size

struct drm_lima_gem_create {
	uint32	size;	// in
	uint32	flags;	// in
	uint32	handle;	// out
	uint32	pad;	// must be zero
};

struct drm_lima_gem_info {
	uint32	handle;	// in
	uint32	va;		// out, address for the GPU
	uint64	offset;	// out
};

#define LIMA_SUBMIT_BO_READ		0x01
#define LIMA_SUBMIT_BO_WRITE	0x02

struct drm_lima_gem_submit_bo {
	uint32	handle;	// in
	uint32	flags;	// in, not used
};

#define LIMA_GP_FRAME_REG_NUM	6

struct drm_lima_gp_frame {
	uint32	frame[LIMA_GP_FRAME_REG_NUM];
};

#define LIMA_PP_FRAME_REG_NUM	23
#define LIMA_PP_WB_REG_NUM		12

struct drm_lima_m450_pp_frame {
	uint32	frame[LIMA_PP_FRAME_REG_NUM];
	uint32	num_pp;
	uint32	wb[3 * LIMA_PP_WB_REG_NUM];
	uint32	use_dlbu;
	uint32	_pad;
	union {
		uint32	plbu_array_address[8];
		uint32	dlbu_regs[4];
	};
	uint32	fragment_stack_address[8];
};

#define LIMA_PIPE_GP	0x00
#define LIMA_PIPE_PP	0x01

struct drm_lima_gem_submit {
	uint32	ctx;
	uint32	pipe;		// in, LIMA_PIPE_*
	uint32	nr_bos;		// in, number of entries of bos
	uint32	frame_size;	// in, size of the frame
	uint64	bos;		// in, array of drm_lima_gem_submit_bo
	uint64	frame;		// in, drm_lima_gp_frame or drm_lima_m450_pp_frame
	uint32	flags;
	uint32	out_sync;
	uint32	in_sync[2];
};

#define LIMA_GEM_WAIT_READ	0x01
#define LIMA_GEM_WAIT_WRITE	0x02

struct drm_lima_gem_wait {
	uint32	handle;		// in
	uint32	op;			// in, LIMA_GEM_WAIT_*
	int64	timeout_ns;	// in
};


// Not part of the DRM interface

#define LIMA_HAIKU_BO_CACHED	(1u << 31)
	// a flag for LIMA_HAIKU_GEM_CREATE, not together with others: the CPU
	// caches the buffer. The GPU does not look in the CPU's caches, so use
	// LIMA_HAIKU_GEM_SYNC.

struct lima_haiku_gem_close {
	uint32	handle;	// in
	uint32	pad;	// must be zero
};

struct lima_haiku_gem_submit {
	struct drm_lima_gem_submit	submit;	// in
	uint64						fence;	// out
};

struct lima_haiku_gem_sync {
	uint32	handle;	// in
	uint32	op;		// in, LIMA_GEM_WAIT_*
};

struct lima_haiku_fence_wait {
	uint64	fence;			// in
	int64	timeout_ns;		// in
	uint32	failed_jobs;	// out, how many jobs of this file failed so far
	uint32	pad;			// must be zero
};


#endif	// _LIMA_HAIKU_H
