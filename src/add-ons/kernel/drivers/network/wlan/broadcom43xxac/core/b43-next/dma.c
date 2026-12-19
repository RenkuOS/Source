// SPDX-License-Identifier: GPL-2.0-or-later
/*

  Broadcom B43 wireless driver

  DMA ringbuffer and descriptor allocation/management

  Copyright (c) 2005, 2006 Michael Buesch <m@bues.ch>
  Copyright (c) 2026 Alessio Ferri <alessio.ferri.3012@gmail.com>
  Copyright (c) 2026 Andreas Wendleder <andreas.wendleder@proton.me>
  Copyright (c) 2026 Erik Conijn <egc112@msn.com>
  Copyright (c) 2026 Ville Takio <ville+git@takio.fi>

  Some code in this file is derived from the b44.c driver
  Copyright (C) 2002 David S. Miller
  Copyright (C) Pekka Pietikainen


*/

#include "b43.h"
#include "dma.h"
#include "main.h"
#include "debugfs.h"
#include "xmit.h"

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <net/page_pool/helpers.h>
#include <linux/pci.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/skbuff.h>
#include <linux/etherdevice.h>
#include <linux/slab.h>
#include <asm/div64.h>

/* The engine stops within the 10 ms the vendor driver allows it. */
#define B43_DMA_RESET_POLL_US		100
#define B43_DMA_RESET_TIMEOUT_US	(10 * USEC_PER_MSEC)

/*
 * The fewest TX slots a frame takes: its TX header and one buffer. A header
 * slot is always followed by a buffer slot, so slot / TX_SLOTS_MIN gives
 * each header on the ring an entry of its own in txhdr_cache.
 */
#define TX_SLOTS_MIN		2
/* The most: the header and B43_TX_MAX_FRAGS buffers. */
#define TX_SLOTS_MAX		(1 + B43_TX_MAX_FRAGS)
/* The most bytes a TX descriptor carries: fill_descriptor() masks the rest. */
#define TX_BUF_MAX		min_t(unsigned int, B43_DMA32_DCTL_BYTECNT, \
				      B43_DMA64_DCTL1_BYTECNT)

static u32 b43_dma_address(struct b43_dma *dma, dma_addr_t dmaaddr,
			   enum b43_addrtype addrtype)
{
	u32 addr;

	switch (addrtype) {
	case B43_DMA_ADDR_LOW:
		addr = lower_32_bits(dmaaddr);
		if (dma->translation_in_low) {
			addr &= ~SSBN_DMA_TRANSLATION_MASK;
			addr |= dma->translation;
		}
		break;
	case B43_DMA_ADDR_HIGH:
		addr = upper_32_bits(dmaaddr);
		if (!dma->translation_in_low) {
			addr &= ~SSBN_DMA_TRANSLATION_MASK;
			addr |= dma->translation;
		}
		break;
	case B43_DMA_ADDR_EXT:
		if (dma->translation_in_low)
			addr = lower_32_bits(dmaaddr);
		else
			addr = upper_32_bits(dmaaddr);
		addr = FIELD_GET(SSBN_DMA_TRANSLATION_MASK, addr);
		break;
	}

	return addr;
}

/* 32bit DMA ops. */
static
struct b43_dmadesc_generic *op32_idx2desc(struct b43_dmaring *ring,
					  int slot,
					  struct b43_dmadesc_meta **meta)
{
	struct b43_dmadesc32 *desc;

	*meta = &(ring->meta[slot]);
	desc = ring->descbase;
	desc = &(desc[slot]);

	return (struct b43_dmadesc_generic *)desc;
}

static void op32_fill_descriptor(struct b43_dmaring *ring,
				 struct b43_dmadesc_generic *desc,
				 dma_addr_t dmaaddr, u16 bufsize,
				 int start, int end, int irq)
{
	struct b43_dmadesc32 *descbase = ring->descbase;
	int slot;
	u32 ctl;
	u32 addr;
	u32 addrext;

	slot = (int)(&(desc->dma32) - descbase);
	B43_WARN_ON(!(slot >= 0 && slot < ring->nr_slots));

	addr = b43_dma_address(&ring->dev->dma, dmaaddr, B43_DMA_ADDR_LOW);
	addrext = b43_dma_address(&ring->dev->dma, dmaaddr, B43_DMA_ADDR_EXT);

	ctl = bufsize & B43_DMA32_DCTL_BYTECNT;
	if (slot == ring->nr_slots - 1)
		ctl |= B43_DMA32_DCTL_DTABLEEND;
	if (start)
		ctl |= B43_DMA32_DCTL_FRAMESTART;
	if (end)
		ctl |= B43_DMA32_DCTL_FRAMEEND;
	if (irq)
		ctl |= B43_DMA32_DCTL_IRQ;
	ctl |= FIELD_PREP(B43_DMA32_DCTL_ADDREXT_MASK, addrext);

	desc->dma32.control = cpu_to_le32(ctl);
	desc->dma32.address = cpu_to_le32(addr);
}

static void op32_poke_tx(struct b43_dmaring *ring, int slot)
{
	b43_dma_write(ring, B43_DMA32_TXINDEX,
		      (u32) (slot * sizeof(struct b43_dmadesc32)));
}

static void op32_tx_suspend(struct b43_dmaring *ring)
{
	b43_dma_write(ring, B43_DMA32_TXCTL, b43_dma_read(ring, B43_DMA32_TXCTL)
		      | B43_DMA32_TXSUSPEND);
}

static void op32_tx_resume(struct b43_dmaring *ring)
{
	b43_dma_write(ring, B43_DMA32_TXCTL, b43_dma_read(ring, B43_DMA32_TXCTL)
		      & ~B43_DMA32_TXSUSPEND);
}

static int op32_get_current_rxslot(struct b43_dmaring *ring)
{
	u32 val;

	val = b43_dma_read(ring, B43_DMA32_RXSTATUS);
	val &= B43_DMA32_RXDPTR;

	return (val / sizeof(struct b43_dmadesc32));
}

static void op32_set_current_rxslot(struct b43_dmaring *ring, int slot)
{
	b43_dma_write(ring, B43_DMA32_RXINDEX,
		      (u32) (slot * sizeof(struct b43_dmadesc32)));
}

static const struct b43_dma_ops dma32_ops = {
	.idx2desc = op32_idx2desc,
	.fill_descriptor = op32_fill_descriptor,
	.poke_tx = op32_poke_tx,
	.tx_suspend = op32_tx_suspend,
	.tx_resume = op32_tx_resume,
	.get_current_rxslot = op32_get_current_rxslot,
	.set_current_rxslot = op32_set_current_rxslot,
};

/* 64bit DMA ops. */
static
struct b43_dmadesc_generic *op64_idx2desc(struct b43_dmaring *ring,
					  int slot,
					  struct b43_dmadesc_meta **meta)
{
	struct b43_dmadesc64 *desc;

	*meta = &(ring->meta[slot]);
	desc = ring->descbase;
	desc = &(desc[slot]);

	return (struct b43_dmadesc_generic *)desc;
}

static void op64_fill_descriptor(struct b43_dmaring *ring,
				 struct b43_dmadesc_generic *desc,
				 dma_addr_t dmaaddr, u16 bufsize,
				 int start, int end, int irq)
{
	struct b43_dmadesc64 *descbase = ring->descbase;
	int slot;
	u32 ctl0 = 0, ctl1 = 0;
	u32 addrlo, addrhi;
	u32 addrext;

	slot = (int)(&(desc->dma64) - descbase);
	B43_WARN_ON(!(slot >= 0 && slot < ring->nr_slots));

	addrlo = b43_dma_address(&ring->dev->dma, dmaaddr, B43_DMA_ADDR_LOW);
	addrhi = b43_dma_address(&ring->dev->dma, dmaaddr, B43_DMA_ADDR_HIGH);
	addrext = b43_dma_address(&ring->dev->dma, dmaaddr, B43_DMA_ADDR_EXT);

	if (slot == ring->nr_slots - 1)
		ctl0 |= B43_DMA64_DCTL0_DTABLEEND;
	if (start)
		ctl0 |= B43_DMA64_DCTL0_FRAMESTART;
	if (end)
		ctl0 |= B43_DMA64_DCTL0_FRAMEEND;
	if (irq)
		ctl0 |= B43_DMA64_DCTL0_IRQ;
	ctl1 |= bufsize & B43_DMA64_DCTL1_BYTECNT;
	ctl1 |= FIELD_PREP(B43_DMA64_DCTL1_ADDREXT_MASK, addrext);

	desc->dma64.control0 = cpu_to_le32(ctl0);
	desc->dma64.control1 = cpu_to_le32(ctl1);
	desc->dma64.address_low = cpu_to_le32(addrlo);
	desc->dma64.address_high = cpu_to_le32(addrhi);
}

/*
 * The DMA64 index registers hold the low word of a descriptor's address on an
 * engine that takes unaligned rings, the offset inside the aligned ring on the
 * others; index_base is the ring address or zero accordingly.
 */
static u32 op64_slot_index(struct b43_dmaring *ring, int slot)
{
	return ring->index_base + (u32)(slot * sizeof(struct b43_dmadesc64));
}

static void op64_poke_tx(struct b43_dmaring *ring, int slot)
{
	b43_dma_write(ring, B43_DMA64_TXINDEX, op64_slot_index(ring, slot));
}

static void op64_tx_suspend(struct b43_dmaring *ring)
{
	b43_dma_write(ring, B43_DMA64_TXCTL, b43_dma_read(ring, B43_DMA64_TXCTL)
		      | B43_DMA64_TXSUSPEND);
}

static void op64_tx_resume(struct b43_dmaring *ring)
{
	b43_dma_write(ring, B43_DMA64_TXCTL, b43_dma_read(ring, B43_DMA64_TXCTL)
		      & ~B43_DMA64_TXSUSPEND);
}

static int op64_get_current_rxslot(struct b43_dmaring *ring)
{
	u32 val;

	val = b43_dma_read(ring, B43_DMA64_RXSTATUS);
	val = (val - ring->index_base) & B43_DMA64_RXSTATDPTR;

	return (val / sizeof(struct b43_dmadesc64));
}

static void op64_set_current_rxslot(struct b43_dmaring *ring, int slot)
{
	b43_dma_write(ring, B43_DMA64_RXINDEX, op64_slot_index(ring, slot));
}

static const struct b43_dma_ops dma64_ops = {
	.idx2desc = op64_idx2desc,
	.fill_descriptor = op64_fill_descriptor,
	.poke_tx = op64_poke_tx,
	.tx_suspend = op64_tx_suspend,
	.tx_resume = op64_tx_resume,
	.get_current_rxslot = op64_get_current_rxslot,
	.set_current_rxslot = op64_set_current_rxslot,
};

static inline int free_slots(struct b43_dmaring *ring)
{
	return (ring->nr_slots - ring->used_slots);
}

static inline int next_slot(struct b43_dmaring *ring, int slot)
{
	B43_WARN_ON(!(slot >= -1 && slot <= ring->nr_slots - 1));
	if (slot == ring->nr_slots - 1)
		return 0;
	return slot + 1;
}

static inline int prev_slot(struct b43_dmaring *ring, int slot)
{
	B43_WARN_ON(!(slot >= 0 && slot <= ring->nr_slots - 1));
	if (slot == 0)
		return ring->nr_slots - 1;
	return slot - 1;
}

/*
 * The RX engine fills descriptors from its current one up to the one in
 * RXINDEX, which it does not use, and stops when the two meet. It gets every
 * buffer but the one before @slot, the next one the driver reads: a full
 * ring then stops one short of the driver instead of looking empty.
 */
static void b43_dma_rx_give(struct b43_dmaring *ring, int slot)
{
	ring->ops->set_current_rxslot(ring, prev_slot(ring, slot));
}

#ifdef CONFIG_B43_NEXT_DEBUG
static void update_max_used_slots(struct b43_dmaring *ring,
				  int current_used_slots)
{
	if (current_used_slots <= ring->max_used_slots)
		return;
	ring->max_used_slots = current_used_slots;
	if (b43_debug(ring->dev, B43_DBG_DMAVERBOSE)) {
		b43dbg(ring->dev->wl,
		       "max_used_slots increased to %d on %s ring %d\n",
		       ring->max_used_slots,
		       ring->tx ? "TX" : "RX", ring->index);
	}
}
#else
static inline
    void update_max_used_slots(struct b43_dmaring *ring, int current_used_slots)
{
}
#endif /* DEBUG */

/* Request a slot for usage. */
static inline int request_slot(struct b43_dmaring *ring)
{
	int slot;

	B43_WARN_ON(!ring->tx);
	B43_WARN_ON(ring->stopped);
	B43_WARN_ON(free_slots(ring) == 0);

	slot = next_slot(ring, ring->current_slot);
	ring->current_slot = slot;
	ring->used_slots++;

	update_max_used_slots(ring, ring->used_slots);

	return slot;
}

static u16 b43_dmacontroller_base(enum b43_dmatype type, int controller_idx)
{
	static const u16 map64[] = {
		B43_MMIO_DMA64_BASE0,
		B43_MMIO_DMA64_BASE1,
		B43_MMIO_DMA64_BASE2,
		B43_MMIO_DMA64_BASE3,
		B43_MMIO_DMA64_BASE4,
		B43_MMIO_DMA64_BASE5,
	};
	static const u16 map32[] = {
		B43_MMIO_DMA32_BASE0,
		B43_MMIO_DMA32_BASE1,
		B43_MMIO_DMA32_BASE2,
		B43_MMIO_DMA32_BASE3,
		B43_MMIO_DMA32_BASE4,
		B43_MMIO_DMA32_BASE5,
	};

	if (type == B43_DMA_64BIT) {
		B43_WARN_ON(!(controller_idx >= 0 &&
			      controller_idx < ARRAY_SIZE(map64)));
		return map64[controller_idx];
	}
	B43_WARN_ON(!(controller_idx >= 0 &&
		      controller_idx < ARRAY_SIZE(map32)));
	return map32[controller_idx];
}

static inline
    dma_addr_t map_descbuffer(struct b43_dmaring *ring,
			      unsigned char *buf, size_t len, int tx)
{
	dma_addr_t dmaaddr;

	if (tx) {
		dmaaddr = dma_map_single(ring->dev->dev->dma_dev,
					 buf, len, DMA_TO_DEVICE);
	} else {
		dmaaddr = dma_map_single(ring->dev->dev->dma_dev,
					 buf, len, DMA_FROM_DEVICE);
	}

	return dmaaddr;
}

