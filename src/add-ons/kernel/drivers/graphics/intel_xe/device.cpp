/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "driver.h"

#include <fcntl.h>
#include <string.h>

#include <graphic_driver.h>
#include <syscalls.h>
#include <vm/vm.h>


//! Set once the arm file was consumed; lives as long as the driver image.
static bool sArmConsumed;
static arm_request sArmRequest = ARM_ADOPT;


//!	First word of the arm file: "own", "takeover", "auto", or anything else,
//!	which includes an empty file, means adopt.
static arm_request
read_arm_request()
{
	char buffer[16];
	memset(buffer, 0, sizeof(buffer));
	int fd = _kern_open(-1, INTEL_XE_ARM_FILE, O_RDONLY, 0);
	if (fd < 0)
		return ARM_ADOPT;
	_kern_read(fd, 0, buffer, sizeof(buffer) - 1);
	_kern_close(fd);

	if (strncmp(buffer, INTEL_XE_ARM_TAKEOVER, strlen(INTEL_XE_ARM_TAKEOVER))
			== 0)
		return ARM_TAKEOVER;
	if (strncmp(buffer, INTEL_XE_ARM_AUTO, strlen(INTEL_XE_ARM_AUTO)) == 0)
		return ARM_AUTO;
	if (strncmp(buffer, INTEL_XE_ARM_OWN, strlen(INTEL_XE_ARM_OWN)) == 0)
		return ARM_OWN;
	return ARM_ADOPT;
}


//!	Renames the arm file and syncs, so that a crash later on this boot
//!	leaves the next boot inert.
static status_t
consume_arm_file()
{
	if (sArmConsumed)
		return B_OK;

	sArmRequest = read_arm_request();
	status_t status = _kern_rename(-1, INTEL_XE_ARM_FILE, -1,
		INTEL_XE_ARM_FILE_USED);
	if (status != B_OK) {
		TRACE("cannot consume %s: %s\n", INTEL_XE_ARM_FILE, strerror(status));
		return B_NOT_ALLOWED;
	}
	_kern_sync();
	sArmConsumed = true;
	TRACE("arm file consumed (%s), next boot stays on the framebuffer "
		"driver\n", kArmRequestNames[sArmRequest]);
	return B_OK;
}


static status_t
device_open(const char* name, uint32 flags, void** _cookie)
{
	if (gInfo == NULL || strcmp(name, gInfo->name) != 0)
		return B_BAD_VALUE;

	mutex_lock(&gLock);
	status_t status = B_OK;
	if (gInfo->open_count == 0) {
		arm_request request;
		if (gEnabledBySettings) {
			// Persistent: no arm file needed, none consumed.
			request = gSettingsRequest;
			TRACE("admitted: enabled by settings\n");
		} else {
			status = consume_arm_file();
			request = sArmRequest;
			if (status == B_OK)
				TRACE("admitted: arm file consumed\n");
		}
		if (status == B_OK)
			status = intel_xe_init(*gInfo, request);
	}
	if (status == B_OK) {
		gInfo->open_count++;
		*_cookie = gInfo;
	}
	mutex_unlock(&gLock);
	return status;
}


static status_t
device_close(void* cookie)
{
	return B_OK;
}


static status_t
device_free(void* cookie)
{
	intel_xe_info* info = (intel_xe_info*)cookie;

	mutex_lock(&gLock);
	if (--info->open_count == 0)
		intel_xe_uninit(*info);
	mutex_unlock(&gLock);
	return B_OK;
}


