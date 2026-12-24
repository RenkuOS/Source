/*
 * Copyright 2009, Clemens Zeidler. All rights reserved.
 * Copyright 2006, Jérôme Duval. All rights reserved.
 *
 * Distributed under the terms of the MIT License.
 */


#include <stdlib.h>
#include <string.h>


#include "ACPIPrivate.h"
extern "C" {
#include "acpi.h"
}
#include <dpc.h>
#include <PCI.h>


//#define TRACE_ACPI_MODULE
#ifdef TRACE_ACPI_MODULE
#	define TRACE(x) dprintf x
#else
#	define TRACE(x) ;
#endif


device_manager_info* gDeviceManager = NULL;
pci_module_info* gPCIManager = NULL;
dpc_module_info* gDPC = NULL;

module_dependency module_dependencies[] = {
	{B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager},
	{B_PCI_MODULE_NAME, (module_info**)&gPCIManager},
	{B_DPC_MODULE_NAME, (module_info**)&gDPC},
	{}
};


static float
acpi_module_supports_device(device_node* parent)
{
	// make sure parent is really device root
	const char* bus;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false))
		return B_ERROR;

	if (strcmp(bus, "root"))
		return 0.0;

	return 1.0;
}


static status_t
acpi_module_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "ACPI" }},
		{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_KEEP_DRIVER_LOADED }},
		{}
	};

	return gDeviceManager->register_node(parent, ACPI_ROOT_MODULE_NAME, attrs,
		NULL, NULL);
}


/*!	Returns the _STA flags of the device at \a path. A device without _STA is
	present and functioning (ACPI 6.3.7), and so is one whose _STA fails, as
	it was before _STA was checked at all.
*/
static uint32
get_device_status(const char* path)
{
	ACPI_HANDLE handle;
	acpi_data buf;
	acpi_object_type object;
	buf.pointer = &object;
	buf.length = sizeof(acpi_object_type);
	if (AcpiGetHandle(NULL, (ACPI_STRING)path, &handle) == AE_OK
		&& evaluate_method(handle, "_STA", NULL, &buf) == B_OK
		&& object.object_type == ACPI_TYPE_INTEGER) {
		return object.integer.integer;
	}

	return ACPI_STA_DEVICE_PRESENT | ACPI_STA_DEVICE_ENABLED
		| ACPI_STA_DEVICE_UI | ACPI_STA_DEVICE_FUNCTIONING;
}


struct acpi_enumeration_frame {
	device_node* node;
	void* counter;
	char path[255];
};


static status_t
push_acpi_enumeration_frame(acpi_enumeration_frame** _frames, size_t& count,
	size_t& capacity, device_node* node, const char* path)
{
	if (count == capacity) {
		size_t newCapacity = capacity != 0 ? capacity * 2 : 8;
		acpi_enumeration_frame* newFrames
			= (acpi_enumeration_frame*)realloc(*_frames,
				newCapacity * sizeof(acpi_enumeration_frame));
		if (newFrames == NULL)
			return B_NO_MEMORY;

		*_frames = newFrames;
		capacity = newCapacity;
	}

	acpi_enumeration_frame& frame = (*_frames)[count++];
	frame.node = node;
	frame.counter = NULL;
	strlcpy(frame.path, path, sizeof(frame.path));
	return B_OK;
}


