/*
 * Copyright 2008-2011, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Copyright 2004-2010, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#include "IOSchedulerSimple.h"

#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <lock.h>
#include <thread_types.h>
#include <thread.h>
#include <slab/Slab.h>
#include <util/AutoLock.h>

#include "IOSchedulerRoster.h"


//#define TRACE_IO_SCHEDULER
#ifdef TRACE_IO_SCHEDULER
#	define TRACE(x...) dprintf(x)
#else
#	define TRACE(x...) ;
#endif


// #pragma mark -


static object_cache* sRequestOwnerCache;


struct IOSchedulerSimple::RequestOwner
		: IORequestOwner, DoublyLinkedListLinkImpl<RequestOwner> {
	IORequestList	requests;
	IORequestList	completed_requests;
	IOOperationList	operations;
	RequestOwner* hash_link;

			bool				IsActive() const
									{ return !requests.IsEmpty()
										|| !completed_requests.IsEmpty()
										|| !operations.IsEmpty(); }

			void				Dump() const override;
};


void
IOSchedulerSimple::RequestOwner::Dump() const
{
	kprintf("IOSchedulerSimple::RequestOwner at %p\n", this);
	kprintf("  team:     %" B_PRId32 "\n", team);
	kprintf("  thread:   %" B_PRId32 "\n", thread);
	kprintf("  priority: %" B_PRId32 "\n", priority);

	kprintf("  requests:");
	for (IORequestList::ConstIterator it = requests.GetIterator();
			IORequest* request = it.Next();) {
		kprintf(" %p", request);
	}
	kprintf("\n");

	kprintf("  completed requests:");
	for (IORequestList::ConstIterator it = completed_requests.GetIterator();
			IORequest* request = it.Next();) {
		kprintf(" %p", request);
	}
	kprintf("\n");

	kprintf("  operations:");
	for (IOOperationList::ConstIterator it = operations.GetIterator();
			IOOperation* operation = it.Next();) {
		kprintf(" %p", operation);
	}
	kprintf("\n");
}


// #pragma mark -


struct IOSchedulerSimple::RequestOwnerHashDefinition {
	typedef thread_id KeyType;
	typedef IOSchedulerSimple::RequestOwner ValueType;

	size_t HashKey(thread_id key) const			{ return key; }
	size_t Hash(const ValueType* value) const	{ return value->thread; }
	bool Compare(thread_id key, const ValueType* value) const
		{ return value->thread == key; }
	ValueType*& GetLink(ValueType* value) const
		{ return value->hash_link; }
};

struct IOSchedulerSimple::RequestOwnerHashTable
		: BOpenHashTable<RequestOwnerHashDefinition, false> {
};


IOSchedulerSimple::IOSchedulerSimple(DMAResource* resource)
	:
	IOScheduler(resource),
	fSchedulerThread(-1),
	fRequestNotifierThread(-1),
	fOperationArray(NULL),
	fRequestOwners(NULL),
	fBlockSize(0),
	fPendingOperations(0),
	fTerminating(false)
{
	mutex_init(&fLock, "I/O scheduler");
	B_INITIALIZE_SPINLOCK(&fFinisherLock);

	fNewRequestCondition.Init(this, "I/O new request");
	fFinishedOperationCondition.Init(this, "I/O finished operation");
	fFinishedRequestCondition.Init(this, "I/O finished request");

	if (sRequestOwnerCache == NULL) {
		// Borrow the SchedulerRoster lock to initialize.
		IOSchedulerRoster::Default()->Lock();
		if (sRequestOwnerCache == NULL) {
			sRequestOwnerCache = create_object_cache("IOSchedulerSimpleRequestOwners",
				sizeof(RequestOwner), 0);
			object_cache_set_minimum_reserve(sRequestOwnerCache, smp_get_num_cpus());
		}
		IOSchedulerRoster::Default()->Unlock();
	}
}


IOSchedulerSimple::~IOSchedulerSimple()
{
	// shutdown threads
	MutexLocker locker(fLock);
	InterruptsSpinLocker finisherLocker(fFinisherLock);
	fTerminating = true;

	fNewRequestCondition.NotifyAll();
	fFinishedOperationCondition.NotifyAll();
	fFinishedRequestCondition.NotifyAll();

	finisherLocker.Unlock();
	locker.Unlock();

	if (fSchedulerThread >= 0)
		wait_for_thread(fSchedulerThread, NULL);

	if (fRequestNotifierThread >= 0)
		wait_for_thread(fRequestNotifierThread, NULL);

	// destroy our belongings
	mutex_lock(&fLock);
	mutex_destroy(&fLock);

	while (IOOperation* operation = fUnusedOperations.RemoveHead())
		delete operation;

	delete[] fOperationArray;

	RequestOwner* owner = fRequestOwners->Clear(true);
	while (owner != NULL) {
		RequestOwner* next = owner->hash_link;
		object_cache_free(sRequestOwnerCache, owner, 0);
		owner = next;
	}

	delete fRequestOwners;

	// Remove any remaining write blocks
	WriteBlock* currentWriteBlock = fWriteBlocks.Head();
	while (currentWriteBlock != NULL) {
		WriteBlock* nextWriteBlock = fWriteBlocks.GetNext(currentWriteBlock);
		delete currentWriteBlock;
		currentWriteBlock = nextWriteBlock;
	}
}


status_t
IOSchedulerSimple::Init(const char* name)
{
	status_t error = IOScheduler::Init(name);
	if (error != B_OK)
		return error;

	size_t count = fDMAResource != NULL ? fDMAResource->BufferCount() : 16;
	for (size_t i = 0; i < count; i++) {
		IOOperation* operation = new(std::nothrow) IOOperation;
		if (operation == NULL)
			return B_NO_MEMORY;

		fUnusedOperations.Add(operation);
	}

	fOperationArray = new(std::nothrow) IOOperation*[count];

	if (fDMAResource != NULL)
		fBlockSize = fDMAResource->BlockSize();
	if (fBlockSize == 0)
		fBlockSize = 512;

	fRequestOwners = new(std::nothrow) RequestOwnerHashTable;
	if (fRequestOwners == NULL)
		return B_NO_MEMORY;

	error = fRequestOwners->Init(count);
	if (error != B_OK)
		return error;

	// Allocate a fallback RequestOwner, for use under low-memory conditions.
	RequestOwner* fallbackOwner = _GetRequestOwner(-1, -1, true);
	if (fallbackOwner == NULL)
		return B_NO_MEMORY;
	fallbackOwner->priority = B_LOWEST_ACTIVE_PRIORITY;

	// TODO: Use a device speed dependent bandwidths!
	fIterationBandwidth = fBlockSize * 8192;
	fMinOwnerBandwidth = fBlockSize * 1024;
	fMaxOwnerBandwidth = fBlockSize * 4096;

	// start threads
	char buffer[B_OS_NAME_LENGTH];
	strlcpy(buffer, name, sizeof(buffer));
	strlcat(buffer, " scheduler ", sizeof(buffer));
	size_t nameLength = strlen(buffer);
	snprintf(buffer + nameLength, sizeof(buffer) - nameLength, "%" B_PRId32,
		fID);
	fSchedulerThread = spawn_kernel_thread(&_SchedulerThread, buffer,
		B_NORMAL_PRIORITY + 2, (void *)this);
	if (fSchedulerThread < B_OK)
		return fSchedulerThread;

	strlcpy(buffer, name, sizeof(buffer));
	strlcat(buffer, " notifier ", sizeof(buffer));
	nameLength = strlen(buffer);
	snprintf(buffer + nameLength, sizeof(buffer) - nameLength, "%" B_PRId32,
		fID);
	fRequestNotifierThread = spawn_kernel_thread(&_RequestNotifierThread,
		buffer, B_NORMAL_PRIORITY + 2, (void *)this);
	if (fRequestNotifierThread < B_OK)
		return fRequestNotifierThread;

	resume_thread(fSchedulerThread);
	resume_thread(fRequestNotifierThread);

	return B_OK;
}


status_t
IOSchedulerSimple::ScheduleRequest(IORequest* request)
{
	TRACE("%p->IOSchedulerSimple::ScheduleRequest(%p)\n", this, request);

	IOBuffer* buffer = request->Buffer();

	// TODO: it would be nice to be able to lock the memory later, but we can't
	// easily do it in the I/O scheduler without being able to asynchronously
	// lock memory (via another thread or a dedicated call).

	if (buffer->IsVirtual()) {
		status_t status = buffer->LockMemory(request->TeamID(),
			request->IsWrite());
		if (status != B_OK) {
			request->SetStatusAndNotify(status);
			return status;
		}
	}

	MutexLocker locker(fLock);

	RequestOwner* owner = _GetRequestOwner(request->TeamID(),
		request->ThreadID(), true);
	if (owner == NULL) {
		panic("IOSchedulerSimple: Out of request owners!\n");
		locker.Unlock();
		if (buffer->IsVirtual())
			buffer->UnlockMemory(request->TeamID(), request->IsWrite());
		request->SetStatusAndNotify(B_NO_MEMORY);
		return B_NO_MEMORY;
	}

	bool wasActive = owner->IsActive();
	request->SetOwner(owner);
	owner->requests.Add(request);

	if (owner->thread != -1) {
		int32 priority = thread_get_io_priority(request->ThreadID());
		if (priority >= 0)
			owner->priority = priority;
	}
//dprintf("  request %p -> owner %p (thread %ld, active %d)\n", request, owner, owner->thread, wasActive);

	if (!wasActive)
		fActiveRequestOwners.Add(owner);

	IOSchedulerRoster::Default()->Notify(IO_SCHEDULER_REQUEST_SCHEDULED, this,
		request);

	fNewRequestCondition.NotifyAll();

	return B_OK;
}


/*!	Ends \a request where it is: what has not been translated into operations
	yet is not transferred, and the request fails with \a status, as a partial
	transfer up to that point. Called by the scheduler thread with fLock held
	when the rest of the request cannot be translated. The request's
	operations still in flight finish it, or, without any, _Scheduler() does.
	(Nothing else may finish them meanwhile: the finisher runs in the
	scheduler thread, too.)
*/
void
IOSchedulerSimple::AbortRequest(IORequest* request, status_t status)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	if (status >= B_OK)
		status = B_ERROR;

	request->SetTransferredBytes(true, request->TransferredBytes());
	if (request->Status() == 1)
		request->SetStatus(status);
}


