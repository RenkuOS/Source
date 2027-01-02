/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Apple System Management Controller (ACPI device APP0001) driver for
 * Intel-based Mac systems. Exposes:
 * - /dev/misc/kbd_backlight: keyboard backlight control (SMC key "LKSB")
 * - /dev/power/apple_smc_thermal/0: SMC temperature sensors ("T***", sp78)
 * - /dev/power/apple_smc_fans/0: SMC fan speeds and limits ("FNum", "F%d*")
 * - /dev/power/apple_smc_power/0: SMC power rail sensors ("P***")
 *
 * The LPC I/O port protocol, status flag handshaking, and key formats were
 * checked against Linux's drivers/hwmon/applesmc.c; no code was taken from
 * Linux.
 */


#include "apple_smc_logic.h"

#include <ACPI.h>
#include <AutoDeleter.h>
#include <ByteOrder.h>
#include <Drivers.h>
#include <ISA.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <thread.h>
#include <util/AutoLock.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#	include "acpi.h"
}


#define APPLE_SMC_DRIVER_MODULE_NAME	"drivers/power/apple_smc/driver_v1"
#define APPLE_SMC_DEVICE_MODULE_NAME	"drivers/power/apple_smc/device_v1"
#define APPLE_SMC_THERMAL_MODULE_NAME	"drivers/power/apple_smc/thermal_v1"
#define APPLE_SMC_FANS_MODULE_NAME		"drivers/power/apple_smc/fans_v1"
#define APPLE_SMC_POWER_MODULE_NAME		"drivers/power/apple_smc/power_v1"
#define KBD_BACKLIGHT_PATH				"misc/kbd_backlight"
#define THERMAL_DEVICE_PATH				"power/apple_smc_thermal/0"
#define FANS_DEVICE_PATH				"power/apple_smc_fans/0"
#define POWER_DEVICE_PATH				"power/apple_smc_power/0"

#define SMC_REPORT_BUFFER_SIZE			4096
#define SMC_POWER_CACHE_DURATION_US		250000
#define SMC_POWER_MAX_TIMEOUTS			3

#define SMC_ACPI_HID					"APP0001"

// Default SMC LPC port offsets relative to I/O base (typically 0x300)
#define SMC_DATA_OFFSET					0x00
#define SMC_CMD_OFFSET					0x04
#define SMC_MIN_IO_LENGTH				0x20

// Status register bits (read from SMC_CMD_OFFSET)
#define SMC_STATUS_AWAITING_DATA		(1u << 0)
#define SMC_STATUS_IB_CLOSED			(1u << 1)
#define SMC_STATUS_BUSY					(1u << 2)

// SMC command bytes
#define SMC_CMD_READ_KEY				0x10
#define SMC_CMD_WRITE_KEY				0x11
#define SMC_CMD_GET_KEY_BY_INDEX		0x12
#define SMC_CMD_GET_KEY_INFO			0x13

#define SMC_INITIAL_WAIT_US				8
#define SMC_WAIT_ITERATIONS				24
#define SMC_FLUSH_LIMIT					16

#define SMC_KEY_COUNT					"#KEY"
#define SMC_KEY_KBD_BACKLIGHT			"LKSB"
#define SMC_KEY_FAN_COUNT				"FNum"

//#define TRACE_APPLE_SMC
#ifdef TRACE_APPLE_SMC
#	define TRACE(x...) dprintf("apple_smc: " x)
#else
#	define TRACE(x...)
#endif
#define ERROR(x...) dprintf("apple_smc: " x)


static device_manager_info* sDeviceManager;
static isa_module_info* sISA;


typedef struct smc_rpm_key_info {
	char			key[5];
	char			type[4];
	uint8			length;
	bool			supported;
} smc_rpm_key_info;


typedef struct smc_fan_info {
	uint8				index;
	char				label[SMC_FAN_LABEL_MAX];
	smc_rpm_key_info	actual;
	smc_rpm_key_info	min;
	smc_rpm_key_info	max;
	smc_rpm_key_info	target;
} smc_fan_info;


typedef struct smc_power_key_info {
	char			key[5];
	char			type[4];
	uint8			length;
} smc_power_key_info;


typedef struct apple_smc_device {
	device_node*		node;
	uint32				io_base;
	uint32				io_length;
	bool				has_kbd_backlight;
	uint8				kbd_backlight;
	uint8				fan_count;
	smc_fan_info		fans[SMC_MAX_FANS];
	uint32				temp_sensor_count;
	char				temp_keys[SMC_MAX_TEMP_SENSORS][5];
	uint32				power_sensor_count;
	smc_power_key_info	power_keys[SMC_MAX_POWER_SENSORS];
	bigtime_t			power_cache_time;
	size_t				power_cache_length;
	char*				power_cache;
	mutex				lock;
} apple_smc_device;