static inline
    void unmap_descbuffer_attrs(struct b43_dmaring *ring, dma_addr_t addr,
				size_t len, int tx, unsigned long attrs)
{
	dma_unmap_single_attrs(ring->dev->dev->dma_dev, addr, len,
			       tx ? DMA_TO_DEVICE : DMA_FROM_DEVICE, attrs);
}

static inline
    void unmap_descbuffer(struct b43_dmaring *ring,
			  dma_addr_t addr, size_t len, int tx)
{
	unmap_descbuffer_attrs(ring, addr, len, tx, 0);
}

static inline
    void sync_descbuffer_for_cpu(struct b43_dmaring *ring,
				 dma_addr_t addr, size_t len)
{
	B43_WARN_ON(ring->tx);
	dma_sync_single_for_cpu(ring->dev->dev->dma_dev,
				    addr, len, DMA_FROM_DEVICE);
}

static inline
    void sync_descbuffer_for_device(struct b43_dmaring *ring,
				    dma_addr_t addr, size_t len)
{
	B43_WARN_ON(ring->tx);
	dma_sync_single_for_device(ring->dev->dev->dma_dev,
				   addr, len, DMA_FROM_DEVICE);
}

/*
 * Where the device's streaming buffers need syncs, as the BCM4331 behind the
 * BCM4708's PCIe, which is not DMA coherent, every map and sync is cache
 * maintenance, and a map for the device of a buffer the CPU just wrote must
 * write it back first: the RX poison of b43_poison_rx_buffer() was
 * invalidated with the cache before it reached memory. There the TX headers
 * and the RX buffers come from dma_alloc_coherent(), which is uncached on
 * such a device, allocated once per ring: the CPU's writes reach memory as
 * they are made, the device's are read without a sync, and a received frame
 * is copied out of its slot into a new skb.
 */
static bool b43_dma_noncoherent(struct b43_wldev *dev)
{
	return dev->dma.need_sync;
}

/* Whether a streaming mapping of this device needs syncs (dma_need_sync()) */
static bool b43_dma_probe_need_sync(struct b43_wldev *dev)
{
	struct device *dma_dev = dev->dev->dma_dev;
	dma_addr_t addr;
	bool need;
	u8 *buf;

	buf = kmalloc(dma_get_cache_alignment(), GFP_KERNEL);
	if (!buf)
		return true;
	addr = dma_map_single(dma_dev, buf, dma_get_cache_alignment(),
			      DMA_TO_DEVICE);
	if (dma_mapping_error(dma_dev, addr)) {
		kfree(buf);
		return true;
	}
	need = dma_need_sync(dma_dev, addr);
	dma_unmap_single(dma_dev, addr, dma_get_cache_alignment(),
			 DMA_TO_DEVICE);
	kfree(buf);
	return need;
}

/* The uncached RX buffers come in 16 KiB chunks, an order-2 allocation each */
#define B43_RX_CHUNK		(16 * 1024)

static u8 *b43_rx_slot_buf(struct b43_dmaring *ring, int slot)
{
	return ring->rx_coh[slot / ring->rx_per_chunk] +
	       slot % ring->rx_per_chunk * ring->rx_stride;
}

static dma_addr_t b43_rx_slot_dma(struct b43_dmaring *ring, int slot)
{
	return ring->rx_coh_dma[slot / ring->rx_per_chunk] +
	       slot % ring->rx_per_chunk * ring->rx_stride;
}

static bool b43_txhdr_is_coherent(struct b43_dmaring *ring, dma_addr_t addr)
{
	return ring->txhdr_dma && addr >= ring->txhdr_dma &&
	       addr < ring->txhdr_dma + ring->nr_slots / TX_SLOTS_MIN *
					   b43_txhdr_size(ring->dev);
}

/* A TX descriptor's buffer, unless it is a header in uncached memory */
static void unmap_tx_descbuffer(struct b43_dmaring *ring,
				struct b43_dmadesc_meta *meta)
{
	if (meta->len && !b43_txhdr_is_coherent(ring, meta->dmaaddr))
		unmap_descbuffer(ring, meta->dmaaddr, meta->len, 1);
	meta->len = 0;
}

static inline
    void free_descriptor_buffer(struct b43_dmaring *ring,
				struct b43_dmadesc_meta *meta)
{
	if (meta->skb) {
		if (ring->tx)
			ieee80211_free_txskb(ring->dev->wl->hw, meta->skb);
		else
			dev_kfree_skb_any(meta->skb);
		meta->skb = NULL;
	}
}

/*
 * Descriptor-ring memory size (and, via dma_alloc_coherent()'s power-of-two
 * alignment, its alignment): 4K for 30/32-bit DMA, 8K for 64-bit DMA. The 8K
 * alignment matters because of a hardware bug where bit 0x00001000 of the DMA
 * address leaks into B43_DMA64_RXSTATUS.
 */
static unsigned int b43_dma_ringmemsize(struct b43_dmaring *ring)
{
	return (ring->type == B43_DMA_64BIT) ?
		B43_DMA64_RINGMEMSIZE : B43_DMA32_RINGMEMSIZE;
}

static int alloc_ringmemory(struct b43_dmaring *ring)
{
	unsigned int ring_mem_size = b43_dma_ringmemsize(ring);

	ring->descbase = dma_alloc_coherent(ring->dev->dev->dma_dev,
					    ring_mem_size, &(ring->dmabase),
					    GFP_KERNEL);
	if (!ring->descbase)
		return -ENOMEM;

	return 0;
}

static void free_ringmemory(struct b43_dmaring *ring)
{
	unsigned int ring_mem_size = b43_dma_ringmemsize(ring);

	dma_free_coherent(ring->dev->dev->dma_dev, ring_mem_size,
			  ring->descbase, ring->dmabase);
}

static bool b43_dma_rx_disabled(u32 value, enum b43_dmatype type)
{
	if (type == B43_DMA_64BIT)
		return (value & B43_DMA64_RXSTAT) == B43_DMA64_RXSTAT_DISABLED;
	return (value & B43_DMA32_RXSTATE) == B43_DMA32_RXSTAT_DISABLED;
}

static bool b43_dma_tx_disabled(u32 value, enum b43_dmatype type)
{
	if (type == B43_DMA_64BIT)
		return (value & B43_DMA64_TXSTAT) == B43_DMA64_TXSTAT_DISABLED;
	return (value & B43_DMA32_TXSTATE) == B43_DMA32_TXSTAT_DISABLED;
}

static bool b43_dma_tx_quiesced(u32 value, enum b43_dmatype type)
{
	if (type == B43_DMA_64BIT) {
		value &= B43_DMA64_TXSTAT;
		return value == B43_DMA64_TXSTAT_DISABLED ||
		       value == B43_DMA64_TXSTAT_IDLEWAIT ||
		       value == B43_DMA64_TXSTAT_STOPPED;
	}
	value &= B43_DMA32_TXSTATE;
	return value == B43_DMA32_TXSTAT_DISABLED ||
	       value == B43_DMA32_TXSTAT_IDLEWAIT ||
	       value == B43_DMA32_TXSTAT_STOPPED;
}

/* Reset the RX DMA channel */
static int b43_dmacontroller_rx_reset(struct b43_wldev *dev, u16 mmio_base,
				      enum b43_dmatype type)
{
	u16 ctl = type == B43_DMA_64BIT ? B43_DMA64_RXCTL : B43_DMA32_RXCTL;
	u16 stat = type == B43_DMA_64BIT ? B43_DMA64_RXSTATUS :
					   B43_DMA32_RXSTATUS;
	u32 value;

	might_sleep();

	b43_write32(dev, mmio_base + ctl, 0);
	if (read_poll_timeout(b43_read32, value,
			      b43_dma_rx_disabled(value, type),
			      B43_DMA_RESET_POLL_US, B43_DMA_RESET_TIMEOUT_US,
			      false, dev, mmio_base + stat)) {
		b43err(dev->wl, "DMA RX reset timed out\n");
		return -ENODEV;
	}

	return 0;
}

/* Reset the TX DMA channel */
static int b43_dmacontroller_tx_reset(struct b43_wldev *dev, u16 mmio_base,
				      enum b43_dmatype type)
{
	u16 ctl = type == B43_DMA_64BIT ? B43_DMA64_TXCTL : B43_DMA32_TXCTL;
	u16 stat = type == B43_DMA_64BIT ? B43_DMA64_TXSTATUS :
					   B43_DMA32_TXSTATUS;
	u32 value;

	might_sleep();

	/* Let a transfer in flight finish; disable regardless. */
	read_poll_timeout(b43_read32, value,
			  b43_dma_tx_quiesced(value, type),
			  B43_DMA_RESET_POLL_US, B43_DMA_RESET_TIMEOUT_US,
			  false, dev, mmio_base + stat);
	b43_write32(dev, mmio_base + ctl, 0);
	if (read_poll_timeout(b43_read32, value,
			      b43_dma_tx_disabled(value, type),
			      B43_DMA_RESET_POLL_US, B43_DMA_RESET_TIMEOUT_US,
			      false, dev, mmio_base + stat)) {
		b43err(dev->wl, "DMA TX reset timed out\n");
		return -ENODEV;
	}
	/* ensure the reset is completed. */
	fsleep(1000);

	return 0;
}

/* Check if a DMA mapping address is invalid. */
static bool b43_dma_mapping_error(struct b43_dmaring *ring,
				  dma_addr_t addr,
				  size_t buffersize, bool dma_to_device)
{
	if (unlikely(dma_mapping_error(ring->dev->dev->dma_dev, addr)))
		return true;

	switch (ring->type) {
	case B43_DMA_30BIT:
		if ((u64)addr + buffersize > (1ULL << 30))
			goto address_error;
		break;
	case B43_DMA_32BIT:
		if ((u64)addr + buffersize > (1ULL << 32))
			goto address_error;
		break;
	case B43_DMA_64BIT:
		/* Currently we can't have addresses beyond
		 * 64bit in the kernel. */
		break;
	}

	/* The address is OK. */
	return false;

address_error:
	/* We can't support this address. Unmap it again. */
	unmap_descbuffer(ring, addr, buffersize, dma_to_device);

	return true;
}

/* The bytes after the RX header that b43_poison_rx_buffer() fills. */
#define B43_RX_POISON_LEN	(sizeof(struct b43_plcp_hdr6) + 2)

static bool b43_rx_buf_is_poisoned(struct b43_dmaring *ring, const u8 *buf)
{
	return !memchr_inv(buf + ring->frameoffset, 0xFF, B43_RX_POISON_LEN);
}

static bool b43_rx_buffer_is_poisoned(struct b43_dmaring *ring, struct sk_buff *skb)
{
	return b43_rx_buf_is_poisoned(ring, skb->data);
}

/* This poisons an RX buffer to detect DMA failures. */
static void b43_poison_rx_buf(struct b43_dmaring *ring, u8 *buf)
{
	struct b43_rxhdr_fw4 *rxhdr = (struct b43_rxhdr_fw4 *)buf;

	rxhdr->frame_len = 0;
	B43_WARN_ON(ring->rx_buffersize < ring->frameoffset + B43_RX_POISON_LEN);
	memset(buf + ring->frameoffset, 0xFF, B43_RX_POISON_LEN);
}

static void b43_poison_rx_buffer(struct b43_dmaring *ring, struct sk_buff *skb)
{
	b43_poison_rx_buf(ring, skb->data);
}

/*
 * RX buffers from a page pool, in pieces of order-2 pages. On a coherent
 * 64-bit engine the pool also maps its pages for the device, once for the
 * life of the ring. A non-coherent device receives into uncached buffers
 * (b43_rx_alloc_uncached()); a 30- or 32-bit engine maps each buffer
 * itself, for the address check and the retry in ZONE_DMA, and takes its
 * buffers from the pool only when they do not fit in a page.
 *
 * The buffer's size is the microcode's: its RX header (struct b43_fw_hdr)
 * sets the frame offset and how long a frame may be.
 */
#if IS_ENABLED(CONFIG_PAGE_POOL)
static unsigned int b43_rx_truesize(const struct b43_dmaring *ring)
{
	return SKB_DATA_ALIGN(NET_SKB_PAD + ring->rx_buffersize) +
	       SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
}

static void b43_rx_pool_create(struct b43_dmaring *ring)
{
	bool map = ring->type == B43_DMA_64BIT &&
		   !b43_dma_noncoherent(ring->dev);
	struct page_pool_params pp = {
		.order = get_order(3 * b43_rx_truesize(ring)),
		.pool_size = ring->nr_slots,
		.nid = NUMA_NO_NODE,
		.dev = ring->dev->dev->dma_dev,
	};
	struct page_pool *pool;

	if (map) {
		/* The buffers lie anywhere in the page: sync all of it. */
		pp.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV;
		pp.dma_dir = DMA_FROM_DEVICE;
		pp.max_len = PAGE_SIZE << pp.order;
	} else if (b43_rx_truesize(ring) <= PAGE_SIZE) {
		return;
	}
	pool = page_pool_create(&pp);
	if (IS_ERR(pool))
		return;
	ring->rx_pool = pool;
	ring->rx_pool_dma = map;
}

static void b43_rx_pool_destroy(struct b43_dmaring *ring)
{
	if (ring->rx_pool)
		page_pool_destroy(ring->rx_pool);
	ring->rx_pool = NULL;
	ring->rx_pool_dma = false;
}

static struct sk_buff *b43_rx_alloc_skb(struct b43_dmaring *ring,
					gfp_t gfp_flags)
{
	unsigned int size = b43_rx_truesize(ring);
	struct sk_buff *skb;
	void *data;

	if (!ring->rx_pool || (gfp_flags & GFP_DMA))
		return __dev_alloc_skb(ring->rx_buffersize, gfp_flags);

	data = page_pool_alloc_va(ring->rx_pool, &size, gfp_flags);
	if (!data)
		return NULL;
	skb = build_skb(data, size);
	if (!skb) {
		page_pool_free_va(ring->rx_pool, data, false);
		return NULL;
	}
	skb_mark_for_recycle(skb);
	skb_reserve(skb, NET_SKB_PAD);
	return skb;
}

/* The bus address of a buffer of a pool that maps its pages */
static dma_addr_t b43_rx_pool_dma_addr(const struct sk_buff *skb)
{
	struct page *page = virt_to_head_page(skb->data);

	return page_pool_get_dma_addr(page) +
	       (skb->data - (u8 *)page_address(page));
}
#else
static void b43_rx_pool_create(struct b43_dmaring *ring)
{
}