void
IOSchedulerSimple::OperationCompleted(IOOperation* operation, status_t status,
	generic_size_t transferredBytes)
{
	InterruptsSpinLocker _(fFinisherLock);

	// finish operation only once
	if (operation->Status() <= 0)
		return;

	operation->SetStatus(status, transferredBytes);

	fCompletedOperations.Add(operation);
	fFinishedOperationCondition.NotifyAll();
}


void
IOSchedulerSimple::Dump() const
{
	kprintf("IOSchedulerSimple at %p\n", this);
	kprintf("  DMA resource:   %p\n", fDMAResource);

	kprintf("  active request owners:");
	for (RequestOwnerHashTable::Iterator it
				= fRequestOwners->GetIterator();
			RequestOwner* owner = it.Next();) {
		kprintf(" %p", owner);
	}
	kprintf("\n");
}


/*!	Must not be called with the fLock held. */
void
IOSchedulerSimple::_Finisher()
{
	while (true) {
		InterruptsSpinLocker locker(fFinisherLock);
		IOOperation* operation = fCompletedOperations.RemoveHead();
		if (operation == NULL)
			return;

		locker.Unlock();

		TRACE("IOSchedulerSimple::_Finisher(): operation: %p\n", operation);

		bool operationFinished = operation->Finish();

		if (operationFinished) {
			MutexLocker locker(fLock);
			_RemoveWriteBlocksForOperation(operation);
		}

		IOSchedulerRoster::Default()->Notify(IO_SCHEDULER_OPERATION_FINISHED,
			this, operation->Parent(), operation);
			// Notify for every time the operation is passed to the I/O hook,
			// not only when it is fully finished.

		if (!operationFinished) {
			TRACE("  operation: %p not finished yet\n", operation);
			MutexLocker _(fLock);
			((RequestOwner*)operation->Parent()->Owner())->operations.Add(operation);
			fPendingOperations--;
			continue;
		}

		// notify request and remove operation
		IORequest* request = operation->Parent();

		request->OperationFinished(operation);

		// recycle the operation
		MutexLocker _(fLock);
		if (fDMAResource != NULL)
			fDMAResource->RecycleBuffer(operation->Buffer());

		fPendingOperations--;
		fUnusedOperations.Add(operation);

		// If the request is done, we need to perform its notifications.
		if (request->IsFinished()) {
			if (request->Status() == B_OK && request->RemainingBytes() > 0
				&& !request->IsPartialTransfer()) {
				// The request has been processed OK so far, but it isn't really
				// finished yet. After a partial transfer it is: the rest
				// cannot follow the gap.
				request->SetUnfinished();
			} else {
				// Remove the request from the request owner.
				RequestOwner* owner = (RequestOwner*)request->Owner();
				owner->requests.TakeFrom(&owner->completed_requests);
				owner->requests.Remove(request);
				_RequestFinished(request, owner);
			}
		}
	}
}