typedef struct smc_io_range {
	uint32			base;
	uint32			length;
	bool			found;
} smc_io_range;


static acpi_status
smc_parse_crs(acpi_resource* resource, void* context)
{
	smc_io_range* range = (smc_io_range*)context;

	switch (resource->Type) {
		case ACPI_RESOURCE_TYPE_IO:
			if (resource->Data.Io.Minimum != 0
				&& resource->Data.Io.AddressLength >= SMC_MIN_IO_LENGTH) {
				range->base = resource->Data.Io.Minimum;
				range->length = resource->Data.Io.AddressLength;
				range->found = true;
				return AE_CTRL_TERMINATE;
			}
			break;

		case ACPI_RESOURCE_TYPE_FIXED_IO:
			if (resource->Data.FixedIo.Address != 0
				&& resource->Data.FixedIo.AddressLength >= SMC_MIN_IO_LENGTH) {
				range->base = resource->Data.FixedIo.Address;
				range->length = resource->Data.FixedIo.AddressLength;
				range->found = true;
				return AE_CTRL_TERMINATE;
			}
			break;

		case ACPI_RESOURCE_TYPE_ADDRESS16:
			if (resource->Data.Address16.ResourceType == ACPI_IO_RANGE
				&& resource->Data.Address16.Address.Minimum != 0
				&& resource->Data.Address16.Address.AddressLength
					>= SMC_MIN_IO_LENGTH) {
				range->base = resource->Data.Address16.Address.Minimum;
				range->length = resource->Data.Address16.Address.AddressLength;
				range->found = true;
				return AE_CTRL_TERMINATE;
			}
			break;

		case ACPI_RESOURCE_TYPE_ADDRESS32:
			if (resource->Data.Address32.ResourceType == ACPI_IO_RANGE
				&& resource->Data.Address32.Address.Minimum != 0
				&& resource->Data.Address32.Address.AddressLength
					>= SMC_MIN_IO_LENGTH) {
				range->base = resource->Data.Address32.Address.Minimum;
				range->length = resource->Data.Address32.Address.AddressLength;
				range->found = true;
				return AE_CTRL_TERMINATE;
			}
			break;

		default:
			break;
	}

	return AE_OK;
}


//	#pragma mark - SMC LPC protocol (caller holds device->lock)


static status_t
smc_wait_status(apple_smc_device* device, uint8 expected, uint8 mask)
{
	uint32 delayUs = SMC_INITIAL_WAIT_US;
	for (int i = 0; i < SMC_WAIT_ITERATIONS; i++) {
		uint8 status = sISA->read_io_8(device->io_base + SMC_CMD_OFFSET);
		if ((status & mask) == expected)
			return B_OK;

		if (delayUs < 100)
			spin(delayUs);
		else
			snooze(delayUs);

		if (i > 9)
			delayUs <<= 1;
	}

	return B_TIMED_OUT;
}


static status_t
smc_send_command(apple_smc_device* device, uint8 command)
{
	status_t status = smc_wait_status(device, 0, SMC_STATUS_IB_CLOSED);
	if (status != B_OK)
		return status;

	sISA->write_io_8(device->io_base + SMC_CMD_OFFSET, command);
	return B_OK;
}


static status_t
smc_send_byte(apple_smc_device* device, uint8 value)
{
	status_t status = smc_wait_status(device, 0, SMC_STATUS_IB_CLOSED);
	if (status != B_OK)
		return status;

	// Must perform a separate status read waiting for BUSY to assert after
	// IB_CLOSED clears before writing to the data port.
	status = smc_wait_status(device, SMC_STATUS_BUSY, SMC_STATUS_BUSY);
	if (status != B_OK)
		return status;

	sISA->write_io_8(device->io_base + SMC_DATA_OFFSET, value);
	return B_OK;
}


static status_t
smc_ensure_ready(apple_smc_device* device)
{
	if (smc_wait_status(device, 0, SMC_STATUS_BUSY) == B_OK)
		return B_OK;

	// If BUSY is stuck high, issue a read command to reset the SMC state.
	status_t status = smc_send_command(device, SMC_CMD_READ_KEY);
	if (status != B_OK)
		return status;

	return smc_wait_status(device, 0, SMC_STATUS_BUSY);
}


