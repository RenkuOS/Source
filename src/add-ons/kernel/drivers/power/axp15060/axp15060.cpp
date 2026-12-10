/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Driver for the X-Powers AXP15060 PMIC ("x-powers,axp15060"), the power
	supply of StarFive JH7110 boards such as the Milk-V Mars and the
	VisionFive 2.

	The PMIC is found on its I2C bus through the device tree. The driver
	publishes power/axp15060/N; reading it gives the state and the voltage of
	every regulator. Nothing is written to the PMIC.

	The registers are only read when the device is opened, never while the
	system boots: the I2C bus of the PMIC is also used by the cpufreq module,
	and reads during boot have hung on the Milk-V Mars before.

	Register map: X-Powers AXP15060, as used by the Linux axp20x drivers.
*/


#include <Drivers.h>
#include <Errors.h>
#include <KernelExport.h>

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ACPI.h>
#include <device_manager.h>
#include <i2c.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>


#define AXP15060_DRIVER_NAME	"drivers/power/axp15060/driver_v1"
#define AXP15060_DEVICE_NAME	"drivers/power/axp15060/device_v1"
#define AXP15060_PATH			"power/axp15060/%d"
#define AXP15060_PATH_ID		"axp15060/path_id"

#define TRACE_ALWAYS(x...)		dprintf("axp15060: " x)

// Registers
#define AXP15060_STARTUP_SOURCE	0x00
#define AXP15060_REGISTER_03	0x03
#define AXP15060_OUTPUT_CTRL1	0x10	// DCDC1-6
#define AXP15060_OUTPUT_CTRL2	0x11	// ALDO1-5, BLDO1-3
#define AXP15060_OUTPUT_CTRL3	0x12	// BLDO4-5, CLDO1-4, CPUSLDO, SW
#define AXP15060_DCDC_MODE_CTRL1 0x1a
#define AXP15060_OUTPUT_MONITOR	0x1e
#define AXP15060_POWER_DISABLE	0x32
#define AXP15060_PEK_KEY		0x36

// DCDC_MODE_CTRL1: DCDC3 (DCDC6) runs in parallel with DCDC2 (DCDC4)
#define DCDC23_POLYPHASE		(1 << 6)
#define DCDC46_POLYPHASE		(1 << 7)

#define NO_REGISTER				0


struct voltage_range {
	uint8	firstSelector;
	uint8	lastSelector;
	uint16	minimum;		// mV at firstSelector
	uint16	step;			// mV
};

struct regulator_info {
	const char*		name;
	uint8			voltageRegister;
	uint8			voltageMask;
	uint8			enableRegister;
	uint8			enableBit;
	voltage_range	ranges[2];
};