/*!	Notifies \a request, which is finished and no longer in a list of its
	\a owner, and lets the owner go if it has nothing left.
	Called with fLock held. The request and, if it is let go, the owner may be
	gone when this returns.
*/
void
IOSchedulerSimple::_RequestFinished(IORequest* request, RequestOwner* owner)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	request->SetOwner(NULL);

	if (!owner->IsActive()) {
		fActiveRequestOwners.Remove(owner);
		if (owner->thread != -1) {
			fRequestOwners->Remove(owner);
			object_cache_free(sRequestOwnerCache, owner, 0);
		}
	}

	if (request->HasCallbacks()) {
		// The request has callbacks that may take some time to
		// perform, so we hand it over to the request notifier.
		fFinishedRequests.Add(request);
		fFinishedRequestCondition.NotifyAll();
	} else {
		// No callbacks -- finish the request right now.
		IOSchedulerRoster::Default()->Notify(
			IO_SCHEDULER_REQUEST_FINISHED, this, request);
		request->NotifyFinished();
	}
}


/*!	Finishes the requests that AbortRequest() ended with none of their
	operations in flight. They wait in their owners' completed lists, which
	keeps an owner with several of them until the last one is done.
	(A request there that is not aborted always has operations in flight:
	_Finisher() takes it out after its last one.)
	Called by the scheduler thread with fLock held.
*/
void
IOSchedulerSimple::_FinishAbortedRequests()
{
	ASSERT_LOCKED_MUTEX(&fLock);

	RequestOwner* owner = fActiveRequestOwners.Head();
	while (owner != NULL) {
		RequestOwner* nextOwner = fActiveRequestOwners.GetNext(owner);

		IORequest* request = owner->completed_requests.Head();
		while (request != NULL) {
			IORequest* next = owner->completed_requests.GetNext(request);
			if (request->IsFinished()) {
				owner->completed_requests.Remove(request);
				// lets the owner go only with nothing left in its lists
				_RequestFinished(request, owner);
			}
			request = next;
		}

		owner = nextOwner;
	}
}