static status_t
smc_send_key(apple_smc_device* device, const char key[4])
{
	for (int i = 0; i < 4; i++) {
		status_t status = smc_send_byte(device, (uint8)key[i]);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


static status_t
smc_read_key(apple_smc_device* device, uint8 command, const char key[4],
	uint8* buffer, uint8 length)
{
	status_t status = smc_ensure_ready(device);
	if (status != B_OK)
		return status;

	status = smc_send_command(device, command);
	if (status != B_OK)
		return status;

	status = smc_send_key(device, key);
	if (status != B_OK)
		return status;

	status = smc_send_byte(device, length);
	if (status != B_OK)
		return status;

	for (uint8 i = 0; i < length; i++) {
		status = smc_wait_status(device,
			SMC_STATUS_AWAITING_DATA | SMC_STATUS_BUSY,
			SMC_STATUS_AWAITING_DATA | SMC_STATUS_BUSY);
		if (status != B_OK)
			return status;
		buffer[i] = sISA->read_io_8(device->io_base + SMC_DATA_OFFSET);
	}

	// Drain any unexpected trailing bytes
	for (int i = 0; i < SMC_FLUSH_LIMIT; i++) {
		spin(SMC_INITIAL_WAIT_US);
		uint8 reg = sISA->read_io_8(device->io_base + SMC_CMD_OFFSET);
		if ((reg & SMC_STATUS_AWAITING_DATA) == 0)
			break;
		sISA->read_io_8(device->io_base + SMC_DATA_OFFSET);
	}

	return smc_wait_status(device, 0, SMC_STATUS_BUSY);
}


static status_t
smc_write_key(apple_smc_device* device, const char key[4], const uint8* buffer,
	uint8 length)
{
	status_t status = smc_ensure_ready(device);
	if (status != B_OK)
		return status;

	status = smc_send_command(device, SMC_CMD_WRITE_KEY);
	if (status != B_OK)
		return status;

	status = smc_send_key(device, key);
	if (status != B_OK)
		return status;

	status = smc_send_byte(device, length);
	if (status != B_OK)
		return status;

	for (uint8 i = 0; i < length; i++) {
		status = smc_send_byte(device, buffer[i]);
		if (status != B_OK)
			return status;
	}

	return smc_wait_status(device, 0, SMC_STATUS_BUSY);
}


static status_t
smc_set_kbd_backlight_locked(apple_smc_device* device, uint8 level)
{
	uint8 payload[2] = { level, 0x00 };
	status_t status = smc_write_key(device, SMC_KEY_KBD_BACKLIGHT, payload,
		sizeof(payload));
	if (status == B_OK)
		device->kbd_backlight = level;
	return status;
}


static void
smc_probe_rpm_key_locked(apple_smc_device* device, uint8 fanIndex,
	const char suffix[2], smc_rpm_key_info* outInfo)
{
	memset(outInfo, 0, sizeof(*outInfo));
	if (!smc_format_fan_key(fanIndex, suffix, outInfo->key))
		return;

	uint8 keyInfo[6];
	memset(keyInfo, 0, sizeof(keyInfo));
	if (smc_read_key(device, SMC_CMD_GET_KEY_INFO, outInfo->key, keyInfo,
			sizeof(keyInfo)) != B_OK) {
		return;
	}

	uint8 length = keyInfo[0];
	const char* type = (const char*)&keyInfo[1];
	if ((length == 2 && memcmp(type, "fpe2", 4) == 0)
		|| (length == 4 && memcmp(type, "flt ", 4) == 0)) {
		memcpy(outInfo->type, type, 4);
		outInfo->length = length;
		outInfo->supported = true;
	}
}


static bool
smc_read_rpm_key_locked(apple_smc_device* device,
	const smc_rpm_key_info* keyInfo, uint32* outRpm)
{
	if (!keyInfo->supported || keyInfo->length == 0 || keyInfo->length > 4)
		return false;

	uint8 raw[4];
	memset(raw, 0, sizeof(raw));
	if (smc_read_key(device, SMC_CMD_READ_KEY, keyInfo->key, raw,
			keyInfo->length) != B_OK) {
		return false;
	}

	uint32_t rpm = 0;
	if (!smc_decode_fan_rpm(keyInfo->type, raw, keyInfo->length, &rpm))
		return false;

	*outRpm = rpm;
	return true;
}


static void
smc_probe_fans_locked(apple_smc_device* device)
{
	uint8 countByte = 0;
	if (smc_read_key(device, SMC_CMD_READ_KEY, SMC_KEY_FAN_COUNT, &countByte,
			sizeof(countByte)) != B_OK) {
		return;
	}

	uint8 fanLimit = min_c(countByte, (uint8)SMC_MAX_FANS);
	for (uint8 i = 0; i < fanLimit; i++) {
		smc_fan_info fan;
		memset(&fan, 0, sizeof(fan));
		fan.index = i;

		smc_probe_rpm_key_locked(device, i, "Ac", &fan.actual);
		if (!fan.actual.supported)
			continue;

		smc_probe_rpm_key_locked(device, i, "Mn", &fan.min);
		smc_probe_rpm_key_locked(device, i, "Mx", &fan.max);
		smc_probe_rpm_key_locked(device, i, "Tg", &fan.target);

		char idKey[5];
		if (smc_format_fan_key(i, "ID", idKey)) {
			uint8 idKeyInfo[6];
			memset(idKeyInfo, 0, sizeof(idKeyInfo));
			if (smc_read_key(device, SMC_CMD_GET_KEY_INFO, idKey, idKeyInfo,
					sizeof(idKeyInfo)) == B_OK
				&& idKeyInfo[0] > 4 && idKeyInfo[0] <= 16) {
				uint8 idPayload[16];
				memset(idPayload, 0, sizeof(idPayload));
				if (smc_read_key(device, SMC_CMD_READ_KEY, idKey, idPayload,
						idKeyInfo[0]) == B_OK) {
					smc_parse_fan_label(idPayload, idKeyInfo[0], fan.label,
						sizeof(fan.label));
				}
			}
		}

		device->fans[device->fan_count++] = fan;
	}
}


static void
smc_probe_sensors_locked(apple_smc_device* device, uint32 keyCount)
{
	uint32 scanLimit = min_c(keyCount, (uint32)SMC_MAX_KEYS_SCAN);
	for (uint32 i = 0; i < scanLimit; i++) {
		if (device->temp_sensor_count >= SMC_MAX_TEMP_SENSORS
			&& device->power_sensor_count >= SMC_MAX_POWER_SENSORS) {
			break;
		}

		char indexKey[4];
		indexKey[0] = (char)((i >> 24) & 0xFF);
		indexKey[1] = (char)((i >> 16) & 0xFF);
		indexKey[2] = (char)((i >> 8) & 0xFF);
		indexKey[3] = (char)(i & 0xFF);

		uint8 keyBytes[4];
		if (smc_read_key(device, SMC_CMD_GET_KEY_BY_INDEX, indexKey, keyBytes,
				sizeof(keyBytes)) != B_OK) {
			continue;
		}
		if (keyBytes[0] != 'T' && keyBytes[0] != 'P')
			continue;
		if (keyBytes[0] == 'T'
			&& device->temp_sensor_count >= SMC_MAX_TEMP_SENSORS) {
			continue;
		}
		if (keyBytes[0] == 'P'
			&& device->power_sensor_count >= SMC_MAX_POWER_SENSORS) {
			continue;
		}

		uint8 keyInfo[6];
		memset(keyInfo, 0, sizeof(keyInfo));
		if (smc_read_key(device, SMC_CMD_GET_KEY_INFO, (const char*)keyBytes,
				keyInfo, sizeof(keyInfo)) != B_OK) {
			continue;
		}

		if (keyBytes[0] == 'T'
			&& device->temp_sensor_count < SMC_MAX_TEMP_SENSORS
			&& smc_is_temp_key((const char*)keyBytes, (const char*)&keyInfo[1],
				keyInfo[0])) {
			char* slot = device->temp_keys[device->temp_sensor_count++];
			memcpy(slot, keyBytes, 4);
			slot[4] = '\0';
		} else if (keyBytes[0] == 'P'
			&& device->power_sensor_count < SMC_MAX_POWER_SENSORS
			&& smc_is_power_key((const char*)keyBytes, (const char*)&keyInfo[1],
				keyInfo[0])) {
			smc_power_key_info* slot
				= &device->power_keys[device->power_sensor_count++];
			memcpy(slot->key, keyBytes, 4);
			slot->key[4] = '\0';
			memcpy(slot->type, &keyInfo[1], 4);
			slot->length = keyInfo[0];
		}
	}
}


//	#pragma mark - device module API


static status_t
apple_smc_init_device(void* driverCookie, void** _cookie)
{
	*_cookie = driverCookie;
	return B_OK;
}


static void
apple_smc_uninit_device(void* cookie)
{
}


static status_t
apple_smc_open(void* driverCookie, const char* path, int openMode,
	void** _cookie)
{
	*_cookie = driverCookie;
	return B_OK;
}


static status_t
apple_smc_close(void* cookie)
{
	return B_OK;
}


static status_t
apple_smc_free(void* cookie)
{
	return B_OK;
}


static status_t
apple_smc_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	apple_smc_device* device = (apple_smc_device*)cookie;
	if (position > 0 || *_length == 0) {
		*_length = 0;
		return B_OK;
	}
	if (!IS_USER_ADDRESS(buffer)) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	uint8 level;
	{
		MutexLocker locker(device->lock);
		level = device->kbd_backlight;
	}

	char text[16];
	int written = snprintf(text, sizeof(text), "%u\n", (unsigned)level);
	if (written < 0) {
		*_length = 0;
		return B_ERROR;
	}

	size_t toCopy = min_c((size_t)written, *_length);
	if (user_memcpy(buffer, text, toCopy) != B_OK) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	*_length = toCopy;
	return B_OK;
}


static status_t
apple_smc_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	apple_smc_device* device = (apple_smc_device*)cookie;
	if (*_length == 0)
		return B_OK;
	if (!IS_USER_ADDRESS(buffer)) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	char text[32];
	size_t toCopy = min_c(*_length, sizeof(text) - 1);
	if (user_memcpy(text, buffer, toCopy) != B_OK) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}
	text[toCopy] = '\0';

	// Skip leading whitespace
	const char* p = text;
	while (*p == ' ' || *p == '\t')
		p++;

	bool relative = (*p == '+' || *p == '-');
	char* end = NULL;
	long value = strtol(p, &end, 10);
	if (end == p) {
		*_length = 0;
		return B_BAD_VALUE;
	}

	MutexLocker locker(device->lock);

	long target;
	if (relative) {
		if (value < -255)
			value = -255;
		else if (value > 255)
			value = 255;
		target = (long)device->kbd_backlight + value;
	} else if (*end == '%') {
		if (value < 0)
			value = 0;
		else if (value > 100)
			value = 100;
		target = (value * 255 + 50) / 100;
	} else {
		target = value;
	}

	if (target < 0)
		target = 0;
	else if (target > 255)
		target = 255;

	status_t status = smc_set_kbd_backlight_locked(device, (uint8)target);
	if (status != B_OK)
		*_length = 0;
	return status;
}


