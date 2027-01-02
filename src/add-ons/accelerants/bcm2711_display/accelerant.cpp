/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Accelerant for HDMI0 of the Raspberry Pi 4 (bcm2711_display). The
	kernel driver owns the display and the frame buffer; the modes are the
	monitor's EDID timings it can send, the monitor's preferred one first.
	The cursor is a plane the firmware puts over the frame buffer. While
	HDMI1 has a monitor, the Screen preferences can combine both into one
	desktop (modes twice as wide, the multi-monitor settings tunnel). No
	acceleration.
*/


#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Accelerant.h>
#include <OS.h>

#include <accelerant_ext.h>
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
	by changing the pixel clock. The frame buffer may have room for a second
	page below the first, and a row.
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
			|| mode.virtual_height < candidate.virtual_height
			|| mode.virtual_height > 2 * candidate.virtual_height + 1) {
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


/*!	Released at the end of every frame; app_server's, which it gives to
	its clients.
*/
static sem_id
bcm2711_accelerant_retrace_semaphore()
{
	sem_id semaphore;
	if (ioctl(gInfo->device, BCM2711_DISPLAY_GET_RETRACE_SEMAPHORE,
			&semaphore, sizeof(semaphore)) != 0) {
		return -1;
	}
	return semaphore;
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


/*!	The Screen preferences' multi-monitor settings tunnel
	(preferences/screen/multimon.cpp), as intel_extreme and nvidia answer
	it: the probe only while HDMI1 has a monitor, which shows the combine
	options, and "swap displays" as the one setting. Returns false for a
	normal proposal.
*/
static bool
multimon_tunnel(display_mode* target, const display_mode* low,
	const display_mode* high, status_t& result)
{
	const bcm2711_display_shared_info& info = *gInfo->shared_info;
	if ((target->timing.flags & RADEON_MODE_MULTIMON_REQUEST) != 0
		&& (target->timing.flags & RADEON_MODE_MULTIMON_REPLY) == 0) {
		if (info.heads < 2)
			return false;
		target->timing.flags &= ~RADEON_MODE_MULTIMON_REQUEST;
		target->timing.flags |= RADEON_MODE_MULTIMON_REPLY;
		result = B_OK;
		return true;
	}

	if (target->space != 0 || low->space != 0 || high->space != 0
		|| low->virtual_width != 0xffff || low->virtual_height != 0xffff
		|| high->virtual_width != 0 || high->virtual_height != 0
		|| target->timing.pixel_clock != 0
		|| low->timing.pixel_clock != 'TKTK'
		|| high->timing.pixel_clock != 'KTKT') {
		return false;
	}

	// no laptop panel, no TV
	result = B_ERROR;
	if (info.heads < 2 || target->h_display_start != ms_swap)
		return true;
	if (target->v_display_start == 0) {
		target->timing.flags = info.swap_heads;
		result = B_OK;
	} else if (target->v_display_start == 1) {
		uint32 swap = target->timing.flags != 0 ? 1 : 0;
		result = ioctl(gInfo->device, BCM2711_DISPLAY_SET_SWAP_HEADS, &swap,
			sizeof(swap)) == 0 ? B_OK : errno;
	}
	return true;
}


static status_t
bcm2711_propose_display_mode(display_mode* target, const display_mode* low,
	const display_mode* high)
{
	status_t tunnelResult;
	if (multimon_tunnel(target, low, high, tunnelResult))
		return tunnelResult;

	int32 index = find_mode(*target);
	if (index < 0)
		return B_BAD_VALUE;
	uint16 virtualHeight = target->virtual_height;
	*target = gInfo->shared_info->modes[index];
	target->virtual_height = virtualHeight;
	return B_OK;
}


/*!	Sets the mode of the list closest to \a mode, and returns it there. */
static status_t
bcm2711_set_display_mode(display_mode* mode)
{
	int32 index = find_mode(*mode);
	if (index < 0)
		return B_BAD_VALUE;
	bcm2711_display_set_mode request = { (uint32)index, mode->virtual_height };
	if (ioctl(gInfo->device, BCM2711_DISPLAY_SET_DISPLAY_MODE, &request,
			sizeof(request)) != 0) {
		return errno;
	}
	*mode = gInfo->shared_info->modes[index];
	mode->virtual_height = request.virtual_height;
	return B_OK;
}


static status_t
bcm2711_get_display_mode(display_mode* mode)
{
	const bcm2711_display_shared_info& info = *gInfo->shared_info;
	*mode = info.modes[info.current_mode];
	mode->virtual_height = info.virtual_height;
	mode->v_display_start = info.display_start;
	return B_OK;
}


static status_t
bcm2711_get_preferred_display_mode(display_mode* mode)
{
	*mode = gInfo->shared_info->modes[0];
	return B_OK;
}


/*!	app_server asks once a second. True when a monitor with another EDID
	was connected: the mode list, the preferred mode and the EDID are new.
	There is no built-in panel. HDMI1 coming or going makes a new list too:
	the modes across both heads are only there while it has a monitor.
*/
static bool
bcm2711_update_connected_displays(bool* internalPanelOn)
{
	*internalPanelOn = true;
	uint32 changed;
	if (ioctl(gInfo->device, BCM2711_DISPLAY_UPDATE_DISPLAYS, &changed,
			sizeof(changed)) != 0) {
		return false;
	}
	return changed != 0;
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


/*!	Flips to the page starting at row \a y: the firmware shows it from the
	next frame on.
*/
static status_t
bcm2711_move_display(uint16 x, uint16 y)
{
	uint16 start[2] = { x, y };
	if (ioctl(gInfo->device, BCM2711_DISPLAY_MOVE_DISPLAY, start,
			sizeof(start)) != 0) {
		return errno;
	}
	return B_OK;
}


//	#pragma mark - cursor


/*!	Cursors up to BCM2711_DISPLAY_CURSOR_SIZE pixels a side; app_server
	draws others itself.
*/
static status_t
bcm2711_set_cursor_bitmap(uint16 width, uint16 height, uint16 hotX,
	uint16 hotY, color_space colorSpace, uint16 bytesPerRow,
	const uint8* bitmapData)
{
	if (colorSpace != B_RGBA32)
		return B_NOT_SUPPORTED;
	bcm2711_display_cursor_bitmap bitmap = { width, height, hotX, hotY,
		bytesPerRow, bitmapData };
	if (ioctl(gInfo->device, BCM2711_DISPLAY_SET_CURSOR_BITMAP, &bitmap,
			sizeof(bitmap)) != 0) {
		return errno;
	}
	return B_OK;
}


/*!	A BeOS cursor: an AND and an XOR mask, one bit a pixel. A plane cannot
	invert what is under it, so inverted pixels come out black.
*/
static status_t
bcm2711_set_cursor_shape(uint16 width, uint16 height, uint16 hotX,
	uint16 hotY, const uint8* andMask, const uint8* xorMask)
{
	const uint32 size = BCM2711_DISPLAY_CURSOR_SIZE;
	if (width == 0 || width > size || height == 0 || height > size)
		return B_BAD_VALUE;

	uint32 bits[size * size];
	uint32 maskBytesPerRow = (width + 7) / 8;
	for (uint32 y = 0; y < height; y++) {
		for (uint32 x = 0; x < width; x++) {
			uint32 byte = y * maskBytesPerRow + x / 8;
			uint8 bit = 0x80 >> (x % 8);
			bool transparent = (andMask[byte] & bit) != 0;
			bool black = (xorMask[byte] & bit) != 0;
			bits[y * width + x] = black ? 0xff000000
				: transparent ? 0 : 0xffffffff;
		}
	}
	return bcm2711_set_cursor_bitmap(width, height, hotX, hotY, B_RGBA32,
		width * 4, (const uint8*)bits);
}


static void
bcm2711_move_cursor(uint16 x, uint16 y)
{
	uint16 position[2] = { x, y };
	ioctl(gInfo->device, BCM2711_DISPLAY_MOVE_CURSOR, position,
		sizeof(position));
}


static void
bcm2711_show_cursor(bool visible)
{
	uint32 value = visible ? 1 : 0;
	ioctl(gInfo->device, BCM2711_DISPLAY_SHOW_CURSOR, &value, sizeof(value));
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
		case B_UPDATE_CONNECTED_DISPLAYS:
			return (void*)bcm2711_update_connected_displays;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)bcm2711_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)bcm2711_get_pixel_clock_limits;
		case B_MOVE_DISPLAY:
			return (void*)bcm2711_move_display;

		// cursor
		case B_SET_CURSOR_SHAPE:
			return (void*)bcm2711_set_cursor_shape;
		case B_SET_CURSOR_BITMAP:
			return (void*)bcm2711_set_cursor_bitmap;
		case B_MOVE_CURSOR:
			return (void*)bcm2711_move_cursor;
		case B_SHOW_CURSOR:
			return (void*)bcm2711_show_cursor;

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