static const regulator_info kRegulators[] = {
	{ "DCDC1", 0x13, 0x1f, AXP15060_OUTPUT_CTRL1, 0,
		{{ 0x00, 0x13, 1500, 100 }}},
	{ "DCDC2", 0x14, 0x7f, AXP15060_OUTPUT_CTRL1, 1,
		{{ 0x00, 0x46, 500, 10 }, { 0x47, 0x57, 1220, 20 }}},
	{ "DCDC3", 0x15, 0x7f, AXP15060_OUTPUT_CTRL1, 2,
		{{ 0x00, 0x46, 500, 10 }, { 0x47, 0x57, 1220, 20 }}},
	{ "DCDC4", 0x16, 0x7f, AXP15060_OUTPUT_CTRL1, 3,
		{{ 0x00, 0x46, 500, 10 }, { 0x47, 0x57, 1220, 20 }}},
	{ "DCDC5", 0x17, 0x7f, AXP15060_OUTPUT_CTRL1, 4,
		{{ 0x00, 0x20, 800, 10 }, { 0x21, 0x44, 1140, 20 }}},
	{ "DCDC6", 0x18, 0x1f, AXP15060_OUTPUT_CTRL1, 5,
		{{ 0x00, 0x1d, 500, 100 }}},
	{ "ALDO1", 0x19, 0x1f, AXP15060_OUTPUT_CTRL2, 0,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "ALDO2", 0x20, 0x1f, AXP15060_OUTPUT_CTRL2, 1,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "ALDO3", 0x21, 0x1f, AXP15060_OUTPUT_CTRL2, 2,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "ALDO4", 0x22, 0x1f, AXP15060_OUTPUT_CTRL2, 3,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "ALDO5", 0x23, 0x1f, AXP15060_OUTPUT_CTRL2, 4,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "BLDO1", 0x24, 0x1f, AXP15060_OUTPUT_CTRL2, 5,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "BLDO2", 0x25, 0x1f, AXP15060_OUTPUT_CTRL2, 6,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "BLDO3", 0x26, 0x1f, AXP15060_OUTPUT_CTRL2, 7,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "BLDO4", 0x27, 0x1f, AXP15060_OUTPUT_CTRL3, 0,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "BLDO5", 0x28, 0x1f, AXP15060_OUTPUT_CTRL3, 1,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "CLDO1", 0x29, 0x1f, AXP15060_OUTPUT_CTRL3, 2,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "CLDO2", 0x2a, 0x1f, AXP15060_OUTPUT_CTRL3, 3,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "CLDO3", 0x2b, 0x1f, AXP15060_OUTPUT_CTRL3, 4,
		{{ 0x00, 0x1a, 700, 100 }}},
	{ "CLDO4", 0x2d, 0x3f, AXP15060_OUTPUT_CTRL3, 5,
		{{ 0x00, 0x23, 700, 100 }}},
	{ "CPUSLDO", 0x2e, 0x0f, AXP15060_OUTPUT_CTRL3, 6,
		{{ 0x00, 0x0e, 700, 50 }}},
	{ "SW", NO_REGISTER, 0, AXP15060_OUTPUT_CTRL3, 7, {}},
};

static const int32 kRegulatorCount
	= sizeof(kRegulators) / sizeof(kRegulators[0]);

#define DCDC3_INDEX	2
#define DCDC6_INDEX	5

// The state text: a header and one line per regulator.
#define STATE_TEXT_SIZE	(256 + 48 * 22)


struct axp15060_device {
	device_node*			node;
	i2c_device_interface*	i2c;
	i2c_device				i2cCookie;
	uint16					address;
	mutex					lock;
};

struct axp15060_handle {
	axp15060_device*		device;
	char*					text;
	size_t					textLength;
};


static device_manager_info* sDeviceManager;


//	#pragma mark - register access


static status_t
read_register(axp15060_device* device, uint8 reg, uint8* _value)
{
	status_t status = device->i2c->acquire_bus(device->i2cCookie);
	if (status != B_OK)
		return status;
	status = device->i2c->exec_command(device->i2cCookie, I2C_OP_READ_STOP,
		&reg, 1, _value, 1);
	device->i2c->release_bus(device->i2cCookie);
	return status;
}


/*!	Returns the voltage in mV for the selector, or 0 if the selector is not in
	any of the regulator's ranges.
*/
static uint32
selector_to_millivolts(const regulator_info& info, uint8 selector)
{
	for (int32 i = 0; i < 2; i++) {
		const voltage_range& range = info.ranges[i];
		if (range.step == 0)
			break;
		if (selector >= range.firstSelector && selector <= range.lastSelector) {
			return range.minimum
				+ (uint32)(selector - range.firstSelector) * range.step;
		}
	}
	return 0;
}


static status_t
append(char* text, size_t size, size_t* _length, const char* format, ...)
{
	if (*_length >= size)
		return B_BUFFER_OVERFLOW;

	va_list args;
	va_start(args, format);
	int written = vsnprintf(text + *_length, size - *_length, format, args);
	va_end(args);

	if (written < 0 || (size_t)written >= size - *_length)
		return B_BUFFER_OVERFLOW;
	*_length += written;
	return B_OK;
}