/*!	Called with \c fFinisherLock held.
*/
bool
IOSchedulerSimple::_FinisherWorkPending()
{
	return !fCompletedOperations.IsEmpty();
}


bool
IOSchedulerSimple::_PrepareRequestOperations(IORequest* request,
	IOOperationList& operations, int32& operationsPrepared, off_t quantum,
	off_t& usedBandwidth)
{
//dprintf("IOSchedulerSimple::_PrepareRequestOperations(%p)\n", request);
	usedBandwidth = 0;

	if (fDMAResource != NULL) {
		while (quantum >= (off_t)fBlockSize && request->RemainingBytes() > 0
				&& !request->IsPartialTransfer()) {
			IOOperation* operation = fUnusedOperations.RemoveHead();
			if (operation == NULL)
				return false;

			status_t status = fDMAResource->TranslateNext(request, operation,
				quantum);
			if (status != B_OK) {
				operation->SetParent(NULL);
				fUnusedOperations.Add(operation);

				// B_BUSY means some resource (DMABuffers or
				// DMABounceBuffers) was temporarily unavailable. That's OK,
				// we'll retry later.
				if (status == B_BUSY)
					return false;

				AbortRequest(request, status);
				return true;
			}
//dprintf("  prepared operation %p\n", operation);

			if (!_CheckAndBlockWrites(operations, operation)) {
				((RequestOwner*)operation->Parent()->Owner())->operations.Add(operation);
				continue;
			}

			off_t bandwidth = _OperationBandwidth(operation);
			quantum -= bandwidth;
			usedBandwidth += bandwidth;

			operations.Add(operation);
			operationsPrepared++;
		}
	} else {
		// TODO: If the device has block size restrictions, we might need to use
		// a bounce buffer.
		IOOperation* operation = fUnusedOperations.RemoveHead();
		if (operation == NULL)
			return false;

		status_t status = operation->Prepare(request);
		if (status != B_OK) {
			operation->SetParent(NULL);
			fUnusedOperations.Add(operation);
			AbortRequest(request, status);
			return true;
		}

		operation->SetOriginalRange(request->Offset(), request->Length());
		request->Advance(request->Length());

		if (!_CheckAndBlockWrites(operations, operation)) {
			((RequestOwner*)operation->Parent()->Owner())->operations.Add(operation);
			return true;
		}

		off_t bandwidth = _OperationBandwidth(operation);
		quantum -= bandwidth;
		usedBandwidth += bandwidth;

		operations.Add(operation);
		operationsPrepared++;
	}

	return true;
}


/*!	What \a operation takes of its owner's quantum and of the iteration: its
	length, but no less than what a command costs by itself. A command has a
	fixed cost on every device, so an owner of many small operations (the page
	writer with a fragmented file, a page per extent) would otherwise keep a
	slow device for a hundred commands and more per turn.
	Computed rather than kept in a field: drivers allocate the scheduler, and
	its size stays what they were built with.
*/
off_t
IOSchedulerSimple::_OperationBandwidth(IOOperation* operation) const
{
	return max_c((off_t)operation->Length(), fMinOwnerBandwidth / 8);
}


bool
IOSchedulerSimple::_CheckAndBlockWrites(IOOperationList& operations, IOOperation* operation)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	// Operations that are part of a read request are not blocked
	if (operation->Parent()->IsRead())
		return true;

	off_t begin = operation->TotalOffset();
	off_t end = begin + operation->TotalLength() - 1;

	// Check if operation is blocked
	WriteBlock* currentWriteBlock = fWriteBlocks.Head();
	while (currentWriteBlock != NULL) {
		WriteBlock* nextWriteBlock = fWriteBlocks.GetNext(currentWriteBlock);

		if (currentWriteBlock->operation != operation
			&& (currentWriteBlock->begin <= end && begin <= currentWriteBlock->end))
			return false;

		currentWriteBlock = nextWriteBlock;
	}

	if (operation->HasPartialBegin() || operation->HasPartialEnd()) {
		// Add write block for the operation
		// Do we already have write blocks set for this op?
		currentWriteBlock = fWriteBlocks.Head();
		while (currentWriteBlock != NULL) {
			WriteBlock* nextWriteBlock = fWriteBlocks.GetNext(currentWriteBlock);

			if (currentWriteBlock->operation == operation)
				return true;

			currentWriteBlock = nextWriteBlock;
		}

		// Add the write blocks
		if (operation->HasPartialBegin()) {
			WriteBlock* writeBlock = new WriteBlock();
			writeBlock->begin = operation->TotalOffset();
			writeBlock->end = writeBlock->begin + fBlockSize -1;
			writeBlock->operation = operation;
			fWriteBlocks.Add(writeBlock);
		}

		if (operation->HasPartialEnd()) {
			WriteBlock* writeBlock = new WriteBlock();
			writeBlock->begin = operation->TotalOffset() + operation->TotalLength() - fBlockSize;
			writeBlock->end = writeBlock->begin + fBlockSize -1;
			writeBlock->operation = operation;
			fWriteBlocks.Add(writeBlock);
		}
	}

	return true;
}


