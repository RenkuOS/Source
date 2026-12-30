/*
 * Copyright 2004-2010, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Author(s):
 *		Daniel Reinhold, danielre@users.sf.net
 *		Axel Dörfler, axeld@pinc-software.de
 *		Ingo Weinhold, ingo_weinhold@gmx.de
 */


#include <SupportDefs.h>

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <new>

#include <util/DoublyLinkedList.h>
#include <util/SinglyLinkedList.h>

#include <libroot_private.h>
#include <locks.h>
#include <runtime_loader.h>
#include <syscalls.h>
#include <tls.h>


extern "C" void _IO_cleanup(void);
extern "C" void _thread_call_exit_callbacks(void);


struct AtExitInfoBlock;

struct AtExitInfo : SinglyLinkedListLinkImpl<AtExitInfo> {
	AtExitInfoBlock*	block;
	void				(*hook)(void*);
	void*				data;
	void*				dsoHandle;
};

typedef SinglyLinkedList<AtExitInfo> AtExitInfoList;


struct AtExitInfoBlock : DoublyLinkedListLinkImpl<AtExitInfoBlock> {
	AtExitInfoBlock()
		:
		fFirstUnused(0)
	{
	}

	bool IsEmpty() const
	{
		return fFirstUnused == ATEXIT_MAX && fFreeList.IsEmpty();
	}

	AtExitInfo* AllocateInfo()
	{
		// Handle the likely case -- the block is not fully used yet -- first.
		// Grab the next info from the array.
		if (fFirstUnused < ATEXIT_MAX) {
			AtExitInfo* info = &fInfos[fFirstUnused++];
			info->block = this;
			return info;
		}

		// The block was fully used, but there might be infos in the free list.
		return fFreeList.RemoveHead();
	}

	void FreeInfo(AtExitInfo* info)
	{
		fFreeList.Add(info);
	}

private:
	AtExitInfo		fInfos[ATEXIT_MAX];
	uint32			fFirstUnused;
	AtExitInfoList	fFreeList;
};

typedef DoublyLinkedList<AtExitInfoBlock> AtExitInfoBlockList;


struct DSOPredicate {
	DSOPredicate(void* dsoHandle)
		:
		fDSOHandle(dsoHandle)
	{
	}

	inline bool operator()(const AtExitInfo* info) const
	{
		return info->dsoHandle == fDSOHandle;
	}

private:
	void*	fDSOHandle;
};


struct AddressRangePredicate {
	AddressRangePredicate(addr_t start, size_t size)
		:
		fStart(start),
		fEnd(start + size - 1)
	{
	}

	inline bool operator()(const AtExitInfo* info) const
	{
		addr_t address = (addr_t)info->hook;
		return info->dsoHandle == NULL && address >= fStart && address <= fEnd;
			// Note: We ignore hooks associated with an image (the same one
			// likely), since those will be called anyway when __cxa_finalize()
			// is invoked for that image.
	}

private:
	addr_t	fStart;
	addr_t	fEnd;
};


// A hook registered with __cxa_thread_atexit_impl(). It is in the stack of
// its thread, which only that thread uses, and in the list of the hooks of all
// threads, which tells the runtime loader what images are still needed. It
// leaves both when the hook has returned.
struct ThreadAtExitInfo {
	ThreadAtExitInfo*	next;
	ThreadAtExitInfo*	global_previous;
	ThreadAtExitInfo*	global_next;
	void				(*hook)(void*);
	void*				data;
	void*				dsoHandle;
	bool				running;
};


static const char* const kThreadAtExitLockName = "thread at exit lock";

static AtExitInfoBlock sInitialAtExitInfoBlock;
static AtExitInfoBlockList sAtExitInfoBlocks;
static AtExitInfoList sAtExitInfoStack;
static recursive_lock sAtExitLock = RECURSIVE_LOCK_INITIALIZER("at exit lock");

static ThreadAtExitInfo* sThreadAtExitInfos;
static mutex sThreadAtExitLock = MUTEX_INITIALIZER(kThreadAtExitLockName);
	// Never held while calling a hook or the runtime loader.


static void inline
_exit_stack_lock()
{
	recursive_lock_lock(&sAtExitLock);
}


static void inline
_exit_stack_unlock()
{
	recursive_lock_unlock(&sAtExitLock);
}


template<typename Predicate>
static void
call_exit_hooks(const Predicate& predicate)
{
	_exit_stack_lock();

	AtExitInfo* previousInfo = NULL;
	AtExitInfo* info = sAtExitInfoStack.Head();
	while (info != NULL) {
		AtExitInfo* nextInfo = sAtExitInfoStack.GetNext(info);

		if (predicate(info)) {
			// remove info from stack
			sAtExitInfoStack.Remove(previousInfo, info);

			// call the hook
			info->hook(info->data);

			// return the info to the block
			if (info->block->IsEmpty())
				sAtExitInfoBlocks.Add(info->block);

			info->block->FreeInfo(info);
		} else
			previousInfo = info;

		info = nextInfo;
	}

	_exit_stack_unlock();
}


