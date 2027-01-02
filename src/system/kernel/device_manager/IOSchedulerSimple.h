/*
 * Copyright 2008-2010, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Copyright 2004-2008, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef IO_SCHEDULER_SIMPLE_H
#define IO_SCHEDULER_SIMPLE_H


#include <KernelExport.h>

#include <condition_variable.h>
#include <lock.h>
#include <util/OpenHashTable.h>

#include "dma_resources.h"
#include "IOScheduler.h"


struct WriteBlock : DoublyLinkedListLinkImpl<WriteBlock> {
	off_t begin;
	off_t end;
	IOOperation* operation;
};


typedef DoublyLinkedList<WriteBlock> WriteBlockList;


class IOSchedulerSimple : public IOScheduler {
public:
								IOSchedulerSimple(DMAResource* resource);
	virtual						~IOSchedulerSimple();

	virtual	status_t			Init(const char* name);

	virtual	status_t			ScheduleRequest(IORequest* request);

	virtual	void				AbortRequest(IORequest* request,
									status_t status = B_CANCELED);
	virtual	void				OperationCompleted(IOOperation* operation,
									status_t status,
									generic_size_t transferredBytes);
									// called by the driver when the operation
									// has been completed successfully or failed
									// for some reason

	virtual	void				Dump() const;

private:
			struct RequestOwner;
			typedef DoublyLinkedList<RequestOwner> RequestOwnerList;

			struct RequestOwnerHashDefinition;
			struct RequestOwnerHashTable;
			struct Stall;

			void				_Finisher();
			bool				_FinisherWorkPending();
			off_t				_ComputeRequestOwnerBandwidth(
									int32 priority) const;
			bool				_NextActiveRequestOwner(RequestOwner*& owner,
									off_t& quantum);
			bool				_PrepareRequestOperations(IORequest* request,
									IOOperationList& operations,
									int32& operationsPrepared);
			bool				_PrepareRequestOperations(IORequest* request,
									IOOperationList& operations,
									int32& operationsPrepared, off_t quantum,
									off_t& usedBandwidth);
			off_t				_OperationBandwidth(IOOperation* operation)
									const;
			bool				_CheckAndBlockWrites(IOOperationList& operations, IOOperation* operation);
			int32				_AddParkedOperations(
									IOOperationList& operations);
			bool				_NoProgress(Stall& stall,
									bool resourcesAvailable,
									const RequestOwner* marker);
			void				_DumpStall(const Stall& stall,
									bool resourcesAvailable,
									const RequestOwner* marker);
			void				_RemoveWriteBlocksForOperation(IOOperation* operation);
			void				_SortOperations(IOOperationList& operations,
									off_t& lastOffset);
			status_t			_Scheduler();
	static	status_t			_SchedulerThread(void* self);
			status_t			_RequestNotifier();
	static	status_t			_RequestNotifierThread(void* self);

			void				_AddRequestOwner(IORequestOwner* owner);
			RequestOwner*		_GetRequestOwner(team_id team, thread_id thread,
									bool allocate);

private:
			spinlock			fFinisherLock;
			mutex				fLock;
			thread_id			fSchedulerThread;
			thread_id			fRequestNotifierThread;
			// Drivers allocate the scheduler, so its size and layout must stay
			// what they were built with (see the checks in the .cpp file). The
			// next two take the place of an IORequestList that was never used.
			bool*				fNotifierDestroyed;
				// set by the destructor when it runs on the request notifier
			void*				fUnused;
			IORequestList		fFinishedRequests;
			ConditionVariable	fNewRequestCondition;
			ConditionVariable	fFinishedOperationCondition;
			ConditionVariable	fFinishedRequestCondition;
			IOOperation**		fOperationArray;
			IOOperationList		fUnusedOperations;
			IOOperationList		fCompletedOperations;
			WriteBlockList		fWriteBlocks;
			RequestOwnerList	fActiveRequestOwners;
			RequestOwnerHashTable* fRequestOwners;
			generic_size_t		fBlockSize;
			int32				fPendingOperations;
			off_t				fIterationBandwidth;
			off_t				fMinOwnerBandwidth;
			off_t				fMaxOwnerBandwidth;
	volatile bool				fTerminating;
};


#endif	// IO_SCHEDULER_SIMPLE_H
