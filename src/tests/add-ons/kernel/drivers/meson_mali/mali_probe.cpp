/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Powers the Mali-450 of the Amlogic S905X up and down a few times and checks
	what the meson_mali driver says about it.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <lima/lima_haiku.h>


static const int kRounds = 10;
static int sFailures;


static void
check(bool ok, const char* what)
{
	if (!ok) {
		printf("FAILED: %s\n", what);
		sFailures++;
	}
}


static uint64
get_param(int fd, uint32 param)
{
	drm_lima_get_param request = { param, 0, 0 };
	check(ioctl(fd, LIMA_HAIKU_GET_PARAM, &request, sizeof(request)) == 0,
		"GET_PARAM");
	return request.value;
}


static void
check_refused(int fd, uint32 param, uint32 pad, size_t length)
{
	drm_lima_get_param request = { param, pad, 0 };
	check(ioctl(fd, LIMA_HAIKU_GET_PARAM, &request, length) != 0,
		"a wrong request is refused");
}


int
main()
{
	// If the GPU hangs the system, this line is the last one.
	printf("powering the GPU up\n");
	fflush(stdout);
	sync();

	uint64 gpVersion = 0;
	uint64 ppVersion = 0;
	for (int i = 0; i < kRounds; i++) {
		int fd = open(LIMA_HAIKU_DEVICE_PATH, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			printf("FAILED: %s, round %d: %s\n", LIMA_HAIKU_DEVICE_PATH, i,
				strerror(errno));
			return 1;
		}

		uint64 gp = get_param(fd, DRM_LIMA_PARAM_GP_VERSION);
		uint64 pp = get_param(fd, DRM_LIMA_PARAM_PP_VERSION);
		if (i == 0) {
			gpVersion = gp;
			ppVersion = pp;
			printf("GP version %#" B_PRIx64 ", PP version %#" B_PRIx64 ", %"
				B_PRIu64 " PPs\n", gp, pp,
				get_param(fd, DRM_LIMA_PARAM_NUM_PP));
			check_refused(fd, DRM_LIMA_PARAM_PP_VERSION + 1, 0,
				sizeof(drm_lima_get_param));
			check_refused(fd, DRM_LIMA_PARAM_GPU_ID, 1,
				sizeof(drm_lima_get_param));
			check_refused(fd, DRM_LIMA_PARAM_GPU_ID, 0, 8);
		}
		check(get_param(fd, DRM_LIMA_PARAM_GPU_ID)
			== DRM_LIMA_PARAM_GPU_ID_MALI450, "the GPU is a Mali-450");
		check(get_param(fd, DRM_LIMA_PARAM_NUM_PP) == 3, "3 PPs");
		check(gp == gpVersion && pp == ppVersion, "the same versions again");
		close(fd);
	}

	printf("%s\n", sFailures == 0 ? "all tests passed" : "there were failures");
	return sFailures == 0 ? 0 : 1;
}
