/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "../facetimehd_priv.h"
#include "../../../../../media/media-add-ons/facetimehd/ColorConvert.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>


static void
test_wire_struct_sizes()
{
	assert(sizeof(fthd_isp_cmd_hdr) == 8);
	assert(sizeof(fthd_cmd_ch_u16) == 8);
	assert(sizeof(fthd_isp_chan_desc) == 80);
	assert(sizeof(fthd_dma_desc) == 40);
	assert(sizeof(fthd_dma_desc_list) == FTHD_DMA_DESC_LIST_SIZE);
	assert(sizeof(fthd_cmd_set_file) == 12);
	assert(sizeof(fthd_cmd_ch_crop) == 20);
	assert(sizeof(fthd_cmd_ch_output_config) == 32);
	printf("PASS: test_wire_struct_sizes\n");
}


static void
test_range_allocator()
{
	FthdRangeAllocator alloc;
	alloc.Init(0x10000, 0x1000);

	uint32_t a = 0, b = 0, c = 0, d = 0;
	assert(alloc.Alloc(0x1234, &a) && a == 0x0000);
	assert(alloc.UsedBytes() == 0x2000);

	assert(alloc.Alloc(0x2000, &b) && b == 0x2000);
	assert(alloc.Alloc(0x4000, &c) && c == 0x4000);
	assert(alloc.UsedBytes() == 0x8000);

	/* Free middle block and reallocate into it */
	assert(alloc.Free(b));
	assert(!alloc.Free(b));
	assert(alloc.UsedBytes() == 0x6000);

	assert(alloc.Alloc(0x1000, &d) && d == 0x2000);
	assert(alloc.UsedBytes() == 0x7000);

	/* Free everything and verify full coalescing */
	assert(alloc.Free(a));
	assert(alloc.Free(c));
	assert(alloc.Free(d));
	assert(alloc.UsedBytes() == 0);

	/* Should be able to allocate the entire 64 KiB again */
	uint32_t full = 0;
	assert(alloc.Alloc(0x10000, &full) && full == 0);
	assert(!alloc.Alloc(1, &a));
	printf("PASS: test_range_allocator\n");
}


static void
test_calibration_selection()
{
	assert(strcmp(fthd_select_calibration_file(0, 0x0164, false),
		"8221_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x0190, false),
		"1222_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0x50, 0x0248, false),
		"1575_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0x10, 0x0248, false),
		"1571_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x8830, false),
		"9112_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x9770, true),
		"1771_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(4, 0x9770, false),
		"1874_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(1, 0x9770, false),
		"1871_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(5, 0x9774, false),
		"1675_01XX.dat") == 0);
	assert(fthd_select_calibration_file(0, 0x9999, false) == NULL);
	printf("PASS: test_calibration_selection\n");
}


static void
test_crop_and_format()
{
	uint32_t x, y, cw, ch;

	/* Native 1280x720 -> 1280x720 */
	fthd_compute_crop(1280, 720, 1280, 720, &x, &y, &cw, &ch);
	assert(x == 0 && y == 0 && cw == 1280 && ch == 720);

	/* 1280x720 sensor -> 640x480 (4:3) crops horizontally to 960x720 centered */
	fthd_compute_crop(1280, 720, 640, 480, &x, &y, &cw, &ch);
	assert(cw == 960 && ch == 720 && x == 160 && y == 0);
	assert((cw & 1) == 0);

	/* 12-inch MacBook 848x588 -> 640x360 (16:9) crops vertically */
	fthd_compute_crop(848, 588, 640, 360, &x, &y, &cw, &ch);
	assert(cw == 848 && ch == 477 && x == 0 && y == 55);
	assert(x + cw <= 848 && y + ch <= 588);

	/* Format clamping & 8-pixel width alignment */
	uint32_t w = 2000, h = 1000, bpl = 0, sz = 0;
	fthd_clamp_format(1280, 720, &w, &h, &bpl, &sz);
	assert(w == 1280 && h == 720 && bpl == 2560 && sz == 1280 * 720 * 2);

	w = 645;
	h = 480;
	fthd_clamp_format(1280, 720, &w, &h, &bpl, &sz);
	assert(w == 640 && h == 480 && bpl == 1280 && sz == 640 * 480 * 2);

	w = 100;
	h = 100;
	fthd_clamp_format(848, 588, &w, &h, &bpl, &sz);
	assert(w == 320 && h == 240);

	/* AE min FPS */
	assert(fthd_ae_min_fps(30 * FTHD_FPS_SCALE, false) == 30 * FTHD_FPS_SCALE);
	assert(fthd_ae_min_fps(30 * FTHD_FPS_SCALE, true) == 5 * FTHD_FPS_SCALE);
	assert(fthd_ae_min_fps(3 * FTHD_FPS_SCALE, true) == 3 * FTHD_FPS_SCALE);
	printf("PASS: test_crop_and_format\n");
}


static void
test_yuyv_to_rgb32()
{
	/* 2 pixels: pure black (Y=16, U=128, V=128) and pure white (Y=235, U=128, V=128) */
	const uint8_t src[4] = { 16, 128, 235, 128 };
	uint8_t dst[8];
	memset(dst, 0xaa, sizeof(dst));

	fthd_yuyv_to_rgb32(dst, src, sizeof(src), 2, 1);

	/* Pixel 0: B=0, G=0, R=0, A=255 */
	assert(dst[0] == 0 && dst[1] == 0 && dst[2] == 0 && dst[3] == 255);
	/* Pixel 1: B=255, G=255, R=255, A=255 */
	assert(dst[4] == 255 && dst[5] == 255 && dst[6] == 255 && dst[7] == 255);

	/* Short source buffer: remaining pixels zero-filled */
	uint8_t dstShort[16];
	memset(dstShort, 0x77, sizeof(dstShort));
	fthd_yuyv_to_rgb32(dstShort, src, 4, 4, 1);
	assert(dstShort[8] == 0 && dstShort[15] == 0);
	printf("PASS: test_yuyv_to_rgb32\n");
}


int
main()
{
	test_wire_struct_sizes();
	test_range_allocator();
	test_calibration_selection();
	test_crop_and_format();
	test_yuyv_to_rgb32();
	printf("ALL FACETIMEHD UNIT TESTS PASSED\n");
	return 0;
}
