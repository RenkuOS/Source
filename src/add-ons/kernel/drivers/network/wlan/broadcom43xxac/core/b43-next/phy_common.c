// SPDX-License-Identifier: GPL-2.0-or-later
/*

  Broadcom B43 wireless driver
  Common PHY routines

  Copyright (c) 2005 Martin Langer <martin-langer@gmx.de>,
  Copyright (c) 2005-2007 Stefano Brivio <stefano.brivio@polimi.it>
  Copyright (c) 2005-2008 Michael Buesch <m@bues.ch>
  Copyright (c) 2005, 2006 Danny van Dyk <kugelfang@gentoo.org>
  Copyright (c) 2005, 2006 Andreas Jaggi <andreas.jaggi@waterwave.ch>


*/

#include "phy_common.h"
#include "phy_g.h"
#include "phy_a.h"
#include "phy_n.h"
#include "phy_lp.h"
#include "phy_ht.h"
#include "phy_lcn.h"
#include "phy_lcn40.h"
#include "phy_ac.h"
#include "b43.h"
#include "main.h"


int b43_phy_allocate(struct b43_wldev *dev)
{
	struct b43_phy *phy = &(dev->phy);
	int err;

	phy->ops = NULL;

	switch (phy->type) {
	case B43_PHYTYPE_G:
#ifdef CONFIG_B43_NEXT_PHY_G
		phy->ops = &b43_phyops_g;
#endif
		break;
	case B43_PHYTYPE_N:
#ifdef CONFIG_B43_NEXT_PHY_N
		phy->ops = &b43_phyops_n;
#endif
		break;
	case B43_PHYTYPE_LP:
#ifdef CONFIG_B43_NEXT_PHY_LP
		phy->ops = &b43_phyops_lp;
#endif
		break;
	case B43_PHYTYPE_HT:
#ifdef CONFIG_B43_NEXT_PHY_HT
		phy->ops = &b43_phyops_ht;
#endif
		break;
	case B43_PHYTYPE_LCN:
#ifdef CONFIG_B43_NEXT_PHY_LCN
		phy->ops = &b43_phyops_lcn;
#endif
		break;
	case B43_PHYTYPE_LCN40:
#ifdef CONFIG_B43_NEXT_PHY_LCN40
		phy->ops = &b43_phyops_lcn40;
#endif
		break;
	case B43_PHYTYPE_AC:
#ifdef CONFIG_B43_NEXT_PHY_AC
		phy->ops = &b43_phyops_ac;
#endif
		break;
	}
	if (B43_WARN_ON(!phy->ops))
		return -ENODEV;

	err = phy->ops->allocate(dev);
	if (err)
		phy->ops = NULL;

	return err;
}

void b43_phy_work_cancel(struct b43_wldev *dev)
{
	if (dev->phy.work.work.func)
		cancel_delayed_work_sync(&dev->phy.work);
}

void b43_phy_free(struct b43_wldev *dev)
{
	b43_phy_work_cancel(dev);
	if (dev->phy.ops->free)
		dev->phy.ops->free(dev);
	dev->phy.ops = NULL;
}

int b43_phy_init(struct b43_wldev *dev)
{
	struct b43_phy *phy = &dev->phy;
	const struct b43_phy_operations *ops = phy->ops;
	int err;

	/* During PHY init we need to use some channel. On the first init this
	 * function is called *before* b43_op_config, so our pointer is NULL.
	 */
	if (!phy->chandef) {
		phy->chandef = &dev->wl->hw->conf.chandef;
		phy->channel = phy->chandef->chan->hw_value;
	}

	/* The HT-PHY's stock driver turns the radio off before the analog on */
	if (phy->type == B43_PHYTYPE_HT)
		b43_software_rfkill(dev, true);
	phy->ops->switch_analog(dev, true);
	if (phy->type == B43_PHYTYPE_HT)
		b43_phy_bw_reset(dev);
	b43_software_rfkill(dev, false);

	err = ops->init(dev);
	if (err) {
		b43err_restart(dev->wl, "PHY init failed\n");
		goto err_block_rf;
	}
	phy->do_full_init = false;

	/*
	 * The HT-PHY tuned the channel when its radio came on, before the
	 * init, and the LCN-PHY's and LCN40-PHY's inits tune it before their
	 * calibrations: their stock drivers do not tune it again.
	 */
	if (phy->type != B43_PHYTYPE_HT && phy->type != B43_PHYTYPE_LCN &&
	    phy->type != B43_PHYTYPE_LCN40) {
		err = b43_switch_channel(dev, phy->channel);
		if (err) {
			b43err_restart(dev->wl,
				       "PHY init: Channel switch to default failed\n");
			goto err_phy_exit;
		}
	}

	return 0;

err_phy_exit:
	phy->do_full_init = true;
	if (ops->exit)
		ops->exit(dev);
err_block_rf:
	b43_software_rfkill(dev, true);

	return err;
}

