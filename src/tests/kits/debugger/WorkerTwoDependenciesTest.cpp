/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	A job that waits for a second job during the same Do() call, as
	GetStackTraceJob does when a stack trace runs through two images whose
	debug information is still being loaded: Architecture::CreateStackTrace()
	ignores the result of the first wait and asks for the next image's debug
	information. Worker::WaitForJob() called debugger("Job already has a
	dependency") for the second wait, which brought down the Debugger while
	it was writing a crash report.

	Run without arguments. The debugger is disabled, so that a debugger()
	call ends this team (exit status 1, message in the syslog) instead of
	waiting for a user. Exit status 0 and "PASS" when the waiting job
	succeeded once both jobs it waited for were done.
*/


#include <stdio.h>

#include <OS.h>

#include "Worker.h"


enum {
	JOB_TYPE_TEST_DEPENDENCY	= 1000,
	JOB_TYPE_TEST_WAITER
};


static sem_id sDoneSem;


class DependencyJob : public Job {
public:
	DependencyJob(int32 index)
		:
		fKey(this, JOB_TYPE_TEST_DEPENDENCY),
		fIndex(index)
	{
	}

	virtual const JobKey& Key() const
	{
		return fKey;
	}

	virtual status_t Do()
	{
		printf("dependency %" B_PRId32 " done\n", fIndex);
		return B_OK;
	}

private:
	SimpleJobKey	fKey;
	int32			fIndex;
};


class WaitingJob : public Job {
public:
	WaitingJob(Job* first, Job* second)
		:
		fKey(this, JOB_TYPE_TEST_WAITER),
		fFirstKey(static_cast<const SimpleJobKey&>(first->Key())),
		fSecondKey(static_cast<const SimpleJobKey&>(second->Key())),
		fRuns(0)
	{
	}

	virtual const JobKey& Key() const
	{
		return fKey;
	}

	virtual status_t Do()
	{
		fRuns++;
		// like GetStackTraceJob::GetImageDebugInfo() for two images, inside
		// one Architecture::CreateStackTrace() call that goes on with the
		// next frame whatever the wait returned
		job_wait_status first = WaitFor(fFirstKey);
		job_wait_status second = WaitFor(fSecondKey);
		printf("waiting job, run %" B_PRId32 ": waits returned %d, %d\n",
			fRuns, first, second);
		return B_OK;
	}

	int32 Runs() const
	{
		return fRuns;
	}

private:
	SimpleJobKey	fKey;
	SimpleJobKey	fFirstKey;
	SimpleJobKey	fSecondKey;
	int32			fRuns;
};


class Listener : public JobListener {
public:
	Listener()
		:
		fState(JOB_STATE_UNSCHEDULED)
	{
	}

	virtual void JobDone(Job* job)
	{
		_Finished(JOB_STATE_SUCCEEDED);
	}

	virtual void JobFailed(Job* job)
	{
		_Finished(JOB_STATE_FAILED);
	}

	virtual void JobAborted(Job* job)
	{
		_Finished(JOB_STATE_ABORTED);
	}

	job_state State() const
	{
		return fState;
	}

private:
	void _Finished(job_state state)
	{
		fState = state;
		release_sem(sDoneSem);
	}

	job_state		fState;
};


int
main()
{
	disable_debugger(1);

	sDoneSem = create_sem(0, "waiting job done");

	Worker worker;
	if (worker.Init() != B_OK) {
		printf("FAIL: worker init\n");
		return 2;
	}

	DependencyJob* first = new DependencyJob(1);
	DependencyJob* second = new DependencyJob(2);
	WaitingJob* waiter = new WaitingJob(first, second);
	BReference<WaitingJob> waiterReference(waiter);
	Listener listener;

	// The waiting job is scheduled first, so the worker runs it while both
	// jobs it waits for are still scheduled.
	worker.Lock();
	worker.ScheduleJob(waiter, &listener);
	worker.ScheduleJob(first);
	worker.ScheduleJob(second);
	worker.Unlock();

	status_t error = acquire_sem_etc(sDoneSem, 1, B_RELATIVE_TIMEOUT,
		5000000);
	if (error != B_OK) {
		printf("FAIL: the waiting job did not finish within 5 s (%s)\n",
			strerror(error));
		return 2;
	}

	if (listener.State() != JOB_STATE_SUCCEEDED || waiter->Runs() < 2) {
		printf("FAIL: waiting job state %d after %" B_PRId32 " runs\n",
			listener.State(), waiter->Runs());
		return 2;
	}

	printf("PASS: the waiting job ran %" B_PRId32 " times and succeeded\n",
		waiter->Runs());
	return 0;
}