static void b43_rx_pool_destroy(struct b43_dmaring *ring)
{
}

static struct sk_buff *b43_rx_alloc_skb(struct b43_dmaring *ring,
					gfp_t gfp_flags)
{
	return __dev_alloc_skb(ring->rx_buffersize, gfp_flags);
}

static dma_addr_t b43_rx_pool_dma_addr(const struct sk_buff *skb)
{
	return DMA_MAPPING_ERROR;
}
#endif

static int setup_rx_descbuffer(struct b43_dmaring *ring,
			       struct b43_dmadesc_generic *desc,
			       struct b43_dmadesc_meta *meta, gfp_t gfp_flags)
{
	dma_addr_t dmaaddr;
	struct sk_buff *skb;

	B43_WARN_ON(ring->tx);

	if (ring->rx_coh) {
		int slot = meta - ring->meta;

		b43_poison_rx_buf(ring, b43_rx_slot_buf(ring, slot));
		meta->skb = NULL;
		meta->dmaaddr = b43_rx_slot_dma(ring, slot);
		ring->ops->fill_descriptor(ring, desc, meta->dmaaddr,
					   ring->rx_buffersize, 0, 0, 0);
		return 0;
	}

	skb = b43_rx_alloc_skb(ring, gfp_flags);
	if (unlikely(!skb))
		return -ENOMEM;
	b43_poison_rx_buffer(ring, skb);
	if (ring->rx_pool_dma) {
		dmaaddr = b43_rx_pool_dma_addr(skb);
		sync_descbuffer_for_device(ring, dmaaddr, ring->frameoffset +
					   B43_RX_POISON_LEN);
		goto fill;
	}
	dmaaddr = map_descbuffer(ring, skb->data, ring->rx_buffersize, 0);
	if (b43_dma_mapping_error(ring, dmaaddr, ring->rx_buffersize, 0)) {
		/* ugh. try to realloc in zone_dma */
		gfp_flags |= GFP_DMA;

		dev_kfree_skb_any(skb);

		skb = b43_rx_alloc_skb(ring, gfp_flags);
		if (unlikely(!skb))
			return -ENOMEM;
		b43_poison_rx_buffer(ring, skb);
		dmaaddr = map_descbuffer(ring, skb->data,
					 ring->rx_buffersize, 0);
		if (b43_dma_mapping_error(ring, dmaaddr, ring->rx_buffersize, 0)) {
			b43err(ring->dev->wl, "RX DMA buffer allocation failed\n");
			dev_kfree_skb_any(skb);
			return -EIO;
		}
	}

fill:
	meta->skb = skb;
	meta->dmaaddr = dmaaddr;
	ring->ops->fill_descriptor(ring, desc, dmaaddr,
				   ring->rx_buffersize, 0, 0, 0);

	return 0;
}

/* Allocate the initial descbuffers.
 * This is used for an RX ring only.
 */
static int alloc_initial_descbuffers(struct b43_dmaring *ring)
{
	int i, err = -ENOMEM;
	struct b43_dmadesc_generic *desc;
	struct b43_dmadesc_meta *meta;

	for (i = 0; i < ring->nr_slots; i++) {
		desc = ring->ops->idx2desc(ring, i, &meta);

		err = setup_rx_descbuffer(ring, desc, meta, GFP_KERNEL);
		if (err) {
			b43err(ring->dev->wl,
			       "Failed to allocate initial descbuffers\n");
			goto err_unwind;
		}
	}
	mb();
	ring->used_slots = ring->nr_slots;
	err = 0;
      out:
	return err;

      err_unwind:
	for (i--; i >= 0; i--) {
		desc = ring->ops->idx2desc(ring, i, &meta);

		if (!ring->rx_pool_dma)
			unmap_descbuffer(ring, meta->dmaaddr,
					 ring->rx_buffersize, 0);
		dev_kfree_skb(meta->skb);
	}
	goto out;
}

/* Do initial setup of the DMA controller.
 * Reset the controller, write the ring busaddress
 * and switch the "enable" bit on.
 */
static int dmacontroller_setup(struct b43_dmaring *ring)
{
	int err = 0;
	u32 value;
	u32 addrext;
	bool parity = ring->dev->dma.parity;
	u32 addrlo;
	u32 addrhi;

	if (ring->tx) {
		if (ring->type == B43_DMA_64BIT) {
			u64 ringbase = (u64) (ring->dmabase);
			u32 enable;

			addrext = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_EXT);
			addrlo = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_LOW);
			addrhi = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_HIGH);
			ring->index_base = ring->dev->dma.index_is_addr ?
					   addrlo : 0;

			value = FIELD_PREP(B43_DMA64_TXADDREXT_MASK, addrext);
			enable = B43_DMA64_TXENABLE;
			if (!parity)
				enable |= B43_DMA64_TXPARITYDISABLE;
			/*
			 * The engine comes out of reset with 16-byte bursts and
			 * one outstanding read, too little to keep the TX FIFO fed
			 * at VHT rates on the AC cores: the FIFO runs dry and the
			 * hardware cuts each A-MPDU short. These are the values
			 * bgmac programs into the same engine on Northstar. The
			 * stock drivers' follow the host, not the chip (ring
			 * control in docs/retrace-todo.md): 256-byte bursts on the
			 * R7000 and the agcombo, 1024 on the x86 hybrid, and the
			 * agcombo's raised descriptor protocol errors on the
			 * DSL-3580L. The RX side gets bgmac's values in the RX
			 * branch below. On the BCM43142 wl sets the 128-byte
			 * bursts alone, from the control's first write (HP 2230,
			 * mmio-attach).
			 */
			if (ring->dev->dev->core_rev >= 40)
				enable |= B43_DMA64_TXMR_2 |
					  B43_DMA64_TXBURST_128 |
					  B43_DMA64_TXPREFETCH_16 |
					  B43_DMA64_TXPREFETCH_THRESH_8;
			else if (ring->dev->phy.type == B43_PHYTYPE_LCN40)
				value |= B43_DMA64_TXBURST_128;
			if (ring->dev->dma.index_is_addr) {
				value |= b43_dma_read(ring, B43_DMA64_TXCTL) &
					 B43_DMA64_TXCTL_KEEP;
				b43_dma_write(ring, B43_DMA64_TXCTL, value);
				b43_dma_write(ring, B43_DMA64_TXRINGLO, addrlo);
				b43_dma_write(ring, B43_DMA64_TXRINGHI, addrhi);
				b43_dma_write(ring, B43_DMA64_TXCTL, value | enable);
			} else {
				b43_dma_write(ring, B43_DMA64_TXCTL, value | enable);
				b43_dma_write(ring, B43_DMA64_TXRINGLO, addrlo);
				b43_dma_write(ring, B43_DMA64_TXRINGHI, addrhi);
			}
		} else {
			u32 ringbase = (u32) (ring->dmabase);
			addrext = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_EXT);
			addrlo = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_LOW);

			value = B43_DMA32_TXENABLE;
			value |= FIELD_PREP(B43_DMA32_TXADDREXT_MASK, addrext);
			if (!parity)
				value |= B43_DMA32_TXPARITYDISABLE;
			b43_dma_write(ring, B43_DMA32_TXCTL, value);
			b43_dma_write(ring, B43_DMA32_TXRING, addrlo);
		}
	} else {
		err = alloc_initial_descbuffers(ring);
		if (err)
			goto out;
		if (ring->type == B43_DMA_64BIT) {
			u64 ringbase = (u64) (ring->dmabase);
			addrext = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_EXT);
			addrlo = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_LOW);
			addrhi = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_HIGH);
			ring->index_base = ring->dev->dma.index_is_addr ?
					   addrlo : 0;

			value = FIELD_PREP(B43_DMA64_RXFROFF_MASK,
					   ring->frameoffset);
			value |= B43_DMA64_RXENABLE;
			value |= FIELD_PREP(B43_DMA64_RXADDREXT_MASK, addrext);
			if (!parity)
				value |= B43_DMA64_RXPARITYDISABLE;
			/*
			 * Out of reset the RX engine also does 16-byte bursts
			 * without prefetch, which limits what the AC cores can
			 * receive (BCM4360, 5 GHz VHT80: about 300 Mbit/s up).
			 * Use bgmac's RX values: 128-byte bursts, prefetch 8,
			 * threshold 1. wl gives the BCM43142 the bursts alone.
			 */
			if (ring->dev->dev->core_rev >= 40)
				value |= B43_DMA64_RXBURST_128 |
					 B43_DMA64_RXPREFETCH_8;
			else if (ring->dev->phy.type == B43_PHYTYPE_LCN40)
				value |= B43_DMA64_RXBURST_128;
			if (ring->dev->dma.index_is_addr) {
				value |= b43_dma_read(ring, B43_DMA64_RXCTL) &
					 B43_DMA64_RXCTL_KEEP;
				b43_dma_write(ring, B43_DMA64_RXRINGLO, addrlo);
				b43_dma_write(ring, B43_DMA64_RXRINGHI, addrhi);
				b43_dma_write(ring, B43_DMA64_RXCTL, value);
			} else {
				b43_dma_write(ring, B43_DMA64_RXCTL, value);
				b43_dma_write(ring, B43_DMA64_RXRINGLO, addrlo);
				b43_dma_write(ring, B43_DMA64_RXRINGHI, addrhi);
			}
		} else {
			u32 ringbase = (u32) (ring->dmabase);
			addrext = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_EXT);
			addrlo = b43_dma_address(&ring->dev->dma, ringbase, B43_DMA_ADDR_LOW);

			value = FIELD_PREP(B43_DMA32_RXFROFF_MASK,
					   ring->frameoffset);
			value |= B43_DMA32_RXENABLE;
			value |= FIELD_PREP(B43_DMA32_RXADDREXT_MASK, addrext);
			if (!parity)
				value |= B43_DMA32_RXPARITYDISABLE;
			b43_dma_write(ring, B43_DMA32_RXCTL, value);
			b43_dma_write(ring, B43_DMA32_RXRING, addrlo);
		}
		b43_dma_rx_give(ring, ring->current_slot);
	}

out:
	return err;
}

/* Shutdown the DMA controller. */
static void dmacontroller_cleanup(struct b43_dmaring *ring)
{
	if (ring->tx) {
		b43_dmacontroller_tx_reset(ring->dev, ring->mmio_base,
					   ring->type);
		if (ring->type == B43_DMA_64BIT) {
			b43_dma_write(ring, B43_DMA64_TXRINGLO, 0);
			b43_dma_write(ring, B43_DMA64_TXRINGHI, 0);
		} else
			b43_dma_write(ring, B43_DMA32_TXRING, 0);
	} else {
		b43_dmacontroller_rx_reset(ring->dev, ring->mmio_base,
					   ring->type);
		if (ring->type == B43_DMA_64BIT) {
			b43_dma_write(ring, B43_DMA64_RXRINGLO, 0);
			b43_dma_write(ring, B43_DMA64_RXRINGHI, 0);
		} else
			b43_dma_write(ring, B43_DMA32_RXRING, 0);
	}
}

static void free_all_descbuffers(struct b43_dmaring *ring)
{
	struct b43_dmadesc_meta *meta;
	int i;

	if (!ring->used_slots)
		return;
	for (i = 0; i < ring->nr_slots; i++) {
		/* get meta - ignore returned value */
		ring->ops->idx2desc(ring, i, &meta);

		if (ring->tx)
			unmap_tx_descbuffer(ring, meta);
		if (ring->rx_coh)
			continue;
		if (!meta->skb || b43_dma_ptr_is_poisoned(meta->skb)) {
			B43_WARN_ON(!ring->tx);
			continue;
		}
		if (!ring->tx && !ring->rx_pool_dma)
			unmap_descbuffer(ring, meta->dmaaddr,
					 ring->rx_buffersize, 0);
		free_descriptor_buffer(ring, meta);
	}
}

static enum b43_dmatype b43_engine_type(struct b43_wldev *dev)
{
	u32 tmp;
	u16 mmio_base;

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOST);
		if (tmp & BCMN_IOST_DMA64)
			return B43_DMA_64BIT;
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSHIGH);
		if (tmp & SSBN_TMSHIGH_DMA64)
			return B43_DMA_64BIT;
		break;
#endif
	}

	mmio_base = b43_dmacontroller_base(0, 0);
	b43_write32(dev, mmio_base + B43_DMA32_TXCTL, B43_DMA32_TXADDREXT_MASK);
	tmp = b43_read32(dev, mmio_base + B43_DMA32_TXCTL);
	if (tmp & B43_DMA32_TXADDREXT_MASK)
		return B43_DMA_32BIT;
	return B43_DMA_30BIT;
}

/* Main initialization function. */
static void b43_rx_free_uncached(struct b43_dmaring *ring)
{
	unsigned int i;

	if (!ring->rx_coh)
		return;
	for (i = 0; i < ring->rx_chunks; i++)
		if (ring->rx_coh[i])
			dma_free_coherent(ring->dev->dev->dma_dev, B43_RX_CHUNK,
					  ring->rx_coh[i], ring->rx_coh_dma[i]);
	kfree(ring->rx_coh);
	kfree(ring->rx_coh_dma);
	ring->rx_coh = NULL;
	ring->rx_coh_dma = NULL;
}

/* An RX ring's buffers in uncached memory; none if any chunk fails */
static void b43_rx_alloc_uncached(struct b43_dmaring *ring)
{
	struct device *dma_dev = ring->dev->dev->dma_dev;
	unsigned int i = 0;

	ring->rx_stride = ALIGN(ring->rx_buffersize, dma_get_cache_alignment());
	ring->rx_per_chunk = B43_RX_CHUNK / ring->rx_stride;
	if (!ring->rx_per_chunk)
		return;
	ring->rx_chunks = DIV_ROUND_UP(ring->nr_slots, ring->rx_per_chunk);
	ring->rx_coh = kzalloc_objs(*ring->rx_coh, ring->rx_chunks);
	ring->rx_coh_dma = kzalloc_objs(*ring->rx_coh_dma, ring->rx_chunks);
	if (!ring->rx_coh || !ring->rx_coh_dma)
		goto fail;
	for (i = 0; i < ring->rx_chunks; i++) {
		ring->rx_coh[i] = dma_alloc_coherent(dma_dev, B43_RX_CHUNK,
						     &ring->rx_coh_dma[i],
						     GFP_KERNEL);
		if (!ring->rx_coh[i])
			goto fail;
	}
	return;
fail:
	if (ring->rx_coh && ring->rx_coh_dma) {
		ring->rx_chunks = i;
		b43_rx_free_uncached(ring);
		return;
	}
	kfree(ring->rx_coh);
	kfree(ring->rx_coh_dma);
	ring->rx_coh = NULL;
	ring->rx_coh_dma = NULL;
}

