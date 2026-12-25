/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Jobs: a control list (an optional binner list, then a render list), a
	texture formatting job, a compute dispatch. They run one at a time, in
	the order they were submitted, on one executor thread: a job sees the
	results of all jobs before it, at the price of not binning the next
	frame while the previous one renders. Each job has a sequence number;
	waiting for a buffer or a sync object means waiting for a number.

	The register writes that start a job are in the order of Mesa's V3D
	simulator interface (MIT, src/broadcom/simulator/v3dx_simulator.c in
	Mesa 26.3.1); each function names the one it follows.
*/


#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <util/AutoLock.h>

#include "v3d_job_checks.h"
#include "v3d_mmu.h"
#include "v3d_private.h"


static const size_t kOverflowSize = 256 * 1024;
	// Mesa's simulator refills the binner in steps of this size too
static const bigtime_t kBinTimeout = 3000000;
static const bigtime_t kRenderTimeout = 5000000;
static const bigtime_t kTfuTimeout = 3000000;
static const uint32 kMaxFileJobs = 64;
static const uint32 kMaxJobs = 256;
	// queued or running, per file and in all
static const bigtime_t kComputeTimeout = 10000000;


/*!	Waits until \a deadline (absolute) for one of the events in \a mask;
	returns the ones that came and takes them off the pending set.
*/
static uint32
wait_for_event(v3d_info* info, uint32 mask, bigtime_t deadline)
{
	while (true) {
		ConditionVariableEntry entry;
		info->eventCondition.Add(&entry);

		uint32 events = atomic_get(&info->events) & mask;
		if (events != 0) {
			atomic_and(&info->events, ~events);
			return events;
		}

		if (entry.Wait(B_ABSOLUTE_TIMEOUT, deadline) == B_TIMED_OUT) {
			events = atomic_get(&info->events) & mask;
			atomic_and(&info->events, ~events);
			return events;
		}
	}
}


/*!	How a job ended, from the \a events its wait returned and \a done, the
	event that ends it: an MMU fault fails it even when \a done came too
	(the faulting access was aborted, the unit may still finish; spec 3.5),
	and so does a \a done that did not come in time.
*/
static status_t
job_result(v3d_info* info, uint32 events, uint32 done)
{
	events |= atomic_and(&info->events, ~(int32)kEventMmuFault)
		& kEventMmuFault;
	if ((events & kEventMmuFault) != 0)
		return B_BAD_ADDRESS;
	return (events & done) != 0 ? B_OK : B_TIMED_OUT;
}


/*!	Mesa: simulator_submit_cl_ioctl(). The binner's requests for more
	memory are answered here (Mesa: v3d_isr_core()); the overflow buffers
	are chained into \a overflow and freed with the job, except the newest,
	which the binner may still hold as its pool (see
	v3d_next_binner_pool()).
*/
static status_t
run_control_list(v3d_info* info, v3d_job* job, v3d_bo*& overflow)
{
	const drm_v3d_submit_cl& request = job->cl;

	if (request.bcl_start != request.bcl_end) {
		atomic_set(&info->events, 0);

		// The binner drops the pool it kept from the job before (spec 3.6);
		// that buffer stays allocated until this job is over
		// (info->binnerPool).
		v3d_write(info->core, kBinnerOverflowSize, 0);
		v3d_invalidate_caches(info);

		if (request.qma != 0) {
			v3d_write(info->core, kBinTileMemory, request.qma);
			v3d_write(info->core, kBinTileMemorySize, request.qms);
		}
		if (request.qts != 0) {
			v3d_write(info->core, kBinTileState,
				kBinTileStateEnable | request.qts);
		}
		v3d_write(info->core, kBinListStart, request.bcl_start);
		v3d_write(info->core, kBinListEnd, request.bcl_end);

		// one deadline and one memory budget for the whole bin phase
		bigtime_t deadline = system_time() + kBinTimeout;
		size_t overflowBytes = 0;
		while (true) {
			uint32 events = wait_for_event(info,
				kEventBinDone | kEventOutOfMemory | kEventMmuFault, deadline);
			if ((events & kEventMmuFault) != 0
				|| (events & (kEventBinDone | kEventOutOfMemory)) == 0) {
				return job_result(info, events, 0);
			}
			if ((events & kEventBinDone) != 0)
				break;

			if (!v3d_overflow_fits(overflowBytes, kOverflowSize))
				return B_NO_MEMORY;
			MutexLocker locker(info->lock);
			v3d_bo* more;
			if (v3d_create_buffer(info, kOverflowSize, -1, more) != B_OK)
				return B_NO_MEMORY;
			more->chain = overflow;
			overflow = more;
			overflowBytes += kOverflowSize;
			locker.Unlock();

			v3d_write(info->core, kBinnerOverflowAddress,
				more->page << kV3dPageShift);
			v3d_write(info->core, kBinnerOverflowSize, more->size);
		}
	}

	// a fault that came with the end of binning counts as well
	if ((atomic_and(&info->events, 0) & kEventMmuFault) != 0)
		return B_BAD_ADDRESS;
	v3d_invalidate_caches(info);
	v3d_write(info->core, kRenderListStart, request.rcl_start);
	v3d_write(info->core, kRenderListEnd, request.rcl_end);

	uint32 events = wait_for_event(info, kEventRenderDone | kEventMmuFault,
		system_time() + kRenderTimeout);
	status_t status = job_result(info, events, kEventRenderDone);
	if (status != B_OK)
		return status;

	if ((request.flags & DRM_V3D_SUBMIT_CL_FLUSH_CACHE) != 0)
		v3d_clean_caches(info);
	return B_OK;
}


