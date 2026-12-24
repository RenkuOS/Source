/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	The temperature sensor of the Toshiba AC100, an ADT7421 (register
	compatible with the ADT7461), on the DVC I2C bus that the kernel drives for
	the power management IC. It measures the board ("local") and, through a
	diode on the chip, the Tegra 2 ("remote").
	/dev/sensor/adt7461 reads as text, in degrees Celsius; its "Current
	Temperature" line is the one ActivityMonitor shows.
*/


#include <stdio.h>
#include <string.h>

#include <Drivers.h>
#include <KernelExport.h>


#define ADT7461_ADDRESS				0x4c

#define ADT7461_LOCAL_TEMP			0x00
#define ADT7461_REMOTE_TEMP_HIGH	0x01
#define ADT7461_STATUS				0x02
#define ADT7461_CONFIG				0x03
#define ADT7461_CONVERSION_RATE		0x04
#define ADT7461_REMOTE_TEMP_LOW		0x10
#define ADT7461_REMOTE_OFFSET_HIGH	0x11
#define ADT7461_WRITE_REMOTE_OFFSET	0x11
#define ADT7461_MANUFACTURER_ID		0xfe
#define ADT7461_DIE_REVISION		0xff

#define ADT7461_CONFIG_EXTENDED		(1 << 2)
	// 0 is then -64 degrees, for the range -64 to 191
#define ADT7461_MANUFACTURER_ADI	0x41

#define TRACE_ALWAYS(x...)			dprintf("adt7461: " x)


// in the kernel, next to the clock of the power management IC
extern "C" status_t arm_dvc_i2c_read(uint8 address, uint8 reg, uint8* data,
	uint32 length);
extern "C" status_t arm_dvc_i2c_write(uint8 address, uint8 reg,
	const uint8* data, uint32 length);


static const char* sDeviceNames[] = { "sensor/adt7461", NULL };

int32 api_version = B_CUR_DRIVER_API_VERSION;

// Whether the remote (CPU) channel stores new results. On some units it
// keeps the same value forever, whatever the load.
static bool sRemoteWorks = true;


static status_t
read_register(uint8 reg, uint8* _value)
{
	return arm_dvc_i2c_read(ADT7461_ADDRESS, reg, _value, 1);
}


/*!	Reads both temperatures in quarters of a degree. */
static status_t
read_temperatures(int32* _local, int32* _remote, uint8* _status)
{
	uint8 config, local, high, low, status;
	status_t result = read_register(ADT7461_CONFIG, &config);
	if (result == B_OK)
		result = read_register(ADT7461_LOCAL_TEMP, &local);
	// the high byte latches the low one, so it is read first
	if (result == B_OK)
		result = read_register(ADT7461_REMOTE_TEMP_HIGH, &high);
	if (result == B_OK)
		result = read_register(ADT7461_REMOTE_TEMP_LOW, &low);
	if (result == B_OK)
		result = read_register(ADT7461_STATUS, &status);
	if (result != B_OK)
		return result;

	// two's complement, or in the extended range unsigned from -64 degrees on
	if ((config & ADT7461_CONFIG_EXTENDED) != 0) {
		*_local = (local - 64) * 4;
		*_remote = (high - 64) * 4 + (low >> 6);
	} else {
		*_local = (int8)local * 4;
		*_remote = (int8)high * 4 + (low >> 6);
	}
	*_status = status;
	return B_OK;
}


/*!	Checks that the remote channel stores new results: its value has to follow
	a change of the remote offset, which the sensor adds to each conversion.
*/
static bool
check_remote_channel()
{
	uint8 offset;
	int32 local, before, after;
	uint8 status;
	if (read_register(ADT7461_REMOTE_OFFSET_HIGH, &offset) != B_OK
		|| read_temperatures(&local, &before, &status) != B_OK) {
		return true;
	}

	// a conversion takes 16 s >> rate; do not wait for slow ones
	uint8 rate = 0;
	if (read_register(ADT7461_CONVERSION_RATE, &rate) != B_OK || rate < 4)
		return true;
	bigtime_t period = 16000000 >> min_c(rate, 10);

	// +4 degrees, then wait for two conversions
	uint8 testOffset = offset + 4;
	if (arm_dvc_i2c_write(ADT7461_ADDRESS, ADT7461_WRITE_REMOTE_OFFSET,
			&testOffset, 1) != B_OK) {
		return true;
	}
	snooze(2 * period + 50000);

	status_t result = read_temperatures(&local, &after, &status);

	// with the wrong offset the CPU temperature must not be used
	status_t restored = B_ERROR;
	for (int32 i = 0; i < 5 && restored != B_OK; i++) {
		if (i > 0)
			snooze(10000);
		restored = arm_dvc_i2c_write(ADT7461_ADDRESS,
			ADT7461_WRITE_REMOTE_OFFSET, &offset, 1);
	}
	if (restored != B_OK) {
		dprintf("adt7461: cannot restore the remote offset: %s\n",
			strerror(restored));
		return false;
	}
	if (result != B_OK)
		return true;

	// 4 degrees are 16 quarters, allow for a real change in the meantime
	return after - before >= 8;
}


