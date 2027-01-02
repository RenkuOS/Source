/*
 * Copyright 2026 Akakor
 * Copyright 2026, Bryan Irvine
 * Copyright 2023-2026, Haiku, Inc.
 * Copyright (c) 2017, 2019 Jared McNeill <jmcneill@invisible.ca>
 * Copyright (c) 2013, 2014 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 *
 * Ported-from: NetBSD (github.com/NetBSD/src), commit b90196603d51, under
 *	sys/: dev/ic/dwc_gmac.c and dwc_gmac_reg.h (the controller),
 *	arch/arm/amlogic/meson_dwmac.c (the glue) and gxlphy.c (the PHY)
 * Ported-from-license: BSD-2-Clause
 *
 * The module glue and the data path follow the genet driver (BSD-2-Clause,
 * Bryan Irvine) and the dwmac driver (MIT, Haiku, Inc.) in this tree.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Matt Thomas of 3am Software Foundry and Martin Husemann.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*	The Ethernet controller of the Amlogic S905X: a Synopsys DesignWare GMAC
	3.70a with a built-in 10/100 PHY on RMII. The dwmac driver is for the
	later "QoS" core, which has other registers and descriptors.

	"Datasheet" is the S905X Datasheet, revision 0.2.

	shortcut: only RMII with the built-in PHY, which the firmware must have
	connected to the MAC (U-Boot does), as the datasheet does not describe the
	registers for that. Add RGMII and an external PHY for the S905 and S905D.
*/


#include <net/if_media.h>

#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <KernelExport.h>
#include <bus/FDT.h>
#include <condition_variable.h>
#include <device_manager.h>
#include <ethernet.h>
#include <kernel.h>
#include <lock.h>
#include <net_buffer.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include "ether_driver.h"


//#define TRACE_MESON_DWMAC
#ifdef TRACE_MESON_DWMAC
#	define TRACE(x...) dprintf("meson_dwmac: " x)
#else
#	define TRACE(x...) ;
#endif
#define INFO(x...)	dprintf("meson_dwmac: " x)
#define ERROR(x...)	dprintf("meson_dwmac: " x)


#define MESON_DWMAC_DRIVER_MODULE_NAME	"drivers/network/meson_dwmac/driver_v1"
#define MESON_DWMAC_DEVICE_MODULE_NAME	"drivers/network/meson_dwmac/device_v1"
#define MESON_DWMAC_DEVICE_ID_GENERATOR	"meson_dwmac/device_id"


// Memory power and clock gate, Datasheet 21.3 "Clock Gating" and the
// description of HHI_MEM_PD_REG0
#define HIU_BASE				0xc883c000
#define HHI_MEM_PD_REG0			0x100
#define MEM_PD_ETHERNET			(3u << 2)
#define HHI_GCLK_MPEG1			0x144
#define GCLK_MPEG1_ETHERNET		(1u << 3)

// PRG_ETHERNET_ADDR0, Datasheet 36.3. The datasheet's address for it is
// 0xc8834108, the device trees of Amlogic and Linux have 0xc8834540.
#define PRG_ETH0_CLKGEN_ENABLE	(1u << 12)
#define PRG_ETH0_RMII_CLK_INVERTED	(1u << 11)

// MAC registers
#define MAC_CONF				0x0000
#define MAC_CONF_MII			(1u << 15)
#define MAC_CONF_100			(1u << 14)
#define MAC_CONF_DISABLE_RX_OWN	(1u << 13)
#define MAC_CONF_FULL_DUPLEX	(1u << 11)
#define MAC_CONF_TX_ENABLE		(1u << 3)
#define MAC_CONF_RX_ENABLE		(1u << 2)
#define MAC_FILTER				0x0004
#define MAC_FILTER_ALL_MULTICAST	(1u << 4)
#define MAC_FILTER_PROMISCUOUS	(1u << 0)
#define MAC_MII_ADDR			0x0010
#define MII_ADDR_PHY(phy)		((uint32)(phy) << 11)
#define MII_ADDR_REG(reg)		((uint32)(reg) << 6)
#define MII_ADDR_CLK_DIV102		(4u << 2)
	// for a bus clock of 150 to 250 MHz
#define MII_ADDR_WRITE			(1u << 1)
#define MII_ADDR_BUSY			(1u << 0)
#define MAC_MII_DATA			0x0014
#define MAC_VERSION				0x0020
#define MAC_INT_MASK			0x003c
#define MAC_INT_ALL				0x060f
#define MAC_ADDR0_HI			0x0040
#define MAC_ADDR0_LO			0x0044
#define MMC_RX_INT_MASK			0x010c
#define MMC_TX_INT_MASK			0x0110
#define MMC_IPC_INT_MASK		0x0200

