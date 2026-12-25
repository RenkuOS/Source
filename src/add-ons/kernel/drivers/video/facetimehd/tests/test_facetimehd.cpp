/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "../facetimehd_priv.h"
#include "../../../../../media/media-add-ons/facetimehd/ColorConvert.h"

#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static void
test_wire_struct_sizes_and_offsets()
{
	assert(sizeof(fthd_isp_fw_args) == 12);
	assert(sizeof(fthd_isp_chan_desc) == 80);
	assert(offsetof(fthd_isp_chan_desc, type) == 64);
	assert(offsetof(fthd_isp_chan_desc, source) == 68);
	assert(offsetof(fthd_isp_chan_desc, size) == 72);
	assert(offsetof(fthd_isp_chan_desc, offset) == 76);

	assert(sizeof(fthd_isp_cmd_hdr) == 8);
	assert(offsetof(fthd_isp_cmd_hdr, opcode) == 4);
	assert(offsetof(fthd_isp_cmd_hdr, status) == 6);

	assert(sizeof(fthd_cmd_u32) == 4);
	assert(sizeof(fthd_cmd_ch_u32) == 8);

	/* Regression: firmware reads 8-byte aligned payload for channel u16 commands */
	assert(sizeof(fthd_cmd_ch_u16) == 8);
	assert(offsetof(fthd_cmd_ch_u16, channel) == 0);
	assert(offsetof(fthd_cmd_ch_u16, value) == 4);
	assert(offsetof(fthd_cmd_ch_u16, reserved) == 6);

	assert(sizeof(fthd_cmd_set_file) == 12);
	assert(offsetof(fthd_cmd_set_file, addr) == 4);
	assert(offsetof(fthd_cmd_set_file, length) == 8);

	assert(offsetof(fthd_cmd_ch_info, sensor_id0) == 0x10);
	assert(offsetof(fthd_cmd_ch_info, sensor_id1) == 0x18);
	assert(offsetof(fthd_cmd_ch_info, sensor_count) == 0x58);

	assert(sizeof(fthd_cmd_cam_config) == 32);
	assert(sizeof(fthd_cmd_ch_cam_config) == 96);
	assert(sizeof(fthd_cmd_ch_crop) == 20);
	assert(sizeof(fthd_cmd_ch_output_config) == 32);
	assert(sizeof(fthd_cmd_ch_sif_format) == 8);
	assert(sizeof(fthd_cmd_ch_err_handle) == 8);
	assert(sizeof(fthd_cmd_ch_streaming_mode) == 8);

	assert(sizeof(fthd_dma_desc) == 40);
	assert(offsetof(fthd_dma_desc, addr0) == 0);
	assert(offsetof(fthd_dma_desc, count) == 24);
	assert(offsetof(fthd_dma_desc, pool) == 28);
	assert(offsetof(fthd_dma_desc, tag) == 32);

	assert(sizeof(fthd_dma_desc_list) == FTHD_DMA_DESC_LIST_SIZE);
	assert(FTHD_DMA_DESC_LIST_SIZE == 0x180);
	assert(offsetof(fthd_dma_desc_list, desc) == 8);

	assert(S2_IOMMU_PAGE_COUNT == 4096);
	assert(S2_IOMMU_ISP_ADDR_BASE == 0xc0000000u);

	printf("PASS: test_wire_struct_sizes_and_offsets\n");
}


static void
test_range_allocator_basic_and_coalescing()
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
	assert(!alloc.Free(0x9999));
	assert(alloc.UsedBytes() == 0x6000);

	assert(alloc.Alloc(0x1000, &d) && d == 0x2000);
	assert(alloc.UsedBytes() == 0x7000);

	/* Three-way coalesce: free a, c, then d */
	assert(alloc.Free(a));
	assert(alloc.Free(c));
	assert(alloc.Free(d));
	assert(alloc.UsedBytes() == 0);

	/* Should be able to allocate the entire 64 KiB again */
	uint32_t full = 0;
	assert(alloc.Alloc(0x10000, &full) && full == 0);
	assert(alloc.UsedBytes() == 0x10000);
	assert(!alloc.Alloc(1, &a));

	assert(alloc.Free(full));
	assert(alloc.UsedBytes() == 0);
	printf("PASS: test_range_allocator_basic_and_coalescing\n");
}


