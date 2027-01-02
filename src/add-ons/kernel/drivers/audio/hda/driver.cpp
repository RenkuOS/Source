/*
 * Copyright 2007-2008, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Ithamar Adema, ithamar AT unet DOT nl
 */


#include "driver.h"

#include <kdevice_manager.h>


int32 api_version = B_CUR_DRIVER_API_VERSION;

hda_controller gCards[MAX_CARDS];
uint32 gNumCards;
pci_module_info* gPci;


static const struct {
	uint16	vendor;
	uint16	device;
} kSupportedDevices[] = {
	{ 0x8086, 0xa170},	// 100 Series HD Audio
	{ 0x8086, 0x9d71},	// 200 Series HD Audio
	{ 0x8086, 0xa348},	// 300 Series cAVS
	{ 0x8086, 0x9dc8},	// 300 Series HD Audio
	{ 0x8086, 0x06c8},	// 400 Series cAVS
	{ 0x8086, 0x02c8},	// 400 Series HD Audio
	{ 0x8086, 0xa0c8},	// 500 Series HD Audio
	{ 0x8086, 0x51c8},	// 600 Series HD Audio
	{ 0x8086, 0x4dc8},	// JasperLake HD Audio
	{ 0x8086, 0x43c8},	// Tiger Lake-H HD Audio
	{ 0x8086, 0xa171},	// CM238 HD Audio
	{ 0x8086, 0x3198},	// GeminiLake HD Audio
	{ 0x8086, 0x9d70},	// Sunrise Point-LP HD Audio
	// The following controllers present PCI class 04/01 when the audio DSP
	// is enabled, but also work as plain HD Audio without it
	{ 0x8086, 0x4d28},	// Wildcat Lake HD Audio
	{ 0x8086, 0xe328},	// Panther Lake-H HD Audio
	{ 0x8086, 0xe428},	// Panther Lake HD Audio
};


static bool
supports_device(pci_info &info)
{
	for (size_t i = 0; i < B_COUNT_OF(kSupportedDevices); i++) {
		if (info.vendor_id == kSupportedDevices[i].vendor
			&& info.device_id == kSupportedDevices[i].device) {
			return true;
		}
	}
	return false;
}


extern "C" status_t
init_hardware(void)
{
	pci_info info;
	long i;

	if (get_module(B_PCI_MODULE_NAME, (module_info**)&gPci) != B_OK)
		return ENODEV;

	for (i = 0; gPci->get_nth_pci_info(i, &info) == B_OK; i++) {
		if ((info.class_base == PCI_multimedia
				&& info.class_sub == PCI_hd_audio)
			|| supports_device(info)) {
			put_module(B_PCI_MODULE_NAME);
			return B_OK;
		}
	}

	put_module(B_PCI_MODULE_NAME);
	return ENODEV;
}


static status_t
hda_suspend_callback(void* cookie, int32 state)
{
	return hda_hw_suspend(static_cast<hda_controller*>(cookie), state);
}


static status_t
hda_resume_callback(void* cookie)
{
	return hda_hw_resume(static_cast<hda_controller*>(cookie));
}


extern "C" status_t
init_driver(void)
{
	char path[B_PATH_NAME_LENGTH];
	pci_info info;
	long i;

	if (get_module(B_PCI_MODULE_NAME, (module_info**)&gPci) != B_OK)
		return ENODEV;

	gNumCards = 0;

	for (i = 0; gPci->get_nth_pci_info(i, &info) == B_OK
			&& gNumCards < MAX_CARDS; i++) {
		if ((info.class_base == PCI_multimedia
				&& info.class_sub == PCI_hd_audio)
			|| supports_device(info)) {
#ifdef __HAIKU__
			if ((*gPci->reserve_device)(info.bus, info.device, info.function,
				"hda", &gCards[gNumCards]) < B_OK) {
				dprintf("HDA: Failed to reserve PCI:%d:%d:%d\n",
					info.bus, info.device, info.function);
				continue;
			}
#endif
			memset(&gCards[gNumCards], 0, sizeof(hda_controller));
			mutex_init(&gCards[gNumCards].pio_lock, "hda immediate command");
			gCards[gNumCards].pci_info = info;
			gCards[gNumCards].opened = 0;
			mutex_init(&gCards[gNumCards].verb_lock, "hda verbs");
			mutex_init(&gCards[gNumCards].suspend_lock, "hda suspend");
			gCards[gNumCards].corb_rirb_pos_area = B_ERROR;
			gCards[gNumCards].regs_area = B_ERROR;
			gCards[gNumCards].buffer_ready_sem = B_ERROR;
			sprintf(path, DEVFS_PATH_FORMAT, gNumCards);
			gCards[gNumCards].devfs_path = strdup(path);
			status_t regStatus = device_manager_register_sleep_device("hda",
				hda_suspend_callback, hda_resume_callback, &gCards[gNumCards]);
			if (regStatus != B_OK) {
				dprintf("HDA: failed to register sleep callbacks: %s\n",
					strerror(regStatus));
			}
			gNumCards++;

			dprintf("HDA: Detected controller @ PCI:%d:%d:%d, IRQ:%d, "
				"type %04x/%04x (%04x/%04x)\n",
				info.bus, info.device, info.function,
				info.u.h0.interrupt_line, info.vendor_id, info.device_id,
				info.u.h0.subsystem_vendor_id, info.u.h0.subsystem_id);
		}
	}

	if (gNumCards == 0) {
		put_module(B_PCI_MODULE_NAME);
		return ENODEV;
	}

	return B_OK;
}


extern "C" void
uninit_driver(void)
{
	for (uint32 i = 0; i < gNumCards; i++) {
		device_manager_unregister_sleep_device(&gCards[i]);
#ifdef __HAIKU__
		(*gPci->unreserve_device)(gCards[i].pci_info.bus,
			gCards[i].pci_info.device, gCards[i].pci_info.function, "hda",
			&gCards[i]);
#endif
		mutex_destroy(&gCards[i].suspend_lock);
		mutex_destroy(&gCards[i].pio_lock);
		free((void*)gCards[i].devfs_path);
		gCards[i].devfs_path = NULL;
		mutex_destroy(&gCards[i].verb_lock);
	}

	put_module(B_PCI_MODULE_NAME);
}


extern "C" const char**
publish_devices(void)
{
	static const char* devs[MAX_CARDS + 1];
	uint32 i;

	for (i = 0; i < gNumCards; i++)
		devs[i] = gCards[i].devfs_path;

	devs[i] = NULL;

	return devs;
}


extern "C" device_hooks*
find_device(const char* name)
{
	return &gDriverHooks;
}
