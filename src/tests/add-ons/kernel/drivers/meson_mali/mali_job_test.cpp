/*
 * Copyright 2017-2019, Lima Project.
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Ported-from: Mesa 25.2.8, src/gallium/drivers/lima (lima_job.c, lima_screen.c,
//	genxml/common.xml)
//	Changed: the values of one cleared frame, submitted without Mesa
// Ported-from-license: MIT


/*!	Runs jobs on the Mali-450 of the Amlogic S905X through the meson_mali
	driver: frames that are only cleared, jobs that fail on purpose, and the
	same frames again after them.

	A frame is what Mesa's lima driver submits for glClear() without anything
	drawn (lima_job.c, lima_screen.c and genxml/common.xml in Mesa 25.2, MIT
	license): a GP job that sets up empty tile lists, and a PP job that fills
	the tiles with the clear colour.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <lima/lima_haiku.h>


static const uint32 kTilesX = 6;
static const uint32 kTilesY = 4;
static const uint32 kWidth = kTilesX * 16;
static const uint32 kHeight = kTilesY * 16;
static const uint32 kBlockSize = 512;
static const uint32 kGuard = 4096;
static const uint32 kGuardValue = 0x600dda7a;
static const uint32 kImageSize = kWidth * kHeight * 4;
static const uint32 kNowhere = 0xe0000000;
	// no buffer gets here
static const uint32 kHeapSize = 16 * 1024 * 1024;

// offsets in the buffer with everything but the image
static const uint32 kState = 0x0000;
static const uint32 kClearProgram = 0x0040;
static const uint32 kTilingList = 0x0100;
static const uint32 kBlockTable = 0x0200;
static const uint32 kTileLists = 0x0400;
static const uint32 kBlocks = 0x1000;
static const uint32 kSceneSize = kBlocks + kTilesX * kTilesY * kBlockSize;

static int sFailures;


struct buffer {
	uint32	handle;
	uint32	va;
	uint32*	memory;
};

struct client {
	int		fd;
	bool	cached;
	buffer	scene;
	buffer	heap;
	buffer	image;
};


static bool
check(bool ok, const char* what)
{
	if (!ok) {
		printf("FAILED: %s\n", what);
		sFailures++;
	}
	return ok;
}


static buffer
create_buffer(int fd, uint32 size, uint32 flags = 0)
{
	drm_lima_gem_create create = { size, flags, 0, 0 };
	drm_lima_gem_info info = {};
	if (ioctl(fd, LIMA_HAIKU_GEM_CREATE, &create, sizeof(create)) != 0
		|| (info.handle = create.handle) == 0
		|| ioctl(fd, flags == LIMA_BO_FLAG_HEAP
				? LIMA_HAIKU_GEM_INFO : LIMA_HAIKU_GEM_MMAP,
			&info, sizeof(info)) != 0) {
		printf("FAILED: buffer of %" B_PRIu32 " bytes: %s\n", size,
			strerror(errno));
		exit(1);
	}
	buffer result = { create.handle, info.va, (uint32*)(addr_t)info.offset };
	return result;
}


static void
close_buffer(int fd, buffer& buffer)
{
	lima_haiku_gem_close request = { buffer.handle, 0 };
	check(ioctl(fd, LIMA_HAIKU_GEM_CLOSE, &request, sizeof(request)) == 0,
		"GEM_CLOSE");
	if (buffer.memory != NULL)
		delete_area(area_for(buffer.memory));
}


static status_t
sync_buffer(int fd, uint32 handle, uint32 op)
{
	lima_haiku_gem_sync request = { handle, op };
	return ioctl(fd, LIMA_HAIKU_GEM_SYNC, &request, sizeof(request)) == 0
		? B_OK : errno;
}


/*!	With \a cached, all that the CPU reads or writes is in cached buffers. */
static client
create_client(bool cached = false)
{
	client client;
	client.cached = cached;
	client.fd = open(LIMA_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
	if (client.fd < 0) {
		printf("FAILED: %s: %s\n", LIMA_HAIKU_DEVICE_PATH, strerror(errno));
		exit(1);
	}
	const uint32 flags = cached ? LIMA_HAIKU_BO_CACHED : 0;
	client.scene = create_buffer(client.fd, kSceneSize, flags);
	client.heap = create_buffer(client.fd, kHeapSize, LIMA_BO_FLAG_HEAP);
	client.image = create_buffer(client.fd, kImageSize + 2 * kGuard, flags);

	uint32 zeros = 0;
	for (uint32 i = 0; i < (kImageSize + 2 * kGuard) / 4; i++)
		zeros |= client.image.memory[i];
	check(zeros == 0, "new memory is zeroed");
	for (uint32 i = 0; i < kGuard / 4; i++) {
		client.image.memory[i] = kGuardValue;
		client.image.memory[(kGuard + kImageSize) / 4 + i] = kGuardValue;
	}

	uint32* scene = client.scene.memory;
	uint32 va = client.scene.va;
	scene[kState / 4 + 8] = 0x0000f008;
	scene[kState / 4 + 9] = va + kClearProgram;
	scene[kState / 4 + 13] = 0x00000100;
	const uint32 clearProgram[] = { 0x00020425, 0x0000000c, 0x01e007cf,
		0xb0000000, 0x000005f5, 0x00000000, 0x00000000, 0x00000000 };
	memcpy(scene + kClearProgram / 4, clearProgram, sizeof(clearProgram));

	const uint32 tilingList[] = {
		0x00000200, 0x1000010b,
		0, 0x1000010c,								// one tile per block
		(kTilesX - 1) << 24 | (kTilesY - 1) << 8, 0x10000109,
		kTilesX, 0x30000000,						// blocks per row
		va + kBlockTable, 0x28000000 | (kTilesX * kTilesY - 1) | 1,
		0, 0x50000000								// end
	};
	memcpy(scene + kTilingList / 4, tilingList, sizeof(tilingList));
	for (uint32 i = 0; i < kTilesX * kTilesY; i++)
		scene[kBlockTable / 4 + i] = va + kBlocks + i * kBlockSize;

	// one list per PP, for frames without the load balancer
	for (uint32 pp = 0; pp < 3; pp++) {
		uint32* list = scene + (kTileLists + pp * 0x200) / 4;
		for (uint32 i = pp; i < kTilesX * kTilesY; i += 3) {
			uint32 block = va + kBlocks + i * kBlockSize;
			*list++ = 0;
			*list++ = 0xb8000000 | i % kTilesX | i / kTilesX << 8;
			*list++ = 0xe0000002 | (block >> 3 & ~0xe0000003);
			*list++ = 0xb0000000;
		}
		*list++ = 0;
		*list++ = 0xbc000000;
	}
	if (cached) {
		check(sync_buffer(client.fd, client.scene.handle, LIMA_GEM_WAIT_WRITE)
				== B_OK
			&& sync_buffer(client.fd, client.image.handle, LIMA_GEM_WAIT_WRITE)
				== B_OK, "GEM_SYNC after writing");
	}
	return client;
}


static uint64
submit(client& client, uint32 pipe, const void* frame, uint32 size,
	uint32 lastHandle = 0)
{
	drm_lima_gem_submit_bo buffers[] = {
		{ client.scene.handle, LIMA_SUBMIT_BO_READ | LIMA_SUBMIT_BO_WRITE },
		{ client.heap.handle, LIMA_SUBMIT_BO_READ | LIMA_SUBMIT_BO_WRITE },
		{ lastHandle != 0 ? lastHandle : client.image.handle,
			LIMA_SUBMIT_BO_WRITE },
	};
	lima_haiku_gem_submit request = {};
	request.submit.pipe = pipe;
	request.submit.nr_bos = 3;
	request.submit.bos = (addr_t)buffers;
	request.submit.frame = (addr_t)frame;
	request.submit.frame_size = size;
	if (ioctl(client.fd, LIMA_HAIKU_GEM_SUBMIT, &request, sizeof(request)) != 0)
		return 0;
	return request.fence;
}


static uint64
submit_gp(client& client, uint32 listAddress)
{
	drm_lima_gp_frame frame = {};
	frame.frame[2] = listAddress;
	frame.frame[3] = listAddress + 6 * 8;
	frame.frame[4] = client.heap.va;
	frame.frame[5] = client.heap.va + kHeapSize;
	return submit(client, LIMA_PIPE_GP, &frame, sizeof(frame));
}


static uint64
submit_pp(client& client, uint32 colour, bool balance, uint32 imageAddress)
{
	drm_lima_m450_pp_frame frame = {};
	uint32* f = frame.frame;
	f[1] = client.scene.va + kState;
	f[3] = 0x2;
	f[4] = 0xffffff;
	f[6] = f[7] = f[8] = f[9] = colour;
	f[10] = kWidth - 1;
	f[11] = kHeight - 1;
	f[16] = 1;
	f[17] = kHeight * 2 - 1;
	f[18] = 0x77;
	f[19] = 1;
	f[21] = 0xe0c;
	f[22] = 0x8888;
	frame.num_pp = 3;
	frame.wb[0] = 2;
	frame.wb[1] = imageAddress;
	frame.wb[2] = 3;
	frame.wb[5] = kWidth * 4 / 8;
	frame.wb[6] = 0x4;
		// red in the lowest byte, as in the clear colour

	if (balance) {
		frame.use_dlbu = 1;
		frame.dlbu_regs[0] = client.scene.va + kBlocks;
		frame.dlbu_regs[1] = (kTilesY - 1) << 16 | (kTilesX - 1);
		frame.dlbu_regs[2] = 2 << 28;
		frame.dlbu_regs[3] = (kTilesY - 1) << 24 | (kTilesX - 1) << 16;
	} else {
		for (uint32 i = 0; i < 3; i++) {
			frame.plbu_array_address[i]
				= client.scene.va + kTileLists + i * 0x200;
		}
	}
	return submit(client, LIMA_PIPE_PP, &frame, sizeof(frame));
}


static uint64
submit_frame(client& client, uint32 colour, bool balance)
{
	if (submit_gp(client, client.scene.va + kTilingList) == 0)
		return 0;
	return submit_pp(client, colour, balance, client.image.va + kGuard);
}


/*!	Waits for a job; returns how many jobs of the client have failed, or -1. */
static int32
wait_for(client& client, uint64 fence)
{
	lima_haiku_fence_wait request = { fence, INT64_MAX, 0, 0 };
	if (!check(fence != 0, "submit")
		|| !check(ioctl(client.fd, LIMA_HAIKU_FENCE_WAIT, &request,
			sizeof(request)) == 0, "FENCE_WAIT")) {
		return -1;
	}
	return request.failed_jobs;
}


static void
check_image(client& client, uint32 colour, const char* what)
{
	if (client.cached) {
		check(sync_buffer(client.fd, client.image.handle, LIMA_GEM_WAIT_READ)
			== B_OK, "GEM_SYNC before reading");
	}
	const uint32* image = client.image.memory;
	uint32 wrong = 0;
	uint32 first = 0;
	for (uint32 i = 0; i < kImageSize / 4; i++) {
		if (image[kGuard / 4 + i] != colour && wrong++ == 0)
			first = i;
	}
	if (wrong != 0) {
		printf("FAILED: %s: %" B_PRIu32 " pixels are not %#" B_PRIx32
			", the first at %" B_PRIu32 ", %" B_PRIu32 " is %#" B_PRIx32 "\n",
			what, wrong, colour, first % kWidth, first / kWidth,
			image[kGuard / 4 + first]);
		sFailures++;
	}

	bool guards = true;
	for (uint32 i = 0; i < kGuard / 4; i++) {
		guards &= image[i] == kGuardValue
			&& image[(kGuard + kImageSize) / 4 + i] == kGuardValue;
	}
	check(guards, "the memory around the image is as it was");
}


static void
test_frame(client& client, uint32 colour, bool balance, const char* what,
	int32 failedBefore = 0)
{
	printf("%s\n", what);
	fflush(stdout);
	check(wait_for(client, submit_frame(client, colour, balance))
		== failedBefore, "both jobs of the frame end well");
	check_image(client, colour, what);
}


/*!	Without GEM_SYNC the CPU would see older frames that are in its caches,
	and the GPU would not see the lists. An emulator does not show that.
*/
static void
test_cached(client& uncached)
{
	client client = create_client(true);
	for (uint32 i = 0; i < 20; i++) {
		test_frame(client, 0xff123456 + i * 0x010203, (i & 1) != 0,
			"frame in a cached buffer");
	}

	struct client* clients[] = { &uncached, &client };
	for (uint32 i = 0; i < 2; i++) {
		bigtime_t start = system_time();
		volatile uint32 sum = 0;
		for (uint32 round = 0; round < 100; round++) {
			sync_buffer(clients[i]->fd, clients[i]->image.handle,
				LIMA_GEM_WAIT_READ);
			for (uint32 j = 0; j < kImageSize / 4; j++)
				sum += clients[i]->image.memory[kGuard / 4 + j];
		}
		printf("%s: %" B_PRIdBIGTIME " us to sync and read 2.4 MB\n",
			i == 0 ? "uncached" : "cached", system_time() - start);
	}
	close(client.fd);
}


static void
test_refused(client& client)
{
	drm_lima_gp_frame gp = {};
	check(submit(client, LIMA_PIPE_GP, &gp, sizeof(gp)) == 0,
		"a GP job without lists is refused");
	gp.frame[1] = 8;
	check(submit(client, LIMA_PIPE_GP, &gp, sizeof(gp) - 4) == 0,
		"a frame of the wrong size is refused");
	check(submit(client, LIMA_PIPE_GP, &gp, sizeof(gp), 9999) == 0,
		"a job with an unknown buffer is refused");
	gp.frame[0] = 16;
	check(submit(client, LIMA_PIPE_GP, &gp, sizeof(gp)) == 0,
		"a list that ends before its start is refused");
	drm_lima_m450_pp_frame pp = {};
	check(submit(client, LIMA_PIPE_PP, &pp, sizeof(pp)) == 0,
		"a PP job without PPs is refused");
	pp.num_pp = 4;
	check(submit(client, LIMA_PIPE_PP, &pp, sizeof(pp)) == 0,
		"a PP job with 4 PPs is refused");
	check(submit(client, 2, &pp, sizeof(pp)) == 0,
		"an unknown kind of job is refused");

	drm_lima_gem_create create = { 0xffffffff, 0, 0, 0 };
	check(ioctl(client.fd, LIMA_HAIKU_GEM_CREATE, &create, sizeof(create)) != 0,
		"a buffer of 4 GB is refused");
	create.size = kGuard;
	create.flags = LIMA_BO_FLAG_HEAP | LIMA_HAIKU_BO_CACHED;
	check(ioctl(client.fd, LIMA_HAIKU_GEM_CREATE, &create, sizeof(create)) != 0,
		"a cached heap is refused");
	check(sync_buffer(client.fd, 9999, LIMA_GEM_WAIT_READ) == B_BAD_VALUE,
		"GEM_SYNC of an unknown buffer is refused");
	check(sync_buffer(client.fd, client.image.handle, 0) == B_BAD_VALUE
			&& sync_buffer(client.fd, client.image.handle, 4) == B_BAD_VALUE,
		"GEM_SYNC with an unknown op is refused");
	check(sync_buffer(client.fd, client.image.handle, LIMA_GEM_WAIT_READ)
		== B_OK, "GEM_SYNC of an uncached buffer does nothing");
	create.flags = 0;
	create.size = 0;
	check(ioctl(client.fd, LIMA_HAIKU_GEM_CREATE, &create, sizeof(create)) != 0,
		"an empty buffer is refused");
	drm_lima_gem_info info = { client.heap.handle, 0, 0 };
	check(ioctl(client.fd, LIMA_HAIKU_GEM_MMAP, &info, sizeof(info)) != 0,
		"mapping a heap is refused");
	lima_haiku_fence_wait wait = { UINT64_MAX, INT64_MAX, 0, 0 };
	check(ioctl(client.fd, LIMA_HAIKU_FENCE_WAIT, &wait, sizeof(wait)) != 0,
		"a fence from the future is refused");
}


int
main()
{
	// A pattern in memory that the GPU has no business with
	const size_t kPatternSize = 16 * 1024 * 1024;
	uint32* pattern = (uint32*)malloc(kPatternSize);
	if (pattern == NULL)
		return 1;
	for (size_t i = 0; i < kPatternSize / 4; i++)
		pattern[i] = i * 0x9e3779b1;

	sync();
		// in case the GPU hangs the system
	client one = create_client();
	client two = create_client();
	test_refused(one);

	test_frame(one, 0xff102030, false, "frame with a tile list per PP");
	test_frame(one, 0xff405060, true, "frame with the load balancer");
	test_frame(two, 0xff708090, true, "frame of a second client");
	check_image(one, 0xff405060, "the first client's image after it");
	test_cached(one);

	printf("300 frames of two clients\n");
	fflush(stdout);
	bigtime_t start = system_time();
	for (uint32 i = 0; i < 300; i += 2) {
		uint64 first = submit_frame(one, 0xff000000 | i, (i & 2) != 0);
		uint64 second = submit_frame(two, 0xffff0000 | i, (i & 4) != 0);
		check(wait_for(one, first) == 0 && wait_for(two, second) == 0,
			"the jobs end well");
		check_image(one, 0xff000000 | i, "client 1");
		check_image(two, 0xffff0000 | i, "client 2");
		if (sFailures > 10)
			break;
	}
	printf("%" B_PRIdBIGTIME " us per frame\n", (system_time() - start) / 300);

	int32 failed = 0;
	for (uint32 i = 0; i < 5; i++) {
		printf("page faults, round %" B_PRIu32 "\n", i);
		fflush(stdout);
		check(wait_for(one, submit_gp(one, kNowhere)) == ++failed,
			"a GP job that reads outside its buffers fails");
		test_frame(two, 0xff0000aa + i, true, "frame of the other client");
		test_frame(one, 0xff00aa00 + i, true, "frame after the GP's fault",
			failed);
		check(wait_for(one, submit_pp(one, 0xffbadbad, true, kNowhere))
			== ++failed, "a PP job that writes outside its buffers fails");
		check(wait_for(one, submit_pp(one, 0xffbadbad, false, kNowhere))
			== ++failed, "a PP job with lists that does so fails");
		check_image(one, 0xff00aa00 + i, "the image after the PPs' faults");
		test_frame(one, 0xff00bb00 + i, false, "frame after the PPs' faults",
			failed);
	}

	// The jobs keep their buffers.
	printf("closing buffers in use\n");
	fflush(stdout);
	for (uint32 i = 0; i < 20; i++) {
		client three = create_client();
		uint64 fence = 0;
		for (uint32 j = 0; j < 8; j++)
			fence = submit_frame(three, 0xff123400 + j, true);
		drm_lima_gem_wait wait = { three.image.handle, LIMA_GEM_WAIT_READ,
			system_time() * 1000 + 2000000000 };
		if (i % 2 == 0) {
			check(ioctl(three.fd, LIMA_HAIKU_GEM_WAIT, &wait, sizeof(wait))
				== 0, "GEM_WAIT");
			check_image(three, 0xff123407, "the image after GEM_WAIT");
		}
		close_buffer(three.fd, three.scene);
		close_buffer(three.fd, three.heap);
		close_buffer(three.fd, three.image);
		if (i % 4 < 2)
			check(wait_for(three, fence) == 0, "the jobs end well");
		close(three.fd);
			// with jobs queued, in half of the rounds
	}
	test_frame(two, 0xffabcdef, true, "last frame");

	size_t changed = 0;
	for (size_t i = 0; i < kPatternSize / 4; i++)
		changed += pattern[i] != (uint32)(i * 0x9e3779b1);
	check(changed == 0, "other memory is as it was");
	close(one.fd);
	close(two.fd);

	printf("%s\n", sFailures == 0 ? "all tests passed" : "there were failures");
	return sFailures == 0 ? 0 : 1;
}