// DMA registers
#define DMA_BUS_MODE			0x1000
#define BUS_MODE_4PBL			(1u << 24)
#define BUS_MODE_USP			(1u << 23)
#define BUS_MODE_RPBL(length)	((uint32)(length) << 17)
#define BUS_MODE_PBL(length)	((uint32)(length) << 8)
#define BUS_MODE_RESET			(1u << 0)
#define DMA_TX_POLL				0x1004
#define DMA_RX_POLL				0x1008
#define DMA_RX_ADDR				0x100c
#define DMA_TX_ADDR				0x1010
#define DMA_STATUS				0x1014
#define DMA_OP_MODE				0x1018
#define OP_MODE_RX_STORE_FORWARD	(1u << 25)
#define OP_MODE_TX_STORE_FORWARD	(1u << 21)
#define OP_MODE_TX_START		(1u << 13)
#define OP_MODE_RX_START		(1u << 1)
#define DMA_INT_ENABLE			0x101c
#define DMA_INT_NORMAL			(1u << 16)
#define DMA_INT_ABNORMAL		(1u << 15)
#define DMA_INT_BUS_ERROR		(1u << 13)
#define DMA_INT_RX				(1u << 6)
#define DMA_INT_TX				(1u << 0)
#define DMA_INT_ALL				0x1ffff
#define DMA_HW_FEATURES			0x1058
#define HW_FEATURE_ENHANCED_DESC	(1u << 24)

// descriptors, the "normal" format
#define DESC_OWN				(1u << 31)
#define RX_STATUS_LENGTH(status)	(((status) >> 16) & 0x3fff)
#define RX_STATUS_ERROR			(1u << 15)
#define RX_STATUS_FIRST			(1u << 9)
#define RX_STATUS_LAST			(1u << 8)
#define TX_CONTROL_INTERRUPT	(1u << 31)
#define TX_CONTROL_LAST			(1u << 30)
#define TX_CONTROL_FIRST		(1u << 29)
#define DESC_CONTROL_CHAIN		(1u << 24)

// PHY, IEEE 802.3 clause 22
#define MII_BMCR				0x00
#define BMCR_RESET				(1u << 15)
#define BMCR_AUTOEN				(1u << 12)
#define BMCR_STARTNEG			(1u << 9)
#define MII_BMSR				0x01
#define BMSR_ACOMP				(1u << 5)
#define BMSR_LINK				(1u << 2)
#define MII_PHYIDR1				0x02
#define MII_PHYIDR2				0x03
#define MII_ANAR				0x04
#define MII_ANLPAR				0x05
#define ANLPAR_ACK				(1u << 14)
#define ANAR_100_FD				(1u << 8)
#define ANAR_100_HD				(1u << 7)
#define ANAR_10_FD				(1u << 6)
#define ANAR_10_HD				(1u << 5)
#define ANAR_CSMA				(1u << 0)
#define MII_ANER				0x06
#define ANER_PARTNER_ANEG		(1u << 0)

// the built-in PHY; the firmware sets its address and id
#define GXL_PHY_ADDRESS			8
#define GXL_PHY_ID				0x01814400
#define GXL_PHY_ID_MASK			0xfffffff0
#define GXL_TSTCNTL				0x14
#define TSTCNTL_READ			(1u << 15)
#define TSTCNTL_WRITE			(1u << 14)
#define TSTCNTL_BANK(bank)		((bank) << 11)
#define TSTCNTL_TEST_MODE		(1u << 10)
#define TSTCNTL_READ_REG(reg)	((reg) << 5)
#define TSTCNTL_WRITE_REG(reg)	(reg)
#define GXL_TSTREAD1			0x15
#define GXL_TSTWRITE			0x17
#define GXL_BANK_WOL			1
#define WOL_LPI_STATUS			0x0c
#define LPI_STATUS_RSV12		(1u << 12)
#define GXL_BANK_BIST			3
#define BIST_PLL_CTRL			0x1b
#define BIST_PLL_DIV0			0x1c
#define BIST_PLL_DIV1			0x1d


struct dma_desc {
	uint32	status;
	uint32	control;
	uint32	buffer;
	uint32	next;
};

static const uint32 kDescCount = 128;
static const uint32 kRingSize = kDescCount * sizeof(dma_desc);
static const uint32 kBufferSize = 2048;
static const uint32 kRxLength = 1536;
	// what the controller may use of a buffer: the field has 11 bits
static const uint32 kMaxFrameSize = 1514;
static const uint32 kCrcSize = 4;


struct meson_dwmac_info {
	device_node*		node;

	area_id				registerArea;
	addr_t				registers;
	uint32				irq;
	bool				interruptInstalled;

	// The controller does not snoop the CPU caches: the rings and the packet
	// buffers are uncached, and frames are copied in and out.
	area_id				dmaArea;
	volatile dma_desc*	rxRing;
	volatile dma_desc*	txRing;
	uint8*				rxBuffers;
	uint8*				txBuffers;
	uint32				rxRingPhysical;
	uint32				txRingPhysical;

	ether_address_t		macAddress;

	mutex				rxLock;
	ConditionVariable	rxCondition;
	uint32				rxIndex;

	mutex				txLock;
	ConditionVariable	txCondition;
	uint32				txIndex;

	// The link thread is the only user of MDIO once it runs.
	thread_id			linkThread;
	volatile bool		stopLinkThread;
	volatile bool		linkUp;
	uint32				linkSpeed;		// in Mbit/s
	bool				fullDuplex;
	sem_id				linkStateSem;

