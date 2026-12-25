/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_PCI_H
#define _LINUX_PCI_H

#include <linux/types.h>
#include <linux/device.h>
#include <linux/mod_devicetable.h>
#include <linux/io.h>

#define PCI_VENDOR_ID_BROADCOM 0x14e4
#define PCI_VENDOR_ID_DELL     0x1028
#define PCI_VENDOR_ID_FOXCONN  0x105b
#define PCI_VENDOR_ID_HP       0x103c
#define PCI_VENDOR_ID_APPLE    0x106b
#define PCI_VENDOR_ID_ASUSTEK  0x1043
#define PCI_VENDOR_ID_LINKSYS  0x1737
#define PCI_VENDOR_ID_INTEL    0x8086
#define PCI_ANY_ID             (~0)

#define PCI_COMMAND            0x04
#define PCI_COMMAND_IO         0x01
#define PCI_COMMAND_MEMORY     0x02
#define PCI_COMMAND_MASTER     0x04

#define PCI_CAP_ID_EXP         0x10
#define PCI_EXP_DEVCTL         8
#define PCI_EXP_DEVCTL_READRQ  0x7000
#define PCI_EXP_LNKCTL         16
#define PCI_EXP_LNKCTL_ASPM_L0S 0x0001
#define PCI_EXP_LNKCTL_ASPM_L1  0x0002
#define PCI_EXP_LNKCTL_CLKREQ_EN 0x0100
#define PCI_EXP_DEVCTL2        40
#define PCI_EXP_DEVCTL2_LTR_EN 0x0400

#define PCI_IRQ_INTX           (1 << 0)
#define PCI_IRQ_MSI            (1 << 1)
#define PCI_IRQ_MSIX           (1 << 2)
#define PCI_IRQ_LEGACY         PCI_IRQ_INTX

#define PCI_DEVICE(vend, dev) \
	.vendor = (vend), .device = (dev), \
	.subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID

#define PCI_DEVICE_SUB(vend, dev, subvend, subdev) \
	.vendor = (vend), .device = (dev), \
	.subvendor = (subvend), .subdevice = (subdev)

struct pci_bus {
	unsigned char number;
};

struct pci_dev {
	struct device dev;
	struct pci_bus *bus;
	struct pci_bus bus_storage;
	unsigned int devfn;
	u16 vendor;
	u16 device;
	u16 subsystem_vendor;
	u16 subsystem_device;
	u8  revision;
	int irq;
	bool is_pcie;
	int pcie_cap;
	void __iomem *mmio_base;
	size_t mmio_size;
	void *haiku_pci_ctx;
};

struct pci_driver {
	const char *name;
	const struct pci_device_id *id_table;
	int (*probe)(struct pci_dev *dev, const struct pci_device_id *id);
	void (*remove)(struct pci_dev *dev);
	struct device_driver driver;
	struct list_head node;
};

#define to_pci_dev(n) container_of(n, struct pci_dev, dev)

static inline void *pci_get_drvdata(struct pci_dev *pdev) { return dev_get_drvdata(&pdev->dev); }
static inline void  pci_set_drvdata(struct pci_dev *pdev, void *data) { dev_set_drvdata(&pdev->dev, data); }

static inline bool pci_is_pcie(struct pci_dev *dev) { return dev->is_pcie; }
static inline int  pci_pcie_cap(struct pci_dev *dev) { return dev->pcie_cap; }

int pci_register_driver(struct pci_driver *drv);
void pci_unregister_driver(struct pci_driver *drv);

int pcim_enable_device(struct pci_dev *pdev);
void pci_set_master(struct pci_dev *pdev);
int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs,
		unsigned int max_vecs, unsigned int flags);
void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar, const char *name);

int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *val);
int pci_read_config_word(const struct pci_dev *dev, int where, u16 *val);
int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *val);
int pci_write_config_byte(const struct pci_dev *dev, int where, u8 val);
int pci_write_config_word(const struct pci_dev *dev, int where, u16 val);
int pci_write_config_dword(const struct pci_dev *dev, int where, u32 val);

int pci_find_capability(struct pci_dev *dev, int cap);
int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val);
int pcie_capability_write_word(struct pci_dev *dev, int pos, u16 val);
int pcie_capability_set_word(struct pci_dev *dev, int pos, u16 set);
int pcie_capability_clear_word(struct pci_dev *dev, int pos, u16 clear);
int pcie_capability_clear_and_set_word(struct pci_dev *dev, int pos, u16 clear, u16 set);
int pcie_set_readrq(struct pci_dev *dev, int rq);

static inline struct pci_dev *pci_upstream_bridge(struct pci_dev *dev)
{
	(void)dev;
	return NULL;
}

#endif /* _LINUX_PCI_H */
