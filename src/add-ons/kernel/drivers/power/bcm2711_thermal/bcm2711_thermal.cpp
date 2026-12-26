/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Temperature, clocks and throttling of the Raspberry Pi 4 / 400 / CM4, as
	the VideoCore firmware reports them through its mailbox (the
	bcm2711_mailbox module, which only loads under the Raspberry Pi UEFI
	firmware).

	The device reads like the other thermal drivers (acpi_thermal,
	pch_thermal): "Current Temperature" is the SoC's, "Critical Temperature"
	the firmware's limit. Lines with the clocks and the throttling state
	follow. drvOpGetThermalType answers as with pch_thermal.
*/


#include <Drivers.h>
#include <KernelExport.h>

#include <stdio.h>
#include <string.h>

#include <bcm2711_mailbox.h>
#include <kernel.h>


#define ERROR(x...)	dprintf("bcm2711_thermal: " x)

// property tags of the firmware
static const uint32 kTagGetClockRate = 0x00030002;
static const uint32 kTagGetMaxClockRate = 0x00030004;
static const uint32 kTagGetTemperature = 0x00030006;
static const uint32 kTagGetMaxTemperature = 0x0003000a;
static const uint32 kTagGetThrottled = 0x00030046;
static const uint32 kTagGetClockRateMeasured = 0x00030047;

// GET_THROTTLED: the state now in bits 3:0, since boot in bits 19:16
static const struct {
	uint32		bit;
	const char*	name;
} kThrottleBits[] = {
	{ 0, "under-voltage" },
	{ 1, "ARM frequency capped" },
	{ 2, "throttled" },
	{ 3, "soft temperature limit" },
};

static const struct {
	uint32		id;
	const char*	name;
} kClocks[] = {
	{ 3, "ARM" },
	{ 4, "Core" },
	{ 8, "SDRAM" },
	{ 5, "V3D" },
};

// as pch_thermal and acpi_thermal
enum {
	drvOpGetThermalType = B_DEVICE_OP_CODES_END + 10001,
};

struct bcm2711_thermal_type {
	uint32	critical_temp;	// in 1/10 C
	uint32	current_temp;
	uint32	hot_temp;
};


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = {
	"power/bcm2711_thermal/0",
	NULL
};

static bcm2711_mailbox_module_info* sMailbox;


/*!	Asks the firmware for a value that takes an id: a temperature sensor or a
	clock. Returns 0 if it doesn't answer.
*/
static uint32
firmware_value(uint32 tag, uint32 id)
{
	uint32 values[2] = { id, 0 };
	if (sMailbox->property(tag, values, 2) != B_OK || values[0] != id)
		return 0;
	return values[1];
}


/*!	The temperatures in 1/10 C; false if the firmware doesn't say. */
static bool
read_temperatures(int32& current, int32& critical)
{
	// in 1/1000 C, from sensor 0, the SoC
	uint32 milli = firmware_value(kTagGetTemperature, 0);
	if (milli == 0)
		return false;
	current = milli / 100;
	critical = firmware_value(kTagGetMaxTemperature, 0) / 100;
	return true;
}


static size_t
append_flags(char* buffer, size_t size, uint32 throttled, uint32 shift)
{
	size_t length = 0;
	for (size_t i = 0; i < B_COUNT_OF(kThrottleBits); i++) {
		if ((throttled & (1u << (kThrottleBits[i].bit + shift))) == 0)
			continue;
		length += snprintf(buffer + length, size - length, "%s%s",
			length > 0 ? ", " : "", kThrottleBits[i].name);
		if (length >= size)
			return size - 1;
	}
	if (length == 0)
		length = snprintf(buffer, size, "none");
	return min_c(length, size - 1);
}