static void
test_range_allocator_edge_cases_and_stress()
{
	/* Zero-size pool and zero minAlign */
	FthdRangeAllocator empty;
	empty.Init(0, 0);
	uint32_t off = 0;
	assert(!empty.Alloc(1, &off));
	assert(empty.UsedBytes() == 0);

	/* Uninitialized allocator */
	FthdRangeAllocator uninit;
	assert(!uninit.Alloc(16, &off));
	assert(!uninit.Free(0));

	/* Invalid arguments and uint32 overflow guard */
	FthdRangeAllocator alloc;
	alloc.Init(0x10000, 0x1000);
	assert(!alloc.Alloc(0, &off));
	assert(!alloc.Alloc(0x1000, NULL));
	assert(!alloc.Alloc(0xffffffffu, &off));
	assert(!alloc.Alloc(0xfffff800u, &off));
	assert(!alloc.Alloc(0x10001u, &off));
	assert(alloc.UsedBytes() == 0);

	/* Block table exhaustion boundary (FTHD_MAX_ALLOC_BLOCKS) */
	FthdRangeAllocator many;
	many.Init(FTHD_MAX_ALLOC_BLOCKS * 2, 1);
	uint32_t starts[FTHD_MAX_ALLOC_BLOCKS];
	uint32_t allocated = 0;
	for (uint32_t i = 0; i < FTHD_MAX_ALLOC_BLOCKS; i++) {
		if (!many.Alloc(1, &starts[i]))
			break;
		allocated++;
	}
	/* Can hold up to FTHD_MAX_ALLOC_BLOCKS - 1 allocated + 1 trailing free */
	assert(allocated == FTHD_MAX_ALLOC_BLOCKS - 1);
	for (uint32_t i = 0; i < allocated; i += 2)
		assert(many.Free(starts[i]));
	for (uint32_t i = 1; i < allocated; i += 2)
		assert(many.Free(starts[i]));
	assert(many.UsedBytes() == 0);
	assert(many.Alloc(FTHD_MAX_ALLOC_BLOCKS * 2, &off) && off == 0);

	/* Realistic S2 IOMMU lifecycle: 4 x 450-page HD frame buffers, 20 cycles */
	FthdRangeAllocator iommu;
	iommu.Init(S2_IOMMU_PAGE_COUNT, 1);
	for (int cycle = 0; cycle < 20; cycle++) {
		uint32_t slots[FTHD_FRAME_BUFFERS];
		for (uint32_t i = 0; i < FTHD_FRAME_BUFFERS; i++) {
			assert(iommu.Alloc(450, &slots[i]));
			assert(slots[i] == i * 450);
		}
		assert(iommu.UsedBytes() == 4 * 450);
		for (uint32_t i = 0; i < FTHD_FRAME_BUFFERS; i++)
			assert(iommu.Free(slots[i]));
		assert(iommu.UsedBytes() == 0);
	}

	/* Realistic S2 DDR layout: 8 MiB FW + queue + 3 MiB heap + setfile + 4 descs */
	FthdRangeAllocator ddr;
	ddr.Init(0x08000000u, 4096);
	uint32_t fwOff = 1, qOff = 0, heapOff = 0, setOff = 0;
	assert(ddr.Alloc(FTHD_S2_FW_REGION_SIZE, &fwOff) && fwOff == 0);
	assert(ddr.Alloc(44865, &qOff) && qOff == FTHD_S2_FW_REGION_SIZE);
	assert(ddr.Alloc(3145728, &heapOff) && heapOff > qOff);
	assert(ddr.Alloc(19040, &setOff) && setOff > heapOff);
	uint32_t descOff[FTHD_FRAME_BUFFERS];
	for (uint32_t i = 0; i < FTHD_FRAME_BUFFERS; i++)
		assert(ddr.Alloc(FTHD_DMA_DESC_LIST_SIZE, &descOff[i]));
	for (uint32_t i = 0; i < FTHD_FRAME_BUFFERS; i++)
		assert(ddr.Free(descOff[i]));
	assert(ddr.Free(setOff));
	assert(ddr.Free(heapOff));
	assert(ddr.Free(qOff));
	assert(ddr.Free(fwOff));
	assert(ddr.UsedBytes() == 0);

	printf("PASS: test_range_allocator_edge_cases_and_stress\n");
}


