/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Temperature of the Amlogic S905X, as its system control processor reports
	it (the meson_scpi module), in whole degrees.

	The device reads like the other thermal drivers (acpi_thermal,
	pch_thermal), and answers drvOpGetThermalType as pch_thermal does.
*/


#include <Drivers.h>
#include <KernelExport.h>

#include <stdio.h>
#include <string.h>

#include <kernel.h>
#include <meson_scpi.h>


// Linux switches the SoC off at this temperature ("cpu-critical" in
// meson-gx.dtsi). The highest junction temperature is 125 C (S905X datasheet,
// table II.10.1).
static const int32 kCriticalTemperature = 110;

// as pch_thermal and acpi_thermal
enum {
	drvOpGetThermalType = B_DEVICE_OP_CODES_END + 10001,
};

struct meson_thermal_type {
	uint32	critical_temp;	// in 1/10 C
	uint32	current_temp;
	uint32	hot_temp;
};


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = {
	"power/meson_thermal/0",
	NULL
};

static meson_scpi_module_info* sSCPI;


//	#pragma mark - device hooks


static status_t
meson_thermal_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}


static status_t
meson_thermal_close(void* cookie)
{
	return B_OK;
}


static status_t
meson_thermal_free(void* cookie)
{
	return B_OK;
}


static status_t
meson_thermal_read(void* cookie, off_t position, void* buffer,
	size_t* numBytes)
{
	size_t size = *numBytes;
	*numBytes = 0;
	if (position != 0)
		return B_OK;

	int32 celsius;
	status_t status = sSCPI->get_temperature(&celsius);
	if (status != B_OK)
		return status;

	char text[128];
	size_t length = snprintf(text, sizeof(text),
		"  Critical Temperature: %" B_PRId32 ".0 C\n"
		"  Current Temperature: %" B_PRId32 ".0 C\n",
		kCriticalTemperature, celsius);
	length = min_c(size, length);
	if (!IS_USER_ADDRESS(buffer) || user_memcpy(buffer, text, length) != B_OK)
		return B_BAD_ADDRESS;

	*numBytes = length;
	return B_OK;
}


static status_t
meson_thermal_write(void* cookie, off_t position, const void* buffer,
	size_t* numBytes)
{
	*numBytes = 0;
	return B_NOT_ALLOWED;
}


static status_t
meson_thermal_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (op != drvOpGetThermalType)
		return B_DEV_INVALID_IOCTL;
	if (length < sizeof(meson_thermal_type))
		return B_BAD_VALUE;

	int32 celsius;
	status_t status = sSCPI->get_temperature(&celsius);
	if (status != B_OK)
		return status;

	meson_thermal_type type = { (uint32)kCriticalTemperature * 10,
		(uint32)celsius * 10, 0 };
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
	// the module only loads on this SoC
	module_info* module;
	status_t status = get_module(MESON_SCPI_MODULE_NAME, &module);
	if (status == B_OK)
		put_module(MESON_SCPI_MODULE_NAME);
	return status;
}


status_t
init_driver()
{
	status_t status = get_module(MESON_SCPI_MODULE_NAME,
		(module_info**)&sSCPI);
	if (status != B_OK)
		return status;

	int32 celsius;
	status = sSCPI->get_temperature(&celsius);
	if (status != B_OK) {
		dprintf("meson_thermal: no temperature: %s\n", strerror(status));
		put_module(MESON_SCPI_MODULE_NAME);
		return status;
	}
	dprintf("meson_thermal: %" B_PRId32 " C\n", celsius);
	return B_OK;
}


void
uninit_driver()
{
	put_module(MESON_SCPI_MODULE_NAME);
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
		meson_thermal_open,
		meson_thermal_close,
		meson_thermal_free,
		meson_thermal_control,
		meson_thermal_read,
		meson_thermal_write,
	};

	return &hooks;
}