static status_t
device_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	intel_xe_info* info = (intel_xe_info*)cookie;

	switch (op) {
		case B_GET_ACCELERANT_SIGNATURE:
			if (user_strlcpy((char*)buffer, INTEL_XE_ACCELERANT_NAME,
					B_FILE_NAME_LENGTH) < B_OK)
				return B_BAD_ADDRESS;
			return B_OK;

		case INTEL_XE_GET_PRIVATE_DATA:
			return user_memcpy(buffer, &info->shared_area, sizeof(area_id));

		case INTEL_XE_GET_DEVICE_NAME:
			if (user_strlcpy((char*)buffer, info->name, B_PATH_NAME_LENGTH)
					< B_OK)
				return B_BAD_ADDRESS;
			return B_OK;

		case INTEL_XE_CLONE_FRAME_BUFFER:
		{
			if (length < sizeof(area_info))
				return B_BAD_VALUE;
			void* address;
			area_id area = vm_clone_area(B_CURRENT_TEAM,
				"intel_xe cloned frame buffer", &address, B_ANY_ADDRESS,
				B_READ_AREA | B_WRITE_AREA, 0, info->fb_area, true);
			if (area < 0)
				return area;
			return _user_get_area_info(area, (area_info*)buffer);
		}

		case INTEL_XE_TAKEOVER:
		{
			mutex_lock(&gLock);
			status_t status = intel_xe_takeover(*info);
			mutex_unlock(&gLock);
			return status;
		}

		case INTEL_XE_SET_BRIGHTNESS:
		{
			uint32 perMille;
			if (length < sizeof(uint32)
				|| user_memcpy(&perMille, buffer, sizeof(uint32)) != B_OK)
				return B_BAD_ADDRESS;
			mutex_lock(&gLock);
			status_t status = intel_xe_set_brightness(*info, perMille);
			mutex_unlock(&gLock);
			return status;
		}

		case INTEL_XE_DRAW_TEST_PATTERN:
		{
			uint32 target;
			if (length < sizeof(uint32)
				|| user_memcpy(&target, buffer, sizeof(uint32)) != B_OK)
				return B_BAD_ADDRESS;
			mutex_lock(&gLock);
			status_t status = intel_xe_draw_test_pattern(*info, target);
			mutex_unlock(&gLock);
			return status;
		}

		case INTEL_XE_SET_DPMS:
		{
			uint32 mode;
			if (length < sizeof(uint32)
				|| user_memcpy(&mode, buffer, sizeof(uint32)) != B_OK)
				return B_BAD_ADDRESS;
			mutex_lock(&gLock);
			status_t status = intel_xe_set_dpms(*info, mode);
			mutex_unlock(&gLock);
			return status;
		}

		case INTEL_XE_SET_MODE:
		{
			uint32 index;
			if (length < sizeof(uint32)
				|| user_memcpy(&index, buffer, sizeof(uint32)) != B_OK)
				return B_BAD_ADDRESS;
			mutex_lock(&gLock);
			status_t status = intel_xe_set_mode(*info, index);
			mutex_unlock(&gLock);
			return status;
		}

		case INTEL_XE_CLONE_CONTROL:
		{
			uint32 operation;
			if (length < sizeof(uint32)
				|| user_memcpy(&operation, buffer, sizeof(uint32)) != B_OK)
				return B_BAD_ADDRESS;
			mutex_lock(&gLock);
			status_t status = intel_xe_clone_control(*info, operation);
			mutex_unlock(&gLock);
			return status;
		}

		case INTEL_XE_GET_DPMS:
		{
			uint32 mode = info->blanked ? B_DPMS_OFF : B_DPMS_ON;
			if (length < sizeof(uint32)
				|| user_memcpy(buffer, &mode, sizeof(uint32)) != B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}

		case INTEL_XE_GET_BRIGHTNESS:
		{
			uint32 perMille;
			mutex_lock(&gLock);
			status_t status = intel_xe_get_brightness(*info, &perMille);
			mutex_unlock(&gLock);
			if (status != B_OK)
				return status;
			if (length < sizeof(uint32)
				|| user_memcpy(buffer, &perMille, sizeof(uint32)) != B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
device_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
device_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


device_hooks gDeviceHooks = {
	device_open,
	device_close,
	device_free,
	device_ioctl,
	device_read,
	device_write,
	NULL,
	NULL,
	NULL,
	NULL
};