static void
test_iommu_helpers()
{
	/* Regression for get_memory_map() B_BUFFER_OVERFLOW: needs pageCount + 1 */
	assert(fthd_iommu_map_entry_count(0) == 0);
	assert(fthd_iommu_map_entry_count(1) == 2);
	assert(fthd_iommu_map_entry_count(450) == 451);
	assert(fthd_iommu_map_entry_count(S2_IOMMU_PAGE_COUNT)
		== S2_IOMMU_PAGE_COUNT + 1);
	assert(fthd_iommu_map_entry_count(S2_IOMMU_PAGE_COUNT + 1) == 0);

	/* ISP IOVA encoding */
	assert(fthd_iommu_isp_address(0) == 0xc0000000u);
	assert(fthd_iommu_isp_address(1) == 0xc0001000u);
	assert(fthd_iommu_isp_address(450) == (0xc0000000u | (450u << 12)));
	assert(fthd_iommu_isp_address(S2_IOMMU_PAGE_COUNT - 1) == 0xc0fff000u);

	/* Physical address to 32-bit PFN conversion (44-bit limit) */
	uint32_t pfn = 0xdeadbeefu;
	assert(fthd_iommu_phys_to_pfn(0x0ULL, &pfn) && pfn == 0);
	assert(fthd_iommu_phys_to_pfn(0x12345000ULL, &pfn) && pfn == 0x12345u);
	assert(fthd_iommu_phys_to_pfn(0x100000000ULL, &pfn) && pfn == 0x100000u);
	assert(fthd_iommu_phys_to_pfn(0x00000ffffffff000ULL, &pfn)
		&& pfn == 0xffffffffu);
	assert(!fthd_iommu_phys_to_pfn(0x0000100000000000ULL, &pfn));
	assert(!fthd_iommu_phys_to_pfn(0xfffffffffffff000ULL, &pfn));
	assert(fthd_iommu_phys_to_pfn(0x4000ULL, NULL));

	printf("PASS: test_iommu_helpers\n");
}


static void
test_acpi_cmpe_path_matching()
{
	/* Valid CMPE ACPI paths */
	assert(fthd_acpi_is_cmpe_path("CMPE"));
	assert(fthd_acpi_is_cmpe_path("\\CMPE"));
	assert(fthd_acpi_is_cmpe_path("\\_SB_.PCI0.RP04.CMRA.CMPE"));
	assert(fthd_acpi_is_cmpe_path("\\_SB_.PCI0.RP10.CMRA.CMPE"));

	/* Invalid / false-positive paths */
	assert(!fthd_acpi_is_cmpe_path(NULL));
	assert(!fthd_acpi_is_cmpe_path(""));
	assert(!fthd_acpi_is_cmpe_path("CMP"));
	assert(!fthd_acpi_is_cmpe_path("ACMPE"));
	assert(!fthd_acpi_is_cmpe_path("CMPE1"));
	assert(!fthd_acpi_is_cmpe_path("\\_SB_.PCI0.RP04.CMRA.XCMPE"));
	assert(!fthd_acpi_is_cmpe_path("\\_SB_.PCI0.RP04.CMRA.CMPE_"));
	assert(!fthd_acpi_is_cmpe_path("\\_SB_.PCI0.RP04.CMRA.cmpe"));

	printf("PASS: test_acpi_cmpe_path_matching\n");
}


