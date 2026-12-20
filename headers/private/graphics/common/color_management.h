/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _COLOR_MANAGEMENT_H
#define _COLOR_MANAGEMENT_H


#ifndef __cplusplus
#	include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>


/* Maximum gamma LUT entries accepted from clients (16K entries = 96 KiB). */
#define RENKU_COLOR_MAX_GAMMA_ENTRIES	16384U

/* Supported HDR transfer function values (matches accelerant_hdr_metadata). */
#define RENKU_HDR_TRANSFER_SDR			0U
#define RENKU_HDR_TRANSFER_PQ			1U
#define RENKU_HDR_TRANSFER_HLG			2U


/*!	Validates arguments to B_ACCELERANT_SET_GAMMA_LUT.
	\a entries == 0 restores the identity ramp (pointers may be NULL).
	Otherwise all three channel pointers must be non-NULL and \a entries must
	not exceed RENKU_COLOR_MAX_GAMMA_ENTRIES.
*/
static inline bool
color_gamma_lut_args_valid(const uint16_t* red, const uint16_t* green,
	const uint16_t* blue, uint32_t entries)
{
	if (entries == 0)
		return true;
	if (entries > RENKU_COLOR_MAX_GAMMA_ENTRIES)
		return false;
	return red != NULL && green != NULL && blue != NULL;
}


/*!	Packs a 16-bit-per-channel gamma LUT entry (0..65535) into a rounded 8-bit
	0x00RRGGBB hardware palette word.
*/
static inline uint32_t
color_pack_lut_entry_rgb8(uint16_t r, uint16_t g, uint16_t b)
{
	uint32_t r8 = ((uint32_t)r * 255U + 32767U) / 65535U;
	uint32_t g8 = ((uint32_t)g * 255U + 32767U) / 65535U;
	uint32_t b8 = ((uint32_t)b * 255U + 32767U) / 65535U;
	return (r8 << 16) | (g8 << 8) | b8;
}


/*!	Fills a 256-entry 0x00RRGGBB hardware palette buffer.
	When \a entries == 0, fills the 8-bit identity ramp (0x000000 .. 0xffffff).
	When \a entries == 256, converts each 16-bit channel with rounding.
	Returns false for any other entry count or NULL pointers when entries > 0.
*/
static inline bool
color_build_palette_256(const uint16_t* red, const uint16_t* green,
	const uint16_t* blue, uint32_t entries, uint32_t outPalette[256])
{
	if (outPalette == NULL)
		return false;

	if (entries == 0) {
		for (uint32_t i = 0; i < 256; i++)
			outPalette[i] = (i << 16) | (i << 8) | i;
		return true;
	}

	if (entries != 256 || red == NULL || green == NULL || blue == NULL)
		return false;

	for (uint32_t i = 0; i < 256; i++)
		outPalette[i] = color_pack_lut_entry_rgb8(red[i], green[i], blue[i]);
	return true;
}


/*!	Validates a 3x3 colour transform matrix. NULL is valid (restores identity).
	Non-NULL matrices must contain only finite numbers (no NaN or Inf).
*/
static inline bool
color_transform_matrix_valid(const float* matrix)
{
	if (matrix == NULL)
		return true;

	for (size_t i = 0; i < 9; i++) {
		float v = matrix[i];
		if (!(v == v && (v - v) == 0.0f))
			return false;
	}
	return true;
}


/*!	Validates HDR metadata struct size and transfer function enum. */
static inline bool
color_hdr_metadata_valid(uint32_t structSize, size_t minSize,
	uint32_t transferFunction)
{
	if ((size_t)structSize < minSize)
		return false;
	return transferFunction <= RENKU_HDR_TRANSFER_HLG;
}


#endif	// _COLOR_MANAGEMENT_H
