/*
 * Copyright 2026, Akakor, 197073812+12akakor@users.noreply.github.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The Kionix KXCJ9-1008 and KXCJK-1013 accelerometers on I2C, which have
	the same registers, as ACPI describes them (KXCJ9000). The Teclast X98
	Air III has a KXCJK-1013 behind its screen. It is published
	as /dev/sensor/accelerometer/<n>, see <accelerometer.h>.

	The sensor measures only while somebody has it open; it is read when
	asked, there is no thread.

	How the chip is mounted comes from, in this order: the settings file
	(~/config/settings/kernel/drivers/kionix_accel, for instance
	mount_matrix "1 0 0 0 -1 0 0 0 -1": the rows of the matrix that turns
	what the chip measures into the axes of <accelerometer.h>), the firmware
	(ACPI ROTM), or the mounting of the Teclast X98 Air III.
*/


#include <ACPI.h>
#include <device_manager.h>
#include <Drivers.h>
#include <KernelExport.h>
#include <driver_settings.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <new>

#include <accelerometer.h>
#include <i2c.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>


#define KIONIX_ACCEL_DRIVER_NAME "drivers/sensor/kionix_accel/driver_v1"
#define KIONIX_ACCEL_DEVICE_NAME "drivers/sensor/kionix_accel/device_v1"

#define ACCELEROMETER_BASENAME "sensor/accelerometer/%d"
#define ACCELEROMETER_PATHID_GENERATOR "accelerometer/path_id"

#define INFO(x...) dprintf("kionix_accel: " x)
#define ERROR(x...) dprintf("kionix_accel: " x)


// registers (KXCJ9-1008 and KXCJK-1013 datasheets)
#define KXCJ9_XOUT_L		0x06
	// x, y, z: low byte, high byte, 12 bits left aligned
#define KXCJ9_WHO_AM_I		0x0f
#define KXCJ9_CTRL_REG1		0x1b
#define KXCJ9_DATA_CTRL		0x21

#define KXCJ9_ID			0x0a	// KXCJ9-1008
#define KXCJK1013_ID		0x11	// KXCJK-1013
#define KXCJ9_CTRL_PC1		0x80	// operating mode, else stand-by
#define KXCJ9_CTRL_RES		0x40	// 12 bits; with GSEL 00: +-2 g
#define KXCJ9_DATA_50HZ		0x02

// the largest force at +-2 g; one step is 1/1024 g
static const int32 kRange = 2000;

/*	Without other information: on the Teclast X98 Air III the chip's y and z
	point the other way. ACPI gives no ROTM there; this is what the
	machine's Android sensor service applied.
*/
static const int8 kDefaultMatrix[3][3] = {
	{ 1, 0, 0 },
	{ 0, -1, 0 },
	{ 0, 0, -1 }
};


struct accel_driver {
	device_node*		node;
	i2c_device_interface* i2c;
	i2c_device			i2c_cookie;
	char				path[B_DEV_NAME_LENGTH];
	const char*			chip;
	int8				matrix[3][3];

	mutex				lock;
	int32				open_count;
		// the sensor measures while this is not 0
};


static device_manager_info* sDeviceManager;
static acpi_module_info* sACPI;


static status_t
read_registers(accel_driver* driver, uint8 reg, uint8* buffer, size_t length)
{
	status_t status = driver->i2c->acquire_bus(driver->i2c_cookie);
	if (status != B_OK)
		return status;
	status = driver->i2c->exec_command(driver->i2c_cookie, I2C_OP_READ_STOP,
		&reg, 1, buffer, length);
	driver->i2c->release_bus(driver->i2c_cookie);
	return status;
}


static status_t
write_register(accel_driver* driver, uint8 reg, uint8 value)
{
	uint8 command[2] = { reg, value };
	status_t status = driver->i2c->acquire_bus(driver->i2c_cookie);
	if (status != B_OK)
		return status;
	status = driver->i2c->exec_command(driver->i2c_cookie, I2C_OP_WRITE_STOP,
		command, sizeof(command), NULL, 0);
	driver->i2c->release_bus(driver->i2c_cookie);
	return status;
}


/*!	Starts measuring. The configuration may only change in stand-by. */
static status_t
start_sensor(accel_driver* driver)
{
	status_t status = write_register(driver, KXCJ9_CTRL_REG1, 0);
	if (status == B_OK)
		status = write_register(driver, KXCJ9_DATA_CTRL, KXCJ9_DATA_50HZ);
	if (status == B_OK) {
		status = write_register(driver, KXCJ9_CTRL_REG1,
			KXCJ9_CTRL_PC1 | KXCJ9_CTRL_RES);
	}
	// start-up: about 10 ms, and a sample at 50 Hz
	snooze(35000);
	return status;
}


