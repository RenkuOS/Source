/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Driver for ACPI Smart Battery Subsystems (ACPI0002) behind an ACPI 13.9
 * EC-based SMBus Host Controller (ACPI0001 / ACPI0005), such as those found
 * on Intel Apple MacBooks and other SBS-compliant laptops.
 *
 * Register layout and Smart Battery Data Specification 1.1 command codes
 * were checked against the ACPI specification and Linux's drivers/acpi/sbshc.c
 * and drivers/acpi/sbs.c; no code was taken from Linux.
 */


#include <ACPI.h>
#include <acpi_ec.h>
#include <condition_variable.h>
#include <device_manager.h>
#include <Drivers.h>
#include <Errors.h>
#include <kernel.h>
#include <KernelExport.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device/power_managment.h"
#include "sbs_logic.h"


#define ACPI_SBS_DRIVER_NAME			"drivers/power/acpi_sbs/driver_v1"
#define ACPI_SBS_DEVICE_NAME			"drivers/power/acpi_sbs/device_v1"
#define ACPI_BATTERY_BASENAME			"power/acpi_battery/%d"
#define ACPI_BATTERY_PATHID_GENERATOR	"acpi_battery/path_id"

#define SBS_MGR_CMD_SYSTEM_STATE		0x01
#define SBS_MGR_BATTERY_A_PRESENT		0x0001u
#define SBS_MGR_SELECT_MASK				0xf000u
#define SBS_MGR_SELECT_BATTERY_A		0x1000u

static const bigtime_t kStateCacheDuration = 1000000;
static const bigtime_t kInfoCacheDuration = 60000000;
static const bigtime_t kWatchPollInterval = 5000000;
static const bigtime_t kErrorRetryInterval = 5000000;

struct acpi_sbs_device {
	device_node*				node;
	mutex						lock;
	ConditionVariable			watchCondition;
	acpi_handle					ecHandle;
	acpi_ec_handle				activeEc;
	int32						pathID;
	uint8						ecBase;
	uint8						queryBit;
	uint32						maxBatteries;
	sbs_ec_ops					ecOps;
	bigtime_t					lastStateUpdate;
	bigtime_t					lastInfoUpdate;
	bigtime_t					lastErrorTime;
	status_t					lastErrorStatus;
	acpi_battery_info			cachedState;
	acpi_extended_battery_info	cachedInfo;
	uint16						cachedMode;
	uint16						cachedSpec;
	bool						hasCachedState;
	bool						hasCachedInfo;
};

struct acpi_sbs_handle {
	acpi_sbs_device*			device;
	int32						stopWatching;
	int32						closed;
};

static device_manager_info* sDeviceManager = NULL;
static acpi_module_info* sAcpi = NULL;
static acpi_ec_module_info* sAcpiEc = NULL;


static status_t
sbs_ec_lock(void* context)
{
	acpi_sbs_device* device = (acpi_sbs_device*)context;
	return sAcpiEc->acquire(device->ecHandle, &device->activeEc);
}


static void
sbs_ec_unlock(void* context)
{
	acpi_sbs_device* device = (acpi_sbs_device*)context;
	if (device->activeEc != NULL) {
		sAcpiEc->release(device->activeEc);
		device->activeEc = NULL;
	}
}


static status_t
sbs_ec_read_byte(void* context, uint8 address, uint8* value)
{
	acpi_sbs_device* device = (acpi_sbs_device*)context;
	return sAcpiEc->read_locked(device->activeEc, address, value);
}


static status_t
sbs_ec_write_byte(void* context, uint8 address, uint8 value)
{
	acpi_sbs_device* device = (acpi_sbs_device*)context;
	return sAcpiEc->write_locked(device->activeEc, address, value);
}


static void
sbs_ec_delay_ms(void*, uint32 ms)
{
	snooze((bigtime_t)ms * 1000);
}


static status_t
sbs_read_word(acpi_sbs_device* device, uint8 slaveAddr, uint8 command,
	uint16* _value)
{
	uint8 data[2];
	size_t length = 0;
	status_t status = sbs_smbus_transaction(&device->ecOps, device->ecBase,
		SBS_PROTO_READ_WORD, slaveAddr, command, data, sizeof(data), &length);
	if (status != B_OK)
		return status;
	if (length != 2)
		return B_IO_ERROR;
	*_value = (uint16)data[0] | ((uint16)data[1] << 8);
	return B_OK;
}


