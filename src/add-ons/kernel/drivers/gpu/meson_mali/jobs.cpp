/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Ported-from: RenkuOS/Source pull request 2179, commit c08f9aeb2867,
//	src/add-ons/kernel/drivers/gpu/bcm2711_v3d/jobs.cpp
//	Changed: one queue for the GP and the PPs, and no sync objects
// Ported-from-license: MIT


/*!	The queue of jobs and the thread that runs them, one at a time.

	The queue and the waiting follow the bcm2711_v3d driver.

	shortcut: the GP and the PPs do not work at the same time, though they
	could. Run them side by side once frame rates suffer from it; then a PP job
	has to wait for the GP job whose tile lists it draws.
*/


#include "mali_private.h"

#include <stdlib.h>
#include <string.h>

#include <util/AutoLock.h>


static const bigtime_t kJobTimeout = 5000000;
static const uint32 kMaxFileJobs = 64;


static uint32
wait_for_event(mali_info* info, bigtime_t deadline)
{
	while (true) {
		ConditionVariableEntry entry;
		info->eventCondition.Add(&entry);
		uint32 events = atomic_get_and_set(&info->events, 0);
		if (events != 0
			|| entry.Wait(B_ABSOLUTE_TIMEOUT, deadline) == B_TIMED_OUT) {
			return events;
		}
	}
}


/*!	The heap buffer that a GP job writes its tile lists to, if it named one. */
static mali_buffer*
find_heap(mali_job* job)
{
	for (uint32 i = 0; i < job->bufferCount; i++) {
		mali_buffer* buffer = job->buffers[i];
		if (buffer->heap && buffer->address == job->gp.frame[4])
			return buffer;
	}
	return NULL;
}


static status_t
give_more_heap(mali_info* info, mali_job* job, mali_buffer* heap)
{
	if (heap == NULL)
		return B_NO_MEMORY;
	uint32 oldEnd = heap->address + heap->backed;
	MutexLocker locker(info->lock);
	status_t status = grow_heap(job->file, heap);
	locker.Unlock();
	if (status == B_OK)
		status = reload_gp_page_tables(info);
	if (status == B_OK)
		continue_gp(info, oldEnd, heap->address + heap->backed);
	return status;
}


static void
report_failure(mali_info* info, mali_job* job, status_t status)
{
	// A program can make its jobs fail at will.
	if (++job->file->failedJobs > 8)
		return;
	ERROR("%s job %" B_PRIu64 " failed: %s, interrupts %#" B_PRIx32 "\n",
		job->pipe == LIMA_PIPE_GP ? "GP" : "PP", job->number, strerror(status),
		info->failure);
	if (info->faultStatus != 0) {
		ERROR("page fault: %s at %#" B_PRIx32 ", MMU status %#" B_PRIx32 "\n",
			(info->faultStatus & MMU_FAULT_WAS_WRITE) != 0 ? "write" : "read",
			info->faultAddress, info->faultStatus);
	}
}


static status_t
run_job(mali_info* info, mali_job* job)
{
	update_clock(info);
	status_t status = begin_job(info, job->pipe, job->file->directoryAddress);
	if (status != B_OK)
		return status;

	mali_buffer* heap = NULL;
	if (job->pipe == LIMA_PIPE_GP) {
		heap = find_heap(job);
		if (heap != NULL)
			job->gp.frame[5] = heap->address + heap->backed;
		start_gp(info, job->gp.frame);
	} else
		start_pp(info, job->pp);

	bigtime_t deadline = system_time() + kJobTimeout;
	uint32 events;
	do {
		events = wait_for_event(info, deadline);
		if (events == 0)
			status = B_TIMED_OUT;
		else if ((events & kEventFault) != 0)
			status = B_BAD_ADDRESS;
		else if ((events & kEventError) != 0)
			status = B_IO_ERROR;
		else if ((events & kEventHeapFull) != 0)
			status = give_more_heap(info, job, heap);
	} while (status == B_OK && (events & kEventDone) == 0);

	disarm_interrupts(info);
	return status == B_OK ? end_job(info, job->pipe) : status;
}


status_t
job_thread(void* data)
{
	mali_info* info = (mali_info*)data;

	while (acquire_sem(info->jobSemaphore) == B_OK) {
		MutexLocker locker(info->lock);
		mali_job* job = info->firstJob;
		if (job == NULL)
			continue;
		info->firstJob = job->next;
		if (info->firstJob == NULL)
			info->lastJob = NULL;
		info->runningJob = job;
		info->failure = 0;
		info->faultStatus = 0;
		locker.Unlock();

		status_t status = B_DEVICE_NOT_FOUND;
		if (!info->broken) {
			status = run_job(info, job);
			if (status != B_OK)
				recover_gpu(info, job->pipe);
		}

		locker.Lock();
		mali_file* file = job->file;
		if (status != B_OK)
			report_failure(info, job, status);
		info->runningJob = NULL;
		for (uint32 i = 0; i < job->bufferCount; i++)
			put_buffer(file, job->buffers[i]);
		free_unused_buffers(file);
		file->jobCount--;
		info->completed = job->number;
		info->completedCondition.NotifyAll();
			// from here on, without the lock, the file may be gone
		locker.Unlock();
		free(job);
	}
	return B_OK;
}


/*!	Queues \a job, which holds references to its buffers. Device locked. */
status_t
submit_job(mali_job* job)
{
	mali_info* info = job->file->info;
	if (info->broken)
		return B_DEVICE_NOT_FOUND;
	if (job->file->jobCount == kMaxFileJobs)
		return B_WOULD_BLOCK;

	job->number = ++info->submitted;
	job->file->jobCount++;
	for (uint32 i = 0; i < job->bufferCount; i++)
		job->buffers[i]->lastJob = job->number;
	if (info->lastJob != NULL)
		info->lastJob->next = job;
	else
		info->firstJob = job;
	info->lastJob = job;
	release_sem_etc(info->jobSemaphore, 1, B_DO_NOT_RESCHEDULE);
	return B_OK;
}


/*!	Drops the queued jobs of a file that is being closed, nobody can see their
	results, and waits for a running one. Device locked.
*/
void
cancel_jobs(mali_file* file)
{
	mali_info* info = file->info;
	info->lastJob = NULL;
	for (mali_job** link = &info->firstJob; *link != NULL;) {
		mali_job* job = *link;
		if (job->file != file) {
			info->lastJob = job;
			link = &job->next;
			continue;
		}
		*link = job->next;
		for (uint32 i = 0; i < job->bufferCount; i++)
			put_buffer(file, job->buffers[i]);
		free(job);
	}

	while (info->runningJob != NULL && info->runningJob->file == file) {
		ConditionVariableEntry entry;
		info->completedCondition.Add(&entry);
		mutex_unlock(&info->lock);
		entry.Wait();
		mutex_lock(&info->lock);
	}
}


/*!	\a timeout is absolute, in nanoseconds; INT64_MAX waits for good. */
status_t
wait_for_job(mali_info* info, uint64 number, int64 timeout)
{
	bigtime_t deadline = timeout == INT64_MAX
		? B_INFINITE_TIMEOUT : timeout / 1000;
	while (true) {
		ConditionVariableEntry entry;
		info->completedCondition.Add(&entry);

		MutexLocker locker(info->lock);
		if (info->completed >= number)
			return B_OK;
		locker.Unlock();
		if (deadline <= system_time())
			return B_TIMED_OUT;

		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT,
			deadline);
		if (status == B_INTERRUPTED)
			return status;
	}
}