void b43_phy_exit(struct b43_wldev *dev)
{
	const struct b43_phy_operations *ops = dev->phy.ops;

	b43_software_rfkill(dev, true);
	dev->phy.do_full_init = true;
	if (ops->exit)
		ops->exit(dev);
}

bool b43_has_hardware_pctl(struct b43_wldev *dev)
{
	if (!dev->phy.hardware_power_control)
		return false;
	if (!dev->phy.ops->supports_hwpctl)
		return false;
	return dev->phy.ops->supports_hwpctl(dev);
}

void b43_radio_lock(struct b43_wldev *dev)
{
	u32 macctl;

#if B43_DEBUG
	B43_WARN_ON(dev->phy.radio_locked);
	dev->phy.radio_locked = true;
#endif

	macctl = b43_read32(dev, B43_MMIO_MACCTL);
	macctl |= B43_MACCTL_RADIOLOCK;
	b43_macctl_write(dev, macctl);
	/* Commit the write and wait for the firmware
	 * to finish any radio register access. */
	b43_read32(dev, B43_MMIO_MACCTL);
	udelay(10);
}

void b43_radio_unlock(struct b43_wldev *dev)
{
	u32 macctl;

#if B43_DEBUG
	B43_WARN_ON(!dev->phy.radio_locked);
	dev->phy.radio_locked = false;
#endif

	/* Commit any write */
	b43_read16(dev, B43_MMIO_PHY_VER);
	/* unlock */
	macctl = b43_read32(dev, B43_MMIO_MACCTL);
	macctl &= ~B43_MACCTL_RADIOLOCK;
	b43_macctl_write(dev, macctl);
}

void b43_phy_lock(struct b43_wldev *dev)
{
#if B43_DEBUG
	B43_WARN_ON(dev->phy.phy_locked);
	dev->phy.phy_locked = true;
#endif
	B43_WARN_ON(dev->dev->core_rev < 3);

	if (!b43_is_mode(dev->wl, NL80211_IFTYPE_AP))
		b43_power_saving_ctl_bits(dev, B43_PS_AWAKE);
}

void b43_phy_unlock(struct b43_wldev *dev)
{
#if B43_DEBUG
	B43_WARN_ON(!dev->phy.phy_locked);
	dev->phy.phy_locked = false;
#endif
	B43_WARN_ON(dev->dev->core_rev < 3);

	if (!b43_is_mode(dev->wl, NL80211_IFTYPE_AP))
		b43_power_saving_ctl_bits(dev, 0);
}

static inline void assert_mac_suspended(struct b43_wldev *dev)
{
	if (!B43_DEBUG)
		return;
	/*
	 * The AC and LCN40 PHYs check the MAC state at their entry points; the
	 * LCN-PHY's watchdog reads the PHY with the MAC enabled
	 */
	if (dev->phy.type == B43_PHYTYPE_AC ||
	    dev->phy.type == B43_PHYTYPE_LCN ||
	    dev->phy.type == B43_PHYTYPE_LCN40)
		return;
	if ((b43_status(dev) >= B43_STAT_INITIALIZED) &&
	    (dev->mac_suspended <= 0)) {
		b43dbg(dev->wl, "PHY/RADIO register access with "
		       "enabled MAC.\n");
		dump_stack();
	}
}

u16 b43_radio_read(struct b43_wldev *dev, u16 reg)
{
	assert_mac_suspended(dev);
	dev->phy.writes_counter = 1;
	return dev->phy.ops->radio_read(dev, reg);
}

