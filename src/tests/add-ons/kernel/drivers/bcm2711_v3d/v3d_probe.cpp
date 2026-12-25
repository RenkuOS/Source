/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*	Exercises the V3D render node (bcm2711_v3d) without Mesa: parameters,
	buffers and their mappings, and one real job. The job has the texture
	formatting unit convert a 64x64 RGBA8 raster image to the UIF layout
	(without XOR), and the program checks every word of the result against
	the layout and that nothing was written past the image -- so a pass
	means the MMU, the interrupt and the executor work. The TFU fields are
	those of V3D 4.2 (Mesa 26.3.1: src/broadcom/common/v3d_tfu.h, the
	texture data format from src/broadcom/cle/v3d_packet.xml), the UIF
	layout that of Mesa's v3d_get_uif_pixel_offset()
	(src/broadcom/common/v3d_tiling.c).

	(AirOS's probe converted to "lineartile", which Mesa defines only for
	images one utile wide or tall: for 64x64 the hardware writes a layout
	with holes and past the image's end.)
	Run on the Raspberry Pi 4: v3d_probe [--cached] */


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <graphics/v3d/v3d_drm.h>
#include <graphics/v3d/v3d_haiku.h>


#define TFU_IOA_FORMAT_SHIFT		3
#define TFU_IOA_FORMAT_UIF_NO_XOR	6
#define TFU_ICFG_TTYPE_SHIFT		9
#define TFU_ICFG_FORMAT_SHIFT		18
#define TFU_ICFG_FORMAT_RASTER		0
#define TEXTURE_FORMAT_RGBA8		4

static const uint32 kSize = 64;
static const uint32 kWords = kSize * kSize;
static const uint32 kFill = 0xdeadbeef;


static int sDevice;
static bool sCacheable;


static bool
prepare(uint32 handle, bool readOnly = false)
{
	if (!sCacheable)
		return true;
	v3d_haiku_handle request = {handle,
		readOnly ? (uint32)V3D_HAIKU_CPU_READ_ONLY : 0};
	return ioctl(sDevice, V3D_HAIKU_CPU_PREPARE, &request, sizeof(request)) == 0;
}


static bool
check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	return ok;
}


static uint32*
create_buffer(uint32 size, uint32& handle, uint32& offset)
{
	drm_v3d_create_bo create = {};
	create.size = size;
	create.flags = sCacheable ? V3D_HAIKU_BO_CACHEABLE : 0;
	if (ioctl(sDevice, V3D_HAIKU_CREATE_BO, &create, sizeof(create)) != 0)
		return NULL;
	handle = create.handle;
	offset = create.offset;

	drm_v3d_mmap_bo map = {};
	map.handle = handle;
	if (ioctl(sDevice, V3D_HAIKU_MMAP_BO, &map, sizeof(map)) != 0)
		return NULL;
	return (uint32*)(addr_t)map.offset;
}


/*!	The word of a 64x64, 32 bpp UIF image (without XOR, padded height =
	the image's) that holds pixel (x, y): utiles of 4x4 pixels (64 bytes),
	UIF blocks of 2x2 utiles (8x8 pixels, 256 bytes), the blocks in
	columns four blocks wide (Mesa: v3d_get_uif_pixel_offset()).
*/
static uint32
uif_word(uint32 x, uint32 y)
{
	uint32 blockX = x / 8, blockY = y / 8, blockRows = kSize / 8;
	uint32 block = (blockX / 4) * ((blockRows - 1) * 4) + blockX + blockY * 4;
	uint32 pixelX = x % 8, pixelY = y % 8;
	uint32 byte = block * 256 + (pixelY >= 4 ? 128 : 0)
		+ (pixelX >= 4 ? 64 : 0) + (pixelY % 4) * 16 + (pixelX % 4) * 4;
	return byte / 4;
}


static uint32
source_pixel(uint32 index)
{
	return 0xff000000 | index * 2654435761u >> 8;
}