/*!	Moves the operations that wait in the active owners' lists for their
	next phase (or for a write block to go) into \a operations, as far as
	no write block holds them back. They already have their DMA buffers.
	Returns how many were moved.
*/
int32
IOSchedulerSimple::_AddParkedOperations(IOOperationList& operations)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	int32 count = 0;
	IOOperationList blocked;
	for (RequestOwnerList::Iterator it = fActiveRequestOwners.GetIterator();
			RequestOwner* owner = it.Next();) {
		while (IOOperation* operation = owner->operations.RemoveHead()) {
			if (!_CheckAndBlockWrites(operations, operation)) {
				blocked.Add(operation);
				continue;
			}
			operations.Add(operation);
			count++;
		}
		owner->operations.TakeFrom(&blocked);
	}
	return count;
}


static const int64 kStallIterations = 1000;
static const bigtime_t kStallReportInterval = 10000000;


/*!	The scheduler's iterations in a row that started no operation. (Kept by
	_Scheduler() rather than in the class: drivers allocate the scheduler, and
	its size stays what they were built with.)
*/
struct IOSchedulerSimple::Stall {
	int64		iterations;
	bigtime_t	start;
	bigtime_t	lastReport;

	Stall() : iterations(0), start(0), lastReport(0) {}
};


/*!	Counts an iteration that started nothing. Returns whether the scheduler
	should pause before the next one: from the kStallIterations' empty
	iteration in a row on, when the state is also logged (and every
	kStallReportInterval after that while it lasts).
*/
bool
IOSchedulerSimple::_NoProgress(Stall& stall, bool resourcesAvailable,
	const RequestOwner* marker)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	if (++stall.iterations < kStallIterations)
		return false;

	bigtime_t now = system_time();
	if (stall.iterations == kStallIterations) {
		stall.start = now;
		stall.lastReport = now;
		_DumpStall(stall, resourcesAvailable, marker);
	} else if (now - stall.lastReport >= kStallReportInterval) {
		stall.lastReport = now;
		dprintf("I/O scheduler %s %" B_PRId32 ": still no operation after %"
			B_PRId64 " iterations (%" B_PRId64 " s)\n", Name(), ID(),
			stall.iterations, (now - stall.start) / 1000000);
		_DumpStall(stall, resourcesAvailable, marker);
	}
	return true;
}


void
IOSchedulerSimple::_DumpStall(const Stall& stall, bool resourcesAvailable,
	const RequestOwner* marker)
{
	int32 owners = 0;
	for (RequestOwnerList::Iterator it = fActiveRequestOwners.GetIterator();
			RequestOwner* owner = it.Next();) {
		if (owner != marker)
			owners++;
	}
	uint32 freeBuffers = 0, freeBounceBuffers = 0;
	if (fDMAResource != NULL)
		fDMAResource->GetFreeBufferCounts(freeBuffers, freeBounceBuffers);

	uint32 buffers = fDMAResource != NULL ? fDMAResource->BufferCount() : 0;
	uint32 bounceBuffers = fDMAResource != NULL
		? fDMAResource->BounceBufferCount() : 0;
	// Init() allocates one operation per DMA buffer, or 16 without them.
	uint32 operationTotal = fDMAResource != NULL ? buffers : 16;

	dprintf("I/O scheduler %s %" B_PRId32 ": %" B_PRId64 " iterations in a "
		"row started no operation (resources %s): %" B_PRId32 " active "
		"owners, operations %" B_PRId32 " of %" B_PRIu32 " free, DMA buffers %"
		B_PRIu32 " of %" B_PRIu32 ", bounce buffers %" B_PRIu32 " of %"
		B_PRIu32 ", %" B_PRId32 " write blocks, %" B_PRId32 " pending\n",
		Name(), ID(), stall.iterations,
		resourcesAvailable ? "available" : "used up", owners,
		fUnusedOperations.Count(), operationTotal, freeBuffers, buffers,
		freeBounceBuffers, bounceBuffers, fWriteBlocks.Count(),
		fPendingOperations);

	int32 shown = 0;
	for (RequestOwnerList::Iterator it = fActiveRequestOwners.GetIterator();
			RequestOwner* owner = it.Next();) {
		if (owner == marker)
			continue;
		if (shown++ == 8) {
			dprintf("  ...\n");
			break;
		}
		IORequest* request = owner->requests.Head();
		IOOperation* operation = owner->operations.Head();
		dprintf("  owner thread %" B_PRId32 " team %" B_PRId32 ": %" B_PRId32
			" requests, %" B_PRId32 " prepared, %" B_PRId32 " waiting "
			"operations\n", owner->thread, owner->team,
			owner->requests.Count(), owner->completed_requests.Count(),
			owner->operations.Count());
		if (request != NULL) {
			dprintf("    request %p: %s %" B_PRIdOFF " + %" B_PRIuGENADDR
				", %" B_PRIuGENADDR " left, status %#" B_PRIx32 ", %s\n",
				request, request->IsWrite() ? "write" : "read",
				request->Offset(), request->Length(),
				request->RemainingBytes(), request->Status(),
				request->Buffer()->IsVirtual() ? "virtual" : "physical");
		}
		if (operation != NULL) {
			dprintf("    operation %p: %s %" B_PRIdOFF " + %" B_PRIuGENADDR
				", partial %d/%d, status %#" B_PRIx32 "\n", operation,
				operation->IsWrite() ? "write" : "read", operation->Offset(),
				operation->Length(), operation->HasPartialBegin(),
				operation->HasPartialEnd(), operation->Status());
		}
	}
	for (WriteBlockList::Iterator it = fWriteBlocks.GetIterator();
			WriteBlock* block = it.Next();) {
		dprintf("  write block %" B_PRIdOFF " to %" B_PRIdOFF " of operation "
			"%p\n", block->begin, block->end, block->operation);
	}
}