static void
test_calibration_selection()
{
	assert(strcmp(fthd_select_calibration_file(0, 0x0164, false),
		"8221_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x0164, true),
		"8221_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x0190, false),
		"1222_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0x50, 0x0248, false),
		"1575_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0x5f, 0x0248, false),
		"1575_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0x10, 0x0248, false),
		"1571_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x8830, false),
		"9112_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x9770, true),
		"1771_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(4, 0x9770, true),
		"1771_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(4, 0x9770, false),
		"1874_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(1, 0x9770, false),
		"1871_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(4, 0x9774, false),
		"1674_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(5, 0x9774, false),
		"1675_01XX.dat") == 0);
	assert(strcmp(fthd_select_calibration_file(0, 0x9774, false),
		"1671_01XX.dat") == 0);
	assert(fthd_select_calibration_file(0, 0x0000, false) == NULL);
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

	/* Zero sensor or zero output fallback */
	fthd_compute_crop(0, 0, 640, 480, &x, &y, &cw, &ch);
	assert(x == 0 && y == 0 && cw == 640 && ch == 480);
	fthd_compute_crop(1280, 720, 0, 0, &x, &y, &cw, &ch);
	assert(x == 0 && y == 0 && cw == 1280 && ch == 720);

	/* Invariant sweep across sensor and output dimensions */
	static const uint32_t kSensors[][2] = {
		{ 1280, 720 }, { 848, 588 }, { 640, 480 }, { 1282, 722 }
	};
	static const uint32_t kOutputs[][2] = {
		{ 320, 240 }, { 640, 360 }, { 640, 480 }, { 800, 600 },
		{ 1024, 576 }, { 1280, 720 }, { 400, 400 }, { 1280, 240 }
	};
	for (size_t s = 0; s < sizeof(kSensors) / sizeof(kSensors[0]); s++) {
		for (size_t o = 0; o < sizeof(kOutputs) / sizeof(kOutputs[0]); o++) {
			fthd_compute_crop(kSensors[s][0], kSensors[s][1],
				kOutputs[o][0], kOutputs[o][1], &x, &y, &cw, &ch);
			assert(cw >= 2 && (cw & 1) == 0);
			assert(ch >= 1);
			assert(x + cw <= kSensors[s][0]);
			assert(y + ch <= kSensors[s][1]);
		}
	}

	/* Format clamping & 8-pixel width alignment */
	uint32_t w = 2000, h = 1000, bpl = 0, sz = 0;
	fthd_clamp_format(1280, 720, &w, &h, &bpl, &sz);
	assert(w == 1280 && h == 720 && bpl == 2560 && sz == 1280 * 720 * 2);

	w = 645;
	h = 480;
	fthd_clamp_format(1280, 720, &w, &h, &bpl, &sz);
	assert(w == 640 && h == 480 && bpl == 1280 && sz == 640 * 480 * 2);

	w = 327;
	h = 241;
	fthd_clamp_format(1280, 720, &w, &h, &bpl, &sz);
	assert(w == 320 && h == 241 && bpl == 640 && sz == 320 * 241 * 2);

	w = 0;
	h = 0;
	fthd_clamp_format(848, 588, &w, &h, &bpl, &sz);
	assert(w == 320 && h == 240 && bpl == 640 && sz == 320 * 240 * 2);

	/* Zero sensor dimensions fall back to 1280x720 max */
	w = 1920;
	h = 1080;
	fthd_clamp_format(0, 0, &w, &h, &bpl, &sz);
	assert(w == 1280 && h == 720 && bpl == 2560 && sz == 1280 * 720 * 2);

	/* FPS clamping & AE min FPS */
	assert(fthd_clamp_fps(0) == 2);
	assert(fthd_clamp_fps(1) == 2);
	assert(fthd_clamp_fps(2) == 2);
	assert(fthd_clamp_fps(15) == 15);
	assert(fthd_clamp_fps(30) == 30);
	assert(fthd_clamp_fps(60) == 30);

	assert(fthd_ae_min_fps(30 * FTHD_FPS_SCALE, false) == 30 * FTHD_FPS_SCALE);
	assert(fthd_ae_min_fps(30 * FTHD_FPS_SCALE, true) == 5 * FTHD_FPS_SCALE);
	assert(fthd_ae_min_fps(5 * FTHD_FPS_SCALE, true) == 5 * FTHD_FPS_SCALE);
	assert(fthd_ae_min_fps(3 * FTHD_FPS_SCALE, true) == 3 * FTHD_FPS_SCALE);

	/* Control value clamping */
	assert(fthd_clamp_control_value(INT_MIN) == 0);
	assert(fthd_clamp_control_value(-1) == 0);
	assert(fthd_clamp_control_value(0) == 0);
	assert(fthd_clamp_control_value(128) == 128);
	assert(fthd_clamp_control_value(255) == 255);
	assert(fthd_clamp_control_value(256) == 255);
	assert(fthd_clamp_control_value(INT_MAX) == 255);

	printf("PASS: test_crop_and_format\n");
}


