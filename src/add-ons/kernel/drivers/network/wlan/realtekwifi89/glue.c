/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

#include <sys/haiku-module.h>


HAIKU_FBSD_WLAN_DRIVER_GLUE(realtekwifi89, rtwx, pci)
NO_HAIKU_FBSD_MII_DRIVER();
NO_HAIKU_REENABLE_INTERRUPTS();
HAIKU_DRIVER_REQUIREMENTS(OBSD_WLAN);
HAIKU_FIRMWARE_VERSION(0);
NO_HAIKU_FIRMWARE_NAME_MAP();


int rtwx_intr_check(device_t dev);


int
HAIKU_CHECK_DISABLE_INTERRUPTS(device_t dev)
{
	// Only MSI is used (see rtwx_attach), so every interrupt on our vector
	// is ours. rtwx_intr_check() masks the device until the handler ran.
	return rtwx_intr_check(dev);
}