void
IOSchedulerSimple::_RemoveWriteBlocksForOperation(IOOperation* operation)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	WriteBlock* currentWriteBlock = fWriteBlocks.Head();
	while (currentWriteBlock != NULL) {
		WriteBlock* nextWriteBlock = fWriteBlocks.GetNext(currentWriteBlock);

		if (operation == currentWriteBlock->operation) {
			fWriteBlocks.Remove(currentWriteBlock);
			delete currentWriteBlock;
		}

		currentWriteBlock = nextWriteBlock;
	}
}


off_t
IOSchedulerSimple::_ComputeRequestOwnerBandwidth(int32 priority) const
{
// TODO: Use a priority dependent quantum!
	return fMinOwnerBandwidth;
}


bool
IOSchedulerSimple::_NextActiveRequestOwner(RequestOwner*& owner,
	off_t& quantum)
{
	while (true) {
		if (fTerminating)
			return false;

		if (owner != NULL)
			owner = fActiveRequestOwners.GetNext(owner);
		if (owner == NULL)
			owner = fActiveRequestOwners.Head();

		if (owner != NULL) {
			quantum = _ComputeRequestOwnerBandwidth(owner->priority);
			return true;
		}

		// Wait for new requests owners. First check whether any finisher work
		// has to be done.
		InterruptsSpinLocker finisherLocker(fFinisherLock);
		if (_FinisherWorkPending()) {
			finisherLocker.Unlock();
			mutex_unlock(&fLock);
			_Finisher();
			mutex_lock(&fLock);
			continue;
		}

		// Wait for new requests.
		ConditionVariableEntry entry;
		fNewRequestCondition.Add(&entry);

		finisherLocker.Unlock();
		mutex_unlock(&fLock);

		entry.Wait(B_CAN_INTERRUPT);
		_Finisher();
		mutex_lock(&fLock);
	}
}


struct OperationComparator {
	inline bool operator()(const IOOperation* a, const IOOperation* b)
	{
		off_t offsetA = a->Offset();
		off_t offsetB = b->Offset();
		return offsetA < offsetB
			|| (offsetA == offsetB && a->Length() > b->Length());
	}
};


void
IOSchedulerSimple::_SortOperations(IOOperationList& operations,
	off_t& lastOffset)
{
// TODO: _Scheduler() could directly add the operations to the array.
	// move operations to an array and sort it
	int32 count = 0;
	while (IOOperation* operation = operations.RemoveHead())
		fOperationArray[count++] = operation;

	std::sort(fOperationArray, fOperationArray + count, OperationComparator());

	// move the sorted operations to a temporary list we can work with
//dprintf("operations after sorting:\n");
	IOOperationList sortedOperations;
	for (int32 i = 0; i < count; i++)
//{
//dprintf("  %3ld: %p: offset: %lld, length: %lu\n", i, fOperationArray[i], fOperationArray[i]->Offset(), fOperationArray[i]->Length());
		sortedOperations.Add(fOperationArray[i]);
//}

	// Sort the operations so that no two adjacent operations overlap. This
	// might result in several elevator runs.
	while (!sortedOperations.IsEmpty()) {
		IOOperation* operation = sortedOperations.Head();
		while (operation != NULL) {
			IOOperation* nextOperation = sortedOperations.GetNext(operation);
			if (operation->Offset() >= lastOffset) {
				sortedOperations.Remove(operation);
//dprintf("  adding operation %p\n", operation);
				operations.Add(operation);
				lastOffset = operation->Offset() + operation->Length();
			}

			operation = nextOperation;
		}

		if (!sortedOperations.IsEmpty())
			lastOffset = 0;
	}
}


