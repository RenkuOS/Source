/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _FACETIMEHD_PRIV_H
#define _FACETIMEHD_PRIV_H


#include <stddef.h>
#include <stdint.h>

#include "facetimehd_regs.h"


#define FTHD_MAX_ALLOC_BLOCKS	256
#define FTHD_FRAME_BUFFERS		4
#define FTHD_MAX_CHANNELS		32


/* Pure, host-testable range allocator for S2 DDR memory and S2 IOMMU slots */
struct FthdAllocBlock {
	uint32_t	start;
	uint32_t	size;
	bool		used;
};

class FthdRangeAllocator {
public:
				FthdRangeAllocator();

	void		Init(uint32_t totalSize, uint32_t minAlign);
	bool		Alloc(uint32_t size, uint32_t* outStart);
	bool		Free(uint32_t start);
	uint32_t	UsedBytes() const;

private:
	void		_Coalesce();

	FthdAllocBlock	fBlocks[FTHD_MAX_ALLOC_BLOCKS];
	uint32_t		fCount;
	uint32_t		fTotalSize;
	uint32_t		fMinAlign;
};


/* Pure helper functions (shared with unit tests) */
const char*	fthd_select_calibration_file(uint16_t sensorId0,
				uint16_t sensorId1, bool isMacBookAir);
void		fthd_compute_crop(uint32_t sensorWidth, uint32_t sensorHeight,
				uint32_t outWidth, uint32_t outHeight, uint32_t* outX,
				uint32_t* outY, uint32_t* outCropWidth,
				uint32_t* outCropHeight);
void		fthd_clamp_format(uint32_t sensorWidth, uint32_t sensorHeight,
				uint32_t* width, uint32_t* height, uint32_t* bytesPerLine,
				uint32_t* frameSize);
uint32_t	fthd_ae_min_fps(uint32_t targetFpsQ8, bool autoPriority);
uint32_t	fthd_iommu_map_entry_count(uint32_t pageCount);
uint32_t	fthd_iommu_isp_address(uint32_t slot);
bool		fthd_iommu_phys_to_pfn(uint64_t physAddr, uint32_t* outPfn);
bool		fthd_channel_ring_valid(size_t s2MemSize, uint32_t offset,
				uint32_t size);
bool		fthd_acpi_is_cmpe_path(const char* path);
int32_t		fthd_clamp_control_value(int32_t value);
uint32_t	fthd_clamp_fps(uint32_t fps);


#ifdef _KERNEL_MODE

#include <KernelExport.h>
#include <PCI.h>
#include <bus/PCI.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <condition_variable.h>
#include <facetimehd.h>


static inline bool
fthd_is_user_range(const void* ptr, size_t size)
{
	if (ptr == NULL || size == 0)
		return false;
	addr_t start = (addr_t)ptr;
	if (start + size - 1 < start)
		return false;
	return IS_USER_ADDRESS(start) && IS_USER_ADDRESS(start + size - 1);
}


#define FTHD_DRIVER_NAME		"facetimehd"
#define FTHD_TRACE(x...)		dprintf(FTHD_DRIVER_NAME ": " x)
#define FTHD_ERROR(x...)		dprintf(FTHD_DRIVER_NAME ": error: " x)


struct FthdChannel {
	char		name[64];
	uint32		type;
	uint32		source;
	uint32		size;
	uint32		offset;
	uint32		ringIdx;
	spinlock	lock;
	sem_id		readySem;
};


enum FthdBufferState {
	FTHD_BUF_FREE = 0,
	FTHD_BUF_IDLE,
	FTHD_BUF_HW_QUEUED,
	FTHD_BUF_DONE,
};


struct FthdFrameBuffer {
	FthdBufferState		state;
	area_id				area;
	uint8*				virtAddr;
	size_t				allocSize;
	uint32				iommuSlot;
	uint32				iommuPages;
	uint32				descOffset;		/* Offset in S2 MEM for 0x180 desc */
	fthd_dma_desc_list	descList;
	uint32				sequence;
	bigtime_t			timestamp;
};


