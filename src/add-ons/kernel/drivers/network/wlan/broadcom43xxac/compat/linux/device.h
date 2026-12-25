/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_DEVICE_H
#define _LINUX_DEVICE_H

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/slab.h>

struct device;
struct device_driver;
struct bus_type;
struct device_node;
struct module;

struct kobj_uevent_env {
	char buf[256];
	int buflen;
};

static inline int add_uevent_var(struct kobj_uevent_env *env, const char *fmt, ...)
{
	(void)env; (void)fmt;
	return 0;
}

struct attribute {
	const char *name;
	unsigned short mode;
};

struct attribute_group {
	const char *name;
	struct attribute **attrs;
};

struct device_attribute {
	struct attribute attr;
	ssize_t (*show)(struct device *dev, struct device_attribute *attr, char *buf);
	ssize_t (*store)(struct device *dev, struct device_attribute *attr, const char *buf, size_t count);
};

#define __ATTR_RO(_name) { \
	.attr = { .name = #_name, .mode = 0444 }, \
	.show = _name##_show, \
}
#define DEVICE_ATTR_RO(_name) struct device_attribute dev_attr_##_name = __ATTR_RO(_name)

#define ATTRIBUTE_GROUPS(_name) \
	static const struct attribute_group _name##_group = { .attrs = _name##_attrs }; \
	static const struct attribute_group *_name##_groups[] = { &_name##_group, NULL }

struct dev_pm_ops {
	int (*suspend)(struct device *dev);
	int (*resume)(struct device *dev);
};

#define DEFINE_SIMPLE_DEV_PM_OPS(name, suspend_fn, resume_fn) \
	const struct dev_pm_ops name = { .suspend = suspend_fn, .resume = resume_fn }
#define pm_sleep_ptr(_ptr) (_ptr)

struct bus_type {
	const char *name;
	int (*match)(struct device *dev, const struct device_driver *drv);
	int (*probe)(struct device *dev);
	void (*remove)(struct device *dev);
	int (*uevent)(const struct device *dev, struct kobj_uevent_env *env);
	const struct attribute_group **dev_groups;
	struct list_head devices;
	struct list_head drivers;
};

struct device_driver {
	const char *name;
	const struct bus_type *bus;
	struct module *owner;
	const struct dev_pm_ops *pm;
	struct list_head bus_node;
};

struct device {
	struct device *parent;
	const struct bus_type *bus;
	struct device_driver *driver;
	void *driver_data;
	void *platform_data;
	struct device_node *of_node;
	void (*release)(struct device *dev);
	char init_name[64];
	u64 dma_mask_val;
	u64 *dma_mask;
	u64 coherent_dma_mask;
	struct list_head bus_node;
	struct list_head devres_head;
	int refcount;
	void *haiku_ctx; /* points to b43ac_pci_ctx */
};

static inline const char *dev_name(const struct device *dev)
{
	return (dev && dev->init_name[0]) ? dev->init_name : "b43ac";
}

int dev_set_name(struct device *dev, const char *fmt, ...) __printf(2, 3);

static inline void *dev_get_drvdata(const struct device *dev) { return dev ? dev->driver_data : NULL; }
static inline void  dev_set_drvdata(struct device *dev, void *data) { if (dev) dev->driver_data = data; }

int  bus_register(const struct bus_type *bus);
void bus_unregister(const struct bus_type *bus);
int  driver_register(struct device_driver *drv);
void driver_unregister(struct device_driver *drv);
int  device_register(struct device *dev);
void device_unregister(struct device *dev);
void device_initialize(struct device *dev);
int  device_add(struct device *dev);
void device_del(struct device *dev);
struct device *get_device(struct device *dev);
void put_device(struct device *dev);
bool device_is_registered(struct device *dev);

void *devm_kzalloc(struct device *dev, size_t size, gfp_t gfp);
void *devm_kmalloc(struct device *dev, size_t size, gfp_t gfp);
void  b43ac_devres_release_all(struct device *dev);

#define dev_emerg(dev, fmt, ...) b43ac_printk("b43ac[%s]: " fmt, dev_name(dev), ##__VA_ARGS__)
#define dev_alert(dev, fmt, ...) b43ac_printk("b43ac[%s]: " fmt, dev_name(dev), ##__VA_ARGS__)
#define dev_crit(dev, fmt, ...)  b43ac_printk("b43ac[%s]: " fmt, dev_name(dev), ##__VA_ARGS__)
#define dev_err(dev, fmt, ...)   b43ac_printk("b43ac[%s]: " fmt, dev_name(dev), ##__VA_ARGS__)
#define dev_warn(dev, fmt, ...)  b43ac_printk("b43ac[%s]: " fmt, dev_name(dev), ##__VA_ARGS__)
#define dev_notice(dev, fmt, ...) b43ac_printk("b43ac[%s]: " fmt, dev_name(dev), ##__VA_ARGS__)
#define dev_info(dev, fmt, ...)  b43ac_printk("b43ac[%s]: " fmt, dev_name(dev), ##__VA_ARGS__)
#define dev_dbg(dev, fmt, ...)   do { (void)(dev); } while (0)

static inline int dev_err_probe(const struct device *dev, int err, const char *fmt, ...)
{
	(void)dev; (void)fmt;
	return err;
}

#endif /* _LINUX_DEVICE_H */
