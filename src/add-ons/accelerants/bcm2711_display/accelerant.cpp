/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Accelerant for HDMI0 of the Raspberry Pi 4 (bcm2711_display). The
	kernel driver owns the display and the frame buffer; the modes are the
	monitor's EDID timings it can send, the monitor's preferred one first.
	No acceleration.
*/


#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Accelerant.h>
#include <OS.h>

#include <bcm2711_display_info.h>
#include <edid.h>


struct accelerant_info {
	int							device;
	bool						is_clone;
	area_id						shared_info_area;
	bcm2711_display_shared_info* shared_info;
	area_id						frame_buffer_area;
	void*						frame_buffer;
	uint32						frame_buffer_generation;
};

static accelerant_info* gInfo;


static float
refresh_rate(const display_mode& mode)
{
	return mode.timing.pixel_clock * 1000.0f
		/ ((uint32)mode.timing.h_total * mode.timing.v_total);
}


/*!	The mode of the list that has the size and color space of \a mode and
	the closest refresh rate, or -1. Screen preferences ask for refresh rates
	by changing the pixel clock.
*/
static int32
find_mode(const display_mode& mode)
{
	const bcm2711_display_shared_info& info = *gInfo->shared_info;
	if (mode.space != B_RGB32 || mode.timing.h_total == 0
		|| mode.timing.v_total == 0) {
		return -1;
	}

	int32 best = -1;
	float bestDiff = 0;
	for (uint32 i = 0; i < info.mode_count; i++) {
		const display_mode& candidate = info.modes[i];
		if (candidate.timing.h_display != mode.timing.h_display
			|| candidate.timing.v_display != mode.timing.v_display
			|| candidate.virtual_width != mode.virtual_width
			|| candidate.virtual_height != mode.virtual_height) {
			continue;
		}
		float diff = fabsf(refresh_rate(candidate) - refresh_rate(mode));
		if (best < 0 || diff < bestDiff) {
			best = i;
			bestDiff = diff;
		}
	}
	return best;
}


static status_t
map_frame_buffer()
{
	uint32 generation = gInfo->shared_info->frame_buffer_generation;
	area_info info;
	if (ioctl(gInfo->device, BCM2711_DISPLAY_CLONE_FRAME_BUFFER, &info,
			sizeof(info)) != 0) {
		return errno;
	}
	delete_area(gInfo->frame_buffer_area);
	gInfo->frame_buffer_area = info.area;
	gInfo->frame_buffer = info.address;
	gInfo->frame_buffer_generation = generation;
	return B_OK;
}


/*!	Common part of the primary accelerant and of its clones. */
static status_t
init_common(int device, bool isClone)
{
	gInfo = (accelerant_info*)calloc(1, sizeof(accelerant_info));
	if (gInfo == NULL)
		return B_NO_MEMORY;
	gInfo->device = device;
	gInfo->is_clone = isClone;
	gInfo->frame_buffer_area = -1;

	area_id sharedArea;
	status_t status = B_OK;
	if (ioctl(device, BCM2711_DISPLAY_GET_PRIVATE_DATA, &sharedArea,
			sizeof(sharedArea)) != 0) {
		status = errno;
	}
	if (status == B_OK) {
		gInfo->shared_info_area = clone_area("bcm2711 display shared info",
			(void**)&gInfo->shared_info, B_ANY_ADDRESS, B_READ_AREA,
			sharedArea);
		if (gInfo->shared_info_area < 0)
			status = gInfo->shared_info_area;
	}
	if (status == B_OK) {
		status = map_frame_buffer();
		if (status != B_OK)
			delete_area(gInfo->shared_info_area);
	}
	if (status != B_OK) {
		free(gInfo);
		gInfo = NULL;
	}
	return status;
}


//	#pragma mark - general


static status_t
bcm2711_init_accelerant(int device)
{
	return init_common(device, false);
}


static void
bcm2711_uninit_accelerant()
{
	delete_area(gInfo->frame_buffer_area);
	delete_area(gInfo->shared_info_area);
	// only a clone opened the device itself
	if (gInfo->is_clone)
		close(gInfo->device);
	free(gInfo);
	gInfo = NULL;
}


static ssize_t
bcm2711_accelerant_clone_info_size()
{
	return B_PATH_NAME_LENGTH;
}


static void
bcm2711_get_accelerant_clone_info(void* info)
{
	strlcpy((char*)info, "/dev/" BCM2711_DISPLAY_DEVICE_NAME,
		B_PATH_NAME_LENGTH);
}


static status_t
bcm2711_clone_accelerant(void* info)
{
	int device = open((const char*)info, B_READ_WRITE);
	if (device < 0)
		return errno;
	status_t status = init_common(device, true);
	if (status != B_OK)
		close(device);
	return status;
}


static status_t
bcm2711_get_accelerant_device_info(accelerant_device_info* info)
{
	info->version = B_ACCELERANT_VERSION;
	strlcpy(info->name, "Raspberry Pi 4 HDMI", sizeof(info->name));
	strlcpy(info->chipset, "BCM2711 (firmware KMS)", sizeof(info->chipset));
	strlcpy(info->serial_no, "None", sizeof(info->serial_no));
	info->memory = gInfo->shared_info->frame_buffer_size;
	info->dac_speed = 0;
	return B_OK;
}


static sem_id
bcm2711_accelerant_retrace_semaphore()
{
	return -1;
}


//	#pragma mark - modes


static uint32
bcm2711_accelerant_mode_count()
{
	return gInfo->shared_info->mode_count;
}


