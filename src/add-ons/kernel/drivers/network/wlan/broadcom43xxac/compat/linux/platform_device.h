/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_PLATFORM_DEVICE_H
#define _LINUX_PLATFORM_DEVICE_H
#include <linux/device.h>
#include <linux/of_address.h>
struct platform_device {
	const char *name;
	int id;
	struct device dev;
};
struct platform_device_info {
	struct device *parent;
	const char *name;
	int id;
	const struct resource *res;
	unsigned int num_res;
	const void *data;
	size_t size_data;
};
#define PLATFORM_DEVID_AUTO (-2)
static inline struct platform_device *platform_device_register_full(const struct platform_device_info *pdevinfo) { return ERR_PTR(-ENODEV); }
static inline void platform_device_unregister(struct platform_device *pdev) {}
static inline struct platform_device *platform_device_register_data(struct device *parent, const char *name, int id, const void *data, size_t size) { return ERR_PTR(-ENODEV); }
#endif