	int32				open;
	bool				nonblocking;
	volatile bool		closed;
		// set by close(), so that blocked readers and writers return
};


static device_manager_info* sDeviceManager;
static net_buffer_module_info* sBufferModule;


static inline uint32
read32(meson_dwmac_info* info, uint32 offset)
{
	return *(vuint32*)(info->registers + offset);
}


static inline void
write32(meson_dwmac_info* info, uint32 offset, uint32 value)
{
	*(vuint32*)(info->registers + offset) = value;
}


// #pragma mark - DMA memory


static inline void
clean_invalidate_dcache(void* address, size_t size)
{
	uint64 ctr;
	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	size_t line = 4 << ((ctr >> 16) & 0xf);
	addr_t start = (addr_t)address & ~(line - 1);
	for (addr_t p = start; p < (addr_t)address + size; p += line)
		asm volatile("dc civac, %0" : : "r"(p) : "memory");
	asm volatile("dsb sy" : : : "memory");
}


static inline void
dma_write_barrier()
{
	asm volatile("dsb st" : : : "memory");
}


static inline void
dma_read_barrier()
{
	asm volatile("dsb ld" : : : "memory");
}


static void
give_rx_desc(meson_dwmac_info* info, uint32 index)
{
	info->rxRing[index].control = DESC_CONTROL_CHAIN | kRxLength;
	dma_write_barrier();
	info->rxRing[index].status = DESC_OWN;
	dma_write_barrier();
}