static status_t
apple_smc_control(void* cookie, uint32 op, void* arg, size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


static status_t
apple_smc_readonly_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
apple_smc_thermal_read(void* cookie, off_t position, void* buffer,
	size_t* _length)
{
	apple_smc_device* device = (apple_smc_device*)cookie;
	if (position > 0 || *_length == 0) {
		*_length = 0;
		return B_OK;
	}
	if (!IS_USER_ADDRESS(buffer)) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	uint32 count = device->temp_sensor_count;
	if (count == 0) {
		*_length = 0;
		return B_OK;
	}

	smc_temp_reading* readings = (smc_temp_reading*)calloc(count,
		sizeof(smc_temp_reading));
	if (readings == NULL) {
		*_length = 0;
		return B_NO_MEMORY;
	}
	MemoryDeleter readingsDeleter(readings);

	char* report = (char*)malloc(SMC_REPORT_BUFFER_SIZE);
	if (report == NULL) {
		*_length = 0;
		return B_NO_MEMORY;
	}
	MemoryDeleter reportDeleter(report);

	{
		MutexLocker locker(device->lock);
		for (uint32 i = 0; i < count; i++) {
			memcpy(readings[i].key, device->temp_keys[i], 5);
			uint8 raw[2];
			if (smc_read_key(device, SMC_CMD_READ_KEY, device->temp_keys[i],
					raw, sizeof(raw)) != B_OK) {
				continue;
			}
			int32_t milliC = smc_decode_sp78(raw);
			if (smc_is_valid_temp_mc(milliC)) {
				readings[i].milli_celsius = milliC;
				readings[i].valid = true;
			}
		}
	}

	size_t reportLength = smc_format_thermal_report(readings, count, report,
		SMC_REPORT_BUFFER_SIZE);
	size_t toCopy = min_c(reportLength, *_length);
	if (toCopy > 0 && user_memcpy(buffer, report, toCopy) != B_OK) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	*_length = toCopy;
	return B_OK;
}


static status_t
apple_smc_fans_read(void* cookie, off_t position, void* buffer,
	size_t* _length)
{
	apple_smc_device* device = (apple_smc_device*)cookie;
	if (position > 0 || *_length == 0) {
		*_length = 0;
		return B_OK;
	}
	if (!IS_USER_ADDRESS(buffer)) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	uint8 count = device->fan_count;
	if (count == 0) {
		*_length = 0;
		return B_OK;
	}

	smc_fan_reading* readings = (smc_fan_reading*)calloc(count,
		sizeof(smc_fan_reading));
	if (readings == NULL) {
		*_length = 0;
		return B_NO_MEMORY;
	}
	MemoryDeleter readingsDeleter(readings);

	char* report = (char*)malloc(1024);
	if (report == NULL) {
		*_length = 0;
		return B_NO_MEMORY;
	}
	MemoryDeleter reportDeleter(report);

	{
		MutexLocker locker(device->lock);
		for (uint8 i = 0; i < count; i++) {
			const smc_fan_info* info = &device->fans[i];
			readings[i].index = info->index;
			strlcpy(readings[i].label, info->label, sizeof(readings[i].label));

			uint32 rpm = 0;
			if (smc_read_rpm_key_locked(device, &info->actual, &rpm)) {
				readings[i].actual_rpm = rpm;
				readings[i].has_actual = true;
			}
			if (smc_read_rpm_key_locked(device, &info->min, &rpm)) {
				readings[i].min_rpm = rpm;
				readings[i].has_min = true;
			}
			if (smc_read_rpm_key_locked(device, &info->max, &rpm)) {
				readings[i].max_rpm = rpm;
				readings[i].has_max = true;
			}
			if (smc_read_rpm_key_locked(device, &info->target, &rpm)) {
				readings[i].target_rpm = rpm;
				readings[i].has_target = true;
			}
		}
	}

	size_t reportLength = smc_format_fans_report(readings, count, report, 1024);
	size_t toCopy = min_c(reportLength, *_length);
	if (toCopy > 0 && user_memcpy(buffer, report, toCopy) != B_OK) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	*_length = toCopy;
	return B_OK;
}


static status_t
apple_smc_power_read(void* cookie, off_t position, void* buffer,
	size_t* _length)
{
	apple_smc_device* device = (apple_smc_device*)cookie;
	if (position > 0 || *_length == 0) {
		*_length = 0;
		return B_OK;
	}
	if (!IS_USER_ADDRESS(buffer)) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	uint32 count = device->power_sensor_count;
	if (count == 0) {
		*_length = 0;
		return B_OK;
	}

	char* report = (char*)malloc(SMC_REPORT_BUFFER_SIZE);
	if (report == NULL) {
		*_length = 0;
		return B_NO_MEMORY;
	}
	MemoryDeleter reportDeleter(report);

	size_t reportLength = 0;
	bool usedCache = false;
	{
		MutexLocker locker(device->lock);
		bigtime_t now = system_time();
		if (device->power_cache != NULL && device->power_cache_time > 0
			&& now >= device->power_cache_time
			&& (now - device->power_cache_time) < SMC_POWER_CACHE_DURATION_US) {
			reportLength = min_c(device->power_cache_length,
				(size_t)(SMC_REPORT_BUFFER_SIZE - 1));
			memcpy(report, device->power_cache, reportLength);
			report[reportLength] = '\0';
			usedCache = true;
		}
	}

	if (!usedCache) {
		smc_power_reading* readings = (smc_power_reading*)calloc(count,
			sizeof(smc_power_reading));
		if (readings == NULL) {
			*_length = 0;
			return B_NO_MEMORY;
		}
		MemoryDeleter readingsDeleter(readings);

		bool interrupted = false;
		{
			MutexLocker locker(device->lock);
			bigtime_t now = system_time();
			if (device->power_cache != NULL && device->power_cache_time > 0
				&& now >= device->power_cache_time
				&& (now - device->power_cache_time)
					< SMC_POWER_CACHE_DURATION_US) {
				reportLength = min_c(device->power_cache_length,
					(size_t)(SMC_REPORT_BUFFER_SIZE - 1));
				memcpy(report, device->power_cache, reportLength);
				report[reportLength] = '\0';
			} else {
				uint32 consecutiveTimeouts = 0;
				for (uint32 i = 0; i < count; i++) {
					if (thread_is_interrupted(thread_get_current_thread(),
							B_CAN_INTERRUPT)) {
						interrupted = true;
						break;
					}
					const smc_power_key_info* info = &device->power_keys[i];
					memcpy(readings[i].key, info->key, 5);
					uint8 raw[4] = {};
					if (info->length == 0 || info->length > sizeof(raw))
						continue;
					status_t status = smc_read_key(device, SMC_CMD_READ_KEY,
						info->key, raw, info->length);
					if (status != B_OK) {
						if (status == B_TIMED_OUT
							&& ++consecutiveTimeouts
								>= SMC_POWER_MAX_TIMEOUTS) {
							break;
						}
						continue;
					}
					consecutiveTimeouts = 0;
					uint32_t mw = 0;
					if (smc_decode_power_mw(info->type, raw, info->length,
							&mw)) {
						readings[i].milli_watts = mw;
						readings[i].valid = true;
					}
				}

				if (!interrupted) {
					reportLength = smc_format_power_report(readings, count,
						report, SMC_REPORT_BUFFER_SIZE);

					if (device->power_cache == NULL) {
						device->power_cache
							= (char*)malloc(SMC_REPORT_BUFFER_SIZE);
					}
					if (device->power_cache != NULL) {
						memcpy(device->power_cache, report, reportLength + 1);
						device->power_cache_length = reportLength;
						device->power_cache_time = system_time();
					}
				}
			}
		}

		if (interrupted) {
			*_length = 0;
			return B_INTERRUPTED;
		}
	}

	size_t toCopy = min_c(reportLength, *_length);
	if (toCopy > 0 && (!is_user_address_range(buffer, toCopy)
			|| user_memcpy(buffer, report, toCopy) != B_OK)) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	*_length = toCopy;
	return B_OK;
}


//	#pragma mark - driver module API


static float
apple_smc_support(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "acpi") != 0) {
		return 0.0f;
	}

	uint32 deviceType;
	if (sDeviceManager->get_attr_uint32(parent, ACPI_DEVICE_TYPE_ITEM,
			&deviceType, false) != B_OK
		|| deviceType != ACPI_TYPE_DEVICE) {
		return 0.0f;
	}

	const char* hid;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
			false) != B_OK) {
		return 0.0f;
	}

	return strcmp(hid, SMC_ACPI_HID) == 0 ? 0.6f : 0.0f;
}


