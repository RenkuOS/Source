/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_OF_PLATFORM_H
#define _LINUX_OF_PLATFORM_H
#include <linux/of_address.h>
static inline int of_platform_default_populate(struct device_node *root, const void *lookup, struct device *parent) { return 0; }
#endif