/*!	Mesa: simulator_submit_tfu_ioctl(); the job interrupts when it is done
	instead of being polled for.
*/
static status_t
run_tfu(v3d_info* info, v3d_job* job)
{
	const drm_v3d_submit_tfu& request = job->tfu;

	atomic_set(&info->events, 0);
	v3d_write(info->hub, kTfuInputImage, request.iia);
	v3d_write(info->hub, kTfuInputStride, request.iis);
	v3d_write(info->hub, kTfuInputChroma, request.ica);
	v3d_write(info->hub, kTfuInputUPlane, request.iua);
	v3d_write(info->hub, kTfuOutputAddress, request.ioa);
	v3d_write(info->hub, kTfuOutputSize, request.ios);
	v3d_write(info->hub, kTfuCoefficient0, request.coef[0]);
	v3d_write(info->hub, kTfuCoefficient1, request.coef[1]);
	v3d_write(info->hub, kTfuCoefficient2, request.coef[2]);
	v3d_write(info->hub, kTfuCoefficient3, request.coef[3]);
	// the configuration starts the job
	v3d_write(info->hub, kTfuConfig,
		request.icfg | kTfuConfigInterruptWhenDone);

	uint32 events = wait_for_event(info, kEventTfuDone | kEventMmuFault,
		system_time() + kTfuTimeout);
	return job_result(info, events, kEventTfuDone);
}


/*!	Mesa: simulator_submit_csd_ioctl(). */
static status_t
run_compute(v3d_info* info, v3d_job* job)
{
	const drm_v3d_submit_csd& request = job->csd;
	if (!v3d_csd_has_work(request))
		return B_OK;

	atomic_set(&info->events, 0);
	v3d_invalidate_caches(info);
	for (uint32 i = 1; i < 7; i++)
		v3d_write(info->core, kComputeConfig0 + 4 * i, request.cfg[i]);
	// the first word starts the dispatch
	v3d_write(info->core, kComputeConfig0, request.cfg[0]);

	uint32 events = wait_for_event(info, kEventComputeDone | kEventMmuFault,
		system_time() + kComputeTimeout);
	status_t status = job_result(info, events, kEventComputeDone);
	if (status != B_OK)
		return status;

	v3d_clean_caches(info);
	return B_OK;
}


/*!	After a reset, which empties the binner's pool: frees the buffer it had
	last. Device locked.
*/
static void
drop_binner_pool(v3d_info* info)
{
	v3d_bo* none = NULL;
	v3d_bo* stale = v3d_next_binner_pool(info->binnerPool, none, true);
	if (stale != NULL)
		v3d_put_buffer(info, stale);
}


status_t
v3d_executor_thread(void* data)
{
	v3d_info* info = (v3d_info*)data;

	while (true) {
		if (acquire_sem(info->jobSemaphore) != B_OK || info->stopping)
			break;

		MutexLocker locker(info->lock);
		if (info->needsReset) {
			// an MMU flush failed while freeing buffers (see release())
			info->needsReset = false;
			v3d_reset(info, true);
			v3d_free_quarantine(info);
			drop_binner_pool(info);
		}
		v3d_job* job = info->firstJob;
		if (job == NULL)
			continue;
		info->firstJob = job->next;
		if (info->firstJob == NULL)
			info->lastJob = NULL;
		info->runningJob = job;
		bool powered = info->powered;
		locker.Unlock();

		// While a job runs, the executor alone touches the job registers,
		// without the device lock; the power state changes only here.

		v3d_bo* overflow = NULL;
		status_t status = B_DEVICE_NOT_FOUND;
		if (powered) {
			switch (job->type) {
				case kJobControlList:
					status = run_control_list(info, job, overflow);
					break;
				case kJobTfu:
					status = run_tfu(info, job);
					break;
				default:
					status = run_compute(info, job);
					break;
			}
		}

		locker.Lock();
		if (status != B_OK) {
			// A client can make its jobs fail at will: the first ones are
			// logged in full, then every 256th.
			uint32 failed = ++info->failedJobs;
			bool verbose = failed <= 8 || failed % 256 == 0;
			if (verbose) {
				V3D_TRACE("job %" B_PRIu64 " (type %" B_PRIu32 ") failed: %s "
					"(%" B_PRIu32 " failed jobs)\n", job->seqno, job->type,
					strerror(status), failed);
			}
			v3d_report_fault(info, verbose);
			if (powered && job->file != NULL)
				job->file->resets++;
			v3d_reset(info, verbose);
				// does nothing unless powered now
			// a pending quarantine needs no reset of its own now
			info->needsReset = false;
			v3d_free_quarantine(info);
			drop_binner_pool(info);
		}

		if (status == B_OK) {
			// the newest overflow buffer may still be the binner's pool
			v3d_bo* stale = v3d_next_binner_pool(info->binnerPool, overflow,
				false);
			if (stale != NULL)
				v3d_put_buffer(info, stale);
		}
		while (overflow != NULL) {
			v3d_bo* next = overflow->chain;
			v3d_put_buffer(info, overflow);
			overflow = next;
		}
		for (uint32 i = 0; i < job->bufferCount; i++)
			v3d_put_buffer(info, job->buffers[i]);
		info->completed = job->seqno;
		// a closed file has detached its jobs (job->file = NULL)
		if (job->file != NULL)
			job->file->jobsInFlight--;
		info->jobsInFlight--;
		info->runningJob = NULL;
		locker.Unlock();

		info->completedCondition.NotifyAll();
		free(job->buffers);
		free(job);
	}

	return B_OK;
}


