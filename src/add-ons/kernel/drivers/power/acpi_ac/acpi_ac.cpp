/*
 * Copyright 2013, Jérôme Duval, korli@users.berlios.de.
 *
 * Distributed under the terms of the MIT License.
 */


#include <ACPI.h>

#include <fs/select_sync_pool.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "acpi_ac_state.h"


#define ACPI_AC_MODULE_NAME "drivers/power/acpi_ac/driver_v1"

#define ACPI_AC_DEVICE_MODULE_NAME "drivers/power/acpi_ac/device_v1"

#define ACPI_NOTIFY_STATUS_CHANGED		0x80

/* Base Namespace devices are published to */
#define ACPI_AC_BASENAME "power/acpi_ac/%d"

// name of pnp generator of path ids
#define ACPI_AC_PATHID_GENERATOR "acpi_ac/path_id"

#define TRACE_AC
#ifdef TRACE_AC
#	define TRACE(x...) dprintf("acpi_ac: " x)
#else
#	define TRACE(x...)
#endif
#define ERROR(x...)	dprintf("acpi_ac: " x)

static device_manager_info *sDeviceManager;


typedef struct acpi_ns_device_info {
	device_node *node;
	acpi_device_module_info *acpi;
	acpi_device acpi_cookie;
	mutex lock;
	acpi_ac_state state;
	select_sync_pool* select_pool;
	bool notify_installed;
} acpi_ac_device_info;


typedef struct acpi_ac_cookie {
	acpi_ac_device_info* device;
	acpi_ac_reader_state reader;
} acpi_ac_cookie;


static status_t
acpi_ac_evaluate_status(acpi_ac_device_info* device, uint64* statusOut)
{
	acpi_data buf;
	buf.pointer = NULL;
	buf.length = ACPI_ALLOCATE_BUFFER;

	status_t result = device->acpi->evaluate_method(device->acpi_cookie,
		"_PSR", NULL, &buf);
	if (result != B_OK || buf.pointer == NULL
		|| ((acpi_object_type*)buf.pointer)->object_type
			!= ACPI_TYPE_INTEGER) {
		ERROR("couldn't get status\n");
		free(buf.pointer);
		return result != B_OK ? result : B_ERROR;
	}

	acpi_object_type* object = (acpi_object_type*)buf.pointer;
	*statusOut = object->integer.integer;
	free(buf.pointer);
	return B_OK;
}


static void
acpi_ac_notify_handler(acpi_handle _device, uint32 value, void *context)
{
	// Some firmware does not use the standard value for a status change
	// (Sony VAIO notifies 0x81, for instance), so re-read the status on any
	// notification, as Linux does.
	if (value != ACPI_NOTIFY_STATUS_CHANGED)
		TRACE("notification 0x%" B_PRIx32 ", re-reading status\n", value);

	acpi_ac_device_info* device = (acpi_ac_device_info*)context;
	uint64 rawStatus = 0;
	if (acpi_ac_evaluate_status(device, &rawStatus) != B_OK)
		return;

	MutexLocker locker(device->lock);
	acpi_ac_state_update(&device->state, rawStatus);
	TRACE("status %u\n", device->state.last_status);

	if (device->select_pool != NULL)
		notify_select_event_pool(device->select_pool, B_SELECT_READ);
}


//	#pragma mark - device module API


static status_t
acpi_ac_init_device(void *driverCookie, void **cookie)
{
	*cookie = driverCookie;
	return B_OK;
}


static void
acpi_ac_uninit_device(void *_cookie)
{

}


static status_t
acpi_ac_open(void *_cookie, const char *path, int flags, void** cookie)
{
	acpi_ac_device_info* device = (acpi_ac_device_info*)_cookie;
	acpi_ac_cookie* openCookie
		= (acpi_ac_cookie*)malloc(sizeof(acpi_ac_cookie));
	if (openCookie == NULL)
		return B_NO_MEMORY;

	openCookie->device = device;
	{
		MutexLocker locker(device->lock);
		acpi_ac_reader_init(&openCookie->reader, &device->state);
	}

	*cookie = openCookie;
	return B_OK;
}


