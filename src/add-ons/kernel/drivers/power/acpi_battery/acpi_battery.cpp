/*
 * Copyright 2009, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Clemens Zeidler, haiku@clemens-zeidler.de
 *		Alexander von Gluck, kallisti5@unixzen.com
 */


#include <ACPI.h>
#include <condition_variable.h>
#include <Drivers.h>
#include <Errors.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drivers/smbios.h>
#include <kernel.h>

#include "device/power_managment.h"
#include "thinkpad_charge.h"


struct battery_driver_cookie {
	device_node*				node;
	acpi_device_module_info*	acpi;
	acpi_device					acpi_cookie;
	bool						absent;
	bool						ignore_sta;
};


struct battery_device_cookie {
	battery_driver_cookie*		driver_cookie;
	int32						stop_watching;
};


#define ACPI_BATTERY_DRIVER_NAME "drivers/power/acpi_battery/driver_v1"
#define ACPI_BATTERY_DEVICE_NAME "drivers/power/acpi_battery/device_v1"

/* Base Namespace devices are published to */
#define ACPI_BATTERY_BASENAME "power/acpi_battery/%d"

// name of pnp generator of path ids
#define ACPI_BATTERY_PATHID_GENERATOR "acpi_battery/path_id"

#define ACPI_NAME_BATTERY "PNP0C0A"

//#define TRACE_BATTERY
#ifdef TRACE_BATTERY
#	define TRACE(x...) dprintf("acpi_battery: " x)
#else
#	define TRACE(x...)
#endif
#define ERROR(x...) dprintf("acpi_battery: " x)

#define ACPI_STA_DEVICE_PRESENT		0x01


static device_manager_info *sDeviceManager;
static ConditionVariable sBatteryCondition;


inline uint32
GetUint32(acpi_object_type* pointer)
{
	return (pointer->object_type == ACPI_TYPE_INTEGER)
		? pointer->integer.integer : UINT32_MAX;
}


inline void
GetString(char* buffer, size_t length, acpi_object_type* pointer)
{
	strlcpy(buffer, (pointer->object_type == ACPI_TYPE_STRING)
		? pointer->string.string : "", length);
}


/*!	Returns whether the battery device is present, from its _STA method.
	Firmware often declares battery devices for several board variants and
	reports through _STA which one is fitted; the _BIX and _BST methods of the
	others fail or read a fuel gauge that is not there, which can take long
	(an I2C transfer that times out, for example). A device that is not
	present, or whose _STA fails, is not asked again. An empty battery slot
	(device present, battery not) is handled as before.
*/
static bool
battery_present(battery_driver_cookie* cookie)
{
	if (cookie->absent)
		return false;
	if (cookie->ignore_sta)
		return true;

	acpi_object_type* object = NULL;
	status_t status = cookie->acpi->get_object(cookie->acpi_cookie, "_STA",
		&object);
	if (status == B_ENTRY_NOT_FOUND) {
		// no _STA: the battery is always present
		return true;
	}

	uint64 sta = 0;
	if (status == B_OK && object != NULL
		&& object->object_type == ACPI_TYPE_INTEGER) {
		sta = object->integer.integer;
	}
	free(object);

	if ((sta & ACPI_STA_DEVICE_PRESENT) == 0) {
		TRACE("battery device is not present\n");
		cookie->absent = true;
		return false;
	}
	return true;
}