static status_t
sbs_read_string(acpi_sbs_device* device, uint8 slaveAddr, uint8 command,
	char* out, size_t outSize)
{
	if (outSize == 0)
		return B_BAD_VALUE;
	out[0] = '\0';

	uint8 data[SBS_BLOCK_MAX];
	size_t length = 0;
	status_t status = sbs_smbus_transaction(&device->ecOps, device->ecBase,
		SBS_PROTO_READ_BLOCK, slaveAddr, command, data, sizeof(data), &length);
	if (status != B_OK)
		return status;
	if (length >= outSize)
		length = outSize - 1;
	memcpy(out, data, length);
	out[length] = '\0';
	return B_OK;
}


static status_t
sbs_select_battery_locked(acpi_sbs_device* device)
{
	if (device->maxBatteries == 0)
		return B_OK;

	uint16 sysState = 0;
	status_t status = sbs_read_word(device, SBS_ADDR_MANAGER,
		SBS_MGR_CMD_SYSTEM_STATE, &sysState);
	if (status != B_OK)
		return status;
	if ((sysState & SBS_MGR_BATTERY_A_PRESENT) == 0) {
		device->hasCachedState = false;
		device->hasCachedInfo = false;
		device->cachedMode = 0;
		device->cachedSpec = 0;
		memset(&device->cachedInfo, 0, sizeof(device->cachedInfo));
		memset(&device->cachedState, 0, sizeof(device->cachedState));
		return B_DEV_NOT_READY;
	}

	if ((sysState & SBS_MGR_SELECT_MASK) != SBS_MGR_SELECT_BATTERY_A) {
		uint16 desired = (uint16)((sysState & ~SBS_MGR_SELECT_MASK)
			| SBS_MGR_SELECT_BATTERY_A);
		uint8 data[2];
		data[0] = (uint8)(desired & 0xff);
		data[1] = (uint8)(desired >> 8);
		size_t length = sizeof(data);
		return sbs_smbus_transaction(&device->ecOps, device->ecBase,
			SBS_PROTO_WRITE_WORD, SBS_ADDR_MANAGER, SBS_MGR_CMD_SYSTEM_STATE,
			data, sizeof(data), &length);
	}
	return B_OK;
}


static status_t
sbs_refresh_info_locked(acpi_sbs_device* device, bool force)
{
	bigtime_t now = system_time();
	if (!force && device->hasCachedInfo
		&& now - device->lastInfoUpdate < kInfoCacheDuration) {
		return B_OK;
	}

	status_t status = sbs_select_battery_locked(device);
	if (status != B_OK)
		return status;

	sbs_raw_info raw;
	memset(&raw, 0, sizeof(raw));

	status = sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_DESIGN_CAP,
		&raw.design_capacity);
	if (status == B_OK) {
		status = sbs_read_word(device, SBS_ADDR_BATTERY,
			SBS_CMD_FULL_CHARGE_CAP, &raw.full_charge_capacity);
	}
	if (status != B_OK)
		return status;

	if (status == B_OK) {
		status = sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_BATTERY_MODE,
			&raw.mode);
	}
	if (status == B_OK) {
		status = sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_SPEC_INFO,
			&raw.spec);
	}
	if (status != B_OK)
		return status;

	sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_DESIGN_VOLTAGE,
		&raw.design_voltage);
	sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_ALARM_CAPACITY,
		&raw.alarm_capacity);
	sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_CYCLE_COUNT,
		&raw.cycle_count);
	sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_SERIAL_NUMBER,
		&raw.serial_number);
	sbs_read_string(device, SBS_ADDR_BATTERY, SBS_CMD_MANUFACTURER,
		raw.manufacturer, sizeof(raw.manufacturer));
	sbs_read_string(device, SBS_ADDR_BATTERY, SBS_CMD_DEVICE_NAME,
		raw.device_name, sizeof(raw.device_name));
	sbs_read_string(device, SBS_ADDR_BATTERY, SBS_CMD_CHEMISTRY,
		raw.chemistry, sizeof(raw.chemistry));

	device->cachedMode = raw.mode;
	device->cachedSpec = raw.spec;
	sbs_decode_extended_info(&raw, &device->cachedInfo);
	device->lastInfoUpdate = now;
	device->hasCachedInfo = true;
	return B_OK;
}