static status_t
apple_smc_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "Apple SMC" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, APPLE_SMC_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
apple_smc_init_driver(device_node* node, void** _driverCookie)
{
	device_node* parent = sDeviceManager->get_parent_node(node);
	acpi_device_module_info* acpi = NULL;
	acpi_device acpiCookie = NULL;
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&acpi, (void**)&acpiCookie);
	sDeviceManager->put_node(parent);
	if (status != B_OK || acpi == NULL || acpiCookie == NULL)
		return status != B_OK ? status : B_ERROR;

	smc_io_range range;
	memset(&range, 0, sizeof(range));
	status = acpi->walk_resources(acpiCookie, (char*)"_CRS", smc_parse_crs,
		&range);
	if (status != B_OK || !range.found) {
		ERROR("no usable I/O port range found in _CRS\n");
		return B_DEVICE_NOT_FOUND;
	}

	apple_smc_device* device
		= (apple_smc_device*)calloc(1, sizeof(apple_smc_device));
	if (device == NULL)
		return B_NO_MEMORY;

	device->node = node;
	device->io_base = range.base;
	device->io_length = range.length;
	mutex_init(&device->lock, "apple_smc");

	// Verify SMC responds by reading the total key count ("#KEY")
	uint8 countBytes[4];
	status = smc_read_key(device, SMC_CMD_READ_KEY, SMC_KEY_COUNT, countBytes,
		sizeof(countBytes));
	if (status != B_OK) {
		ERROR("SMC at %#" B_PRIx32 " did not respond: %s\n", device->io_base,
			strerror(status));
		mutex_destroy(&device->lock);
		free(device);
		return B_DEVICE_NOT_FOUND;
	}

	uint32 keyCount = ((uint32)countBytes[0] << 24)
		| ((uint32)countBytes[1] << 16)
		| ((uint32)countBytes[2] << 8)
		| (uint32)countBytes[3];

	// Probe whether this Mac has a keyboard backlight ("LKSB", 2 bytes)
	uint8 keyInfo[6];
	memset(keyInfo, 0, sizeof(keyInfo));
	if (smc_read_key(device, SMC_CMD_GET_KEY_INFO, SMC_KEY_KBD_BACKLIGHT,
			keyInfo, sizeof(keyInfo)) == B_OK && keyInfo[0] == 2) {
		device->has_kbd_backlight = true;

		// Seed the cached level from hardware when LKSB is readable; on
		// models where LKSB is write-only, write 0 so cache and hardware match.
		uint8 lksb[2];
		if (smc_read_key(device, SMC_CMD_READ_KEY, SMC_KEY_KBD_BACKLIGHT,
				lksb, sizeof(lksb)) == B_OK) {
			device->kbd_backlight = lksb[0];
		} else {
			MutexLocker locker(device->lock);
			smc_set_kbd_backlight_locked(device, 0);
		}
	}

	smc_probe_fans_locked(device);
	smc_probe_sensors_locked(device, keyCount);

	dprintf("apple_smc: SMC at %#" B_PRIx32 ", %" B_PRIu32 " keys%s, "
		"%u fans, %" B_PRIu32 " temp sensors, %" B_PRIu32 " power sensors\n",
		device->io_base, keyCount,
		device->has_kbd_backlight ? ", keyboard backlight supported" : "",
		(unsigned)device->fan_count, device->temp_sensor_count,
		device->power_sensor_count);

	*_driverCookie = device;
	return B_OK;
}