static status_t
acpi_ac_read(void* _cookie, off_t position, void *buf, size_t* num_bytes)
{
	acpi_ac_cookie* cookie = (acpi_ac_cookie*)_cookie;
	acpi_ac_device_info* device = cookie->device;
	if (*num_bytes < 1)
		return B_IO_ERROR;

	uint64 generation = 0;
	uint8 status = 0;
	bool hasStatus = false;
	{
		MutexLocker locker(device->lock);
		hasStatus = acpi_ac_state_snapshot(&device->state, &status,
			&generation);
	}

	if (!hasStatus) {
		uint64 rawStatus = 0;
		status_t evalStatus = acpi_ac_evaluate_status(device, &rawStatus);
		if (evalStatus != B_OK) {
			*num_bytes = 0;
			return B_IO_ERROR;
		}
		MutexLocker locker(device->lock);
		acpi_ac_state_set_initial_if_unmodified(&device->state, rawStatus);
		hasStatus = acpi_ac_state_snapshot(&device->state, &status,
			&generation);
		if (!hasStatus) {
			*num_bytes = 0;
			return B_IO_ERROR;
		}
	}

	if (user_memcpy(buf, &status, sizeof(uint8)) < B_OK)
		return B_BAD_ADDRESS;

	*num_bytes = 1;
	{
		MutexLocker locker(device->lock);
		acpi_ac_reader_acknowledge(&cookie->reader, generation);
	}
	return B_OK;
}


static status_t
acpi_ac_write(void* cookie, off_t position, const void* buffer, size_t* num_bytes)
{
	return B_ERROR;
}


static status_t
acpi_ac_control(void* _cookie, uint32 op, void* arg, size_t len)
{
	return B_ERROR;
}


static status_t
acpi_ac_select(void *_cookie, uint8 event, selectsync *sync)
{
	acpi_ac_cookie* cookie = (acpi_ac_cookie*)_cookie;
	acpi_ac_device_info* device = cookie->device;

	if (event != B_SELECT_READ)
		return B_BAD_VALUE;

	MutexLocker locker(device->lock);

	// add the event to the pool
	status_t error = add_select_sync_pool_entry(&device->select_pool, sync,
		event);
	if (error != B_OK) {
		ERROR("add_select_sync_pool_entry() failed: %#" B_PRIx32 "\n", error);
		return error;
	}

	if (acpi_ac_reader_has_update(&cookie->reader, &device->state))
		notify_select_event(sync, event);

	return B_OK;
}


static status_t
acpi_ac_deselect(void *_cookie, uint8 event, selectsync *sync)
{
	acpi_ac_cookie* cookie = (acpi_ac_cookie*)_cookie;
	acpi_ac_device_info* device = cookie->device;

	if (event != B_SELECT_READ)
		return B_BAD_VALUE;

	MutexLocker locker(device->lock);
	return remove_select_sync_pool_entry(&device->select_pool, sync, event);
}

static status_t
acpi_ac_close (void* cookie)
{
	return B_OK;
}


static status_t
acpi_ac_free (void* cookie)
{
	free(cookie);
	return B_OK;
}


//	#pragma mark - driver module API


static float
acpi_ac_support(device_node *parent)
{
	const char *bus;
	uint32 device_type;
	const char *hid;

	// make sure parent is really the ACPI bus manager
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false))
		return -1;

	if (strcmp(bus, "acpi"))
		return 0.0;

	// check whether it's really a device
	if (sDeviceManager->get_attr_uint32(parent, ACPI_DEVICE_TYPE_ITEM,
			&device_type, false) != B_OK
		|| device_type != ACPI_TYPE_DEVICE) {
		return 0.0;
	}

	// check whether it's an ac device
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
		false) != B_OK || strcmp(hid, "ACPI0003")) {
		return 0.0;
	}

	dprintf("acpi_ac_support ac device found\n");

	return 0.6;
}