static status_t
acpi_enumerate_child_devices(device_node* node, const char* root)
{
	size_t capacity = 0;
	size_t count = 0;
	acpi_enumeration_frame* frames = NULL;
	status_t enumerationStatus = push_acpi_enumeration_frame(&frames, count,
		capacity, node, root);
	if (enumerationStatus != B_OK)
		return enumerationStatus;

	TRACE(("acpi_enumerate_child_devices: enumerating from %s\n", root));

	while (count != 0) {
		acpi_enumeration_frame& current = frames[count - 1];
		char result[255];

		if (get_next_entry(ACPI_TYPE_ANY, current.path, result,
				sizeof(result), &current.counter) != B_OK) {
			count--;
			continue;
		}

		uint32 type = get_object_type(result);
		device_node* deviceNode;

		switch (type) {
			case ACPI_TYPE_POWER:
			case ACPI_TYPE_PROCESSOR:
			case ACPI_TYPE_THERMAL:
			case ACPI_TYPE_DEVICE: {
				// Power resources have an _STA too, but it means on or off.
				if (type == ACPI_TYPE_DEVICE || type == ACPI_TYPE_PROCESSOR) {
					uint32 status = get_device_status(result);
					if ((status & ACPI_STA_DEVICE_PRESENT) == 0) {
						// No node for an absent device, whose registers may
						// not be backed. Its children can still be present
						// if it is functioning (ACPI 6.3.7).
						if ((status & ACPI_STA_DEVICE_FUNCTIONING) != 0) {
							enumerationStatus = push_acpi_enumeration_frame(&frames,
								count, capacity, current.node, result);
							if (enumerationStatus != B_OK)
								goto out;
						}
						break;
					}
				}

				device_attr attrs[16] = {
					// info about device
					{ B_DEVICE_BUS, B_STRING_TYPE, { .string = "acpi" }},

					// location on ACPI bus
					{ ACPI_DEVICE_PATH_ITEM, B_STRING_TYPE, { .string = result }},

					// info about the device
					{ ACPI_DEVICE_TYPE_ITEM, B_UINT32_TYPE, { .ui32 = type }},

					{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_FIND_MULTIPLE_CHILDREN }},
					{ NULL }
				};

				uint32 attrCount = 4;
				char* hid = NULL;
				char* cidList[11] = { NULL };
				char* uid = NULL;
				char* cls = NULL;
				if (type == ACPI_TYPE_DEVICE) {
					if (get_device_info(result, &hid, (char**)&cidList, 8,
						&uid, &cls) == B_OK) {
						if (hid != NULL) {
							attrs[attrCount].name = ACPI_DEVICE_HID_ITEM;
							attrs[attrCount].type = B_STRING_TYPE;
							attrs[attrCount].value.string = hid;
							attrCount++;
						}
						for (int i = 0; cidList[i] != NULL; i++) {
							attrs[attrCount].name = ACPI_DEVICE_CID_ITEM;
							attrs[attrCount].type = B_STRING_TYPE;
							attrs[attrCount].value.string = cidList[i];
							attrCount++;
						}
						if (uid != NULL) {
							attrs[attrCount].name = ACPI_DEVICE_UID_ITEM;
							attrs[attrCount].type = B_STRING_TYPE;
							attrs[attrCount].value.string = uid;
							attrCount++;
						}
						if (cls == NULL && hid != NULL) {
							// Well known devices that have no _CLS: give them
							// the matching PCI class, so that the device
							// manager looks for their drivers in the right
							// place (ACPI xHCI on the Raspberry Pi 4, ...).
							static const struct {
								const char* hid;
								const char* cls;
							} kKnownClasses[] = {
								{ "PNP0D10", "0c0330" },	// xHCI
								{ "BRCME88C", "080501" },	// BCM2711 EMMC2
								{ "BCM6E4E", "020000" },	// BCM2711 GENET
								{ "BCM2847", "028000" },	// Arasan SDIO, WLAN
							};
							for (size_t i = 0; i < B_COUNT_OF(kKnownClasses);
									i++) {
								if (strcmp(hid, kKnownClasses[i].hid) == 0) {
									cls = strdup(kKnownClasses[i].cls);
									break;
								}
							}
						}
						if (cls != NULL) {
							uint32 clsClass = strtoul(cls, NULL, 16);
							attrs[attrCount].name = B_DEVICE_TYPE;
							attrs[attrCount].type = B_UINT16_TYPE;
							attrs[attrCount].value.ui16 = (clsClass >> 16) & 0xff ;
							attrCount++;
							attrs[attrCount].name = B_DEVICE_SUB_TYPE;
							attrs[attrCount].type = B_UINT16_TYPE;
							attrs[attrCount].value.ui16 = (clsClass >> 8) & 0xff ;
							attrCount++;
							attrs[attrCount].name = B_DEVICE_INTERFACE;
							attrs[attrCount].type = B_UINT16_TYPE;
							attrs[attrCount].value.ui16 = (clsClass >> 0) & 0xff ;
							attrCount++;
						}
					}
					uint32 addr;
					if (get_device_addr(result, &addr) == B_OK) {
						attrs[attrCount].name = ACPI_DEVICE_ADDR_ITEM;
						attrs[attrCount].type = B_UINT32_TYPE;
						attrs[attrCount].value.ui32 = addr;
						attrCount++;
					}
				}

				status_t status = gDeviceManager->register_node(current.node,
						ACPI_DEVICE_MODULE_NAME, attrs, NULL, &deviceNode);
				free(hid);
				free(uid);
				free(cls);
				for (int i = 0; cidList[i] != NULL; i++)
					free(cidList[i]);
				if (status != B_OK)
					break;

				enumerationStatus = push_acpi_enumeration_frame(&frames, count,
					capacity, deviceNode, result);
				if (enumerationStatus != B_OK)
					goto out;
				break;
			}
			default:
				enumerationStatus = push_acpi_enumeration_frame(&frames, count,
					capacity, current.node, result);
				if (enumerationStatus != B_OK)
					goto out;
				break;
		}
	}