static void
apple_smc_uninit_driver(void* driverCookie)
{
	apple_smc_device* device = (apple_smc_device*)driverCookie;
	free(device->power_cache);
	mutex_destroy(&device->lock);
	free(device);
}


static status_t
apple_smc_register_child_devices(void* driverCookie)
{
	apple_smc_device* device = (apple_smc_device*)driverCookie;
	status_t status = B_OK;

	if (device->has_kbd_backlight) {
		status_t kbdStatus = sDeviceManager->publish_device(device->node,
			KBD_BACKLIGHT_PATH, APPLE_SMC_DEVICE_MODULE_NAME);
		if (kbdStatus != B_OK) {
			ERROR("failed to publish %s: %s\n", KBD_BACKLIGHT_PATH,
				strerror(kbdStatus));
			status = kbdStatus;
		}
	}

	if (device->temp_sensor_count > 0) {
		status_t thermalStatus = sDeviceManager->publish_device(device->node,
			THERMAL_DEVICE_PATH, APPLE_SMC_THERMAL_MODULE_NAME);
		if (thermalStatus != B_OK) {
			ERROR("failed to publish %s: %s\n", THERMAL_DEVICE_PATH,
				strerror(thermalStatus));
			if (status == B_OK)
				status = thermalStatus;
		}
	}

	if (device->fan_count > 0) {
		status_t fansStatus = sDeviceManager->publish_device(device->node,
			FANS_DEVICE_PATH, APPLE_SMC_FANS_MODULE_NAME);
		if (fansStatus != B_OK) {
			ERROR("failed to publish %s: %s\n", FANS_DEVICE_PATH,
				strerror(fansStatus));
			if (status == B_OK)
				status = fansStatus;
		}
	}

	if (device->power_sensor_count > 0) {
		status_t powerStatus = sDeviceManager->publish_device(device->node,
			POWER_DEVICE_PATH, APPLE_SMC_POWER_MODULE_NAME);
		if (powerStatus != B_OK) {
			ERROR("failed to publish %s: %s\n", POWER_DEVICE_PATH,
				strerror(powerStatus));
			if (status == B_OK)
				status = powerStatus;
		}
	}

	return status;
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ B_ISA_MODULE_NAME, (module_info**)&sISA },
	{}
};