/* The TX headers, and the RX buffers when they are uncached */
static void b43_dma_free_uncached(struct b43_dmaring *ring)
{
	struct device *dma_dev = ring->dev->dev->dma_dev;

	if (ring->txhdr_dma)
		dma_free_coherent(dma_dev, ring->nr_slots / TX_SLOTS_MIN *
				  b43_txhdr_size(ring->dev),
				  ring->txhdr_cache, ring->txhdr_dma);
	else
		kfree(ring->txhdr_cache);
	b43_rx_free_uncached(ring);
}

static
struct b43_dmaring *b43_setup_dmaring(struct b43_wldev *dev,
				      int controller_index,
				      int for_tx,
				      enum b43_dmatype type)
{
	struct b43_dmaring *ring;
	int i, err;
	dma_addr_t dma_test;
	size_t nr_slots;

	if (for_tx)
		nr_slots = B43_TXRING_SLOTS;
	else
		nr_slots = B43_RXRING_SLOTS;

	ring = kzalloc_flex(*ring, meta, nr_slots);
	if (!ring)
		goto out;

	ring->nr_slots = nr_slots;
	ring->ampdu_max_mpdus = B43_AMPDU_TX_MAX_MPDUS;

	for (i = 0; i < ring->nr_slots; i++)
		ring->meta->skb = B43_DMA_PTR_POISON;

	ring->type = type;
	ring->dev = dev;
	ring->mmio_base = b43_dmacontroller_base(type, controller_index);
	ring->index = controller_index;
	if (type == B43_DMA_64BIT)
		ring->ops = &dma64_ops;
	else
		ring->ops = &dma32_ops;
	if (for_tx) {
		ring->tx = true;
		ring->current_slot = -1;
	} else {
		if (ring->index == 0) {
			ring->rx_buffersize = dev->fw.layout.hdr->rx_buffersize;
			ring->frameoffset = dev->fw.layout.hdr->rx_frame_offset;
		} else
			B43_WARN_ON(1);
	}
#ifdef CONFIG_B43_NEXT_DEBUG
	ring->last_injected_overflow = jiffies;
#endif

	if (for_tx) {
		/* An entry of txhdr_cache for each TX_SLOTS_MIN slots */
		BUILD_BUG_ON(B43_TXRING_SLOTS % TX_SLOTS_MIN != 0);

		if (b43_dma_noncoherent(dev)) {
			ring->txhdr_cache = dma_alloc_coherent(dev->dev->dma_dev,
					ring->nr_slots / TX_SLOTS_MIN *
					b43_txhdr_size(dev),
					&ring->txhdr_dma, GFP_KERNEL);
			if (ring->txhdr_cache)
				goto txhdr_done;
		}
		ring->txhdr_cache = kcalloc(ring->nr_slots / TX_SLOTS_MIN,
					    b43_txhdr_size(dev),
					    GFP_KERNEL);
		if (!ring->txhdr_cache)
			goto err_kfree_meta;

		/* test for ability to dma to txhdr_cache */
		dma_test = dma_map_single(dev->dev->dma_dev,
					  ring->txhdr_cache,
					  b43_txhdr_size(dev),
					  DMA_TO_DEVICE);

		if (b43_dma_mapping_error(ring, dma_test,
					  b43_txhdr_size(dev), 1)) {
			/* ugh realloc */
			kfree(ring->txhdr_cache);
			ring->txhdr_cache = kcalloc(ring->nr_slots / TX_SLOTS_MIN,
						    b43_txhdr_size(dev),
						    GFP_KERNEL | GFP_DMA);
			if (!ring->txhdr_cache)
				goto err_kfree_meta;

			dma_test = dma_map_single(dev->dev->dma_dev,
						  ring->txhdr_cache,
						  b43_txhdr_size(dev),
						  DMA_TO_DEVICE);

			if (b43_dma_mapping_error(ring, dma_test,
						  b43_txhdr_size(dev), 1)) {

				b43err(dev->wl,
				       "TXHDR DMA allocation failed\n");
				goto err_kfree_txhdr_cache;
			}
		}

		dma_unmap_single(dev->dev->dma_dev,
				 dma_test, b43_txhdr_size(dev),
				 DMA_TO_DEVICE);
	}
txhdr_done:

	if (!for_tx && b43_dma_noncoherent(dev))
		b43_rx_alloc_uncached(ring);
	if (!for_tx && !ring->rx_coh)
		b43_rx_pool_create(ring);
	err = alloc_ringmemory(ring);
	if (err)
		goto err_kfree_txhdr_cache;
	err = dmacontroller_setup(ring);
	if (err)
		goto err_free_ringmemory;

      out:
	return ring;

      err_free_ringmemory:
	free_ringmemory(ring);
      err_kfree_txhdr_cache:
	b43_rx_pool_destroy(ring);
	b43_dma_free_uncached(ring);
      err_kfree_meta:
	kfree(ring);
	ring = NULL;
	goto out;
}

#define divide(a, b)	({	\
	typeof(a) __a = a;	\
	do_div(__a, b);		\
	__a;			\
  })

#define modulo(a, b)	({	\
	typeof(a) __a = a;	\
	do_div(__a, b);		\
  })

/* Main cleanup function. */
static void b43_destroy_dmaring(struct b43_dmaring *ring,
				const char *ringname)
{
	if (!ring)
		return;

#ifdef CONFIG_B43_NEXT_DEBUG
	{
		/* Print some statistics. */
		u64 failed_packets = ring->nr_failed_tx_packets;
		u64 succeed_packets = ring->nr_succeed_tx_packets;
		u64 nr_packets = failed_packets + succeed_packets;
		u64 permille_failed = 0, average_tries = 0;

		if (nr_packets)
			permille_failed = divide(failed_packets * 1000, nr_packets);
		if (nr_packets)
			average_tries = divide(ring->nr_total_packet_tries * 100, nr_packets);

		b43dbg(ring->dev->wl, "DMA-%u %s: "
		       "Used slots %d/%d, Failed frames %llu/%llu = %llu.%01llu%%, "
		       "Average tries %llu.%02llu\n",
		       (unsigned int)(ring->type), ringname,
		       ring->max_used_slots,
		       ring->nr_slots,
		       (unsigned long long)failed_packets,
		       (unsigned long long)nr_packets,
		       (unsigned long long)divide(permille_failed, 10),
		       (unsigned long long)modulo(permille_failed, 10),
		       (unsigned long long)divide(average_tries, 100),
		       (unsigned long long)modulo(average_tries, 100));
	}
#endif /* DEBUG */

	/* Device IRQs are disabled prior entering this function,
	 * so no need to take care of concurrency with rx handler stuff.
	 */
	dmacontroller_cleanup(ring);
	free_all_descbuffers(ring);
	free_ringmemory(ring);
	b43_rx_pool_destroy(ring);

	b43_dma_free_uncached(ring);
	kfree(ring);
}

#define destroy_ring(dma, ring) do {				\
	b43_destroy_dmaring((dma)->ring, __stringify(ring));	\
	(dma)->ring = NULL;					\
    } while (0)

void b43_dma_free(struct b43_wldev *dev)
{
	struct b43_dma *dma;

	if (b43_using_pio_transfers(dev))
		return;
	dma = &dev->dma;

	destroy_ring(dma, rx_ring);
	destroy_ring(dma, tx_ring_AC_BK);
	destroy_ring(dma, tx_ring_AC_BE);
	destroy_ring(dma, tx_ring_AC_VI);
	destroy_ring(dma, tx_ring_AC_VO);
	destroy_ring(dma, tx_ring_mcast);
}

/* Some hardware with 64-bit DMA seems to be bugged and looks for translation
 * bit in low address word instead of high one.
 */
static bool b43_dma_translation_in_low_word(struct b43_wldev *dev,
					    enum b43_dmatype type)
{
	if (type != B43_DMA_64BIT)
		return true;

#ifdef CONFIG_B43_NEXT_SSB
	if (dev->dev->bus_type == B43_BUS_SSB &&
	    dev->dev->sdev->bus->bustype == SSBN_BUSTYPE_PCI &&
	    !(pci_is_pcie(dev->dev->sdev->bus->host_pci) &&
	      ssbn_read32(dev->dev->sdev, SSBN_TMSHIGH) & SSBN_TMSHIGH_DMA64))
			return true;
#endif
	return false;
}

/*
 * Whether the DMA64 engine takes an unaligned ring, and so descriptor
 * addresses in its index registers, asked of the engine as the stock driver
 * does: write all ones to the ring address and see which low bits stay, the
 * 0xff0 of brcmsmac's _dma_descriptor_align(). Such an engine also gets its
 * ring address before it is enabled, and keeps its outstanding reads, burst
 * and prefetch; the others are set up as b43 has always done.
 */
static bool b43_dma64_index_is_addr(struct b43_wldev *dev)
{
	u16 ringlo = b43_dmacontroller_base(B43_DMA_64BIT, 0) +
		     B43_DMA64_TXRINGLO;
	u32 mask;

	b43_write32(dev, ringlo, 0xffffffff);
	mask = b43_read32(dev, ringlo);
	b43_write32(dev, ringlo, 0);
	b43dbg(dev->wl, "DMA64 ring address mask 0x%08x\n", mask);

	return mask & 0xff0;
}

int b43_dma_init(struct b43_wldev *dev)
{
	struct b43_dma *dma = &dev->dma;
	enum b43_dmatype type = b43_engine_type(dev);
	int err;

	err = dma_set_mask_and_coherent(dev->dev->dma_dev, DMA_BIT_MASK(type));
	if (err) {
		b43err(dev->wl, "The machine/kernel does not support "
		       "the required %u-bit DMA mask\n", type);
		return err;
	}
	dma->need_sync = b43_dma_probe_need_sync(dev);

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		dma->translation = bcmn_core_dma_translation(dev->dev->bdev);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		dma->translation = ssbn_dma_translation(dev->dev->sdev);
		break;
#endif
	}
	dma->translation_in_low = b43_dma_translation_in_low_word(dev, type);

	dma->parity = true;
#ifdef CONFIG_B43_NEXT_BCMA
	/* TODO: find out which SSB devices need disabling parity */
	if (dev->dev->bus_type == B43_BUS_BCMA)
		dma->parity = false;
#endif

	dma->index_is_addr = type == B43_DMA_64BIT &&
			     b43_dma64_index_is_addr(dev);

	err = -ENOMEM;
	/* setup TX DMA channels. */
	dma->tx_ring_AC_BK = b43_setup_dmaring(dev, 0, 1, type);
	if (!dma->tx_ring_AC_BK)
		goto out;

	dma->tx_ring_AC_BE = b43_setup_dmaring(dev, 1, 1, type);
	if (!dma->tx_ring_AC_BE)
		goto err_destroy_bk;

	dma->tx_ring_AC_VI = b43_setup_dmaring(dev, 2, 1, type);
	if (!dma->tx_ring_AC_VI)
		goto err_destroy_be;

	dma->tx_ring_AC_VO = b43_setup_dmaring(dev, 3, 1, type);
	if (!dma->tx_ring_AC_VO)
		goto err_destroy_vi;

	dma->tx_ring_mcast = b43_setup_dmaring(dev, 4, 1, type);
	if (!dma->tx_ring_mcast)
		goto err_destroy_vo;

	/* setup RX DMA channel. */
	dma->rx_ring = b43_setup_dmaring(dev, 0, 0, type);
	if (!dma->rx_ring)
		goto err_destroy_mcast;

	/* No support for the TX status DMA ring. */
	B43_WARN_ON(dev->dev->core_rev < 5);

	b43dbg(dev->wl, "%u-bit DMA initialized\n",
	       (unsigned int)type);
	err = 0;
out:
	return err;

err_destroy_mcast:
	destroy_ring(dma, tx_ring_mcast);
err_destroy_vo:
	destroy_ring(dma, tx_ring_AC_VO);
err_destroy_vi:
	destroy_ring(dma, tx_ring_AC_VI);
err_destroy_be:
	destroy_ring(dma, tx_ring_AC_BE);
err_destroy_bk:
	destroy_ring(dma, tx_ring_AC_BK);
	return err;
}

/* Generate a cookie for the TX header. */
static u16 generate_cookie(struct b43_dmaring *ring, int slot)
{
	u16 cookie;

	/* Use the upper 4 bits of the cookie as
	 * DMA controller ID and store the slot number
	 * in the lower 12 bits.
	 * Note that the cookie must never be 0, as this
	 * is a special value used in RX path.
	 * It can also not be 0xFFFF because that is special
	 * for multicast frames.
	 */
	cookie = (((u16)ring->index + 1) << 12);
	B43_WARN_ON(slot & ~0x0FFF);
	cookie |= (u16)slot;

	return cookie;
}

/* Inspect a cookie and find out to which controller/slot it belongs. */
static
struct b43_dmaring *parse_cookie(struct b43_wldev *dev, u16 cookie, int *slot)
{
	struct b43_dma *dma = &dev->dma;
	struct b43_dmaring *ring = NULL;

	switch (cookie & 0xF000) {
	case 0x1000:
		ring = dma->tx_ring_AC_BK;
		break;
	case 0x2000:
		ring = dma->tx_ring_AC_BE;
		break;
	case 0x3000:
		ring = dma->tx_ring_AC_VI;
		break;
	case 0x4000:
		ring = dma->tx_ring_AC_VO;
		break;
	case 0x5000:
		ring = dma->tx_ring_mcast;
		break;
	}
	*slot = (cookie & 0x0FFF);
	if (unlikely(!ring || *slot < 0 || *slot >= ring->nr_slots)) {
		b43warn(dev->wl, "TX-status contains "
		        "invalid cookie: 0x%04X\n", cookie);
		return NULL;
	}

	return ring;
}

/* Whether @buf goes into one descriptor as it is. */
static bool dma_tx_buf_ok(const struct sk_buff *buf)
{
	unsigned int len = skb_headlen(buf);

	return len && len <= TX_BUF_MAX && !skb_shinfo(buf)->nr_frags;
}

