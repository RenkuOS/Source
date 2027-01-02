/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*	Makes the bcm2711_v3d driver reset the core, on the Raspberry Pi 4:
		v3d_reset_test fault <count>    TFU jobs that write to an unmapped
		                                GPU address (an MMU fault)
		v3d_reset_test timeout <count>  control list jobs whose binner list
		                                halts at once, so the bin phase can
		                                only end by its deadline (3 s)
		v3d_reset_test queue            the limits on jobs in flight (64 per
		                                file, 256 in all), and that closing
		                                a file does not wait for the jobs
		                                queued before its own
	Every job must fail, the reset counters must grow by exactly one (the
	client's own and the global one, not another client's), and the device
	must stay usable. Stops at the first job that does not behave so, or
	when the device is lost.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <graphics/v3d/v3d_drm.h>
#include <graphics/v3d/v3d_haiku.h>


static const uint32 kUnmapped = 0xf0000000;
	// far above what first fit hands out in this test


static uint64
param(int fd, uint32 which)
{
	drm_v3d_get_param request = {};
	request.param = which;
	if (ioctl(fd, V3D_HAIKU_GET_PARAM, &request, sizeof(request)) != 0)
		return ~(uint64)0;
	return request.value;
}


static bool
create_buffer(int fd, uint32 size, uint32& handle, uint32& offset)
{
	drm_v3d_create_bo create = {};
	create.size = size;
	if (ioctl(fd, V3D_HAIKU_CREATE_BO, &create, sizeof(create)) != 0)
		return false;
	handle = create.handle;
	offset = create.offset;
	return true;
}


/*!	A client with what a job needs: a zero-filled buffer (a list of Halt
	packets, or an image) and a second one to convert that into.
*/
struct Client {
	int		fd;
	uint32	handles[2];
	uint32	offsets[2];