static status_t
read_sample(accel_driver* driver, accelerometer_sample& sample)
{
	uint8 data[6];
	status_t status = read_registers(driver, KXCJ9_XOUT_L, data,
		sizeof(data));
	if (status != B_OK)
		return status;

	int32 raw[3];
	for (int i = 0; i < 3; i++) {
		int16 value = (int16)(data[2 * i] | (data[2 * i + 1] << 8));
		raw[i] = (value >> 4) * 1000 / 1024;
	}

	int32 axis[3];
	for (int i = 0; i < 3; i++) {
		axis[i] = driver->matrix[i][0] * raw[0]
			+ driver->matrix[i][1] * raw[1] + driver->matrix[i][2] * raw[2];
	}

	sample.time = system_time();
	sample.x = axis[0];
	sample.y = axis[1];
	sample.z = axis[2];
	sample._reserved = 0;
	return B_OK;
}


/*!	Parses nine numbers of -1, 0 or 1 into \a matrix, row by row. */
static bool
parse_matrix(const char* string, int8 matrix[3][3])
{
	for (int i = 0; i < 9; i++) {
		char* end;
		long value = strtol(string, &end, 10);
		if (end == string || value < -1 || value > 1)
			return false;
		matrix[i / 3][i % 3] = (int8)value;
		string = end;
	}
	return true;
}


/*!	ROTM: three strings of three numbers ("0 -1 0"), the rows of the matrix
	for Windows, which wants the direction things fall in: the opposite of
	the axes of <accelerometer.h>.
	Ported-from: air/OS (github.com/airos-works/haiku), bosch_accel.cpp,
		read_mount_matrix() and set_sensor_matrix()
	Ported-from-license: MIT
*/
static bool
read_firmware_matrix(acpi_handle handle, int8 matrix[3][3])
{
	acpi_data buffer;
	buffer.pointer = NULL;
	buffer.length = ACPI_ALLOCATE_BUFFER;
	if (sACPI->evaluate_method(handle, "ROTM", NULL, &buffer) != B_OK
		|| buffer.pointer == NULL) {
		return false;
	}

	char rows[64] = "";
	acpi_object_type* object = (acpi_object_type*)buffer.pointer;
	bool valid = object->object_type == ACPI_TYPE_PACKAGE
		&& object->package.count == 3;
	for (int row = 0; valid && row < 3; row++) {
		acpi_object_type* element = &object->package.objects[row];
		valid = element->object_type == ACPI_TYPE_STRING
			&& element->string.string != NULL;
		if (valid) {
			strlcat(rows, element->string.string, sizeof(rows));
			strlcat(rows, " ", sizeof(rows));
		}
	}
	free(buffer.pointer);

	if (!valid || !parse_matrix(rows, matrix))
		return false;
	for (int i = 0; i < 9; i++)
		matrix[i / 3][i % 3] = -matrix[i / 3][i % 3];
	return true;
}


//	#pragma mark - device module


static status_t
kionix_accel_init_device(void* driverCookie, void** _cookie)
{
	*_cookie = driverCookie;
	return B_OK;
}


static void
kionix_accel_uninit_device(void* cookie)
{
}


static status_t
kionix_accel_open(void* cookie, const char* path, int flags, void** _cookie)
{
	accel_driver* driver = (accel_driver*)cookie;
	MutexLocker locker(driver->lock);

	if (driver->open_count == 0) {
		status_t status = start_sensor(driver);
		if (status != B_OK) {
			ERROR("starting the sensor failed: %s\n", strerror(status));
			return status;
		}
	}
	driver->open_count++;

	*_cookie = driver;
	return B_OK;
}


static status_t
kionix_accel_close(void* cookie)
{
	return B_OK;
}


static status_t
kionix_accel_free(void* cookie)
{
	accel_driver* driver = (accel_driver*)cookie;
	MutexLocker locker(driver->lock);

	if (--driver->open_count == 0)
		write_register(driver, KXCJ9_CTRL_REG1, 0);
	return B_OK;
}


static status_t
kionix_accel_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	accel_driver* driver = (accel_driver*)cookie;

	if (position != 0) {
		*_length = 0;
		return B_OK;
	}

	accelerometer_sample sample;
	MutexLocker locker(driver->lock);
	status_t status = read_sample(driver, sample);
	locker.Unlock();
	if (status != B_OK) {
		*_length = 0;
		return status;
	}

	char line[64];
	snprintf(line, sizeof(line), "%" B_PRId32 " %" B_PRId32 " %" B_PRId32 "\n",
		sample.x, sample.y, sample.z);

	size_t length = min_c(strlen(line), *_length);
	if (user_memcpy(buffer, line, length) != B_OK) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}
	*_length = length;
	return B_OK;
}


static status_t
kionix_accel_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
kionix_accel_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	accel_driver* driver = (accel_driver*)cookie;

	switch (op) {
		case ACCELEROMETER_GET_INFO:
		{
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			accelerometer_info info;
			memset(&info, 0, sizeof(info));
			info.version = ACCELEROMETER_API_VERSION;
			info.location = ACCELEROMETER_LOCATION_DISPLAY;
			strlcpy(info.name, driver->chip, sizeof(info.name));
			info.range = kRange;
			info.resolution = 1000000 / 1024;
			return user_memcpy(buffer, &info, sizeof(info));
		}

		case ACCELEROMETER_GET_SAMPLE:
		{
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			accelerometer_sample sample;
			MutexLocker locker(driver->lock);
			status_t status = read_sample(driver, sample);
			locker.Unlock();
			if (status != B_OK)
				return status;
			return user_memcpy(buffer, &sample, sizeof(sample));
		}
	}

	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module


