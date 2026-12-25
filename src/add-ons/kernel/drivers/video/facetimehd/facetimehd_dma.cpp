/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "facetimehd_priv.h"

#include <util/AutoLock.h>

#include <stdlib.h>
#include <string.h>


void
fthd_iommu_clear_all(FthdDevice* dev)
{
	for (uint32 i = 0; i < S2_IOMMU_PAGE_COUNT; i++)
		fthd_s2_write(dev, S2_IOMMU_TABLE_BASE + i * 4, 0);
}


static status_t
fthd_iommu_map_area(FthdDevice* dev, void* virtAddr, size_t size,
	uint32* outSlot, uint32* outPageCount)
{
	uint32 pageCount = (uint32)((size + B_PAGE_SIZE - 1) / B_PAGE_SIZE);
	uint32 entryCount = fthd_iommu_map_entry_count(pageCount);
	if (entryCount == 0)
		return B_BAD_VALUE;

	physical_entry* entries = (physical_entry*)malloc(
		entryCount * sizeof(physical_entry));
	if (entries == NULL)
		return B_NO_MEMORY;

	status_t status = get_memory_map(virtAddr, size, entries, entryCount);
	if (status != B_OK) {
		FTHD_ERROR("get_memory_map failed (%" B_PRIu32 " pages): %s\n",
			pageCount, strerror(status));
		free(entries);
		return status;
	}

	uint32 slot = 0;
	{
		MutexLocker allocLocker(dev->allocLock);
		if (!dev->iommuAlloc.Alloc(pageCount, &slot)) {
			free(entries);
			return B_NO_MEMORY;
		}
	}

	uint32 tablePos = S2_IOMMU_TABLE_BASE + slot * 4;
	uint32 mappedPages = 0;
	for (uint32 i = 0; i < pageCount && mappedPages < pageCount; i++) {
		if (entries[i].size == 0)
			break;
		phys_addr_t addr = entries[i].address;
		phys_addr_t end = addr + entries[i].size;
		for (phys_addr_t p = addr; p < end && mappedPages < pageCount;
				p += B_PAGE_SIZE) {
			uint32 pfn = 0;
			if (!fthd_iommu_phys_to_pfn((uint64)p, &pfn)) {
				free(entries);
				for (uint32 j = 0; j < pageCount; j++) {
					fthd_s2_write(dev, S2_IOMMU_TABLE_BASE + (slot + j) * 4, 0);
				}
				MutexLocker allocLocker(dev->allocLock);
				dev->iommuAlloc.Free(slot);
				return B_BAD_ADDRESS;
			}
			fthd_s2_write(dev, tablePos, pfn);
			tablePos += 4;
			mappedPages++;
		}
	}

	free(entries);

	if (mappedPages != pageCount) {
		for (uint32 i = 0; i < pageCount; i++)
			fthd_s2_write(dev, S2_IOMMU_TABLE_BASE + (slot + i) * 4, 0);
		MutexLocker allocLocker(dev->allocLock);
		dev->iommuAlloc.Free(slot);
		return B_ERROR;
	}

	*outSlot = slot;
	*outPageCount = pageCount;
	return B_OK;
}


static void
fthd_iommu_unmap(FthdDevice* dev, uint32 slot, uint32 pageCount)
{
	if (pageCount == 0)
		return;

	for (uint32 i = 0; i < pageCount; i++)
		fthd_s2_write(dev, S2_IOMMU_TABLE_BASE + (slot + i) * 4, 0);

	MutexLocker allocLocker(dev->allocLock);
	dev->iommuAlloc.Free(slot);
}