status_t
ReadBatteryStatus(battery_driver_cookie* cookie,
	acpi_battery_info* batteryStatus)
{
	TRACE("ReadBatteryStatus\n");
	memset(batteryStatus, 0, sizeof(acpi_battery_info));

	status_t status = B_ERROR;
	if (!battery_present(cookie))
		return B_DEV_NOT_READY;

	acpi_data buffer;
	buffer.pointer = NULL;
	buffer.length = ACPI_ALLOCATE_BUFFER;

	acpi_object_type* object;
	acpi_object_type* pointer;

	status = cookie->acpi->evaluate_method(cookie->acpi_cookie, "_BST", NULL,
		&buffer);
	if (status != B_OK)
		goto exit;

	object = (acpi_object_type*)buffer.pointer;
	if (object->object_type != ACPI_TYPE_PACKAGE
		|| object->package.count < 4) {
		status = B_ERROR;
		goto exit;
	}

	pointer = object->package.objects;
	batteryStatus->state = GetUint32(pointer++);
	if (batteryStatus->state == UINT32_MAX)
		batteryStatus->state = BATTERY_CRITICAL_STATE;
	batteryStatus->current_rate = GetUint32(pointer++);
	if (batteryStatus->state == BATTERY_DISCHARGING && batteryStatus->current_rate == 0)
		batteryStatus->state = BATTERY_NOT_CHARGING;
	batteryStatus->capacity = GetUint32(pointer++);
	batteryStatus->voltage = GetUint32(pointer++);

	/* If key values are all < 0, it is likely that the battery slot is empty
	 * or the battery is damaged.  Set BATTERY_CRITICAL_STATE
	 */
	if (batteryStatus->voltage == UINT32_MAX
		&& batteryStatus->current_rate == UINT32_MAX
		&& batteryStatus->capacity == UINT32_MAX) {
		batteryStatus->state = BATTERY_CRITICAL_STATE;
	}


exit:
	free(buffer.pointer);
	return status;
}


status_t
ReadBatteryInfo(battery_driver_cookie* cookie,
	acpi_extended_battery_info* batteryInfo)
{
	TRACE("ReadBatteryInfo\n");
	memset(batteryInfo, 0, sizeof(acpi_extended_battery_info));

	if (!battery_present(cookie))
		return B_DEV_NOT_READY;

	acpi_data buffer;
	buffer.pointer = NULL;
	buffer.length = ACPI_ALLOCATE_BUFFER;

	acpi_object_type* object;
	acpi_object_type* pointer;

	bool isBIF = false;
	status_t status = cookie->acpi->evaluate_method(cookie->acpi_cookie,
		"_BIX", NULL, &buffer);
	if (status != B_OK) {
		isBIF = true;
		free(buffer.pointer);
		buffer.pointer = NULL;
		buffer.length = ACPI_ALLOCATE_BUFFER;
		status = cookie->acpi->evaluate_method(cookie->acpi_cookie,
			"_BIF", NULL, &buffer);
		if (status != B_OK)
			goto exit;
	}

	if (buffer.pointer == NULL) {
		status = B_ERROR;
		goto exit;
	}
	object = (acpi_object_type*)buffer.pointer;

	TRACE("ReadBatteryInfo %d %u\n", object->object_type,
		object->package.count);
	if (object->object_type != ACPI_TYPE_PACKAGE
		|| (isBIF && object->package.count < 13)) {
		status = B_ERROR;
		goto exit;
	}

	pointer = object->package.objects;
	if (isBIF) {
		batteryInfo->revision = ACPI_BATTERY_REVISION_BIF;
	} else {
		batteryInfo->revision = GetUint32(pointer++);
		TRACE("ReadBatteryInfo revision %u\n", batteryInfo->revision);

		if (object->package.count < 20) {
			status = B_ERROR;
			goto exit;
		}
	}

	batteryInfo->power_unit = GetUint32(pointer++);
	batteryInfo->design_capacity = GetUint32(pointer++);
	batteryInfo->last_full_charge = GetUint32(pointer++);
	batteryInfo->technology = GetUint32(pointer++);
	batteryInfo->design_voltage = GetUint32(pointer++);
	batteryInfo->design_capacity_warning = GetUint32(pointer++);
	batteryInfo->design_capacity_low = GetUint32(pointer++);

	if (batteryInfo->revision != ACPI_BATTERY_REVISION_BIF) {
		batteryInfo->cycles = GetUint32(pointer++);
		batteryInfo->accuracy = GetUint32(pointer++);
		batteryInfo->max_sampling_time = GetUint32(pointer++);
		batteryInfo->min_sampling_time = GetUint32(pointer++);
		batteryInfo->max_average_interval = GetUint32(pointer++);
		batteryInfo->min_average_interval = GetUint32(pointer++);
	}

	batteryInfo->capacity_granularity_1 = GetUint32(pointer++);
	batteryInfo->capacity_granularity_2 = GetUint32(pointer++);
	GetString(batteryInfo->model_number, sizeof(batteryInfo->model_number),
		pointer++);
	GetString(batteryInfo->serial_number, sizeof(batteryInfo->serial_number),
		pointer++);
	GetString(batteryInfo->type, sizeof(batteryInfo->type), pointer++);
	GetString(batteryInfo->oem_info, sizeof(batteryInfo->oem_info), pointer++);

	if (batteryInfo->revision != ACPI_BATTERY_REVISION_BIF
		&& batteryInfo->revision >= ACPI_BATTERY_REVISION_1
		&& object->package.count > 20) {
		batteryInfo->swapping_capability = GetUint32(pointer++);
	}
exit:
	free(buffer.pointer);
	return status;
}


