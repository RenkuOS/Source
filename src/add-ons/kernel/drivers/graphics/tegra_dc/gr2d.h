/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef TEGRA_DC_GR2D_H
#define TEGRA_DC_GR2D_H


#include <Accelerant.h>

#include "tegra_dc_info.h"


status_t gr2d_allocate_back_buffer(uint32 height, uint32 bytesPerRow,
	area_id& _clone);
status_t gr2d_present(phys_addr_t frameBuffer, uint32 width, uint32 height,
	uint32 bytesPerRow, const fill_rect_params* rects, uint32 count);
void gr2d_uninit();


#endif	// TEGRA_DC_GR2D_H