/*!	Prints the state into \a buffer, returns the length. */
static size_t
format_state(char* buffer, size_t size)
{
	size_t length = 0;
	int32 current, critical;
	if (read_temperatures(current, critical)) {
		length += snprintf(buffer + length, size - length,
			"  Critical Temperature: %" B_PRId32 ".%" B_PRId32 " C\n"
			"  Current Temperature: %" B_PRId32 ".%" B_PRId32 " C\n",
			critical / 10, critical % 10, current / 10, current % 10);
	}

	for (size_t i = 0; i < B_COUNT_OF(kClocks) && length < size; i++) {
		uint32 rate = firmware_value(kTagGetClockRate, kClocks[i].id);
		uint32 measured = firmware_value(kTagGetClockRateMeasured,
			kClocks[i].id);
		uint32 max = firmware_value(kTagGetMaxClockRate, kClocks[i].id);
		if (rate == 0 && measured == 0)
			continue;
		// The firmware doesn't measure every clock (SDRAM).
		char measuredText[32] = "";
		if (measured != 0) {
			snprintf(measuredText, sizeof(measuredText),
				"measured %" B_PRIu32 " MHz, ", measured / 1000000);
		}
		length += snprintf(buffer + length, size - length,
			"  %s clock: %" B_PRIu32 " MHz (%smax %" B_PRIu32 " MHz)\n",
			kClocks[i].name, rate / 1000000, measuredText, max / 1000000);
	}

	// Asked with 0, so that no "since boot" bit is cleared.
	uint32 throttled = 0;
	if (length < size
		&& sMailbox->property(kTagGetThrottled, &throttled, 1) == B_OK) {
		length += snprintf(buffer + length, size - length,
			"  Throttled: %#" B_PRIx32 "\n  Now: ", throttled);
		if (length < size) {
			length += append_flags(buffer + length, size - length,
				throttled, 0);
		}
		if (length < size) {
			length += snprintf(buffer + length, size - length,
				"\n  Since boot: ");
		}
		if (length < size) {
			length += append_flags(buffer + length, size - length,
				throttled, 16);
		}
		if (length < size)
			length += snprintf(buffer + length, size - length, "\n");
	}
	return min_c(length, size - 1);
}


//	#pragma mark - device hooks


static status_t
bcm2711_thermal_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}


static status_t
bcm2711_thermal_close(void* cookie)
{
	return B_OK;
}


static status_t
bcm2711_thermal_free(void* cookie)
{
	return B_OK;
}


static status_t
bcm2711_thermal_read(void* cookie, off_t position, void* buffer,
	size_t* numBytes)
{
	if (position != 0) {
		*numBytes = 0;
		return B_OK;
	}

	char text[1024];
	size_t length = format_state(text, sizeof(text));
	length = min_c(*numBytes, length);
	if (!IS_USER_ADDRESS(buffer) || user_memcpy(buffer, text, length) != B_OK)
		return B_BAD_ADDRESS;

	*numBytes = length;
	return B_OK;
}


static status_t
bcm2711_thermal_write(void* cookie, off_t position, const void* buffer,
	size_t* numBytes)
{
	*numBytes = 0;
	return B_NOT_ALLOWED;
}


static status_t
bcm2711_thermal_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (op != drvOpGetThermalType)
		return B_DEV_INVALID_IOCTL;
	if (length < sizeof(bcm2711_thermal_type))
		return B_BAD_VALUE;

	int32 current, critical;
	if (!read_temperatures(current, critical))
		return B_DEVICE_NOT_FOUND;
	bcm2711_thermal_type type = { (uint32)critical, (uint32)current, 0 };
	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(buffer, &type, sizeof(type)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	return B_OK;
}


//	#pragma mark - driver hooks


status_t
init_hardware()
{
	// The mailbox module only loads under the Raspberry Pi UEFI firmware.
	module_info* mailbox;
	if (get_module(BCM2711_MAILBOX_MODULE_NAME, &mailbox) != B_OK)
		return B_ERROR;
	put_module(BCM2711_MAILBOX_MODULE_NAME);
	return B_OK;
}


status_t
init_driver()
{
	status_t status = get_module(BCM2711_MAILBOX_MODULE_NAME,
		(module_info**)&sMailbox);
	if (status != B_OK)
		return status;

	int32 current, critical;
	if (!read_temperatures(current, critical)) {
		ERROR("the firmware reports no temperature\n");
		put_module(BCM2711_MAILBOX_MODULE_NAME);
		return B_DEVICE_NOT_FOUND;
	}
	dprintf("bcm2711_thermal: %" B_PRId32 ".%" B_PRId32 " C, limit %" B_PRId32
		".%" B_PRId32 " C\n", current / 10, current % 10, critical / 10,
		critical % 10);
	return B_OK;
}


void
uninit_driver()
{
	put_module(BCM2711_MAILBOX_MODULE_NAME);
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	static device_hooks hooks = {
		bcm2711_thermal_open,
		bcm2711_thermal_close,
		bcm2711_thermal_free,
		bcm2711_thermal_control,
		bcm2711_thermal_read,
		bcm2711_thermal_write,
	};

	return &hooks;
}