/*!	Reads the PMIC and writes its state as text.
	The device lock must be held.
*/
static status_t
read_state(axp15060_device* device, char* text, size_t size, size_t* _length)
{
	*_length = 0;

	uint8 outputControl[3];
	for (int32 i = 0; i < 3; i++) {
		status_t status = read_register(device, AXP15060_OUTPUT_CTRL1 + i,
			&outputControl[i]);
		if (status != B_OK)
			return status;
	}

	uint8 modeControl;
	status_t status = read_register(device, AXP15060_DCDC_MODE_CTRL1,
		&modeControl);
	if (status != B_OK)
		return status;

	append(text, size, _length, "X-Powers AXP15060 PMIC at I2C address "
		"%#x\n", device->address);

	// registers whose bits are not described here, shown as they are
	static const uint8 kRawRegisters[] = { AXP15060_STARTUP_SOURCE,
		AXP15060_REGISTER_03, AXP15060_OUTPUT_MONITOR, AXP15060_POWER_DISABLE,
		AXP15060_PEK_KEY };
	append(text, size, _length, "registers:");
	for (size_t i = 0; i < sizeof(kRawRegisters); i++) {
		uint8 value;
		status = read_register(device, kRawRegisters[i], &value);
		if (status != B_OK)
			return status;
		append(text, size, _length, " %02x=%02x", kRawRegisters[i], value);
	}
	append(text, size, _length, "\n\n");

	for (int32 i = 0; i < kRegulatorCount; i++) {
		const regulator_info& info = kRegulators[i];
		uint8 control = outputControl[info.enableRegister
			- AXP15060_OUTPUT_CTRL1];
		bool enabled = (control & (1 << info.enableBit)) != 0;

		append(text, size, _length, "%-8s %-3s", info.name,
			enabled ? "on" : "off");

		if ((i == DCDC3_INDEX && (modeControl & DCDC23_POLYPHASE) != 0)
			|| (i == DCDC6_INDEX && (modeControl & DCDC46_POLYPHASE) != 0)) {
			append(text, size, _length, "  in parallel with %s\n",
				kRegulators[i == DCDC3_INDEX ? 1 : 3].name);
			continue;
		}

		if (info.voltageRegister == NO_REGISTER) {
			append(text, size, _length, "  switch\n");
			continue;
		}

		uint8 value;
		status = read_register(device, info.voltageRegister, &value);
		if (status != B_OK)
			return status;

		uint8 selector = value & info.voltageMask;
		uint32 millivolts = selector_to_millivolts(info, selector);
		if (millivolts != 0) {
			append(text, size, _length, " %5" B_PRIu32 " mV\n",
				millivolts);
		} else {
			append(text, size, _length, "  selector %#x out of range\n",
				selector);
		}
	}

	return *_length < size ? B_OK : B_BUFFER_OVERFLOW;
}


//	#pragma mark - device module


static status_t
axp15060_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
axp15060_uninit_device(void* deviceCookie)
{
}


static status_t
axp15060_open(void* deviceCookie, const char* path, int openMode,
	void** _cookie)
{
	if ((openMode & O_RWMASK) != O_RDONLY)
		return B_NOT_ALLOWED;

	axp15060_device* device = (axp15060_device*)deviceCookie;
	axp15060_handle* handle
		= (axp15060_handle*)calloc(1, sizeof(axp15060_handle));
	if (handle == NULL)
		return B_NO_MEMORY;

	handle->text = (char*)malloc(STATE_TEXT_SIZE);
	if (handle->text == NULL) {
		free(handle);
		return B_NO_MEMORY;
	}
	handle->device = device;

	MutexLocker locker(device->lock);
	status_t status = read_state(device, handle->text, STATE_TEXT_SIZE,
		&handle->textLength);
	locker.Unlock();

	if (status != B_OK) {
		TRACE_ALWAYS("reading the PMIC failed: %s\n", strerror(status));
		free(handle->text);
		free(handle);
		return status;
	}

	*_cookie = handle;
	return B_OK;
}


