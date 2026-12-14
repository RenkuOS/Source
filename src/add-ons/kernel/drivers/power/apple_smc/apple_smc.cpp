/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Apple System Management Controller (ACPI device APP0001) driver for
 * Intel-based Mac systems. Exposes keyboard backlight control (SMC key
 * "LKSB") at /dev/misc/kbd_backlight: reading returns the current level
 * (0..255), and writing accepts an absolute level ("0".."255"), a percentage
 * ("0%".."100%"), or a signed relative step ("+25", "-25").
 *
 * The LPC I/O port protocol, status flag handshaking, and "LKSB" key format
 * were checked against Linux's drivers/hwmon/applesmc.c; no code was taken
 * from Linux.
 */


#include <ACPI.h>
#include <ByteOrder.h>
#include <Drivers.h>
#include <ISA.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#	include "acpi.h"
}


#define APPLE_SMC_DRIVER_MODULE_NAME	"drivers/power/apple_smc/driver_v1"
#define APPLE_SMC_DEVICE_MODULE_NAME	"drivers/power/apple_smc/device_v1"
#define KBD_BACKLIGHT_PATH				"misc/kbd_backlight"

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
#define SMC_CMD_GET_KEY_INFO			0x13

#define SMC_INITIAL_WAIT_US				8
#define SMC_WAIT_ITERATIONS				24
#define SMC_FLUSH_LIMIT					16

#define SMC_KEY_COUNT					"#KEY"
#define SMC_KEY_KBD_BACKLIGHT			"LKSB"

//#define TRACE_APPLE_SMC
#ifdef TRACE_APPLE_SMC
#	define TRACE(x...) dprintf("apple_smc: " x)
#else
#	define TRACE(x...)
#endif
#define ERROR(x...) dprintf("apple_smc: " x)


static device_manager_info* sDeviceManager;
static isa_module_info* sISA;


typedef struct apple_smc_device {
	device_node*	node;
	uint32			io_base;
	uint32			io_length;
	bool			has_kbd_backlight;
	uint8			kbd_backlight;
	mutex			lock;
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

	dprintf("apple_smc: SMC at %#" B_PRIx32 ", %" B_PRIu32 " keys%s\n",
		device->io_base, keyCount,
		device->has_kbd_backlight ? ", keyboard backlight supported" : "");

	*_driverCookie = device;
	return B_OK;
}


static void
apple_smc_uninit_driver(void* driverCookie)
{
	apple_smc_device* device = (apple_smc_device*)driverCookie;
	mutex_destroy(&device->lock);
	free(device);
}


static status_t
apple_smc_register_child_devices(void* driverCookie)
{
	apple_smc_device* device = (apple_smc_device*)driverCookie;
	if (!device->has_kbd_backlight)
		return B_OK;

	return sDeviceManager->publish_device(device->node, KBD_BACKLIGHT_PATH,
		APPLE_SMC_DEVICE_MODULE_NAME);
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


module_info* modules[] = {
	(module_info*)&apple_smc_driver_module,
	(module_info*)&apple_smc_device_module,
	NULL
};
