/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * On-Screen KDL Live Linear Scanout Aperture descriptor & pure validation
 * helpers shared across venus_guestd, gpu_microvm, nvmm, and unit tests.
 *
 * Register offsets and primary-plane bit definitions follow the Intel(R)
 * Graphics Programmer's Reference Manuals (Gen4-Gen12 / Haswell, Broadwell,
 * Skylake-Tiger Lake Display Engine) and match intel_extreme.h conventions.
 */
#ifndef _RENKU_VENUS_KDL_SCANOUT_H_
#define _RENKU_VENUS_KDL_SCANOUT_H_

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_KDL_MAX_WIDTH		16384U
#define VENUS_KDL_MAX_HEIGHT		16384U
#define VENUS_KDL_MIN_DIM		64U
#define VENUS_KDL_MAX_STRIDE		65536U
#define VENUS_KDL_MAX_FB_BYTES		(128ULL * 1024ULL * 1024ULL)

/*
 * Intel IGD Display Plane register offsets relative to BAR0 + 0x70000:
 * - 0x180..0x188, 0x19c (DSPACNTR/DSPALINOFF/DSPASTRIDE/DSPASURF): Intel
 *   Gen4-7.5 / IVB-HSW PRM Vol 3 Part 2 Display Registers (DSPACNTR 70180h):
 *   6=BGRX 8:8:8:8, 0x0a (1010b)=BGRX 2:10:10:10 (0x08 is RGBX with R/B
 *   swapped); intel_extreme.h (INTEL_DISPLAY_A_*).
 * - 0x190 (PLANE_SIZE) & 0x1a4 (PLANE_OFFSET): HSW PRM Vol 2c (PRI_OFFSET),
 *   SKL-TGL PRM Vol 2c (PLANE_SIZE_1_A p.434, PLANE_OFFSET_1_A p.431).
 * - PLANE_CTL[27:24] (Gen9+ SKL PRM Vol 2c PLANE_CTL p.418): 0x02=RGB 2:10:10:10
 *   (30-bit), 0x04=RGB 8:8:8:8, 0x0e=RGB 5:6:5. DSPACNTR[29:26] (Gen4-8 PRM):
 *   4=RGB555, 5=RGB565, 6=BGRX8888, 0x0a=BGRX2101010.
 */
#define VENUS_IGD_DISP_PIPE_COUNT	4U	/* Pipes A..D (Gen12+ fits in 16 KiB) */
#define VENUS_IGD_DISP_PIPE_STRIDE	0x1000U
#define VENUS_IGD_DISP_PLANE_CTL	0x180U
#define VENUS_IGD_DISP_PLANE_LINOFF	0x184U	/* Gen4-7.0 DSPLINOFF */
#define VENUS_IGD_DISP_PLANE_STRIDE	0x188U
#define VENUS_IGD_DISP_PLANE_SIZE	0x190U	/* ((height - 1) << 16) | (width - 1) */
#define VENUS_IGD_DISP_PLANE_SURF	0x19cU
#define VENUS_IGD_DISP_PLANE_OFFSET	0x1a4U	/* HSW/BDW + Gen9+ PLANE_OFFSET */
#define VENUS_IGD_DISP_PLANE_SURFLIVE	0x1acU	/* Gen5+/Gen9+ latched surface */
#define VENUS_IGD_DISP_PLANE_ENABLE	(1U << 31)
#define VENUS_IGD_DISP_CTL_FMT_MASK_GEN4	(0x0fU << 26)
#define VENUS_IGD_DISP_CTL_FMT_RGB15_GEN4	(4U << 26)
#define VENUS_IGD_DISP_CTL_FMT_RGB16_GEN4	(5U << 26)
#define VENUS_IGD_DISP_CTL_FMT_RGB32_GEN4	(6U << 26)
#define VENUS_IGD_DISP_CTL_FMT_RGB30_GEN4	(0x0aU << 26)	/* BGRX 2:10:10:10 */
#define VENUS_IGD_DISP_CTL_FMT_MASK_GEN9	(0x0fU << 24)
#define VENUS_IGD_DISP_CTL_FMT_RGB16_GEN9	(0x0eU << 24)
#define VENUS_IGD_DISP_CTL_FMT_RGB32_GEN9	(0x04U << 24)
#define VENUS_IGD_DISP_CTL_FMT_RGB30_GEN9	(0x02U << 24)
#define VENUS_IGD_DISP_TILING_MASK	0x1c00U
#define VENUS_IGD_DISP_ROT_CCS_MASK	((1U << 15) | 0x3U)
#define VENUS_IGD_DISP_SURF_ADDR_MASK	0xfffff000U

