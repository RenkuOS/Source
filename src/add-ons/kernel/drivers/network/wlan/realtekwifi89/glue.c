/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

#include <sys/haiku-module.h>


// Stage 1a does not attach net80211 yet, so this is the glue without WLAN
// support; it becomes HAIKU_FBSD_WLAN_DRIVER_GLUE with OBSD_WLAN, as in
// mediatekwifi, once the driver publishes an interface.
HAIKU_FBSD_DRIVER_GLUE(realtekwifi89, rtwx, pci);
NO_HAIKU_FBSD_MII_DRIVER();
HAIKU_DRIVER_REQUIREMENTS(0);
HAIKU_FIRMWARE_VERSION(0);
NO_HAIKU_FIRMWARE_NAME_MAP();

// Stage 1a sets up no interrupt.
NO_HAIKU_CHECK_DISABLE_INTERRUPTS();
NO_HAIKU_REENABLE_INTERRUPTS();