/*!	Waits until job \a seqno is done. \a timeout is relative, in
	nanoseconds; negative waits for good. A signal ends the wait, unless
	\a interruptible is \c false.
*/
status_t
v3d_wait_for_job(v3d_info* info, uint64 seqno, int64 timeout,
	bool interruptible)
{
	bigtime_t deadline = timeout < 0
		? B_INFINITE_TIMEOUT : system_time() + timeout / 1000;
	uint32 flags = interruptible ? B_CAN_INTERRUPT : 0;

	while (true) {
		ConditionVariableEntry entry;
		info->completedCondition.Add(&entry);

		mutex_lock(&info->lock);
		bool done = info->completed >= seqno;
		mutex_unlock(&info->lock);
		if (done)
			return B_OK;
		if (timeout == 0)
			return B_WOULD_BLOCK;

		status_t status = timeout < 0
			? entry.Wait(flags)
			: entry.Wait(B_ABSOLUTE_TIMEOUT | flags, deadline);
		if (status == B_TIMED_OUT || status == B_INTERRUPTED)
			return status;
	}
}


/*!	Queues \a job with the buffers that \a handles name (0 entries are
	skipped), and gives its sequence number to the sync objects
	\a outSyncs. Takes over \a job in any case.
*/
status_t
v3d_submit_job(v3d_file* file, v3d_job* job, const uint32* handles,
	uint32 count, const uint32* outSyncs, uint32 outSyncCount)
{
	v3d_info* info = file->device;

	job->buffers = (v3d_bo**)calloc(std::max(count, (uint32)1),
		sizeof(v3d_bo*));
	if (job->buffers == NULL) {
		free(job);
		return B_NO_MEMORY;
	}

	MutexLocker locker(info->lock);
	if (!info->powered) {
		// the core is gone after a failed reset (GLOBAL_RESET_COUNTER)
		free(job->buffers);
		free(job);
		return B_DEVICE_NOT_FOUND;
	}
	if (file->jobsInFlight >= kMaxFileJobs || info->jobsInFlight >= kMaxJobs) {
		// the caller may wait for one of its jobs and try again
		free(job->buffers);
		free(job);
		return B_WOULD_BLOCK;
	}

	for (uint32 i = 0; i < outSyncCount; i++) {
		if (outSyncs[i] == 0 || outSyncs[i] > file->syncCount
			|| file->syncs[outSyncs[i] - 1] == 0) {
			free(job->buffers);
			free(job);
			return B_BAD_VALUE;
		}
	}

	for (uint32 i = 0; i < count; i++) {
		if (handles[i] == 0)
			continue;
		v3d_bo* buffer = v3d_lookup_buffer(file, handles[i]);
		if (buffer == NULL) {
			for (uint32 j = 0; j < job->bufferCount; j++)
				job->buffers[j]->references--;
			free(job->buffers);
			free(job);
			return B_BAD_VALUE;
		}
		buffer->references++;
		job->buffers[job->bufferCount++] = buffer;
	}

	job->seqno = ++info->submitted;
	job->file = file;
	file->jobsInFlight++;
	info->jobsInFlight++;
	file->lastJob = job->seqno;
	for (uint32 i = 0; i < job->bufferCount; i++) {
		v3d_bo* buffer = job->buffers[i];
		if (buffer->cacheable) {
			v3d_clean_dirty_range(buffer);
			buffer->cpuOwned = false;
		}
		buffer->lastJob = job->seqno;
	}
	for (uint32 i = 0; i < outSyncCount; i++)
		file->syncs[outSyncs[i] - 1] = job->seqno + 1;

	job->next = NULL;
	if (info->lastJob != NULL)
		info->lastJob->next = job;
	else
		info->firstJob = job;
	info->lastJob = job;
	locker.Unlock();

	release_sem(info->jobSemaphore);
	return B_OK;
}
