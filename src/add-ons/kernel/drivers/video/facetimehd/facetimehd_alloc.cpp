/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "facetimehd_priv.h"

#include <string.h>

#ifndef _KERNEL_MODE
#include <facetimehd.h>
#endif


FthdRangeAllocator::FthdRangeAllocator()
	:
	fCount(0),
	fTotalSize(0),
	fMinAlign(1)
{
	memset(fBlocks, 0, sizeof(fBlocks));
}


void
FthdRangeAllocator::Init(uint32_t totalSize, uint32_t minAlign)
{
	memset(fBlocks, 0, sizeof(fBlocks));
	fTotalSize = totalSize;
	fMinAlign = minAlign > 0 ? minAlign : 1;
	if (totalSize > 0) {
		fBlocks[0].start = 0;
		fBlocks[0].size = totalSize;
		fBlocks[0].used = false;
		fCount = 1;
	} else {
		fCount = 0;
	}
}


bool
FthdRangeAllocator::Alloc(uint32_t size, uint32_t* outStart)
{
	if (size == 0 || outStart == NULL)
		return false;
	if (size > 0xffffffffu - (fMinAlign - 1))
		return false;

	uint32_t aligned = ((size + fMinAlign - 1) / fMinAlign) * fMinAlign;
	if (aligned < size)
		return false;

	for (uint32_t i = 0; i < fCount; i++) {
		if (fBlocks[i].used || fBlocks[i].size < aligned)
			continue;

		*outStart = fBlocks[i].start;
		if (fBlocks[i].size == aligned) {
			fBlocks[i].used = true;
			return true;
		}

		if (fCount >= FTHD_MAX_ALLOC_BLOCKS)
			return false;

		/* Split block into [allocated | remainder] */
		for (uint32_t j = fCount; j > i + 1; j--)
			fBlocks[j] = fBlocks[j - 1];

		fBlocks[i + 1].start = fBlocks[i].start + aligned;
		fBlocks[i + 1].size = fBlocks[i].size - aligned;
		fBlocks[i + 1].used = false;

		fBlocks[i].size = aligned;
		fBlocks[i].used = true;
		fCount++;
		return true;
	}

	return false;
}


bool
FthdRangeAllocator::Free(uint32_t start)
{
	for (uint32_t i = 0; i < fCount; i++) {
		if (fBlocks[i].used && fBlocks[i].start == start) {
			fBlocks[i].used = false;
			_Coalesce();
			return true;
		}
	}
	return false;
}


uint32_t
FthdRangeAllocator::UsedBytes() const
{
	uint32_t total = 0;
	for (uint32_t i = 0; i < fCount; i++) {
		if (fBlocks[i].used)
			total += fBlocks[i].size;
	}
	return total;
}


void
FthdRangeAllocator::_Coalesce()
{
	uint32_t i = 0;
	while (i + 1 < fCount) {
		if (!fBlocks[i].used && !fBlocks[i + 1].used) {
			fBlocks[i].size += fBlocks[i + 1].size;
			for (uint32_t j = i + 1; j + 1 < fCount; j++)
				fBlocks[j] = fBlocks[j + 1];
			fCount--;
		} else {
			i++;
		}
	}
}


const char*
fthd_select_calibration_file(uint16_t sensorId0, uint16_t sensorId1,
	bool isMacBookAir)
{
	switch (sensorId1) {
		case 0x0164:
			return "8221_01XX.dat";
		case 0x0190:
			return "1222_01XX.dat";
		case 0x0248:
			return ((sensorId0 >> 4) == 5)
				? "1575_01XX.dat" : "1571_01XX.dat";
		case 0x8830:
			return "9112_01XX.dat";
		case 0x9770:
			if (isMacBookAir)
				return "1771_01XX.dat";
			return (sensorId0 == 4) ? "1874_01XX.dat" : "1871_01XX.dat";
		case 0x9774:
			if (sensorId0 == 4)
				return "1674_01XX.dat";
			if (sensorId0 == 5)
				return "1675_01XX.dat";
			return "1671_01XX.dat";
		default:
			return NULL;
	}
}


