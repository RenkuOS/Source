/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*	Requests the bcm2711_v3d driver must refuse, on the Raspberry Pi 4:
	wrong lengths, reserved fields and unknown flags, the import of memory,
	a wait for a job the client did not submit, and the limits on locked
	buffer memory (a quarter of the RAM per team, half for all) and on sync
	objects (65536 per open file). Locks up to half of the RAM for a few
	seconds (forks two children for that). Run: v3d_limits_test
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <graphics/v3d/v3d_drm.h>
#include <graphics/v3d/v3d_haiku.h>


static int sFailures = 0;
static int sChecks = 0;


static void
check(bool ok, const char* what)
{
	sChecks++;
	if (!ok)
		sFailures++;
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}


static int
open_device()
{
	return open(V3D_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
}


/*!	The error of a request, or B_OK. */
template<typename Type>
static status_t
request(int fd, uint32 op, Type& data, size_t length = sizeof(Type))
{
	return ioctl(fd, op, &data, length) == 0 ? B_OK : errno;
}


/*!	Creates buffers of \a size bytes on \a fd until the driver refuses;
	returns how many bytes it created and the error it gave then.
*/
static uint64
fill(int fd, uint32 size, status_t& _error)
{
	uint64 total = 0;
	for (int i = 0; i < 1024; i++) {
		drm_v3d_create_bo create = {};
		create.size = size;
		_error = request(fd, V3D_HAIKU_CREATE_BO, create);
		if (_error != B_OK)
			return total;
		total += size;
	}
	return total;
}


int
main()
{
	int fd = open_device();
	if (fd < 0) {
		printf("FAIL: open %s: %s\n", V3D_HAIKU_DEVICE_PATH, strerror(errno));
		return 1;
	}

	// lengths and reserved fields
	drm_v3d_get_param param = {};
	param.param = DRM_V3D_PARAM_V3D_HUB_IDENT1;
	check(request(fd, V3D_HAIKU_GET_PARAM, param) == B_OK, "GET_PARAM");
	check(request(fd, V3D_HAIKU_GET_PARAM, param, sizeof(param) - 4)
		== B_BAD_VALUE, "a request of the wrong length");
	param.pad = 1;
	check(request(fd, V3D_HAIKU_GET_PARAM, param) == B_BAD_VALUE,
		"GET_PARAM with pad set");

	drm_v3d_create_bo create = {};
	create.size = 4096;
	create.flags = 0x1;
	check(request(fd, V3D_HAIKU_CREATE_BO, create) == B_BAD_VALUE,
		"CREATE_BO with an unknown flag");
	create.flags = 0;
	check(request(fd, V3D_HAIKU_CREATE_BO, create) == B_OK, "CREATE_BO");

	drm_v3d_mmap_bo map = {};
	map.handle = create.handle;
	map.flags = 1;
	check(request(fd, V3D_HAIKU_MMAP_BO, map) == B_BAD_VALUE,
		"MMAP_BO with flags set");
	drm_v3d_wait_bo waitBo = {};
	waitBo.handle = create.handle;
	waitBo.pad = 1;
	check(request(fd, V3D_HAIKU_WAIT_BO, waitBo) == B_BAD_VALUE,
		"WAIT_BO with pad set");
	v3d_haiku_handle closeBo = { create.handle, 1 };
	check(request(fd, V3D_HAIKU_CLOSE_BO, closeBo) == B_BAD_VALUE,
		"CLOSE_BO with pad set");

	v3d_haiku_handle sync = { 0, 0x2 };
	check(request(fd, V3D_HAIKU_SYNC_CREATE, sync) == B_BAD_VALUE,
		"SYNC_CREATE with an unknown flag");
	sync.pad = 0;
	check(request(fd, V3D_HAIKU_SYNC_CREATE, sync) == B_OK, "SYNC_CREATE");
	v3d_haiku_sync state = { sync.handle, 0, 1, 0 };
	check(request(fd, V3D_HAIKU_SYNC_GET, state) == B_BAD_VALUE,
		"SYNC_GET with seqno set");
	state.seqno = 0;
	check(request(fd, V3D_HAIKU_SYNC_GET, state) == B_OK, "SYNC_GET");
	state = (v3d_haiku_sync){ sync.handle, 0, 0, 1000 };
	check(request(fd, V3D_HAIKU_SYNC_RESET, state) == B_BAD_VALUE,
		"SYNC_RESET with a timeout");
	state = (v3d_haiku_sync){ sync.handle, 0x2, 0, 0 };
	check(request(fd, V3D_HAIKU_SYNC_WAIT, state) == B_BAD_VALUE,
		"SYNC_WAIT with an unknown flag");
	state = (v3d_haiku_sync){ 5, 0, 1, 0 };
	check(request(fd, V3D_HAIKU_SEQNO_WAIT, state) == B_BAD_VALUE,
		"SEQNO_WAIT with a handle that is neither 0 nor the token");
	state = (v3d_haiku_sync){ 0, 0, 1000000, 0 };
	check(request(fd, V3D_HAIKU_SEQNO_WAIT, state) == B_BAD_VALUE,
		"SEQNO_WAIT for a job this client did not submit");

	drm_v3d_submit_tfu tfu = {};
	tfu.flags = 0x4;
	check(request(fd, V3D_HAIKU_SUBMIT_TFU, tfu) == B_BAD_VALUE,
		"SUBMIT_TFU with an unknown flag");
	drm_v3d_submit_cl cl = {};
	cl.rcl_start = 0x1000;
	cl.rcl_end = 0x1000;
	check(request(fd, V3D_HAIKU_SUBMIT_CL, cl) == B_BAD_VALUE,
		"SUBMIT_CL with an empty render list");
	drm_v3d_submit_csd csd = {};
	csd.pad = 1;
	check(request(fd, V3D_HAIKU_SUBMIT_CSD, csd) == B_BAD_VALUE,
		"SUBMIT_CSD with pad set");

	// no import of memory
	param = (drm_v3d_get_param){};
	param.param = V3D_HAIKU_PARAM_IMPORT_BO;
	check(request(fd, V3D_HAIKU_GET_PARAM, param) == B_OK
		&& param.value == 0, "the import capability is 0");
	uint64 importRequest[4] = {};
	check(request(fd, V3D_HAIKU_IMPORT_BO, importRequest) == B_NOT_SUPPORTED,
		"IMPORT_BO is not supported");

	// locked memory: a quarter of the RAM per team (all its files), half
	// for all teams
	system_info info;
	get_system_info(&info);
	uint64 ram = (uint64)info.max_pages * B_PAGE_SIZE;
	const uint32 kChunk = 32 << 20;
	status_t error;
	uint64 first = fill(fd, kChunk, error);
	printf("team, file 1: %llu MiB, then %s (RAM %llu MiB)\n",
		(unsigned long long)(first >> 20), strerror(error),
		(unsigned long long)(ram >> 20));
	check(error == B_NO_MEMORY && first + 4096 <= ram / 4
		&& first + kChunk + 4096 > ram / 4,
		"a team locks up to a quarter of the RAM");

	int second = open_device();
	uint64 same = fill(second, kChunk, error);
	check(error == B_NO_MEMORY && same == 0,
		"a second file of the same team shares that quarter");
	close(second);

	// another team (a child) gets its own quarter, and keeps it while a
	// third team finds the global half used up
	int toParent[2], toChild[2];
	pipe(toParent);
	pipe(toChild);
	pid_t child = fork();
	if (child == 0) {
		int own = open_device();
		uint64 bytes = fill(own, kChunk, error);
		write(toParent[1], &bytes, sizeof(bytes));
		char go;
		read(toChild[0], &go, 1);
		_exit(0);
	}
	uint64 childBytes = 0;
	read(toParent[0], &childBytes, sizeof(childBytes));
	printf("team 2: %llu MiB\n", (unsigned long long)(childBytes >> 20));
	check(childBytes + kChunk > ram / 4 && childBytes <= ram / 4,
		"another team gets its own quarter");

	pid_t third = fork();
	if (third == 0) {
		int own = open_device();
		uint64 bytes = fill(own, kChunk, error);
		_exit(error == B_NO_MEMORY
			&& first + 4096 + childBytes + bytes + kChunk > ram / 2
			&& first + 4096 + childBytes + bytes <= ram / 2 ? 0 : 1);
	}
	int status = -1;
	waitpid(third, &status, 0);
	check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"all teams together lock up to half of the RAM");
	write(toChild[1], "x", 1);
	waitpid(child, &status, 0);
	close(fd);

	// sync objects
	fd = open_device();
	uint32 created = 0;
	for (; created < 70000; created++) {
		v3d_haiku_handle object = {};
		error = request(fd, V3D_HAIKU_SYNC_CREATE, object);
		if (error != B_OK)
			break;
	}
	printf("%u sync objects, then %s\n", created, strerror(error));
	check(created == 65536 && error == B_NO_MEMORY,
		"a client holds up to 65536 sync objects");
	close(fd);

	// the device still works after all this
	fd = open_device();
	create = (drm_v3d_create_bo){};
	create.size = 1 << 20;
	check(request(fd, V3D_HAIKU_CREATE_BO, create) == B_OK,
		"a buffer after the clients are gone");
	close(fd);

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