out:
	free(frames);
	return enumerationStatus;
}

static status_t
acpi_module_register_child_devices(void* cookie)
{
	device_node* node = (device_node*)cookie;

	status_t status = gDeviceManager->publish_device(node, "acpi/namespace",
		ACPI_NS_DUMP_DEVICE_MODULE_NAME);
	if (status != B_OK)
		return status;
	status = gDeviceManager->publish_device(node, "acpi/call",
		ACPI_CALL_DEVICE_MODULE_NAME);
	if (status != B_OK)
		return status;

	if ((AcpiGbl_FADT.Flags & ACPI_FADT_POWER_BUTTON) == 0) {
		dprintf("registering power button\n");
		device_attr attrs[] = {
			// info about device
			{ B_DEVICE_BUS, B_STRING_TYPE, { .string = "acpi" }},

			// info about the device
			{ ACPI_DEVICE_HID_ITEM, B_STRING_TYPE, { .string = "ACPI_FPB" }},
			{ ACPI_DEVICE_TYPE_ITEM, B_UINT32_TYPE, { .ui32 = ACPI_TYPE_DEVICE }},

			// consumer specification
			{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_FIND_MULTIPLE_CHILDREN }},
			{ NULL }
		};
		device_node* deviceNode;
		gDeviceManager->register_node(node, ACPI_DEVICE_MODULE_NAME, attrs,
				NULL, &deviceNode);
	}
	if ((AcpiGbl_FADT.Flags & ACPI_FADT_SLEEP_BUTTON) == 0) {
		dprintf("registering sleep button\n");
		device_attr attrs[] = {
			// info about device
			{ B_DEVICE_BUS, B_STRING_TYPE, { .string = "acpi" }},

			// info about the device
			{ ACPI_DEVICE_HID_ITEM, B_STRING_TYPE, { .string = "ACPI_FSB" }},
			{ ACPI_DEVICE_TYPE_ITEM, B_UINT32_TYPE, { .ui32 = ACPI_TYPE_DEVICE }},

			// consumer specification
			{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_FIND_MULTIPLE_CHILDREN }},
			{ NULL }
		};
		device_node* deviceNode;
		gDeviceManager->register_node(node, ACPI_DEVICE_MODULE_NAME, attrs,
				NULL, &deviceNode);

	}

	return acpi_enumerate_child_devices(node, "\\");
}


static status_t
acpi_module_init(device_node* node, void** _cookie)
{
	*_cookie = node;
	return B_OK;
}


static void
acpi_module_uninit(void* cookie)
{
}


static int32
acpi_module_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		{
			module_info* module;
			return get_module(B_ACPI_MODULE_NAME, &module);
				// this serializes our module initialization
		}

		case B_MODULE_UNINIT:
			return put_module(B_ACPI_MODULE_NAME);
	}

	return B_BAD_VALUE;
}


static struct acpi_root_info sACPIRootModule = {
	{
		{
			ACPI_ROOT_MODULE_NAME,
			0,
			acpi_module_std_ops
		},

		acpi_module_supports_device,
		acpi_module_register_device,
		acpi_module_init,
		acpi_module_uninit,
		acpi_module_register_child_devices,
		NULL,	// rescan devices
		NULL,	// device removed
	},

	get_handle,
	get_name,
	acquire_global_lock,
	release_global_lock,
	install_notify_handler,
	remove_notify_handler,
	update_all_gpes,
	enable_gpe,
	disable_gpe,
	clear_gpe,
	set_gpe,
	finish_gpe,
	install_gpe_handler,
	remove_gpe_handler,
	install_address_space_handler,
	remove_address_space_handler,
	enable_fixed_event,
	disable_fixed_event,
	fixed_event_status,
	reset_fixed_event,
	install_fixed_event_handler,
	remove_fixed_event_handler,
	get_next_entry,
	get_next_object,
	get_device,
	get_device_info,
	get_object_type,
	get_object,
	get_object_typed,
	ns_handle_to_pathname,
	evaluate_object,
	evaluate_method,
	get_irq_routing_table,
	get_current_resources,
	get_possible_resources,
	set_current_resources,
	walk_resources,
	prepare_sleep_state,
	enter_sleep_state,
	reboot,
	get_table
};


module_info* modules[] = {
	(module_info*)&gACPIModule,
	(module_info*)&sACPIRootModule,
	(module_info*)&acpi_ns_dump_module,
	(module_info*)&gACPIDeviceModule,
	(module_info*)&embedded_controller_driver_module,
	(module_info*)&embedded_controller_device_module,
	(module_info*)&gAcpiEcModule,
	(module_info*)&gAcpiCallDeviceModule,
	NULL
};
