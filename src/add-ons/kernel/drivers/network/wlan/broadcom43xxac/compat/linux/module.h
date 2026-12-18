/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_MODULE_H
#define _LINUX_MODULE_H

#include <linux/types.h>
#include <linux/init.h>
#include <linux/kernel.h>

struct module {
	const char *name;
};

#define THIS_MODULE ((struct module *)0)

#define MODULE_DESCRIPTION(d)
#define MODULE_AUTHOR(a)
#define MODULE_LICENSE(l)
#define MODULE_FIRMWARE(f)
#define MODULE_ALIAS(a)
#define MODULE_PARM_DESC(p, d)
#define MODULE_DEVICE_TABLE(type, name)

#define module_param(name, type, perm)
#define module_param_named(name, value, type, perm)
#define module_param_string(name, string, len, perm)

#define EXPORT_SYMBOL(sym)
#define EXPORT_SYMBOL_GPL(sym)

static inline bool try_module_get(struct module *m) { (void)m; return true; }
static inline void module_put(struct module *m) { (void)m; }

#endif /* _LINUX_MODULE_H */
