/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	intel_xe: display driver for the Intel Wildcat Lake iGPU (8086:fd80),
	milestone M1 (scanout takeover, firmware mode kept).

	Safety gate (build-x86_64-gfx/DESIGN.md section 9): the driver publishes
	no device unless the arm file INTEL_XE_ARM_FILE exists, so app_server
	uses the framebuffer driver. The first open of a boot renames the arm
	file before any register access; a hang or panic therefore leaves the
	next boot on the framebuffer driver.
*/


#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <syscalls.h>


int32 api_version = B_CUR_DRIVER_API_VERSION;

intel_xe_info* gInfo;
mutex gLock = MUTEX_INITIALIZER("intel_xe");

static char* sDeviceNames[2];


static bool
find_xe_device(pci_module_info* pci, pci_info& info)
{
	for (long index = 0; pci->get_nth_pci_info(index, &info) == B_OK;
			index++) {
		if (info.vendor_id == 0x8086 && info.device_id == 0xfd80
			&& info.class_base == PCI_display
			&& (info.header_type & PCI_header_type_mask)
				== PCI_header_type_generic) {
			return true;
		}
	}
	return false;
}


static bool
arm_file_exists()
{
	struct stat st;
	return _kern_read_stat(-1, INTEL_XE_ARM_FILE, false, &st, sizeof(st))
		== B_OK;
}


status_t
init_hardware(void)
{
	pci_module_info* pci;
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&pci) != B_OK)
		return B_ERROR;

	pci_info info;
	bool found = find_xe_device(pci, info);
	put_module(B_PCI_MODULE_NAME);
	if (!found)
		return B_ERROR;

	if (!arm_file_exists()) {
		TRACE("%s missing, staying inert\n", INTEL_XE_ARM_FILE);
		return B_ERROR;
	}
	return B_OK;
}


status_t
init_driver(void)
{
	pci_module_info* pci;
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&pci) != B_OK)
		return B_ERROR;

	gInfo = (intel_xe_info*)calloc(1, sizeof(intel_xe_info));
	if (gInfo == NULL || !find_xe_device(pci, gInfo->pci)) {
		free(gInfo);
		gInfo = NULL;
		put_module(B_PCI_MODULE_NAME);
		return B_ERROR;
	}
	put_module(B_PCI_MODULE_NAME);

	gInfo->mmio_area = -1;
	gInfo->fb_area = -1;
	gInfo->shared_area = -1;
	snprintf(gInfo->name, sizeof(gInfo->name),
		"graphics/intel_xe_%02x%02x%02x", gInfo->pci.bus, gInfo->pci.device,
		gInfo->pci.function);
	sDeviceNames[0] = gInfo->name;
	sDeviceNames[1] = NULL;

	TRACE("publishing %s for %04x:%04x rev %02x (armed)\n", gInfo->name,
		gInfo->pci.vendor_id, gInfo->pci.device_id, gInfo->pci.revision);
	return B_OK;
}


void
uninit_driver(void)
{
	if (gInfo != NULL && gInfo->open_count > 0)
		intel_xe_uninit(*gInfo);
	free(gInfo);
	gInfo = NULL;
	sDeviceNames[0] = NULL;
}


const char**
publish_devices(void)
{
	return (const char**)sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	if (gInfo != NULL && strcmp(name, gInfo->name) == 0)
		return &gDeviceHooks;
	return NULL;
}
