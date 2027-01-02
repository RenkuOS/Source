/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure validation helper for NVMM PCI passthrough display KDL linear
 * framebuffer BAR descriptors.
 */
#ifndef _NVMM_KDL_FB_H_
#define _NVMM_KDL_FB_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMM_KDL_FB_MIN_DIM		64U
#define NVMM_KDL_FB_MAX_WIDTH	16384U
#define NVMM_KDL_FB_MAX_HEIGHT	16384U
#define NVMM_KDL_FB_MAX_STRIDE	65536U
#define NVMM_KDL_FB_MAX_BYTES	(128ULL * 1024ULL * 1024ULL)

static inline bool
nvmm_pt_validate_kdl_bar_fb(uint32_t bar_index, uint64_t bar_hpa,
	uint64_t bar_size, bool bar_is_io, bool bar_is_prefetch,
	uint64_t bar_offset, uint32_t width, uint32_t height, uint32_t stride,
	uint32_t depth, uint64_t page_size, uint64_t *out_map_size)
{
	uint32_t bpp;
	uint64_t min_stride;
	uint64_t raw_bytes;
	uint64_t map_size;

	if (bar_index >= 6U || bar_is_io || !bar_is_prefetch
		|| bar_hpa == 0 || bar_size == 0) {
		return false;
	}
	if (page_size == 0 || (page_size & (page_size - 1ULL)) != 0)
		return false;
	if ((bar_hpa & (page_size - 1ULL)) != 0
		|| (bar_offset & (page_size - 1ULL)) != 0) {
		return false;
	}
	if (width < NVMM_KDL_FB_MIN_DIM || width > NVMM_KDL_FB_MAX_WIDTH
		|| height < NVMM_KDL_FB_MIN_DIM || height > NVMM_KDL_FB_MAX_HEIGHT) {
		return false;
	}
	if (depth != 15U && depth != 16U && depth != 24U && depth != 30U
		&& depth != 32U) {
		return false;
	}

	bpp = (depth + 7U) / 8U;
	min_stride = (uint64_t)width * (uint64_t)bpp;
	if ((uint64_t)stride < min_stride || stride > NVMM_KDL_FB_MAX_STRIDE)
		return false;

	raw_bytes = (uint64_t)stride * (uint64_t)height;
	if (raw_bytes == 0 || raw_bytes > NVMM_KDL_FB_MAX_BYTES
		|| raw_bytes > UINT64_MAX - (page_size - 1ULL)) {
		return false;
	}
	map_size = (raw_bytes + (page_size - 1ULL)) & ~(page_size - 1ULL);
	if (map_size == 0 || map_size > NVMM_KDL_FB_MAX_BYTES)
		return false;
	if (bar_offset > bar_size || map_size > bar_size - bar_offset
		|| bar_hpa > UINT64_MAX - bar_offset
		|| bar_hpa + bar_offset > UINT64_MAX - map_size) {
		return false;
	}
	if (out_map_size != NULL)
		*out_map_size = map_size;
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* _NVMM_KDL_FB_H_ */