int
EstimatedRuntime(battery_driver_cookie* cookie, acpi_battery_info* info)
{
	status_t status = B_ERROR;

	acpi_object_type argument;
	argument.object_type = ACPI_TYPE_INTEGER;
	argument.integer.integer = info->current_rate;

	acpi_objects arguments;
	arguments.count = 1;
	arguments.pointer = &argument;

	acpi_object_type object;

	acpi_data buffer;
	buffer.pointer = &object;
	buffer.length = sizeof(object);

	acpi_object_type* returnObject;

	status = cookie->acpi->evaluate_method(cookie->acpi_cookie, "_BTM",
		&arguments,	&buffer);
	if (status != B_OK)
		return -1;

	returnObject = (acpi_object_type*)buffer.pointer;

	if (returnObject->object_type != ACPI_TYPE_INTEGER)
		return -1;

	int result = returnObject->integer.integer;

	return result;
}


void
battery_notify_handler(acpi_handle device, uint32 value, void *context)
{
	TRACE("battery_notify_handler event 0x%x\n", int(value));
	sBatteryCondition.NotifyAll();
}


void
TraceBatteryInfo(acpi_extended_battery_info* batteryInfo)
{
	TRACE("BIF power unit %i\n", batteryInfo->power_unit);
	TRACE("BIF design capacity %i\n", batteryInfo->design_capacity);
	TRACE("BIF last full charge %i\n", batteryInfo->last_full_charge);
	TRACE("BIF technology %i\n", batteryInfo->technology);
	TRACE("BIF design voltage %i\n", batteryInfo->design_voltage);
	TRACE("BIF design capacity warning %i\n",
		batteryInfo->design_capacity_warning);
	TRACE("BIF design capacity low %i\n", batteryInfo->design_capacity_low);
	TRACE("BIF capacity granularity 1 %i\n",
		batteryInfo->capacity_granularity_1);
	TRACE("BIF capacity granularity 2 %i\n",
		batteryInfo->capacity_granularity_2);
	if (batteryInfo->revision != ACPI_BATTERY_REVISION_BIF) {
		TRACE("BIX cycles %i\n", batteryInfo->cycles);
		TRACE("BIX accuracy %i\n", batteryInfo->accuracy);
		TRACE("BIX max_sampling_time %i\n", batteryInfo->max_sampling_time);
		TRACE("BIX min_sampling_time %i\n", batteryInfo->min_sampling_time);
		TRACE("BIX max_average_interval %i\n",
			batteryInfo->max_average_interval);
		TRACE("BIX min_average_interval %i\n",
			batteryInfo->min_average_interval);
	}
	TRACE("BIF model number %s\n", batteryInfo->model_number);
	TRACE("BIF serial number %s\n", batteryInfo->serial_number);
	TRACE("BIF type %s\n", batteryInfo->type);
	TRACE("BIF oem info %s\n", batteryInfo->oem_info);
	if (batteryInfo->revision != ACPI_BATTERY_REVISION_BIF
		&& batteryInfo->revision >= ACPI_BATTERY_REVISION_1) {
		TRACE("BIX swapping_capability %i\n",
			batteryInfo->swapping_capability);
	}
}


//	#pragma mark - device module API


static status_t
acpi_battery_init_device(void *driverCookie, void **cookie)
{
	*cookie = driverCookie;
	return B_OK;
}


static void
acpi_battery_uninit_device(void *_cookie)
{

}