static status_t
alloc_dma_memory(meson_dwmac_info* info)
{
	const uint32 buffersSize = kDescCount * kBufferSize;
	const size_t size = 2 * buffersSize + ROUNDUP(2 * kRingSize, B_PAGE_SIZE);

	void* address;
	info->dmaArea = create_area("meson_dwmac dma", &address,
		B_ANY_KERNEL_ADDRESS, size, B_32_BIT_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (info->dmaArea < 0)
		return info->dmaArea;

	physical_entry entry;
	status_t status = get_memory_map(address, B_PAGE_SIZE, &entry, 1);
	if (status != B_OK)
		return status;

	memset(address, 0, size);
	clean_invalidate_dcache(address, size);
	status = vm_set_area_memory_type(info->dmaArea, entry.address,
		B_WRITE_COMBINING_MEMORY);
	if (status != B_OK)
		return status;

	uint32 rxPhysical = entry.address;
	uint32 txPhysical = rxPhysical + buffersSize;
	info->rxBuffers = (uint8*)address;
	info->txBuffers = info->rxBuffers + buffersSize;
	info->rxRing = (dma_desc*)(info->txBuffers + buffersSize);
	info->txRing = info->rxRing + kDescCount;
	info->rxRingPhysical = txPhysical + buffersSize;
	info->txRingPhysical = info->rxRingPhysical + kRingSize;

	for (uint32 i = 0; i < kDescCount; i++) {
		uint32 next = (i + 1) % kDescCount * sizeof(dma_desc);
		info->rxRing[i].buffer = rxPhysical + i * kBufferSize;
		info->rxRing[i].next = info->rxRingPhysical + next;
		info->txRing[i].buffer = txPhysical + i * kBufferSize;
		info->txRing[i].next = info->txRingPhysical + next;
		give_rx_desc(info, i);
	}
	return B_OK;
}


// #pragma mark - MDIO / PHY


static status_t
mdio_run(meson_dwmac_info* info, int reg, uint32 flags)
{
	write32(info, MAC_MII_ADDR, MII_ADDR_PHY(GXL_PHY_ADDRESS)
		| MII_ADDR_REG(reg) | MII_ADDR_CLK_DIV102 | flags | MII_ADDR_BUSY);
	for (int retry = 1000; retry > 0; retry--) {
		if ((read32(info, MAC_MII_ADDR) & MII_ADDR_BUSY) == 0)
			return B_OK;
		spin(10);
	}
	ERROR("MDIO timeout, register %d\n", reg);
	return B_TIMED_OUT;
}


/*!	Returns what a PHY that does not answer reads as when the access fails.
*/
static uint16
phy_read(meson_dwmac_info* info, int reg)
{
	if (mdio_run(info, reg, 0) != B_OK)
		return 0xffff;
	return read32(info, MAC_MII_DATA);
}


static void
phy_write(meson_dwmac_info* info, int reg, uint16 value)
{
	write32(info, MAC_MII_DATA, value);
	mdio_run(info, reg, MII_ADDR_WRITE);
}


static void
phy_open_banks(meson_dwmac_info* info)
{
	phy_write(info, GXL_TSTCNTL, 0);
	phy_write(info, GXL_TSTCNTL, TSTCNTL_TEST_MODE);
	phy_write(info, GXL_TSTCNTL, 0);
	phy_write(info, GXL_TSTCNTL, TSTCNTL_TEST_MODE);
}


static uint16
phy_read_bank(meson_dwmac_info* info, int bank, int reg)
{
	phy_open_banks(info);
	phy_write(info, GXL_TSTCNTL, TSTCNTL_READ | TSTCNTL_TEST_MODE
		| TSTCNTL_BANK(bank) | TSTCNTL_READ_REG(reg));
	uint16 value = phy_read(info, GXL_TSTREAD1);
	phy_write(info, GXL_TSTCNTL, 0);
	return value;
}


static void
phy_write_bank(meson_dwmac_info* info, int bank, int reg, uint16 value)
{
	phy_open_banks(info);
	phy_write(info, GXL_TSTWRITE, value);
	phy_write(info, GXL_TSTCNTL, TSTCNTL_WRITE | TSTCNTL_TEST_MODE
		| TSTCNTL_BANK(bank) | TSTCNTL_WRITE_REG(reg));
	phy_write(info, GXL_TSTCNTL, 0);
}


static status_t
phy_check(meson_dwmac_info* info)
{
	uint32 id = ((uint32)phy_read(info, MII_PHYIDR1) << 16)
		| phy_read(info, MII_PHYIDR2);
	INFO("PHY id %#" B_PRIx32 "\n", id);
	if ((id & GXL_PHY_ID_MASK) == GXL_PHY_ID)
		return B_OK;

	ERROR("the firmware did not turn on the built-in PHY\n");
	return B_NO_INIT;
}


static status_t
phy_init(meson_dwmac_info* info)
{
	phy_write(info, MII_BMCR, BMCR_RESET);
	int retry = 50;
	while ((phy_read(info, MII_BMCR) & BMCR_RESET) != 0) {
		if (--retry == 0) {
			ERROR("PHY reset did not complete\n");
			return B_TIMED_OUT;
		}
		snooze(10000);
	}

	// fractional PLL
	phy_write_bank(info, GXL_BANK_BIST, BIST_PLL_CTRL, 0x0005);
	phy_write_bank(info, GXL_BANK_BIST, BIST_PLL_DIV1, 0x029a);
	phy_write_bank(info, GXL_BANK_BIST, BIST_PLL_DIV0, 0xaaaa);

	phy_write(info, MII_ANAR, ANAR_100_FD | ANAR_100_HD | ANAR_10_FD
		| ANAR_10_HD | ANAR_CSMA);
	phy_write(info, MII_BMCR, BMCR_AUTOEN | BMCR_STARTNEG);
	return B_OK;
}


static void
update_link(meson_dwmac_info* info)
{
	// The link bit latches a loss until it is read. One read is enough: after
	// a short loss the link counts as down until the next round, which then
	// looks at the result of the new negotiation.
	uint16 bmsr = phy_read(info, MII_BMSR);
	bool up = bmsr != 0xffff && (bmsr & BMSR_LINK) != 0
		&& (bmsr & BMSR_ACOMP) != 0;
	if (up == info->linkUp)
		return;

	if (up) {
		// The PHY sometimes reports a finished negotiation with a wrong
		// partner ability; negotiating again helps (NetBSD's gxlphy.c).
		uint16 partner = phy_read(info, MII_ANLPAR);
		if ((phy_read_bank(info, GXL_BANK_WOL, WOL_LPI_STATUS)
				& LPI_STATUS_RSV12) == 0
			|| ((phy_read(info, MII_ANER) & ANER_PARTNER_ANEG) != 0
				&& (partner & ANLPAR_ACK) == 0)) {
			INFO("bad negotiation result %#x, trying again\n", partner);
			phy_write(info, MII_BMCR, BMCR_AUTOEN | BMCR_STARTNEG);
			return;
		}

		uint16 common = phy_read(info, MII_ANAR) & partner;
		info->linkSpeed
			= (common & (ANAR_100_FD | ANAR_100_HD)) != 0 ? 100 : 10;
		info->fullDuplex = (common & ANAR_100_FD) != 0
			|| ((common & ANAR_100_HD) == 0 && (common & ANAR_10_FD) != 0);

		write32(info, MAC_CONF, MAC_CONF_MII | MAC_CONF_DISABLE_RX_OWN
			| (info->linkSpeed == 100 ? MAC_CONF_100 : 0)
			| (info->fullDuplex ? MAC_CONF_FULL_DUPLEX : 0)
			| MAC_CONF_TX_ENABLE | MAC_CONF_RX_ENABLE);
		INFO("link up, %" B_PRIu32 " Mbit/s, %s duplex\n", info->linkSpeed,
			info->fullDuplex ? "full" : "half");
	} else
		INFO("link down\n");

	info->linkUp = up;
	info->txCondition.NotifyAll();
	if (info->linkStateSem >= 0)
		release_sem_etc(info->linkStateSem, 1, B_DO_NOT_RESCHEDULE);
}


static status_t
link_thread(void* data)
{
	meson_dwmac_info* info = (meson_dwmac_info*)data;
	int32 rounds = 0;
	while (!info->stopLinkThread) {
		update_link(info);
		if (++rounds == 30 && !info->linkUp) {
			// a hint in the syslog when no link comes after half a minute
			INFO("still no link: bmsr %#x, partner %#x, dma status %#" B_PRIx32
				"\n", phy_read(info, MII_BMSR), phy_read(info, MII_ANLPAR),
				read32(info, DMA_STATUS));
		}
		snooze(1000000);
	}
	return B_OK;
}


// #pragma mark - controller setup


/*!	Reading registers of a block without clock can hang the bus, so this comes
	before any access to the controller.
*/
static status_t
enable_clock_and_power()
{
	void* address;
	area_id area = map_physical_memory("meson hiu", HIU_BASE, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&address);
	if (area < 0)
		return area;

	vuint32* memoryPower = (vuint32*)((addr_t)address + HHI_MEM_PD_REG0);
	vuint32* gate = (vuint32*)((addr_t)address + HHI_GCLK_MPEG1);
	INFO("memory power down %#" B_PRIx32 ", clock gate %#" B_PRIx32 "\n",
		*memoryPower, *gate);
	*memoryPower &= ~MEM_PD_ETHERNET;
	*gate |= GCLK_MPEG1_ETHERNET;
	(void)*gate;
	snooze(100);

	delete_area(area);
	return B_OK;
}


static status_t
select_rmii(phys_addr_t address)
{
	void* base;
	area_id area = map_physical_memory("meson prg_ethernet",
		ROUNDDOWN(address, B_PAGE_SIZE), B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &base);
	if (area < 0)
		return area;

	// the value Amlogic's device tree has as "mc_val"
	*(vuint32*)((addr_t)base + address % B_PAGE_SIZE)
		= PRG_ETH0_CLKGEN_ENABLE | PRG_ETH0_RMII_CLK_INVERTED;

	delete_area(area);
	return B_OK;
}


static status_t
reset_controller(meson_dwmac_info* info)
{
	write32(info, DMA_BUS_MODE, BUS_MODE_RESET);
	for (int retry = 300; retry > 0; retry--) {
		snooze(1000);
		if ((read32(info, DMA_BUS_MODE) & BUS_MODE_RESET) == 0)
			return B_OK;
	}
	ERROR("reset did not complete\n");
	return B_TIMED_OUT;
}


static void
get_mac_address(meson_dwmac_info* info, fdt_device_module_info* fdt,
	fdt_device* device)
{
	uint8* mac = info->macAddress.ebyte;
	int length;
	const void* property = fdt->get_prop(device, "local-mac-address", &length);
	if (property != NULL && length == 6)
		memcpy(mac, property, 6);
	else {
		// U-Boot also writes it to the controller
		uint32 low = read32(info, MAC_ADDR0_LO);
		uint32 high = read32(info, MAC_ADDR0_HI);
		for (int i = 0; i < 6; i++)
			mac[i] = i < 4 ? low >> (8 * i) : high >> (8 * (i - 4));
	}

	static const uint8 kZero[6] = {};
	if ((mac[0] & 1) != 0 || memcmp(mac, kZero, 6) == 0) {
		// like dwmac: locally administered, the same after every boot
		static const uint8 kFallback[6] = { 0x02, 'S', '9', '0', '5', 'X' };
		memcpy(mac, kFallback, 6);
		INFO("no MAC address from the firmware, using a local one\n");
	}
	INFO("MAC address %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1],
		mac[2], mac[3], mac[4], mac[5]);
}


static void
start_controller(meson_dwmac_info* info)
{
	const uint8* mac = info->macAddress.ebyte;
	write32(info, MAC_ADDR0_HI, mac[5] << 8 | mac[4]);
	write32(info, MAC_ADDR0_LO, (uint32)mac[3] << 24 | mac[2] << 16
		| mac[1] << 8 | mac[0]);
	write32(info, MAC_FILTER, MAC_FILTER_ALL_MULTICAST);

	// The interrupts of the MAC and of its counters come on the same line, and
	// the DMA interrupt enable register does not cover them.
	write32(info, MAC_INT_MASK, MAC_INT_ALL);
	write32(info, MMC_RX_INT_MASK, 0xffffffff);
	write32(info, MMC_TX_INT_MASK, 0xffffffff);
	write32(info, MMC_IPC_INT_MASK, 0xffffffff);

	write32(info, DMA_BUS_MODE, BUS_MODE_4PBL | BUS_MODE_USP
		| BUS_MODE_RPBL(8) | BUS_MODE_PBL(8));
	write32(info, DMA_RX_ADDR, info->rxRingPhysical);
	write32(info, DMA_TX_ADDR, info->txRingPhysical);
	write32(info, DMA_STATUS, DMA_INT_ALL);
	write32(info, DMA_INT_ENABLE, DMA_INT_NORMAL | DMA_INT_ABNORMAL
		| DMA_INT_BUS_ERROR | DMA_INT_RX | DMA_INT_TX);
	write32(info, DMA_OP_MODE, OP_MODE_RX_STORE_FORWARD
		| OP_MODE_TX_STORE_FORWARD | OP_MODE_TX_START | OP_MODE_RX_START);
}


static int32
meson_dwmac_interrupt(void* data)
{
	meson_dwmac_info* info = (meson_dwmac_info*)data;

	uint32 status = read32(info, DMA_STATUS) & DMA_INT_ALL;
	if ((status & (DMA_INT_NORMAL | DMA_INT_ABNORMAL)) == 0)
		return B_UNHANDLED_INTERRUPT;
	write32(info, DMA_STATUS, status);

	if ((status & DMA_INT_RX) != 0)
		info->rxCondition.NotifyAll();
	if ((status & DMA_INT_TX) != 0)
		info->txCondition.NotifyAll();
	if ((status & DMA_INT_BUS_ERROR) != 0) {
		// shortcut: the controller has stopped and stays so, set it up again
		// here if this is ever seen
		ERROR("bus error, status %#" B_PRIx32 "\n", status);
	}

	return B_HANDLED_INTERRUPT;
}


// #pragma mark - data path


/*!	Waits for \a desc to come back from the controller. The lock is released
	meanwhile, so the caller has to look at the ring again after B_OK.
*/
static status_t
wait_for_desc(meson_dwmac_info* info, ConditionVariable& condition,
	MutexLocker& locker, volatile dma_desc* desc)
{
	if (info->closed)
		return B_FILE_ERROR;
	if (info->nonblocking)
		return B_WOULD_BLOCK;

	ConditionVariableEntry entry;
	condition.Add(&entry);
	locker.Unlock();

	// Look again after registering, to not miss an interrupt.
	status_t status = B_OK;
	if ((desc->status & DESC_OWN) != 0 && !info->closed) {
		status = entry.Wait(B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT, 100000);
		if (status == B_TIMED_OUT)
			status = B_OK;
	}

	locker.Lock();
	return status;
}


static status_t
meson_dwmac_receive(meson_dwmac_info* info, net_buffer** _buffer)
{
	MutexLocker locker(info->rxLock);

	while (true) {
		volatile dma_desc* desc = &info->rxRing[info->rxIndex];
		uint32 rxStatus = desc->status;
		if ((rxStatus & DESC_OWN) != 0) {
			status_t status = wait_for_desc(info, info->rxCondition, locker,
				desc);
			if (status != B_OK)
				return status;
			continue;
		}
		dma_read_barrier();

		const uint32 wanted = RX_STATUS_FIRST | RX_STATUS_LAST;
		uint32 length = RX_STATUS_LENGTH(rxStatus);
		bool valid = (rxStatus & (wanted | RX_STATUS_ERROR)) == wanted
			&& length >= ETHER_HEADER_LENGTH + kCrcSize && length <= kRxLength;

		net_buffer* buffer = NULL;
		if (valid) {
			buffer = sBufferModule->create(0);
			if (buffer != NULL && sBufferModule->append(buffer,
					info->rxBuffers + info->rxIndex * kBufferSize,
					length - kCrcSize) != B_OK) {
				sBufferModule->free(buffer);
				buffer = NULL;
			}
		} else
			TRACE("rx error, status %#" B_PRIx32 "\n", rxStatus);

		give_rx_desc(info, info->rxIndex);
		info->rxIndex = (info->rxIndex + 1) % kDescCount;
		// the controller stops at a descriptor that is not its own
		write32(info, DMA_RX_POLL, 1);

		if (!valid)
			continue;
		if (buffer == NULL)
			return B_NO_MEMORY;

		*_buffer = buffer;
		return B_OK;
	}
}


static status_t
meson_dwmac_send(meson_dwmac_info* info, net_buffer* buffer)
{
	size_t size = buffer->size;
	if (size > kMaxFrameSize)
		return B_BAD_VALUE;

	MutexLocker locker(info->txLock);

	volatile dma_desc* desc;
	while (true) {
		// without a link nothing would empty the ring
		if (!info->linkUp)
			return ENETDOWN;

		desc = &info->txRing[info->txIndex];
		if ((desc->status & DESC_OWN) == 0)
			break;

		status_t status = wait_for_desc(info, info->txCondition, locker, desc);
		if (status != B_OK)
			return status;
	}

	if (sBufferModule->read(buffer, 0,
			info->txBuffers + info->txIndex * kBufferSize, size) != B_OK) {
		return B_BAD_DATA;
	}

	// the controller pads short frames and adds the CRC
	desc->control = TX_CONTROL_INTERRUPT | TX_CONTROL_LAST | TX_CONTROL_FIRST
		| DESC_CONTROL_CHAIN | size;
	dma_write_barrier();
	desc->status = DESC_OWN;
	dma_write_barrier();
	write32(info, DMA_TX_POLL, 1);

	info->txIndex = (info->txIndex + 1) % kDescCount;

	locker.Unlock();
	sBufferModule->free(buffer);
	return B_OK;
}


// #pragma mark - device hooks


static status_t
meson_dwmac_init_device(void* _info, void** _cookie)
{
	*_cookie = _info;
	return B_OK;
}


static void
meson_dwmac_uninit_device(void* _cookie)
{
}


static status_t
meson_dwmac_open(void* _info, const char* path, int openMode, void** _cookie)
{
	meson_dwmac_info* info = (meson_dwmac_info*)_info;
	if (atomic_test_and_set(&info->open, 1, 0) != 0)
		return B_BUSY;
	info->closed = false;
	info->nonblocking = (openMode & O_NONBLOCK) != 0;

	*_cookie = info;
	return B_OK;
}


static status_t
meson_dwmac_close(void* cookie)
{
	meson_dwmac_info* info = (meson_dwmac_info*)cookie;

	info->closed = true;
	info->rxCondition.NotifyAll();
	info->txCondition.NotifyAll();
	return B_OK;
}


static status_t
meson_dwmac_free(void* cookie)
{
	meson_dwmac_info* info = (meson_dwmac_info*)cookie;
	atomic_set(&info->open, 0);
	return B_OK;
}


static status_t
meson_dwmac_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	meson_dwmac_info* info = (meson_dwmac_info*)cookie;

	switch (op) {
		case ETHER_GETADDR:
			if (length != sizeof(info->macAddress))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &info->macAddress,
				sizeof(info->macAddress));

		case ETHER_INIT:
			return B_OK;

		case ETHER_GETFRAMESIZE:
			if (length != sizeof(kMaxFrameSize))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &kMaxFrameSize, sizeof(kMaxFrameSize));

		case ETHER_SETPROMISC:
		{
			if (IS_USER_ADDRESS(buffer) && geteuid() != 0)
				return B_NOT_ALLOWED;
			int32 value;
			if (length != sizeof(value))
				return B_BAD_VALUE;
			if (user_memcpy(&value, buffer, sizeof(value)) != B_OK)
				return B_BAD_ADDRESS;
			write32(info, MAC_FILTER, MAC_FILTER_ALL_MULTICAST
				| (value != 0 ? MAC_FILTER_PROMISCUOUS : 0));
			return B_OK;
		}

		case ETHER_NONBLOCK:
		{
			if (IS_USER_ADDRESS(buffer) && geteuid() != 0)
				return B_NOT_ALLOWED;
			int32 value;
			if (length != sizeof(value))
				return B_BAD_VALUE;
			if (user_memcpy(&value, buffer, sizeof(value)) != B_OK)
				return B_BAD_ADDRESS;
			info->nonblocking = value != 0;
			return B_OK;
		}

		case ETHER_ADDMULTI:
		case ETHER_REMMULTI:
			// all multicast frames are passed
			return B_OK;

		case ETHER_SET_LINK_STATE_SEM:
			// only for the network stack: the driver releases the semaphore
			if (!IS_KERNEL_ADDRESS(buffer))
				return B_NOT_ALLOWED;
			if (length != sizeof(sem_id))
				return B_BAD_VALUE;
			info->linkStateSem = *(sem_id*)buffer;
			return B_OK;

		case ETHER_GET_LINK_STATE:
		{
			ether_link_state_t state = {};
			if (length != sizeof(state))
				return B_BAD_VALUE;
			state.media = IFM_ETHER;
			if (info->linkUp) {
				state.media |= IFM_ACTIVE
					| (info->fullDuplex ? IFM_FULL_DUPLEX : IFM_HALF_DUPLEX)
					| (info->linkSpeed == 100 ? IFM_100_TX : IFM_10_T);
				state.speed = (uint64)info->linkSpeed * 1000000;
				state.quality = 1000;
			}
			return user_memcpy(buffer, &state, sizeof(state));
		}

		case ETHER_SEND_NET_BUFFER:
			if (buffer == NULL || length == 0)
				return B_BAD_DATA;
			if (!IS_KERNEL_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return meson_dwmac_send(info, (net_buffer*)buffer);

		case ETHER_RECEIVE_NET_BUFFER:
			if (buffer == NULL || length == 0)
				return B_BAD_DATA;
			if (!IS_KERNEL_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return meson_dwmac_receive(info, (net_buffer**)buffer);
	}

	return B_DEV_INVALID_IOCTL;
}