static void
test_yuyv_to_rgb32()
{
	/* 2 pixels: pure black (Y=16, U=128, V=128) and pure white (Y=235, U=128, V=128) */
	const uint8_t bwSrc[4] = { 16, 128, 235, 128 };
	uint8_t dst[8];
	memset(dst, 0xaa, sizeof(dst));
	fthd_yuyv_to_rgb32(dst, bwSrc, sizeof(bwSrc), 2, 1);

	/* Pixel 0: B=0, G=0, R=0, A=255 */
	assert(dst[0] == 0 && dst[1] == 0 && dst[2] == 0 && dst[3] == 255);
	/* Pixel 1: B=255, G=255, R=255, A=255 */
	assert(dst[4] == 255 && dst[5] == 255 && dst[6] == 255 && dst[7] == 255);

	/* BT.601 Red (Y=81, U=90, V=240) -> high R, low G/B */
	const uint8_t redSrc[4] = { 81, 90, 81, 240 };
	fthd_yuyv_to_rgb32(dst, redSrc, sizeof(redSrc), 2, 1);
	assert(dst[2] > 240 && dst[1] < 15 && dst[0] < 15 && dst[3] == 255);
	assert(dst[6] == dst[2] && dst[5] == dst[1] && dst[4] == dst[0]
		&& dst[7] == 255);

	/* BT.601 Green (Y=145, U=54, V=34) -> high G, low R/B */
	const uint8_t greenSrc[4] = { 145, 54, 145, 34 };
	fthd_yuyv_to_rgb32(dst, greenSrc, sizeof(greenSrc), 2, 1);
	assert(dst[1] > 240 && dst[2] < 15 && dst[0] < 15 && dst[3] == 255);

	/* BT.601 Blue (Y=41, U=240, V=110) -> high B, low R/G */
	const uint8_t blueSrc[4] = { 41, 240, 41, 110 };
	fthd_yuyv_to_rgb32(dst, blueSrc, sizeof(blueSrc), 2, 1);
	assert(dst[0] > 240 && dst[1] < 15 && dst[2] < 15 && dst[3] == 255);

	/* Extreme out-of-range inputs must clamp cleanly without wraparound */
	const uint8_t extremeLow[4] = { 0, 0, 0, 0 };
	fthd_yuyv_to_rgb32(dst, extremeLow, sizeof(extremeLow), 2, 1);
	assert(dst[0] == 0 && dst[2] == 0 && dst[3] == 255);

	const uint8_t extremeHigh[4] = { 255, 255, 255, 255 };
	fthd_yuyv_to_rgb32(dst, extremeHigh, sizeof(extremeHigh), 2, 1);
	assert(dst[0] == 255 && dst[2] == 255 && dst[3] == 255);

	/* Short & odd-length source buffer: remaining pixels zero-filled */
	uint8_t dstShort[16];
	memset(dstShort, 0x77, sizeof(dstShort));
	fthd_yuyv_to_rgb32(dstShort, bwSrc, 4, 4, 1);
	assert(dstShort[3] == 255 && dstShort[7] == 255);
	for (size_t i = 8; i < sizeof(dstShort); i++)
		assert(dstShort[i] == 0);

	memset(dstShort, 0x77, sizeof(dstShort));
	fthd_yuyv_to_rgb32(dstShort, bwSrc, 3, 2, 1);
	for (size_t i = 0; i < 8; i++)
		assert(dstShort[i] == 0);

	/* Null / zero guards must not crash */
	fthd_yuyv_to_rgb32(NULL, bwSrc, sizeof(bwSrc), 2, 1);
	fthd_yuyv_to_rgb32(dst, NULL, sizeof(bwSrc), 2, 1);
	fthd_yuyv_to_rgb32(dst, bwSrc, sizeof(bwSrc), 0, 1);
	fthd_yuyv_to_rgb32(dst, bwSrc, sizeof(bwSrc), 2, 0);

	/* Full 1280x720 HD frame conversion smoke test */
	const uint32_t hdW = 1280;
	const uint32_t hdH = 720;
	size_t yuyvLen = (size_t)hdW * hdH * 2;
	size_t rgbLen = (size_t)hdW * hdH * 4;
	uint8_t* hdSrc = (uint8_t*)malloc(yuyvLen);
	uint8_t* hdDst = (uint8_t*)malloc(rgbLen);
	assert(hdSrc != NULL && hdDst != NULL);
	for (size_t i = 0; i < yuyvLen; i += 4) {
		hdSrc[i + 0] = 126;
		hdSrc[i + 1] = 128;
		hdSrc[i + 2] = 126;
		hdSrc[i + 3] = 128;
	}
	fthd_yuyv_to_rgb32(hdDst, hdSrc, yuyvLen, hdW, hdH);
	/* First and last pixel should be mid-gray (~128) with alpha 255 */
	assert(hdDst[0] >= 120 && hdDst[0] <= 136 && hdDst[3] == 255);
	assert(hdDst[rgbLen - 4] >= 120 && hdDst[rgbLen - 4] <= 136
		&& hdDst[rgbLen - 1] == 255);
	free(hdDst);
	free(hdSrc);

	printf("PASS: test_yuyv_to_rgb32\n");
}


