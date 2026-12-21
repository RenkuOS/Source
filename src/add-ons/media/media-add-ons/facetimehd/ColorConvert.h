/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _FACETIMEHD_COLOR_CONVERT_H
#define _FACETIMEHD_COLOR_CONVERT_H


#include <stddef.h>
#include <stdint.h>


/* Convert packed YUYV (Y0 U Y1 V) to little-endian B_RGB32 (B G R 255) using BT.601 */
void	fthd_yuyv_to_rgb32(uint8_t* dst, const uint8_t* src, size_t srcLength,
			uint32_t width, uint32_t height);


#endif /* _FACETIMEHD_COLOR_CONVERT_H */