struct venus_kdl_scanout_snapshot {
	uint32_t valid;
	uint32_t bar_index;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t depth;
	uint64_t bar_offset;
};
#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(struct venus_kdl_scanout_snapshot) == 32,
	"venus_kdl_scanout_snapshot size mismatch");
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) \
	&& __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct venus_kdl_scanout_snapshot) == 32,
	"venus_kdl_scanout_snapshot size mismatch");
#else
typedef char venus_kdl_scanout_snapshot_size_check[
	sizeof(struct venus_kdl_scanout_snapshot) == 32 ? 1 : -1];
#endif

/* Validate KDL framebuffer geometry and prefetchable PCI BAR aperture bounds. */
static inline bool
venus_kdl_validate_bar_fb(uint32_t bar_index, uint64_t bar_hpa,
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
	if (width < VENUS_KDL_MIN_DIM || width > VENUS_KDL_MAX_WIDTH
		|| height < VENUS_KDL_MIN_DIM || height > VENUS_KDL_MAX_HEIGHT) {
		return false;
	}
	if (depth != 15U && depth != 16U && depth != 24U && depth != 30U
		&& depth != 32U) {
		return false;
	}

	bpp = (depth + 7U) / 8U;
	min_stride = (uint64_t)width * (uint64_t)bpp;
	if ((uint64_t)stride < min_stride || stride > VENUS_KDL_MAX_STRIDE)
		return false;

	raw_bytes = (uint64_t)stride * (uint64_t)height;
	if (raw_bytes == 0 || raw_bytes > VENUS_KDL_MAX_FB_BYTES
		|| raw_bytes > UINT64_MAX - (page_size - 1ULL)) {
		return false;
	}
	map_size = (raw_bytes + (page_size - 1ULL)) & ~(page_size - 1ULL);
	if (map_size == 0 || map_size > VENUS_KDL_MAX_FB_BYTES)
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

static inline bool
venus_kdl_igd_ctl_matches_depth(uint32_t ctl, bool gen9_plus,
	uint32_t expected_depth)
{
	uint32_t fmt;

	if (expected_depth == 0U)
		return true;
	if (gen9_plus) {
		fmt = ctl & VENUS_IGD_DISP_CTL_FMT_MASK_GEN9;
		switch (expected_depth) {
			case 15U:
			case 16U:	return fmt == VENUS_IGD_DISP_CTL_FMT_RGB16_GEN9;
			case 24U:
			case 32U:	return fmt == VENUS_IGD_DISP_CTL_FMT_RGB32_GEN9;
			case 30U:	return fmt == VENUS_IGD_DISP_CTL_FMT_RGB30_GEN9;
			default:	return false;
		}
	}
	fmt = ctl & VENUS_IGD_DISP_CTL_FMT_MASK_GEN4;
	switch (expected_depth) {
		case 15U:	return fmt == VENUS_IGD_DISP_CTL_FMT_RGB15_GEN4;
		case 16U:	return fmt == VENUS_IGD_DISP_CTL_FMT_RGB16_GEN4;
		case 24U:
		case 32U:	return fmt == VENUS_IGD_DISP_CTL_FMT_RGB32_GEN4;
		case 30U:	return fmt == VENUS_IGD_DISP_CTL_FMT_RGB30_GEN4;
		default:	return false;
	}
}

static inline bool
venus_kdl_igd_check_pipe_fmt(const volatile uint32_t *disp_mmio, uint32_t pipe,
	uint32_t expected_stride, uint32_t expected_height,
	uint32_t expected_depth, uint64_t map_size, uint64_t gmadr_bar_size,
	uint64_t *out_bar_offset)
{
	const volatile uint32_t *reg;
	uint32_t ctl;
	uint32_t pstride;
	uint32_t psize;
	uint32_t poff;
	uint32_t linoff;
	uint32_t surflive;
	uint32_t surf_raw;
	bool gen4_8;
	bool gen9_plus;
	uint64_t extra_off;
	uint64_t y_off;
	uint64_t surf_off;

	if (pipe >= VENUS_IGD_DISP_PIPE_COUNT)
		return false;
	reg = disp_mmio + (pipe * VENUS_IGD_DISP_PIPE_STRIDE) / 4U;
	ctl = reg[VENUS_IGD_DISP_PLANE_CTL / 4U];
	if (ctl == UINT32_MAX || (ctl & VENUS_IGD_DISP_PLANE_ENABLE) == 0)
		return false;
	if ((ctl & (VENUS_IGD_DISP_TILING_MASK | VENUS_IGD_DISP_ROT_CCS_MASK)) != 0)
		return false;

	pstride = reg[VENUS_IGD_DISP_PLANE_STRIDE / 4U];
	gen4_8 = (pstride == expected_stride);
	gen9_plus = (!gen4_8
		&& (uint64_t)pstride * 64ULL == (uint64_t)expected_stride);
	if (!gen4_8 && !gen9_plus)
		return false;
	if (!venus_kdl_igd_ctl_matches_depth(ctl, gen9_plus, expected_depth))
		return false;

	psize = reg[VENUS_IGD_DISP_PLANE_SIZE / 4U];
	if (psize == UINT32_MAX)
		return false;
	/*
	 * Check 0x190 (PLANE_SIZE, SKL PRM Vol 2c p.434) only on Gen9+: gen4_8
	 * groups Gen4 and Haswell/Broadwell (where Pipes.cpp writes IMAGE_SIZE)
	 * with ILK/SNB/IVB (where Pipes.cpp leaves 0x190 unwritten at firmware
	 * defaults). With two equal-width displays and no preferred_pipe, scan
	 * checks pipes in index order.
	 */
	if (gen9_plus && psize != 0U && expected_height != 0U) {
		uint32_t plane_h = ((psize >> 16) & 0x1fffU) + 1U;
		if (plane_h != expected_height)
			return false;
	}

	/*
	 * Check both DSPLINOFF (0x184) and PLANE_OFFSET (0x1a4): Haswell/Broadwell
	 * use gen4_8 byte stride with 0x1a4 viewport offsets for dual-screen setups.
	 */
	extra_off = 0;
	poff = reg[VENUS_IGD_DISP_PLANE_OFFSET / 4U];
	if (gen4_8) {
		linoff = reg[VENUS_IGD_DISP_PLANE_LINOFF / 4U];
		if (linoff == UINT32_MAX || (linoff & 0xfffU) != 0)
			return false;
		extra_off = (uint64_t)linoff;
		if (poff != 0U && poff != UINT32_MAX) {
			if ((poff & 0xffffU) != 0U)
				return false;
			if ((poff >> 16) != 0U) {
				y_off = (uint64_t)(poff >> 16) * (uint64_t)expected_stride;
				if ((y_off & 0xfffU) != 0ULL
					|| y_off > UINT64_MAX - extra_off) {
					return false;
				}
				extra_off += y_off;
			}
		}
	} else if (poff != 0U) {
		return false;
	}

	surflive = reg[VENUS_IGD_DISP_PLANE_SURFLIVE / 4U];
	surf_raw = (surflive != 0U && surflive != UINT32_MAX)
		? surflive : reg[VENUS_IGD_DISP_PLANE_SURF / 4U];
	if (surf_raw == UINT32_MAX)
		return false;

	surf_off = (uint64_t)(surf_raw & VENUS_IGD_DISP_SURF_ADDR_MASK);
	if (surf_off > UINT64_MAX - extra_off)
		return false;
	surf_off += extra_off;

	if (surf_off <= gmadr_bar_size && map_size <= gmadr_bar_size - surf_off) {
		if (out_bar_offset != NULL)
			*out_bar_offset = surf_off;
		return true;
	}
	return false;
}

/* Legacy convenience wrappers pass expected_depth=0U (skip CTL format check). */
static inline bool
venus_kdl_igd_check_pipe(const volatile uint32_t *disp_mmio, uint32_t pipe,
	uint32_t expected_stride, uint64_t map_size, uint64_t gmadr_bar_size,
	uint64_t *out_bar_offset)
{
	return venus_kdl_igd_check_pipe_fmt(disp_mmio, pipe, expected_stride,
		0U, 0U, map_size, gmadr_bar_size, out_bar_offset);
}

static inline bool
venus_kdl_igd_probe_linear_plane_pipe_fmt(const volatile uint32_t *disp_mmio,
	int preferred_pipe, uint32_t expected_stride, uint32_t expected_height,
	uint32_t expected_depth, uint64_t gmadr_bar_size, uint64_t *out_bar_offset)
{
	uint64_t raw_bytes;
	uint64_t map_size;
	uint32_t pipe;

	if (disp_mmio == NULL || expected_stride == 0 || expected_height == 0
		|| gmadr_bar_size == 0) {
		return false;
	}
	raw_bytes = (uint64_t)expected_stride * (uint64_t)expected_height;
	if (raw_bytes == 0 || raw_bytes > VENUS_KDL_MAX_FB_BYTES
		|| raw_bytes > UINT64_MAX - 4095ULL) {
		return false;
	}
	map_size = (raw_bytes + 4095ULL) & ~4095ULL;
	if (map_size == 0 || map_size > gmadr_bar_size)
		return false;

	if (preferred_pipe >= 0 && (uint32_t)preferred_pipe < VENUS_IGD_DISP_PIPE_COUNT) {
		if (venus_kdl_igd_check_pipe_fmt(disp_mmio, (uint32_t)preferred_pipe,
			expected_stride, expected_height, expected_depth, map_size,
			gmadr_bar_size, out_bar_offset)) {
			return true;
		}
	}
	for (pipe = 0; pipe < VENUS_IGD_DISP_PIPE_COUNT; pipe++) {
		if (preferred_pipe >= 0 && pipe == (uint32_t)preferred_pipe)
			continue;
		if (venus_kdl_igd_check_pipe_fmt(disp_mmio, pipe, expected_stride,
			expected_height, expected_depth, map_size, gmadr_bar_size,
			out_bar_offset)) {
			return true;
		}
	}
	return false;
}

/* Legacy wrapper passing expected_depth=0U (skips CTL pixel-format check). */
static inline bool
venus_kdl_igd_probe_linear_plane_pipe(const volatile uint32_t *disp_mmio,
	int preferred_pipe, uint32_t expected_stride, uint32_t expected_height,
	uint64_t gmadr_bar_size, uint64_t *out_bar_offset)
{
	return venus_kdl_igd_probe_linear_plane_pipe_fmt(disp_mmio,
		preferred_pipe, expected_stride, expected_height, 0U,
		gmadr_bar_size, out_bar_offset);
}

/* Legacy wrapper passing expected_depth=0U (skips CTL pixel-format check). */
static inline bool
venus_kdl_igd_probe_linear_plane(const volatile uint32_t *disp_mmio,
	uint32_t expected_stride, uint32_t expected_height,
	uint64_t gmadr_bar_size, uint64_t *out_bar_offset)
{
	return venus_kdl_igd_probe_linear_plane_pipe_fmt(disp_mmio, -1,
		expected_stride, expected_height, 0U, gmadr_bar_size,
		out_bar_offset);
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_KDL_SCANOUT_H_ */
