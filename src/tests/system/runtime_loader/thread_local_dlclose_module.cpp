/* SPDX-License-Identifier: MIT */


// A library with thread_local objects whose destructors need the library's
// own code and data. See thread_local_dlclose_test.cpp.


#include <pthread.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include "thread_local_dlclose.h"


static const int32 kMagic = 0x600dc0de;

static tld_counters* sCounters;
static thread_id sJoinThread = -1;
static sem_id sJoinRelease = -1;
static volatile int32 sModuleData = kMagic;
static const char* volatile sModuleString = "thread_local_dlclose_module";


struct Static {
	~Static()
	{
		// A termination function is never called by a thread that is
		// exiting: not by the one that the function waits for, which would
		// wait for itself, and not by a cancelled one, which would not
		// return from the next cancellation point, like this one.
		if (sJoinThread >= 0 && find_thread(NULL) == sJoinThread
			&& sCounters != NULL) {
			atomic_add(&sCounters->errors, 1);
		}
		pthread_testcancel();

		if (sJoinThread >= 0) {
			// The loader lock is held: the thread exits, and calls its
			// destructors, while it cannot be had.
			release_sem(sJoinRelease);
			status_t result;
			wait_for_thread(sJoinThread, &result);
		}

		if (sCounters != NULL)
			atomic_add(&sCounters->static_destroyed, 1);
	}
};

static Static sStatic;


static int32 __attribute__((noinline))
module_code(int32 value)
{
	return (value ^ sModuleData) + (int32)strlen(sModuleString);
}


struct Inner {
	Inner()
		:
		fCounters(sCounters)
	{
	}

	~Inner()
	{
		if (module_code(1) != (1 ^ kMagic) + 27)
			atomic_add(&fCounters->errors, 1);
		atomic_add(&fCounters->inner_destroyed, 1);
	}

	void Use()
	{
	}

private:
	tld_counters*	fCounters;
};


struct Outer {
	Outer()
		:
		fCounters(sCounters),
		fFlags(0)
	{
	}

	~Outer();

	void Use(int flags)
	{
		fFlags = flags;
	}

private:
	tld_counters*	fCounters;
	int				fFlags;
};


static Inner&
inner()
{
	static thread_local Inner sInner;
	return sInner;
}


static Outer&
outer()
{
	static thread_local Outer sOuter;
	return sOuter;
}


Outer::~Outer()
{
	// A dlclose() while this destructor is running, and is not pending
	// anymore, must keep the library as well.
	if ((fFlags & TLD_BLOCK) != 0) {
		release_sem(fCounters->entered);
		while (acquire_sem(fCounters->leave) == B_INTERRUPTED) {
		}
	}

	// the library's code and data
	if (module_code(2) != (2 ^ kMagic) + 27)
		atomic_add(&fCounters->errors, 1);

	// The library's static objects must outlive this one: dlclose() must
	// not have called the termination functions.
	if ((fFlags & TLD_AFTER_STATICS) == 0
		&& atomic_get(&fCounters->static_destroyed) != 0) {
		atomic_add(&fCounters->errors, 1);
	}

	// creates a thread_local object while those of the thread are destroyed
	if ((fFlags & TLD_NESTED) != 0)
		inner().Use();

	if ((fFlags & TLD_FORK) != 0) {
		// The child goes on from here, as the only thread of its team.
		pid_t child = fork();
		if (child > 0) {
			int status = -1;
			while (waitpid(child, &status, 0) < 0) {
			}
			fCounters->fork_status = status;
		} else if (child < 0)
			atomic_add(&fCounters->errors, 1);
	}

	if (fCounters->sequence != NULL)
		fCounters->order = atomic_add(fCounters->sequence, 1);
	atomic_add(&fCounters->destroyed, 1);

	// does not return: the thread's other destructors are still called
	if ((fFlags & TLD_PTHREAD_EXIT) != 0)
		pthread_exit(NULL);
}


extern "C" void
tld_use(tld_counters* counters, int flags)
{
	sCounters = counters;
	outer().Use(flags);
}


extern "C" void
tld_join_on_unload(thread_id thread, sem_id release)
{
	sJoinThread = thread;
	sJoinRelease = release;
}
