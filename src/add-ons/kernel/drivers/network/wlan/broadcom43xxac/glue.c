/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * Haiku FreeBSD WLAN driver glue for b43ac (Broadcom BCM4360 / AC-PHY).
 */

#include <sys/bus.h>
#include <sys/kernel.h>

extern int b43ac_check_disable_interrupts(device_t dev);

HAIKU_FBSD_WLAN_DRIVER_GLUE(broadcom43xxac, b43ac, pci)
NO_HAIKU_FBSD_MII_DRIVER();
NO_HAIKU_REENABLE_INTERRUPTS();
HAIKU_DRIVER_REQUIREMENTS(FBSD_WLAN);
HAIKU_FIRMWARE_VERSION(0);
NO_HAIKU_FIRMWARE_NAME_MAP();


int
HAIKU_CHECK_DISABLE_INTERRUPTS(device_t dev)
{
	return b43ac_check_disable_interrupts(dev);
}
