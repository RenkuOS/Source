/*
 * Copyright 2009, Michael Lotz, mmlr@mlotz.ch.
 * Copyright 2008-2011, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Distributed under the terms of the MIT License.
 */


#include <locks.h>

#include <OS.h>

#include <syscalls.h>
#include <user_thread.h>


// The counting scheme is the kernel's rw_lock (src/system/kernel/locks/
// lock.cpp): a reader adds 1 to "count", a writer adds
// RW_LOCK_WRITER_COUNT_BASE. A reader that finds no writer is done without
// touching "lock", so readers do not queue behind each other on it. Only
// writers, and readers that meet a writer, take "lock" and use the waiter
// queue.


typedef struct rw_lock_waiter {
	rw_lock_waiter *	next;
	thread_id			thread;
		// set to -1 once dequeued: the lock is ours (or was destroyed)
	bool				writer;
	status_t			status;
} rw_lock_waiter;


static status_t
rw_lock_wait(rw_lock *lock, bool writer)
{
	// this is called with lock->lock held
	rw_lock_waiter waiter;
	waiter.thread = find_thread(NULL);
	waiter.next = NULL;
	waiter.writer = writer;
	waiter.status = B_OK;

	if (lock->waiters != NULL)
		lock->last_waiter->next = &waiter;
	else
		lock->waiters = &waiter;

	lock->last_waiter = &waiter;

	// Release lock->lock before blocking. Wait until rw_lock_unblock() or
	// rw_lock_destroy() has dequeued us; any other wake-up leaves us queued
	// and without the lock.
	do {
		get_user_thread()->wait_status = 1;
		mutex_unlock(&lock->lock);

		status_t result;
		do {
			result = _kern_block_thread(0, 0);
		} while (result == B_INTERRUPTED);

		mutex_lock(&lock->lock);
	} while (waiter.thread >= 0);

	return waiter.status;
}


static void
rw_lock_dequeue_and_wake(rw_lock *lock, rw_lock_waiter *waiter,
	status_t status)
{
	lock->waiters = waiter->next;
	if (lock->waiters == NULL)
		lock->last_waiter = NULL;

	// The waiter's stack frame stays valid until it sees thread < 0, which
	// it can only check while holding lock->lock, as we do here.
	thread_id thread = waiter->thread;
	waiter->status = status;
	waiter->thread = -1;
	_kern_unblock_thread(thread, B_OK);
}


static int32
rw_lock_unblock(rw_lock *lock)
{
	// this is called with lock->lock held
	rw_lock_waiter *waiter = lock->waiters;
	if (waiter == NULL || lock->holder >= 0)
		return 0;

	// writer at head of queue?
	if (waiter->writer) {
		if (lock->active_readers > 0 || lock->pending_readers > 0)
			return 0;

		lock->holder = waiter->thread;
		rw_lock_dequeue_and_wake(lock, waiter, B_OK);
		return RW_LOCK_WRITER_COUNT_BASE;
	}

	// wake up one or more readers
	int32 readerCount = 0;
	do {
		readerCount++;
		rw_lock_dequeue_and_wake(lock, waiter, B_OK);
	} while ((waiter = lock->waiters) != NULL && !waiter->writer);

	if (lock->count >= RW_LOCK_WRITER_COUNT_BASE)
		lock->active_readers += readerCount;

	return readerCount;
}


void
__rw_lock_init(rw_lock *lock, const char *name)
{
	rw_lock_init_etc(lock, name, 0);
}


void
__rw_lock_init_etc(rw_lock *lock, const char *name, uint32 flags)
{
	lock->waiters = NULL;
	lock->last_waiter = NULL;
	lock->holder = -1;
	lock->count = 0;
	lock->owner_count = 0;
	lock->active_readers = 0;
	lock->pending_readers = 0;
	mutex_init_etc(&lock->lock, name, flags);
}


void
__rw_lock_destroy(rw_lock *lock)
{
	mutex_lock(&lock->lock);

	while (lock->waiters != NULL)
		rw_lock_dequeue_and_wake(lock, lock->waiters, B_ERROR);

	mutex_destroy(&lock->lock);
}


status_t
__rw_lock_read_trylock(rw_lock *lock)
{
	int32 count = atomic_get(&lock->count);
	while (count < RW_LOCK_WRITER_COUNT_BASE) {
		int32 result = atomic_test_and_set(&lock->count, count + 1, count);
		if (result == count)
			return B_OK;
		count = result;
	}
	return B_WOULD_BLOCK;
}


status_t
__rw_lock_read_lock(rw_lock *lock)
{
	int32 oldCount = atomic_add(&lock->count, 1);
	if (oldCount < RW_LOCK_WRITER_COUNT_BASE)
		return B_OK;

	MutexLocker locker(lock->lock);

	// We might be the writer ourselves.
	if (lock->holder == find_thread(NULL)) {
		lock->owner_count++;
		return B_OK;
	}

	// The writer that had the lock when we called atomic_add() might already
	// have gone and another writer could have overtaken us. In this case the
	// first writer set pending_readers, so we know we don't have to wait.
	if (lock->pending_readers > 0) {
		lock->pending_readers--;

		if (lock->count >= RW_LOCK_WRITER_COUNT_BASE)
			lock->active_readers++;

		return B_OK;
	}

	return rw_lock_wait(lock, false);
}