/*
 * Puts the head of @skb and each skb on its frag_list in @bufs when each
 * goes, as it is, into a free slot of its own. Returns their number, 0 when
 * they do not.
 */
static int dma_tx_chain(struct b43_dmaring *ring, struct sk_buff *skb,
			struct sk_buff *bufs[B43_TX_MAX_FRAGS])
{
	struct sk_buff *frag;
	int n = 0;

	if (!dma_tx_buf_ok(skb))
		return 0;
	bufs[n++] = skb;
	skb_walk_frags(skb, frag) {
		if (n == B43_TX_MAX_FRAGS || !dma_tx_buf_ok(frag) ||
		    skb_has_frag_list(frag))
			return 0;
		bufs[n++] = frag;
	}
	return n <= free_slots(ring) ? n : 0;
}

/*
 * Maps the @n buffers of @skb, the subframes of an A-MSDU, each into a slot
 * of its own. The engine takes them as one frame up to the slot with
 * FRAMEEND, which also holds the skb.
 */
static int dma_tx_map_chain(struct b43_dmaring *ring, struct sk_buff *skb,
			    struct sk_buff *bufs[], int n)
{
	const struct b43_dma_ops *ops = ring->ops;
	struct b43_dmadesc_generic *desc;
	struct b43_dmadesc_meta *meta;
	dma_addr_t addr[B43_TX_MAX_FRAGS];
	unsigned int len;
	bool last;
	int i, slot;

	for (i = 0; i < n; i++) {
		len = skb_headlen(bufs[i]);
		addr[i] = map_descbuffer(ring, bufs[i]->data, len, 1);
		if (b43_dma_mapping_error(ring, addr[i], len, 1))
			goto unmap;
	}

	for (i = 0; i < n; i++) {
		last = i == n - 1;
		slot = request_slot(ring);
		desc = ops->idx2desc(ring, slot, &meta);
		memset(meta, 0, sizeof(*meta));
		meta->dmaaddr = addr[i];
		meta->len = skb_headlen(bufs[i]);
		if (last) {
			meta->skb = skb;
			meta->is_last_fragment = true;
		}
		ops->fill_descriptor(ring, desc, meta->dmaaddr, meta->len,
				     0, last, last);
	}
	return 0;

unmap:
	while (i--)
		unmap_descbuffer(ring, addr[i], skb_headlen(bufs[i]), 1);
	return -EIO;
}

/*
 * Maps @skb, linear, into one slot: its own buffer or, when the engine
 * cannot reach that, a copy of it in ZONE_DMA.
 */
static int dma_tx_map_linear(struct b43_dmaring *ring, struct sk_buff *skb)
{
	const struct b43_dma_ops *ops = ring->ops;
	struct b43_dmadesc_generic *desc;
	struct b43_dmadesc_meta *meta;
	void *bounce = NULL;
	dma_addr_t addr;
	int slot;

	addr = map_descbuffer(ring, skb->data, skb->len, 1);
	if (b43_dma_mapping_error(ring, addr, skb->len, 1)) {
		bounce = kmemdup(skb->data, skb->len, GFP_ATOMIC | GFP_DMA);
		if (!bounce)
			return -ENOMEM;
		addr = map_descbuffer(ring, bounce, skb->len, 1);
		if (b43_dma_mapping_error(ring, addr, skb->len, 1)) {
			kfree(bounce);
			return -EIO;
		}
	}
	slot = request_slot(ring);
	desc = ops->idx2desc(ring, slot, &meta);
	memset(meta, 0, sizeof(*meta));
	meta->skb = skb;
	meta->bounce = bounce;
	meta->dmaaddr = addr;
	meta->len = skb->len;
	meta->is_last_fragment = true;
	ops->fill_descriptor(ring, desc, addr, skb->len, 0, 1, 1);
	return 0;
}

/*
 * Maps the payload of @skb into the slots after its header: the subframes
 * of an A-MSDU as mac80211 chained them (IEEE80211_HW_TX_FRAG_LIST), else
 * the frame in one buffer. On error nothing is mapped and no slot taken.
 */
static int dma_tx_map_payload(struct b43_dmaring *ring, struct sk_buff *skb)
{
	struct sk_buff *bufs[B43_TX_MAX_FRAGS];
	int n;

	if (skb_has_frag_list(skb)) {
		n = dma_tx_chain(ring, skb, bufs);
		if (n && !dma_tx_map_chain(ring, skb, bufs, n))
			return 0;
	}
	if (skb_linearize(skb))
		return -ENOMEM;
	if (WARN_ON_ONCE(skb->len > TX_BUF_MAX))
		return -EINVAL;
	return dma_tx_map_linear(ring, skb);
}

/* Called under wl->mutex, like DMA submission and the lifecycle callbacks.
 * Every FIFO may still contain frames from the old peer/session/key context.
 * Defer its boundary until a frame is actually submitted; failed maps and
 * multiple lifecycle changes must neither consume nor cancel the boundary.
 */
void b43_dma_ac_epoch_invalidate(struct b43_wldev *dev)
{
	struct b43_dmaring *rings[] = {
		dev->dma.tx_ring_AC_BK, dev->dma.tx_ring_AC_BE,
		dev->dma.tx_ring_AC_VI, dev->dma.tx_ring_AC_VO,
	};
	unsigned int i;

	lockdep_assert_held(&dev->wl->mutex);
	if (!dev->fw.layout.hdr || !dev->fw.layout.hdr->tx_epoch)
		return;
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		if (rings[i])
			rings[i]->ac_epoch.pending = true;
	}
}

/* Prepare an AC AQM context boundary without advancing committed state.
 * Conservatively also separate changes to the cipher/key slot,
 * channel and negotiated limits. The primary-rate checks follow wl's epoch
 * contract; HT length bytes are per MPDU and do not define that context.
 * Called under the same wl->mutex that serializes this ring's submissions.
 */
static struct b43_ac_tx_epoch
b43_dma_ac_epoch_prepare(const struct b43_ac_tx_epoch *prev,
			struct sk_buff *skb, struct b43_txhdr_ac *txh)
{
	struct ieee80211_hdr *hdr = (void *)skb->data;
	const struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	const struct b43_txhdr_ac_rate *r = &txh->rate[0];
	struct b43_ac_tx_epoch next = *prev;
	u16 seq;
	u8 ft = le16_to_cpu(r->phy_ctl[0]) & B43_TXH_PHY_ENC;
	u8 tid = ieee80211_is_data_qos(hdr->frame_control) ?
		 ieee80211_get_tid(hdr) : 0;
	bool change;

	next.ampdu = !!(txh->mac_ctl_lo & cpu_to_le16(B43_TXH_AC_MAC_AMPDU));
	if (!next.ampdu) {
		/* Exactly one boundary when leaving a run of aggregate MPDUs. */
		change = prev->pending || prev->ampdu;
		goto epoch;
	}
	seq = le16_to_cpu(hdr->seq_ctrl) >> 4;
	change = prev->pending || !prev->ampdu ||
		 /* Hardware-assigned sequence numbers cannot be predicted here. */
		 (txh->mac_ctl_lo & cpu_to_le16(B43_TXH_AC_MAC_ASEQ)) ||
		 (info->flags & IEEE80211_TX_CTL_RATE_CTRL_PROBE) ||
		 !ether_addr_equal(hdr->addr1, prev->addr) || tid != prev->tid ||
		 seq != prev->next_seq ||
		 memcmp(r->phy_ctl, prev->phy_ctl, sizeof(prev->phy_ctl)) ||
		 r->plcp.raw[0] != prev->plcp[0] ||
		 r->plcp.raw[3] != prev->plcp[3] ||
		 (ft == B43_TXH_PHY_ENC_VHT &&
		  (r->plcp.raw[1] != prev->plcp[1] ||
		   r->plcp.raw[2] != prev->plcp[2] ||
		   r->plcp.raw[4] != prev->plcp[4])) ||
		 txh->cipher_bss != prev->cipher_bss ||
		 txh->key_idx != prev->key_idx ||
		 txh->chanspec != prev->chanspec ||
		 txh->ampdu_dur != prev->ampdu_dur ||
		 txh->mpdu_max != prev->mpdu_max ||
		 txh->mpdu_max_fb != prev->mpdu_max_fb ||
		 txh->ba_win != prev->ba_win ||
		 txh->max_agg_len != prev->max_agg_len;
	ether_addr_copy(next.addr, hdr->addr1);
	next.tid = tid;
	next.next_seq = (seq + 1) & (IEEE80211_SCTL_SEQ >> 4);
	memcpy(next.phy_ctl, r->phy_ctl, sizeof(next.phy_ctl));
	memcpy(next.plcp, r->plcp.raw, sizeof(next.plcp));
	next.cipher_bss = txh->cipher_bss;
	next.key_idx = txh->key_idx;
	next.chanspec = txh->chanspec;
	next.ampdu_dur = txh->ampdu_dur;
	next.mpdu_max = txh->mpdu_max;
	next.mpdu_max_fb = txh->mpdu_max_fb;
	next.ba_win = txh->ba_win;
	next.max_agg_len = txh->max_agg_len;
epoch:
	/* Only a successful DMA submission commits consumption of this flag. */
	next.pending = false;
	if (change)
		next.value ^= 1;
	txh->toe[2] = (txh->toe[2] & ~B43_TXH_AC_TOE_EPOCH) |
		      (next.value ? B43_TXH_AC_TOE_EPOCH : 0);
	return next;
}

/*
 * The station and TID of the MPDUs of one AC A-MPDU, for the BAR
 * bookkeeping: looked up once per TX status, at its first A-MPDU MPDU, as
 * all of them share both. bsta is NULL when the station is gone. Under the
 * RCU read lock b43_dma_handle_txstatus() holds (wl->mutex, the interrupt
 * thread); before b43_fill_txstatus_report(), while info->control.vif is
 * still valid.
 */
struct b43_dma_ampdu_sta {
	struct b43_sta *bsta;
	struct ieee80211_vif *vif;
	u8 ra[ETH_ALEN];
	u8 tid;
	u16 queue;
	bool looked_up;
};

static void b43_dma_ampdu_sta(struct b43_dma_ampdu_sta *a,
			      struct ieee80211_tx_info *info,
			      struct sk_buff *skb)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	struct ieee80211_sta *sta;

	if (a->looked_up)
		return;
	a->looked_up = true;
	if (!info->control.vif || !ieee80211_is_data_qos(hdr->frame_control))
		return;
	sta = ieee80211_find_sta(info->control.vif, hdr->addr1);
	if (!sta)
		return;
	a->tid = ieee80211_get_tid(hdr);
	a->queue = skb_get_queue_mapping(skb);
	a->vif = info->control.vif;
	memcpy(a->ra, hdr->addr1, ETH_ALEN);
	a->bsta = (struct b43_sta *)sta->drv_priv;
}

/*
 * An MPDU of an A-MPDU that its block ack did not cover: sent once more, its
 * Retry bit set, from the head of its queue, so that it goes out in the next
 * A-MPDU. Only a second miss is reported as lost (and followed by a BAR):
 * a lost MPDU is a lost TCP segment, and 256-QAM loses a few percent of
 * them (b43-next#53). Returns true when the frame was queued again.
 */
static u16 b43_dma_skb_seq(struct sk_buff *skb)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;

	return IEEE80211_SEQ_TO_SN(le16_to_cpu(hdr->seq_ctrl));
}

/* An MPDU queued again: remembered until its second status. */
static bool b43_ampdu_bar_pend_add(struct b43_ampdu_bar *b, u16 seq)
{
	if (b->npend >= B43_AMPDU_RESEND_MAX)
		return false;
	b->pend[b->npend++] = seq;
	return true;
}

static void b43_ampdu_bar_pend_del(struct b43_ampdu_bar *b, u16 seq)
{
	unsigned int i;

	for (i = 0; i < b->npend; i++)
		if (b->pend[i] == seq) {
			b->pend[i] = b->pend[--b->npend];
			return;
		}
}

/* An MPDU lost for good: the recipient's reorder buffer waits for it. */
static void b43_ampdu_bar_lost(struct b43_ampdu_bar *b, u16 seq)
{
	u16 next = ieee80211_sn_inc(seq);

	if (!b->owed) {
		b->owed = true;
		b->hole = seq;
		b->target = next;
		return;
	}
	if (ieee80211_sn_less(seq, b->hole))
		b->hole = seq;
	if (ieee80211_sn_less(b->target, next))
		b->target = next;
}

/*
 * Send the BAR that releases the lost MPDUs, at once: its start sequence is
 * the target, or the lowest MPDU still queued again below it, so that the
 * recipient never drops a resend as old. It goes out only when that start
 * is past the hole; otherwise it waits for the pending resend's second
 * status. b43-next#104 / #105: holding it back until no resend is pending
 * kept it back for good under a steady load.
 */
static void b43_ampdu_bar_try(struct ieee80211_vif *vif, u8 *ra, u8 tid,
			      struct b43_ampdu_bar *b)
{
	u16 ssn;
	unsigned int i;

	if (!b->owed || !vif)
		return;
	ssn = b->target;
	for (i = 0; i < b->npend; i++)
		if (ieee80211_sn_less(b->pend[i], ssn))
			ssn = b->pend[i];
	if (!ieee80211_sn_less(b->hole, ssn))
		return;
	/* The BAR carries a Starting Sequence Control field: SN << 4 */
	ieee80211_send_bar(vif, ra, tid, IEEE80211_SN_TO_SEQ(ssn));
	if (ssn == b->target)
		b->owed = false;
	else
		b->hole = ssn;
}

static bool b43_dma_ampdu_resend(struct b43_wldev *dev, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	u16 queue = skb_get_queue_mapping(skb);

	if (ieee80211_has_retry(hdr->frame_control) ||
	    queue >= B43_QOS_QUEUE_NUM || !info->control.vif)
		return false;
	hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_RETRY);
	skb_queue_head(&dev->wl->tx_queue[queue], skb);
	ieee80211_queue_work(dev->wl->hw, &dev->wl->tx_work);
	return true;
}