int
main(int argc, char** argv)
{
	sCacheable = argc == 2 && strcmp(argv[1], "--cached") == 0;
	sDevice = open(V3D_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
	if (sDevice < 0) {
		printf("FAIL: open %s: %s\n", V3D_HAIKU_DEVICE_PATH, strerror(errno));
		return 1;
	}

	bool ok = true;
	if (sCacheable) {
		drm_v3d_get_param param = {};
		param.param = V3D_HAIKU_PARAM_CACHEABLE_BO;
		if (!check(ioctl(sDevice, V3D_HAIKU_GET_PARAM, &param, sizeof(param)) == 0
				&& param.value >= 2, "cacheable buffer ownership capability")) {
			return 1;
		}
	}

	static const struct {
		uint32 param;
		const char* name;
	} kParams[] = {
		{DRM_V3D_PARAM_V3D_HUB_IDENT1, "hub ident 1"},
		{DRM_V3D_PARAM_V3D_HUB_IDENT2, "hub ident 2"},
		{DRM_V3D_PARAM_V3D_HUB_IDENT3, "hub ident 3"},
		{DRM_V3D_PARAM_V3D_CORE0_IDENT0, "core ident 0"},
		{DRM_V3D_PARAM_V3D_CORE0_IDENT1, "core ident 1"},
		{DRM_V3D_PARAM_V3D_CORE0_IDENT2, "core ident 2"},
		{DRM_V3D_PARAM_SUPPORTS_TFU, "TFU"},
		{DRM_V3D_PARAM_SUPPORTS_CSD, "CSD"},
	};
	for (size_t i = 0; i < sizeof(kParams) / sizeof(kParams[0]); i++) {
		drm_v3d_get_param param = {};
		param.param = kParams[i].param;
		if (ioctl(sDevice, V3D_HAIKU_GET_PARAM, &param, sizeof(param)) != 0) {
			ok = check(false, kParams[i].name);
			continue;
		}
		printf("%s: %#llx\n", kParams[i].name, (unsigned long long)param.value);
	}

	// the version as Mesa's v3d_get_device_info() computes it
	uint32 version = 0;
	{
		drm_v3d_get_param ident0 = {}, ident1 = {};
		ident0.param = DRM_V3D_PARAM_V3D_CORE0_IDENT0;
		ident1.param = DRM_V3D_PARAM_V3D_CORE0_IDENT1;
		if (ioctl(sDevice, V3D_HAIKU_GET_PARAM, &ident0, sizeof(ident0)) == 0
			&& ioctl(sDevice, V3D_HAIKU_GET_PARAM, &ident1, sizeof(ident1))
				== 0) {
			version = (ident0.value >> 24 & 0xff) * 10 + (ident1.value & 0xf);
		}
	}
	printf("V3D %u.%u\n", version / 10, version % 10);
	ok &= check(version == 42, "V3D 4.2");

	uint32 sourceHandle, sourceOffset, targetHandle, targetOffset;
	uint32 bytes = kSize * kSize * 4;
	// a page more than the image: the TFU reads ahead of what it needs
	uint32* source = create_buffer(bytes + 4096, sourceHandle, sourceOffset);
	uint32* target = create_buffer(bytes + 4096, targetHandle, targetOffset);
	if (!check(source != NULL && target != NULL, "create and map two buffers"))
		return 1;
	printf("buffers at GPU %#x and %#x, CPU %p and %p\n", sourceOffset,
		targetOffset, source, target);
	ok &= check(sourceOffset != 0 && targetOffset != 0
		&& sourceOffset != targetOffset, "distinct GPU addresses");

	if (!check(prepare(sourceHandle) && prepare(targetHandle), "CPU ownership"))
		return 1;
	for (uint32 i = 0; i < kWords; i++)
		source[i] = source_pixel(i);
	// the page after the image too: nothing may be written there
	for (uint32 i = 0; i < kWords + 1024; i++)
		target[i] = kFill;
	ok &= check(prepare(sourceHandle) && prepare(targetHandle),
		"repeated CPU ownership preserves writes");
	bool readback = true;
	for (uint32 i = 0; i < kWords; i++)
		readback &= source[i] == source_pixel(i);
	ok &= check(readback, "buffer memory holds what was written");

	v3d_haiku_handle sync = {};
	ok &= check(ioctl(sDevice, V3D_HAIKU_SYNC_CREATE, &sync, sizeof(sync)) == 0
		&& sync.handle != 0, "create a sync object");

	drm_v3d_submit_tfu tfu = {};
	tfu.iia = sourceOffset;
	tfu.iis = kSize;
	tfu.icfg = TFU_ICFG_FORMAT_RASTER << TFU_ICFG_FORMAT_SHIFT
		| TEXTURE_FORMAT_RGBA8 << TFU_ICFG_TTYPE_SHIFT;
	tfu.ioa = targetOffset | TFU_IOA_FORMAT_UIF_NO_XOR << TFU_IOA_FORMAT_SHIFT;
	tfu.ios = kSize << 16 | kSize;
	tfu.bo_handles[0] = targetHandle;
	tfu.bo_handles[1] = sourceHandle;
	tfu.out_sync = sync.handle;

	bigtime_t start = system_time();
	if (!check(ioctl(sDevice, V3D_HAIKU_SUBMIT_TFU, &tfu, sizeof(tfu)) == 0,
			"submit a TFU job")) {
		printf("  %s\n", strerror(errno));
		return 1;
	}

	v3d_haiku_sync wait = {};
	wait.handle = sync.handle;
	wait.timeout_ns = 5000000000LL;
	int result = ioctl(sDevice, V3D_HAIKU_SYNC_WAIT, &wait, sizeof(wait));
	printf("job done after %lld us\n", (long long)(system_time() - start));
	ok &= check(result == 0, "wait for the job through its sync object");

	drm_v3d_wait_bo waitBuffer = {};
	waitBuffer.handle = targetHandle;
	waitBuffer.timeout_ns = 1000000000LL;
	ok &= check(ioctl(sDevice, V3D_HAIKU_WAIT_BO, &waitBuffer,
		sizeof(waitBuffer)) == 0, "wait for the target buffer");
	if (!check(prepare(sourceHandle, true) && prepare(targetHandle, true),
			"GPU to CPU ownership")) {
		return 1;
	}

	// every pixel where the layout puts it, and nothing past the image
	uint32 exact = 0, untouched = 0, shown = 0;
	for (uint32 y = 0; y < kSize; y++) {
		for (uint32 x = 0; x < kSize; x++) {
			uint32 word = uif_word(x, y);
			uint32 expected = source_pixel(y * kSize + x);
			if (target[word] == expected) {
				exact++;
				continue;
			}
			if (target[word] == kFill)
				untouched++;
			if (shown++ < 8) {
				printf("  pixel (%u,%u) at word %u: %#x, expected %#x\n", x, y,
					word, target[word], expected);
			}
		}
	}
	uint32 beyond = 0;
	for (uint32 i = kWords; i < kWords + 1024; i++)
		beyond += target[i] != kFill;
	printf("%u of %u words exact, %u untouched, %u written past the image\n",
		exact, kWords, untouched, beyond);
	ok &= check(exact == kWords && beyond == 0,
		"the TFU wrote exactly the UIF image");

	if (sCacheable) {
		bool repeated = true;
		for (int round = 0; round < 64 && repeated; round++) {
			repeated = prepare(sourceHandle);
			if (!repeated)
				break;
			source[0] ^= 0x112233;
			uint32 expected = source[0];
			repeated = ioctl(sDevice, V3D_HAIKU_SUBMIT_TFU, &tfu, sizeof(tfu)) == 0
				&& prepare(targetHandle, true) && target[0] == expected;
			// Source is GPU-owned too, even though the job only reads it.
			repeated &= prepare(sourceHandle, true);
		}
		ok &= check(repeated, "64 read-only / write / GPU ownership cycles");
	}

	v3d_haiku_handle close = {sourceHandle, 0};
	ok &= check(ioctl(sDevice, V3D_HAIKU_CLOSE_BO, &close, sizeof(close)) == 0,
		"close a buffer");
	delete_area(area_for(source));
	delete_area(area_for(target));

	printf("%s\n", ok ? "V3D PROBE PASSED" : "V3D PROBE FAILED");
	return ok ? 0 : 1;
}