// #pragma mark -- C++ ABI


/*!	exit() hook registration function (mandated by the C++ ABI).
	\param hook Hook function to be called.
	\param data The data to be passed to the hook.
	\param dsoHandle If non-NULL, the hook is associated with the respective
		loaded shared object (aka image) -- the hook will be called either on
		exit() or earlier when the shared object is unloaded. If NULL, the hook
		is called only on exit().
	\return \c 0 on success, another value on failure.
 */
extern "C" int
__cxa_atexit(void (*hook)(void*), void* data, void* dsoHandle)
{
	if (hook == NULL)
		return -1;

	_exit_stack_lock();

	// We need to allocate an info. Get an info block from which to allocate.
	AtExitInfoBlock* block = sAtExitInfoBlocks.Head();
	if (block == NULL) {
		// might be the first call -- check the initial block
		if (!sInitialAtExitInfoBlock.IsEmpty()) {
			block = &sInitialAtExitInfoBlock;
		} else {
			// no empty block -- let's hope libroot is initialized sufficiently
			// for the heap to work
			block = new(std::nothrow) AtExitInfoBlock;
			if (block == NULL) {
				_exit_stack_unlock();
				return -1;
			}
		}

		sAtExitInfoBlocks.Add(block);
	}

	// allocate the info
	AtExitInfo* info = block->AllocateInfo();

	// If the block is empty now, remove it from the list.
	if (block->IsEmpty())
		sAtExitInfoBlocks.Remove(block);

	// init and add the info
	info->hook = hook;
	info->data = data;
	info->dsoHandle = dsoHandle;

	sAtExitInfoStack.Add(info);

	_exit_stack_unlock();

	return 0;
}


/*!	exit() hook calling function (mandated by the C++ ABI).

	Calls the exit() hooks associated with a certain shared object handle,
	respectively calls all hooks when a NULL handle is given. All called
	hooks are removed.

	\param dsoHandle If non-NULL, all hooks associated with that handle are
		called. If NULL, all hooks are called.
 */
extern "C" void
__cxa_finalize(void* dsoHandle)
{
	if (dsoHandle == NULL) {
		// call all hooks
		_exit_stack_lock();

		while (AtExitInfo* info = sAtExitInfoStack.RemoveHead()) {
			// call the hook
			info->hook(info->data);

			// return the info to the block
			if (info->block->IsEmpty())
				sAtExitInfoBlocks.Add(info->block);

			info->block->FreeInfo(info);
		}

		_exit_stack_unlock();
	} else {
		// call all hooks for the respective DSO
		call_exit_hooks(DSOPredicate(dsoHandle));
	}
}


/*!	Thread exit hook registration function: what the compiler's
	__cxa_thread_atexit() for the destructor of a thread_local object comes
	down to (glibc has the same function).
	\param hook Hook function to be called when the calling thread exits, or
		when it calls exit().
	\param data The data to be passed to the hook.
	\param dsoHandle If non-NULL, an address in the shared object (aka image)
		the hook belongs to. The image is not unloaded before the hook has
		returned.
	\return \c 0 on success, another value on failure.
 */
extern "C" int
__cxa_thread_atexit_impl(void (*hook)(void*), void* data, void* dsoHandle)
{
	if (hook == NULL)
		return -1;

	ThreadAtExitInfo* info
		= (ThreadAtExitInfo*)malloc(sizeof(ThreadAtExitInfo));
	if (info == NULL)
		return -1;

	info->hook = hook;
	info->data = data;
	info->dsoHandle = dsoHandle;
	info->running = false;

	ThreadAtExitInfo** stack
		= (ThreadAtExitInfo**)tls_address(TLS_THREAD_ATEXIT_SLOT);
	info->next = *stack;
	*stack = info;

	// From now on the runtime loader finds the hook and keeps the image.
	// The caller is code of that image, so it cannot go away before.
	mutex_lock(&sThreadAtExitLock);
	info->global_previous = NULL;
	info->global_next = sThreadAtExitInfos;
	if (sThreadAtExitInfos != NULL)
		sThreadAtExitInfos->global_previous = info;
	sThreadAtExitInfos = info;
	mutex_unlock(&sThreadAtExitLock);

	return 0;
}


/*!	The function the compiler calls. libstdc++ has its own, which does not
	keep the image loaded; the runtime loader binds all references to this
	one instead.
 */
extern "C" int
__cxa_thread_atexit(void (*hook)(void*), void* data, void* dsoHandle)
{
	return __cxa_thread_atexit_impl(hook, data, dsoHandle);
}


// #pragma mark - private API