static int dma_tx_fragment(struct b43_dmaring *ring,
			   struct sk_buff *skb,
			   const struct b43_txhdr_ampdu *ampdu)
{
	const struct b43_dma_ops *ops = ring->ops;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct b43_ac_tx_epoch ac_epoch;
	bool tx_epoch = ring->dev->fw.layout.hdr->tx_epoch &&
			ring != ring->dev->dma.tx_ring_mcast;
	u8 *header;
	int slot, old_top_slot, old_used_slots;
	int err;
	struct b43_dmadesc_generic *desc;
	struct b43_dmadesc_meta *meta_hdr, *meta;
	u16 cookie;
	size_t hdrsize = b43_txhdr_size(ring->dev);

	old_top_slot = ring->current_slot;
	old_used_slots = ring->used_slots;

	/* Get a slot for the header. */
	slot = request_slot(ring);
	desc = ops->idx2desc(ring, slot, &meta_hdr);
	memset(meta_hdr, 0, sizeof(*meta_hdr));

	header = &(ring->txhdr_cache[(slot / TX_SLOTS_MIN) * hdrsize]);
	cookie = generate_cookie(ring, slot);
	err = b43_generate_txhdr(ring->dev, header,
				 skb, info, cookie, ampdu);
	if (unlikely(err)) {
		ring->current_slot = old_top_slot;
		ring->used_slots = old_used_slots;
		return err;
	}

	if (tx_epoch)
		ac_epoch = b43_dma_ac_epoch_prepare(&ring->ac_epoch, skb,
					       (void *)header);

	if (ring->txhdr_dma) {
		meta_hdr->dmaaddr = ring->txhdr_dma + (header - ring->txhdr_cache);
	} else {
		meta_hdr->dmaaddr = map_descbuffer(ring, (unsigned char *)header,
						   hdrsize, 1);
		if (b43_dma_mapping_error(ring, meta_hdr->dmaaddr, hdrsize, 1)) {
			ring->current_slot = old_top_slot;
			ring->used_slots = old_used_slots;
			return -EIO;
		}
	}
	meta_hdr->len = hdrsize;
	ops->fill_descriptor(ring, desc, meta_hdr->dmaaddr,
			     hdrsize, 1, 0, 0);

	err = dma_tx_map_payload(ring, skb);
	if (unlikely(err)) {
		unmap_tx_descbuffer(ring, meta_hdr);
		ring->current_slot = old_top_slot;
		ring->used_slots = old_used_slots;
		return err;
	}
	if (ampdu) {
		/* The frame's last slot, which holds the skb. */
		ops->idx2desc(ring, ring->current_slot, &meta);
		meta->ampdu = true;
		meta->ampdu_last = ampdu->last;
	}

	if (info->flags & IEEE80211_TX_CTL_SEND_AFTER_DTIM) {
		/* Tell the firmware about the cookie of the last
		 * mcast frame, so it can clear the more-data bit in it. */
		b43_shm_write16(ring->dev, B43_SHM_SHARED,
				B43_SHM_SH_MCASTCOOKIE, cookie);
	}
	/* Every mapping succeeded. AC MPDUs are submitted singly here; the
	 * non-AC software A-MPDU path has its own batch unwind rules.
	 * Keep failed mappings from changing the next hardware boundary.
	 */
	if (tx_epoch)
		ring->ac_epoch = ac_epoch;
	/* Now transfer the whole frame, or the A-MPDU after its last member. */
	if (ampdu && !ampdu->last)
		return 0;
	wmb();
	ops->poke_tx(ring, next_slot(ring, ring->current_slot));
	return 0;
}

static inline int should_inject_overflow(struct b43_dmaring *ring)
{
#ifdef CONFIG_B43_NEXT_DEBUG
	if (unlikely(b43_debug(ring->dev, B43_DBG_DMAOVERFLOW))) {
		/* Check if we should inject another ringbuffer overflow
		 * to test handling of this situation in the stack. */
		unsigned long next_overflow;

		next_overflow = ring->last_injected_overflow + HZ;
		if (time_after(jiffies, next_overflow)) {
			ring->last_injected_overflow = jiffies;
			b43dbg(ring->dev->wl,
			       "Injecting TX ring overflow on "
			       "DMA controller %d\n", ring->index);
			return 1;
		}
	}
#endif /* CONFIG_B43_NEXT_DEBUG */
	return 0;
}

/* Static mapping of mac80211's queues (priorities) to b43 DMA rings. */
static struct b43_dmaring *select_ring_by_priority(struct b43_wldev *dev,
						   u8 queue_prio)
{
	struct b43_dmaring *ring;

	if (dev->qos_enabled) {
		/* 0 = highest priority */
		switch (queue_prio) {
		default:
			B43_WARN_ON(1);
			fallthrough;
		case 0:
			ring = dev->dma.tx_ring_AC_VO;
			break;
		case 1:
			ring = dev->dma.tx_ring_AC_VI;
			break;
		case 2:
			ring = dev->dma.tx_ring_AC_BE;
			break;
		case 3:
			ring = dev->dma.tx_ring_AC_BK;
			break;
		}
	} else
		ring = dev->dma.tx_ring_AC_BE;

	return ring;
}

/* Whether the ring of @queue_prio takes another frame now. */
bool b43_dma_tx_room(struct b43_wldev *dev, u8 queue_prio)
{
	struct b43_dmaring *ring = select_ring_by_priority(dev, queue_prio);

	/* Not while B43_AMPDU_TX_MAX_PENDING A-MPDUs await their status. */
	return !ring->stopped && free_slots(ring) >= TX_SLOTS_MAX &&
	       ring->ampdu_pending < B43_AMPDU_TX_MAX_PENDING;
}

int b43_dma_tx(struct b43_wldev *dev, struct sk_buff *skb)
{
	struct b43_dmaring *ring;
	struct ieee80211_hdr *hdr;
	int err = 0;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	hdr = (struct ieee80211_hdr *)skb->data;
	if (info->flags & IEEE80211_TX_CTL_SEND_AFTER_DTIM) {
		/* The multicast ring will be sent after the DTIM */
		ring = dev->dma.tx_ring_mcast;
		/* Set the more-data bit. Ucode will clear it on
		 * the last frame for us. */
		hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_MOREDATA);
	} else {
		/* Decide by priority where to put this frame. */
		ring = select_ring_by_priority(
			dev, skb_get_queue_mapping(skb));
	}

	B43_WARN_ON(!ring->tx);

	if (unlikely(ring->stopped)) {
		/* We get here only because of a bug in mac80211.
		 * Because of a race, one packet may be queued after
		 * the queue is stopped, thus we got called when we shouldn't.
		 * For now, just refuse the transmit. */
		if (b43_debug(dev, B43_DBG_DMAVERBOSE))
			b43err(dev->wl, "Packet after queue stopped\n");
		err = -ENOSPC;
		goto out;
	}

	if (WARN_ON(free_slots(ring) < TX_SLOTS_MIN)) {
		/* If we get here, we have a real error with the queue
		 * full, but queues not stopped. */
		b43err(dev->wl, "DMA queue overflow\n");
		err = -ENOSPC;
		goto out;
	}

	/* Assign the queue number to the ring (if not already done before)
	 * so TX status handling can use it. The queue to ring mapping is
	 * static, so we don't need to store it per frame. */
	ring->queue_prio = skb_get_queue_mapping(skb);

	/* Frames sent outside an A-MPDU report ordinary rate-control status. */
	if (!dev->fw.layout.ampdu)
		info->flags &= ~IEEE80211_TX_CTL_AMPDU;
	err = dma_tx_fragment(ring, skb, NULL);
	if (unlikely(err == -ENOKEY)) {
		/* Drop this packet, as we don't have the encryption key
		 * anymore and must not transmit it unencrypted. */
		ieee80211_free_txskb(dev->wl->hw, skb);
		err = 0;
		goto out;
	}
	if (unlikely(err)) {
		b43err(dev->wl, "DMA tx mapping failure\n");
		goto out;
	}
	if ((free_slots(ring) < TX_SLOTS_MAX) ||
	    should_inject_overflow(ring)) {
		/* This TX ring is full. */
		unsigned int skb_mapping = skb_get_queue_mapping(skb);
		b43_stop_queue(dev, skb_mapping);
		dev->wl->tx_queue_stopped[skb_mapping] = true;
		ring->stopped = true;
		if (b43_debug(dev, B43_DBG_DMAVERBOSE)) {
			b43dbg(dev->wl, "Stopped TX ring %d\n", ring->index);
		}
	}
out:

	return err;
}

static int first_used_slot(struct b43_dmaring *ring)
{
	int firstused = ring->current_slot - ring->used_slots + 1;

	return firstused < 0 ? ring->nr_slots + firstused : firstused;
}

/* The slots of the frame from @slot on, 0 when its last one is not found. */
static int tx_frame_slots(struct b43_dmaring *ring, int slot)
{
	struct b43_dmadesc_meta *meta;
	int n;

	for (n = 1; n <= TX_SLOTS_MAX && n <= ring->used_slots; n++) {
		ring->ops->idx2desc(ring, slot, &meta);
		if (meta->is_last_fragment)
			return n;
		slot = next_slot(ring, slot);
	}
	return 0;
}

static void dma_tx_wake(struct b43_wldev *dev, struct b43_dmaring *ring)
{
	if (ring->stopped) {
		B43_WARN_ON(free_slots(ring) < TX_SLOTS_MIN);
		ring->stopped = false;
	}

	if (dev->wl->tx_queue_stopped[ring->queue_prio]) {
		dev->wl->tx_queue_stopped[ring->queue_prio] = false;
	} else {
		/* If the driver queue is running wake the corresponding
		 * mac80211 queue. */
		b43_wake_queue(dev, ring->queue_prio);
		if (b43_debug(dev, B43_DBG_DMAVERBOSE)) {
			b43dbg(dev->wl, "Woke up TX ring %d\n", ring->index);
		}
	}
	/* Add work to the queue. */
	ieee80211_queue_work(dev->wl->hw, &dev->wl->tx_work);
}

/* Unmap and release the slots set up after old_used_slots. */
static void dma_tx_unwind(struct b43_dmaring *ring, int old_used_slots)
{
	const struct b43_dma_ops *ops = ring->ops;
	struct b43_dmadesc_meta *meta;

	while (ring->used_slots > old_used_slots) {
		ops->idx2desc(ring, ring->current_slot, &meta);
		unmap_descbuffer(ring, meta->dmaaddr, meta->len, 1);
		kfree(meta->bounce);
		meta->bounce = NULL;
		memset(meta, 0, sizeof(*meta));
		ring->current_slot = prev_slot(ring, ring->current_slot);
		ring->used_slots--;
	}
}

/* Frames of an A-MPDU the ring of @queue_prio takes now. */
unsigned int b43_dma_tx_ampdu_room(struct b43_wldev *dev, u8 queue_prio)
{
	struct b43_dmaring *ring = select_ring_by_priority(dev, queue_prio);

	return min_t(unsigned int, free_slots(ring) / TX_SLOTS_MIN,
		     ring->ampdu_max_mpdus);
}

/* Whether A-MPDUs on the ring of @queue_prio await their TX status. */
bool b43_dma_tx_ampdu_pending(struct b43_wldev *dev, u8 queue_prio)
{
	return select_ring_by_priority(dev, queue_prio)->ampdu_pending;
}

/*
 * Post the @n members of one A-MPDU on the ring of @queue_prio, all or
 * none: the hardware starts on it after the last one. The first header
 * gets the FIFO's preload. Returns the member that could not be posted,
 * or @n.
 */
unsigned int b43_dma_tx_ampdu(struct b43_wldev *dev, u8 queue_prio,
			      struct sk_buff **skbs,
			      struct b43_txhdr_ampdu *ampdu, unsigned int n)
{
	struct b43_dmaring *ring = select_ring_by_priority(dev, queue_prio);
	int old_top_slot = ring->current_slot;
	int old_used_slots = ring->used_slots;
	unsigned int dma_len = 0, i;
	int err;

	for (i = 0; i < n; i++)
		dma_len += skbs[i]->len;
	/* A preload beyond the frames would wait for the next ones. */
	ampdu[0].preload = min_t(unsigned int, ring->ampdu_preload, dma_len);
	/*
	 * Not on the BCM4331: with a preload its microcode (784) stops serving
	 * the FIFO after a TX underflow, the A-MPDU's status never comes and
	 * the queue stalls for good, within seconds of a TCP upload or download
	 * at 5 GHz. Linux's b43 never wrote the field there.
	 */
	if (dev->phy.type == B43_PHYTYPE_HT)
		ampdu[0].preload = 0;
	ring->queue_prio = queue_prio;
	for (i = 0; i < n; i++) {
		err = dma_tx_fragment(ring, skbs[i], &ampdu[i]);
		if (unlikely(err)) {
			dma_tx_unwind(ring, old_used_slots);
			B43_WARN_ON(ring->current_slot != old_top_slot);
			if (err != -ENOKEY)
				b43err(dev->wl, "DMA tx mapping failure\n");
			return i;
		}
	}
	ring->ampdu_pending++;
	if (dev->phy.type == B43_PHYTYPE_HT)
		b43_ampdu_kick_arm(dev);
	if (free_slots(ring) < TX_SLOTS_MAX) {
		b43_stop_queue(dev, queue_prio);
		dev->wl->tx_queue_stopped[queue_prio] = true;
		ring->stopped = true;
	}
	return n;
}

static unsigned int dma_ampdu_max_preload(struct b43_wldev *dev,
					  struct b43_dmaring *ring)
{
	unsigned int fifo = 256 * (dev->txfifo_blocks ?
				   dev->txfifo_blocks[ring->index] :
				   B43_AMPDU_TX_DEF_FIFO_BLOCKS);

	return fifo > B43_AMPDU_TX_PRELOAD_RSVD ?
	       fifo - B43_AMPDU_TX_PRELOAD_RSVD : 0;
}

/* An A-MPDU suppressed after TX FIFO underflows makes the later ones
 * preload more of the FIFO. */
static void dma_ampdu_underflow(struct b43_wldev *dev,
				   struct b43_dmaring *ring)
{
	u16 count = b43_shm_read16(dev, B43_SHM_SHARED,
				   B43_SHM_SH_TXFUNFL + 2 * ring->index);

	ring->txfunfl_new += (u16)(count - ring->txfunfl);
	ring->txfunfl = count;
	if (ring->txfunfl_new < B43_AMPDU_TX_UNDERFLOWS)
		return;
	ring->txfunfl_new = 0;
	ring->ampdu_preload = min_t(unsigned int, ring->ampdu_preload +
				    B43_AMPDU_TX_PRELOAD_STEP,
				    dma_ampdu_max_preload(dev, ring));
}