static int
format_temperature(char* buffer, size_t size, int32 quarters)
{
	const char* sign = quarters < 0 ? "-" : "";
	if (quarters < 0)
		quarters = -quarters;
	return snprintf(buffer, size, "%s%" B_PRId32 ".%02" B_PRId32, sign,
		quarters / 4, quarters % 4 * 25);
}


//	#pragma mark - device hooks


static status_t
adt7461_open(const char* name, uint32 flags, void** _cookie)
{
	*_cookie = NULL;
	return B_OK;
}


static status_t
adt7461_close(void* cookie)
{
	return B_OK;
}


static status_t
adt7461_free(void* cookie)
{
	return B_OK;
}


static status_t
adt7461_control(void* cookie, uint32 op, void* arg, size_t length)
{
	if (op == B_GET_DEVICE_NAME) {
		const char* name = sRemoteWorks ? "CPU" : "Board";
		return user_strlcpy((char*)arg, name, length) < B_OK
			? B_BAD_ADDRESS : B_OK;
	}
	return B_DEV_INVALID_IOCTL;
}


static status_t
adt7461_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	int32 local, remote;
	uint8 status;
	status_t result = read_temperatures(&local, &remote, &status);
	if (result != B_OK) {
		*_length = 0;
		return result;
	}

	char localText[16], remoteText[16];
	format_temperature(localText, sizeof(localText), local);
	format_temperature(remoteText, sizeof(remoteText), remote);

	uint8 config = 0, rate = 0, offset = 0;
	read_register(ADT7461_CONFIG, &config);
	read_register(ADT7461_CONVERSION_RATE, &rate);
	read_register(ADT7461_REMOTE_OFFSET_HIGH, &offset);

	char text[256];
	size_t textLength = snprintf(text, sizeof(text), "cpu %s%s\nboard %s C\n"
		"status %#04x config %#04x rate %#04x offset %#04x\n"
		"  Current Temperature: %s C\n", sRemoteWorks ? remoteText : "n/a",
		sRemoteWorks ? " C" : "", localText, status, config, rate, offset,
		sRemoteWorks ? remoteText : localText);

	if (position < 0 || (size_t)position >= textLength) {
		*_length = 0;
		return B_OK;
	}
	size_t length = min_c(*_length, textLength - (size_t)position);
	if (user_memcpy(buffer, text + position, length) != B_OK)
		return B_BAD_ADDRESS;
	*_length = length;
	return B_OK;
}


static status_t
adt7461_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static device_hooks sDeviceHooks = {
	adt7461_open,
	adt7461_close,
	adt7461_free,
	adt7461_control,
	adt7461_read,
	adt7461_write,
};


//	#pragma mark - driver


status_t
init_hardware(void)
{
	uint8 manufacturer, revision;
	status_t status = read_register(ADT7461_MANUFACTURER_ID, &manufacturer);
	if (status == B_OK)
		status = read_register(ADT7461_DIE_REVISION, &revision);
	if (status != B_OK)
		return status;
	if (manufacturer != ADT7461_MANUFACTURER_ADI)
		return B_DEVICE_NOT_FOUND;

	int32 local, remote;
	uint8 sensorStatus;
	status = read_temperatures(&local, &remote, &sensorStatus);
	if (status == B_OK) {
		char localText[16], remoteText[16];
		format_temperature(localText, sizeof(localText), local);
		format_temperature(remoteText, sizeof(remoteText), remote);
		TRACE_ALWAYS("revision %#x: cpu %s C, board %s C, status %#x\n",
			revision, remoteText, localText, sensorStatus);
	}
	return status;
}


status_t
init_driver(void)
{
	sRemoteWorks = check_remote_channel();
	if (!sRemoteWorks) {
		TRACE_ALWAYS("the cpu channel does not update, reporting the board "
			"temperature\n");
	}
	return B_OK;
}


void
uninit_driver(void)
{
}


const char**
publish_devices(void)
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	return &sDeviceHooks;
}
