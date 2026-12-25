/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Writing of HEIC images, with the HEVC encoder of src/libs/hevc.
 */
#ifndef HEIC_ENCODER_H
#define HEIC_ENCODER_H

#include <SupportDefs.h>

#include <vector>


class BPositionIO;


// Codes rows of B_RGBA32 pixels (B, G, R, A in memory) as a HEIC file at a
// quality from 1 to 100: one 4:2:0 picture, or a grid of 512x512 tiles when
// it is too large for one, and an alpha plane when any pixel is not opaque.
// hasAlpha false takes every pixel as opaque. allCores codes the rows of a
// picture on every processor at once, for a file slightly larger.
status_t encode_heic(const uint8* bits, uint32 width, uint32 height,
	size_t rowBytes, bool hasAlpha, int quality, bool allCores,
	std::vector<uint8>& file);

// Codes a translator bitmap stream (B_RGB32, B_RGBA32, B_RGB24, B_GRAY8 or
// their big endian forms) with encode_heic. Any other stream gives
// B_NO_TRANSLATOR, a bad header B_ERROR; nothing is thrown.
status_t encode_bitmap(BPositionIO* source, int quality, bool allCores,
	std::vector<uint8>& file);


#endif	// HEIC_ENCODER_H
