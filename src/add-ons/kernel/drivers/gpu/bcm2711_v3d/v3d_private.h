/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef V3D_PRIVATE_H
#define V3D_PRIVATE_H


#include <KernelExport.h>
#include <condition_variable.h>
#include <device_manager.h>
#include <lock.h>

#include <bcm2711_mailbox.h>
#include <graphics/v3d/v3d_drm.h>

#include "v3d_registers.h"


#define V3D_TRACE(x...)	dprintf("bcm2711_v3d: " x)


// What the interrupt handler reports to the executor.
enum {
	kEventRenderDone	= 1 << 0,
	kEventBinDone		= 1 << 1,
	kEventOutOfMemory	= 1 << 2,
	kEventTfuDone		= 1 << 3,
	kEventComputeDone	= 1 << 4,
	kEventMmuFault		= 1 << 5,
};

enum {
	kJobTfu,
	kJobControlList,
	kJobCompute
};


struct v3d_file;
struct v3d_team_usage;

struct v3d_bo {
	v3d_bo*		next;		// in the device's list, sorted by page
	area_id		area;
	uint8*		address;
	size_t		size;
	uint32		page;		// first page in the GPU's address space
	uint32		pageCount;
	int32		references;	// handles and jobs
	team_id		owner;		// the team it belongs to; -1: none
	uint64		lastJob;
	v3d_bo*		chain;		// the quarantine, or a job's overflow buffers
	bool		cacheable;
	bool		cpuOwned;
	bool		cpuDirty;
	size_t		dirtyStart;	// what the CPU may have written, while cpuDirty
	size_t		dirtyEnd;
};

struct v3d_job {
	v3d_job*	next;
	uint32		type;
	union {
		drm_v3d_submit_cl	cl;
		drm_v3d_submit_tfu	tfu;
		drm_v3d_submit_csd	csd;
	};
	v3d_bo**	buffers;
	uint32		bufferCount;
	uint64		seqno;
	v3d_file*	file;	// which submitted it; NULL once that is closed
};

struct v3d_info {
	device_node*	node;
	uint32			interrupt;

	area_id			hubArea;
	area_id			pmArea;
	area_id			bridgeArea;
	volatile uint8*	hub;
	volatile uint8*	core;
	volatile uint8*	pm;
	volatile uint8*	bridge;
	spinlock		powerLock;
		// the interrupt handler holds it while it reads registers
	bool			powered;
		// may the registers be accessed; changed with powerLock and (but
		// at attach) the device lock held
	bool			interruptInstalled;
	bool			wedged;
		// a bridge did not stop (spec 2.3): V3D may still be on the bus, so
		// nothing of it is touched, and nothing it can reach is freed

	uint32			version;	// 42 for V3D 4.2
	uint32			virtualWidth;
	uint32			physicalWidth;
	uint32			clockRate;

	mutex			lock;
		// buffers, address space, page table, handles, the job queue

	area_id			pageTableArea;
	uint32*			pageTable;
	phys_addr_t		pageTableAddress;
	area_id			scratchArea;
	phys_addr_t		scratchAddress;
	v3d_bo*			buffers;
	uint64			lockedBytes;		// of all buffer objects
	uint64			maxLockedBytes;		// half of the RAM
	uint64			maxTeamBytes;		// a quarter of it, per team
	v3d_team_usage*	teams;				// what each team is charged

	v3d_job*		firstJob;
	v3d_job*		lastJob;
	uint64			submitted;
	uint64			completed;
	sem_id			jobSemaphore;
	thread_id		executor;
	bool			stopping;
	ConditionVariable completedCondition;

	int32			events;
	ConditionVariable eventCondition;
	uint32			resets;
	uint32			failedJobs;
	v3d_bo*			binnerPool;
		// the overflow buffer the binner had last, kept until the next
		// control list ends or a reset (jobs.cpp)
	bool			needsReset;
		// an MMU flush failed: the executor resets the core (it owns the
		// registers while a job runs) and then frees the quarantine
	v3d_bo*			quarantine;		// buffers waiting for that reset
	uint32			jobsInFlight;	// queued or running, all files
	v3d_job*		runningJob;

	// what the interrupt handler saw of the last MMU fault or protection
	// violation, for the executor to report
	uint32			faultStatus;
	uint32			faultAddress;
	uint32			faultClient;
	uint32			protectionStatus;
};

struct v3d_file {
	v3d_info*		device;
	team_id			team;
	v3d_bo**		buffers;	// handle - 1 is the index
	uint32			bufferCount;
	uint64*			syncs;		// sequence number + 1; 0: free
	uint32			syncCount;
	uint64			lastJob;	// the last one submitted through this file
	uint32			resets;		// caused by this file's jobs
	uint32			jobsInFlight;	// queued or running
};


extern bcm2711_mailbox_module_info* gMailbox;


struct v3d_team_usage {
	v3d_team_usage*	next;
	team_id			team;
	uint64			bytes;
};


/*!	Whether \a size more bytes than \a used stay within \a limit. */
static inline bool
v3d_fits_limit(uint64 used, uint64 size, uint64 limit)
{
	return size <= limit && used <= limit - size;
}


static inline uint32
v3d_read(volatile uint8* base, uint32 offset)
{
	return *(volatile uint32*)(base + offset);
}


static inline void
v3d_write(volatile uint8* base, uint32 offset, uint32 value)
{
	*(volatile uint32*)(base + offset) = value;
}


// hardware.cpp
status_t	v3d_power_up(v3d_info* info);
status_t	v3d_open_memory(v3d_info* info);
status_t	v3d_power_down(v3d_info* info);
status_t	v3d_identify(v3d_info* info);
void		v3d_mmu_enable(v3d_info* info);
status_t	v3d_mmu_flush(v3d_info* info);
void		v3d_setup_interrupts(v3d_info* info);
void		v3d_mask_interrupts(v3d_info* info);
void		v3d_invalidate_caches(v3d_info* info);
void		v3d_clean_caches(v3d_info* info);
void		v3d_reset(v3d_info* info, bool verbose);
void		v3d_report_fault(v3d_info* info, bool log);
int32		v3d_interrupt(void* data);

// buffers.cpp
status_t	v3d_make_uncached(area_id area, void* address, size_t size);
status_t	v3d_create_buffer(v3d_info* info, size_t size, team_id owner,
				v3d_bo*& _buffer, bool cacheable = false);
void		v3d_put_buffer(v3d_info* info, v3d_bo* buffer);
void		v3d_free_quarantine(v3d_info* info);
v3d_bo*		v3d_lookup_buffer(v3d_file* file, uint32 handle);
status_t	v3d_add_handle(v3d_file* file, v3d_bo* buffer, uint32& _handle);
void		v3d_sync_cache_lines(addr_t start, addr_t end,
				bool invalidateOnly);
void		v3d_sync_cache_range(v3d_bo* buffer, size_t from, size_t to,
				bool invalidateOnly);
void		v3d_clean_dirty_range(v3d_bo* buffer);
void		v3d_mark_dirty(v3d_bo* buffer, size_t from, size_t to);

// jobs.cpp
status_t	v3d_executor_thread(void* data);
status_t	v3d_wait_for_job(v3d_info* info, uint64 seqno, int64 timeout,
				bool interruptible = true);
status_t	v3d_submit_job(v3d_file* file, v3d_job* job,
				const uint32* handles, uint32 count, const uint32* outSyncs,
				uint32 outSyncCount);


#endif	// V3D_PRIVATE_H