static void
test_channel_ring_validation()
{
	const size_t kBarSize = 0x08000000u; /* 128 MiB S2_MEM BAR */

	/* Valid rings: aligned, non-zero, within BAR */
	assert(fthd_channel_ring_valid(kBarSize, 0x00800000u, 16));
	assert(fthd_channel_ring_valid(kBarSize, 0, 1));
	assert(fthd_channel_ring_valid(kBarSize,
		(uint32_t)(kBarSize - FTHD_RING_ENTRY_SIZE), 1));
	assert(fthd_channel_ring_valid(kBarSize,
		(uint32_t)(kBarSize - 64u * FTHD_RING_ENTRY_SIZE), 64));

	/* Zero ring size or zero BAR size */
	assert(!fthd_channel_ring_valid(kBarSize, 0x1000, 0));
	assert(!fthd_channel_ring_valid(0, 0, 1));

	/* Unaligned ring offset */
	assert(!fthd_channel_ring_valid(kBarSize, 0x1001, 4));
	assert(!fthd_channel_ring_valid(kBarSize, 0x1002, 4));

	/* Past end of BAR */
	assert(!fthd_channel_ring_valid(kBarSize, (uint32_t)kBarSize, 1));
	assert(!fthd_channel_ring_valid(kBarSize,
		(uint32_t)(kBarSize - FTHD_RING_ENTRY_SIZE + 4), 1));
	assert(!fthd_channel_ring_valid(kBarSize,
		(uint32_t)(kBarSize - FTHD_RING_ENTRY_SIZE), 2));

	/* Integer overflow in size * FTHD_RING_ENTRY_SIZE */
	assert(!fthd_channel_ring_valid(kBarSize, 0x1000, 0x04000000u));
	assert(!fthd_channel_ring_valid(kBarSize, 0x1000, 0xffffffffu));

	/* Integer overflow in offset + size * FTHD_RING_ENTRY_SIZE */
	assert(!fthd_channel_ring_valid(kBarSize, 0xffffffc0u, 2));
	assert(!fthd_channel_ring_valid(kBarSize, 0xfffffffcu, 1));

	printf("PASS: test_channel_ring_validation\n");
}


int
main()
{
	test_wire_struct_sizes_and_offsets();
	test_range_allocator_basic_and_coalescing();
	test_range_allocator_edge_cases_and_stress();
	test_iommu_helpers();
	test_channel_ring_validation();
	test_acpi_cmpe_path_matching();
	test_calibration_selection();
	test_crop_and_format();
	test_yuyv_to_rgb32();
	printf("ALL FACETIMEHD UNIT TESTS PASSED\n");
	return 0;
}
