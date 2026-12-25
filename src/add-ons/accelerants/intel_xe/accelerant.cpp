/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	intel_xe.accelerant: keeps the mode the firmware set and scans out
	either from a buffer the kernel driver owns (takeover) or from the
	firmware's own buffer (adopt). Structure follows the framebuffer
	accelerant. All hardware access is done by the kernel driver.
*/


#include "accelerant.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <AutoDeleterOS.h>


accelerant_info* gInfo;


static status_t
clone_frame_buffer(void)
{
	area_info info;
	if (ioctl(gInfo->device, INTEL_XE_CLONE_FRAME_BUFFER, &info,
			sizeof(info)) != 0)
		return B_ERROR;
	gInfo->frame_buffer_area = info.area;
	gInfo->frame_buffer = info.address;
	return B_OK;
}


//!	Common to the primary accelerant and its clones. Clones also map the
//!	frame buffer; the primary does that after the takeover, which may change
//!	which buffer is scanned out.
static status_t
init_common(int device, bool isClone)
{
	gInfo = (accelerant_info*)calloc(1, sizeof(accelerant_info));
	if (gInfo == NULL)
		return B_NO_MEMORY;
	MemoryDeleter infoDeleter(gInfo);

	gInfo->device = device;
	gInfo->is_clone = isClone;
	gInfo->mode_list_area = -1;
	gInfo->frame_buffer_area = -1;

	area_id sharedArea;
	if (ioctl(device, INTEL_XE_GET_PRIVATE_DATA, &sharedArea,
			sizeof(area_id)) != 0)
		return B_ERROR;

	AreaDeleter sharedDeleter(clone_area("intel_xe shared info",
		(void**)&gInfo->shared_info, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, sharedArea));
	if (sharedDeleter.Get() < B_OK)
		return sharedDeleter.Get();
	if (gInfo->shared_info->abi_version != INTEL_XE_ABI_VERSION)
		return B_BAD_VALUE;

	if (isClone && clone_frame_buffer() != B_OK)
		return B_ERROR;
			// the deleters release the shared info clone and gInfo

	gInfo->shared_info_area = sharedDeleter.Detach();
	infoDeleter.Detach();
	return B_OK;
}


static void
uninit_common(void)
{
	delete_area(gInfo->mode_list_area);
	delete_area(gInfo->frame_buffer_area);
	delete_area(gInfo->shared_info_area);

	if (gInfo->is_clone)
		close(gInfo->device);

	free(gInfo);
	gInfo = NULL;
}


/*!	Checks what the driver captured before anything is changed on screen;
	app_server falls back to the framebuffer driver if this fails.
*/
static bool
shared_info_sane(const intel_xe_shared_info& shared)
{
	const display_mode& mode = shared.current_mode;
	return mode.space == B_RGB32 && mode.virtual_width > 0
		&& mode.virtual_height > 0
		&& mode.timing.h_display == mode.virtual_width
		&& mode.timing.v_display == mode.virtual_height
		&& mode.timing.h_total > mode.timing.h_display
		&& mode.timing.v_total > mode.timing.v_display
		&& mode.timing.pixel_clock > 0
		&& shared.bytes_per_row == (uint32)mode.virtual_width * 4
		&& shared.frame_buffer_size
			>= shared.bytes_per_row * mode.virtual_height;
}


status_t
intel_xe_init_accelerant(int device)
{
	status_t status = init_common(device, false);
	if (status != B_OK)
		return status;

	if (!shared_info_sane(*gInfo->shared_info)) {
		syslog(LOG_ERR, "intel_xe.accelerant: unexpected mode from driver\n");
		uninit_common();
		return B_ERROR;
	}

	status = intel_xe_create_mode_list();
	if (status == B_OK)
		status = ioctl(device, INTEL_XE_TAKEOVER, NULL, 0) == 0 ? B_OK : errno;
	if (status == B_OK)
		status = clone_frame_buffer();
	if (status != B_OK) {
		syslog(LOG_ERR, "intel_xe.accelerant: takeover failed: %s\n",
			strerror(status));
		uninit_common();
		return status;
	}
	syslog(LOG_INFO, "intel_xe.accelerant: %s, frame buffer at 0x%" B_PRIx64
		"\n", gInfo->shared_info->scanout_mode == INTEL_XE_SCANOUT_ADOPT
			? "adopted the firmware frame buffer" : "took over the scanout",
		gInfo->shared_info->frame_buffer_physical);
	return B_OK;
}


ssize_t
intel_xe_accelerant_clone_info_size(void)
{
	return B_PATH_NAME_LENGTH;
}


void
intel_xe_get_accelerant_clone_info(void* data)
{
	ioctl(gInfo->device, INTEL_XE_GET_DEVICE_NAME, data, B_PATH_NAME_LENGTH);
}


status_t
intel_xe_clone_accelerant(void* data)
{
	char path[B_PATH_NAME_LENGTH];
	strlcpy(path, "/dev/", sizeof(path));
	strlcat(path, (const char*)data, sizeof(path));

	int fd = open(path, B_READ_WRITE);
	if (fd < 0)
		return errno;

	status_t status = init_common(fd, true);
	if (status != B_OK) {
		close(fd);
		return status;
	}

	gInfo->mode_list_area = clone_area("intel_xe cloned modes",
		(void**)&gInfo->mode_list, B_ANY_ADDRESS, B_READ_AREA,
		gInfo->shared_info->mode_list_area);
	if (gInfo->mode_list_area < B_OK) {
		status = gInfo->mode_list_area;
		uninit_common();
		return status;
	}
	return B_OK;
}


void
intel_xe_uninit_accelerant(void)
{
	uninit_common();
}


status_t
intel_xe_get_accelerant_device_info(accelerant_device_info* info)
{
	info->version = B_ACCELERANT_VERSION;
	strlcpy(info->name, "Intel Xe3-LPD display", sizeof(info->name));
	strlcpy(info->chipset, "Wildcat Lake", sizeof(info->chipset));
	strlcpy(info->serial_no, "None", sizeof(info->serial_no));
	info->memory = gInfo->shared_info->frame_buffer_size;
	info->dac_speed = gInfo->shared_info->current_mode.timing.pixel_clock / 1000;
	return B_OK;
}


sem_id
intel_xe_accelerant_retrace_semaphore(void)
{
	return -1;
}