// #pragma mark - driver module


static float
meson_dwmac_supports_device(device_node* parent)
{
	const char* bus;
	const char* compatible;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0
		|| sDeviceManager->get_attr_string(parent, "fdt/compatible",
			&compatible, false) != B_OK
		|| strcmp(compatible, "amlogic,meson-gxbb-dwmac") != 0) {
		return 0.0f;
	}

	fdt_device_module_info* fdt;
	fdt_device* device;
	if (sDeviceManager->get_driver(parent, (driver_module_info**)&fdt,
			(void**)&device) != B_OK) {
		return 0.0f;
	}
	int length;
	const char* status = (const char*)fdt->get_prop(device, "status", &length);
	if (status != NULL && strcmp(status, "okay") != 0)
		return 0.0f;

	const char* mode = (const char*)fdt->get_prop(device, "phy-mode", &length);
	if (mode == NULL || strcmp(mode, "rmii") != 0) {
		INFO("phy-mode \"%s\" is not supported\n", mode != NULL ? mode : "");
		return 0.0f;
	}
	return 0.8f;
}


static status_t
meson_dwmac_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Amlogic S905X Ethernet" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, MESON_DWMAC_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static void
meson_dwmac_uninit_driver(void* _cookie)
{
	meson_dwmac_info* info = (meson_dwmac_info*)_cookie;

	if (info->linkThread >= 0) {
		info->stopLinkThread = true;
		wait_for_thread(info->linkThread, NULL);
	}
	if (info->interruptInstalled) {
		// ends all DMA and disables the interrupts
		reset_controller(info);
		remove_io_interrupt_handler(info->irq, meson_dwmac_interrupt, info);
	}
	if (info->dmaArea >= 0)
		delete_area(info->dmaArea);
	if (info->registerArea >= 0)
		delete_area(info->registerArea);
	mutex_destroy(&info->rxLock);
	mutex_destroy(&info->txLock);
	delete info;
}