status_t
fthd_dma_alloc_buffers(FthdDevice* dev)
{
	if (dev->frameSize == 0 || dev->frameSize > (16u * 1024u * 1024u))
		return B_BAD_VALUE;

	size_t alignedSize = (dev->frameSize + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	if (alignedSize == 0)
		return B_BAD_VALUE;

	/* Reset completed frame queue and buffer state */
	cpu_status state = disable_interrupts();
	acquire_spinlock(&dev->frameQueueLock);
	dev->doneHead = 0;
	dev->doneTail = 0;
	dev->doneCount = 0;
	dev->bufferCount = 0;
	dev->frameSequence = 0;
	for (uint32 i = 0; i < FTHD_FRAME_BUFFERS; i++)
		dev->buffers[i].state = FTHD_BUF_FREE;
	release_spinlock(&dev->frameQueueLock);
	restore_interrupts(state);

	/* Drain any stale semaphore count */
	while (acquire_sem_etc(dev->frameReadySem, 1, B_RELATIVE_TIMEOUT, 0)
			== B_OK) {
	}

	for (uint32 i = 0; i < FTHD_FRAME_BUFFERS; i++) {
		FthdFrameBuffer* buf = &dev->buffers[i];
		memset(buf, 0, sizeof(*buf));
		buf->area = -1;

		buf->area = create_area("facetimehd frame", (void**)&buf->virtAddr,
			B_ANY_KERNEL_ADDRESS, alignedSize, B_FULL_LOCK,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		if (buf->area < 0) {
			fthd_dma_free_buffers(dev);
			return buf->area;
		}
		buf->allocSize = alignedSize;
		memset(buf->virtAddr, 0, alignedSize);

		status_t status = fthd_iommu_map_area(dev, buf->virtAddr, alignedSize,
			&buf->iommuSlot, &buf->iommuPages);
		if (status != B_OK) {
			delete_area(buf->area);
			buf->area = -1;
			fthd_dma_free_buffers(dev);
			return status;
		}

		bool descAllocated = false;
		{
			MutexLocker allocLocker(dev->allocLock);
			descAllocated = dev->memAlloc.Alloc(FTHD_DMA_DESC_LIST_SIZE,
				&buf->descOffset);
		}
		if (!descAllocated) {
			fthd_iommu_unmap(dev, buf->iommuSlot, buf->iommuPages);
			buf->iommuPages = 0;
			delete_area(buf->area);
			buf->area = -1;
			fthd_dma_free_buffers(dev);
			return B_NO_MEMORY;
		}

		memset(&buf->descList, 0, sizeof(buf->descList));
		buf->descList.field0 = 1;
		buf->descList.count = 1;
		buf->descList.desc[0].count = 1;
		buf->descList.desc[0].pool = 0x02;
		buf->descList.desc[0].addr0 = fthd_iommu_isp_address(buf->iommuSlot);
		buf->descList.desc[0].tag = (uint64)i;

		state = disable_interrupts();
		acquire_spinlock(&dev->frameQueueLock);
		buf->state = FTHD_BUF_IDLE;
		dev->bufferCount++;
		release_spinlock(&dev->frameQueueLock);
		restore_interrupts(state);
	}

	return B_OK;
}


void
fthd_dma_free_buffers(FthdDevice* dev)
{
	bool allocated[FTHD_FRAME_BUFFERS];

	cpu_status state = disable_interrupts();
	acquire_spinlock(&dev->frameQueueLock);
	dev->bufferCount = 0;
	dev->doneHead = 0;
	dev->doneTail = 0;
	dev->doneCount = 0;
	for (uint32 i = 0; i < FTHD_FRAME_BUFFERS; i++) {
		allocated[i] = (dev->buffers[i].state != FTHD_BUF_FREE);
		dev->buffers[i].state = FTHD_BUF_FREE;
	}
	release_spinlock(&dev->frameQueueLock);
	restore_interrupts(state);

	for (uint32 i = 0; i < FTHD_FRAME_BUFFERS; i++) {
		if (!allocated[i])
			continue;

		FthdFrameBuffer* buf = &dev->buffers[i];
		if (buf->descOffset != 0) {
			MutexLocker allocLocker(dev->allocLock);
			dev->memAlloc.Free(buf->descOffset);
			buf->descOffset = 0;
		}
		if (buf->iommuPages != 0) {
			fthd_iommu_unmap(dev, buf->iommuSlot, buf->iommuPages);
			buf->iommuPages = 0;
		}
		if (buf->area >= 0) {
			delete_area(buf->area);
			buf->area = -1;
		}
		buf->virtAddr = NULL;
	}
}


status_t
fthd_dma_requeue_buffer(FthdDevice* dev, uint32 index)
{
	FthdFrameBuffer* buf = NULL;
	cpu_status state = disable_interrupts();
	acquire_spinlock(&dev->frameQueueLock);
	if (index < dev->bufferCount) {
		buf = &dev->buffers[index];
		buf->state = FTHD_BUF_HW_QUEUED;
	}
	release_spinlock(&dev->frameQueueLock);
	restore_interrupts(state);

	if (buf == NULL)
		return B_BAD_VALUE;

	buf->descList.field0 = 1;

	fthd_mem_copy_to(dev, buf->descOffset, &buf->descList,
		sizeof(buf->descList));
	fthd_wmb();

	uint32 entry = 0;
	status_t status = fthd_ring_send(dev, dev->chanBufH2T, buf->descOffset,
		FTHD_DMA_DESC_LIST_SIZE, 0x30000000u, &entry);
	if (status != B_OK) {
		state = disable_interrupts();
		acquire_spinlock(&dev->frameQueueLock);
		if (index < dev->bufferCount && buf->state == FTHD_BUF_HW_QUEUED)
			buf->state = FTHD_BUF_IDLE;
		release_spinlock(&dev->frameQueueLock);
		restore_interrupts(state);
		return status;
	}

	status = fthd_ring_wait(dev, dev->chanBufH2T, entry, 2000000);
	if (status != B_OK) {
		state = disable_interrupts();
		acquire_spinlock(&dev->frameQueueLock);
		if (index < dev->bufferCount && buf->state == FTHD_BUF_HW_QUEUED)
			buf->state = FTHD_BUF_IDLE;
		release_spinlock(&dev->frameQueueLock);
		restore_interrupts(state);
		return status;
	}

	return B_OK;
}


status_t
fthd_dma_queue_all_buffers(FthdDevice* dev)
{
	for (uint32 i = 0; i < dev->bufferCount; i++) {
		status_t status = fthd_dma_requeue_buffer(dev, i);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


void
fthd_dma_handle_t2h(FthdDevice* dev, uint32 descOffset)
{
	if (!fthd_mem_range_valid(dev, descOffset, sizeof(fthd_dma_desc_list)))
		return;

	fthd_dma_desc_list list;
	fthd_mem_copy_from(dev, &list, descOffset, sizeof(list));

	uint32 count = list.count;
	if (count > 4)
		count = 4;

	bigtime_t now = system_time();
	for (uint32 i = 0; i < count; i++) {
		uint64 tag = list.desc[i].tag;
		bool wakeReader = false;

		cpu_status state = disable_interrupts();
		acquire_spinlock(&dev->frameQueueLock);
		if (tag < dev->bufferCount) {
			uint32 idx = (uint32)tag;
			FthdFrameBuffer* buf = &dev->buffers[idx];
			if (buf->state == FTHD_BUF_HW_QUEUED) {
				buf->sequence = dev->frameSequence++;
				buf->timestamp = now;
				buf->state = FTHD_BUF_DONE;

				if (dev->doneCount < FTHD_FRAME_BUFFERS) {
					dev->doneQueue[dev->doneTail] = (int32)idx;
					dev->doneTail = (dev->doneTail + 1) % FTHD_FRAME_BUFFERS;
					dev->doneCount++;
					wakeReader = true;
				}
			}
		}
		release_spinlock(&dev->frameQueueLock);
		restore_interrupts(state);

		if (wakeReader)
			release_sem_etc(dev->frameReadySem, 1, B_DO_NOT_RESCHEDULE);
	}
}


status_t
fthd_dma_dequeue_frame(FthdDevice* dev, facetimehd_frame* frame, bool kernelDst)
{
	if (frame == NULL || frame->data == NULL || frame->buffer_size == 0)
		return B_BAD_VALUE;

	bigtime_t timeout = frame->timeout > 0 ? frame->timeout : 2000000;
	status_t status = acquire_sem_etc(dev->frameReadySem, 1,
		B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT, timeout);
	if (status != B_OK)
		return status;

	/* Hold dev->lock so fthd_stop_streaming_locked() cannot free DMA areas
	 * while we copy from buf->virtAddr or requeue the buffer. */
	MutexLocker locker(dev->lock);
	if (!dev->streaming)
		return B_INTERRUPTED;

	int32 idx = -1;
	uint8* virtAddr = NULL;
	uint32 sequence = 0;
	bigtime_t timestamp = 0;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&dev->frameQueueLock);
	if (dev->doneCount > 0) {
		idx = dev->doneQueue[dev->doneHead];
		dev->doneHead = (dev->doneHead + 1) % FTHD_FRAME_BUFFERS;
		dev->doneCount--;
	}
	if (idx >= 0 && (uint32)idx < dev->bufferCount) {
		FthdFrameBuffer* buf = &dev->buffers[idx];
		if (buf->virtAddr != NULL && buf->state == FTHD_BUF_DONE) {
			virtAddr = buf->virtAddr;
			sequence = buf->sequence;
			timestamp = buf->timestamp;
		} else {
			idx = -1;
		}
	} else {
		idx = -1;
	}
	release_spinlock(&dev->frameQueueLock);
	restore_interrupts(state);

	if (idx < 0 || virtAddr == NULL)
		return B_ERROR;

	size_t copySize = dev->frameSize;
	if (copySize > frame->buffer_size)
		copySize = frame->buffer_size;

	status = B_OK;
	if (kernelDst) {
		memcpy(frame->data, virtAddr, copySize);
	} else {
		if (!fthd_is_user_range(frame->data, copySize))
			status = B_BAD_ADDRESS;
		else
			status = user_memcpy(frame->data, virtAddr, copySize);
	}

	state = disable_interrupts();
	acquire_spinlock(&dev->frameQueueLock);
	if ((uint32)idx < dev->bufferCount)
		dev->buffers[idx].state = FTHD_BUF_IDLE;
	release_spinlock(&dev->frameQueueLock);
	restore_interrupts(state);

	if (status != B_OK) {
		if (dev->streaming)
			fthd_dma_requeue_buffer(dev, (uint32)idx);
		return status;
	}

	frame->bytes_used = copySize;
	frame->sequence = sequence;
	frame->timestamp = timestamp;

	if (dev->streaming)
		fthd_dma_requeue_buffer(dev, (uint32)idx);

	return B_OK;
}
