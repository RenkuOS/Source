/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_OF_ADDRESS_H
#define _LINUX_OF_ADDRESS_H
#include <linux/types.h>
struct device_node { int unused; };
struct of_phandle_args {
	struct device_node *np;
	int args_count;
	u32 args[4];
};
struct resource { resource_size_t start, end; unsigned long flags; };
#define IORESOURCE_MEM 0x00000200
#define IORESOURCE_IRQ 0x00000400
static inline int of_irq_parse_raw(const __be32 *addr, struct of_phandle_args *out_irq) { (void)addr; (void)out_irq; return -EINVAL; }
static inline unsigned int irq_create_of_mapping(struct of_phandle_args *irq_data) { (void)irq_data; return 0; }
static inline int of_address_to_resource(struct device_node *dev, int index, struct resource *r) { return -ENODEV; }
static inline struct device_node *of_get_child_by_name(const struct device_node *node, const char *name) { return NULL; }
static inline void of_node_put(struct device_node *node) {}
static inline bool of_device_is_available(const struct device_node *device) { return false; }
static inline int of_property_read_u32(const struct device_node *np, const char *propname, u32 *out_value) { return -EINVAL; }
static inline int of_dma_configure(struct device *dev, struct device_node *np, bool force_dma) { (void)dev; (void)np; (void)force_dma; return 0; }
#define for_each_child_of_node(parent, child) for (child = NULL; child != NULL; )
#endif