struct FthdDevice {
	device_node*			node;
	pci_device_module_info*	pci;
	pci_device*				pciDevice;
	pci_info				pciInfo;

	/* Mapped PCI BARs */
	area_id					s2IoArea;
	volatile uint8*			s2Io;
	size_t					s2IoSize;

	area_id					s2MemArea;
	volatile uint8*			s2Mem;
	size_t					s2MemSize;

	area_id					ispIoArea;
	volatile uint8*			ispIo;
	size_t					ispIoSize;

	/* Interrupts */
	uint32					irq;
	bool					msiEnabled;
	bool					irqInstalled;
	int32					irqEnabled;
	spinlock				ioLock;
	mutex					irqWorkerLock;
	sem_id					irqWorkSem;
	thread_id				irqWorkerThread;
	volatile bool			stopWorker;

	/* Hardware / firmware state */
	mutex					lock;
	mutex					cmdLock;
	int32					openCount;
	void*					streamOwner;
	bool					hwInitialized;
	bool					fwLoaded;
	bool					streaming;
	uint32					ddrModel;
	uint32					ddrSpeed;

	/* S2 MEM & IOMMU allocators */
	mutex					allocLock;
	FthdRangeAllocator		memAlloc;
	FthdRangeAllocator		iommuAlloc;
	uint32					fwMemOffset;
	uint32					setFileOffset;
	bool					hasSetFile;
	uint32					fwQueueOffset;
	uint32					fwHeapOffset;
	uint32					fwArgsOffset;

	/* ISP IPC channels */
	uint32					numChannels;
	FthdChannel*			channels[FTHD_MAX_CHANNELS];
	FthdChannel*			chanTerminal;
	FthdChannel*			chanDebug;
	FthdChannel*			chanSharedMalloc;
	FthdChannel*			chanIo;
	FthdChannel*			chanBufH2T;
	FthdChannel*			chanBufT2H;
	FthdChannel*			chanIoT2H;

	/* Sensor & active format */
	uint16					sensorId0;
	uint16					sensorId1;
	uint32					sensorCount;
	uint32					sensorWidth;
	uint32					sensorHeight;
	uint32					activeWidth;
	uint32					activeHeight;
	uint32					bytesPerLine;
	uint32					frameSize;
	uint32					frameRateQ8;

	/* Image controls */
	int32					brightness;
	int32					contrast;
	int32					saturation;
	int32					hue;
	int32					autoWhiteBalance;
	int32					exposureAutoPriority;

	/* Streaming frame buffers & completed queue */
	FthdFrameBuffer			buffers[FTHD_FRAME_BUFFERS];
	uint32					bufferCount;
	spinlock				frameQueueLock;
	int32					doneQueue[FTHD_FRAME_BUFFERS];
	uint32					doneHead;
	uint32					doneTail;
	uint32					doneCount;
	sem_id					frameReadySem;
	uint32					frameSequence;
};


/* Inline MMIO accessors */
static inline uint32
fthd_s2_read(FthdDevice* dev, uint32 reg)
{
	return *(volatile uint32*)(dev->s2Io + reg);
}


static inline void
fthd_s2_write(FthdDevice* dev, uint32 reg, uint32 val)
{
	*(volatile uint32*)(dev->s2Io + reg) = val;
}


static inline uint32
fthd_isp_read(FthdDevice* dev, uint32 reg)
{
	return *(volatile uint32*)(dev->ispIo + reg);
}


static inline void
fthd_isp_write(FthdDevice* dev, uint32 reg, uint32 val)
{
	*(volatile uint32*)(dev->ispIo + reg) = val;
}


static inline bool
fthd_mem_range_valid(FthdDevice* dev, uint32 offset, size_t len)
{
	return offset <= dev->s2MemSize && len <= dev->s2MemSize - offset;
}