static status_t
acpi_battery_open(void *initCookie, const char *path, int flags, void** cookie)
{
	battery_device_cookie *device;
	device = (battery_device_cookie*)calloc(1, sizeof(battery_device_cookie));
	if (device == NULL)
		return B_NO_MEMORY;

	device->driver_cookie = (battery_driver_cookie*)initCookie;
	device->stop_watching = 0;

	*cookie = device;

	return B_OK;
}


static status_t
acpi_battery_close(void* cookie)
{
	return B_OK;
}


static status_t
acpi_battery_read(void* _cookie, off_t position, void *buffer, size_t* numBytes)
{
	if (*numBytes < 1)
		return B_IO_ERROR;

	battery_device_cookie *device = (battery_device_cookie*)_cookie;

	acpi_battery_info batteryStatus;
	ReadBatteryStatus(device->driver_cookie, &batteryStatus);

	acpi_extended_battery_info batteryInfo;
	ReadBatteryInfo(device->driver_cookie, &batteryInfo);

	if (position == 0) {
		char string[512];
		char *str = string;
		ssize_t max_len = sizeof(string);
		snprintf(str, max_len, "Battery Status:\n");
		max_len -= strlen(str);
		str += strlen(str);

		snprintf(str, max_len, " State %" B_PRIu32 ", Current Rate %" B_PRIu32
			", Capacity %" B_PRIu32 ", Voltage %" B_PRIu32 "\n",
			batteryStatus.state, batteryStatus.current_rate,
			batteryStatus.capacity,	batteryStatus.voltage);
		max_len -= strlen(str);
		str += strlen(str);

		snprintf(str, max_len, "\nBattery Info:\n");
		max_len -= strlen(str);
		str += strlen(str);

		snprintf(str, max_len, " Power Unit %" B_PRIu32 ", Design Capacity %"
			B_PRIu32 ", Last Full Charge %" B_PRIu32 ", Technology %" B_PRIu32
			"\n", batteryInfo.power_unit, batteryInfo.design_capacity,
			batteryInfo.last_full_charge, batteryInfo.technology);
		max_len -= strlen(str);
		str += strlen(str);
		snprintf(str, max_len, " Design Voltage %" B_PRIu32 ", Design Capacity"
			" Warning %" B_PRIu32 ", Design Capacity Low %" B_PRIu32 ", "
			"Capacity Granularity1 %" B_PRIu32 ", Capacity Granularity2 %"
			B_PRIu32 "\n", batteryInfo.design_voltage,
			batteryInfo.design_capacity_warning,
			batteryInfo.design_capacity_low,
			batteryInfo.capacity_granularity_1,
			batteryInfo.capacity_granularity_2);
		max_len -= strlen(str);
		str += strlen(str);
		snprintf(str, max_len, " Model Number %s, Serial Number %s, "
			"Type %s, OEM Info %s\n", batteryInfo.model_number,
			batteryInfo.serial_number, batteryInfo.type, batteryInfo.oem_info);
		max_len -= strlen(str);
		str += strlen(str);

		max_len = user_strlcpy((char*)buffer, string, *numBytes);
		if (max_len < B_OK)
			return B_BAD_ADDRESS;
		*numBytes = max_len;
	} else
		*numBytes = 0;

	return B_OK;
}


static status_t
acpi_battery_write(void* cookie, off_t position, const void* buffer,
	size_t* numBytes)
{
	return B_ERROR;
}


static status_t
battery_acpi_path(battery_driver_cookie* cookie, char* path, size_t size)
{
	device_node* parent = sDeviceManager->get_parent_node(cookie->node);
	const char* acpiPath;
	status_t status = sDeviceManager->get_attr_string(parent,
		ACPI_DEVICE_PATH_ITEM, &acpiPath, false);
	if (status == B_OK)
		strlcpy(path, acpiPath, size);
	sDeviceManager->put_node(parent);
	return status;
}