static float
kionix_accel_support(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "i2c") != 0) {
		return 0.0;
	}

	const char* hid;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
			false) != B_OK || strcmp(hid, "KXCJ9000") != 0) {
		return 0.0;
	}
	return 0.8;
}


static status_t
kionix_accel_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Kionix accelerometer" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, KIONIX_ACCEL_DRIVER_NAME, attrs,
		NULL, NULL);
}


static status_t
kionix_accel_init_driver(device_node* node, void** _driverCookie)
{
	accel_driver* driver = new(std::nothrow) accel_driver;
	if (driver == NULL)
		return B_NO_MEMORY;

	driver->node = node;
	driver->path[0] = '\0';
	driver->open_count = 0;

	device_node* parent = sDeviceManager->get_parent_node(node);
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&driver->i2c, (void**)&driver->i2c_cookie);
	sDeviceManager->put_node(parent);
	if (status != B_OK) {
		delete driver;
		return status;
	}

	uint8 id = 0;
	status = read_registers(driver, KXCJ9_WHO_AM_I, &id, 1);
	if (status == B_OK && id == KXCJ9_ID)
		driver->chip = "KXCJ9-1008";
	else if (status == B_OK && id == KXCJK1013_ID)
		driver->chip = "KXCJK-1013";
	else {
		ERROR("no known Kionix chip (%s, WHO_AM_I %#x)\n", strerror(status),
			id);
		delete driver;
		return B_DEVICE_NOT_FOUND;
	}

	const char* source = "settings";
	void* settings = load_driver_settings("kionix_accel");
	const char* setting = get_driver_parameter(settings, "mount_matrix", NULL,
		NULL);
	if (setting != NULL && !parse_matrix(setting, driver->matrix)) {
		ERROR("mount_matrix setting \"%s\" is not nine numbers of -1, 0 or "
			"1 in quotes, ignored\n", setting);
		setting = NULL;
	}
	if (setting == NULL) {
		uint64 handle;
		if (sDeviceManager->get_attr_uint64(node, ACPI_DEVICE_HANDLE_ITEM,
				&handle, true) == B_OK
			&& read_firmware_matrix((acpi_handle)(addr_t)handle,
				driver->matrix)) {
			source = "firmware";
		} else {
			memcpy(driver->matrix, kDefaultMatrix, sizeof(driver->matrix));
			source = "default";
		}
	}
	unload_driver_settings(settings);

	mutex_init(&driver->lock, "kionix accelerometer");
	INFO("%s found, mount matrix from the %s\n", driver->chip, source);

	*_driverCookie = driver;
	return B_OK;
}


static void
kionix_accel_uninit_driver(void* driverCookie)
{
	accel_driver* driver = (accel_driver*)driverCookie;
	mutex_destroy(&driver->lock);
	delete driver;
}


static status_t
kionix_accel_register_child_devices(void* driverCookie)
{
	accel_driver* driver = (accel_driver*)driverCookie;

	int id = sDeviceManager->create_id(ACCELEROMETER_PATHID_GENERATOR);
	if (id < 0)
		return id;

	snprintf(driver->path, sizeof(driver->path), ACCELEROMETER_BASENAME, id);
	status_t status = sDeviceManager->publish_device(driver->node,
		driver->path, KIONIX_ACCEL_DEVICE_NAME);
	if (status != B_OK)
		sDeviceManager->free_id(ACCELEROMETER_PATHID_GENERATOR, id);
	return status;
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ B_ACPI_MODULE_NAME, (module_info**)&sACPI },
	{}
};


driver_module_info kionix_accel_driver_module = {
	{
		KIONIX_ACCEL_DRIVER_NAME,
		0,
		NULL
	},

	kionix_accel_support,
	kionix_accel_register_device,
	kionix_accel_init_driver,
	kionix_accel_uninit_driver,
	kionix_accel_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
	NULL,	// suspend
	NULL	// resume
};


struct device_module_info kionix_accel_device_module = {
	{
		KIONIX_ACCEL_DEVICE_NAME,
		0,
		NULL
	},

	kionix_accel_init_device,
	kionix_accel_uninit_device,
	NULL,	// removed

	kionix_accel_open,
	kionix_accel_close,
	kionix_accel_free,
	kionix_accel_read,
	kionix_accel_write,
	NULL,	// io
	kionix_accel_control,
	NULL,	// select
	NULL	// deselect
};


module_info* modules[] = {
	(module_info*)&kionix_accel_driver_module,
	(module_info*)&kionix_accel_device_module,
	NULL
};
