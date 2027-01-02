/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef MALI_PRIVATE_H
#define MALI_PRIVATE_H


#include <KernelExport.h>

#include <condition_variable.h>
#include <device_manager.h>
#include <lock.h>
#include <meson_scpi.h>

#include <lima/lima_haiku.h>

#include "mali_registers.h"


#define INFO(x...)	dprintf("meson_mali: " x)
#define ERROR(x...)	dprintf("meson_mali: " x)


// What the interrupt handler tells the thread that runs the jobs
enum {
	kEventDone		= 1 << 0,
	kEventHeapFull	= 1 << 1,
	kEventError		= 1 << 2,
	kEventFault		= 1 << 3,
	kEventProgress	= 1 << 4,	// a part of the job is done
};

static const uint32 kPageEntries = 1024;
	// of a page directory and of a page table
static const uint32 kMaxChunks = 24;
	// a heap doubles, so this covers any 32 bit size


struct mali_file;

struct mali_buffer {
	mali_buffer*	next;		// in the file's list, sorted by address
	mali_buffer*	nextUnused;	// in the file's list of those to be freed
	uint32			address;	// for the GPU
	uint32			size;
	uint32			backed;		// how much of it has memory; heaps grow
	bool			heap;
	bool			cached;		// by the CPU
	int32			references;	// the handle and jobs
	uint64			lastJob;
	area_id			chunks[kMaxChunks];
	uint32			chunkCount;
};

struct mali_job {
	mali_job*		next;
	mali_file*		file;
	uint64			number;
	uint32			pipe;
	union {
		drm_lima_gp_frame		gp;
		drm_lima_m450_pp_frame	pp;
	};
	uint32			bufferCount;
	mali_buffer*	buffers[0];
};

/*!	An open file: an address space with its buffers. */
struct mali_file {
	struct mali_info*	info;
	uint32*			directory;
	phys_addr_t		directoryAddress;
	uint32*			tables[kPageEntries];
	mali_buffer*	buffers;
	mali_buffer*	unused;
		// closed while a job of this file ran, freed after it
	mali_buffer**	handles;	// handle - 1 is the index
	uint32			handleCount;
	uint32			jobCount;	// queued or running
	uint32			failedJobs;
};

struct mali_info {
	device_node*	node;
	mutex			lock;
		// everything below, except what the notes say otherwise
	int32			openCount;

	area_id			gpuArea;
	addr_t			gpu;
	area_id			hiuArea;
	addr_t			hiu;
	area_id			resetArea;
	addr_t			reset;
	area_id			aoArea;
	addr_t			ao;

	uint32			gpVersion;
	uint32			ppVersion;
	bool			powered;
	bool			fast;
		// The clock is 666, not 500 MHz. Only the job thread changes this and
		// the next two.
	bigtime_t		nextReading;	// of the temperature
	meson_scpi_module_info* scpi;	// or NULL
	bool			broken;
		// a reset failed: the GPU is off and stays off until the next boot
	bool			unsafe;
		// and it did not even go off: memory it may reach is never freed

	// While the GPU has no job, its MMUs lead every address to one spare page.
	uint32*			idleDirectory;
	uint32*			idleTable;
	uint32*			sparePage;
	uint32*			balancerPage;
	phys_addr_t		idleDirectoryAddress;
	phys_addr_t		balancerPageAddress;

	uint64			usedBytes;	// of all buffers
	uint64			maxBytes;

	mali_job*		firstJob;
	mali_job*		lastJob;
	mali_job*		runningJob;
		// While there is one, the job thread alone uses the GPU's registers,
		// without the lock; else whoever has the lock.
	uint64			submitted;	// number of the last job
	uint64			completed;
	sem_id			jobSemaphore;
	thread_id		jobThread;
	ConditionVariable completedCondition;

	// Shared with the interrupt handler
	spinlock		interruptLock;
	bool			armed;		// a job runs, so interrupts are expected
	uint32			pipe;		// its LIMA_PIPE_*
	uint32			pending;	// GP: lists, PP: processors that are not done
	uint32			failure;	// interrupts of the GP or PP that failed
	uint32			faultAddress;
	uint32			faultStatus;
	int32			events;
	ConditionVariable eventCondition;
};


// buffers.cpp
uint32*		create_gpu_page(phys_addr_t& _physical);
void		delete_gpu_page(uint32* page);
status_t	create_address_space(mali_file* file);
void		delete_address_space(mali_file* file);
status_t	create_buffer(mali_file* file, uint32 size, uint32 flags,
				mali_buffer*& _buffer);
void		sync_buffer(mali_buffer* buffer);
void		put_buffer(mali_file* file, mali_buffer* buffer);
void		free_unused_buffers(mali_file* file);
status_t	grow_heap(mali_file* file, mali_buffer* heap);

// hardware.cpp
status_t	start_gpu(mali_info* info);
void		stop_gpu(mali_info* info);
void		update_clock(mali_info* info);
status_t	begin_job(mali_info* info, uint32 pipe, phys_addr_t directory);
void		start_gp(mali_info* info, const uint32* frame);
void		continue_gp(mali_info* info, uint32 oldEnd, uint32 newEnd);
status_t	reload_gp_page_tables(mali_info* info);
void		start_pp(mali_info* info, const drm_lima_m450_pp_frame& frame);
status_t	end_job(mali_info* info, uint32 pipe);
void		disarm_interrupts(mali_info* info);
void		recover_gpu(mali_info* info, uint32 pipe);

// jobs.cpp
status_t	job_thread(void* data);
status_t	submit_job(mali_job* job);
void		cancel_jobs(mali_file* file);
status_t	wait_for_job(mali_info* info, uint64 number, int64 timeout);


#endif	// MALI_PRIVATE_H