static status_t
acpi_battery_control(void* _cookie, uint32 op, void* arg, size_t len)
{
	battery_device_cookie* device = (battery_device_cookie*)_cookie;
	status_t err;

	switch (op) {
		case IDENTIFY_DEVICE: {
			if (len < sizeof(uint32))
				return B_BAD_VALUE;

			uint32 magicId = kMagicACPIBatteryID;
			if (!IS_USER_ADDRESS(arg)
				|| user_memcpy(arg, &magicId, sizeof(magicId)) < B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;
		}

		case GET_BATTERY_INFO: {
			if (len < sizeof(acpi_battery_info))
				return B_BAD_VALUE;

			acpi_battery_info batteryInfo;
			err = ReadBatteryStatus(device->driver_cookie, &batteryInfo);
			if (err != B_OK)
				return err;
			if (!IS_USER_ADDRESS(arg)
				|| user_memcpy(arg, &batteryInfo, sizeof(batteryInfo))
					< B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;
		}

		case GET_EXTENDED_BATTERY_INFO: {
			if (len < sizeof(acpi_extended_battery_info))
				return B_BAD_VALUE;

			acpi_extended_battery_info extBatteryInfo;
			err = ReadBatteryInfo(device->driver_cookie, &extBatteryInfo);
			if (err != B_OK)
				return err;
			if (!IS_USER_ADDRESS(arg)
				|| user_memcpy(arg, &extBatteryInfo, sizeof(extBatteryInfo))
					< B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;
		}

		case WATCH_BATTERY:
			sBatteryCondition.Wait();
			if (atomic_get(&(device->stop_watching))) {
				atomic_set(&(device->stop_watching), 0);
				return B_ERROR;
			}
			return B_OK;

		case STOP_WATCHING_BATTERY:
			atomic_set(&(device->stop_watching), 1);
			sBatteryCondition.NotifyAll();
			return B_OK;

		case GET_BATTERY_CHARGE_THRESHOLDS: {
			if (len < sizeof(acpi_battery_charge_thresholds))
				return B_BAD_VALUE;

			char path[255];
			err = battery_acpi_path(device->driver_cookie, path, sizeof(path));
			if (err != B_OK)
				return B_NOT_SUPPORTED;

			acpi_battery_charge_thresholds thresholds;
			err = thinkpad_get_charge_thresholds(path, &thresholds);
			if (err != B_OK)
				return err;
			if (!IS_USER_ADDRESS(arg)
				|| user_memcpy(arg, &thresholds, sizeof(thresholds)) < B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;
		}

		case SET_BATTERY_CHARGE_THRESHOLDS: {
			if (geteuid() != 0)
				return B_NOT_ALLOWED;
			if (len < sizeof(acpi_battery_charge_thresholds))
				return B_BAD_VALUE;

			acpi_battery_charge_thresholds thresholds;
			if (!IS_USER_ADDRESS(arg)
				|| user_memcpy(&thresholds, arg, sizeof(thresholds)) < B_OK) {
				return B_BAD_ADDRESS;
			}

			char path[255];
			err = battery_acpi_path(device->driver_cookie, path, sizeof(path));
			if (err != B_OK)
				return B_NOT_SUPPORTED;
			return thinkpad_set_charge_thresholds(path, &thresholds);
		}
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
acpi_battery_free(void* cookie)
{
	battery_device_cookie* device = (battery_device_cookie*)cookie;
	free(device);
	return B_OK;
}


//	#pragma mark - driver module API


/*!	Returns whether the system has a PMIC whose own driver reports the
	battery. On Bay Trail and Cherry Trail boards with an X-Powers AXP288
	PMIC (INT33F4), the ACPI battery devices of the firmware read hardware
	that is not fitted or not set up; the axp288 driver reads the fuel gauge
	of the PMIC itself. Linux skips the ACPI battery devices on these boards
	as well (acpi_quirk_skip_acpi_ac_and_battery()).
*/
static bool
has_native_battery_pmic()
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return false;

	char path[255];
	bool found = acpi->get_device("INT33F4", 0, path, sizeof(path)) == B_OK;

	put_module(B_ACPI_MODULE_NAME);
	return found;
}


/*!	On Apple hardware the ACPI bus manager answers _OSI("Darwin"), and the
	firmware then answers the battery's _STA for macOS, which reads the
	battery through the SMC. There _STA cannot be trusted: on the
	MacBookPro14,1 the battery was lost once _STA was checked, while _BIF
	and _BST had always worked.
*/
static bool
is_apple_hardware()
{
	smbios_module_info* smbios;
	if (get_module(SMBIOS_MODULE_NAME, (module_info**)&smbios) != B_OK)
		return false;

	bool apple = smbios->match_vendor_product("Apple Inc.", NULL)
		|| smbios->match_vendor_product("Apple Computer, Inc.", NULL);

	put_module(SMBIOS_MODULE_NAME);
	return apple;
}


static float
acpi_battery_support(device_node *parent)
{
	// make sure parent is really the ACPI bus manager
	const char *bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false))
		return -1;

	if (strcmp(bus, "acpi"))
		return 0.0;

	// check whether it's really a device
	uint32 device_type;
	if (sDeviceManager->get_attr_uint32(parent, ACPI_DEVICE_TYPE_ITEM,
			&device_type, false) != B_OK
		|| device_type != ACPI_TYPE_DEVICE) {
		return 0.0;
	}

	// check whether it's a battery device
	const char *name;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &name, false) != B_OK
	    || (strcmp(name, ACPI_NAME_BATTERY) && strcmp(name, "MSHW0146"))) {
		return 0.0;
	}

	if (has_native_battery_pmic())
		return 0.0;

	return 0.6;
}


static status_t
acpi_battery_register_device(device_node *node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "ACPI Battery" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, ACPI_BATTERY_DRIVER_NAME, attrs,
		NULL, NULL);
}