static status_t
setup_device(meson_dwmac_info* info, fdt_device_module_info* fdt,
	fdt_device* device)
{
	uint64 address, length, glueAddress, glueLength, irq;
	if (!fdt->get_reg(device, 0, &address, &length)
		|| !fdt->get_reg(device, 1, &glueAddress, &glueLength)
		|| !fdt->get_interrupt(device, 0, NULL, &irq)
		|| length < DMA_HW_FEATURES + 4) {
		ERROR("registers or interrupt missing in the device tree\n");
		return B_BAD_DATA;
	}
	info->irq = irq;
	INFO("registers at %#" B_PRIx64 ", irq %" B_PRIu32 "\n", address,
		info->irq);

	status_t status = enable_clock_and_power();
	if (status == B_OK)
		status = select_rmii(glueAddress);
	if (status != B_OK)
		return status;

	info->registerArea = map_physical_memory("meson_dwmac registers", address,
		ROUNDUP(length, B_PAGE_SIZE), B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&info->registers);
	if (info->registerArea < 0)
		return info->registerArea;

	uint32 features = read32(info, DMA_HW_FEATURES);
	INFO("version %#" B_PRIx32 ", features %#" B_PRIx32 "\n",
		read32(info, MAC_VERSION), features);
	if ((features & HW_FEATURE_ENHANCED_DESC) != 0) {
		ERROR("enhanced descriptors are not supported\n");
		return B_NOT_SUPPORTED;
	}

	// before the reset, which clears the address registers
	get_mac_address(info, fdt, device);
	status = phy_check(info);
	if (status == B_OK)
		status = reset_controller(info);
	if (status == B_OK)
		status = phy_init(info);
	if (status == B_OK)
		status = alloc_dma_memory(info);
	if (status == B_OK) {
		status = install_io_interrupt_handler(info->irq, meson_dwmac_interrupt,
			info, 0);
	}
	if (status != B_OK)
		return status;
	info->interruptInstalled = true;

	info->linkThread = spawn_kernel_thread(link_thread, "meson_dwmac link",
		B_LOW_PRIORITY, info);
	if (info->linkThread < 0)
		return info->linkThread;

	start_controller(info);
	resume_thread(info->linkThread);
	return B_OK;
}


