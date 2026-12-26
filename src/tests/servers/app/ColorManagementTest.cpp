/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

/*
 * Host unit test for accelerant colour management validation and LUT packing.
 * Build and run on Linux from the top of the tree:
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -Werror \
 *     -Iheaders/private/graphics/common \
 *     src/tests/servers/app/ColorManagementTest.cpp \
 *     -o /tmp/ColorManagementTest && /tmp/ColorManagementTest
 */


#include "color_management.h"

#include <limits>
#include <stdio.h>
#include <string.h>


static int sFailures = 0;
static int sChecks = 0;


#define CHECK(cond) \
	do { \
		sChecks++; \
		if (!(cond)) { \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
				#cond); \
			sFailures++; \
		} \
	} while (false)


static void
TestGammaLutArgsValidation()
{
	uint16_t r[4] = { 0, 1, 2, 3 };
	uint16_t g[4] = { 0, 1, 2, 3 };
	uint16_t b[4] = { 0, 1, 2, 3 };

	// entries == 0 resets to identity; NULL pointers are allowed.
	CHECK(color_gamma_lut_args_valid(NULL, NULL, NULL, 0));
	CHECK(color_gamma_lut_args_valid(r, g, b, 0));

	// Valid non-empty LUT.
	CHECK(color_gamma_lut_args_valid(r, g, b, 4));
	CHECK(color_gamma_lut_args_valid(r, g, b, RENKU_COLOR_MAX_GAMMA_ENTRIES));

	// Missing channels or absurdly huge counts are rejected.
	CHECK(!color_gamma_lut_args_valid(NULL, g, b, 4));
	CHECK(!color_gamma_lut_args_valid(r, NULL, b, 4));
	CHECK(!color_gamma_lut_args_valid(r, g, NULL, 4));
	CHECK(!color_gamma_lut_args_valid(r, g, b,
		RENKU_COLOR_MAX_GAMMA_ENTRIES + 1));
}


static void
TestPackRgb8Rounding()
{
	CHECK(color_pack_lut_entry_rgb8(0, 0, 0) == 0x000000U);
	CHECK(color_pack_lut_entry_rgb8(65535, 65535, 65535) == 0x00ffffffU);
	// 0x8000 (32768) -> rounded to 128 (0x80), 0x8080 -> 128, 0xff00 -> 255.
	CHECK(color_pack_lut_entry_rgb8(0x8080, 0x4040, 0x2020) == 0x00804020U);
	// Near-max value 65408 (0xff80) rounds to 255 without overflowing to 256.
	CHECK(color_pack_lut_entry_rgb8(65408, 65535, 128) == 0x00ffff00U);
	// 129 rounds up to 1 (129 * 255 + 32767 = 65662 / 65535 = 1).
	CHECK(color_pack_lut_entry_rgb8(129, 0, 0) == 0x00010000U);
}


static void
TestBuildPalette256()
{
	uint32_t pal[256];
	memset(pal, 0x55, sizeof(pal));

	// Identity reset (entries == 0).
	CHECK(color_build_palette_256(NULL, NULL, NULL, 0, pal));
	CHECK(pal[0] == 0x000000U);
	CHECK(pal[128] == 0x00808080U);
	CHECK(pal[255] == 0x00ffffffU);

	// Custom 256-entry warm Night Shift ramp (reduced blue channel).
	uint16_t r[256], g[256], b[256];
	for (uint32_t i = 0; i < 256; i++) {
		r[i] = (uint16_t)(i * 257U);
		g[i] = (uint16_t)((i * 257U * 9U) / 10U);
		b[i] = (uint16_t)((i * 257U * 7U) / 10U);
	}
	// 255 * 257 * 9 / 10 = 58981 (229.498 * 257 -> 229); 45874 -> 178.
	CHECK(color_build_palette_256(r, g, b, 256, pal));
	CHECK(pal[0] == 0x000000U);
	CHECK(((pal[255] >> 16) & 0xffU) == 255U);
	CHECK(((pal[255] >> 8) & 0xffU) == 229U);
	CHECK((pal[255] & 0xffU) == 178U);

	// Unsupported sizes or NULL output rejected.
	CHECK(!color_build_palette_256(r, g, b, 128, pal));
	CHECK(!color_build_palette_256(r, g, b, 512, pal));
	CHECK(!color_build_palette_256(NULL, g, b, 256, pal));
	CHECK(!color_build_palette_256(NULL, NULL, NULL, 0, NULL));
}


static void
TestColorTransformMatrixValidation()
{
	const float identity[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	float withNan[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	float withInf[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	withNan[4] = std::numeric_limits<float>::quiet_NaN();
	withInf[8] = std::numeric_limits<float>::infinity();

	CHECK(color_transform_matrix_valid(NULL));
	CHECK(color_transform_matrix_valid(identity));
	CHECK(!color_transform_matrix_valid(withNan));
	CHECK(!color_transform_matrix_valid(withInf));
}


static void
TestHdrMetadataValidation()
{
	CHECK(color_hdr_metadata_valid(12, 12, RENKU_HDR_TRANSFER_SDR));
	CHECK(color_hdr_metadata_valid(16, 12, RENKU_HDR_TRANSFER_PQ));
	CHECK(color_hdr_metadata_valid(12, 12, RENKU_HDR_TRANSFER_HLG));
	CHECK(!color_hdr_metadata_valid(8, 12, RENKU_HDR_TRANSFER_SDR));
	CHECK(!color_hdr_metadata_valid(12, 12, 3));
}


int
main()
{
	TestGammaLutArgsValidation();
	TestPackRgb8Rounding();
	TestBuildPalette256();
	TestColorTransformMatrixValidation();
	TestHdrMetadataValidation();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
