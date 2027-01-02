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

	At the critical temperature the driver switches the system off, for the
	power daemon as if the power button was pressed: it publishes a button for
	that. If the system is still running and as hot after kGracePeriod, it uses
	the kernel's own shutdown.

	A wrong reading must not do that. It takes kCriticalReadings in a row, and
	the SoC must have been seen warming up: it can't get from below
	kHotTemperature to the critical temperature between two readings. A wrong
	low reading must not undo that either: the SoC counts as cooled down only
	after kCoolReadings below kHotTemperature in a row.
*/


#include <Drivers.h>
#include <KernelExport.h>

#include <stdio.h>
#include <string.h>

#include <fs/select_sync_pool.h>
#include <kernel.h>
#include <lock.h>
#include <meson_scpi.h>
#include <util/AutoLock.h>


// Linux switches the SoC off at this temperature ("cpu-critical" in
// meson-gx.dtsi). The highest junction temperature is 125 C (S905X datasheet,
// table II.10.1).
static const int32 kCriticalTemperature = 110;
static const int32 kHotTemperature = 90;

static const bigtime_t kReadInterval = 1000000;
static const int32 kCriticalReadings = 3;
static const int32 kCoolReadings = 3;
static const bigtime_t kGracePeriod = 30000000;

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
	"power/button/power_meson_thermal",
	NULL
};

static meson_scpi_module_info* sSCPI;

static thread_id sThread = -1;
static volatile bool sQuit;

static mutex sButtonLock = MUTEX_INITIALIZER("meson thermal button");
static uint8 sButtonPressed;
static select_sync_pool* sButtonPool;


static void
press_power_button()
{
	MutexLocker locker(sButtonLock);
	sButtonPressed = 1;
	if (sButtonPool != NULL)
		notify_select_event_pool(sButtonPool, B_SELECT_READ);
}


static status_t
critical_thread(void*)
{
	bool warmedUp = false;
	bool ignored = false;
	int32 criticalReadings = 0;
	int32 coolReadings = 0;
	bigtime_t pressed = 0;

	while (!sQuit) {
		snooze(kReadInterval);

		int32 celsius;
		if (sSCPI->get_temperature(&celsius) != B_OK)
			continue;

		if (celsius < kCriticalTemperature) {
			ignored = false;
			criticalReadings = 0;
			if (celsius >= kHotTemperature) {
				warmedUp = true;
				coolReadings = 0;
			} else if (++coolReadings >= kCoolReadings) {
				warmedUp = false;
				pressed = 0;
			}
			continue;
		}
		coolReadings = 0;
		if (!warmedUp) {
			if (!ignored) {
				dprintf("meson_thermal: ignoring a sudden %" B_PRId32 " C\n",
					celsius);
			}
			ignored = true;
			continue;
		}
		if (++criticalReadings < kCriticalReadings)
			continue;

		if (pressed == 0) {
			dprintf("meson_thermal: critical temperature, %" B_PRId32
				" C: shutting down\n", celsius);
			pressed = system_time();
			press_power_button();
		} else if (system_time() - pressed >= kGracePeriod) {
			dprintf("meson_thermal: still %" B_PRId32 " C: switching off\n",
				celsius);
			system_shutdown(false);
			pressed = system_time();
		}
	}
	return B_OK;
}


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


//	#pragma mark - power button hooks


static status_t
button_read(void* cookie, off_t position, void* buffer, size_t* numBytes)
{
	size_t size = *numBytes;
	*numBytes = 0;
	if (size < 1)
		return B_BAD_VALUE;

	MutexLocker locker(sButtonLock);
	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(buffer, &sButtonPressed, 1) != B_OK) {
		return B_BAD_ADDRESS;
	}
	sButtonPressed = 0;
	*numBytes = 1;
	return B_OK;
}


static status_t
button_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


static status_t
button_select(void* cookie, uint8 event, uint32 ref, selectsync* sync)
{
	if (event != B_SELECT_READ)
		return B_BAD_VALUE;

	MutexLocker locker(sButtonLock);
	status_t status = add_select_sync_pool_entry(&sButtonPool, sync, event);
	if (status == B_OK && sButtonPressed != 0)
		notify_select_event(sync, event);
	return status;
}


static status_t
button_deselect(void* cookie, uint8 event, selectsync* sync)
{
	if (event != B_SELECT_READ)
		return B_BAD_VALUE;

	MutexLocker locker(sButtonLock);
	return remove_select_sync_pool_entry(&sButtonPool, sync, event);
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

	sQuit = false;
	sThread = spawn_kernel_thread(critical_thread, "meson thermal",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	if (sThread < 0) {
		put_module(MESON_SCPI_MODULE_NAME);
		return sThread;
	}
	resume_thread(sThread);
	return B_OK;
}


void
uninit_driver()
{
	sQuit = true;
	wait_for_thread(sThread, NULL);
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

	static device_hooks buttonHooks = {
		meson_thermal_open,
		meson_thermal_close,
		meson_thermal_free,
		button_control,
		button_read,
		meson_thermal_write,
		button_select,
		button_deselect,
	};

	return strcmp(name, sDeviceNames[1]) == 0 ? &buttonHooks : &hooks;
}
