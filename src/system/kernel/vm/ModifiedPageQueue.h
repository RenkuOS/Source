/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef MODIFIED_PAGE_QUEUE_H
#define MODIFIED_PAGE_QUEUE_H


#include <Referenceable.h>
#include <util/BinarySemaphore.h>

#include "VMPageQueue.h"


struct ModifiedPageQueue : public BReferenceable, public VMPageQueue {
public:
	static	int64				GlobalModifiedCount()
									{ return atomic_get64(&sGlobalModifiedCount); }

	virtual						~ModifiedPageQueue();

			status_t			StartWriter(const char* name);
			void				NotifyWriter() { fPageWriterCondition.WakeUp(); }

			bool				IsOverQuota(page_num_t additionalPages = 0);
			status_t			WaitIfOverQuota(page_num_t additionalPages,
									bigtime_t timeout, uint32 flags);

private:
	static	status_t			_WriterThreadEntry(void* _this);
			status_t			_PageWriter();
			void				_SetUnwritablePages(page_num_t count);
			void				_SetFailedPages(page_num_t count);
			bool				_IsFailing();

private:
			thread_id			fWriterThread;
			BinarySemaphore		fPageWriterCondition;

			bigtime_t			fLastAveragePageWriteDuration;
			page_num_t			fUnwritablePages = 0;
				// pages the page writer found it cannot write, see
				// IsOverQuota()
			page_num_t			fFailedPages = 0;
									// since the last page that was written
			bigtime_t			fFailingSince = 0;

private:
	static	ConditionVariable	sUnderQuotaCondition;
	static	int64				sGlobalModifiedCount;
	static	int32				sActiveQueueCount;
									// queues with modified pages they can
									// write, as last reported
			int64				fLastReportedModifiedCount = 0;

	static	bigtime_t			sGlobalEstimatedWriteDuration;
			bigtime_t			fLastReportedEstimatedWriteDuration = 0;
};


ModifiedPageQueue* vm_page_default_modified_queue();


#endif	// MODIFIED_PAGE_QUEUE_H
