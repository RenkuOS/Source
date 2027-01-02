/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	intel_xe: display driver for the Intel Wildcat Lake iGPU (8086:fd80).
	It keeps the mode the firmware set and either adopts the firmware's
	frame buffer or takes the scanout over into a buffer of its own.

	The driver publishes no device, so app_server uses the framebuffer
	driver, unless one of two gates admits it:

	- Settings: /boot/home/config/settings/kernel/drivers/intel_xe contains
	  "enabled true". The driver then binds on every boot; "mode adopt",
	  "mode own", "mode takeover" or "mode auto" select the scanout mode
	  (default adopt; our own scanout only runs when one of the others is
	  given).
	  The arm file is ignored and left alone.
	  "hdmi trial" or "hdmi clone" show an HDMI monitor as a clone of the
	  panel (clone.cpp; default "hdmi off": nothing is written for it).
	- Arm file (a one-shot gate for testing new builds): INTEL_XE_ARM_FILE
	  exists. The first open of a boot renames it before any register
	  access, so a hang or panic leaves the next boot on the framebuffer
	  driver. Its first word selects the mode like the "mode" setting
	  (default adopt).

	Either way every validation still applies: on any mismatch the driver
	refuses and app_server falls back to the framebuffer driver.

	Escape hatches: the boot menu's "Disable user add-ons" skips the
	non-packaged driver directories, so this driver is not loaded at all;
	removing the "enabled" line (or the settings file) returns to the arm
	file gate.
*/


#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <driver_settings.h>
#include <syscalls.h>


int32 api_version = B_CUR_DRIVER_API_VERSION;

intel_xe_info* gInfo;
mutex gLock = MUTEX_INITIALIZER("intel_xe");

bool gEnabledBySettings;
arm_request gSettingsRequest = ARM_ADOPT;
hdmi_policy gHdmiPolicy = HDMI_OFF;
bool gHdmiDebug;

static char* sDeviceNames[2];
const char* const kArmRequestNames[] = { "auto", "adopt", "takeover", "own" };


//!	Reads the driver settings file; returns whether it enables the driver.
static bool
read_settings(arm_request* _request)
{
	*_request = ARM_ADOPT;
	void* handle = load_driver_settings(DRIVER_NAME);
	if (handle == NULL)
		return false;

	bool enabled = get_driver_boolean_parameter(handle, "enabled", false,
		false);
	const char* mode = get_driver_parameter(handle, "mode", "adopt", "adopt");
	if (strcmp(mode, "takeover") == 0)
		*_request = ARM_TAKEOVER;
	else if (strcmp(mode, "own") == 0)
		*_request = ARM_OWN;
	else if (strcmp(mode, "auto") == 0)
		*_request = ARM_AUTO;
	else if (strcmp(mode, "adopt") != 0)
		TRACE("settings: unknown mode \"%s\", using adopt\n", mode);

	// "hdmi off|trial|clone" (default off), "hdmi_debug" (default: on for
	// the trial): see hdmi_policy
	const char* hdmi = get_driver_parameter(handle, "hdmi", "off", "off");
	if (strcmp(hdmi, "trial") == 0)
		gHdmiPolicy = HDMI_TRIAL;
	else if (strcmp(hdmi, "clone") == 0)
		gHdmiPolicy = HDMI_CLONE;
	else if (strcmp(hdmi, "off") != 0)
		TRACE("settings: unknown hdmi \"%s\", using off\n", hdmi);
	gHdmiDebug = get_driver_boolean_parameter(handle, "hdmi_debug",
		gHdmiPolicy == HDMI_TRIAL, true);

	unload_driver_settings(handle);
	return enabled;
}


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

	gEnabledBySettings = read_settings(&gSettingsRequest);
	if (gEnabledBySettings) {
		static const char* const kHdmi[] = { "off", "trial", "clone" };
		TRACE("enabled by settings (mode %s, hdmi %s%s)\n",
			kArmRequestNames[gSettingsRequest], kHdmi[gHdmiPolicy],
			gHdmiDebug ? ", debug" : "");
		return B_OK;
	}

	if (!arm_file_exists()) {
		TRACE("not enabled in settings and %s missing, staying inert\n",
			INTEL_XE_ARM_FILE);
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
	mutex_init(&gInfo->clone_lock, "intel_xe clone");
	snprintf(gInfo->name, sizeof(gInfo->name),
		"graphics/intel_xe_%02x%02x%02x", gInfo->pci.bus, gInfo->pci.device,
		gInfo->pci.function);
	sDeviceNames[0] = gInfo->name;
	sDeviceNames[1] = NULL;

	TRACE("publishing %s for %04x:%04x rev %02x (%s)\n", gInfo->name,
		gInfo->pci.vendor_id, gInfo->pci.device_id, gInfo->pci.revision,
		gEnabledBySettings ? "enabled by settings" : "armed");
	return B_OK;
}


void
uninit_driver(void)
{
	if (gInfo != NULL && gInfo->open_count > 0)
		intel_xe_uninit(*gInfo);
	if (gInfo != NULL)
		mutex_destroy(&gInfo->clone_lock);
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