	bool Open()
	{
		fd = open(V3D_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
		return fd >= 0
			&& create_buffer(fd, 64 * 64 * 4 + 8192, handles[0], offsets[0])
			&& create_buffer(fd, 64 * 64 * 4 + 4096, handles[1], offsets[1]);
	}

	// a control list job that ends only by the bin deadline (3 s)
	int SubmitTimeout()
	{
		drm_v3d_submit_cl cl = {};
		cl.bcl_start = offsets[0];
		cl.bcl_end = offsets[0] + 4096;
		cl.rcl_start = offsets[0] + 4096;
		cl.rcl_end = offsets[0] + 8192;
		cl.bo_handles = (uint64)(addr_t)&handles[0];
		cl.bo_handle_count = 1;
		return ioctl(fd, V3D_HAIKU_SUBMIT_CL, &cl, sizeof(cl)) == 0
			? B_OK : errno;
	}

	// a TFU job that succeeds quickly
	int SubmitTfu()
	{
		drm_v3d_submit_tfu tfu = {};
		tfu.iia = offsets[0];
		tfu.iis = 64;
		tfu.icfg = 4 << 9;
		tfu.ioa = offsets[1] | 6 << 3;
		tfu.ios = 64 << 16 | 64;
		tfu.bo_handles[0] = handles[1];
		tfu.bo_handles[1] = handles[0];
		return ioctl(fd, V3D_HAIKU_SUBMIT_TFU, &tfu, sizeof(tfu)) == 0
			? B_OK : errno;
	}

	bool Wait()
	{
		drm_v3d_wait_bo wait = {};
		wait.handle = handles[0];
		wait.timeout_ns = 60000000000LL;
		return ioctl(fd, V3D_HAIKU_WAIT_BO, &wait, sizeof(wait)) == 0;
	}
};


/*!	Fills the job limits behind a timed-out job: 64 for each of four files,
	then none for a fifth.
*/
static bool
fill_job_limits()
{
	Client clients[5];
	int accepted[5] = {};
	int last[5] = {};
	for (int i = 0; i < 5; i++) {
		if (!clients[i].Open()) {
			printf("FAIL: open client %d\n", i);
			return false;
		}
	}
	last[0] = clients[0].SubmitTimeout();
	if (last[0] == B_OK)
		accepted[0]++;
	for (int i = 0; i < 5; i++) {
		while (accepted[i] < 1000 && (last[i] = clients[i].SubmitTfu()) == B_OK)
			accepted[i]++;
	}
	printf("jobs accepted: %d %d %d %d %d, then: %s / %s\n", accepted[0],
		accepted[1], accepted[2], accepted[3], accepted[4], strerror(last[0]),
		strerror(last[4]));
	bool ok = accepted[0] == 64 && accepted[1] == 64 && accepted[2] == 64
		&& accepted[3] == 64 && accepted[4] == 0;
	for (int i = 0; i < 5; i++)
		ok &= last[i] == B_WOULD_BLOCK;
	for (int i = 0; i < 4; i++)
		ok &= clients[i].Wait();
	for (int i = 0; i < 5; i++)
		close(clients[i].fd);
	return ok;
}


static int
test_queue()
{
	bool ok = fill_job_limits();
	printf("%s: 64 jobs per file, 256 in all\n", ok ? "PASS" : "FAIL");

	// a file closed while its job waits behind another client's three
	// timed-out jobs
	Client slow, closing;
	bool opened = slow.Open() && closing.Open();
	bool queued = opened && slow.SubmitTimeout() == B_OK
		&& slow.SubmitTimeout() == B_OK && slow.SubmitTimeout() == B_OK
		&& closing.SubmitTfu() == B_OK;
	bigtime_t start = system_time();
	close(closing.fd);
	bigtime_t closeTime = system_time() - start;
	bool slowDone = queued && slow.Wait();
	bigtime_t slowTime = system_time() - start;
	close(slow.fd);
	bool closeOk = queued && slowDone && closeTime < 100000
		&& slowTime > 5000000;
	printf("%s: close took %lld us while the jobs before it took %lld ms\n",
		closeOk ? "PASS" : "FAIL", (long long)closeTime,
		(long long)(slowTime / 1000));

	// the counters went back to 0, also for the closed file's job
	bool again = fill_job_limits();
	printf("%s: the limits are free again\n", again ? "PASS" : "FAIL");

	ok &= closeOk && again;
	printf("%s\n", ok ? "QUEUE TEST PASSED" : "QUEUE TEST FAILED");
	return ok ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "queue") == 0)
		return test_queue();
	if (argc != 3 || (strcmp(argv[1], "fault") != 0
			&& strcmp(argv[1], "timeout") != 0)) {
		fprintf(stderr, "usage: %s fault|timeout <count> | queue\n",
			argv[0]);
		return 2;
	}
	bool fault = strcmp(argv[1], "fault") == 0;
	int count = atoi(argv[2]);

	int fd = open(V3D_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
	int other = open(V3D_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
	if (fd < 0 || other < 0) {
		printf("FAIL: open: %s\n", strerror(errno));
		return 1;
	}

	// a zero-filled buffer: the image source, or a list of Halt packets
	uint32 handle, offset;
	if (!create_buffer(fd, 64 * 64 * 4 + 4096, handle, offset)) {
		printf("FAIL: create a buffer: %s\n", strerror(errno));
		return 1;
	}
	v3d_haiku_handle sync = {};
	if (ioctl(fd, V3D_HAIKU_SYNC_CREATE, &sync, sizeof(sync)) != 0) {
		printf("FAIL: create a sync object\n");
		return 1;
	}

	uint64 global = param(fd, DRM_V3D_PARAM_GLOBAL_RESET_COUNTER);
	uint64 own = param(fd, DRM_V3D_PARAM_CONTEXT_RESET_COUNTER);
	uint64 otherOwn = param(other, DRM_V3D_PARAM_CONTEXT_RESET_COUNTER);
	bigtime_t start = system_time();
	int done = 0;
	for (; done < count; done++) {
		int result;
		if (fault) {
			drm_v3d_submit_tfu tfu = {};
			tfu.iia = offset;
			tfu.iis = 64;
			tfu.icfg = 4 << 9;				// raster in, RGBA8
			tfu.ioa = kUnmapped | 6 << 3;	// UIF out, nowhere
			tfu.ios = 64 << 16 | 64;
			tfu.bo_handles[0] = handle;
			tfu.out_sync = sync.handle;
			result = ioctl(fd, V3D_HAIKU_SUBMIT_TFU, &tfu, sizeof(tfu));
		} else {
			drm_v3d_submit_cl cl = {};
			cl.bcl_start = offset;
			cl.bcl_end = offset + 4096;
			cl.rcl_start = offset + 4096;
			cl.rcl_end = offset + 8192;
			cl.bo_handles = (uint64)(addr_t)&handle;
			cl.bo_handle_count = 1;
			cl.out_sync = sync.handle;
			result = ioctl(fd, V3D_HAIKU_SUBMIT_CL, &cl, sizeof(cl));
		}
		if (result != 0) {
			printf("FAIL: submit %d: %s\n", done, strerror(errno));
			break;
		}

		v3d_haiku_sync wait = {};
		wait.handle = sync.handle;
		wait.timeout_ns = 10000000000LL;
		if (ioctl(fd, V3D_HAIKU_SYNC_WAIT, &wait, sizeof(wait)) != 0) {
			printf("FAIL: job %d did not end: %s\n", done, strerror(errno));
			break;
		}

		uint64 nowGlobal = param(fd, DRM_V3D_PARAM_GLOBAL_RESET_COUNTER);
		uint64 nowOwn = param(fd, DRM_V3D_PARAM_CONTEXT_RESET_COUNTER);
		if (nowGlobal != global + 1 || nowOwn != own + 1) {
			printf("FAIL: job %d: reset counters %llu/%llu, expected "
				"%llu/%llu\n", done, (unsigned long long)nowGlobal,
				(unsigned long long)nowOwn, (unsigned long long)global + 1,
				(unsigned long long)own + 1);
			break;
		}
		global = nowGlobal;
		own = nowOwn;
	}
	bigtime_t elapsed = system_time() - start;

	bool otherInnocent = param(other, DRM_V3D_PARAM_CONTEXT_RESET_COUNTER)
		== otherOwn;
	// usable afterwards: a buffer, and the identity read from the core
	uint32 h2, o2;
	bool usable = create_buffer(fd, 4096, h2, o2)
		&& param(fd, DRM_V3D_PARAM_V3D_HUB_IDENT1) != ~(uint64)0;

	printf("%s: %d of %d jobs reset the core (%lld ms each), global resets "
		"%llu; other client innocent: %s; device usable: %s\n", argv[1], done,
		count, done > 0 ? (long long)(elapsed / done / 1000) : 0LL,
		(unsigned long long)global, otherInnocent ? "yes" : "NO",
		usable ? "yes" : "NO");
	bool ok = done == count && otherInnocent && usable;
	printf("%s\n", ok ? "RESET TEST PASSED" : "RESET TEST FAILED");
	return ok ? 0 : 1;
}