/*
 * The BCM4331 takes no preload (b43_dma_tx_ampdu()): there the A-MPDUs a
 * TX FIFO underflow cuts short get fewer MPDUs instead, as brcmsmac lowers
 * them per rate once preloading is not enough. Its DMA falls behind on
 * many small MPDUs, two descriptors and a TX header each: the TCP ACKs a
 * station sends at MCS 15 while it receives at full rate went out 32 to
 * an A-MPDU, 1.4% of those underflowed, and none of 16 or fewer did; with
 * at most 24 none did. Lower the limit below each A-MPDU that underflows,
 * not under B43_AMPDU_TX_MIN_MPDUS, and raise it by one after every
 * B43_AMPDU_TX_RECOVER A-MPDUs without one.
 */
static void b43_ampdu_tx_mpdus_adjust(struct b43_dmaring *ring,
				      bool underflow, unsigned int n)
{
	if (underflow) {
		if (n > B43_AMPDU_TX_MIN_MPDUS + 4)
			ring->ampdu_max_mpdus = min_t(unsigned int,
						      ring->ampdu_max_mpdus,
						      n - 4);
		else
			ring->ampdu_max_mpdus = B43_AMPDU_TX_MIN_MPDUS;
		ring->ampdu_clean = 0;
		return;
	}
	if (ring->ampdu_max_mpdus < B43_AMPDU_TX_MAX_MPDUS &&
	    ++ring->ampdu_clean >= B43_AMPDU_TX_RECOVER) {
		ring->ampdu_max_mpdus++;
		ring->ampdu_clean = 0;
	}
}

/*
 * The members of the A-MPDU whose single status this is, in @mpdus in
 * order, their slots freed. False if there are none: a status that does not
 * match the ring's first frame, or one of a frame sent alone, which is
 * completed here.
 */
bool b43_dma_ampdu_complete(struct b43_wldev *dev,
			    const struct b43_txstatus *status,
			    struct sk_buff_head *mpdus)
{
	struct b43_wl *wl = dev->wl;
	const struct b43_dma_ops *ops;
	struct b43_dmaring *ring;
	struct b43_dmadesc_meta *meta;
	struct sk_buff *skb;
	unsigned int n = 0;
	int slot, firstused;
	bool last = false;

	ring = parse_cookie(dev, status->cookie, &slot);
	if (unlikely(!ring))
		return false;
	ops = ring->ops;
	firstused = first_used_slot(ring);
	if (unlikely(slot != firstused || ring->used_slots < 2)) {
		b43dbg(wl, "A-MPDU TX status for slot %d, not %d, ring %d\n",
		       slot, firstused, ring->index);
		return false;
	}
	ops->idx2desc(ring, next_slot(ring, slot), &meta);
	if (unlikely(!meta->ampdu)) {
		/* Not sent as an A-MPDU: complete it as one MPDU. */
		b43_dma_handle_txstatus(dev, status);
		return false;
	}
	if (status->supp_reason == B43_TXST_SUPP_PREV)
		dma_ampdu_underflow(dev, ring);

	while (!last && ring->used_slots >= 2) {
		struct ieee80211_tx_info *info;

		ops->idx2desc(ring, next_slot(ring, slot), &meta);
		skb = meta->skb;
		if (unlikely(!meta->ampdu || !skb ||
			     b43_dma_ptr_is_poisoned(skb))) {
			b43dbg(wl,
			       "A-MPDU TX status ends at slot %d on ring %d\n",
			       slot, ring->index);
			break;
		}
		last = meta->ampdu_last;
		info = IEEE80211_SKB_CB(skb);
		unmap_descbuffer(ring, meta->dmaaddr, meta->len, 1);
		meta->len = 0;
		kfree(meta->bounce);
		meta->bounce = NULL;
		meta->skb = B43_DMA_PTR_POISON;
		ops->idx2desc(ring, slot, &meta);
		unmap_descbuffer(ring, meta->dmaaddr, meta->len, 1);
		meta->len = 0;
		ring->used_slots -= 2;
		slot = next_slot(ring, next_slot(ring, slot));
		n++;
#ifdef CONFIG_B43_NEXT_DEBUG
		if (b43_txstatus_mpdu_acked(status, skb))
			ring->nr_succeed_tx_packets++;
		else
			ring->nr_failed_tx_packets++;
#endif
		__skb_queue_tail(mpdus, skb);
	}
	if (ring->ampdu_pending)
		ring->ampdu_pending--;
	ring->ampdu_done++;
	if (dev->phy.type == B43_PHYTYPE_HT)
		b43_ampdu_tx_mpdus_adjust(ring,
				status->supp_reason == B43_TXST_SUPP_PREV, n);
#ifdef CONFIG_B43_NEXT_DEBUG
	ring->nr_total_packet_tries += n;
#endif
	dma_tx_wake(dev, ring);
	return n > 0;
}

/* One frame's status. Returns its ring, NULL when it could not be matched. */
static struct b43_dmaring *
dma_handle_txstatus_one(struct b43_wldev *dev, struct b43_txstatus *status,
			struct b43_dma_ampdu_sta *a)
{
	const struct b43_dma_ops *ops;
	struct b43_dmaring *ring;
	struct b43_dmadesc_meta *meta;
	static const struct b43_txstatus fake; /* filled with 0 */
	const struct b43_txstatus *txstat;
	struct b43_txstatus mpdu;
	struct b43_ampdu_bar *bar;
	u16 seq = 0;
	int slot, firstused;
	bool frame_succeed;
	int skip;
	static u8 err_out1;

	ring = parse_cookie(dev, status->cookie, &slot);
	if (unlikely(!ring)) {
		b43_txstatus_dump(dev, status);
		return NULL;
	}
	B43_WARN_ON(!ring->tx);

	/* Sanity check: TX packets are processed in-order on one ring.
	 * Check if the slot deduced from the cookie really is the first
	 * used slot. */
	firstused = first_used_slot(ring);

	skip = 0;
	if (unlikely(slot != firstused)) {
		/*
		 * After an AC-PHY TX fault (e.g. PHY transmission error), the
		 * microcode may drop an entire A-MPDU's status and report a
		 * later in-use slot, or emit a stale/duplicate status for an
		 * already-completed slot. Walk pending frame boundaries up to
		 * @slot so all aborted MPDUs are cleanly completed and the
		 * ring never wedges.
		 */
		int s = firstused;
		int total_skip = 0;
		bool matched = false;

		while (total_skip < ring->used_slots) {
			int n = tx_frame_slots(ring, s);
			if (!n || total_skip + n >= ring->used_slots)
				break;
			total_skip += n;
			s = (s + n) % ring->nr_slots;
			if (s == slot) {
				matched = true;
				break;
			}
		}

		if (matched) {
			slot = firstused;
			skip = total_skip;
			if (!err_out1) {
				b43warn(dev->wl,
				        "Skip %d slots on DMA ring %d from slot %d.\n",
				        skip, ring->index, slot);
				err_out1 = 1;
			}
		} else {
			/* Stale/duplicate status for an already-freed slot, or
			 * a corrupted cookie. Ignore stale statuses; restart on
			 * open-source firmware.
			 */
			b43warn(dev->wl,
			        "Out of order TX status report on DMA ring %d. Expected %d, but got %d\n",
			        ring->index, firstused, slot);
			if (dev->fw.opensource)
				b43_controller_restart(dev, "Out of order TX");
			return NULL;
		}
	}

	ops = ring->ops;
	while (1) {
		B43_WARN_ON(slot < 0 || slot >= ring->nr_slots);
		/* get meta - ignore returned value */
		ops->idx2desc(ring, slot, &meta);

		if (b43_dma_ptr_is_poisoned(meta->skb)) {
			b43warn(dev->wl, "Poisoned TX slot %d (first=%d) "
			        "on ring %d\n",
			        slot, firstused, ring->index);
			break;
		}

		unmap_tx_descbuffer(ring, meta);
		kfree(meta->bounce);
		meta->bounce = NULL;

		if (meta->is_last_fragment) {
			struct ieee80211_tx_info *info;

			if (unlikely(!meta->skb)) {
				/* This is a scatter-gather fragment of a frame,
				 * so the skb pointer must not be NULL.
				 */
				b43warn(dev->wl, "TX status unexpected NULL skb "
				        "at slot %d (first=%d) on ring %d\n",
				        slot, firstused, ring->index);
				break;
			}

			info = IEEE80211_SKB_CB(meta->skb);

			/*
			 * Call back to inform the ieee80211 subsystem about
			 * the status of the transmission. When skipping over
			 * a missed TX status report, use a status structure
			 * filled with zeros to indicate that the frame was not
			 * sent (frame_count 0) and not acknowledged. An MPDU of
			 * an A-MPDU is acknowledged by its block ack bit.
			 */
			bar = NULL;
			if (info->flags & IEEE80211_TX_CTL_AMPDU) {
				b43_dma_ampdu_sta(a, info, meta->skb);
				if (a->bsta)
					bar = &a->bsta->ampdu_bar[a->tid];
				seq = b43_dma_skb_seq(meta->skb);
			}
			/* A frame queued again has its second status now. */
			if (bar && ieee80211_has_retry(((struct ieee80211_hdr *)
					meta->skb->data)->frame_control))
				b43_ampdu_bar_pend_del(bar, seq);
			if (unlikely(skip)) {
				if (bar)
					b43_ampdu_bar_lost(bar, seq);
				txstat = &fake;
			} else if (info->flags & IEEE80211_TX_CTL_AMPDU) {
				mpdu = *status;
				mpdu.acked = b43_txstatus_mpdu_acked(status,
								     meta->skb);
				if (!mpdu.acked && (!bar ||
				    bar->npend < B43_AMPDU_RESEND_MAX) &&
				    b43_dma_ampdu_resend(dev, meta->skb)) {
					if (bar)
						b43_ampdu_bar_pend_add(bar, seq);
					meta->skb = B43_DMA_PTR_POISON;
					goto slot_done;
				}
				if (!mpdu.acked) {
					mpdu.mpdus_lost = ++status->mpdus_lost;
					if (bar)
						b43_ampdu_bar_lost(bar, seq);
				}
				txstat = &mpdu;
			} else {
				txstat = status;
			}
			if (bar)
				b43_ampdu_bar_try(a->vif, a->ra, a->tid, bar);

			frame_succeed = b43_fill_txstatus_report(dev, info,
								 txstat);
#ifdef CONFIG_B43_NEXT_DEBUG
			if (frame_succeed)
				ring->nr_succeed_tx_packets++;
			else
				ring->nr_failed_tx_packets++;
			ring->nr_total_packet_tries += status->frame_count;
#endif /* DEBUG */
			b43_ps_tx_status(dev, meta->skb,
					 info->flags & IEEE80211_TX_STAT_ACK);
			/* Reported by b43_rx_deliver(), outside wl->mutex. */
			skb_queue_tail(&dev->wl->txstatus_queue, meta->skb);

			/* skb will be freed by ieee80211_tx_status_skb().
			 * Poison our pointer. */
			meta->skb = B43_DMA_PTR_POISON;
		} else {
			/* The TX header or a buffer of a chain: the skb is
			 * on the frame's last slot.
			 */
			if (unlikely(meta->skb)) {
				b43warn(dev->wl, "TX status unexpected non-NULL skb "
				        "at slot %d (first=%d) on ring %d\n",
				        slot, firstused, ring->index);
				break;
			}
		}

slot_done:
		/* Everything unmapped and free'd. So it's not used anymore. */
		ring->used_slots--;

		if (meta->is_last_fragment && !skip) {
			/* This is the last scatter-gather
			 * fragment of the frame. We are done. */
			break;
		}
		slot = next_slot(ring, slot);
		if (skip > 0)
			--skip;
	}
	dma_tx_wake(dev, ring);

	return ring;
}

/*
 * A status of the AC microcode can cover an A-MPDU: status->mpdus frames
 * posted in a row on the ring, the first named by the cookie, all reported
 * from the one status.
 */
void b43_dma_handle_txstatus(struct b43_wldev *dev,
			     const struct b43_txstatus *status)
{
	struct b43_txstatus mpdu = *status;
	struct b43_dma_ampdu_sta a = {};
	struct b43_dmaring *ring;

	mpdu.mpdus_lost = 0;
	rcu_read_lock();
	for (mpdu.mpdu_index = 0; ; mpdu.mpdu_index++) {
		ring = dma_handle_txstatus_one(dev, &mpdu, &a);
		if (!ring || mpdu.mpdu_index + 1 >= status->mpdus ||
		    !ring->used_slots)
			break;
		mpdu.cookie = generate_cookie(ring, first_used_slot(ring));
	}
	/*
	 * A frame queued again can be freed without its second status (a key
	 * gone in a rekey, a DMA error, a ring torn down), and its count would
	 * then hold the TID's BAR back for the rest of the session. With the
	 * ring and the AC's queue both empty nothing can be pending: start the
	 * count over.
	 */
	if (a.bsta && a.bsta->ampdu_bar[a.tid].npend && ring &&
	    !ring->used_slots && a.queue < B43_QOS_QUEUE_NUM &&
	    skb_queue_empty(&dev->wl->tx_queue[a.queue])) {
		a.bsta->ampdu_bar[a.tid].npend = 0;
		b43_ampdu_bar_try(a.vif, a.ra, a.tid, &a.bsta->ampdu_bar[a.tid]);
	}
	rcu_read_unlock();
}

/* The buffers a frame of @len bytes takes, its RX header included */
static int dma_rx_frame_slots(struct b43_dmaring *ring, u16 len)
{
	return DIV_ROUND_UP(ring->frameoffset + len, ring->rx_buffersize);
}

/*
 * Whether the device has handed back all the buffers of the frame of @len
 * bytes that starts at @slot: they must lie before @current_slot, which the
 * device has not filled yet. The header and its length are in the first
 * buffer, which the device can return while it still fills the others.
 */
static bool dma_rx_frame_complete(struct b43_dmaring *ring, int slot,
				  int current_slot, u16 len)
{
	int need = dma_rx_frame_slots(ring, len);
	int done = (current_slot - slot + ring->nr_slots) % ring->nr_slots;

	return need <= done;
}

/* A frame copied out of the ring into @skb, its RX header first, to b43_rx() */
static void dma_rx_deliver(struct b43_dmaring *ring, struct sk_buff *skb)
{
	struct b43_rxhdr_fw4 *rxhdr = (struct b43_rxhdr_fw4 *)skb->data;

	skb_pull(skb, ring->frameoffset);
	b43_rx(ring->dev, skb, rxhdr);
}