static inline uint32
fthd_mem_read(FthdDevice* dev, uint32 offset)
{
	return *(volatile uint32*)(dev->s2Mem + offset);
}


static inline void
fthd_mem_write(FthdDevice* dev, uint32 offset, uint32 val)
{
	*(volatile uint32*)(dev->s2Mem + offset) = val;
}


static inline void
fthd_mem_copy_to(FthdDevice* dev, uint32 offset, const void* src, size_t len)
{
	const uint8* s = (const uint8*)src;
	volatile uint8* d = dev->s2Mem + offset;
	while (len >= 4 && (((uintptr_t)d & 3) == 0)) {
		uint32 v;
		memcpy(&v, s, 4);
		*(volatile uint32*)d = v;
		s += 4;
		d += 4;
		len -= 4;
	}
	while (len-- > 0)
		*d++ = *s++;
}


static inline void
fthd_mem_copy_from(FthdDevice* dev, void* dst, uint32 offset, size_t len)
{
	uint8* d = (uint8*)dst;
	volatile uint8* s = dev->s2Mem + offset;
	while (len >= 4 && (((uintptr_t)s & 3) == 0)) {
		uint32 v = *(volatile uint32*)s;
		memcpy(d, &v, 4);
		s += 4;
		d += 4;
		len -= 4;
	}
	while (len-- > 0)
		*d++ = *s++;
}


static inline void
fthd_wmb()
{
#if defined(__x86_64__) || defined(__i386__)
	__asm__ __volatile__("sfence" ::: "memory");
#else
	__sync_synchronize();
#endif
}


/* facetimehd_hw.cpp */
status_t	fthd_hw_init(FthdDevice* dev);
void		fthd_hw_deinit(FthdDevice* dev);
void		fthd_hw_irq_enable(FthdDevice* dev);
void		fthd_hw_irq_disable(FthdDevice* dev);
void		fthd_hw_disable_aspm(FthdDevice* dev);

/* facetimehd_isp.cpp */
status_t	fthd_isp_boot(FthdDevice* dev);
void		fthd_isp_powerdown(FthdDevice* dev);
void		fthd_isp_uninit(FthdDevice* dev);
status_t	fthd_isp_firmware_start(FthdDevice* dev);
status_t	fthd_isp_start_channel(FthdDevice* dev);
status_t	fthd_isp_stop_channel(FthdDevice* dev);
status_t	fthd_isp_set_control(FthdDevice* dev, uint32 id, int32 value);
status_t	fthd_isp_apply_controls(FthdDevice* dev);
status_t	fthd_ring_send(FthdDevice* dev, FthdChannel* chan,
				uint32 dataOffset, uint32 reqSize, uint32 respSize,
				uint32* outEntry);
uint32		fthd_ring_receive(FthdDevice* dev, FthdChannel* chan);
status_t	fthd_ring_wait(FthdDevice* dev, FthdChannel* chan, uint32 entry,
				bigtime_t timeoutUs);
int32		fthd_irq_handler(void* data);
int32		fthd_irq_worker(void* data);

/* facetimehd_dma.cpp */
void		fthd_iommu_clear_all(FthdDevice* dev);
status_t	fthd_dma_alloc_buffers(FthdDevice* dev);
void		fthd_dma_free_buffers(FthdDevice* dev);
status_t	fthd_dma_queue_all_buffers(FthdDevice* dev);
status_t	fthd_dma_requeue_buffer(FthdDevice* dev, uint32 index);
void		fthd_dma_handle_t2h(FthdDevice* dev, uint32 descOffset);
status_t	fthd_dma_dequeue_frame(FthdDevice* dev, facetimehd_frame* frame,
				bool kernelDst);


#endif /* _KERNEL_MODE */
#endif /* _FACETIMEHD_PRIV_H */