void b43_radio_write(struct b43_wldev *dev, u16 reg, u16 value)
{
	assert_mac_suspended(dev);
	if (b43_bus_host_is_pci(dev->dev) && !b43_flush_writes(dev) &&
	    ++dev->phy.writes_counter > B43_MAX_WRITES_IN_ROW) {
		b43_read32(dev, B43_MMIO_MACCTL);
		dev->phy.writes_counter = 1;
	}
	dev->phy.ops->radio_write(dev, reg, value);
}

void b43_radio_mask(struct b43_wldev *dev, u16 offset, u16 mask)
{
	b43_radio_write16(dev, offset,
			  b43_radio_read16(dev, offset) & mask);
}

void b43_radio_set(struct b43_wldev *dev, u16 offset, u16 set)
{
	b43_radio_write16(dev, offset,
			  b43_radio_read16(dev, offset) | set);
}

void b43_radio_maskset(struct b43_wldev *dev, u16 offset, u16 mask, u16 set)
{
	b43_radio_write16(dev, offset,
			  (b43_radio_read16(dev, offset) & mask) | set);
}

bool b43_radio_wait_value(struct b43_wldev *dev, u16 offset, u16 mask,
			  u16 value, int delay, int timeout)
{
	u16 val;
	int i;

	for (i = 0; i < timeout; i += delay) {
		val = b43_radio_read(dev, offset);
		if ((val & mask) == value)
			return true;
		udelay(delay);
	}
	return false;
}

u16 b43_phy_read(struct b43_wldev *dev, u16 reg)
{
	assert_mac_suspended(dev);
	dev->phy.writes_counter = 1;

	if (dev->phy.ops->phy_read)
		return dev->phy.ops->phy_read(dev, reg);

	b43_write16f(dev, B43_MMIO_PHY_CONTROL, reg);
	return b43_read16(dev, B43_MMIO_PHY_DATA);
}

void b43_phy_write(struct b43_wldev *dev, u16 reg, u16 value)
{
	assert_mac_suspended(dev);
	if (b43_bus_host_is_pci(dev->dev) && !b43_flush_writes(dev) &&
	    ++dev->phy.writes_counter > B43_MAX_WRITES_IN_ROW) {
		b43_read16(dev, B43_MMIO_PHY_VER);
		dev->phy.writes_counter = 1;
	}

	if (dev->phy.ops->phy_write)
		return dev->phy.ops->phy_write(dev, reg, value);

	b43_write16f(dev, B43_MMIO_PHY_CONTROL, reg);
	b43_write16(dev, B43_MMIO_PHY_DATA, value);
}

void b43_phy_copy(struct b43_wldev *dev, u16 destreg, u16 srcreg)
{
	b43_phy_write(dev, destreg, b43_phy_read(dev, srcreg));
}

void b43_phy_mask(struct b43_wldev *dev, u16 offset, u16 mask)
{
	b43_phy_maskset(dev, offset, mask, 0);
}

void b43_phy_set(struct b43_wldev *dev, u16 offset, u16 set)
{
	b43_phy_maskset(dev, offset, 0xFFFF, set);
}

void b43_phy_maskset(struct b43_wldev *dev, u16 offset, u16 mask, u16 set)
{
	if (dev->phy.ops->phy_maskset) {
		assert_mac_suspended(dev);
		dev->phy.ops->phy_maskset(dev, offset, mask, set);
		dev->phy.writes_counter = 1;
	} else {
		b43_phy_write(dev, offset,
			      (b43_phy_read(dev, offset) & mask) | set);
	}
}

void b43_phy_put_into_reset(struct b43_wldev *dev)
{
	u32 tmp;

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		tmp &= ~B43_BCMA_IOCTL_GMODE;
		tmp |= B43_BCMA_IOCTL_PHY_RESET;
		tmp |= BCMN_IOCTL_FGC;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
		udelay(1);

		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		tmp &= ~BCMN_IOCTL_FGC;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
		udelay(1);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSLOW);
		tmp &= ~B43_TMSLOW_GMODE;
		tmp |= B43_TMSLOW_PHYRESET;
		tmp |= SSBN_TMSLOW_FGC;
		ssbn_write32(dev->dev->sdev, SSBN_TMSLOW, tmp);
		fsleep(1000);

		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSLOW);
		tmp &= ~SSBN_TMSLOW_FGC;
		ssbn_write32(dev->dev->sdev, SSBN_TMSLOW, tmp);
		fsleep(1000);

		break;