void
fthd_compute_crop(uint32_t sensorWidth, uint32_t sensorHeight,
	uint32_t outWidth, uint32_t outHeight, uint32_t* outX, uint32_t* outY,
	uint32_t* outCropWidth, uint32_t* outCropHeight)
{
	uint32_t sw = sensorWidth > 0 ? sensorWidth : outWidth;
	uint32_t sh = sensorHeight > 0 ? sensorHeight : outHeight;
	uint32_t cw, ch;

	if (outWidth == 0 || outHeight == 0) {
		cw = sw;
		ch = sh;
	} else if ((uint64_t)outWidth * sh >= (uint64_t)sw * outHeight) {
		cw = sw;
		ch = (uint32_t)((uint64_t)sw * outHeight / outWidth);
	} else {
		ch = sh;
		cw = (uint32_t)((uint64_t)sh * outWidth / outHeight);
	}

	if (cw > sw)
		cw = sw;
	if (ch > sh)
		ch = sh;

	/* Keep crop width even so x and width cannot both be odd */
	cw &= ~1u;
	if (cw == 0 && sw >= 2)
		cw = 2;

	*outCropWidth = cw;
	*outCropHeight = ch;
	*outX = (sw - cw) / 2;
	*outY = (sh - ch) / 2;
}


void
fthd_clamp_format(uint32_t sensorWidth, uint32_t sensorHeight,
	uint32_t* width, uint32_t* height, uint32_t* bytesPerLine,
	uint32_t* frameSize)
{
	uint32_t maxW = sensorWidth > 0 ? sensorWidth : FACETIMEHD_DEFAULT_WIDTH;
	uint32_t maxH = sensorHeight > 0 ? sensorHeight : FACETIMEHD_DEFAULT_HEIGHT;

	uint32_t w = *width;
	uint32_t h = *height;

	if (w < FACETIMEHD_MIN_WIDTH)
		w = FACETIMEHD_MIN_WIDTH;
	if (w > maxW)
		w = maxW;
	if (h < FACETIMEHD_MIN_HEIGHT)
		h = FACETIMEHD_MIN_HEIGHT;
	if (h > maxH)
		h = maxH;

	/* Align width down to multiple of 8 (ISP scaler requirement) */
	w &= ~7u;
	if (w < FACETIMEHD_MIN_WIDTH)
		w = FACETIMEHD_MIN_WIDTH;

	*width = w;
	*height = h;
	*bytesPerLine = w * 2;
	*frameSize = w * 2 * h;
}


uint32_t
fthd_ae_min_fps(uint32_t targetFpsQ8, bool autoPriority)
{
	if (autoPriority && targetFpsQ8 > FTHD_AE_FPS_MIN)
		return FTHD_AE_FPS_MIN;
	return targetFpsQ8;
}


uint32_t
fthd_iommu_map_entry_count(uint32_t pageCount)
{
	if (pageCount == 0 || pageCount > S2_IOMMU_PAGE_COUNT)
		return 0;
	/* get_memory_map() requires one extra entry for the {0, 0} terminator. */
	return pageCount + 1;
}


uint32_t
fthd_iommu_isp_address(uint32_t slot)
{
	return (slot << 12) | S2_IOMMU_ISP_ADDR_BASE;
}


bool
fthd_iommu_phys_to_pfn(uint64_t physAddr, uint32_t* outPfn)
{
	uint64_t pfn = physAddr >> 12;
	if (pfn > 0xffffffffULL)
		return false;
	if (outPfn != NULL)
		*outPfn = (uint32_t)pfn;
	return true;
}


bool
fthd_channel_ring_valid(size_t s2MemSize, uint32_t offset, uint32_t size)
{
	if (size == 0 || (offset & 3u) != 0)
		return false;
	if (size > 0xffffffffu / FTHD_RING_ENTRY_SIZE)
		return false;
	uint32_t byteSize = size * FTHD_RING_ENTRY_SIZE;
	if (offset > 0xffffffffu - byteSize)
		return false;
	if ((size_t)offset > s2MemSize)
		return false;
	return (size_t)byteSize <= s2MemSize - (size_t)offset;
}


bool
fthd_acpi_is_cmpe_path(const char* path)
{
	if (path == NULL)
		return false;
	size_t len = strlen(path);
	if (len < 4 || strcmp(path + len - 4, "CMPE") != 0)
		return false;
	return len == 4 || path[len - 5] == '.' || path[len - 5] == '\\';
}


int32_t
fthd_clamp_control_value(int32_t value)
{
	if (value < 0)
		return 0;
	if (value > 255)
		return 255;
	return value;
}


uint32_t
fthd_clamp_fps(uint32_t fps)
{
	if (fps < 2)
		return 2;
	if (fps > 30)
		return 30;
	return fps;
}