static status_t
meson_dwmac_init_driver(device_node* node, void** _cookie)
{
	meson_dwmac_info* info = new(std::nothrow) meson_dwmac_info();
	if (info == NULL)
		return B_NO_MEMORY;
	info->node = node;
	info->registerArea = -1;
	info->dmaArea = -1;
	info->linkThread = -1;
	info->linkStateSem = -1;
	mutex_init(&info->rxLock, "meson_dwmac rx");
	mutex_init(&info->txLock, "meson_dwmac tx");
	info->rxCondition.Init(info, "meson_dwmac rx");
	info->txCondition.Init(info, "meson_dwmac tx");

	fdt_device_module_info* fdt;
	fdt_device* device;
	device_node* parent = sDeviceManager->get_parent_node(node);
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&fdt, (void**)&device);
	if (status == B_OK)
		status = setup_device(info, fdt, device);
	sDeviceManager->put_node(parent);

	if (status != B_OK) {
		ERROR("setup failed: %s\n", strerror(status));
		meson_dwmac_uninit_driver(info);
		return status;
	}

	*_cookie = info;
	return B_OK;
}


static status_t
meson_dwmac_register_child_devices(void* _cookie)
{
	meson_dwmac_info* info = (meson_dwmac_info*)_cookie;

	int32 id = sDeviceManager->create_id(MESON_DWMAC_DEVICE_ID_GENERATOR);
	if (id < 0)
		return id;

	char name[64];
	snprintf(name, sizeof(name), "net/meson_dwmac/%" B_PRId32, id);

	status_t status = sDeviceManager->publish_device(info->node, name,
		MESON_DWMAC_DEVICE_MODULE_NAME);
	if (status != B_OK)
		sDeviceManager->free_id(MESON_DWMAC_DEVICE_ID_GENERATOR, id);
	return status;
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ NET_BUFFER_MODULE_NAME, (module_info**)&sBufferModule },
	{}
};


static device_module_info sMesonDwmacDevice = {
	{
		MESON_DWMAC_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	meson_dwmac_init_device,
	meson_dwmac_uninit_device,
	NULL,	// remove

	meson_dwmac_open,
	meson_dwmac_close,
	meson_dwmac_free,
	NULL,	// read
	NULL,	// write
	NULL,	// io
	meson_dwmac_ioctl,

	NULL,	// select
	NULL,	// deselect
};


static driver_module_info sMesonDwmacDriver = {
	{
		MESON_DWMAC_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	meson_dwmac_supports_device,
	meson_dwmac_register_device,
	meson_dwmac_init_driver,
	meson_dwmac_uninit_driver,
	meson_dwmac_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


module_info* modules[] = {
	(module_info*)&sMesonDwmacDriver,
	(module_info*)&sMesonDwmacDevice,
	NULL
};
