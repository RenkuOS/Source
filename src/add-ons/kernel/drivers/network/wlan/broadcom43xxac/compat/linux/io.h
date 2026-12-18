/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_IO_H
#define _LINUX_IO_H

#include <linux/types.h>

static inline u8 ioread8(const volatile void __iomem *addr)
{
	return *(const volatile u8 *)addr;
}

static inline u16 ioread16(const volatile void __iomem *addr)
{
	return *(const volatile u16 *)addr;
}

static inline u32 ioread32(const volatile void __iomem *addr)
{
	return *(const volatile u32 *)addr;
}

static inline u32 ioread32be(const volatile void __iomem *addr)
{
	return be32_to_cpu(ioread32(addr));
}

static inline void iowrite8(u8 value, volatile void __iomem *addr)
{
	*(volatile u8 *)addr = value;
}

static inline void iowrite16(u16 value, volatile void __iomem *addr)
{
	*(volatile u16 *)addr = value;
}

static inline void iowrite32(u32 value, volatile void __iomem *addr)
{
	*(volatile u32 *)addr = value;
}

static inline void ioread8_rep(const volatile void __iomem *addr, void *buf, unsigned long count)
{
	u8 *p = (u8 *)buf;
	while (count--)
		*p++ = ioread8(addr);
}

static inline void ioread16_rep(const volatile void __iomem *addr, void *buf, unsigned long count)
{
	u16 *p = (u16 *)buf;
	while (count--)
		*p++ = ioread16(addr);
}

static inline void ioread32_rep(const volatile void __iomem *addr, void *buf, unsigned long count)
{
	u32 *p = (u32 *)buf;
	while (count--)
		*p++ = ioread32(addr);
}

static inline void iowrite8_rep(volatile void __iomem *addr, const void *buf, unsigned long count)
{
	const u8 *p = (const u8 *)buf;
	while (count--)
		iowrite8(*p++, addr);
}

static inline void iowrite16_rep(volatile void __iomem *addr, const void *buf, unsigned long count)
{
	const u16 *p = (const u16 *)buf;
	while (count--)
		iowrite16(*p++, addr);
}

static inline void iowrite32_rep(volatile void __iomem *addr, const void *buf, unsigned long count)
{
	const u32 *p = (const u32 *)buf;
	while (count--)
		iowrite32(*p++, addr);
}

#define readb(a)     ioread8(a)
#define readw(a)     ioread16(a)
#define readl(a)     ioread32(a)
#define writeb(v, a) iowrite8(v, a)
#define writew(v, a) iowrite16(v, a)
#define writel(v, a) iowrite32(v, a)

#define mmiowb()     do { } while (0)

void __iomem *ioremap(phys_addr_t offset, size_t size);
void iounmap(volatile void __iomem *addr);

#endif /* _LINUX_IO_H */