#endif
	}
}

void b43_phy_take_out_of_reset(struct b43_wldev *dev)
{
	u32 tmp;

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		/*
		 * Unset reset bit (with forcing clock). The AC's stock driver
		 * releases the force in the same write, 0x141, where b43 keeps
		 * it until the PHY clock is back, 0x143.
		 */
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		tmp &= ~B43_BCMA_IOCTL_PHY_RESET;
		tmp &= ~B43_BCMA_IOCTL_PHY_CLKEN;
		if (b43_is_ac_core(dev))
			tmp &= ~BCMN_IOCTL_FGC;
		else
			tmp |= BCMN_IOCTL_FGC;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
		udelay(1);

		/* Do not force clock anymore */
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		tmp &= ~BCMN_IOCTL_FGC;
		tmp |= B43_BCMA_IOCTL_PHY_CLKEN;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
		udelay(1);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		/* Unset reset bit (with forcing clock) */
		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSLOW);
		tmp &= ~B43_TMSLOW_PHYRESET;
		tmp &= ~B43_TMSLOW_PHYCLKEN;
		tmp |= SSBN_TMSLOW_FGC;
		ssbn_write32(dev->dev->sdev, SSBN_TMSLOW, tmp);
		ssbn_read32(dev->dev->sdev, SSBN_TMSLOW); /* flush */
		fsleep(1000);

		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSLOW);
		tmp &= ~SSBN_TMSLOW_FGC;
		tmp |= B43_TMSLOW_PHYCLKEN;
		ssbn_write32(dev->dev->sdev, SSBN_TMSLOW, tmp);
		ssbn_read32(dev->dev->sdev, SSBN_TMSLOW); /* flush */
		fsleep(1000);
		break;
#endif
	}
}

/* The channel cookie written by the PHY itself, as part of its switch */
static int b43_switch_channel_own_cookie(struct b43_wldev *dev,
					 unsigned int new_channel)
{
	int err;

	err = dev->phy.ops->switch_channel(dev, new_channel);
	if (err)
		return err;
	fsleep(8000);
	return 0;
}

int b43_switch_channel(struct b43_wldev *dev, unsigned int new_channel)
{
	struct b43_phy *phy = &(dev->phy);
	u16 channelcookie, savedcookie;
	int err;

	dev->rx_ht_valid = false;

	/*
	 * The AC microcode's cookie is the chanspec; the LCN40-PHY's stock
	 * driver writes the channel, unread, with the HT clock forced
	 * around the whole switch. Both PHYs write it themselves.
	 */
	if (phy->type == B43_PHYTYPE_AC || phy->type == B43_PHYTYPE_LCN40)
		return b43_switch_channel_own_cookie(dev, new_channel);

	/* First we set the channel radio code to prevent the
	 * firmware from sending ghost packets.
	 */
	channelcookie = new_channel;
	if (b43_is_40mhz(dev))
		channelcookie = b43_phy_center_channel(dev) |
				B43_SHM_SH_CHAN_40MHZ;
	if (b43_current_band(dev->wl) == NL80211_BAND_5GHZ)
		channelcookie |= B43_SHM_SH_CHAN_5GHZ;
	savedcookie = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_CHAN);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_CHAN, channelcookie);

	/* Now try to switch the PHY hardware channel. */
	err = phy->ops->switch_channel(dev, new_channel);
	if (err)
		goto err_restore_cookie;

	/* Wait for the radio to tune to the channel and stabilize. */
	fsleep(8000);

	return 0;

err_restore_cookie:
	b43_shm_write16(dev, B43_SHM_SHARED,
			B43_SHM_SH_CHAN, savedcookie);

	return err;
}

void b43_software_rfkill(struct b43_wldev *dev, bool blocked)
{
	struct b43_phy *phy = &dev->phy;

	b43_mac_suspend(dev);
	phy->ops->software_rfkill(dev, blocked);
	phy->radio_on = !blocked;
	b43_mac_enable(dev);
}