status_t
__rw_lock_read_unlock(rw_lock *lock)
{
	int32 oldCount = atomic_add(&lock->count, -1);
	if (oldCount <= 0) {
		atomic_add(&lock->count, 1);
		debugger("rw_lock not read locked");
		return B_ERROR;
	}
	if (oldCount < RW_LOCK_WRITER_COUNT_BASE)
		return B_OK;

	MutexLocker locker(lock->lock);

	// If we're still holding the write lock or if there are other readers,
	// no-one can be woken up.
	if (lock->holder == find_thread(NULL)) {
		if (lock->owner_count % RW_LOCK_WRITER_COUNT_BASE == 0) {
			atomic_add(&lock->count, 1);
			debugger("rw_lock not read locked");
			return B_ERROR;
		}
		lock->owner_count--;
		return B_OK;
	}

	if (--lock->active_readers > 0)
		return B_OK;

	if (lock->active_readers < 0) {
		lock->active_readers = 0;
		debugger("rw_lock not read locked");
		return B_ERROR;
	}

	rw_lock_unblock(lock);
	return B_OK;
}


status_t
__rw_lock_write_trylock(rw_lock *lock)
{
	MutexLocker locker(lock->lock);

	// If we're already the lock holder, we just need to increment the owner
	// count.
	thread_id thread = find_thread(NULL);
	if (lock->holder == thread) {
		lock->owner_count += RW_LOCK_WRITER_COUNT_BASE;
		return B_OK;
	}

	if (atomic_test_and_set(&lock->count, RW_LOCK_WRITER_COUNT_BASE, 0) != 0)
		return B_WOULD_BLOCK;

	lock->holder = find_thread(NULL);
	lock->owner_count = RW_LOCK_WRITER_COUNT_BASE;
	return B_OK;
}


status_t
__rw_lock_write_lock(rw_lock *lock)
{
	MutexLocker locker(lock->lock);

	// If we're already the lock holder, we just need to increment the owner
	// count.
	thread_id thread = find_thread(NULL);
	if (lock->holder == thread) {
		lock->owner_count += RW_LOCK_WRITER_COUNT_BASE;
		return B_OK;
	}

	// announce our claim
	int32 oldCount = atomic_add(&lock->count, RW_LOCK_WRITER_COUNT_BASE);

	if (oldCount == 0) {
		// No-one else held a read or write lock, so it's ours now.
		lock->holder = thread;
		lock->owner_count = RW_LOCK_WRITER_COUNT_BASE;
		return B_OK;
	}

	// We have to wait. If we're the first writer, note the current reader
	// count.
	if (oldCount < RW_LOCK_WRITER_COUNT_BASE)
		lock->active_readers = oldCount - lock->pending_readers;

	status_t status = rw_lock_wait(lock, true);
	if (status != B_OK)
		return status;

	if (lock->holder != thread) {
		debugger("write locked but holder not set");
		return B_ERROR;
	}

	lock->owner_count = RW_LOCK_WRITER_COUNT_BASE;
	return B_OK;
}


status_t
__rw_lock_write_unlock(rw_lock *lock)
{
	MutexLocker locker(lock->lock);

	if (lock->holder != find_thread(NULL)) {
		debugger("rw_lock not write locked");
		return B_ERROR;
	}

	lock->owner_count -= RW_LOCK_WRITER_COUNT_BASE;
	if (lock->owner_count >= RW_LOCK_WRITER_COUNT_BASE)
		return B_OK;

	// We gave up our last write lock -- clean up and unblock waiters.
	int32 readerCount = lock->owner_count;
	lock->holder = -1;
	lock->owner_count = 0;

	int32 oldCount = atomic_add(&lock->count, -RW_LOCK_WRITER_COUNT_BASE);
	oldCount -= RW_LOCK_WRITER_COUNT_BASE;

	if (oldCount != 0) {
		// If writers are waiting, take over our reader count.
		if (oldCount >= RW_LOCK_WRITER_COUNT_BASE) {
			lock->active_readers = readerCount;
			rw_lock_unblock(lock);
		} else {
			// No waiting writer, but there are one or more readers. Unblock
			// all waiting readers, and make sure that the readers that have
			// not reached lock->lock yet won't start to wait: a writer
			// overtaking such a reader would rightly wait, but the reader,
			// seeing that writer, would wait as well. pending_readers is the
			// number of readers still expected to get here.
			lock->pending_readers = oldCount - readerCount
				- rw_lock_unblock(lock);
		}
	}

	return B_OK;
}