static status_t
acpi_ac_register_device(device_node *node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "ACPI AC" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, ACPI_AC_MODULE_NAME, attrs,
		NULL, NULL);
}


static status_t
acpi_ac_init_driver(device_node *node, void **_driverCookie)
{
	acpi_ac_device_info *device;
	device_node *parent;
	status_t status;

	device = (acpi_ac_device_info *)calloc(1, sizeof(*device));
	if (device == NULL)
		return B_NO_MEMORY;

	device->node = node;

	parent = sDeviceManager->get_parent_node(node);
	sDeviceManager->get_driver(parent, (driver_module_info **)&device->acpi,
		(void **)&device->acpi_cookie);
	sDeviceManager->put_node(parent);

	mutex_init(&device->lock, "acpi_ac");
	acpi_ac_state_init_unknown(&device->state);
	device->select_pool = NULL;
	device->notify_installed = false;

	status = device->acpi->install_notify_handler(device->acpi_cookie,
		ACPI_DEVICE_NOTIFY, acpi_ac_notify_handler, device);
	if (status != B_OK) {
		ERROR("can't install notify handler\n");
	} else {
		device->notify_installed = true;
	}

	// Read the current state after installing the notify handler so no
	// notification can be missed in between, without clobbering an early
	// notify if one already arrived.
	uint64 rawStatus = 0;
	if (acpi_ac_evaluate_status(device, &rawStatus) == B_OK) {
		MutexLocker locker(device->lock);
		acpi_ac_state_set_initial_if_unmodified(&device->state, rawStatus);
		TRACE("status %u\n", device->state.last_status);
	}

	*_driverCookie = device;
	return B_OK;
}


static void
acpi_ac_uninit_driver(void *driverCookie)
{
	acpi_ac_device_info *device = (acpi_ac_device_info *)driverCookie;

	if (device->notify_installed) {
		device->acpi->remove_notify_handler(device->acpi_cookie,
			ACPI_DEVICE_NOTIFY, acpi_ac_notify_handler);
	}

	delete_select_sync_pool(device->select_pool);
	mutex_destroy(&device->lock);
	free(device);
}


static status_t
acpi_ac_register_child_devices(void *driverCookie)
{
	acpi_ac_device_info *device = (acpi_ac_device_info *)driverCookie;
	int path_id;
	char name[B_DEV_NAME_LENGTH];

	path_id = sDeviceManager->create_id(ACPI_AC_PATHID_GENERATOR);
	if (path_id < 0) {
		ERROR("register_child_devices: couldn't create a path_id\n");
		return B_ERROR;
	}

	snprintf(name, sizeof(name), ACPI_AC_BASENAME, path_id);

	return sDeviceManager->publish_device(device->node, name,
		ACPI_AC_DEVICE_MODULE_NAME);
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info **)&sDeviceManager },
	{}
};


driver_module_info acpi_ac_driver_module = {
	{
		ACPI_AC_MODULE_NAME,
		0,
		NULL
	},

	acpi_ac_support,
	acpi_ac_register_device,
	acpi_ac_init_driver,
	acpi_ac_uninit_driver,
	acpi_ac_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


struct device_module_info acpi_ac_device_module = {
	{
		ACPI_AC_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	acpi_ac_init_device,
	acpi_ac_uninit_device,
	NULL,

	acpi_ac_open,
	acpi_ac_close,
	acpi_ac_free,
	acpi_ac_read,
	acpi_ac_write,
	NULL,
	acpi_ac_control,
	acpi_ac_select,
	acpi_ac_deselect
};

module_info *modules[] = {
	(module_info *)&acpi_ac_driver_module,
	(module_info *)&acpi_ac_device_module,
	NULL
};