/*
 * b43_phy_txpower_adjust_work - TX power workqueue.
 *
 * Workqueue for updating the TX power parameters in hardware.
 */
void b43_phy_txpower_adjust_work(struct work_struct *work)
{
	struct b43_wl *wl = container_of(work, struct b43_wl,
					 txpower_adjust_work);
	struct b43_wldev *dev;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;

	if (likely(dev && (b43_status(dev) >= B43_STAT_STARTED)))
		dev->phy.ops->adjust_txpower(dev);
}

void b43_phy_txpower_check(struct b43_wldev *dev, unsigned int flags)
{
	struct b43_phy *phy = &dev->phy;
	unsigned long now = jiffies;
	enum b43_txpwr_result result;

	if (!(flags & B43_TXPWR_IGNORE_TIME)) {
		/* Check if it's time for a TXpower check. */
		if (time_before(now, phy->next_txpwr_check_time))
			return; /* Not yet */
	}
	/* The next check will be needed in two seconds, or later. */
	phy->next_txpwr_check_time = round_jiffies(now + secs_to_jiffies(2));

	if ((dev->dev->board_vendor == SSBN_BOARDVENDOR_BCM) &&
	    (dev->dev->board_type == SSBN_BOARD_BU4306))
		return; /* No software txpower adjustment needed */

	result = phy->ops->recalc_txpower(dev, !!(flags & B43_TXPWR_IGNORE_TSSI));
	if (result == B43_TXPWR_RES_DONE)
		return; /* We are done. */
	B43_WARN_ON(result != B43_TXPWR_RES_NEED_ADJUST);
	B43_WARN_ON(phy->ops->adjust_txpower == NULL);

	/* We must adjust the transmission power in hardware.
	 * Schedule b43_phy_txpower_adjust_work(). */
	ieee80211_queue_work(dev->wl->hw, &dev->wl->txpower_adjust_work);
}

int b43_phy_shm_tssi_read(struct b43_wldev *dev, u16 shm_offset)
{
	const bool is_ofdm = (shm_offset != B43_SHM_SH_TSSI_CCK);
	unsigned int a, b, c, d;
	unsigned int average;
	u32 tmp;

	tmp = b43_shm_read32(dev, B43_SHM_SHARED, shm_offset);
	a = tmp & 0xFF;
	b = (tmp >> 8) & 0xFF;
	c = (tmp >> 16) & 0xFF;
	d = (tmp >> 24) & 0xFF;
	if (a == 0 || a == B43_TSSI_MAX ||
	    b == 0 || b == B43_TSSI_MAX ||
	    c == 0 || c == B43_TSSI_MAX ||
	    d == 0 || d == B43_TSSI_MAX)
		return -ENOENT;
	/* The values are OK. Clear them. */
	tmp = B43_TSSI_MAX | (B43_TSSI_MAX << 8) |
	      (B43_TSSI_MAX << 16) | (B43_TSSI_MAX << 24);
	b43_shm_write32(dev, B43_SHM_SHARED, shm_offset, tmp);

	if (is_ofdm) {
		a = (a + 32) & 0x3F;
		b = (b + 32) & 0x3F;
		c = (c + 32) & 0x3F;
		d = (d + 32) & 0x3F;
	}

	/* Get the average of the values with 0.5 added to each value. */
	average = (a + b + c + d + 2) / 4;
	if (is_ofdm) {
		/* Adjust for CCK-boost */
		if (b43_hf_read(dev) & B43_HF_CCKBOOST)
			average = (average >= 13) ? (average - 13) : 0;
	}

	return average;
}

/* The microcode leaves each core's power summed over 512 samples. Returns
 * the noisier core in dBm, or 0 if the sample is missing. */
int b43_noise_pwr_dbm(const u32 *pwr, unsigned int cores, int offset)
{
	int noise = INT_MIN;
	unsigned int core;
	u32 any = 0;

	for (core = 0; core < cores; core++)
		any |= pwr[core];
	if (!any)
		return 0;

	for (core = 0; core < cores; core++) {
		u32 p = pwr[core] >> 9;
		int db = 0;

		/* 3 dB per bit, 2 for the next bit */
		if (p >= 2)
			db = 3 * ilog2(p) + 2 * ((p >> (ilog2(p) - 1)) & 1);
		noise = max(noise, db + offset);
	}
	return noise;
}