static status_t
sbs_refresh_state_locked(acpi_sbs_device* device, bool force)
{
	bigtime_t now = system_time();
	if (!force && device->hasCachedState
		&& now - device->lastStateUpdate < kStateCacheDuration) {
		return B_OK;
	}
	if (!force && device->lastErrorStatus != B_OK
		&& device->lastErrorStatus != B_DEV_NOT_READY
		&& now - device->lastErrorTime < kErrorRetryInterval) {
		return device->lastErrorStatus;
	}

	status_t infoStatus = sbs_refresh_info_locked(device, force);
	if (infoStatus != B_OK && !device->hasCachedInfo) {
		if (infoStatus != B_DEV_NOT_READY) {
			device->lastErrorTime = now;
			device->lastErrorStatus = infoStatus;
		} else {
			device->lastErrorStatus = B_OK;
		}
		return infoStatus;
	}

	status_t status = sbs_select_battery_locked(device);
	if (status != B_OK) {
		if (status != B_DEV_NOT_READY) {
			device->lastErrorTime = now;
			device->lastErrorStatus = status;
		} else {
			device->lastErrorStatus = B_OK;
		}
		return status;
	}

	sbs_raw_state raw;
	memset(&raw, 0, sizeof(raw));
	raw.mode = device->cachedMode;
	raw.spec = device->cachedSpec;

	status = sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE,
		&raw.voltage);
	if (status == B_OK) {
		status = sbs_read_word(device, SBS_ADDR_BATTERY,
			SBS_CMD_REMAINING_CAP, &raw.remaining_capacity);
	}
	if (status == B_OK) {
		status = sbs_read_word(device, SBS_ADDR_BATTERY,
			SBS_CMD_BATTERY_STATUS, &raw.battery_status);
	}
	if (status != B_OK) {
		if (status != B_DEV_NOT_READY) {
			device->lastErrorTime = now;
			device->lastErrorStatus = status;
		} else {
			device->lastErrorStatus = B_OK;
		}
		return status;
	}

	uint16 currentWord = 0;
	if (sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_CURRENT,
			&currentWord) == B_OK
		|| sbs_read_word(device, SBS_ADDR_BATTERY, SBS_CMD_AVG_CURRENT,
			&currentWord) == B_OK) {
		raw.current = (int16)currentWord;
	}

	acpi_battery_info state;
	sbs_decode_battery_info(&raw, &state);
	if (device->hasCachedInfo && device->cachedInfo.last_full_charge > 0
		&& state.capacity > device->cachedInfo.last_full_charge) {
		state.capacity = device->cachedInfo.last_full_charge;
	}

	device->cachedState = state;
	device->lastStateUpdate = now;
	device->hasCachedState = true;
	device->lastErrorStatus = B_OK;
	return B_OK;
}


static status_t
acpi_eval_integer(acpi_device_module_info* acpi, acpi_device cookie,
	const char* method, uint64* _value)
{
	acpi_object_type object;
	memset(&object, 0, sizeof(object));
	acpi_data buffer;
	buffer.length = sizeof(object);
	buffer.pointer = &object;
	status_t status = acpi->evaluate_method(cookie, method, NULL, &buffer);
	if (status != B_OK)
		return status;
	if (object.object_type != ACPI_TYPE_INTEGER)
		return B_BAD_DATA;
	*_value = object.integer.integer;
	return B_OK;
}


static status_t
copy_ioctl_out(void* arg, size_t argLen, const void* src, size_t size)
{
	if (argLen < size)
		return B_BAD_VALUE;
	if (size == 0)
		return B_OK;
	uintptr_t start = (uintptr_t)arg;
	if (start + size < start || !IS_USER_ADDRESS(arg)
		|| !IS_USER_ADDRESS((const uint8*)arg + size - 1)
		|| user_memcpy(arg, src, size) != B_OK) {
		return B_BAD_ADDRESS;
	}
	return B_OK;
}


