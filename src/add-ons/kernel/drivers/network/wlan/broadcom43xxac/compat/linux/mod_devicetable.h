/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_MOD_DEVICETABLE_H
#define _LINUX_MOD_DEVICETABLE_H

#include <linux/types.h>

struct pci_device_id {
	u32 vendor, device;
	u32 subvendor, subdevice;
	u32 class, class_mask;
	unsigned long driver_data;
};

struct bcma_device_id {
	u16 manuf;
	u16 id;
	u8  rev;
	u8  class;
};

struct ssb_device_id {
	u16 vendor;
	u16 coreid;
	u8  revision;
};

struct of_device_id {
	char name[32];
	char type[32];
	char compatible[128];
	const void *data;
};

#define BCMA_ANY_MANUF 0xFFFF
#define BCMA_ANY_ID    0xFFFF
#define BCMA_ANY_REV   0xFF
#define BCMA_ANY_CLASS 0xFF

#endif /* _LINUX_MOD_DEVICETABLE_H */