status_t
IOSchedulerSimple::_Scheduler()
{
	RequestOwner marker;
	marker.thread = -1;
	{
		MutexLocker locker(fLock);
		fActiveRequestOwners.Add(&marker, false);
	}

	off_t lastOffset = 0;
	Stall stall;

	RequestOwner* owner = NULL;
	off_t quantum = 0;
	RequestOwner* turnOwner = NULL;
		// The owner the last iteration stopped at with part of its quantum
		// left; it sits right behind the marker. Only ever compared: the
		// owner may be gone by the time the lock is held again.

	while (!fTerminating) {
//dprintf("IOSchedulerSimple::_Scheduler(): next iteration: request owner: %p, quantum: %lld\n", owner, quantum);
		MutexLocker locker(fLock);

		IOOperationList operations;
		IOOperationList removedOperations;
		int32 operationCount = 0;
		int32 abortedCount = 0;
			// requests AbortRequest() ended with none of their operations in
			// flight: no operation finishes them
		bool resourcesAvailable = true;
		off_t iterationBandwidth = fIterationBandwidth;

		if (owner == NULL) {
			// Go on where the last iteration stopped: with the owner behind
			// the marker and what is left of its quantum, if it is still
			// that owner. Giving it a new quantum with every iteration, as
			// this did before, means that the turn never passes on while the
			// owner has something queued whenever an iteration starts. With a
			// device that takes one operation per iteration (usb_disk has a
			// single DMA buffer) that is all a busy owner needs: the page
			// writer, with two runs in flight, kept the disk for as long as
			// pages were being modified, and the block cache's writer and the
			// journal (and with them every fsync() and every change of a
			// directory) waited for it to pause (airos-works/haiku#152).
			RequestOwner* next = fActiveRequestOwners.GetNext(&marker);
			if (turnOwner != NULL && next == turnOwner
				&& quantum >= (off_t)fBlockSize) {
				owner = next;
			} else {
				owner = fActiveRequestOwners.GetPrevious(&marker);
				quantum = 0;
			}
			turnOwner = NULL;
			fActiveRequestOwners.Remove(&marker);
		}

		if (owner == NULL || quantum < (off_t)fBlockSize) {
			if (!_NextActiveRequestOwner(owner, quantum)) {
				// we've been asked to terminate
				return B_OK;
			}
		}

		// An iteration takes operations from the active owners in turn, a
		// quantum each, until its bandwidth is used up, the operations or DMA
		// buffers run out, or no owner has anything left to add.
		const int32 activeOwnerCount = fActiveRequestOwners.Count();
		int32 ownersWithoutWork = 0;
			// the owners in a row that had nothing (more) to add

		while (resourcesAvailable && iterationBandwidth >= (off_t)fBlockSize) {
//dprintf("IOSchedulerSimple::_Scheduler(): request owner: %p (thread %ld)\n",
//owner, owner->thread);
			// Prepare operations for the owner.
			const int32 previousProgress = operationCount + abortedCount;

			// There might still be unfinished ones.
			while (IOOperation* operation = owner->operations.RemoveHead()) {
				// TODO: We might actually grant the owner more bandwidth than
				// it deserves.
				if (!_CheckAndBlockWrites(operations, operation)) {
					removedOperations.Add(operation);
					continue;
				}

				operations.Add(operation);
				operationCount++;
				off_t bandwidth = _OperationBandwidth(operation);
				quantum -= bandwidth;
				iterationBandwidth -= bandwidth;

				if (quantum < (off_t)fBlockSize
					|| iterationBandwidth < (off_t)fBlockSize)
					break;
			}

			// Add operations that were blocked back to the owner
			while (IOOperation* removedOperation = removedOperations.RemoveHead())
				owner->operations.Add(removedOperation);

			while (resourcesAvailable && quantum >= (off_t)fBlockSize
					&& iterationBandwidth >= (off_t)fBlockSize) {
				IORequest* request = owner->requests.Head();
				if (request == NULL) {
					// All this owner has for now: on to the next one. (This
					// ended the iteration, and the next one started with
					// the same owner again.)
					break;
				}

				off_t bandwidth = 0;
				resourcesAvailable = _PrepareRequestOperations(request,
					operations, operationCount, quantum, bandwidth);
				quantum -= bandwidth;
				iterationBandwidth -= bandwidth;
				if (request->RemainingBytes() == 0 || request->Status() <= 0
					|| request->IsPartialTransfer()) {
					// If the request has been completed, move it to the
					// completed list, so we don't pick it up again.
					owner->requests.Remove(request);
					owner->completed_requests.Add(request);
					if (request->IsFinished()) {
						// AbortRequest() ended it with nothing in flight
						abortedCount++;
					}
				}
			}

			if (!resourcesAvailable) {
				// This owner goes on in the next iteration.
				break;
			}

			if (operationCount + abortedCount != previousProgress) {
				ownersWithoutWork = 0;
			} else if (++ownersWithoutWork >= activeOwnerCount) {
				// once around the owners, and nobody had anything to add
				if (operationCount == 0 && abortedCount == 0) {
					panic("IOSchedulerSimple: no requests for any of the %"
						B_PRId32 " active owners (owner %p, thread %" B_PRId32
						")", activeOwnerCount, owner, owner->thread);
				}
				break;
			}

			// Get the next owner.
			if (!_NextActiveRequestOwner(owner, quantum))
				break;
		}

		if (operationCount == 0 && !resourcesAvailable) {
			// Every operation or DMA buffer is held by an operation that
			// waits in its owner's list: one that writes part of a block
			// and has read the block in its first phase, or one held back
			// by such a write (a 512 byte write to a disk with 4 KiB blocks:
			// BFS's superblock). Those can run, they need nothing new, but
			// their owners may not get a turn: the next iteration starts
			// with this owner again, which finds nothing free again. With
			// a single DMA buffer (apple_nvme, usb_disk) that was a loop
			// without end: the scheduler thread spun, and every request of
			// the device waited (airos-works/haiku#269).
			operationCount = _AddParkedOperations(operations);
		}

		// Since we're going to drop the lock, we have to use the marker to
		// keep track of where we are in the ActiveRequestOwners list: in
		// front of the owner whose turn it still is, or behind the one whose
		// quantum is used up.
		if (owner != NULL) {
			if (quantum >= (off_t)fBlockSize) {
				fActiveRequestOwners.InsertBefore(owner, &marker);
				turnOwner = owner;
			} else
				fActiveRequestOwners.InsertAfter(owner, &marker);
			owner = NULL;
		}

		// Only now, with the marker in place: finishing a request may let
		// its owner go.
		if (abortedCount > 0)
			_FinishAbortedRequests();

		if (operations.IsEmpty()) {
			// Nothing could be started, and nothing is in flight that would
			// free anything: a state no later iteration gets out of by
			// itself. Say so, and do not spin while it lasts.
			if (abortedCount == 0
				&& _NoProgress(stall, resourcesAvailable, &marker)) {
				locker.Unlock();
				snooze(10000);
			}
			continue;
		}
		if (stall.iterations != 0) {
			if (stall.start != 0) {
				dprintf("I/O scheduler %s %" B_PRId32 ": going on after %"
					B_PRId64 " iterations (%" B_PRId64 " ms) without an "
					"operation\n", Name(), ID(), stall.iterations,
					(system_time() - stall.start) / 1000);
			}
			stall = Stall();
		}

		fPendingOperations = operationCount;

		locker.Unlock();

		// sort the operations
		_SortOperations(operations, lastOffset);

		// execute the operations
#ifdef TRACE_IO_SCHEDULER
		int32 i = 0;
#endif
		while (IOOperation* operation = operations.RemoveHead()) {
			TRACE("IOSchedulerSimple::_Scheduler(): calling callback for "
				"operation %ld: %p\n", i++, operation);

			IOSchedulerRoster::Default()->Notify(IO_SCHEDULER_OPERATION_STARTED,
				this, operation->Parent(), operation);

			fIOCallback(fIOCallbackData, operation);

			_Finisher();
		}

		// wait for all operations to finish
		while (!fTerminating) {
			locker.Lock();

			if (fPendingOperations == 0)
				break;

			// Before waiting first check whether any finisher work has to be
			// done.
			InterruptsSpinLocker finisherLocker(fFinisherLock);
			if (_FinisherWorkPending()) {
				finisherLocker.Unlock();
				locker.Unlock();
				_Finisher();
				continue;
			}

			// wait for finished operations
			ConditionVariableEntry entry;
			fFinishedOperationCondition.Add(&entry);

			finisherLocker.Unlock();
			locker.Unlock();

			entry.Wait(B_CAN_INTERRUPT);
			_Finisher();
		}
	}

	if (owner == NULL) {
		MutexLocker locker(fLock);
		fActiveRequestOwners.Remove(&marker);
	}

	return B_OK;
}