void
_call_atexit_hooks_for_range(addr_t start, addr_t size)
{
	call_exit_hooks(AddressRangePredicate(start, size));
}


/*!	Calls \a callback with the \c dsoHandle of every hook that was registered
	with __cxa_thread_atexit_impl() and has not returned yet, of all threads.
	The runtime loader looks this function up by name and calls it, with its
	lock held, to find the images that must stay loaded. The callback must
	not call into libroot.
 */
void
_thread_atexit_hooks_for_each_dso(
	void (*callback)(void* dsoHandle, void* cookie), void* cookie)
{
	mutex_lock(&sThreadAtExitLock);

	for (ThreadAtExitInfo* info = sThreadAtExitInfos; info != NULL;
			info = info->global_next) {
		if (info->dsoHandle != NULL)
			callback(info->dsoHandle, cookie);
	}

	mutex_unlock(&sThreadAtExitLock);
}


/*!	Calls the hooks the current thread registered with
	__cxa_thread_atexit_impl(), last one first, including those that the
	hooks register.
 */
void
_thread_call_atexit_hooks(void)
{
	ThreadAtExitInfo** stack
		= (ThreadAtExitInfo**)tls_address(TLS_THREAD_ATEXIT_SLOT);

	while (ThreadAtExitInfo* info = *stack) {
		// The hook stays on the stack while it is called. If it is found
		// there running, it did not return, but called pthread_exit() or
		// exit(), which got us here again: only remove it then.
		if (!info->running) {
			info->running = true;
			info->hook(info->data);
		}

		// The hooks it registered are above it now, and are called next.
		ThreadAtExitInfo** link = stack;
		while (*link != info)
			link = &(*link)->next;
		*link = info->next;

		// Only now the image may be unloaded: the hook is code of it.
		mutex_lock(&sThreadAtExitLock);
		if (info->global_previous != NULL)
			info->global_previous->global_next = info->global_next;
		else
			sThreadAtExitInfos = info->global_next;
		if (info->global_next != NULL)
			info->global_next->global_previous = info->global_previous;
		mutex_unlock(&sThreadAtExitLock);

		free(info);
	}
}


/*!	Called in the child after a fork(): only the calling thread is left, and
	another thread may have held the lock or have been changing the list. So
	the list is built anew from the thread's stack, which also has the hook
	that is running, if fork() was called by one.
 */
void
__thread_atexit_after_fork_child(void)
{
	mutex_init(&sThreadAtExitLock, kThreadAtExitLockName);

	ThreadAtExitInfo* previous = NULL;
	sThreadAtExitInfos = (ThreadAtExitInfo*)tls_get(TLS_THREAD_ATEXIT_SLOT);
	for (ThreadAtExitInfo* info = sThreadAtExitInfos; info != NULL;
			info = info->next) {
		info->global_previous = previous;
		info->global_next = info->next;
		previous = info;
	}
}


// #pragma mark - public API


void
abort()
{
	fprintf(stderr, "Abort\n");

	// If there's no handler installed for SIGABRT, call debugger().
	struct sigaction signalAction;
	if (sigaction(SIGABRT, NULL, &signalAction) == 0
			&& signalAction.sa_handler == SIG_DFL) {
		debugger("abort() called");
	}

	// SIGABRT being blocked must not keep it from being delivered.
	sigset_t abortSet;
	sigemptyset(&abortSet);
	sigaddset(&abortSet, SIGABRT);
	sigprocmask(SIG_UNBLOCK, &abortSet, NULL);

	raise(SIGABRT);

	// The handler returned, or SIGABRT is ignored: abort() must still
	// terminate the process abnormally (POSIX). Restore the default action
	// and raise SIGABRT again, as glibc and FreeBSD do.
	struct sigaction defaultAction = {};
	defaultAction.sa_handler = SIG_DFL;
	sigemptyset(&defaultAction.sa_mask);
	sigaction(SIGABRT, &defaultAction, NULL);
	sigprocmask(SIG_UNBLOCK, &abortSet, NULL);
	raise(SIGABRT);

	// Not reached.
	_exit(EXIT_FAILURE);
}


int
atexit(void (*func)(void))
{
	return __cxa_atexit((void (*)(void*))func, NULL, NULL);
}


void
exit(int status)
{
	// The thread_local objects of the calling thread are destroyed before
	// the objects with static storage duration (C++).
	_thread_call_atexit_hooks();

	// unwind the exit stack, calling the registered functions
	__cxa_finalize(NULL);

	// BeOS on exit notification for the main thread. Unlike thread exit, this
	// must not run the pthread cleanup handlers or key destructors (POSIX).
	_thread_call_exit_callbacks();

	// close all open files
	_IO_cleanup();

	__gRuntimeLoader->call_termination_hooks();

	// exit with status code
	_kern_exit_team(status);
}