static status_t
acpi_sbs_init_device(void* driverCookie, void** _cookie)
{
	*_cookie = driverCookie;
	return B_OK;
}


static void
acpi_sbs_uninit_device(void*)
{
}


static status_t
acpi_sbs_open(void* cookie, const char*, int, void** _cookie)
{
	acpi_sbs_handle* handle = (acpi_sbs_handle*)calloc(1, sizeof(*handle));
	if (handle == NULL)
		return B_NO_MEMORY;
	handle->device = (acpi_sbs_device*)cookie;
	*_cookie = handle;
	return B_OK;
}


static status_t
acpi_sbs_close(void* cookie)
{
	acpi_sbs_handle* handle = (acpi_sbs_handle*)cookie;
	atomic_set(&handle->closed, 1);
	atomic_set(&handle->stopWatching, 1);
	handle->device->watchCondition.NotifyAll();
	return B_OK;
}


static status_t
acpi_sbs_free(void* cookie)
{
	free(cookie);
	return B_OK;
}


static status_t
acpi_sbs_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	if (position < 0)
		return B_BAD_VALUE;
	if (position != 0 || *_length == 0) {
		*_length = 0;
		return B_OK;
	}

	acpi_sbs_device* device = ((acpi_sbs_handle*)cookie)->device;
	acpi_battery_info info;
	{
		MutexLocker locker(device->lock);
		status_t status = sbs_refresh_state_locked(device, false);
		if (status != B_OK)
			return status;
		info = device->cachedState;
	}

	char text[160];
	int length = snprintf(text, sizeof(text), "Battery Status:\n"
		" State %" B_PRIu32 ", Current Rate %" B_PRIu32 ", Capacity %"
		B_PRIu32 ", Voltage %" B_PRIu32 "\n", info.state, info.current_rate,
		info.capacity, info.voltage);
	if (length < 0)
		return B_ERROR;
	if ((size_t)length >= sizeof(text))
		length = sizeof(text) - 1;
	if ((size_t)length > *_length)
		length = (int)*_length;
	if (!IS_USER_ADDRESS(buffer) || user_memcpy(buffer, text, length) != B_OK)
		return B_BAD_ADDRESS;

	*_length = (size_t)length;
	return B_OK;
}


static status_t
acpi_sbs_write(void*, off_t, const void*, size_t*)
{
	return B_NOT_ALLOWED;
}


static status_t
acpi_sbs_control(void* cookie, uint32 op, void* arg, size_t length)
{
	acpi_sbs_handle* handle = (acpi_sbs_handle*)cookie;
	acpi_sbs_device* device = handle->device;

	switch (op) {
		case IDENTIFY_DEVICE:
		{
			uint32 magic = kMagicACPIBatteryID;
			return copy_ioctl_out(arg, length, &magic, sizeof(magic));
		}
		case GET_BATTERY_INFO:
		{
			acpi_battery_info info;
			{
				MutexLocker locker(device->lock);
				status_t status = sbs_refresh_state_locked(device, false);
				if (status != B_OK)
					return status;
				info = device->cachedState;
			}
			return copy_ioctl_out(arg, length, &info, sizeof(info));
		}
		case GET_EXTENDED_BATTERY_INFO:
		{
			acpi_extended_battery_info info;
			{
				MutexLocker locker(device->lock);
				status_t status = sbs_refresh_info_locked(device, false);
				if (status != B_OK)
					return status;
				info = device->cachedInfo;
			}
			return copy_ioctl_out(arg, length, &info, sizeof(info));
		}
		case WATCH_BATTERY:
		{
			ConditionVariableEntry entry;
			device->watchCondition.Add(&entry);
			if (atomic_get(&handle->closed) != 0) {
				entry.Wait(B_RELATIVE_TIMEOUT, 0);
				return B_ERROR;
			}
			if (atomic_get_and_set(&handle->stopWatching, 0) != 0) {
				entry.Wait(B_RELATIVE_TIMEOUT, 0);
				return B_ERROR;
			}
			status_t waitStatus = entry.Wait(
				B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT, kWatchPollInterval);
			if (atomic_get(&handle->closed) != 0
				|| atomic_get_and_set(&handle->stopWatching, 0) != 0) {
				return B_ERROR;
			}
			return waitStatus == B_INTERRUPTED ? B_INTERRUPTED : B_OK;
		}
		case STOP_WATCHING_BATTERY:
			atomic_set(&handle->stopWatching, 1);
			device->watchCondition.NotifyAll();
			return B_OK;
	}
	return B_DEV_INVALID_IOCTL;
}


