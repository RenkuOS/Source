/* SPDX-License-Identifier: MIT */
#ifndef THREAD_LOCAL_DLCLOSE_H
#define THREAD_LOCAL_DLCLOSE_H


#include <OS.h>


// What a copy of thread_local_dlclose_module reports to the program that
// loaded it. The program owns the memory, so that it can still be read after
// the module has been unloaded.
struct tld_counters {
	int32	destroyed;			// destructor of the thread_local object
	int32	inner_destroyed;	// same, of the one created in that destructor
	int32	static_destroyed;	// destructor of the module's static object
	int32	errors;
	int32	order;				// *sequence when "destroyed" was last counted
	int32*	sequence;
	int32	fork_status;		// of the child, with TLD_FORK
	sem_id	entered;			// released by the destructor, with TLD_BLOCK
	sem_id	leave;				// then it waits for this one
};


// flags for tld_use()
enum {
	TLD_NESTED			= 0x01,
		// the destructor creates another thread_local object
	TLD_PTHREAD_EXIT	= 0x02,
		// the destructor ends with pthread_exit()
	TLD_FORK			= 0x04,
		// the destructor forks and waits for the child, which goes on
	TLD_AFTER_STATICS	= 0x08,
		// the destructor may find the library's static objects destroyed
		// (exit() does that while other threads still run)
	TLD_BLOCK			= 0x10
		// the destructor first tells that it runs and waits to be released
};


extern "C" {

typedef void tld_use_function(tld_counters* counters, int flags);
typedef void tld_join_on_unload_function(thread_id thread, sem_id release);

}


#endif	// THREAD_LOCAL_DLCLOSE_H