/*static*/ status_t
IOSchedulerSimple::_SchedulerThread(void *_self)
{
	IOSchedulerSimple *self = (IOSchedulerSimple *)_self;
	return self->_Scheduler();
}


status_t
IOSchedulerSimple::_RequestNotifier()
{
	while (true) {
		MutexLocker locker(fLock);

		// get a request
		IORequest* request = fFinishedRequests.RemoveHead();

		if (request == NULL) {
			if (fTerminating)
				return B_OK;

			ConditionVariableEntry entry;
			fFinishedRequestCondition.Add(&entry);

			locker.Unlock();

			entry.Wait();
			continue;
		}

		locker.Unlock();

		IOSchedulerRoster::Default()->Notify(IO_SCHEDULER_REQUEST_FINISHED,
			this, request);

		// notify the request
		request->NotifyFinished();
	}

	// never can get here
	return B_OK;
}


/*static*/ status_t
IOSchedulerSimple::_RequestNotifierThread(void *_self)
{
	IOSchedulerSimple *self = (IOSchedulerSimple*)_self;
	return self->_RequestNotifier();
}


IOSchedulerSimple::RequestOwner*
IOSchedulerSimple::_GetRequestOwner(team_id team, thread_id thread,
	bool allocate)
{
	// lookup in table
	RequestOwner* owner = fRequestOwners->Lookup(thread);
	if (owner != NULL || !allocate)
		return owner;

	// not in table -- allocate a new one
	owner = new(sRequestOwnerCache, CACHE_DONT_WAIT_FOR_MEMORY) RequestOwner;
	if (owner == NULL) {
		// Use the fallback owner.
		return fRequestOwners->Lookup(-1);
	}

	owner->team = team;
	owner->thread = thread;
	owner->priority = B_IDLE_PRIORITY;
	fRequestOwners->InsertUnchecked(owner);

	return owner;
}