static status_t
axp15060_close(void* cookie)
{
	return B_OK;
}


static status_t
axp15060_free(void* cookie)
{
	axp15060_handle* handle = (axp15060_handle*)cookie;
	free(handle->text);
	free(handle);
	return B_OK;
}


static status_t
axp15060_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	axp15060_handle* handle = (axp15060_handle*)cookie;

	if (position < 0)
		return B_BAD_VALUE;
	if ((size_t)position >= handle->textLength) {
		*_length = 0;
		return B_OK;
	}

	size_t length = handle->textLength - position;
	if (length > *_length)
		length = *_length;
	if (user_memcpy(buffer, handle->text + position, length) != B_OK)
		return B_BAD_ADDRESS;

	*_length = length;
	return B_OK;
}


static status_t
axp15060_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	return B_NOT_ALLOWED;
}


static status_t
axp15060_control(void* cookie, uint32 op, void* arg, size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module


static float
axp15060_supports_device(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "i2c") != 0) {
		return 0.0;
	}

	// The device tree front end of the I2C bus gives the first "compatible"
	// string as the hardware ID.
	const char* name;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &name,
			false) == B_OK && strcmp(name, "x-powers,axp15060") == 0) {
		return 0.8;
	}

	return 0.0;
}


static status_t
axp15060_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "X-Powers AXP15060 PMIC" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, AXP15060_DRIVER_NAME, attrs,
		NULL, NULL);
}


static status_t
axp15060_init_driver(device_node* node, void** _driverCookie)
{
	axp15060_device* device
		= (axp15060_device*)calloc(1, sizeof(axp15060_device));
	if (device == NULL)
		return B_NO_MEMORY;

	device->node = node;
	mutex_init(&device->lock, "axp15060");

	device_node* parent = sDeviceManager->get_parent_node(node);
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&device->i2c, (void**)&device->i2cCookie);
	sDeviceManager->get_attr_uint16(parent, I2C_DEVICE_SLAVE_ADDR_ITEM,
		&device->address, false);
	sDeviceManager->put_node(parent);

	if (status != B_OK) {
		mutex_destroy(&device->lock);
		free(device);
		return status;
	}

	*_driverCookie = device;
	return B_OK;
}


static void
axp15060_uninit_driver(void* driverCookie)
{
	axp15060_device* device = (axp15060_device*)driverCookie;

	mutex_destroy(&device->lock);
	free(device);
}


static status_t
axp15060_register_child_devices(void* driverCookie)
{
	axp15060_device* device = (axp15060_device*)driverCookie;

	int32 pathID = sDeviceManager->create_id(AXP15060_PATH_ID);
	if (pathID < 0)
		return pathID;

	char path[B_DEV_NAME_LENGTH];
	snprintf(path, sizeof(path), AXP15060_PATH, (int)pathID);
	return sDeviceManager->publish_device(device->node, path,
		AXP15060_DEVICE_NAME);
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{}
};


static driver_module_info sAxp15060DriverModule = {
	{
		AXP15060_DRIVER_NAME,
		0,
		NULL
	},

	axp15060_supports_device,
	axp15060_register_device,
	axp15060_init_driver,
	axp15060_uninit_driver,
	axp15060_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


static device_module_info sAxp15060DeviceModule = {
	{
		AXP15060_DEVICE_NAME,
		0,
		NULL
	},

	axp15060_init_device,
	axp15060_uninit_device,
	NULL,	// removed

	axp15060_open,
	axp15060_close,
	axp15060_free,
	axp15060_read,
	axp15060_write,
	NULL,	// io
	axp15060_control,

	NULL,	// select
	NULL,	// deselect
};


module_info* modules[] = {
	(module_info*)&sAxp15060DriverModule,
	(module_info*)&sAxp15060DeviceModule,
	NULL
};
