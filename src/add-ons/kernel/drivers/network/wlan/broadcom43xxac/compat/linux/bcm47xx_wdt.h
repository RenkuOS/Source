/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_BCM47XX_WDT_H
#define _LINUX_BCM47XX_WDT_H
#include <linux/types.h>
struct bcm47xx_wdt {
	u32 (*timer_set)(struct bcm47xx_wdt *, u32);
	u32 (*timer_set_ms)(struct bcm47xx_wdt *, u32);
	u32 max_timer_ms;
	void *driver_data;
};
#endif
