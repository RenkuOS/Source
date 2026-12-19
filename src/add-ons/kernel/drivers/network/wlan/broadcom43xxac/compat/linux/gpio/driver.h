/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_GPIO_DRIVER_H
#define _LINUX_GPIO_DRIVER_H
#include <linux/device.h>
struct gpio_chip {
	const char *label;
	struct device *parent;
	int base;
	u16 ngpio;
};
#endif