static float
acpi_sbs_support(device_node* parent)
{
	const char* bus = NULL;
	uint32 deviceType = 0;
	const char* hid = NULL;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "acpi") != 0
		|| sDeviceManager->get_attr_uint32(parent, ACPI_DEVICE_TYPE_ITEM,
			&deviceType, false) != B_OK || deviceType != ACPI_TYPE_DEVICE
		|| sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
			false) != B_OK || strcmp(hid, "ACPI0002") != 0) {
		return 0.0f;
	}

	device_node* grandparent = sDeviceManager->get_parent_node(parent);
	if (grandparent == NULL)
		return 0.0f;

	const char* smbHid = NULL;
	bool validParent = sDeviceManager->get_attr_string(grandparent,
		ACPI_DEVICE_HID_ITEM, &smbHid, false) == B_OK
		&& (strcmp(smbHid, "ACPI0001") == 0
			|| strcmp(smbHid, "ACPI0005") == 0);
	sDeviceManager->put_node(grandparent);
	return validParent ? 0.6f : 0.0f;
}


static status_t
acpi_sbs_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "ACPI Smart Battery Subsystem" }},
		{ NULL }
	};
	return sDeviceManager->register_node(node, ACPI_SBS_DRIVER_NAME, attrs,
		NULL, NULL);
}


static status_t
acpi_sbs_init_driver(device_node* node, void** _driverCookie)
{
	acpi_sbs_device* device = (acpi_sbs_device*)calloc(1, sizeof(*device));
	if (device == NULL)
		return B_NO_MEMORY;

	device->node = node;
	device->pathID = -1;
	mutex_init(&device->lock, "acpi_sbs");
	device->watchCondition.Init(device, "acpi_sbs watch");

	device_node* sbsNode = sDeviceManager->get_parent_node(node);
	device_node* smbNode = sbsNode != NULL
		? sDeviceManager->get_parent_node(sbsNode) : NULL;
	device_node* ecNode = smbNode != NULL
		? sDeviceManager->get_parent_node(smbNode) : NULL;

	acpi_device_module_info* sbsAcpi = NULL;
	acpi_device sbsCookie = NULL;
	acpi_device_module_info* smbAcpi = NULL;
	acpi_device smbCookie = NULL;
	const char* ecPath = NULL;
	uint64 ecValue = 0;
	uint64 sbsValue = 0;
	uint8 proto = 0;
	status_t status = (sbsNode != NULL && smbNode != NULL) ? B_OK : B_ERROR;

	if (status == B_OK) {
		status = sDeviceManager->get_driver(sbsNode,
			(driver_module_info**)&sbsAcpi, (void**)&sbsCookie);
	}
	if (status == B_OK) {
		status = sDeviceManager->get_driver(smbNode,
			(driver_module_info**)&smbAcpi, (void**)&smbCookie);
	}
	if (status == B_OK)
		status = acpi_eval_integer(smbAcpi, smbCookie, "_EC", &ecValue);
	if (status == B_OK
		&& acpi_eval_integer(sbsAcpi, sbsCookie, "_SBS", &sbsValue) == B_OK) {
		device->maxBatteries = (uint32)sbsValue;
	}
	if (ecNode != NULL
		&& sDeviceManager->get_attr_string(ecNode, ACPI_DEVICE_PATH_ITEM,
			&ecPath, false) == B_OK
		&& ecPath != NULL) {
		sAcpi->get_handle(NULL, ecPath, &device->ecHandle);
	}

	if (ecNode != NULL)
		sDeviceManager->put_node(ecNode);
	if (smbNode != NULL)
		sDeviceManager->put_node(smbNode);
	if (sbsNode != NULL)
		sDeviceManager->put_node(sbsNode);

	if (status != B_OK
		|| !sbs_parse_ec_property(ecValue, &device->ecBase,
			&device->queryBit)) {
		dprintf("acpi_sbs: failed to read _EC SMBus base (%s)\n",
			strerror(status));
		if (status == B_OK)
			status = B_BAD_DATA;
		goto error;
	}

	device->ecOps.read_byte = sbs_ec_read_byte;
	device->ecOps.write_byte = sbs_ec_write_byte;
	device->ecOps.delay_ms = sbs_ec_delay_ms;
	device->ecOps.lock = sbs_ec_lock;
	device->ecOps.unlock = sbs_ec_unlock;
	device->ecOps.context = device;

	status = sAcpiEc->read(device->ecHandle,
		(uint8)(device->ecBase + SBS_REG_PROTOCOL), &proto);
	if (status != B_OK) {
		dprintf("acpi_sbs: ACPI EC probe failed (%s)\n", strerror(status));
		goto error;
	}

	{
		MutexLocker locker(device->lock);
		if (sbs_refresh_info_locked(device, true) == B_OK
			&& sbs_refresh_state_locked(device, true) == B_OK) {
			dprintf("acpi_sbs: EC 0x%02x (query 0x%02x, _SBS %" B_PRIu32
				"): %s %s, %" B_PRIu32 "/%" B_PRIu32 " %s, %" B_PRIu32
				" mV, %" B_PRIu32 " cycles\n",
				device->ecBase, device->queryBit, device->maxBatteries,
				device->cachedInfo.oem_info, device->cachedInfo.model_number,
				device->cachedState.capacity,
				device->cachedInfo.last_full_charge,
				device->cachedInfo.power_unit == ACPI_BATTERY_UNIT_MW
					? "mWh" : "mAh",
				device->cachedState.voltage, device->cachedInfo.cycles);
		}
	}

	*_driverCookie = device;
	return B_OK;

error:
	mutex_destroy(&device->lock);
	free(device);
	return status;
}