void b43_phyop_switch_analog_generic(struct b43_wldev *dev, bool on)
{
	b43_write16(dev, B43_MMIO_PHY0, on ? 0 : 0xF4);
}


bool b43_is_40mhz(struct b43_wldev *dev)
{
	return dev->phy.chandef->width == NL80211_CHAN_WIDTH_40;
}

/* The microcode takes the centre channel of a 40 MHz channel. */
unsigned int b43_phy_center_channel(struct b43_wldev *dev)
{
	return ieee80211_frequency_to_channel(dev->phy.chandef->center_freq1);
}

/*
 * The stock driver of the HT-PHY and of the LCN40-PHY, when the width differs
 * from the one the core runs, resets the PHY with the core's new width
 * (IOCTL 0x2055, 0x209d, 0x2093, 0x2095 at 40 MHz on the R6400 and on the
 * HP 2230) and switches the analog on again: the HT-PHY's between the analog
 * switch of the PHY init and the radio, the LCN40-PHY's in its radio's
 * switch on.
 */
void b43_phy_bw_reset(struct b43_wldev *dev)
{
#ifdef CONFIG_B43_NEXT_BCMA
	u32 bits = b43_is_40mhz(dev) ? B43_BCMA_IOCTL_PHY_BW_40MHZ :
				       B43_BCMA_IOCTL_PHY_BW_20MHZ;
	u32 tmp;

	if (dev->dev->bus_type != B43_BUS_BCMA ||
	    (dev->phy.bw_clkbits ?: B43_BCMA_IOCTL_PHY_BW_20MHZ) == bits)
		return;
	dev->phy.bw_clkbits = bits;
	tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
	tmp &= ~B43_BCMA_IOCTL_PHY_BW;
	tmp |= bits | B43_BCMA_IOCTL_PHY_RESET;
	bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
	udelay(2);
	b43_phy_take_out_of_reset(dev);
	dev->phy.ops->switch_analog(dev, true);
#endif
}

/* https://bcm-v4.sipsolutions.net/802.11/PHY/N/BmacPhyClkFgc */
/*
 * The PHY clock and bandwidth field of the core's IOCTL (B43_BCMA_IOCTL_PHY_BW),
 * kept in dev->phy so that the PHY reset of the next core reset restores it:
 * the stock driver's core reset carries the width the PHY last ran at.
 */
void b43_phy_bw_clk_set(struct b43_wldev *dev, u32 bits)
{
#ifdef CONFIG_B43_NEXT_BCMA
	u32 tmp;

	if (dev->dev->bus_type != B43_BUS_BCMA)
		return;
	dev->phy.bw_clkbits = bits;
	tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
	tmp &= ~B43_BCMA_IOCTL_PHY_BW;
	tmp |= bits;
	bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
	bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
#endif
}

bool b43_phy_force_clock(struct b43_wldev *dev, bool force)
{
	u32 tmp;
	bool was_forced = false;

	WARN_ON(dev->phy.type != B43_PHYTYPE_N &&
		dev->phy.type != B43_PHYTYPE_HT &&
		dev->phy.type != B43_PHYTYPE_AC);

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		was_forced = !!(tmp & BCMN_IOCTL_FGC);
		if (force)
			tmp |= BCMN_IOCTL_FGC;
		else
			tmp &= ~BCMN_IOCTL_FGC;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
		/* The AC and HT cores' stock driver reads the IOCTL back. */
		if (dev->phy.type == B43_PHYTYPE_AC ||
		    dev->phy.type == B43_PHYTYPE_HT)
			bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSLOW);
		was_forced = !!(tmp & SSBN_TMSLOW_FGC);
		if (force)
			tmp |= SSBN_TMSLOW_FGC;
		else
			tmp &= ~SSBN_TMSLOW_FGC;
		ssbn_write32(dev->dev->sdev, SSBN_TMSLOW, tmp);
		break;
#endif
	}

	return was_forced;
}