driver_module_info apple_smc_driver_module = {
	{
		APPLE_SMC_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	apple_smc_support,
	apple_smc_register_device,
	apple_smc_init_driver,
	apple_smc_uninit_driver,
	apple_smc_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


struct device_module_info apple_smc_device_module = {
	{
		APPLE_SMC_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	apple_smc_init_device,
	apple_smc_uninit_device,
	NULL,	// removed

	apple_smc_open,
	apple_smc_close,
	apple_smc_free,
	apple_smc_read,
	apple_smc_write,
	NULL,	// io
	apple_smc_control,
	NULL,	// select
	NULL	// deselect
};


struct device_module_info apple_smc_thermal_device_module = {
	{
		APPLE_SMC_THERMAL_MODULE_NAME,
		0,
		NULL
	},

	apple_smc_init_device,
	apple_smc_uninit_device,
	NULL,	// removed

	apple_smc_open,
	apple_smc_close,
	apple_smc_free,
	apple_smc_thermal_read,
	apple_smc_readonly_write,
	NULL,	// io
	apple_smc_control,
	NULL,	// select
	NULL	// deselect
};


struct device_module_info apple_smc_fans_device_module = {
	{
		APPLE_SMC_FANS_MODULE_NAME,
		0,
		NULL
	},

	apple_smc_init_device,
	apple_smc_uninit_device,
	NULL,	// removed

	apple_smc_open,
	apple_smc_close,
	apple_smc_free,
	apple_smc_fans_read,
	apple_smc_readonly_write,
	NULL,	// io
	apple_smc_control,
	NULL,	// select
	NULL	// deselect
};


struct device_module_info apple_smc_power_device_module = {
	{
		APPLE_SMC_POWER_MODULE_NAME,
		0,
		NULL
	},

	apple_smc_init_device,
	apple_smc_uninit_device,
	NULL,	// removed

	apple_smc_open,
	apple_smc_close,
	apple_smc_free,
	apple_smc_power_read,
	apple_smc_readonly_write,
	NULL,	// io
	apple_smc_control,
	NULL,	// select
	NULL	// deselect
};


module_info* modules[] = {
	(module_info*)&apple_smc_driver_module,
	(module_info*)&apple_smc_device_module,
	(module_info*)&apple_smc_thermal_device_module,
	(module_info*)&apple_smc_fans_device_module,
	(module_info*)&apple_smc_power_device_module,
	NULL
};