static void
acpi_sbs_uninit_driver(void* driverCookie)
{
	acpi_sbs_device* device = (acpi_sbs_device*)driverCookie;
	device->watchCondition.NotifyAll();
	if (device->pathID >= 0) {
		sDeviceManager->free_id(ACPI_BATTERY_PATHID_GENERATOR, device->pathID);
		device->pathID = -1;
	}
	mutex_destroy(&device->lock);
	free(device);
}


static status_t
acpi_sbs_register_child_devices(void* driverCookie)
{
	acpi_sbs_device* device = (acpi_sbs_device*)driverCookie;
	int32 pathID = sDeviceManager->create_id(ACPI_BATTERY_PATHID_GENERATOR);
	if (pathID < 0)
		return B_ERROR;

	char name[B_DEV_NAME_LENGTH];
	snprintf(name, sizeof(name), ACPI_BATTERY_BASENAME, (int)pathID);
	status_t status = sDeviceManager->publish_device(device->node, name,
		ACPI_SBS_DEVICE_NAME);
	if (status != B_OK) {
		sDeviceManager->free_id(ACPI_BATTERY_PATHID_GENERATOR, pathID);
		return status;
	}

	device->pathID = pathID;
	return B_OK;
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ B_ACPI_MODULE_NAME, (module_info**)&sAcpi },
	{ ACPI_EC_MODULE_NAME, (module_info**)&sAcpiEc },
	{ NULL }
};

static driver_module_info sAcpiSbsDriverModule = {
	{ ACPI_SBS_DRIVER_NAME, 0, NULL },
	acpi_sbs_support, acpi_sbs_register_device, acpi_sbs_init_driver,
	acpi_sbs_uninit_driver, acpi_sbs_register_child_devices, NULL, NULL,
};

static device_module_info sAcpiSbsDeviceModule = {
	{ ACPI_SBS_DEVICE_NAME, 0, NULL },
	acpi_sbs_init_device, acpi_sbs_uninit_device, NULL,
	acpi_sbs_open, acpi_sbs_close, acpi_sbs_free, acpi_sbs_read,
	acpi_sbs_write, NULL, acpi_sbs_control, NULL, NULL,
};

module_info* modules[] = {
	(module_info*)&sAcpiSbsDriverModule,
	(module_info*)&sAcpiSbsDeviceModule,
	NULL
};
