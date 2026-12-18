/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_INTERRUPT_H
#define _LINUX_INTERRUPT_H

#include <linux/types.h>

enum irqreturn {
	IRQ_NONE        = (0 << 0),
	IRQ_HANDLED     = (1 << 0),
	IRQ_WAKE_THREAD = (1 << 1),
};
typedef enum irqreturn irqreturn_t;

typedef irqreturn_t (*irq_handler_t)(int, void *);

#define IRQF_SHARED  0x00000080
#define IRQF_ONESHOT 0x00002000

int request_threaded_irq(unsigned int irq, irq_handler_t handler,
		irq_handler_t thread_fn, unsigned long irqflags,
		const char *devname, void *dev_id);
int request_irq(unsigned int irq, irq_handler_t handler,
		unsigned long flags, const char *name, void *dev);
void free_irq(unsigned int irq, void *dev_id);
void synchronize_irq(unsigned int irq);

#endif /* _LINUX_INTERRUPT_H */