/*
 * A frame longer than one uncached slot: copied out of the slots it takes
 * into a new skb, each slot poisoned again for the device. *slot is left at
 * the last one. A frame that is not to be delivered (@keep false) only has
 * its slots recycled.
 */
static void dma_rx_uncached_multi(struct b43_dmaring *ring, int *slot, u16 len,
				  bool keep)
{
	size_t left = ring->frameoffset + len;
	struct sk_buff *skb = NULL;
	size_t n;
	u8 *buf;

	if (keep)
		skb = dev_alloc_skb(left);
	for (;;) {
		buf = b43_rx_slot_buf(ring, *slot);
		n = min_t(size_t, left, ring->rx_buffersize);
		if (skb)
			skb_put_data(skb, buf, n);
		b43_poison_rx_buf(ring, buf);
		left -= n;
		if (!left)
			break;
		*slot = next_slot(ring, *slot);
	}
	if (unlikely(!skb)) {
		ring->dev->rx_ht_valid = false;
		return;
	}
	dma_rx_deliver(ring, skb);
}

/*
 * A frame in an uncached RX slot: read where the device wrote it, copied
 * into a new skb, the slot poisoned again in place for the device. Returns
 * false, with nothing touched, for a frame whose later slots the device has
 * not handed back yet.
 */
static bool dma_rx_uncached(struct b43_dmaring *ring, int *slot,
			    int current_slot)
{
	u8 *buf = b43_rx_slot_buf(ring, *slot);
	struct b43_rxhdr_fw4 *rxhdr = (struct b43_rxhdr_fw4 *)buf;
	struct sk_buff *skb;
	u16 len;
	int i = 0;

	dma_rmb();
	len = le16_to_cpu(READ_ONCE(rxhdr->frame_len));
	while (len == 0 && i++ < 5) {
		udelay(2);
		dma_rmb();
		len = le16_to_cpu(READ_ONCE(rxhdr->frame_len));
	}
	/* The frame is read after its length, also one the retries found */
	dma_rmb();
	if (unlikely(len == 0))
		goto recycle;
	if (unlikely(len < B43_DMA_RX_MIN_FRAME_LEN)) {
		/* No PLCP of its own: the A-MPDU run's stays valid. */
		b43dbg(ring->dev->wl, "DMA RX: Dropping %u-byte frame\n", len);
		b43_poison_rx_buf(ring, buf);
		return true;
	}
	if (unlikely(b43_rx_buf_is_poisoned(ring, buf))) {
		b43warn(ring->dev->wl, "DMA RX: Dropping poisoned buffer.\n");
		goto recycle;
	}
	if (unlikely(len + ring->frameoffset > ring->rx_buffersize)) {
		/* Up to 2 bytes of padding precede the PLCP header. */
		bool keep = len <= 2 + B43_DMA_RX_MAX_FRAME_LEN;

		/*
		 * A frame too long to deliver still took all the slots its
		 * length says: the ones after the first hold only frame data
		 * and are recycled with it. A length the ring cannot hold
		 * recycles the first slot alone.
		 */
		if (unlikely(!keep) &&
		    dma_rx_frame_slots(ring, len) >= ring->nr_slots) {
			b43dbg(ring->dev->wl,
			       "DMA RX: Dropping %u-byte frame longer than the ring\n",
			       len);
			goto recycle;
		}
		if (!dma_rx_frame_complete(ring, *slot, current_slot, len))
			return false;
		if (unlikely(!keep))
			b43dbg(ring->dev->wl,
			       "DMA RX: Dropping %u-byte giant (%d buffers)\n",
			       len, dma_rx_frame_slots(ring, len));
		dma_rx_uncached_multi(ring, slot, len, keep);
		return true;
	}

	skb = dev_alloc_skb(len + ring->frameoffset);
	if (unlikely(!skb))
		goto recycle;
	memcpy(skb_put(skb, len + ring->frameoffset), buf,
	       len + ring->frameoffset);
	b43_poison_rx_buf(ring, buf);
	dma_rx_deliver(ring, skb);
	return true;

recycle:
	ring->dev->rx_ht_valid = false;
	b43_poison_rx_buf(ring, buf);
	return true;
}

/*
 * A frame longer than one buffer continues in the following ones, which
 * hold only frame data. Copy it into a new skb and recycle the buffers,
 * leaving *slot at the last one. A frame that is not to be delivered
 * (@keep false) only has its buffers recycled.
 */
static void dma_rx_multi(struct b43_dmaring *ring, int *slot, u16 len,
			 bool keep)
{
	const struct b43_dma_ops *ops = ring->ops;
	struct b43_dmadesc_meta *meta;
	struct sk_buff *skb = NULL;
	size_t left = ring->frameoffset + len;
	size_t n;

	if (keep)
		skb = __dev_alloc_skb(left, GFP_ATOMIC);
	for (;;) {
		ops->idx2desc(ring, *slot, &meta);
		n = min_t(size_t, left, ring->rx_buffersize);
		sync_descbuffer_for_cpu(ring, meta->dmaaddr, n);
		if (skb)
			skb_put_data(skb, meta->skb->data, n);
		b43_poison_rx_buffer(ring, meta->skb);
		sync_descbuffer_for_device(ring, meta->dmaaddr,
					   ring->rx_buffersize);
		left -= n;
		if (!left)
			break;
		*slot = next_slot(ring, *slot);
	}
	if (unlikely(!skb)) {
		ring->dev->rx_ht_valid = false;
		return;
	}
	dma_rx_deliver(ring, skb);
}

/*
 * The frame that starts in @slot. Returns false, with nothing touched, for a
 * frame whose later buffers the device has not handed back yet: b43_dma_rx()
 * stops there and takes it on its next run.
 */
static bool dma_rx(struct b43_dmaring *ring, int *slot, int current_slot)
{
	const struct b43_dma_ops *ops = ring->ops;
	struct b43_dmadesc_generic *desc;
	struct b43_dmadesc_meta *meta;
	struct b43_rxhdr_fw4 *rxhdr;
	struct sk_buff *skb;
	u16 len;
	int err;
	dma_addr_t dmaaddr;

	desc = ops->idx2desc(ring, *slot, &meta);
	if (ring->rx_coh)
		return dma_rx_uncached(ring, slot, current_slot);

	/*
	 * Only the RX header and the first bytes of the frame (the poison
	 * check) for now; the frame itself once its length is known. On a
	 * non-coherent DMA every byte synced is a cache line invalidated, in
	 * L2 too, and the buffer is sized for the largest frame.
	 */
	sync_descbuffer_for_cpu(ring, meta->dmaaddr,
				ring->frameoffset + B43_RX_POISON_LEN);
	skb = meta->skb;

	rxhdr = (struct b43_rxhdr_fw4 *)skb->data;
	len = le16_to_cpu(rxhdr->frame_len);
	if (len == 0) {
		int i = 0;

		do {
			udelay(2);
			barrier();
			sync_descbuffer_for_cpu(ring, meta->dmaaddr,
						ring->frameoffset +
						B43_RX_POISON_LEN);
			len = le16_to_cpu(rxhdr->frame_len);
		} while (len == 0 && i++ < 5);
		if (unlikely(len == 0)) {
			dmaaddr = meta->dmaaddr;
			goto drop_recycle_buffer;
		}
	}
	if (unlikely(len < B43_DMA_RX_MIN_FRAME_LEN)) {
		/* No PLCP of its own: the A-MPDU run's stays valid. */
		b43dbg(ring->dev->wl, "DMA RX: Dropping %u-byte frame\n", len);
		b43_poison_rx_buffer(ring, skb);
		sync_descbuffer_for_device(ring, meta->dmaaddr,
					   ring->rx_buffersize);
		return true;
	}
	if (unlikely(b43_rx_buffer_is_poisoned(ring, skb))) {
		/* Something went wrong with the DMA.
		 * The device did not touch the buffer and did not overwrite the poison. */
		b43warn(ring->dev->wl, "DMA RX: Dropping poisoned buffer.\n");
		dmaaddr = meta->dmaaddr;
		goto drop_recycle_buffer;
	}
	if (unlikely(len + ring->frameoffset > ring->rx_buffersize)) {
		/* Up to 2 bytes of padding precede the PLCP header. */
		bool keep = len <= 2 + B43_DMA_RX_MAX_FRAME_LEN;

		/*
		 * As in dma_rx_uncached(): a frame too long to deliver still
		 * took all the buffers its length says.
		 */
		if (unlikely(!keep) &&
		    dma_rx_frame_slots(ring, len) >= ring->nr_slots) {
			b43dbg(ring->dev->wl,
			       "DMA RX: Dropping %u-byte frame longer than the ring\n",
			       len);
			dmaaddr = meta->dmaaddr;
			goto drop_recycle_buffer;
		}
		if (!dma_rx_frame_complete(ring, *slot, current_slot, len))
			return false;
		if (unlikely(!keep))
			b43dbg(ring->dev->wl,
			       "DMA RX: Dropping %u-byte giant (%d buffers)\n",
			       len, dma_rx_frame_slots(ring, len));
		dma_rx_multi(ring, slot, len, keep);
		return true;
	}

	dmaaddr = meta->dmaaddr;
	err = setup_rx_descbuffer(ring, desc, meta, GFP_ATOMIC);
	if (unlikely(err)) {
		b43warn(ring->dev->wl, "DMA RX: setup_rx_descbuffer() failed\n");
		goto drop_recycle_buffer;
	}

	sync_descbuffer_for_cpu(ring, dmaaddr, len + ring->frameoffset);
	if (!ring->rx_pool_dma)
		unmap_descbuffer_attrs(ring, dmaaddr, ring->rx_buffersize, 0,
				       DMA_ATTR_SKIP_CPU_SYNC);
	skb_put(skb, len + ring->frameoffset);
	skb_pull(skb, ring->frameoffset);

	b43_rx(ring->dev, skb, rxhdr);
	return true;

drop_recycle_buffer:
	ring->dev->rx_ht_valid = false;
	/* Poison and recycle the RX buffer. */
	b43_poison_rx_buffer(ring, skb);
	sync_descbuffer_for_device(ring, dmaaddr, ring->rx_buffersize);
	return true;
}

void b43_dma_rx(struct b43_dmaring *ring)
{
	const struct b43_dma_ops *ops = ring->ops;
	int slot, current_slot;
	int used_slots = 0;

	B43_WARN_ON(ring->tx);
	current_slot = ops->get_current_rxslot(ring);
	B43_WARN_ON(!(current_slot >= 0 && current_slot < ring->nr_slots));

	slot = ring->current_slot;
	for (; slot != current_slot; slot = next_slot(ring, slot)) {
		if (!dma_rx(ring, &slot, current_slot))
			break;
		update_max_used_slots(ring, ++used_slots);
	}
	wmb();
	b43_dma_rx_give(ring, slot);
	ring->current_slot = slot;
}

/*
 * The RX ring's index written again, the value b43_dma_rx() left, as wl's
 * watchdog refills its ring every second.
 */
void b43_dma_rx_repost(struct b43_wldev *dev)
{
	struct b43_dmaring *ring = dev->dma.rx_ring;

	if (!b43_using_pio_transfers(dev) && ring)
		b43_dma_rx_give(ring, ring->current_slot);
}

static void b43_dma_tx_suspend_ring(struct b43_dmaring *ring)
{
	B43_WARN_ON(!ring->tx);
	ring->ops->tx_suspend(ring);
}

static void b43_dma_tx_resume_ring(struct b43_dmaring *ring)
{
	B43_WARN_ON(!ring->tx);
	ring->ops->tx_resume(ring);
}

void b43_dma_tx_suspend(struct b43_wldev *dev)
{
	b43_power_saving_ctl_bits(dev, B43_PS_AWAKE);
	b43_dma_tx_suspend_ring(dev->dma.tx_ring_AC_BK);
	b43_dma_tx_suspend_ring(dev->dma.tx_ring_AC_BE);
	b43_dma_tx_suspend_ring(dev->dma.tx_ring_AC_VI);
	b43_dma_tx_suspend_ring(dev->dma.tx_ring_AC_VO);
	b43_dma_tx_suspend_ring(dev->dma.tx_ring_mcast);
}

void b43_dma_tx_resume(struct b43_wldev *dev)
{
	b43_dma_tx_resume_ring(dev->dma.tx_ring_mcast);
	b43_dma_tx_resume_ring(dev->dma.tx_ring_AC_VO);
	b43_dma_tx_resume_ring(dev->dma.tx_ring_AC_VI);
	b43_dma_tx_resume_ring(dev->dma.tx_ring_AC_BE);
	b43_dma_tx_resume_ring(dev->dma.tx_ring_AC_BK);
	b43_power_saving_ctl_bits(dev, 0);
}

/* Whether every TX ring has got the status of all its frames. */
bool b43_dma_tx_empty(struct b43_wldev *dev)
{
	return !dev->dma.tx_ring_AC_BK->used_slots &&
	       !dev->dma.tx_ring_AC_BE->used_slots &&
	       !dev->dma.tx_ring_AC_VI->used_slots &&
	       !dev->dma.tx_ring_AC_VO->used_slots &&
	       !dev->dma.tx_ring_mcast->used_slots;
}

static void direct_fifo_rx(struct b43_wldev *dev, enum b43_dmatype type,
			   u16 mmio_base, bool enable)
{
	u32 ctl;

	if (type == B43_DMA_64BIT) {
		ctl = b43_read32(dev, mmio_base + B43_DMA64_RXCTL);
		ctl &= ~B43_DMA64_RXDIRECTFIFO;
		if (enable)
			ctl |= B43_DMA64_RXDIRECTFIFO;
		b43_write32(dev, mmio_base + B43_DMA64_RXCTL, ctl);
	} else {
		ctl = b43_read32(dev, mmio_base + B43_DMA32_RXCTL);
		ctl &= ~B43_DMA32_RXDIRECTFIFO;
		if (enable)
			ctl |= B43_DMA32_RXDIRECTFIFO;
		b43_write32(dev, mmio_base + B43_DMA32_RXCTL, ctl);
	}
}

/* Enable/Disable Direct FIFO Receive Mode (PIO) on a RX engine.
 * This is called from PIO code, so DMA structures are not available. */
void b43_dma_direct_fifo_rx(struct b43_wldev *dev,
			    unsigned int engine_index, bool enable)
{
	enum b43_dmatype type;
	u16 mmio_base;

	type = b43_engine_type(dev);

	mmio_base = b43_dmacontroller_base(type, engine_index);
	direct_fifo_rx(dev, type, mmio_base, enable);
}