static status_t
acpi_battery_init_driver(device_node *node, void **driverCookie)
{
	battery_driver_cookie *device;
	device = (battery_driver_cookie *)calloc(1, sizeof(battery_driver_cookie));
	if (device == NULL)
		return B_NO_MEMORY;

	*driverCookie = device;

	device->node = node;
	device->ignore_sta = is_apple_hardware();

	device_node *parent;
	parent = sDeviceManager->get_parent_node(node);
	sDeviceManager->get_driver(parent, (driver_module_info **)&device->acpi,
		(void **)&device->acpi_cookie);

#ifdef TRACE_BATTERY
	const char* device_path;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_PATH_ITEM,
		&device_path, false) == B_OK) {
		TRACE("acpi_battery_init_driver %s\n", device_path);
	}
#endif

	sDeviceManager->put_node(parent);

	// install notify handler
	device->acpi->install_notify_handler(device->acpi_cookie,
    	ACPI_ALL_NOTIFY, battery_notify_handler, device);

	return B_OK;
}


static void
acpi_battery_uninit_driver(void *driverCookie)
{
	TRACE("acpi_battery_uninit_driver\n");
	battery_driver_cookie *device = (battery_driver_cookie*)driverCookie;

	device->acpi->remove_notify_handler(device->acpi_cookie,
    	ACPI_ALL_NOTIFY, battery_notify_handler);

	free(device);
}


static status_t
acpi_battery_register_child_devices(void *cookie)
{
	battery_driver_cookie *device = (battery_driver_cookie*)cookie;

	int pathID = sDeviceManager->create_id(ACPI_BATTERY_PATHID_GENERATOR);
	if (pathID < 0) {
		ERROR("register_child_devices: couldn't create a path_id\n");
		return B_ERROR;
	}

	char name[B_DEV_NAME_LENGTH];
	snprintf(name, sizeof(name), ACPI_BATTERY_BASENAME, pathID);

	return sDeviceManager->publish_device(device->node, name,
		ACPI_BATTERY_DEVICE_NAME);
}






module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info **)&sDeviceManager },
	{}
};


driver_module_info acpi_battery_driver_module = {
	{
		ACPI_BATTERY_DRIVER_NAME,
		0,
		NULL
	},

	acpi_battery_support,
	acpi_battery_register_device,
	acpi_battery_init_driver,
	acpi_battery_uninit_driver,
	acpi_battery_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


struct device_module_info acpi_battery_device_module = {
	{
		ACPI_BATTERY_DEVICE_NAME,
		0,
		NULL
	},

	acpi_battery_init_device,
	acpi_battery_uninit_device,
	NULL,

	acpi_battery_open,
	acpi_battery_close,
	acpi_battery_free,
	acpi_battery_read,
	acpi_battery_write,
	NULL,
	acpi_battery_control,

	NULL,
	NULL
};

module_info *modules[] = {
	(module_info *)&acpi_battery_driver_module,
	(module_info *)&acpi_battery_device_module,
	NULL
};