static status_t
bcm2711_get_mode_list(display_mode* modes)
{
	memcpy(modes, gInfo->shared_info->modes,
		gInfo->shared_info->mode_count * sizeof(display_mode));
	return B_OK;
}


static status_t
bcm2711_propose_display_mode(display_mode* target, const display_mode* low,
	const display_mode* high)
{
	int32 index = find_mode(*target);
	if (index < 0)
		return B_BAD_VALUE;
	*target = gInfo->shared_info->modes[index];
	return B_OK;
}


/*!	Sets the mode of the list closest to \a mode, and returns it there. */
static status_t
bcm2711_set_display_mode(display_mode* mode)
{
	int32 index = find_mode(*mode);
	if (index < 0)
		return B_BAD_VALUE;
	uint32 value = index;
	if (ioctl(gInfo->device, BCM2711_DISPLAY_SET_DISPLAY_MODE, &value,
			sizeof(value)) != 0) {
		return errno;
	}
	*mode = gInfo->shared_info->modes[index];
	return B_OK;
}


static status_t
bcm2711_get_display_mode(display_mode* mode)
{
	*mode = gInfo->shared_info->modes[gInfo->shared_info->current_mode];
	return B_OK;
}


static status_t
bcm2711_get_preferred_display_mode(display_mode* mode)
{
	*mode = gInfo->shared_info->modes[0];
	return B_OK;
}


static status_t
bcm2711_get_edid_info(void* info, size_t size, uint32* _version)
{
	const bcm2711_display_shared_info& sharedInfo = *gInfo->shared_info;
	if (sharedInfo.edid_length < sizeof(edid1_raw))
		return B_ERROR;
	if (size < sizeof(edid1_info))
		return B_BUFFER_OVERFLOW;

	edid_decode_blocks((edid1_info*)info, (const edid1_raw*)sharedInfo.edid,
		sharedInfo.edid_length / sizeof(edid1_raw));
	*_version = EDID_VERSION_1;
	return B_OK;
}


static status_t
bcm2711_get_frame_buffer_config(frame_buffer_config* config)
{
	// a mode change may have given the driver a new buffer
	if (gInfo->frame_buffer_generation
			!= gInfo->shared_info->frame_buffer_generation) {
		status_t status = map_frame_buffer();
		if (status != B_OK)
			return status;
	}
	config->frame_buffer = gInfo->frame_buffer;
	config->frame_buffer_dma = NULL;
	config->bytes_per_row = gInfo->shared_info->bytes_per_row;
	return B_OK;
}


/*!	Each mode has the one pixel clock of its timing. */
static status_t
bcm2711_get_pixel_clock_limits(display_mode* mode, uint32* _low,
	uint32* _high)
{
	int32 index = find_mode(*mode);
	if (index < 0)
		return B_BAD_VALUE;
	*_low = *_high = gInfo->shared_info->modes[index].timing.pixel_clock;
	return B_OK;
}


//	#pragma mark - display power


static uint32
bcm2711_dpms_capabilities()
{
	return B_DPMS_ON | B_DPMS_OFF;
}


static uint32
bcm2711_dpms_mode()
{
	return gInfo->shared_info->dpms_mode;
}


static status_t
bcm2711_set_dpms_mode(uint32 mode)
{
	if (ioctl(gInfo->device, BCM2711_DISPLAY_SET_DPMS_MODE, &mode,
			sizeof(mode)) != 0) {
		return errno;
	}
	return B_OK;
}


//	#pragma mark -


extern "C" void*
get_accelerant_hook(uint32 feature, void* data)
{
	switch (feature) {
		// general
		case B_INIT_ACCELERANT:
			return (void*)bcm2711_init_accelerant;
		case B_UNINIT_ACCELERANT:
			return (void*)bcm2711_uninit_accelerant;
		case B_CLONE_ACCELERANT:
			return (void*)bcm2711_clone_accelerant;
		case B_ACCELERANT_CLONE_INFO_SIZE:
			return (void*)bcm2711_accelerant_clone_info_size;
		case B_GET_ACCELERANT_CLONE_INFO:
			return (void*)bcm2711_get_accelerant_clone_info;
		case B_GET_ACCELERANT_DEVICE_INFO:
			return (void*)bcm2711_get_accelerant_device_info;
		case B_ACCELERANT_RETRACE_SEMAPHORE:
			return (void*)bcm2711_accelerant_retrace_semaphore;

		// modes
		case B_ACCELERANT_MODE_COUNT:
			return (void*)bcm2711_accelerant_mode_count;
		case B_GET_MODE_LIST:
			return (void*)bcm2711_get_mode_list;
		case B_PROPOSE_DISPLAY_MODE:
			return (void*)bcm2711_propose_display_mode;
		case B_SET_DISPLAY_MODE:
			return (void*)bcm2711_set_display_mode;
		case B_GET_DISPLAY_MODE:
			return (void*)bcm2711_get_display_mode;
		case B_GET_PREFERRED_DISPLAY_MODE:
			return (void*)bcm2711_get_preferred_display_mode;
		case B_GET_EDID_INFO:
			return (void*)bcm2711_get_edid_info;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)bcm2711_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)bcm2711_get_pixel_clock_limits;

		// display power
		case B_DPMS_CAPABILITIES:
			return (void*)bcm2711_dpms_capabilities;
		case B_DPMS_MODE:
			return (void*)bcm2711_dpms_mode;
		case B_SET_DPMS_MODE:
			return (void*)bcm2711_set_dpms_mode;
	}

	return NULL;
}
