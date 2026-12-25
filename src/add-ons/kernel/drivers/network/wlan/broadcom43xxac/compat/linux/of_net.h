/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_OF_NET_H
#define _LINUX_OF_NET_H
#include <linux/of_address.h>
static inline int of_get_mac_address(struct device_node *np, u8 *mac) { return -ENODEV; }
#endif
