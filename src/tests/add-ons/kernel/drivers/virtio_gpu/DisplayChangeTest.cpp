/*
 * Copyright 2026, the RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Prints the display sizes the host asks for, such as that of the window of a
	virtual machine. With "--follow", the screen gets each of them.
	Build with: g++ DisplayChangeTest.cpp -o DisplayChangeTest -lbe
		-I headers/private/graphics/virtio -I headers/private/graphics/common
*/

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Screen.h>

#include <virtio_info.h>


static status_t
wait_for_change(int device, virtio_gpu_display_change& change,
	bigtime_t timeout)
{
	change.timeout = timeout;
	if (ioctl(device, VIRTIO_GPU_WAIT_DISPLAY_CHANGE, &change,
			sizeof(change)) != 0)
		return errno;
	return B_OK;
}


static status_t
set_size(uint32 width, uint32 height)
{
	BScreen screen;
	display_mode mode;
	status_t status = screen.GetMode(&mode);
	if (status != B_OK)
		return status;

	mode.timing.h_display = width;
	mode.timing.h_sync_start = width + 16;
	mode.timing.h_sync_end = width + 48;
	mode.timing.h_total = width + 160;
	mode.timing.v_display = height;
	mode.timing.v_sync_start = height + 3;
	mode.timing.v_sync_end = height + 8;
	mode.timing.v_total = height + 30;
	mode.timing.pixel_clock = mode.timing.h_total * mode.timing.v_total * 60
		/ 1000;
	mode.virtual_width = width;
	mode.virtual_height = height;
	return screen.SetMode(&mode);
}


int
main(int argc, char** argv)
{
	const bool follow = argc > 1 && strcmp(argv[1], "--follow") == 0;
	int device = open("/dev/graphics/virtio/0", O_RDWR | O_CLOEXEC);
	if (device < 0) {
		fprintf(stderr, "no virtio display: %s\n", strerror(errno));
		return 1;
	}

	BApplication app("application/x-vnd.RenkuOS-DisplayChangeTest");

	// The first call answers at once. After it, nothing has changed.
	virtio_gpu_display_change change = {-1};
	status_t status = wait_for_change(device, change, -1);
	if (status != B_OK) {
		fprintf(stderr, "waiting failed: %s\n", strerror(status));
		return 1;
	}
	virtio_gpu_display_change none = change;
	const bigtime_t start = system_time();
	status = wait_for_change(device, none, 200000);
	const bigtime_t time = system_time() - start;
	if (status != B_TIMED_OUT || time < 190000) {
		fprintf(stderr, "waiting without a change: %s after %" B_PRIdBIGTIME
			" us\n", strerror(status), time);
		return 1;
	}

	while (true) {
		printf("change %" B_PRId32 ": %" B_PRIu32 " x %" B_PRIu32, change.change,
			change.width, change.height);
		if (follow && change.width > 0 && change.height > 0)
			printf(", set: %s", strerror(set_size(change.width, change.height)));
		printf("\n");
		fflush(stdout);

		do {
			status = wait_for_change(device, change, -1);
		} while (status == B_INTERRUPTED);
		if (status != B_OK) {
			fprintf(stderr, "waiting failed: %s\n", strerror(status));
			return 1;
		}
	}
}
