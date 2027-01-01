// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom B43 wireless driver
 * IEEE 802.11ac AC-PHY support
 *
 * Copyright (c) 2015 Rafał Miłecki <zajec5@gmail.com>
 * Copyright (c) 2026 Alessio Ferri <alessio.ferri.3012@gmail.com>
 * Copyright (c) 2026 Andreas Wendleder <andreas.wendleder@proton.me>
 * Copyright (c) 2026 Ville Takio <ville+git@takio.fi>
 * Copyright (c) 2026 Erik Conijn <egc112@msn.com>
 *
 * Transcription conventions for the whole file:
 *
 * - b43_phy_maskset() and b43_radio_maskset() are used even for a plain OR or
 *   AND: the stock driver emits PHY.MOD with an explicit mask, which
 *   phy_set() and phy_mask() would emit as mask=0x0000. A pulse is therefore
 *   a pair of masksets: val=<bit> mask=<bit>, then val=0 mask=<bit>.
 * - a read whose value is not needed keeps its place in the bus order. If
 *   its purpose is not understood it goes through a _log accessor
 *   (b43_phy_read_log(), b43_radio_read_log(), b43_shm_read16_log(),
 *   b43_actab_read_log()), because a read with no consumer may be a logic
 *   error; if it is understood -- a statistics poll, a FIFO drain, a cell
 *   read before its overwrite -- it uses the plain accessor.
 * - a read the stock driver writes back later is kept and written back, not
 *   replaced by the value the captures show.
 * - the table write gate is taken with b43_phy_ac_tbl_write_lock() and
 *   released with b43_phy_ac_tbl_write_unlock(), nested as the stock driver
 *   nests them: the unlock of a lock that found the gate locked is a relock.
 *   "self-contained" is a table write with its own pair
 *   (b43_actab_*_scoped), as opposed to the variants that work inside a
 *   gate the caller holds.
 * - "the observed order" means the order comes from a capture and must not
 *   be rearranged; the op-for-op comparison checks it.
 *
 * The #NNNNN indices are episode positions in a reference capture. The index
 * spaces of the captures overlap, so a bare index can resolve to several ops:
 * check it with `b43trace anchors span` before relying on it.
 */

#include <linux/bitfield.h>
#include <linux/iopoll.h>
#include <linux/slab.h>
#include "b43.h"
#include "phy_ac.h"
#include "phy_common.h"
#include "tables_phy_ac.h"
#include "radio_2069.h"
#include "main.h"
#include "rates.h"
#include "calstat.h"
#include "calibrate.h"

/* The check of B43_PHY_AC_REQUIRE(): true when @func must return. */
bool b43_phy_ac_require_failed(struct b43_wldev *dev, u16 want, u16 forbid,
			       const char *func)
{
	u16 sm = b43_phy_ac_status(dev);

	if (sm & B43_PHY_AC_STATE_FAULTED)
		return true;
	if ((sm & want) == want && !(sm & forbid))
		return false;
	b43err(dev->wl, "phy_ac: %s precondition failed: "
	       "status=0x%04x want=0x%04x forbid=0x%04x\n",
	       func, sm, want, forbid);
	dev->phy.ac->status_mask |= B43_PHY_AC_STATE_FAULTED;
	return true;
}

/*
 * Force the PHY clock on or release it. The stock driver pairs the core's
 * forced gated clock with the MAC's side of it in PSM_PHY_HDR: set after the
 * IOCTL on the way in, cleared to CLOCK_EN before it on the way out (0x0006
 * and 0x0002 at the bus, 52 times each on the agcombo ch36 attach).
 */
static void b43_phy_ac_force_clock(struct b43_wldev *dev, bool force)
{
	if (force) {
		b43_phy_force_clock(dev, true);
		b43_write16(dev, B43_MMIO_PSM_PHY_HDR,
			    B43_PSM_HDR_MAC_PHY_CLOCK_EN |
			    B43_PSM_HDR_MAC_PHY_FORCE_CLK);
		return;
	}
	b43_write16(dev, B43_MMIO_PSM_PHY_HDR, B43_PSM_HDR_MAC_PHY_CLOCK_EN);
	b43_phy_force_clock(dev, false);
}

static void b43_phy_ac_radar_work(struct work_struct *work);

/* Basic PHY ops */

static int b43_phy_ac_op_allocate(struct b43_wldev *dev)
{
	struct b43_phy_ac *phy_ac;

	phy_ac = devm_kzalloc(dev->dev->dev, sizeof(*phy_ac), GFP_KERNEL);
	if (!phy_ac)
		return -ENOMEM;
	dev->phy.ac = phy_ac;
	/* The host flags reach the cells only from the bring-up's point */
	dev->mhf_hold = true;
	INIT_DELAYED_WORK(&dev->phy.work, b43_phy_ac_radar_work);

	return 0;
}

/*
 * The chipcommon chipcontrol bits the FEM setup sets go back to their
 * power-on state: chipcommon outlives the core's resets and a module
 * reload, so a driver loaded after this one in the same boot would
 * otherwise find them set without setting them itself.
 */
static void b43_phy_ac_op_free(struct b43_wldev *dev)
{
	struct b43_phy *phy = &dev->phy;
	struct b43_phy_ac *phy_ac = phy->ac;

	if (phy_ac && phy_ac->chipctl_set)
		bcmn_cc_mask32(&dev->dev->bdev->bus->drv_cc, BCMN_CC_CHIPCTL,
			       ~phy_ac->chipctl_set);
}

static void b43_phy_ac_chipctl_set(struct b43_wldev *dev, u32 bits)
{
	bcmn_cc_set32(&dev->dev->bdev->bus->drv_cc, BCMN_CC_CHIPCTL, bits);
	dev->phy.ac->chipctl_set |= bits;
}

static void b43_phy_ac_op_maskset(struct b43_wldev *dev, u16 reg, u16 mask,
				  u16 set)
{
	b43_write16f(dev, B43_MMIO_PHY_CONTROL, reg);
	b43_write16(dev, B43_MMIO_PHY_DATA,
		    (b43_read16(dev, B43_MMIO_PHY_DATA) & mask) | set);
}

static u16 b43_phy_ac_op_radio_read(struct b43_wldev *dev, u16 reg)
{
	b43_write16f(dev, B43_MMIO_RADIO24_CONTROL, reg);
	return b43_read16(dev, B43_MMIO_RADIO24_DATA);
}

static void b43_phy_ac_op_radio_write(struct b43_wldev *dev, u16 reg,
				      u16 value)
{
	b43_write16f(dev, B43_MMIO_RADIO24_CONTROL, reg);
	b43_write16(dev, B43_MMIO_RADIO24_DATA, value);
}

static unsigned int b43_phy_ac_op_get_default_chan(struct b43_wldev *dev)
{
	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ)
		return 11;
	return 36;
}

static void b43_phy_ac_txpwrctrl_setup(struct b43_wldev *dev, u16 freq);
static bool b43_phy_ac_txpwr_recalc(struct b43_wldev *dev);

/*
 * The periodic work, split the way the b43 core splits it:
 *
 * 1. recalc_txpower / adjust_txpower are the TX power target. The core calls
 *    recalc from b43_op_config() and every minute, and adjust writes the
 *    target only when recalc says it moved, as the vendor and
 *    b43_nphy_op_recalc_txpower() do; the computation is
 *    b43_phy_ac_txpwr_recalc(). The channel setup computes the same target
 *    before its own two writes, so the core's calls change something only
 *    when the regulatory ceiling did.
 *
 * 2. CRS min power is the pwork_60sec hook: the high byte of 0x0324 and
 *    friends is reset once in op_switch_channel, the low byte is the crsmin
 *    chain's threshold (ladder, per-bandwidth anchoring, clamp and cold
 *    bump, verified against the d6220 7.14 blob) over the per-chain ring the
 *    watchdog fills from the noise window.
 *
 * 3. The periodic cycle on 0x0725/0x0925 is the tempsense in
 *    b43_phy_ac_watchdog(), every temps_period turns of pwork_1sec.
 */
static enum b43_txpwr_result
b43_phy_ac_op_recalc_txpower(struct b43_wldev *dev, bool ignore_tssi)
{
	B43_AC_FN();
	bool recomputed = b43_phy_ac_txpwr_recalc(dev);

	if (!recomputed && !dev->phy.ac->txpwr_adjust_due)
		return B43_TXPWR_RES_DONE;

	return B43_TXPWR_RES_NEED_ADJUST;
}

static void b43_phy_ac_txpwr_adjust(struct b43_wldev *dev);

/*
 * Runs from the TX power work with the MAC enabled, and the tables it
 * programs want it suspended. The stock driver's BSS mode block that
 * precedes it -- TBTT hold, AP and INFRA, PRETBTT, beacon promiscuity -- is
 * b43_adjust_opmode() and b43_set_pretbtt() in main.c and
 * b43_beacon_set_interval() in beacon.c.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   13665-14082]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   9295-9714]
 */
static void b43_phy_ac_op_adjust_txpower(struct b43_wldev *dev)
{
	B43_AC_FN();
	b43_mac_suspend(dev);
	b43_phy_ac_txpwr_adjust(dev);
	b43_mac_enable(dev);
	dev->phy.ac->txpwr_adjust_due = false;
}

/*
 * prepare_structs is called by the b43 core after allocate and before init.
 */
static void b43_phy_ac_op_prepare_structs(struct b43_wldev *dev)
{
	struct b43_phy_ac *phy_ac = dev->phy.ac;
	bool attached;
	u16 pmu_req;
	unsigned int i;

	/*
	 * b43_wireless_core_init() calls this on every ifconfig up, but some
	 * state must survive a down/up and be reset only by a module reload:
	 *
	 * - the attach part of the cold preamble, which runs once per probe;
	 * - the PMU request that preamble leaves raised until the first
	 *   bring-up, since no reset lowers the chipcommon bit.
	 *
	 * Both are zeroed by the devm_kzalloc in op_allocate().
	 */
	attached = phy_ac->attach_preamble_done;
	pmu_req = phy_ac->status_mask & B43_PHY_AC_STATE_PMU_REQ;

	memset(phy_ac, 0, sizeof(*phy_ac));

	phy_ac->attach_preamble_done = attached;
	phy_ac->status_mask = pmu_req;
	/* 0x?678 as every capture reads it, until the first save */
	for (i = 0; i < ARRAY_SIZE(phy_ac->r0678_txcal); i++)
		phy_ac->r0678_txcal[i] = phy_ac->r0678_rxgain[i] = 0x0008;
}

/*
 * The two AFE power banks. OFF is the 0x173e..0x1720 bank with 0x1721=0xffff,
 * 0x1725=0x1fff and 0x1720=0x03ff, every AFE block powered down: it closes
 * every `wl down` and opens the attach, twice. ON is the four-write bank
 * with 0x1721=0x5000 and 0x1720=0x0180: the front end powering up for the
 * channel switch.
 */
enum b43_phy_ac_afe_mode {
	B43_PHY_AC_AFE_ON,	/* front-end powered, ready for the switch */
	B43_PHY_AC_AFE_OFF,	/* front-end powered down: attach and wl down */
};

static void b43_phy_ac_enable_afe(struct b43_wldev *dev,
				  enum b43_phy_ac_afe_mode mode);
static void b43_phy_ac_down(struct b43_wldev *dev);

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   1252-1271]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   618-637]
 */
static void b43_phy_ac_mode_init(struct b43_wldev *dev)
{
	B43_AC_FN();

	b43_phy_write(dev, 0x0410, 0x0077);

	/* 0x17xx-page clears */
	b43_phy_write(dev, 0x173e, 0x0000);
	b43_phy_write(dev, 0x1725, 0x0000);
	b43_phy_write(dev, 0x1722, 0x0000);
	b43_phy_write(dev, 0x1723, 0x0000);
	b43_phy_write(dev, 0x1724, 0x0000);
	b43_phy_write(dev, 0x1725, 0x0000);
	b43_phy_write(dev, 0x1726, 0x0000);
	b43_phy_write(dev, 0x1727, 0x0000);
	b43_phy_write(dev, 0x1750, 0x0000);

	/*
	 * Through the helper rather than inline, so that @status_mask follows
	 * the hardware: b43_phy_ac_channel_setup() requires the shadow to match
	 * the registers.
	 */
	b43_phy_ac_enable_afe(dev, B43_PHY_AC_AFE_ON);

	/*
	 * RMW pairs: read the base-page register, OR in the bit, write the
	 * 0x17xx mirror, each read right before its write as in the stock
	 * driver. Both base values read 0 on the reference board.
	 */
	b43_phy_write(dev, 0x173a, b43_phy_read_log(dev, 0x073a) | 0x0100);
	b43_phy_write(dev, 0x1725, b43_phy_read_log(dev, B43_PHY_AC_AFE_C1) | 0x0400);
}

/*
 * Initial ADC gain words. Both the value pair and the number of passes
 * follow the bring-up phase, not the chip. adc_reset() later rewrites
 * 0x03ac and 0x032c.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   4988-5006]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   638-676]
 */
static void b43_phy_ac_init_regs(struct b43_wldev *dev)
{
	B43_AC_FN();
	static const u16 hi_regs[8] = { 0x033a, 0x033b, 0x033e, 0x033f,
					0x0342, 0x0343, 0x0346, 0x0347 };
	static const u16 lo_regs[8] = { 0x033c, 0x033d, 0x0340, 0x0341,
					0x0344, 0x0345, 0x0348, 0x0349 };
	/*
	 * First bring-up: one pass with 0x097a/0x08fa. Later ones: two passes
	 * with 0x03bf/0x0340. Both seen on the d6220 and on agcombo.
	 */
	u16 saved;
	bool first = dev->phy.do_full_init;
	bool two_pass = !first;
	u16 hi = first ? 0x097a : 0x03bf;
	u16 lo = first ? 0x08fa : 0x0340;
	unsigned int pass, passes = two_pass ? 2 : 1;
	unsigned int i;

	/*
	 * On a warm cycle init_regs runs before tables_init and cycles the
	 * table-write gate itself (0x019e bit 1 set, then cleared). On a first
	 * bring-up tables_init has already run and released it.
	 */
	if (!first) {
		saved = b43_phy_ac_tbl_write_lock(dev);
		b43_phy_ac_tbl_write_unlock(dev, saved);
	}

	b43_phy_write(dev, 0x1645, 0x025c);

	for (pass = 0; pass < passes; pass++) {
		for (i = 0; i < 8; i++)
			b43_phy_write(dev, hi_regs[i], hi);
		for (i = 0; i < 8; i++)
			b43_phy_write(dev, lo_regs[i], lo);
	}
}

/* 5 GHz pa5ga subband group (0..3) for a channel freq, per subband5gver. */
static unsigned int b43_phy_ac_pa5g_group(struct b43_wldev *dev, u16 freq)
{
	switch (dev->dev->bus_sprom->subband5gver) {
	case 4:
		if (freq < 5250)
			return 0;
		if (freq < 5500)
			return 1;
		if (freq > 5744)
			return 3;
		return 2;
	case 1:
		if (freq < 5250)
			return 0;
		if (freq > 5744)
			return 2;
		return 1;
	case 0:
		if (freq < 5500)
			return 0;
		if (freq < 5745)
			return 1;
		return 2;
	default:
		if (freq < 5100)
			return 0;
		if (freq > 5499)
			return 2;
		return 1;
	}
}

static void b43_phy_ac_clip_det(struct b43_wldev *dev, bool enable);
static void b43_phy_ac_cca_pulse(struct b43_wldev *dev);
static void b43_phy_ac_rxgain_perchan_tail(struct b43_wldev *dev);
static void b43_phy_ac_iq_acc_peek(struct b43_wldev *dev, unsigned int core,
				   bool measurement);
static void b43_phy_ac_loopback_gain_search(struct b43_wldev *dev);
static void b43_phy_ac_pmu_req(struct b43_wldev *dev, bool on);
static void b43_phy_ac_wd_stats_clear(struct b43_wldev *dev);
static void b43_phy_ac_noise_sample_request(struct b43_wldev *dev);
static void b43_phy_ac_radio_percore_setup_1(struct b43_wldev *dev);
static void b43_phy_ac_tx_gain_bbmult_load(struct b43_wldev *dev);
static bool b43_phy_ac_may_calibrate_tx(struct b43_wldev *dev);
static void b43_phy_ac_radar_thresh(struct b43_wldev *dev);
static void b43_phy_ac_radar_arm(struct b43_wldev *dev, bool on);
static bool b43_phy_ac_calibrate(struct b43_wldev *dev);
static void b43_phy_ac_loopback_radio_restore(struct b43_wldev *dev);

/*
 * Low three bits of radio 0x066d, the only per-channel radio value that does
 * not come through the channel table; the upper bits are 0x18c0 on every
 * capture. On 5 GHz four codes keyed on the primary channel's frequency
 * alone (the d6220 sweep gives a channel the same code at 20, 40 and 80 MHz):
 *
 *   4  below 5240      3  5240 to 5499      1  5500 to 5539      0  from 5540
 *
 * Exact on all 26 sweep configurations. The code skips 2, so this is a
 * measured step function: a formula in frequency would extrapolate past the
 * four groups the captures pin. On 2.4 GHz the code is 0 on every channel
 * (ch1-13 on the MacBook, ch1-11 on the archer-t5e).
 */
static u16 b43_radio_2069_cal_066d(u16 freq)
{
	u16 code;

	if (freq < 5000)
		code = 0;
	else if (freq < 5240)
		code = 4;
	else if (freq < 5500)
		code = 3;
	else if (freq < 5540)
		code = 1;
	else
		code = 0;

	return 0x18c0 | code;
}

/*
 * Per-core AFE and radio-LPF stage setup. The stock driver runs it twice in
 * a bring-up with this same body, differing only in the 0x3800 field of
 * 0x0728 (@afe_728): 0x0800 from op_software_rfkill(), right after RC-cal
 * and the 0x08ea RCCAL_EN cleanup, 0x0000 from channel_setup(). Each caller
 * has its own preamble (0x08ea write, 0x02d1/0x02d2 mods).
 *
 * The radio 0x0049 writes read back 0x0030 or 0x0000 in the trace: results
 * of clearing fields over differing prior state, not literals, hence plain
 * field masks. It iterates num_cores, not the coremask: every present core
 * is powered at that point. Purpose not verified; named for its registers.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   1112-1201, 5163-5252]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   478-567, 833-922]
 */
static void b43_radio_2069_afe_lpf_stage(struct b43_wldev *dev, u16 afe_728)
{
	B43_AC_FN();
	static const u16 clr49[] = {
		0xe000, 0x1800, 0x0400, 0x0300, 0x0040, 0x0080,
	};
	u8 core, num_cores = dev->phy.ac->num_cores;
	unsigned int k;

	for (core = 0; core < num_cores; core++) {
		u16 co = core * 0x200;

		b43_phy_maskset(dev, 0x0728 + co, (u16)~0x3800, afe_728);
		b43_phy_maskset(dev, 0x0721 + co, (u16)~0x4000, 0x4000);
	}
	for (core = 0; core < num_cores; core++) {
		u16 co = core * 0x200;

		b43_radio_set(dev, 0x0045 + co, 0x0080);
		for (k = 0; k < ARRAY_SIZE(clr49); k++)
			b43_radio_mask(dev, 0x0049 + co, (u16)~clr49[k]);
	}
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5024-5127]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   694-797]
 */
static void b43_radio_2069_channel_setup(struct b43_wldev *dev,
					  const struct b43_phy_ac_channeltab_e_radio2069 *e)
{
	B43_AC_FN();
	if (!e)
		return;

	/*
	 * AFE gate pulse on bit 8 of 0x0728, in every d6220 and agcombo
	 * capture right after the RX freeze and before the channel-setup
	 * radio writes. Meaning not established; b43_radio_2069_afe_lpf_stage()
	 * pulses the same bit.
	 */
	b43_phy_maskset(dev, 0x0728, (u16)~0x0100, 0x0100);
	udelay(1);
	b43_phy_maskset(dev, 0x0728, (u16)~0x0100, 0x0000);

	r2069_upload_chantab(dev, e);

	/* Radio cal constants, right after the channel table writes. */
	b43_radio_write(dev, 0x066d,
			b43_radio_2069_cal_066d(dev->phy.ac->cal_freq));
	b43_radio_write(dev, 0x0893, 0x0001);

	/*
	 * These two change at 80 MHz only: 0x0185 and 0x00ac at 20 and 40,
	 * 0x0188 and 0x010c at 80. Constant across every channel of the cold
	 * sweep within each group.
	 */
	if (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_80) {
		b43_radio_write(dev, 0x0145, 0x0188);
		b43_radio_write(dev, 0x0146, 0x010c);
	} else {
		b43_radio_write(dev, 0x0145, 0x0185);
		b43_radio_write(dev, 0x0146, 0x00ac);
	}

	/* 0x0723 = 0x03e0, channel-invariant across every d6220 and agcombo
	 * capture, immediately before the 0x0645 maskset. */
	b43_radio_write(dev, 0x0723, 0x03e0);

	b43_radio_maskset(dev, 0x0645, (u16)~0x7000, 0x7000);

	/* 5 GHz only: on 2.4 GHz the MacBook and the archer-t5e go from the
	 * 0x0645 maskset straight to 0x0723 = 0x83e0. */
	if (b43_current_band(dev->wl) == NL80211_BAND_5GHZ) {
		b43_radio_maskset(dev, 0x08c9, (u16)~0xff00, 0x0000);
		b43_radio_maskset(dev, 0x08c9, (u16)~0x00ff, 0x0002);
		b43_radio_write(dev,   0x08ca, 0x0002);
		b43_radio_maskset(dev, 0x08cc, (u16)~0x00ff, 0x0002);
		b43_radio_maskset(dev, 0x08cc, (u16)~0xff00, 0xff00);
		b43_radio_write(dev,   0x08c7, 0xffff);
		b43_radio_write(dev,   0x08c8, 0xffff);
	}

	b43_radio_write(dev,   0x0723, 0x83e0);

	/*
	 * One extra write on the lowest 40 MHz block of the band, right after
	 * the one above and on the chain below it: 0x83e9 against 0x83e0, the
	 * same register with the low nibble set. The ch36 block sits against
	 * the bottom of U-NII-1, centre 5190 MHz.
	 *
	 * Twenty-one observations agree (d6220 cold, agcombo cold and hot):
	 * three positive on ch36/40 and eighteen negative on every other 40 MHz
	 * channel. ch36 at 80 MHz does not get it, so the width is part of the
	 * condition. "Lowest 40 MHz block" and "5190 MHz exactly" cannot be
	 * told apart: no 40 MHz block sits below this one.
	 */
	if (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_40 &&
	    dev->phy.ac->cal_freq == 5190)
		b43_radio_write(dev, 0x0523, 0x83e9);

	/*
	 * VCO and PLL enable. The rfpll writes above set the reference; this
	 * sequence kicks the loop, and the PLL locks within the roughly 15us of
	 * the udelays below.
	 *
	 * The lock verify, bit 8 of radio 0x090b, lives in
	 * b43_phy_ac_txpwrctrl_enable() instead: the vendor emits that peek
	 * immediately before the RX release, not here. The chip stays in the
	 * RX freeze for tens of milliseconds while the channel setup runs, so
	 * by the time the lock is checked it has long since been achieved.
	 */
	b43_radio_maskset(dev, 0x08e5, (u16)~0x4000, 0x0000);
	b43_radio_maskset(dev, 0x08d0, (u16)~0x0001, 0x0000);
	b43_radio_maskset(dev, 0x08e8, (u16)~0x0040, 0x0000);
	b43_radio_maskset(dev, 0x08dc, (u16)~0x2000, 0x0000);
	udelay(11);
	b43_radio_maskset(dev, 0x08d0, (u16)~0x0001, 0x0001);
	b43_radio_maskset(dev, 0x08e8, (u16)~0x0040, 0x0040);
	udelay(1);
	b43_radio_maskset(dev, 0x08dc, (u16)~0x2000, 0x2000);
	udelay(60);
}

#define R2069_RCCAL_POLL_MAX	100
#define R2069_PWRON_POLL_MAX	100

static inline void r2069_mod(struct b43_wldev *dev, u16 reg, u16 mask, u16 val)
{
	b43_radio_maskset(dev, reg, (u16)~mask, val & mask);
}

/*
 * Pass 0/1 common preamble: program the engine for this pass.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   911-923, 956-968, 1025-1037]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   293-305, 338-350, 401-413]
 */
static void b43_r2069_rccal_setup(struct b43_wldev *dev, unsigned int pass)
{
	const struct r2069_rccal_pass *p = &r2069_rccal_passes[pass];

	B43_AC_FN();
	r2069_mod(dev, R2069_RCCAL_CFG, R2069_RCCAL_CFG_INIT,
		  p->init ? R2069_RCCAL_CFG_INIT : 0);
	r2069_mod(dev, R2069_RCCAL_CFG, R2069_RCCAL_CFG_MODE,
		  FIELD_PREP(R2069_RCCAL_CFG_MODE, p->mode));
	r2069_mod(dev, R2069_RCCAL_KICK, R2069_RCCAL_KICK_NLOOP,
		  FIELD_PREP(R2069_RCCAL_KICK_NLOOP, p->nloop));
	b43_radio_write(dev, R2069_RCCAL_SEED, p->seed);
}

/*
 * Kick the engine and poll the done bit.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   924-947, 969-994, 1062-1089]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   306-329, 351-370, 438-455]
 */
static bool b43_r2069_rccal_run(struct b43_wldev *dev)
{
	B43_AC_FN();
	u16 stat;
	bool done;

	r2069_mod(dev, R2069_RCCAL_CFG, R2069_RCCAL_CFG_START, 0);
	udelay(1);
	r2069_mod(dev, R2069_RCCAL_CFG, R2069_RCCAL_CFG_START,
		  R2069_RCCAL_CFG_START);
	udelay(35);
	r2069_mod(dev, R2069_RCCAL_KICK, R2069_RCCAL_KICK_GO, R2069_RCCAL_KICK_GO);

	done = !read_poll_timeout(b43_radio_read, stat,
				  stat & R2069_RCCAL_STAT_DONE, 100,
				  100 * R2069_RCCAL_POLL_MAX, true,
				  dev, R2069_RCCAL_STAT);

	r2069_mod(dev, R2069_RCCAL_KICK, R2069_RCCAL_KICK_GO, 0);

	return done;
}

/* Pass 1: the measured RC code into the per-core trim registers. */
static void b43_r2069_rccal_apply_code(struct b43_wldev *dev)
{
	u16 code = b43_radio_read_log(dev, R2069_RCCAL_G) & R2069_RCCAL_G_CODE;
	unsigned int core;

	b43_cal_report(dev, AC_CAL_RCCAL_CODE, code);

	/*
	 * Per silicon core: RC-time-constant trim applies to every powered core,
	 * incl. the antenna-less core 2 (all three cores).
	 * Unlike AFE cal (afecal), this is not per-active-chain.
	 */
	for (core = 0; core < dev->phy.ac->num_cores; core++) {
		u16 stride = (u16)(core << 9);

		r2069_mod(dev, R2069_RCCAL_P1_A | stride, R2069_RCCAL_P1_CODE, code);
		r2069_mod(dev, R2069_RCCAL_P1_B | stride, R2069_RCCAL_P1_CODE, code);
	}
}

/*
 * Pass 2 arm: the fixed per-core trim, before running the engine; the
 * measurement enable goes off again in b43_r2069_rccal_disarm_p2b().
 */
static void b43_r2069_rccal_apply_fixed(struct b43_wldev *dev)
{
	unsigned int core;

	/* Per silicon core, as b43_r2069_rccal_apply_code() (all three). */
	for (core = 0; core < dev->phy.ac->num_cores; core++) {
		u16 stride = (u16)(core << 9);

		r2069_mod(dev, R2069_RCCAL_P2_A | stride, R2069_RCCAL_P2_A_FAST, 0);
		r2069_mod(dev, R2069_RCCAL_P2_B | stride, R2069_RCCAL_P2_B_MEAS,
			  R2069_RCCAL_P2_B_MEAS);
	}
}

/* Pass 2 disarm, after the engine has run and dacbuf_cap has been read. */
static void b43_r2069_rccal_disarm_p2b(struct b43_wldev *dev)
{
	unsigned int core;

	for (core = 0; core < dev->phy.ac->num_cores; core++) {
		u16 stride = (u16)(core << 9);

		r2069_mod(dev, R2069_RCCAL_P2_B | stride, R2069_RCCAL_P2_B_MEAS, 0);
	}
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   911-1111]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   293-477]
 */
static void b43_radio_2069_rccal(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int pass;

	u16 chipnum = dev->dev->chip_id;

	if (chipnum != 0x4352 && chipnum != 0x4360) {
		b43warn(dev->wl, "radio 2069: rccal skipped, chipnum 0x%04x not supported\n",
		       chipnum);
		return;
	}

	b43_cal_begin(dev, B43_CAL_RCCAL);

	/*
	 * First two passes
	 */
	for (pass = 0; pass < 2; pass++) {
		b43_r2069_rccal_setup(dev, pass);
		if (!b43_r2069_rccal_run(dev)) {
			b43_cal_report(dev, AC_CAL_RCCAL_TIMEOUT, pass);
		} else if (pass == 0) {
			s16 e = b43_radio_read_log(dev, R2069_RCCAL_E);
			s16 f = b43_radio_read_log(dev, R2069_RCCAL_F);
			u8 cap = (u8)(((f - e) * 193) >> 8);

			b43_cal_report(dev, AC_CAL_RCCAL_EF, (u16)e, (u16)f);
			b43_cal_report(dev, AC_CAL_RCCAL_LPF_CAP, cap);
			dev->phy.ac->lpf_cap0 = cap;
			dev->phy.ac->lpf_cap1 = cap;
			b43dbg(dev->wl,
			       "radio 2069: rccal lpf cap 0x%02x (E=0x%04x F=0x%04x)\n",
			       cap, (u16)e, (u16)f);
		} else {
			b43_r2069_rccal_apply_code(dev);
		}
		r2069_mod(dev, R2069_RCCAL_CFG, R2069_RCCAL_CFG_START, 0);
	}

	/*
	 * Last pass (dacbuf cap): the engine runs with P2_A/P2_B armed,
	 * then the measurement-enable bit in P2_B is cleared.
	 */
	b43_r2069_rccal_setup(dev, pass);
	b43_r2069_rccal_apply_fixed(dev);
	if (!b43_r2069_rccal_run(dev))
		b43_cal_report(dev, AC_CAL_RCCAL_TIMEOUT, 2);
	dev->phy.ac->dacbuf_cap = FIELD_GET(R2069_RCCAL_G_DACBUF,
					    b43_radio_read(dev, R2069_RCCAL_G));
	b43_cal_report(dev, AC_CAL_RCCAL_DACBUF_CAP, dev->phy.ac->dacbuf_cap);
	b43_r2069_rccal_disarm_p2b(dev);

	r2069_mod(dev, R2069_RCCAL_CFG, R2069_RCCAL_CFG_START, 0);
	r2069_mod(dev, R2069_RCCAL_EN1, R2069_RCCAL_EN1_CAL, 0);
}

/*
 * Per-core analog-front-end calibration for the 2069 radio.
 *
 * Two passes over the active chains, faithful to the d6220 bring-up
 * capture: arm every core (save the three gain regs, route the PHY in, gate
 * the cal clock off), settle, then launch every core (gate the clock on, set
 * the AFE_CAL_CTRL enable nibble, poll done/valid, drop the nibble, put the
 * gain regs back). Completion is two STAT reads per try -- done from the
 * first, valid from the second.
 *
 * Both writes of AFE_CAL_CTRL come from its own readback: the vendor writes
 * <read>|0x000f to arm and <read> to disarm. The word carries a bandwidth
 * field in its top bits -- 0x5830 at 20 MHz, 0x5030 at 40, 0x4230 at 80 --
 * which is why it must not be a constant, and taking it from the register
 * needs no table.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11237-11298]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   6907-6968]
 */
static void b43_radio_2069_afecal(struct b43_wldev *dev)
{
	B43_AC_FN();
	struct b43_phy_ac *ac = dev->phy.ac;
	u16 gain_saved[B43_PHY_AC_MAX_CORES][3] = { { 0 } };
	unsigned int core;

	b43_cal_begin(dev, B43_CAL_AFE);
	r2069_mod(dev, R2069_RCCAL_EN1, R2069_RCCAL_EN1_CAL, R2069_RCCAL_EN1_CAL);

	/* Pass 1: arm every active core with the cal clock gated off. */
	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		u16 rbase = (u16)(core << 9);	/* per-core radio window */
		u16 pbase = (u16)(core << 9);	/* per-core PHY window */

		/*
		 * The three gain regs the arming masksets below perturb, read
		 * once per core before touching them: pass 2 writes them back
		 * from here. Same save/restore over the same three registers
		 * that b43_phy_ac_idle_tssi_meas() does.
		 */
		gain_saved[core][0] = b43_phy_read(dev, B43_PHY_AC_AFE_C1_OVER + pbase);
		gain_saved[core][1] = b43_phy_read(dev, 0x073a + pbase);
		gain_saved[core][2] = b43_phy_read(dev, B43_PHY_AC_AFE_C1 + pbase);

		b43_phy_maskset(dev, B43_PHY_AC_AFE_C1_OVER + pbase, (u16)~0x0080, 0x0080);
		b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + pbase, (u16)~0x0004, 0x0004);
		r2069_mod(dev, R2069_AFE_CAL_CLK | rbase, R2069_AFE_CAL_CLK_EN, 0);
	}

	fsleep(100);

	/* Pass 2: launch every active core, then finalize its PHY regs. */
	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		u16 rbase = (u16)(core << 9);
		u16 pbase = (u16)(core << 9);
		u16 post[2] = { 0, 0 }, ctrl = 0;
		r2069_mod(dev, R2069_AFE_CAL_CLK | rbase, R2069_AFE_CAL_CLK_EN,
			  R2069_AFE_CAL_CLK_EN);
		ctrl = b43_radio_read(dev, R2069_AFE_CAL_CTRL | rbase);

		/*
		 * The vendor reads STAT only after the arming write, never before:
		 * a CTRL readback while still disarmed, the CTRL arm write, 10 us,
		 * two STAT reads, then the CTRL disarm write.
		 */
		b43_radio_write(dev, R2069_AFE_CAL_CTRL | rbase,
				ctrl | R2069_AFE_CAL_CTRL_EN);
		udelay(10);
		post[0] = b43_radio_read_log(dev, R2069_AFE_CAL_STAT | rbase);
		post[1] = b43_radio_read_log(dev, R2069_AFE_CAL_STAT | rbase);

		b43dbg(dev->wl,
		       "radio 2069: afecal core %u ctrl=0x%04x stat=0x%04x/0x%04x\n",
		       core, ctrl, post[0], post[1]);
		b43_cal_report(dev, AC_CAL_AFE_RADIO, core, ctrl, post[0], post[1]);

		b43_radio_write(dev, R2069_AFE_CAL_CTRL | rbase, ctrl);

		b43_phy_write(dev, B43_PHY_AC_AFE_C1_OVER + pbase, gain_saved[core][0]);
		b43_phy_write(dev, 0x073a + pbase, gain_saved[core][1]);
		b43_phy_write(dev, B43_PHY_AC_AFE_C1 + pbase, gain_saved[core][2]);
	}

	r2069_mod(dev, R2069_RCCAL_EN1, R2069_RCCAL_EN1_CAL, 0);
}

/*
 * Radio 2069 power-on init. Called once from op_init. The only PHY-register
 * touches here are the save/restore of 0x0728 and the fixed gating writes
 * around the radio body, the same pattern as b43_radio_2069_afecal().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   692-850]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   74-232]
 */
void b43_radio_2069_init(struct b43_wldev *dev)
{
	B43_AC_FN();
	u16 saved_728;

	saved_728 = b43_phy_read_log(dev, 0x0728);
	/*
	 * The writes of 0x0408 below force bits 9:6 and 2:0 only and keep the
	 * rest as read (0x0c00 in the captures): pmap XOR runs, #90.
	 */

	/* --- Prologue: PHY register writes --- */
	b43_phy_write(dev, 0x0415, 0x0000);
	b43_phy_write(dev, 0x040e, 0x0000);
	b43_phy_write(dev, 0x040c, 0x2000);
	b43_phy_maskset(dev, B43_PHY_AC_RFCTL_CMD, (u16)~0x03c7, 0x0000);
	b43_phy_write(dev, 0x0417, 0x0000);
	b43_phy_write(dev, 0x0416, 0x000d);

	b43_phy_write(dev, 0x0728, saved_728 & 0x7e7f);
	/* bits 8:7 set, the rest as read (0x03ff in the captures): pmap #90 */
	b43_phy_write(dev, 0x0720, b43_phy_read_log(dev, 0x0720) | 0x0180);
	b43_phy_maskset(dev, B43_PHY_AC_RFCTL_CMD, (u16)~0x03c7, 0x0000);

	b43_phy_maskset(dev, B43_PHY_AC_RFCTL_CMD, (u16)~0x03c7, 0x0001);
	/* Hold armed 1032us for the RF/analog lock to complete. */
	fsleep(1032);
	b43_phy_maskset(dev, B43_PHY_AC_RFCTL_CMD, (u16)~0x03c7, 0x0000);

	if (dev->phy.radio_rev == 4)
		r2069_upload_inittabs(dev);

	/* --- Body: the stock driver's for acphychipid 0x4360 and 0x4352 --- */
	b43_radio_set(dev, 0x096b, 0x0800);
	b43_radio_set(dev, 0x096b, 0x4000);
	b43_radio_set(dev, 0x096c, 0x0800);
	b43_radio_set(dev, 0x096b, 0x8000);
	b43_radio_set(dev, 0x096b, 0x1000);
	b43_radio_set(dev, 0x096b, 0x0004);
	b43_radio_set(dev, 0x0407, 0x0002);
	b43_radio_set(dev, 0x055e, 0x0010);

	{
		unsigned int core;

		/*
		 * All num_cores silicon cores are still powered here: this runs
		 * at rfkill-time, before channel_setup->rxcore_setstate, which
		 * only masks the active RX chains (it does not power a core down).
		 * The wl blob touches every core's radio space at this point
		 * (incl. core 2 on the 2x2 d6220), so gate
		 * on presence (num_cores), not on the antenna/active-chain mask.
		 */
		for (core = 0; core < dev->phy.ac->num_cores; core++) {
			u16 stride = (u16)(core * 0x200);

			b43_radio_maskset(dev, 0x0126 + stride, (u16)~0x0300, 0x0100);
			b43_radio_maskset(dev, 0x0127 + stride, (u16)~0x0003, 0x0002);
			b43_radio_maskset(dev, 0x006f + stride, (u16)~0x0004, 0x0000);
			b43_radio_maskset(dev, 0x006f + stride, (u16)~0x0001, 0x0000);
			b43_radio_maskset(dev, 0x006f + stride, (u16)~0x0002, 0x0000);
			b43_radio_maskset(dev, 0x0065 + stride, (u16)~0x0001, 0x0000);
		}
	}

	/* --- Epilogue, the same on every chip --- */
	b43_radio_mask(dev, 0x040c, (u16)~0x0010);
	b43_phy_maskset(dev, B43_PHY_AC_RFCTL_CMD, (u16)~0x03c7, 0x0006);
	fsleep(100);
	b43_radio_set(dev, 0x040c, 0x0010);
	b43_phy_write(dev, 0x0417, 0x000d);
	fsleep(100);
	b43_phy_maskset(dev, B43_PHY_AC_RFCTL_CMD, (u16)~0x03c7, 0x0002);
	b43_phy_write(dev, 0x0728, saved_728 | 0x0180);
	b43_phy_write(dev, 0x0417, 0x0004);
	b43_phy_write(dev, 0x0728, saved_728 & 0xfeff);
}

/*
 * Radio power-on sequence, run once right after b43_radio_2069_init
 * during software-rfkill unblock (op_software_rfkill). Pure radio-register
 * block, no PHY touches.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   851-910]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   233-292]
 */
static void b43_radio_2069_pwron(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int polls;
	u16 pon;

	b43_radio_set(dev,   R2069_RCCAL_EN1, 0x0040);
	b43_radio_set(dev,   R2069_RCCAL_EN1, R2069_RCCAL_EN1_CAL);
	b43_radio_mask(dev,  R2069_RCCAL_EN2, ~R2069_RCCAL_EN2_MODE);
	b43_radio_mask(dev,  R2069_RCCAL_EN2, ~0x1800);
	b43_radio_set(dev,   0x0548, 0x0001);
	b43_radio_write(dev, 0x0549, 0x0000);
	b43_radio_write(dev, 0x054a, 0x0000);
	b43_radio_write(dev, 0x054b, 0x0000);
	b43_radio_write(dev, 0x054c, 0x0000);
	b43_radio_mask(dev,  R2069_PWRON, ~R2069_PWRON_KICK);
	udelay(1);
	b43_radio_set(dev,   R2069_PWRON, R2069_PWRON_KICK);

	/* Polled every 10 us, then read once more, as the vendor does. */
	polls = 0;
	poll_timeout_us_atomic((polls++,
				pon = b43_radio_read(dev, R2069_PWRON)),
			       pon & R2069_PWRON_DONE,
			       10, 10 * R2069_PWRON_POLL_MAX, true);
	pon = b43_radio_read(dev, R2069_PWRON);
	if (!(pon & R2069_PWRON_DONE))
		b43warn(dev->wl, "radio 2069: power-on timeout (0x040b=0x%04x)\n",
			pon);

	b43_radio_mask(dev,  0x0548, ~0x0001);
	b43_radio_mask(dev,  R2069_RCCAL_EN1, ~0x0040);
	b43_radio_mask(dev,  R2069_RCCAL_EN1, ~R2069_RCCAL_EN1_CAL);
	b43_radio_mask(dev,  R2069_PWRON, ~R2069_PWRON_KICK);

	/* The RC-cal block left enabled for b43_radio_2069_rccal(). */
	b43_radio_set(dev,     R2069_RCCAL_EN1, R2069_RCCAL_EN1_CAL);
	b43_radio_maskset(dev, R2069_RCCAL_EN2, (u16)~R2069_RCCAL_EN2_MODE, 0x0400);

	b43dbg(dev->wl, "phy-ac: radio pwron 0x040b readback: %04x after %u polls\n",
	       pon, polls);
}

/*
 * Warn once per call site that the driver writes something it cannot
 * derive, and what may go wrong on hardware other than the one the value
 * was measured on.
 *
 * Once, because some sites sit in a calibration loop and would flood the
 * log; per site, because which site was hit is the useful information.
 * Not B43_WARN_ON(): these are reached by design, not by a broken state.
 */
#define b43_phy_ac_todo(dev, fmt, ...)					\
	do {								\
		static bool __ac_todo_said;				\
									\
		if (!__ac_todo_said) {					\
			__ac_todo_said = true;				\
			b43warn((dev)->wl, "AC-PHY: " fmt, ##__VA_ARGS__); \
		}							\
	} while (0)

static void b43_phy_ac_post_bringup_tail(struct b43_wldev *dev);
static void b43_phy_ac_crs_block_e(struct b43_wldev *dev);
static void b43_phy_ac_wd_stats_tail(struct b43_wldev *dev);
static void b43_phy_ac_tempsense(struct b43_wldev *dev);
static bool b43_phy_ac_cal_reads_temp(struct b43_wldev *dev);
static void b43_phy_ac_temp_update(struct b43_wldev *dev);
static void b43_phy_ac_temp_cal_mark(struct b43_phy_ac *ac);
static bool b43_phy_ac_rfseq_wait_done(struct b43_wldev *dev, u16 busy,
				       unsigned int turns);
static void b43_phy_ac_run_samples(struct b43_wldev *dev, u16 nsamp,
				   bool iqmode);
/*
 * The four scattered cells that open the watchdog sweep, and the flat sweep
 * of 0x0768-0x078a. They are two functions because on entering the probe
 * phase the phase reads and the mode change fall between them.
 *
 * The four come in two orders, chosen by the turn: on entering the phase
 * `0x010e 0x010c 0x0158 0x015e`, in steady state `0x010e 0x0158 0x010c
 * 0x015e`. Over 87 segments the first order appears 45 times, always
 * followed by the peek, the second 4639 times and never followed by it, so
 * the order marks the path and is not capture noise.
 */
static void b43_phy_ac_wd_head_words(struct b43_wldev *dev, bool entry)
{
	static const u16 head_entry[4] = { 0x010e, 0x010c, 0x0158, 0x015e };
	static const u16 head_steady[4] = { 0x010e, 0x0158, 0x010c, 0x015e };
	const u16 *head = entry ? head_entry : head_steady;
	unsigned int i;

	for (i = 0; i < 4; i++)
		b43_shm_read16(dev, B43_SHM_SHARED, head[i]);
}

static void b43_phy_ac_wd_flat_sweep(struct b43_wldev *dev)
{
	u16 off;

	for (off = 0x0768; off <= 0x078a; off += 2)
		b43_shm_read16(dev, B43_SHM_SHARED, off);
}

static void b43_phy_ac_wd_stats_poll_opt(struct b43_wldev *dev,
					 bool head_sweep,
					 unsigned int ctr32_passes);
static void b43_phy_ac_txpwr_target_write(struct b43_wldev *dev);
static void b43_phy_ac_farrow_setup(struct b43_wldev *dev,
				    struct ieee80211_channel *channel);

/*
 * Per-active-core ADC hold bracket, and the only helper that touches
 * 0x02ed/f1/f5/f9. The stock driver always emits the same four MODs, in this
 * order, on bit 0x0010:
 *   hold = true  sets it: ADC hold, i.e. RX release
 *   hold = false clears it: RX arm
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5014-5017, 11403-11406, 11436-11439, 12186-12189, 14971-14974,
 *   15721-15724, 15747-15750, 16497-16500, 16535-16538, 22896-22899,
 *   22937-22940, 27686-27689, 27700-27703, 30648-30651]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   684-687, 7075-7078, 7124-7127, 7874-7877, 10385-10388, 11135-11138,
 *   11161-11164, 11911-11914, 11949-11952, 18024-18027, 18065-18068,
 *   22898-22901, 22912-22915, 25930-25933]
 */
static void b43_phy_ac_adc_hold(struct b43_wldev *dev, bool hold)
{
	B43_AC_FN();
	u16 set = hold ? 0x0010 : 0x0000;

	b43_phy_maskset(dev, 0x02ed, (u16)~0x0010, set);
	b43_phy_maskset(dev, 0x02f1, (u16)~0x0010, set);
	b43_phy_maskset(dev, 0x02f5, (u16)~0x0010, set);
	b43_phy_maskset(dev, 0x02f9, (u16)~0x0010, set);
}

/*
 * The sample count of a calibration tone's play: 0x27 at 20 MHz, 0x4f at 40,
 * 0x9f at 80. The value plus one doubles with the bandwidth, i.e. a sample
 * count over a fixed time.
 */
static u16 b43_phy_ac_tone_nsamp(struct b43_wldev *dev)
{
	return (u16)((0x28 << b43_ppr_bw(dev->phy.ac->cal_width)) - 1);
}

/*
 * Load a tone into table 0x000e, the PHY sample-play buffer the
 * calibrations play through the B43_PHY_AC_SAMP_PLAY_* block, in loopback.
 *
 * Every tone of the stock driver turns by @step times 18 degrees per entry,
 * a period of 20 entries, at amplitude @amp. The table length is two
 * entries per MHz of channel width: 40 at 20 MHz, 80 at 40, 160 at 80
 * (d6220 cold sweep, every segment of each width).
 *
 * The stock driver loads it as a single bulk write.
 */
#define B43_PHY_AC_TONE_PERIOD		20
#define B43_PHY_AC_TONE_MAX_ENTRIES	(B43_PHY_AC_TONE_PERIOD << 3)

static void b43_phy_ac_tone_table_write(struct b43_wldev *dev, u16 amp,
					int step)
{
	u32 tone[B43_PHY_AC_TONE_MAX_ENTRIES];
	unsigned int n, i;
	s32 angle;

	n = B43_PHY_AC_TONE_PERIOD <<
	    (b43_ppr_bw(dev->phy.ac->cal_width) + 1);
	if (B43_WARN_ON(n > ARRAY_SIZE(tone)))
		return;

	for (i = 0; i < n; i++) {
		int k = ((int)i * step) % (int)B43_PHY_AC_TONE_PERIOD;

		if (k < 0)
			k += B43_PHY_AC_TONE_PERIOD;
		angle = CORDIC_FIXED(k * (360 / B43_PHY_AC_TONE_PERIOD));
		tone[i] = b43_tone_pack10(b43_tone_sample(angle, amp));
	}

	b43_actab_write_bulk_scoped(dev, B43_ACTAB_SAMPLE_PLAY, 0x0000, 32, n, tone);
}

/*
 * The tones of the RX-IQ measurement, and their steps.
 *
 * The stock driver's "second" and "third" tones are at steps +1 and -1; at
 * 80 MHz it loads four more, at +3, -3, +4 and -4 (verified on the eleven
 * 160-entry loads of cold24). The DDS seed is the +1 tone at 250.
 *
 * The step is the tone frequency in units of rate/20: one pair of tones
 * around the carrier at 20 and 40 MHz, three pairs at 80.
 */
#define B43_PHY_AC_RXIQ_TONE_AMP	181
#define B43_PHY_AC_DDS_TONE_AMP		250

static const int b43_phy_ac_tone_steps[] = { 1, -1, 3, -3, 4, -4 };

/* Measurement passes: two up to 40 MHz, six at 80. */
static unsigned int b43_phy_ac_meas_passes(struct b43_wldev *dev)
{
	unsigned int n =
		dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_80 ? 6 : 2;

	return n < ARRAY_SIZE(b43_phy_ac_tone_steps)
	       ? n : ARRAY_SIZE(b43_phy_ac_tone_steps);
}

/*
 * The per-rate blocks in shared memory, and how to reach one of their fields.
 *
 * The address is the rate's pointer from the direct-map table, doubled, as
 * brcmsmac's brcms_b_rate_shm_offset():
 *
 *     block = 2 * shm_read(M_RT_DIRMAP_A + index * 2)
 *
 * The index is the low nibble of the PLCP SIGNAL field, so 6, 9, 12, 18, 24,
 * 36, 48 and 54 Mbit/s are at indices 11, 15, 10, 14, 9, 13, 8 and 12.
 *
 * The blocks happen to be 0x14 apart on this board, but the rate table is
 * driver state: the DSL-3580L has its pointers at 0x49e-0x4e4 where the
 * d6220 has them at 0x4c6-0x50c. A fixed stride would hit the right cells
 * only for one rateset, and no gate would notice.
 *
 * Offsets within a block are in bytes, like brcmsmac's M_RT_*. The layout
 * differs from brcmsmac's for some fields: SIGNAL is at +8 and +10 and the
 * duration at +12, where brcmsmac has PLCP_POS 10 and PRS_DUR_POS 16
 * (decoding SIGNAL settles it: at +10 the rate nibble reads zero).
 * OFDM_PCTL1 is at 18 in both; brcmsmac has nothing at +14.
 */
#define B43_AC_RT_PLCP		8		/* SIGNAL at +8/+10, duration at +12 */
#define B43_AC_RT_RATE_PO	14		/* mcsbw*po nibble, << 3 */
#define B43_AC_RT_OFDM_PCTL1	18		/* M_RT_OFDM_PCTL1_POS */

static const u8 b43_phy_ac_ofdm_rates[8] = {
	B43_OFDM_RATE_6MB, B43_OFDM_RATE_9MB, B43_OFDM_RATE_12MB,
	B43_OFDM_RATE_18MB, B43_OFDM_RATE_24MB, B43_OFDM_RATE_36MB,
	B43_OFDM_RATE_48MB, B43_OFDM_RATE_54MB,
};

/* The slot of OFDM rate @i in the direct and basic maps. */
static unsigned int b43_phy_ac_ofdm_slot(unsigned int i)
{
	return b43_plcp_get_ratecode_ofdm(b43_phy_ac_ofdm_rates[i]);
}

/*
 * Read and rewrite OFDM_PCTL1 over the eight OFDM rate blocks.
 *
 * This is brcmsmac's brcms_upd_ofdm_pctl1_table(): it reads
 * entry_ptr + M_RT_OFDM_PCTL1_POS, puts the STF mode bits back and rewrites.
 * On one chain hw_stf_ss_opmode is zero, so the value read goes straight
 * back. The values read are constant (0x44, 0x3c, 0x34, 0x30, 0x2c, 0x2c,
 * 0x28, 0x28 on two D6220 channels and on a BCM4360): microcode defaults.
 *
 * The stock driver runs it twice per attach: in the MAC config block, and
 * after the MHF3 write in channel_setup().
 */
static void b43_phy_ac_ofdm_pctl1_readback(struct b43_wldev *dev)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_ofdm_rates); i++) {
		u16 cell = b43_rate_block(dev, b43_phy_ac_ofdm_rates[i]) +
			   B43_AC_RT_OFDM_PCTL1;
		u16 cur = b43_shm_read16(dev, B43_SHM_SHARED, cell);

		b43_shm_write16(dev, B43_SHM_SHARED, cell, cur);
	}
}

/*
 * Shared-memory block between the PHY write of 0x0339 and the host flag that
 * follows: CW and slot time, PHYTYPE/PHYVER, and the OFDM_PCTL1 read-back.
 * These are MAC cells and belong in the core, but the core has no hook at
 * this point; see docs/retrace-todo.md.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   12194-12240]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   7882-7928]
 */
static void b43_phy_ac_shm_readback_block(struct b43_wldev *dev)
{
	B43_AC_FN();

	/*
	 * TODO 0x0092: read, never written, not named in b43.h. It reads 0xacc
	 * on both boards, so it is published by the microcode; nothing consumes
	 * it. It is also read once during core init.
	 *
	 * Then CWmin/CWmax in scratch memory and the slot time in shared
	 * memory. b43's core init writes all three too; the captures put them
	 * here. (The wl-diag captures print scratch words at four times their
	 * index, so CWmin and CWmax appear there as 0x000c and 0x0010.)
	 */
	b43_shm_read16_log(dev, B43_SHM_SHARED, 0x0092);
	b43_shm_write16(dev, B43_SHM_SCRATCH, B43_SHM_SC_MINCONT, 0x000f);
	b43_shm_write16(dev, B43_SHM_SCRATCH, B43_SHM_SC_MAXCONT, 0x03ff);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_SLOTT, 9);

	/*
	 * PHYTYPE and PHYVER, which the ucode reads to know which PHY it
	 * drives. b43_wireless_core_init() writes them too, from phy->type and
	 * phy->rev; the captures put them here.
	 */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PHYTYPE, dev->phy.type);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PHYVER, dev->phy.rev);

	b43_phy_ac_ofdm_pctl1_readback(dev);
}

/*
 * The twelve rates of the rateset in increasing bitrate, the order the stock
 * driver visits the blocks, CCK interleaved with OFDM. @idx is the rate's
 * index in its class: for b43_ppr_get_ofdm(), 0 = 6 Mbit/s to 7 = 54, for
 * b43_ppr_get_cck(), 0 = 1 Mbit/s to 3 = 11.
 */
struct b43_phy_ac_prb_rsp_rate {
	u8 rate;
	u8 idx;
};

static const struct b43_phy_ac_prb_rsp_rate b43_phy_ac_prb_rsp_rates[12] = {
	{ B43_CCK_RATE_1MB, 0 },
	{ B43_CCK_RATE_2MB, 1 },
	{ B43_CCK_RATE_5MB, 2 },
	{ B43_OFDM_RATE_6MB, 0 },
	{ B43_OFDM_RATE_9MB, 1 },
	{ B43_CCK_RATE_11MB, 3 },
	{ B43_OFDM_RATE_12MB, 2 },
	{ B43_OFDM_RATE_18MB, 3 },
	{ B43_OFDM_RATE_24MB, 4 },
	{ B43_OFDM_RATE_36MB, 5 },
	{ B43_OFDM_RATE_48MB, 6 },
	{ B43_OFDM_RATE_54MB, 7 },
};

/*
 * A power distance in quarter dB as the power offset field of PHY control
 * word 1 takes it (B43_TXH_AC_PHY1_TXPWR_OFFSET): sixteenths of a dB in
 * bits 8:3, so in half-dB steps, above the frame's subband in bits 2:0. A
 * quarter dB left over would land in the subband, so it is rounded up, to
 * the side of the limit. Every distance the stock drivers write is a whole
 * half dB; whether they round an odd one up or down is in no capture.
 */
static u16 b43_phy_ac_po_field(int qdb)
{
	return (u16)(b43_ppr_half_db(qdb) * 8);
}

/*
 * The field for the CCK rates, the cck[4] group of the PPR.
 *
 * Rev 11 has no per-rate field for them on 5 GHz (cckbw202gpo is the 2.4 GHz
 * one and reads zero), and the stock driver puts them at the 1 dBm floor:
 * the field is the target's distance from it, saturated at 0xf8. Measured on
 * all 86 cold segments of the d6220 and the tg789vac: 0xd0 at target 56,
 * 0xe0 at 60, 0xe8 at 62, 0xf0 at 64, 0xf8 from 66 up, on every width and
 * sub-band.
 *
 * Where maxp5ga is 0 (the d6220's UNII-3) the target is the floor itself
 * and the stock driver writes 0xf8, not 0. What it computes there is not
 * known; the board is treated as saturated.
 */
static u16 b43_phy_ac_cck_rate_po(struct b43_phy_ac *ac)
{
	u8 target = b43_ppr_get_max(&ac->txpwr_ppr);

	if (!ac->txpwr_maxp)
		return 0x00f8;
	return min_t(u16, b43_phy_ac_po_field(target - INT_TO_Q52(1)),
		     0xf8);
}

/*
 * BSS basic rate map: for each of the eight OFDM rates, write into
 * M_RT_BBRSMAP_A the block pointer of its basic rate, as brcmsmac's
 * brcms_c_write_rate_shm(). The observed basic set is {6, 12, 24} with "the
 * highest one not above": 0x04c6 for 6 and 9, 0x04da for 12 and 18, 0x04ee
 * for 24 to 54. The pointers come from the table.
 *
 * The stock driver runs it twice per attach: in the MAC config block and
 * after the third sweep. Only the first is preceded by the three invariant
 * cells 0x0082/0x00ba/0x003c, which therefore belong to the call site.
 */
static void b43_phy_ac_basic_rate_map(struct b43_wldev *dev)
{
	B43_AC_FN();
	/* Index, among the eight OFDM rates, of each one's basic rate. */
	static const u8 basic_of[8] = { 0, 0, 2, 2, 4, 4, 4, 4 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(basic_of); i++)
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_OFDMBASIC +
				2 * b43_phy_ac_ofdm_slot(i),
				dev->dirmap_ofdm[b43_phy_ac_ofdm_slot(basic_of[i])]);
}

/*
 * Load the tone of one RX IQ measurement, at @step of the period.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   28360-28446, 28732-28818, 29108-29194, 29433-29519, 29656-29742,
 *   29958-30044]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   23572-23658, 23944-24030, 24320-24406, 24645-24731, 24868-24954,
 *   25292-25378]
 */
static void b43_phy_ac_rxiqcal_tone_load(struct b43_wldev *dev, int step)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	b43_phy_ac_tone_table_write(dev, B43_PHY_AC_RXIQ_TONE_AMP, step);
}

/*
 * The SROM's antenna gain of the band the PHY is on, in quarter dB, negative
 * ones as none: ag0 on 2.4 GHz, aga0 on 5 GHz (antenna_gain_qdb[0] and [1]).
 */
static int b43_phy_ac_antgain(struct b43_wldev *dev)
{
	const struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	bool g = dev->phy.ac->cal_channel <= 14;

	return max_t(int, sprom->antenna_gain_qdb[g ? 0 : 1], 0);
}

/*
 * Chain masks of the 0x05d4-0x05dc block, which b43.h calls KEYIDXBLOCK for
 * the v4 firmware. On the AC core it is the microcode's TX core table, one
 * cell per rate class (enum b43_phy_ac_txcore): the DSL-3580L's wl writes
 * the five cells in that order (wlc_stf_txcore_shmem_write()) from the
 * per-class masks its TX descriptors take (wlc_stf_txcore_get()).
 *
 * 0x05d4 and 0x05dc are coremask on every segment (0x3 on the d6220, 0x7 on
 * the agcombo and the tg789vac). 0x05da follows 0x05d8 while that keeps more
 * than one chain and is coremask where it drops to one (7.14.89; the
 * agcombo's 7.14.43 writes coremask throughout). Tempsense reads mid-range
 * on the deviating segments: temperature is not the cause.
 *
 * 0x05d6 and 0x05d8 pick the chain count of two rate classes from the
 * regulatory headroom: per class, the n with the highest
 *
 *   min(board, limit - class_offset[n]) + 10 log10(n)
 *
 * fewer chains on a tie. limit is the locale's Local Max for channel and
 * width less the antenna gain, board the top row of the operating width,
 * and the offsets those `wl curpower` prints
 * (router-data/vd625-agcombo/stats.txt,
 * dsl3580l/wl1_curpower_ch52-bw80.txt): CDD 3 and 5 dB under one chain on 2
 * and 3, TXBF 6 and 9.75. The OFDM cell, 0x05d6, fits the TXBF rows and the
 * one-stream cell, 0x05d8, the CDD rows: the best of the four fits tried.
 *
 * The Local Max is not in cfg80211 and is not the cap on the target
 * (b43_phy_ac_locale_ceiling(): 20.5 dBm at ch64/20, where the masks need
 * 30 or more). The table is fitted to OBJ.WR 0x05d6/0x05d8 in every cold
 * segment of the d6220, tg789vac-v2 and agcombo; the ranges intersect on 18
 * of the 19 channel/width pairs, and a channel outside the table takes
 * coremask. The tg789vac's ch100 and ch116 at 80 MHz do not fit (0x05d8 is
 * 0x5 where ch132/80, same rows, has 0x7) and are left out.
 *
 * Above 20 MHz the TX power site's second write sees a level 1 dB higher,
 * for a reason not known (docs/retrace-todo.md).
 */
static const struct b43_ppr_locale b43_phy_ac_local_max_20[] = {
	{  36,  48,  84 },
	{  52,  64, 120 },
	{ 100, 144, 124 },
};

static const struct b43_ppr_locale b43_phy_ac_local_max_40[] = {
	{  36,  44, 106 },
	{ 108, 140, 136 },
};

static const struct b43_ppr_locale b43_phy_ac_local_max_80[] = {
	{  36,  36, 104 },
	{ 100, 132, 132 },
};

/* A table of limits per bandwidth, indexed by b43_ppr_bw() */
struct b43_phy_ac_locales {
	const struct b43_ppr_locale *rows;
	unsigned int n;
};

#define B43_PHY_AC_LOCALES(a)	{ .rows = (a), .n = ARRAY_SIZE(a) }

static u8 b43_phy_ac_locale_at(const struct b43_phy_ac_locales *set,
			       enum nl80211_chan_width width, u16 chan)
{
	const struct b43_phy_ac_locales *l = &set[b43_ppr_bw(width)];

	return b43_ppr_locale_limit(l->rows, l->n, chan);
}

static const struct b43_phy_ac_locales b43_phy_ac_local_max_bw[] = {
	[B43_PPR_BW_20] = B43_PHY_AC_LOCALES(b43_phy_ac_local_max_20),
	[B43_PPR_BW_40] = B43_PHY_AC_LOCALES(b43_phy_ac_local_max_40),
	[B43_PPR_BW_80] = B43_PHY_AC_LOCALES(b43_phy_ac_local_max_80),
};

static u16 b43_phy_ac_local_max(struct b43_phy_ac *ac,
				enum nl80211_chan_width width)
{
	return b43_phy_ac_locale_at(b43_phy_ac_local_max_bw, width,
				    ac->cal_channel);
}

enum b43_phy_ac_chain_site {
	B43_PHY_AC_CHAIN_SETUP,		/* channel setup (x2) and down */
	B43_PHY_AC_CHAIN_TXPWR,		/* b43_phy_ac_txpwr_adjust() */
};

/* Chain count of the class whose per-chain offsets are @off, see above. */
static unsigned int b43_phy_ac_chain_count(int board, int limit,
					   const u8 *off, unsigned int chains)
{
	static const u8 gain[] = { 0, 0, 12, 19 };	/* 10 log10(n), quarter dB */
	unsigned int n, best = 1;
	int best_total = min(board, limit);

	for (n = 2; n <= chains; n++) {
		int total = min(board, limit - off[n]) + gain[n];

		if (total > best_total) {
			best_total = total;
			best = n;
		}
	}
	return best;
}

/* @n chains out of coremask, spread as far apart as the mask allows. */
static u16 b43_phy_ac_chain_mask(u16 coremask, unsigned int n)
{
	unsigned int chains = hweight8((u8)coremask);
	u16 lowest = coremask & (u16)-coremask;

	if (n >= chains)
		return coremask;
	if (n == 1)
		return lowest;
	/* two of three: the outer ones */
	return coremask & ~(u16)(lowest << 1);
}

/*
 * The one chain left under thermal throttling: the lowest of the SROM's
 * txchain, as the stock driver's table {1, 1, 2, 1, 4, 1, 2, 1} indexed by
 * its TX chain mask gives it, within the wired ones.
 */
static u16 b43_phy_ac_throttle_chain(struct b43_wldev *dev)
{
	u16 coremask = dev->phy.ac->coremask;
	u16 tx = dev->txchain & coremask;

	return b43_phy_ac_chain_mask(tx ? tx : coremask, 1);
}

/* The pair @site writes on 0x05d6/0x05d8, into @out. */
static void b43_phy_ac_chain_pair(struct b43_wldev *dev,
				  enum b43_phy_ac_chain_site site,
				  enum nl80211_chan_width width, u16 *out)
{
	static const u8 off_cdd[] = { 0, 0, 12, 20 };
	static const u8 off_txbf[] = { 0, 0, 24, 39 };
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int chains = hweight8(ac->coremask);
	u16 level = b43_phy_ac_local_max(ac, width);
	int board, limit, antgain;

	if (ac->thermal_throttled) {
		out[0] = out[1] = b43_phy_ac_throttle_chain(dev);
		return;
	}
	out[0] = out[1] = ac->coremask;
	if (!level || !ac->txpwr_maxp)
		return;

	antgain = b43_phy_ac_antgain(dev);
	limit = (int)level - antgain;
	if (site == B43_PHY_AC_CHAIN_TXPWR && width != NL80211_CHAN_WIDTH_20)
		limit += 4;
	board = (int)ac->txpwr_maxp -
		(0x7f - b43_ppr_get_bw_max(&ac->txpwr_spacing,
					   b43_ppr_bw(width)));

	out[0] = b43_phy_ac_chain_mask(ac->coremask,
				       b43_phy_ac_chain_count(board, limit,
							      off_txbf, chains));
	out[1] = b43_phy_ac_chain_mask(ac->coremask,
				       b43_phy_ac_chain_count(board, limit,
							      off_cdd, chains));
}

/*
 * The cells up to two streams are written; three streams take coremask,
 * which every capture of a three-chain board has at 0x05dc and b43 does not
 * write. CCK goes out on one chain on 2.4 GHz: the MacBookAir6,1's wl
 * writes 1 to the CCK cell there and 3 on 5 GHz, where nothing is CCK.
 */
static void b43_phy_ac_chainmask_block(struct b43_wldev *dev,
				       enum b43_phy_ac_chain_site site)
{
	u16 *txcore = dev->phy.ac->txcore;
	u16 mask = dev->phy.ac->thermal_throttled ?
		    b43_phy_ac_throttle_chain(dev) : dev->phy.ac->coremask;
	u16 pair[2];
	unsigned int i;

	b43_phy_ac_chain_pair(dev, site, dev->phy.ac->cal_width, pair);
	txcore[B43_PHY_AC_TXCORE_CCK] =
		b43_current_band(dev->wl) == NL80211_BAND_2GHZ ?
		b43_phy_ac_chain_mask(mask, 1) : mask;
	txcore[B43_PHY_AC_TXCORE_OFDM] = pair[0];
	txcore[B43_PHY_AC_TXCORE_NSTS1] = pair[1];
	txcore[B43_PHY_AC_TXCORE_NSTS1 + 1] =
		hweight8((u8)pair[1]) > 1 ? pair[1] : mask;
	txcore[B43_PHY_AC_TXCORE_NSTS1 + 2] = mask;
	for (i = 0; i <= B43_PHY_AC_TXCORE_NSTS1 + 1; i++)
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_TXCORE_AC + 2 * i,
				txcore[i]);
}

/*
 * The beacon PHY control word carries in bits 8:6 the chain mask of 0x05d6,
 * which the chain-mask block of the same site writes a few ops later, and a
 * constant 0x0004 below. Bit 0 is the core's, set by the BSS configuration.
 *
 * From every write of the cell on the two cold sweeps: 0x44, 0xc4, 0x144 and
 * 0x1c4 where 0x05d6 is 1, 3, 5 and 7, following the site where the mask
 * changes between setup and TX power passes.
 */
static void b43_phy_ac_bss_cc_update(struct b43_wldev *dev,
				     enum b43_phy_ac_chain_site site)
{
	u16 pair[2];
	u16 cc = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_BEACPHYCTL_AC);

	b43_phy_ac_chain_pair(dev, site, dev->phy.ac->cal_width, pair);
	cc = (u16)((cc & ~0x01c0) | (pair[0] << 6));
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BEACPHYCTL_AC, cc);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BEACPHYCTL_AC, cc);
}

/*
 * The distances under the target the fields of the OFDM and MCS rates are
 * taken from, by chip.
 *
 * The BCM4352 keeps the SROM's, txpwr_spacing_dist: the rows laid out from
 * 0x7f so that no entry saturates keep their distance from a capped target
 * -- on the d6220's ch100/20 the target sits 1 dB under the top row and the
 * fields are still the SROM's 0/16/32/48.
 *
 * On the BCM4360 a rate sits at its own entry of the finished table,
 * txpwr_dist, capped like every rate by the ceiling, instead of keeping its
 * SROM distance from a capped target. Where a cap binds every legacy rate
 * below it lands on it: on ch36-48/20 the tg789vac and the agcombo write
 * zero on all eight under a target of 56, where their SROM spacing goes to
 * 2 dB, and on ch100/20 the tg789vac writes zero at 76 over rows that go to
 * 2.5 dB.
 *
 * The CCK rates keep the SROM's distances on both.
 */
static const struct b43_ppr *b43_phy_ac_rate_dist(struct b43_wldev *dev)
{
	const struct b43_phy_ac *ac = dev->phy.ac;

	if (dev->dev->chip_id == 0x4360)
		return &ac->txpwr_dist;
	return &ac->txpwr_spacing_dist;
}

/*
 * The field of a rate @dist under the target, for the per-rate block and the
 * beacon cell. The legacy limit of b43_phy_ac_legacy_cap(), @cap, saturates
 * the rates it would put higher.
 */
static u16 b43_phy_ac_rate_po(const struct b43_phy_ac *ac, u8 dist, u16 cap)
{
	int d = dist;

	if (cap)
		d = max(d, b43_ppr_get_max(&ac->txpwr_ppr) - ((int)cap - 6));
	return b43_phy_ac_po_field(d);
}

/*
 * The legacy limit for one chain, in quarter-dBm before the margin, per
 * primary channel and width. The legacy rates go out on the chains of
 * 0x05d6, and their limit is this one less the CDD offset of that many
 * chains (3 and 5 dB on two and three). The same table serves both chips:
 * the tg789vac (4360, 7.14.89), the agcombo (4360, 7.14.43) and the d6220
 * (4352, 7.14.89), whose 0x05d6 differ across many configurations, give the
 * same single-chain limit on every one they share, to 1 dB on the agcombo's
 * ch36 first pass and ch100/80 and on the d6220's ch60/40 and ch100/40.
 * Measured from the per-rate fields of the three cold sweeps.
 */
static const struct b43_ppr_locale b43_phy_ac_legacy_20[] = {
	{  36,  48, 62 },
	{  52, 144, 94 },
};

static const struct b43_ppr_locale b43_phy_ac_legacy_40[] = {
	{  36,  44, 74 },
	{  52,  52, 98 },
	{  60,  60, 78 },
	{ 100, 100, 86 },
	{ 108, 140, 98 },
};

static const struct b43_ppr_locale b43_phy_ac_legacy_80[] = {
	{  36,  36, 74 },
	{  52,  52, 90 },
	{ 100, 128, 90 },
	{ 132, 144, 98 },
};

static const struct b43_phy_ac_locales b43_phy_ac_legacy_bw[] = {
	[B43_PPR_BW_20] = B43_PHY_AC_LOCALES(b43_phy_ac_legacy_20),
	[B43_PPR_BW_40] = B43_PHY_AC_LOCALES(b43_phy_ac_legacy_40),
	[B43_PPR_BW_80] = B43_PHY_AC_LOCALES(b43_phy_ac_legacy_80),
};

static void b43_phy_ac_chain_pair(struct b43_wldev *dev,
				  enum b43_phy_ac_chain_site site,
				  enum nl80211_chan_width width, u16 *out);

/*
 * @width selects the limit's row; @pair_width the configuration whose
 * chain pair gives the CDD offset. They differ for the beacon cell at
 * 80 MHz, which takes the 20 MHz limit with the operating chains.
 */
static u16 b43_phy_ac_legacy_cap(struct b43_wldev *dev,
				      enum b43_phy_ac_chain_site site,
				      enum nl80211_chan_width width,
				      enum nl80211_chan_width pair_width)
{
	static const u8 off_cdd[] = { 0, 0, 12, 20 };
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int chains;
	u16 pair[2];
	u8 limit;

	b43_phy_ac_chain_pair(dev, site, pair_width, pair);
	chains = min_t(unsigned int, hweight8((u8)pair[0]), 3);
	limit = b43_phy_ac_locale_at(b43_phy_ac_legacy_bw, width,
				     ac->cal_channel);
	return limit ? limit - off_cdd[chains] : 0;
}

/*
 * The same field for VHT MCS 0-9, which only the data frames' descriptors
 * carry, by width: the group of the MCS's modulation class on the row of the
 * frame's width, under no legacy limit. The stock driver's values for these
 * are in router-data/vd625-agcombo/rxtx-1s-ht20-40-80.zip, under the
 * firmware's own configuration, whose power targets are not in the
 * collection; the form is not checked against them.
 */
static void b43_phy_ac_vht_rate_po(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	const struct b43_ppr *dist = b43_phy_ac_rate_dist(dev);
	enum b43_ppr_bw bw;
	unsigned int mcs;

	for (bw = B43_PPR_BW_20; bw < B43_PPR_BW_NUM; bw++)
		for (mcs = 0; mcs < B43_PPR_MCS_RATES; mcs++)
			ac->rate_po_vht[bw][mcs] = b43_phy_ac_rate_po(ac,
				b43_ppr_get_mcs(dist, bw, B43_PPR_SISO, mcs),
				0);
}

/*
 * Field at +0x0e of the per-rate block, absent in brcmsmac: the rate's power
 * offset in sixteenths of a dB, its distance from the top of the per-rate
 * table read on the spacing table, which never saturates (on the d6220's
 * UNII-3, maxp5ga 0 and the power table flat at the floor, the stock driver
 * still writes the SROM spacing).
 *
 * Legacy OFDM rates read the row of the operating width, not the 20 MHz
 * one, since on a bonded channel they go out duplicated over the block, and
 * within it the group of their modulation class (ppr.c): 6 to 18 Mb/s
 * the first, 24 to 54 the next four. The target is the maximum over the rows
 * the channel loads. The regulatory ceiling applies to the power table only
 * (b43_ppr_load_sprom_r11()), the legacy limit through
 * b43_phy_ac_rate_po().
 *
 * Not reproduced: at 40 and 80 MHz the stock driver writes max(distance, K)
 * with K constant over a segment's rates (1 dB on ch60/40, 2 dB on ch116/80,
 * 3 dB on ch36/80) and not derived yet; ch100 at 40 and 80 MHz does not take
 * even that form (docs/retrace-todo.md). CCK has no 5 GHz SROM field in rev
 * 11, see b43_phy_ac_cck_rate_po(); on 2.4 GHz a CCK rate keeps its SROM
 * distance from the target like an OFDM one, with no legacy limit.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   13009-13068, 13683-13742, 36065-36124]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   8703-8762, 9313-9372, 28607-28634]
 */
static void b43_phy_ac_prb_rsp_rate_po(struct b43_wldev *dev,
				       enum b43_phy_ac_chain_site site)
{
	B43_AC_FN();
	struct b43_phy_ac *ac = dev->phy.ac;
	const struct b43_ppr *dist = b43_phy_ac_rate_dist(dev);
	enum b43_ppr_bw bw = b43_ppr_bw(ac->cal_width);
	enum nl80211_chan_width w = ac->txpwr_pass2 ? NL80211_CHAN_WIDTH_20
						    : ac->cal_width;
	u16 cap = b43_phy_ac_legacy_cap(dev, site, w, w);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_prb_rsp_rates); i++) {
		const struct b43_phy_ac_prb_rsp_rate *r =
			&b43_phy_ac_prb_rsp_rates[i];
		bool cck = b43_is_cck_rate(r->rate);
		u16 cell = b43_rate_block(dev, r->rate) + B43_AC_RT_RATE_PO;
		u16 val;

		if (cck && b43_ppr_has_cck(&ac->txpwr_spacing))
			val = ac->rate_po_cck = b43_phy_ac_rate_po(ac,
				b43_ppr_get_cck(&ac->txpwr_spacing_dist,
						r->idx), 0);
		else if (cck)
			val = ac->rate_po_cck = b43_phy_ac_cck_rate_po(ac);
		else
			val = b43_phy_ac_rate_po(ac,
				b43_ppr_get_ofdm(dist, bw, B43_PPR_SISO,
						 r->idx), cap);

		if (!cck)
			ac->rate_po_ofdm[r->idx] = val;
		/* wl writes bits 8:3 only, keeping the rest (pmap #90) */
		b43_shm_write16(dev, B43_SHM_SHARED, cell,
				(b43_shm_read16(dev, B43_SHM_SHARED, cell) &
				 0xfe07) | (val & 0x01f8));
	}

	b43_phy_ac_vht_rate_po(dev);
}

/*
 * Same form as the per-rate field of b43_phy_ac_prb_rsp_rate_po(), with two
 * differences: it is for the beacon rate only (6 Mbit/s at 5 GHz), and it is
 * always read on the 20 MHz row, not the operating width's. A beacon at a
 * CCK rate on 2.4 GHz takes the 1 Mbit/s field instead, from the SROM's CCK
 * offsets (b43_phy_ac_op_beacon_rate_set()).
 *
 * The vendor writes it from the 20 MHz power of the beacon rate, which
 * depends only on the per-rate table, so it is derived from that.
 *
 * Verified on the 43 cold segments: it equals the 6 Mbit/s per-rate field on
 * 37, and the other six are exactly the 40 and 80 MHz ones where the 20 MHz
 * and operating rows differ. The legacy limit applies here too.
 */
static u16 b43_phy_ac_beacon_pwr_offset_at(struct b43_wldev *dev,
					   enum b43_phy_ac_chain_site site)
{
	const struct b43_phy_ac *ac = dev->phy.ac;
	enum nl80211_chan_width w = ac->cal_width;
	u16 cap;

	if (ac->beacon_cck && b43_ppr_has_cck(&ac->txpwr_spacing))
		return b43_phy_ac_rate_po(ac,
				b43_ppr_get_cck(&ac->txpwr_spacing_dist, 0), 0);

	/*
	 * The cell is the 6 Mbit/s field, in each chip's form: at 20 and
	 * 40 MHz that of the operating width; at 80 MHz that of the 20 MHz row
	 * under the 20 MHz legacy limit, which on ch36, ch52, ch116 and ch132
	 * gives the beacon power of the three boards (ch100 is 2 to 3 dB above
	 * it on all of them).
	 */
	if (w == NL80211_CHAN_WIDTH_80 || ac->txpwr_pass2)
		w = NL80211_CHAN_WIDTH_20;
	cap = b43_phy_ac_legacy_cap(dev, site, w,
				    ac->txpwr_pass2 ? w : ac->cal_width);
	return b43_phy_ac_rate_po(ac,
			b43_ppr_get_ofdm(b43_phy_ac_rate_dist(dev),
					 b43_ppr_bw(w), B43_PPR_SISO, 0), cap);
}

/*
 * shm 0x00ce, the beacon's PHY control word 1: its power offset above the
 * primary's subband, as b43_txhdr_ac_legacy() fills a frame's.
 */
static u16 b43_phy_ac_beacon_phyctl1(struct b43_wldev *dev,
				     enum b43_phy_ac_chain_site site)
{
	return b43_phy_ac_beacon_pwr_offset_at(dev, site) |
	       b43_phy_ac_chanspec_sb(dev->phy.ac->chanspec);
}

/*
 * The beacon's rate class, from the template writer: on 2.4 GHz a CCK
 * beacon's power offset is the 1 Mbit/s field, rewritten here when the
 * class changes the field.
 */
static void b43_phy_ac_op_beacon_rate_set(struct b43_wldev *dev, bool cck)
{
	struct b43_phy_ac *ac = dev->phy.ac;

	if (ac->beacon_cck == cck)
		return;
	ac->beacon_cck = cck;
	if (b43_ppr_has_cck(&ac->txpwr_spacing))
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BEACPWROFF_AC,
				b43_phy_ac_beacon_phyctl1(dev,
						B43_PHY_AC_CHAIN_TXPWR));
}

static void b43_phy_ac_shm_mac_config_block(struct b43_wldev *dev)
{
	B43_AC_FN();
	b43_shm_mac_config_block(dev, dev->phy.ac->num_cores,
				 dev->phy.ac->coremask);
}

/*
 * CLASSCTL write with a status_mask update: no peek and no clip detect. The
 * capture has two cases of an isolated write with no preceding peek.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11402-11402, 11435-11435, 12185-12185, 14970-14970, 15720-15720,
 *   15746-15746, 16496-16496, 16534-16534, 16549-16549, 22892-22892,
 *   22895-22895, 22936-22936, 22951-22951, 27682-27682, 27685-27685,
 *   27699-27699, 30647-30647]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   7074-7074, 7123-7123, 7873-7873, 10384-10384, 11134-11134, 11160-11160,
 *   11910-11910, 11948-11948, 11963-11963, 18020-18020, 18023-18023,
 *   18064-18064, 18079-18079, 22894-22894, 22897-22897, 22911-22911,
 *   25929-25929]
 */
static void b43_phy_ac_classctl_write(struct b43_wldev *dev, bool arm)
{
	B43_AC_FN();
	struct b43_phy_ac *phy_ac = dev->phy.ac;

	/*
	 * BW20 is set at 20 MHz and clear above: 0x0df4/0x0df6 at 20 MHz,
	 * 0x05f4/0x05f6 at 40 and 80. The only write per attach that does not
	 * follow the width is the first, in channel_switch_prep(), which
	 * carries it over from its peek before coeff_bank_init() has set it.
	 * On 2.4 GHz the release adds CCKEN: the MacBookAir6,1's wl releases
	 * with 0x0df7 there, arms with 0x0df4 as on 5 GHz. Without it no CCK
	 * frame is received, beacons and probe responses at 1 Mb/s among them.
	 */
	u16 val = B43_PHY_AC_CLASSCTL_WAITEDEN;

	if (!arm) {
		val |= B43_PHY_AC_CLASSCTL_OFDMEN;
		if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ)
			val |= B43_PHY_AC_CLASSCTL_CCKEN;
	}
	/*
	 * wl forces the three enables only and keeps the rest of the register
	 * (pmap XOR runs, #90): BW20 is the width's own write in
	 * coeff_bank_init(), the other bits stay as the PHY holds them.
	 */
	b43_phy_maskset(dev, B43_PHY_AC_CLASSCTL,
			(u16)~(B43_PHY_AC_CLASSCTL_CCKEN |
			       B43_PHY_AC_CLASSCTL_OFDMEN |
			       B43_PHY_AC_CLASSCTL_WAITEDEN), val);
	phy_ac->status_mask = (phy_ac->status_mask & ~B43_PHY_AC_STATE_RX_ANY) |
			      (arm ? B43_PHY_AC_STATE_RX_WAITED
				   : (B43_PHY_AC_STATE_RX_WAITED |
				      B43_PHY_AC_STATE_RX_OFDM));
}

/* Peeked CLASSCTL write, the common pattern (35 cases in the capture). */
static void b43_phy_ac_classctl_write_peeked(struct b43_wldev *dev, bool arm)
{
	b43_phy_read_log(dev, B43_PHY_AC_CLASSCTL);
	b43_phy_ac_classctl_write(dev, arm);
}

/*
 * The RX gate: the three helpers above, each called by name, in the order
 * the stock driver uses (35 cases in the capture). Armed is 0x0140 = 0x0df4
 * (WAITED only) with clip detect on; released is 0x0df6 (OFDM | WAITED) with
 * clip detect off.
 *   1. classctl_write_peeked(arm), a peek plus a write of 0x0140
 *   2. adc_hold(!arm), four MODs on 0x02?d bit 0x0010
 *   3. clip_det(!arm), three MODs on 0x?d4 bit 0x4000
 */
static void b43_phy_ac_rx_gate_with_adc_hold(struct b43_wldev *dev, bool arm)
{
	b43_phy_ac_classctl_write_peeked(dev, arm);
	b43_phy_ac_adc_hold(dev, !arm);
	b43_phy_ac_clip_det(dev, !arm);
}

/*
 * Sampling passes per core for one idle-TSSI measurement: 1 at 20 and
 * 40 MHz, 256 at 80 (d6220 sweep: 6 reads of 0x0012 per segment against
 * 1536).
 *
 * Transcribed: the setup before the sampling is identical at 20 and 80 MHz,
 * so the count lives in the stock driver's loop, not in a register.
 */
static unsigned int b43_phy_ac_idle_tssi_passes(struct b43_wldev *dev)
{
	return dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_80 ? 256 : 1;
}

/*
 * Read back each wired chain's bbmult cell, 0x63 + 4 * core, and discard it.
 * The vendor's read is self-contained -- lock, read, unlock -- and
 * actab_read_bulk() does not unlock, so the unlock is here.
 */
static void b43_phy_ac_bbmult_peek(struct b43_wldev *dev)
{
	unsigned int c;

	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		b43_actab_read_log(dev, B43_ACTAB_IQLOCAL, 0x0063 + 4 * c, 1);
		b43_phy_ac_tbl_write_gate(dev, false);
	}
}

/*
 * Write @val into both bbmult cells of @core, 0x63 + 4 * core and 0x73 +
 * 4 * core, under its own lock of the table write gate.
 */
static void b43_phy_ac_bbmult_write(struct b43_wldev *dev,
					unsigned int core, const u16 *val)
{
	u16 saved = b43_phy_ac_tbl_write_lock(dev);

	b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, (u16)(0x0063 + 4 * core), 16, 1, val);
	b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, (u16)(0x0073 + 4 * core), 16, 1, val);
	b43_phy_ac_tbl_write_unlock(dev, saved);
}


/*
 * The measurement control the idle-TSSI and temperature readings borrow:
 * 0x0394 selects what 0x0393 arms, and bit 9 of 0x040f is held clear while
 * they run. Saved before, restored after.
 */
struct b43_phy_ac_meas_ctl {
	u16 r040f, r0394, r0393;
};

static void b43_phy_ac_meas_ctl_save(struct b43_wldev *dev,
				     struct b43_phy_ac_meas_ctl *ctl)
{
	ctl->r040f = b43_phy_read(dev, 0x040f);
	b43_phy_maskset(dev, 0x040f, (u16)~0x0200, 0);
	ctl->r0394 = b43_phy_read(dev, 0x0394);
	ctl->r0393 = b43_phy_read(dev, 0x0393);
}

static void b43_phy_ac_meas_ctl_restore(struct b43_wldev *dev,
					const struct b43_phy_ac_meas_ctl *ctl)
{
	b43_phy_write(dev, 0x0394, ctl->r0394);
	b43_phy_write(dev, 0x0393, ctl->r0393);
	/* wl puts back the whole register, not bit 9 only (pmap #90) */
	b43_phy_write(dev, 0x040f, ctl->r040f);
}

/*
 * Idle-TSSI: measure and commit the per-core base index. The index is
 * measured, not constant, and the loop is gated on the coremask. Three
 * iterations per bring-up, from op_switch_channel(), cal_idle_tssi() and
 * cal_idle_tssi_suspended().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11446-12192, 14981-15727, 15757-16503]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   7134-7880, 10395-11141, 11171-11917]
 */
static void b43_phy_ac_idle_tssi_meas(struct b43_wldev *dev)
{
	B43_AC_FN();
	/*
	 * The phase is absent above 5250 MHz on a first bring-up: the stock
	 * driver makes 18 accesses to RAD 0x0548 at ch36 and 9 at ch52, and the
	 * 9 left are from b43_radio_2069_pwron() and radio_percore_setup_1(),
	 * which run on both sides. RAD 0x004e/0x0166/0x024e/0x0366 and PHY
	 * 0x0747/0x0732/0x0733 agree.
	 *
	 * The gate is here rather than at the three call sites because the
	 * whole phase does not run.
	 *
	 * It does not hand back the RX gate: the bracket is gated at both ends
	 * (the arm in txpwrctrl_enable(), the close in op_switch_channel()),
	 * and the counts of 0x0140, 0x0339 and 0x02ed on cold05 are exact.
	 */
	if (!b43_phy_ac_may_calibrate_tx(dev))
		return;
	/*
	 * The per-core base index is measured here: it is the idle-TSSI
	 * readback divided by four, see the write of 0x0645 below.
	 *
	 * The REQUIRE preconditions are the caller's: iteration 1 (set_channel)
	 * runs with the MAC suspended, iteration 2 (cal_idle_tssi) with the
	 * MAC up, iteration 3 suspended again.
	 */
	static const u16 zero;
	struct b43_phy_ac *ac = dev->phy.ac;
	/* Each chain's state, saved before the measurement and put back. */
	struct {
		u16 r747, r732, r733, r734, r722, r727, r73c;
		u16 r739, r73a, r725, r4e, r166;
		u16 inner;
	} st[B43_PHY_AC_MAX_CORES] = { 0 };
	unsigned int core, c;
	u16 r013 = 0, r012 = 0, r464 = 0;
	u16 idle_tssi = 0;
	u16 seq_mode;

	b43_cal_begin(dev, B43_CAL_IDLE_TSSI);

	/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
	 *   11446-11520, 14981-15055, 15757-15831]
	 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
	 *   7134-7208, 10395-10469, 11171-11245]
	 */
	B43_AC_BLOCK(dev, "tssi_path_enable");
	/* Enable the TSSI path on each chain. */
	{
		unsigned int c;

		for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
			b43_phy_maskset(dev, 0x0072, (u16)~0x0004, 0x0004);
			b43_phy_maskset(dev, 0x0727 + c * 0x200, (u16)~0x0004, 0x0004);
			b43_phy_maskset(dev, 0x073c + c * 0x200, (u16)~0x0010, 0x0000);
		}
	}
	b43_phy_ac_radio_percore_setup_1(dev);
	/* a save: put back whole after the per-core loop (pmap #90) */
	seq_mode = b43_phy_read_log(dev, B43_PHY_AC_RF_SEQ_MODE);
	/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
	 *   11522-12192, 15057-15727, 15833-16503]
	 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
	 *   7210-7880, 10471-11141, 11247-11917]
	 */
	B43_AC_BLOCK(dev, "rf_seq_mode_percore");
	/*
	 * The per-core fields of RF_SEQ_MODE are coremask and coremask << 12:
	 * 0x0003/0x3000 on a 2x2, 0x0007/0x7000 on a 3x3.
	 */
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x0007, dev->phy.ac->coremask);
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x7000,
			(u16)(dev->phy.ac->coremask << 12));

	for_each_set_bit(core, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 p = (u16)(core * 0x0200);
		struct b43_phy_ac_meas_ctl ctl;
		u16 base_index, gate;

		/*
		 * Prologue, once per measured core. The 0x0140 gate is already
		 * armed by the rx_gate_with_adc_hold(true) at the end of
		 * adc_reset(), and is released and re-armed at the end of the
		 * per-core body.
		 *
		 * The table gate is peeked here and locked four reads later;
		 * the peek is what the unlock before the bbmult read-back
		 * restores.
		 */
		gate = b43_phy_read(dev, B43_PHY_AC_REG_TBL_WRITE_GATE);
		b43_phy_ac_meas_ctl_save(dev, &ctl);
		b43_phy_ac_tbl_write_gate(dev, true);

		/* Save each chain's bbmult and gain state. */
		for_each_set_bit(c, &ac->coremask, ac->num_cores) {
			u16 s = (u16)(c * 0x200);

			b43_actab_read_bulk(dev, B43_ACTAB_IQLOCAL, (u16)(0x63 + 4 * c), 16, 1,
					    &ac->bbmult_saved[c]);
			st[c].r747 = b43_phy_read(dev, 0x0747 + s);
			st[c].r732 = b43_phy_read(dev, 0x0732 + s);
			st[c].r733 = b43_phy_read(dev, 0x0733 + s);
			st[c].r734 = b43_phy_read(dev, 0x0734 + s);
			st[c].r722 = b43_phy_read(dev, 0x0722 + s);
			st[c].r727 = b43_phy_read(dev, 0x0727 + s);
			st[c].r73c = b43_phy_read(dev, 0x073c + s);
		}

		/* Quiet every chain: gains, bbmult and the TSSI radio path. */
		for_each_set_bit(c, &ac->coremask, ac->num_cores) {
			u16 s = (u16)(c * 0x200);
			u16 inner;

			b43_phy_write(dev, 0x0732 + s, 0x0000);
			b43_phy_write(dev, 0x0733 + s, 0x0000);
			b43_phy_write(dev, 0x0747 + s, 0x0000);
			b43_phy_maskset(dev, 0x0734 + s, (u16)~0x0038, 0);
			b43_phy_maskset(dev, 0x0722 + s, (u16)~0x0001, 0x0001);
			b43_phy_maskset(dev, 0x0722 + s, (u16)~0x0008, 0x0008);
			inner = b43_phy_ac_tbl_write_lock(dev);
			b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, (u16)(0x0063 + 4 * c), 16, 1, &zero);
			b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, (u16)(0x0073 + 4 * c), 16, 1, &zero);
			b43_phy_ac_tbl_write_unlock(dev, inner);
			st[c].r4e = b43_radio_read(dev, 0x004e + s);
			st[c].r166 = b43_radio_read(dev, 0x0166 + s);
			b43_actab_read_log(dev, B43_ACTAB_RFSEQ, 0x017e + 0x10 * c, 1);
			/*
			 * pdet_range: no pdetrange5g in the NVRAM of these
			 * boards (default 0), and the SPROM8 FEM offsets are
			 * 0xffff on SROM 11, so the bits are cleared.
			 */
			b43_radio_maskset(dev, 0x004e + s, (u16)~0x0e00, 0);
			b43_radio_maskset(dev, 0x0166 + s, (u16)~0x0002, 0x0002);
		}

		/* The bbmult cells as they stand mid-sequence, written back. */
		b43_phy_ac_tbl_write_unlock(dev, gate);
		fsleep(100);
		for_each_set_bit(c, &ac->coremask, ac->num_cores) {
			b43_actab_read_bulk(dev, B43_ACTAB_IQLOCAL, (u16)(0x0063 + 4 * c),
					    16, 1, &st[c].inner);
			b43_phy_ac_tbl_write_gate(dev, false);
		}
		for_each_set_bit(c, &ac->coremask, ac->num_cores)
			b43_phy_ac_bbmult_write(dev, c, &st[c].inner);

		b43_phy_ac_cca_pulse(dev);
		b43_phy_ac_run_samples(dev, 0x0000, false);
		fsleep(100);

		/* Gain override on every chain, then put back in reverse. */
		for_each_set_bit(c, &ac->coremask, ac->num_cores) {
			u16 s = (u16)(c * 0x200);

			st[c].r739 = b43_phy_read(dev, B43_PHY_AC_AFE_C1_OVER + s);
			b43_phy_write(dev, B43_PHY_AC_AFE_C1_OVER + s, st[c].r739 | 0x0080);
			st[c].r73a = b43_phy_read(dev, 0x073a + s);
			b43_phy_write(dev, 0x073a + s, st[c].r73a);
			st[c].r725 = b43_phy_read(dev, B43_PHY_AC_AFE_C1 + s);
			b43_phy_write(dev, B43_PHY_AC_AFE_C1 + s, st[c].r725 | 0x0004);
		}
		udelay(1);
		for (c = ac->num_cores; c-- > 0; ) {
			u16 s = (u16)(c * 0x200);

			if (!(ac->coremask & BIT(c)))
				continue;
			b43_phy_write(dev, B43_PHY_AC_AFE_C1 + s, st[c].r725);
			b43_phy_write(dev, 0x073a + s, st[c].r73a);
			b43_phy_write(dev, B43_PHY_AC_AFE_C1_OVER + s, st[c].r739);
		}
		fsleep(100);
		/*
		 * Sample the measurement and average it. Each pass arms the
		 * measurement and reads 0x0013 then 0x0012; a pass with a zero
		 * measurement field is dropped. The arming is per pass: the
		 * captures rewrite 0x0394 and 0x0393 before every pair of
		 * reads, which shows at 80 MHz where there are 256.
		 */
		{
			unsigned int passes = b43_phy_ac_idle_tssi_passes(dev);
			unsigned int i;
			u32 sum = 0;

			for (i = 0; i < passes; i++) {
				/* wl sets bit 15 on the value read (pmap, #90) */
				u16 r0393 = b43_phy_read(dev, 0x0393);

				b43_phy_write(dev, 0x0394, 0x0110 | core);
				b43_phy_write(dev, 0x0393, r0393 | 0x8000);

				r013 = b43_phy_read(dev, 0x0013);
				r012 = b43_phy_read(dev, 0x0012);
				b43_cal_report(dev, AC_CAL_IDLE_TSSI_PASS, core, i,
					       r013, r012);

				if (!(r012 & B43_PHY_AC_IDLE_TSSI_MEAS))
					continue;
				sum += (r012 & B43_PHY_AC_IDLE_TSSI_MEAS) >> 2;
			}

			idle_tssi = (u16)(B43_PHY_AC_IDLE_TSSI_BASE +
					  sum / passes);
			b43_cal_report(dev, AC_CAL_IDLE_TSSI_SUM, core, sum,
				       passes);
		}
		r464 = b43_phy_read(dev, 0x0464);
		b43_phy_set(dev, B43_PHY_AC_SAMP_PLAY_CTL, B43_PHY_AC_SAMP_PLAY_STOP);
		b43_phy_mask(dev, B43_PHY_AC_SAMP_PLAY_CTL, (u16)~0x0004);
		for_each_set_bit(c, &ac->coremask, ac->num_cores)
			b43_phy_ac_bbmult_write(dev, c, &zero);
		b43_phy_ac_cca_pulse(dev);

		/*
		 * Put every chain back as it was, 0x0722 too (wl saves and
		 * restores it like the others, pmap #90). 0x0734 is what it was read as: 0x0000
		 * on the d6220, 0x0029 on the tg789vac.
		 */
		for_each_set_bit(c, &ac->coremask, ac->num_cores) {
			u16 s = (u16)(c * 0x200);

			b43_phy_write(dev, 0x0732 + s, st[c].r732);
			b43_phy_write(dev, 0x0733 + s, st[c].r733);
			b43_phy_write(dev, 0x0747 + s, st[c].r747);
			b43_phy_write(dev, 0x0722 + s, st[c].r722);
			b43_phy_write(dev, 0x0734 + s, st[c].r734);
			b43_phy_write(dev, 0x0727 + s, st[c].r727);
			b43_phy_write(dev, 0x073c + s, st[c].r73c);
			b43_phy_ac_bbmult_write(dev, c, &ac->bbmult_saved[c]);
			/*
			 * Restore what st[c].r4e saved at the start of the
			 * turn. The captures write back, position by position,
			 * what they read: a value derived from the width misses
			 * the third turn, where the register holds 0x80c0 at 20
			 * MHz and 0x0123 at 40 (and the per-core twin 0x8109 at
			 * 40). What leaves those bits there is not known.
			 */
			b43_radio_write(dev, 0x004e + s, st[c].r4e);
			b43_radio_write(dev, 0x0166 + s, st[c].r166);
		}
		b43_phy_ac_tbl_write_gate(dev, true);
		b43_phy_ac_meas_ctl_restore(dev, &ctl);
		b43_phy_ac_tbl_write_gate(dev, false);
		/*
		 * The base index is
		 *
		 *   0x200 + sum(meas >> 2 over the non-zero passes) / passes
		 *
		 * meas being 0x0012's measurement field, the division
		 * truncating and the divisor counting every pass. Exact on all
		 * 52 sweep segments, every width, both cores (312 writes of
		 * 0x0645 and 0x0845); dropping any of the three rules costs 11
		 * or more, all at 80 MHz, or all three writes on ch140/20.
		 *
		 * The 0x200 is bit 11 of the readback surviving the shift: a
		 * pass reading 0x0800 has a zero measurement field. Core 1
		 * measures zero on every pass of every capture and writes 0x200
		 * flat.
		 *
		 * The stock trace shows bits 10 to 15 of 0x?645 set (0xfe02
		 * under mask 0x03ff): it holds the index as a sign-extended s16
		 * and mod_phy_reg() writes `val & mask`, while
		 * b43_phy_maskset() ORs the set in whole, hence the mask here.
		 */
		base_index = idle_tssi & 0x03ff;
		b43_phy_maskset(dev, 0x0645 + p, (u16)~0x03ff, base_index);

		b43dbg(dev->wl,
		       "phy-ac: idle-tssi c%u meas: 0x013=0x%04x 0x012=0x%04x 0x464=0x%04x radio 0x4e=0x%04x 0x166=0x%04x prog=0x%04x\n",
		       core, r013, r012, r464,
		       st[core].r4e, st[core].r166, base_index);
		b43_cal_report(dev, AC_CAL_IDLE_TSSI_IDX, core, base_index, r464);
	}

	/*
	 * After the per-core loop: RF_SEQ_MODE as it was found (every core on,
	 * 0x7733 on the d6220, 0x7777 on a 3x3), RX armed.
	 */
	b43_phy_write(dev, B43_PHY_AC_RF_SEQ_MODE, seq_mode);
	b43_phy_ac_rx_gate_with_adc_hold(dev, false);
}

/*
 * The stock driver's own locale, in quarter-dBm before the margin, per
 * primary channel and width. These are conducted limits: the d6220 (5.5 dB
 * antenna gain), the agcombo (5.5) and the tg789vac (4.25), with different
 * maxp5ga and mcsbw*po, write the same target wherever one of these binds,
 * and their own SROM value elsewhere. brcmsmac has the same kind of table
 * (locale_5g_* in channel.c); this one is measured, from PHY.MOD 0x0646
 * mask=0x00ff in every cold segment of the d6220 and the tg789vac-v2. It is
 * combined with cfg80211's limit in b43_phy_ac_reg_ceiling().
 *
 * Only the rows that bind on at least one board.
 */
static const struct b43_ppr_locale b43_phy_ac_locale_20[] = {
	{  36,  48, 62 },
	{  64,  64, 82 },
	{ 100, 100, 82 },
	{ 104, 128, 90 },
	{ 132, 144, 86 },
};

static const struct b43_ppr_locale b43_phy_ac_locale_40[] = {
	{  36,  44, 74 },
	{  60,  60, 66 },
	{ 100, 100, 74 },
};

static const struct b43_ppr_locale b43_phy_ac_locale_80[] = {
	{  36,  36, 74 },
	{ 100, 100, 82 },
};

static const struct b43_phy_ac_locales b43_phy_ac_locale_bw[] = {
	[B43_PPR_BW_20] = B43_PHY_AC_LOCALES(b43_phy_ac_locale_20),
	[B43_PPR_BW_40] = B43_PHY_AC_LOCALES(b43_phy_ac_locale_40),
	[B43_PPR_BW_80] = B43_PHY_AC_LOCALES(b43_phy_ac_locale_80),
};

/*
 * The same locale's limit for a 20 MHz channel inside a bonded one, which
 * the TX power adjust after the channel switch applies to the operating
 * row (b43_phy_ac_txpwr_adjust()): the d6220 and the agcombo write 62 on
 * that pass on ch36 and ch44 at 40 and 80 MHz, between two passes at their
 * own 66 and 68, with the legacy rates at their 20 MHz power. The tg789vac
 * leaves its 68 on that pass; what differs on that board is not known, and
 * the port follows the d6220.
 */
static const struct b43_ppr_locale b43_phy_ac_locale_20in[] = {
	{  36,  48, 68 },
};

static u16 b43_phy_ac_locale_ceiling(struct b43_phy_ac *ac)
{
	return b43_phy_ac_locale_at(b43_phy_ac_locale_bw, ac->cal_width,
				    ac->cal_channel);
}

static u16 b43_phy_ac_locale_20in_ceiling(struct b43_phy_ac *ac)
{
	if (ac->cal_width == NL80211_CHAN_WIDTH_20)
		return 0;
	return b43_ppr_locale_limit(b43_phy_ac_locale_20in,
				    ARRAY_SIZE(b43_phy_ac_locale_20in),
				    ac->cal_channel);
}

/*
 * Regulatory ceiling for the configuration in quarter-dBm, 0 when none
 * applies: QDB(ch->max_power) - antgain clamped at zero, an upper bound on
 * the SROM limit as in brcmsmac, over every 20 MHz channel a bonded
 * configuration occupies. cfg80211's max_power is EIRP, so the antenna gain
 * comes off.
 *
 * The stock driver's ceilings bind on a first bring-up, under the locale it
 * runs before userspace sets a country, not on the hot sweeps. They are
 * conducted limits, board-independent: the d6220, the agcombo and the
 * tg789vac (antenna gains 5.5, 5.5 and 4.25 dB) write the same 56 on
 * ch36-48/20, 60 on ch60/40, 68 on ch100/40, 76 on ch100 at 20 and 80. Being
 * per bandwidth while cfg80211 has one value per 20 MHz channel, they come
 * from the measured table of b43_phy_ac_locale_ceiling(); the tighter wins.
 */
static u16 b43_phy_ac_reg_ceiling(struct b43_wldev *dev)
{
	const struct cfg80211_chan_def *chandef = &dev->wl->hw->conf.chandef;
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int span, low, i;
	int antgain, best = INT_MAX;

	if (!chandef->chan)
		return 0;

	span = 1 << b43_ppr_bw(ac->cal_width);
	antgain = b43_phy_ac_antgain(dev);

	/*
	 * Every 20 MHz channel of the block, from the lowest up, whichever of
	 * them is the primary; each is looked up on its own, since a domain
	 * may cap them differently.
	 */
	low = ac->cal_freq - 10 * (span - 1);
	for (i = 0; i < span; i++) {
		struct ieee80211_channel *sub;
		int lim;

		sub = ieee80211_get_channel(dev->wl->hw->wiphy, low + 20 * i);
		if (!sub || sub->max_power <= 0)
			continue;

		lim = INT_TO_Q52(sub->max_power) - antgain;
		if (lim < 0)
			lim = 0;
		if (lim < best)
			best = lim;
	}

	/*
	 * The configured TX power, which mac80211 has already capped to the
	 * channel's limit, so it is in the same units as max_power.
	 */
	if (dev->phy.desired_txpower > 0) {
		int lim = INT_TO_Q52(dev->phy.desired_txpower) - antgain;

		if (lim < 0)
			lim = 0;
		if (lim < best)
			best = lim;
	}

	{
		u16 locale = b43_phy_ac_locale_ceiling(ac);

		if (locale && locale < best)
			best = locale;
		if (ac->txpwr_pass2) {
			locale = b43_phy_ac_locale_20in_ceiling(ac);
			if (locale && locale < best)
				best = locale;
		}
	}
	return best == INT_MAX ? 0 : (u16)best;
}

/*
 * TX power target: the per-rate table and its maximum per core, as in
 * brcmsmac and b43_nphy_op_recalc_txpower() with the rev 11 table: per rate,
 * min(SROM limit, regulatory limit) less the 6-unit margin, floored at
 * 1 dBm. The maximum over the rates goes to 0x0646[7:0] per core, the power
 * loop's target.
 *
 * The 6 + antenna gain phy_n.c keeps under "#if 0" is what the captures
 * show, with the antenna gain on the regulatory side only: exact from the
 * SROM on all 26 hot configurations.
 *
 * The 1 dBm floor, not brcmsmac's 8, binds only on the d6220's UNII-3
 * (maxp5ga 0), where all eight configurations write 0x04 (cold21-ch149-bw20).
 * Nor are the rates below the TSSI-visible power (17 quarters there)
 * dropped: 4 is programmed anyway.
 *
 * The SROM table is loaded from the lowest maxp5ga of the active cores, as
 * b43's loader does, and each core adds back its own difference (zero on
 * the captured boards). The 40 and 80 MHz tables carry their 20-in-40,
 * 20-in-80 and 40-in-80 rows, so the maximum lands on the smallest mcsbw*po
 * offset of the widths the channel contains. Against the hot sweep this is
 * exact at 20 and 40 MHz and on ch36 and ch100 at 80; at ch36/40, ch52/40
 * and ch52/80 the stock driver takes two more units off, from a per-rate
 * country limit, the user target or the TSSI threshold: the captures do not
 * say which.
 *
 * Returns whether the target changed since the last computation.
 */
static bool b43_phy_ac_txpwr_recalc(struct b43_wldev *dev)
{
	B43_AC_FN();
	const struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	struct b43_phy_ac *ac = dev->phy.ac;
	struct b43_ppr *ppr = &ac->txpwr_ppr;
	unsigned int sb = b43_ppr_sprom_r11_subband(ac->cal_channel,
						    ac->cal_width);
	u16 ceiling = b43_phy_ac_reg_ceiling(dev);
	unsigned int core;
	u8 maxp, max;

	if (ac->txpwr_calc_chan == ac->cal_channel &&
	    ac->txpwr_calc_width == ac->cal_width &&
	    ac->txpwr_calc_ceiling == ceiling)
		return false;

	maxp = b43_ppr_load_sprom_r11(ppr, sprom, ac->coremask, ac->num_cores,
				      ac->cal_channel, ac->cal_width,
				      (u8)min_t(u16, ceiling, 0xff));
	b43_ppr_load_sprom_r11_spacing(&ac->txpwr_spacing, sprom,
				       ac->cal_channel, ac->cal_width);
	if (!maxp)
		b43warn(dev->wl,
			"AC-PHY: maxp5ga is 0 for the sub-band of channel %u: "
			"the SROM declares no power, target at the floor\n",
			ac->cal_channel);
	b43_ppr_add(ppr, -6);
	b43_ppr_apply_min(ppr, INT_TO_Q52(1));
	max = b43_ppr_get_max(ppr);
	b43_ppr_dist(ppr, max, &ac->txpwr_dist);
	b43_ppr_dist(&ac->txpwr_spacing, b43_ppr_get_max(&ac->txpwr_spacing),
		     &ac->txpwr_spacing_dist);

	ac->txpwr_maxp = maxp;

	if (b43_ppr_sprom_r11_has_subband_po(sprom) && !ac->txpwr_calc_chan)
		b43warn(dev->wl,
			"AC-PHY: the SROM has explicit sub-band row offsets "
			"(sb*/dot11agdup*/mcslr*), which are not applied: "
			"the 40/80 MHz power target may differ\n");

	for (core = 0; core < ac->num_cores; core++) {
		const struct ssbn_sprom_core_pwr_info *pi =
			&sprom->core_pwr_info[core];
		u8 own = ac->cal_channel <= 14 ? pi->maxp2ga : pi->maxp5ga[sb];
		u8 target = max;

		if (own > maxp)
			target = (u8)min_t(unsigned int, max + (own - maxp), 0x7f);
		ac->txpwr_max[core] = target;
	}

	ac->txpwr_calc_chan = ac->cal_channel;
	ac->txpwr_calc_width = ac->cal_width;
	ac->txpwr_calc_ceiling = ceiling;

	return true;
}

/*
 * The target registers, one per core, from the highest core down as the
 * stock driver does (0x0846 before 0x0646). Called from the channel setup at
 * its two sites and from adjust_txpower().
 */
static void b43_phy_ac_txpwr_target_write(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int cr;

	for (cr = ac->num_cores; cr-- > 0; ) {
		if (!((ac->coremask >> cr) & 1))
			continue;
		b43_phy_maskset(dev, 0x0646 + cr * 0x0200, (u16)~0x00ff,
				ac->txpwr_max[cr]);
	}
}

/*
 * est_pwr transfer function for one core: b43_ppr_est_pwr() over 128
 * entries instead of the N-PHY's 64, capped at 0x7f. The coefficients are
 * the SPROM pa5ga[] triple of the current sub-band, with a per-core default
 * for boards whose triple is all zero.
 *
 * On 2.4 GHz the triple is pa2ga[], one for the band; with the archer-t5e's
 * SROM this matches its tables 0x40 and 0x60 128/128 on both chains. No board
 * here has an empty pa2ga, so the 5 GHz default is used for 2.4 GHz too.
 */
static void b43_phy_ac_est_pwr_lut(struct b43_wldev *dev, unsigned int core,
				   unsigned int grp, u16 *lut)
{
	static const struct { s16 a1, b0, b1; } pwrdet_def[3] = {
		{ (s16)0xff49, (s16)0x12d9, (s16)0xfd99 },
		{ (s16)0xff54, (s16)0x1212, (s16)0xfd89 },
		{ (s16)0xff53, (s16)0x11b7, (s16)0xfdc0 },
	};
	const struct ssbn_sprom_core_pwr_info *pw =
		&dev->dev->bus_sprom->core_pwr_info[core];
	const u16 *pa = b43_current_band(dev->wl) == NL80211_BAND_2GHZ ?
		pw->pa2ga : &pw->pa5ga[grp * 3];
	s16 a1, b0, b1;
	int j;

	if (pa[0] || pa[1] || pa[2]) {
		a1 = (s16)pa[0];
		b0 = (s16)pa[1];
		b1 = (s16)pa[2];
	} else {
		a1 = pwrdet_def[core].a1;
		b0 = pwrdet_def[core].b0;
		b1 = pwrdet_def[core].b1;
	}

	for (j = 0; j < 128; j++)
		lut[j] = (u16)(min(b43_ppr_est_pwr(a1, b0, b1, j), 0x7f) & 0xff);
}

/*
 * The programming half of txpwrctrl_setup(), for sub-band @grp: current
 * index, target power, the est_pwr LUT of every active core and table 0x21.
 * Separate because b43_phy_ac_down() issues the same sequence again, on the
 * sub-band setup() cached.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   13072-13404, 13746-14078]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   8766-9098, 9376-9708]
 */
static void b43_phy_ac_txpwrctrl_program(struct b43_wldev *dev,
					 unsigned int grp)
{
	B43_AC_FN();
	u8 num_cores = dev->phy.ac->num_cores;
	u32 ppr[24] = { 0 };
	u8 core;

	/*
	 * Table 0x21, 24 u32s: the power-detector offsets by rate group, one
	 * byte per core in the low bytes of each word. Entries 1, 5 and 6 take
	 * the sub-band nibble of pdoffset40ma[core], entry 10 that of
	 * pdoffset80ma[core]; the rest is zero (rev 11 has no 20 MHz field, and
	 * pdoffsetcckma is zero on the one board that declares it).
	 *
	 * The d6220 and the agcombo have the same nibble on every core; the
	 * tg789vac-v2 has a different one per core and sub-band in both fields,
	 * and all 129 writes of its 43 cold segments follow this formula.
	 *
	 * On 2.4 GHz only entry 5 is used, at 20 and 40 MHz alike: the 4-bit
	 * pdoffset2g40ma[core] sign-extended to a byte, unless
	 * pdoffset2g40mvalid is set, when wl 7.14 writes zeros. The RT-AC66U B1
	 * has 8 on every core and reads 0x00f8f8f8 on ch1, ch6 and ch11 at 20
	 * MHz and ch6 at 40; the MacBookAir6,1 and the archer-t5e write zeros
	 * (blank field).
	 */
	for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
		const struct ssbn_sprom *sp = dev->dev->bus_sprom;
		u32 o40, o80;

		if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ) {
			if (sp->pdoffset2g40mvalid)
				break;
			ppr[5] |= (u32)(u8)sign_extend32(sp->pdoffset2g40ma[core],
							 3) << (8 * core);
			continue;
		}

		o40 = (sp->pdoffset40ma[core] >> (4 * grp)) & 0xf;
		o80 = (sp->pdoffset80ma[core] >> (4 * grp)) & 0xf;
		ppr[1] |= o40 << (8 * core);
		ppr[5] |= o40 << (8 * core);
		ppr[6] |= o40 << (8 * core);
		ppr[10] |= o80 << (8 * core);
	}

	b43_phy_maskset(dev, 0x0072, (u16)~(0x0001), (0x0001));
	b43_phy_maskset(dev, 0x0070, (u16)~0x8000, 0);
	b43_phy_maskset(dev, 0x0070, (u16)~(0x0100), (0x0100));
	b43_phy_maskset(dev, 0x0072, (u16)~0x4000, 0);
	b43_phy_maskset(dev, 0x0072, (u16)~(0x4000), (0x4000));
	b43_phy_maskset(dev, 0x0070, (u16)~0x8000, 0);

	/* Per-core current index: 0x14. */
	for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
		b43_phy_maskset(dev, 0x0644 + core * 0x0200, (u16)~0x007f, 0x0014);
	}

	/* Target power and control bits: 0xc8. */
	b43_phy_maskset(dev, 0x0071, (u16)~0x00ff, 0x00c8);
	b43_phy_maskset(dev, 0x0071, (u16)~0x0700, 0x0400);
	b43_phy_maskset(dev, 0x0070, (u16)~0x0800, 0);
	b43_phy_maskset(dev, 0x0070, (u16)~(0x0400), (0x0400));

	/*
	 * Per-core target power, high core to low as the stock driver does. The
	 * value is from b43_phy_ac_txpwr_recalc(): the 0x38 every board writes
	 * on attach is the regulatory ceiling binding.
	 */
	b43_phy_ac_txpwr_target_write(dev);

	/*
	 * Per-core est_pwr LUT, 128 u16s, then the per-rate ppr, 24 u32s, with
	 * plain bulk writes: the gate is held by the relock at the phase
	 * transition.
	 */
	for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
		u16 lut[128];


		b43_phy_ac_est_pwr_lut(dev, core, grp, lut);
		b43_actab_write_bulk(dev, B43_ACTAB_ESTPWR(core), 0, 16, 128, lut);
	}
	b43_actab_write_bulk(dev, 0x21, 0, 32, 24, ppr);
}

static void b43_phy_ac_txpwrctrl_setup(struct b43_wldev *dev, u16 freq)
{
	B43_AC_FN();
	unsigned int grp = b43_phy_ac_pa5g_group(dev, freq);

	dev->phy.ac->pa5g_grp = (u8)grp;

	/*
	 * The stock driver's state on entry: CLASSCTL released (0x0df6), clip
	 * detect enabled on every core, the CCA_RESET pulse finished, the MAC
	 * suspended. txpwrctrl is set up with the RX classifier live.
	 */
	B43_PHY_AC_REQUIRE(dev,
			   B43_PHY_AC_STATE_RX_WAITED |
			   B43_PHY_AC_STATE_RX_OFDM,
			   B43_PHY_AC_STATE_RX_CCK |
			   B43_PHY_AC_STATE_CLIP_ALL_DIS |
			   B43_PHY_AC_STATE_CCA_RESET |
			   B43_PHY_AC_STATE_MAC_EN);

	b43_phy_ac_txpwrctrl_program(dev, grp);
}

/*
 * Program the per-chain TX gain from the open-loop txgain LUT at index @idx.
 * At index 0x40 it rewrites what adc_reset() already programs, so it leaves
 * no footprint of its own in the capture. It is the only knob on the
 * operating index and runs last: change the index here, not the adc_reset()
 * constants.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   22770-22841, 27560-27631]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   17898-17969, 22772-22843]
 */
void b43_phy_ac_txpwr_by_index(struct b43_wldev *dev, u8 idx)
{
	B43_AC_FN();
	struct b43_phy_ac *ac = dev->phy.ac;
	static const u16 bbmult_lo[3] = { 0x0063, 0x0067, 0x006b };
	static const u16 bbmult_hi[3] = { 0x0073, 0x0077, 0x007b };
	unsigned int core;
	u16 saved;

	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	/*
	 * The side effects some stock call sites wrap around this sequence
	 * (restoring 0x0070 bits 15:13, writing 0x1641) are the caller's.
	 */
	saved = b43_phy_ac_tbl_write_lock(dev);

	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		const u16 *e = b43_actab_get_tx_gain_table(dev)[idx];
		u16 g0, g1, g2, bbmult, inner;

		bbmult =  e[0]       & 0x00ff;
		g0     = (e[0] >> 8) | ((e[1] & 0x00ff) << 8);
		g1     = (e[1] >> 8) | ((e[2] & 0x00ff) << 8);
		g2     =  e[2] >> 8;

		/* The gain code, three RFSEQ cells. */
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, (u16)(core + 0x0100), 16, 1, &g0);
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, (u16)(core + 0x0103), 16, 1, &g1);
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, (u16)(core + 0x0106), 16, 1, &g2);

		/* bbmult, both IQLOCAL cells, under a nested lock. */
		inner = b43_phy_ac_tbl_write_lock(dev);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, bbmult_lo[core], 16, 1, &bbmult);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, bbmult_hi[core], 16, 1, &bbmult);
		b43_phy_ac_tbl_write_unlock(dev, inner);

		b43dbg(dev->wl,
		       "phy-ac: txpwr_by_index core %u idx %u gain %04x/%04x/%04x bbmult %02x\n",
		       core, idx, g0, g1, g2, bbmult);
	}

	b43_phy_ac_tbl_write_unlock(dev, saved);
}

/*
 * Run one RF sequencer command as the vendor does: save RFCTL1 and the
 * table-write gate, set bit 0 of the gate and bits 1:0 of RFCTL1, trigger
 * @rf_seq (a B43_PHY_AC_RF_SEQ_* bit), wait for it to clear, then write both
 * registers back.
 *
 * Returns true if the sequence completed, false on timeout.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   6919-6931, 6932-6942, 30615-30625]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   2589-2601, 2602-2612, 25897-25907]
 */
static bool b43_phy_ac_force_rf_sequence(struct b43_wldev *dev, u16 rf_seq)
{
	B43_AC_FN();
	u16 rfctl1 = b43_phy_read_log(dev, B43_PHY_AC_RFCTL1);
	u16 gate = b43_phy_read_log(dev, B43_PHY_AC_REG_TBL_WRITE_GATE);
	bool done;

	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE,
			(u16)~B43_PHY_AC_RF_SEQ_OVERRIDE_GATE,
			B43_PHY_AC_RF_SEQ_OVERRIDE_GATE);
	b43_phy_set(dev, B43_PHY_AC_RFCTL1, 0x0003);
	b43_phy_set(dev, B43_PHY_AC_RF_SEQ_TRIG, rf_seq);

	done = b43_phy_ac_rfseq_wait_done(dev, rf_seq,
					  B43_PHY_AC_RF_SEQ_FORCE_TURNS);
	if (!done)
		b43err(dev->wl, "AC-PHY: RF sequence 0x%04x timeout\n", rf_seq);

	b43_phy_write(dev, B43_PHY_AC_RFCTL1, rfctl1);
	b43_phy_write(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, gate);
	return done;
}

/*
 * Play @nsamp + 1 samples of the loaded tone, looping. RFCTL1 bit 0 is held
 * for the play and written back as it was found. With @iqmode the play is
 * started through 0x0382, the IQLOCAL control, for the TX calibrations,
 * otherwise through the sample-play control.
 */
static void b43_phy_ac_run_samples(struct b43_wldev *dev, u16 nsamp,
				   bool iqmode)
{
	u16 rfctl1;

	b43_phy_mask(dev, 0x0471, (u16)~0x0001);
	b43_phy_write(dev, B43_PHY_AC_SAMP_PLAY_NSAMP, nsamp);
	b43_phy_write(dev, B43_PHY_AC_SAMP_PLAY_LOOPS, 0xffff);
	b43_phy_write(dev, B43_PHY_AC_SAMP_PLAY_WAIT, 0x003c);
	rfctl1 = b43_phy_read_log(dev, B43_PHY_AC_RFCTL1);
	b43_phy_set(dev, B43_PHY_AC_RFCTL1, 0x0001);
	b43_phy_mask(dev, B43_PHY_AC_SAMP_PLAY_CTL, (u16)~0x0004);
	b43_phy_mask(dev, B43_PHY_AC_SAMP_PLAY_CTL,
		     (u16)~B43_PHY_AC_SAMP_PLAY_START);
	b43_phy_mask(dev, 0x0382, (u16)~0xc000);
	if (iqmode)
		b43_phy_set(dev, 0x0382, 0x8000);
	else
		b43_phy_set(dev, B43_PHY_AC_SAMP_PLAY_CTL,
			    B43_PHY_AC_SAMP_PLAY_START);

	if (!b43_phy_ac_rfseq_wait_done(dev, 0x0001,
					B43_PHY_AC_RUN_SAMPLES_TURNS))
		b43err(dev->wl, "AC-PHY: sample play timeout\n");

	b43_phy_write(dev, B43_PHY_AC_RFCTL1, rfctl1);
}

/*
 * CCA reset strobe: pulse bit 0x4000 of BBCFG (0x0001) with the PHY clock
 * forced, and track the state. Always a maskset pair: every op on 0x0001 in
 * both cold sweeps is a MOD (696 on the d6220, 784 on the agcombo).
 *
 * All 38 CCA pulses of cold01 are the same four ops:
 *
 *   PHY.FGC val=0x0001
 *   PHY.MOD addr=0x0001 val=0x4000 mask=0x4000
 *   PHY.MOD addr=0x0001 val=0x0000 mask=0x4000
 *   PHY.FGC val=0x0000
 *
 * so there is one function; b43_phy_ac_reset_cca() is the name it is called by.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11398-11399, 11444-11445, 11709-11710, 11795-11796, 12038-12039,
 *   12124-12125, 14979-14980, 15244-15245, 15330-15331, 15573-15574,
 *   15659-15660, 15755-15756, 16020-16021, 16106-16107, 16349-16350,
 *   16435-16436, 16543-16544, 19695-19696, 22876-22877, 22945-22946,
 *   24485-24486, 27666-27667, 27708-27709, 28465-28466, 28577-28578,
 *   28837-28838, 28953-28954, 29213-29214, 29329-29330, 29538-29539,
 *   29654-29655, 29761-29762, 29956-29957, 30063-30064, 30380-30381]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   7070-7071, 7132-7133, 7397-7398, 7483-7484, 7726-7727, 7812-7813,
 *   10393-10394, 10658-10659, 10744-10745, 10987-10988, 11073-11074,
 *   11169-11170, 11434-11435, 11520-11521, 11763-11764, 11849-11850,
 *   11957-11958, 14823-14824, 18004-18005, 18073-18074, 19697-19698,
 *   22878-22879, 22920-22921, 23677-23678, 23789-23790, 24049-24050,
 *   24165-24166, 24425-24426, 24541-24542, 24750-24751, 24866-24867,
 *   24973-24974, 25290-25291, 25397-25398, 25662-25663]
 */
static void b43_phy_ac_cca_pulse(struct b43_wldev *dev)
{
	B43_AC_FN();
	struct b43_phy_ac *phy_ac = dev->phy.ac;

	b43_phy_ac_force_clock(dev, true);
	b43_phy_maskset(dev, B43_PHY_AC_BBCFG,
			(u16)~B43_PHY_AC_BBCFG_RSTCCA,
			B43_PHY_AC_BBCFG_RSTCCA);
	phy_ac->status_mask |= B43_PHY_AC_STATE_CCA_RESET;
	udelay(1);
	b43_phy_maskset(dev, B43_PHY_AC_BBCFG,
			(u16)~B43_PHY_AC_BBCFG_RSTCCA, 0);
	phy_ac->status_mask &= ~B43_PHY_AC_STATE_CCA_RESET;
	b43_phy_ac_force_clock(dev, false);
	udelay(2);
}

/*
 * Reset the CCA (Clear Channel Assessment) state machine; see
 * b43_phy_ac_cca_pulse().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5022-5023, 5146-5147, 11235-11236]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   692-693, 816-817, 6905-6906]
 */
static void
       b43_phy_ac_reset_cca(struct b43_wldev *dev)
{
	b43_phy_ac_cca_pulse(dev);
}

/*
 * Clip detector enable/disable, per core: bit 0x4000 of 0x06d4 + core*0x200
 * on phy rev 1, cleared to enable, set to freeze it during a channel
 * reconfigure.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5018-5020, 11407-11409, 11440-11442, 12190-12192, 14975-14977,
 *   15725-15727, 15751-15753, 16501-16503, 16539-16541, 22900-22902,
 *   22941-22943, 27690-27692, 27704-27706, 30652-30654]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   688-690, 7079-7081, 7128-7130, 7878-7880, 10389-10391, 11139-11141,
 *   11165-11167, 11915-11917, 11953-11955, 18028-18030, 18069-18071,
 *   22902-22904, 22916-22918, 25934-25936]
 */
static void b43_phy_ac_clip_det(struct b43_wldev *dev, bool enable)
{
	B43_AC_FN();
	struct b43_phy_ac *phy_ac = dev->phy.ac;
	unsigned int core;

	/*
	 * Every silicon core, including an antenna-less core 2: the stock
	 * driver freezes the clip bit on all of them, so gate on presence, not
	 * on the active-chain mask.
	 */
	for (core = 0; core < dev->phy.ac->num_cores; core++) {
		u16 bit = (u16)(B43_PHY_AC_STATE_CLIP_C0_DIS << core);

		if (enable) {
			b43_phy_mask(dev, 0x06d4 + core * 0x200, (u16)~0x4000);
			phy_ac->status_mask &= ~bit;
		} else {
			b43_phy_set(dev, 0x06d4 + core * 0x200, 0x4000);
			phy_ac->status_mask |= bit;
		}
	}
}

/*
 * The 15 ops the stock driver emits at the start of every set_channel to
 * quiesce the PHY before reprogramming the radio; the steps are labelled A
 * onwards in the body.
 *
 * Bit 8 of 0x0003 is the band, B43_PHY_AC_BANDCTL_5GHZ. The clip mask here
 * is 0x0010, distinct from the 0x0020 that set_reg_on_reset() uses on the
 * same registers.
 *
 * Over the 104 segments of the d6220 cold and hot and agcombo cold sweeps
 * every write to 0x0140 is one of 0x05f4/0x05f6/0x0df4/0x0df6: bits [10:0]
 * are fixed, and bit 11 is taken from the peek below.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5007-5023]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   677-693]
 */
static void b43_phy_ac_channel_switch_prep(struct b43_wldev *dev)
{
	B43_AC_FN();
	/*
	 * A: gate override and bandctl, after a save of 0x019e: the first MOD
	 * of set_reg_on_reset() puts its bit 0 back (pmap #90).
	 */
	dev->phy.ac->gate_prep_saved =
		b43_phy_read_log(dev, B43_PHY_AC_REG_TBL_WRITE_GATE);
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE,
			(u16)~B43_PHY_AC_RF_SEQ_OVERRIDE_GATE,
			B43_PHY_AC_RF_SEQ_OVERRIDE_GATE);
	b43_phy_maskset(dev, B43_PHY_AC_BANDCTL, (u16)~B43_PHY_AC_BANDCTL_5GHZ,
			b43_current_band(dev->wl) == NL80211_BAND_5GHZ ?
			B43_PHY_AC_BANDCTL_5GHZ : 0);

	/*
	 * B: classifier setup, a peek then a plain write, armed. BW20 is set by
	 * coeff_bank_init() later in this setup, and still holds what the
	 * previous setup or the PHY reset left: 0x0df7 on all 52 cold
	 * attaches, 0x05f7 on the first hot segment. Carrying it over from the
	 * peek matches all of them.
	 */
	{
		/* the three enables only, the rest kept (pmap #90) */
		u16 cur = b43_phy_read_log(dev, B43_PHY_AC_CLASSCTL);
		u16 next = (cur & ~0x0007) | B43_PHY_AC_CLASSCTL_WAITEDEN;

		b43dbg(dev->wl,
		       "phy-ac: channel_switch_prep CLASSCTL 0x%04x -> 0x%04x\n",
		       cur, next);
		b43_phy_write(dev, B43_PHY_AC_CLASSCTL, next);
	}

	/* C: release the ADC hold (MOD 0x02?d val=0 mask=0x0010). */
	b43_phy_ac_adc_hold(dev, false);

	/* D: per-core clip detect disable; clip_det() updates status_mask. */
	b43_phy_ac_clip_det(dev, false);

	/* E: extra reset, meaning not confirmed; always 0 in the captures. */
	b43_phy_write(dev, 0x0339, 0x0000);

	/* F: CCA reset. */
	b43_phy_ac_reset_cca(dev);

	/*
	 * The classifier write set only WAITEDEN in bits [2:0]; mirror it into
	 * status_mask as classifier() would.
	 */
	dev->phy.ac->status_mask = (dev->phy.ac->status_mask & ~B43_PHY_AC_STATE_RX_ANY) |
				   B43_PHY_AC_STATE_RX_WAITED;
}


/*
 * Quiesce the silicon RX cores the board does not wire.
 *
 * PHY reg 0x0b reports the silicon core count (3 on the 4352/4360 die); the
 * board may wire fewer, per the SROM rxchain mask. Save 0x401/0x400, drive
 * the sequencer mode bits for the mask, fire rfseq cmd 0 (trigger 0x01) then
 * cmd 1 (0x02), restore.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   6907-6946]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   2577-2616]
 */
static void b43_phy_ac_rxcore_setstate(struct b43_wldev *dev, u8 coremask)
{
	/* Core 0's RX-gain override, saved across the bracket. */
	u16 rxgain_ovr;
	B43_AC_FN();
	u16 saved_401, saved_400;

	saved_401 = b43_phy_read_log(dev, B43_PHY_AC_RF_SEQ_MODE);
	saved_400 = b43_phy_read_log(dev, B43_PHY_AC_RFCTL1);
	rxgain_ovr = b43_phy_read_log(dev, 0x06d8);

	/*
	 * RX-gain override companion of 0x06d8, bracketing the core-state
	 * change: forced wide open (0xffff) before, set back to what 0x06d8
	 * read after. The capture delays 5848 us after the wide-open write,
	 * rounded up here to 6 ms.
	 */
	b43_phy_write(dev, 0x16d8, 0xffff);
	fsleep(6000);

	b43_phy_maskset(dev, 0x0160, (u16)~0x0007, coremask);
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x0070,
			(u16)(coremask << 4));
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x7000, 0x7000);
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x0007, 0x0000);
	b43_phy_maskset(dev, B43_PHY_AC_RFCTL1, (u16)~0x0001, 0x0001);

	b43_phy_ac_force_rf_sequence(dev, B43_PHY_AC_RF_SEQ_RX2TX);
	b43_phy_ac_force_rf_sequence(dev, B43_PHY_AC_RF_SEQ_TX2RX);

	/*
	 * Restore, in the stock driver's order: MOD ~0x0007, MOD ~0x7000, then
	 * 0x0400. The low field goes back to the coremask, not to the saved
	 * value: the capture reads 0x7777 and writes 0x0003.
	 */
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x0007, coremask);
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x7000,
			saved_401 & 0x7000);
	b43_phy_write(dev, B43_PHY_AC_RFCTL1, saved_400);

	b43_phy_write(dev, 0x16d8, rxgain_ovr);
}

/*
 * FEM control table: table 0x0a, 32 bytes per core at 0x20 * core.
 *
 * The table is chosen per core by femctrl and femctrl_sub (the low three
 * bits of boardflags3), and written with the PHY tables on reset. Nothing
 * rewrites it on a channel or band change: the MacBookAir6,1 capture keeps
 * it through 302 chanspecs on both bands. The tables are the fectrl_<name>
 * .rodata objects of wlD6220.o (7.14.89).
 *
 * Only the pairs a capture shows are here, since a FEM driven with another
 * one's table gets the PA enable or the T/R switch wrong:
 *
 *   femctrl 6, sub 0  femctrl6 on every core: d6220, DSL-3580L, agcombo,
 *                     tg789vac.
 *   femctrl 2, sub 1  fem5516_fc1 on cores 0 and 2, x29c_c1_fc2_sub1 on
 *                     core 1, plus b43_phy_ac_fem2_sub1_setup():
 *                     MacBookAir6,1.
 *   femctrl 1, sub 0  fem5516_fc1 on every core, after bit 8 of 0x040a
 *                     (b43_phy_ac_fem_040a_set()): archer-t5e
 *                     (router-data/archer-t5e/mmiotrace.zip, #7128-#7234).
 *                     The same 6.30.223 as the MacBook's sets that bit
 *                     after its table.
 *   femctrl 3, sub 0  fc3_sub0_c0/c1/c2, plus b43_phy_ac_fem3_sub0_pre(): the
 *                     5 GHz radio of the R7000, the EA6900, the R6400 and
 *                     the RT-AC66U B1.
 *   femctrl 3, sub 3  fc3_sub3_c0/c1/c2, plus b43_phy_ac_fem3_sub3_pre(): the
 *                     2.4 GHz radio of the R7000, the EA6900, the RT-AC66U B1
 *                     and the RT-N18U. No capture has this write; the table
 *                     is a read-back.
 *   femctrl 3, sub 5  fc3_sub5_c0/c1/c2, plus b43_phy_ac_fem3_sub5_setup():
 *                     the 2.4 GHz radio of the Archer C2300 v1. No capture;
 *                     the table and the setup are from wlD6220.o (7.14.89).
 *
 * TODO: femctrl 2 sub 2 (femctrl2_sub2_c0 on core 0, femctrl2_sub2_c12 on
 * cores 1 and 2) needs a capture of a board with it.
 */
#define B43_BFL3_FEMCTRL_SUB	0x00000007

/*
 * What a board writes inside the table-write gate before its FEM table
 * (@pre) and after it (@setup).
 */
struct b43_phy_ac_fem {
	u8 femctrl, sub;
	const u8 *tbl[3];
	void (*pre)(struct b43_wldev *dev);
	void (*setup)(struct b43_wldev *dev);
};

static void b43_phy_ac_fem_040a_set(struct b43_wldev *dev)
{
	b43_phy_set(dev, 0x040a, 0x0100);
}

/*
 * What the MacBookAir6,1 writes between its FEM table and the release of the
 * table-write gate, where the bus shows a value change. It also reads and
 * writes back unchanged 0x0418, 0x040a and the three chipcommon GPIO
 * registers after 0x0414; with no change visible, those are left out
 * (docs/retrace-todo.md, "2.4 GHz").
 */
static void b43_phy_ac_fem2_sub1_setup(struct b43_wldev *dev)
{
	B43_AC_FN();
	b43_phy_ac_fem_040a_set(dev);
	b43_phy_write(dev, 0x0414, 0x0555);
	b43_phy_ac_chipctl_set(dev, 0x00000008);
}

/*
 * Before the table, both femctrl 3 sub-types:
 * - PHY 0x040a bit 8 clear: the R7000 writes 0x0090 just before the table
 *   [capture-ref: router-data/r7000/mmio-cold-5g36-80.zip; record #6704],
 *   and reads back 0x0090 on 2.4 GHz.
 * - PMU regctl 0 bit 2 set: the R7000 reads back 0x00200004 with wl up
 *   (the chip-dependent field [24:20] = 2, set in pmu_regctl_gpio, plus bit
 *   2). The PMU is outside the capture window. Without the bit an EA6900
 *   sends nothing a client can receive on either radio (no beacon is heard,
 *   no client connects); with it both work.
 */
static void b43_phy_ac_fem3_pre(struct b43_wldev *dev)
{
	b43_phy_mask(dev, 0x040a, (u16)~0x0100);
	bcmn_chipco_regctl_maskset(&dev->dev->bdev->bus->drv_cc, 0, ~0x4u, 0x4);
}

/*
 * Sub 0, on every board known the 5 GHz radio, also sets chipcommon
 * chipcontrol bit 4: wl reads chipcontrol and writes 0x00000010 back on
 * every bring-up of the 5 GHz radio of the RT-AC66U B1 and the R7000
 * [capture-ref: router-data/rt-ac66u-b1/mmio-txbf-5g36-80.zip; record #6812]
 * [capture-ref: router-data/r7000/mmio-cold-5g36-80.zip; record #6817].
 * It reads as 0 after a power-on and stays set over a warm reboot: on an
 * RT-AC56U's BCM4352 the port beacons only after wl has run, no client hears
 * it after a power-on, and setting or clearing just this bit turns that on
 * and off.
 */
static void b43_phy_ac_fem3_sub0_pre(struct b43_wldev *dev)
{
	b43_phy_ac_fem3_pre(dev);
	b43_phy_ac_chipctl_set(dev, 0x00000010);
}

/*
 * Sub 3, on every board known the 2.4 GHz radio, clears the bit. From wl
 * up to beaconing (the attach is not traced) wl does not access
 * chipcontrol on the 2.4 GHz radio of the RT-AC66U B1 or of the R7000,
 * while the same capture set of the R7000 has the write on its 5 GHz
 * radio. On the 2.4 GHz radio of the RT-N18U the bit takes at least
 * GPIO 10, the LED pin of its NVRAM (ledbh10), from the chipcommon, and
 * the LED stays dark. The bit outlives a warm reboot, so it is cleared,
 * not only left unset.
 */
static void b43_phy_ac_fem3_sub3_pre(struct b43_wldev *dev)
{
	b43_phy_ac_fem3_pre(dev);
	bcmn_cc_mask32(&dev->dev->bdev->bus->drv_cc, BCMN_CC_CHIPCTL, ~0x10u);
}

/*
 * Sub 5 sets chipcommon chipcontrol bits 4 and 5 after the table:
 * si_corereg(sih, 0, 0x28, 0x00fffffd, 0x30) in
 * wlc_phy_set_tbl_on_reset_acphy() of wlD6220.o (7.14.89).
 */
static void b43_phy_ac_fem3_sub5_setup(struct b43_wldev *dev)
{
	b43_phy_ac_chipctl_set(dev, 0x00000030);
}

static const struct b43_phy_ac_fem b43_phy_ac_fems[] = {
	{ 3, 3, { b43_actab_fem_fc3_sub3_c0, b43_actab_fem_fc3_sub3_c1,
		  b43_actab_fem_fc3_sub3_c2 }, b43_phy_ac_fem3_sub3_pre, NULL },
	{ 3, 0, { b43_actab_fem_fc3_sub0_c0, b43_actab_fem_fc3_sub0_c1,
		  b43_actab_fem_fc3_sub0_c2 }, b43_phy_ac_fem3_sub0_pre, NULL },
	{ 3, 5, { b43_actab_fem_fc3_sub5_c0, b43_actab_fem_fc3_sub5_c1,
		  b43_actab_fem_fc3_sub5_c2 }, b43_phy_ac_fem3_pre,
	  b43_phy_ac_fem3_sub5_setup },
	{ 6, 0, { b43_actab_fem_femctrl6, b43_actab_fem_femctrl6,
		  b43_actab_fem_femctrl6 }, NULL, NULL },
	{ 2, 1, { b43_actab_fem_fem5516_fc1, b43_actab_fem_x29c_c1_fc2_sub1,
		  b43_actab_fem_fem5516_fc1 }, NULL, b43_phy_ac_fem2_sub1_setup },
	{ 1, 0, { b43_actab_fem_fem5516_fc1, b43_actab_fem_fem5516_fc1,
		  b43_actab_fem_fem5516_fc1 }, b43_phy_ac_fem_040a_set, NULL },
};

static const struct b43_phy_ac_fem *b43_phy_ac_fem_lookup(struct b43_wldev *dev)
{
	struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	u8 sub = sprom->boardflags3 & B43_BFL3_FEMCTRL_SUB;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_fems); i++)
		if (b43_phy_ac_fems[i].femctrl == sprom->femctrl &&
		    b43_phy_ac_fems[i].sub == sub)
			return &b43_phy_ac_fems[i];
	return NULL;
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5272-5386]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   942-1056]
 * [capture-ref: router-data/macbookair6-1/wl-firstload-20260926-190438.trace.xz;
 *   #7287-#7426]
 */
static void b43_phy_ac_set_regtbl_on_femctrl(struct b43_wldev *dev)
{
	B43_AC_FN();
	struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	const struct b43_phy_ac_fem *fem = b43_phy_ac_fem_lookup(dev);
	u8 core;
	u16 saved;

	if (!fem) {
		b43warn(dev->wl,
			"AC-PHY: femctrl=%u femctrl_sub=%u not supported: no "
			"FEM control table verified for it, so none is "
			"loaded; another board's table could damage the "
			"front end\n",
			sprom->femctrl, sprom->boardflags3 & B43_BFL3_FEMCTRL_SUB);
		return;
	}

	/* Verified only on phy rev 1. */
	if (dev->phy.rev != 1)
		return;

	saved = b43_phy_ac_tbl_write_lock(dev);

	if (fem->pre)
		fem->pre(dev);

	for (core = 0; core < min_t(u8, dev->phy.ac->num_cores,
				    ARRAY_SIZE(fem->tbl)); core++)
		b43_actab_write_bulk(dev, B43_ACTAB_FEMCTRL, 0x20 * core, 8, 32,
				     fem->tbl[core]);

	if (fem->setup)
		fem->setup(dev);

	/*
	 * Bluetooth coexistence: the MacBookAir6,1, whose boardflags have it,
	 * sets bit 24 of chipcommon chipcontrol here; the routers do not.
	 */
	if (sprom->boardflags_lo & B43_BFL_BTCOEXIST)
		b43_phy_ac_chipctl_set(dev, 0x01000000);

	/*
	 * First TX-to-RX sequencer delay, RFSEQ cell 0x80: wl 7.14 sets it to
	 * 0x78 at the end of its FEM setup when boardflags2 bit 20 (2.4 GHz)
	 * or bit 21 (5 GHz) is set, except on boardtypes 0xa9c6 and 0xaa52.
	 * The RT-AC66U B1 has both bits; the d6220 neither, which keeps the
	 * hardware default there.
	 */
	if (dev->dev->board_type != 0xa9c6 && dev->dev->board_type != 0xaa52 &&
	    (sprom->boardflags2_hi &
	     (b43_current_band(dev->wl) == NL80211_BAND_2GHZ ? 0x0010 : 0x0020))) {
		static const u16 tx2rx_dly0 = 0x0078;

		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x0080, 16, 1, &tx2rx_dly0);
	}

	b43_phy_ac_tbl_write_unlock(dev, saved);
}

/*
 * Analog TX-LPF setup.
 *
 * For each active core and each LPF stage selected by @stages (bit i =>
 * stage i, up to 9), read-modify-write the {lo,hi} table-7 pair holding the
 * 25-bit TX-LPF word: lo at {0x142,0x152,0x162} + stage, hi at
 * {0x362,0x372,0x382} + stage. A sub-field is rewritten only when its
 * argument is >= 0. @only_core restricts the work to one core, 0xffffffff
 * for all.
 *
 * The RMW keeps the per-stage base the table init loaded and rewrites the
 * cap field (f9/f17), which comes from rccal and is a per-unit measurement.
 * Bases, formula and verification: docs/txlpf-formula.md.
 *
 * Two passes per channel setup: every stage through set_analog_tx_lpf(),
 * then stage 8 alone with the width's bandwidth fields in channel_setup().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5390-5857, 7270-7321]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   1060-1527, 2940-2991]
 */
static void b43_phy_ac_set_analog_tx_lpf_locked(struct b43_wldev *dev,
						u16 stages,
						int f0, int f6, int f3,
						int f9, int f17,
						u32 only_core)
{
	B43_AC_FN();
	static const u16 lo_off[3] = { 0x142, 0x152, 0x162 };
	static const u16 hi_off[3] = { 0x362, 0x372, 0x382 };
	u8 core, num_cores = dev->phy.ac->num_cores;

	for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
		u16 off_lo, off_hi;
		unsigned int stage;

		if (only_core != 0xffffffff && core != only_core)
			continue;

		off_lo = lo_off[core];
		off_hi = hi_off[core];

		for (stage = 0; stage < 9; stage++, off_lo++, off_hi++) {
			u16 lo, hi;
			u32 v;

			if (!(stages & BIT(stage)))
				continue;

			b43_actab_read_bulk(dev, B43_ACTAB_RFSEQ, off_lo, 16, 1, &lo);
			b43_actab_read_bulk(dev, B43_ACTAB_RFSEQ, off_hi, 16, 1, &hi);
			v = ((u32)hi << 16) | lo;

			if (f0  >= 0) v = (u32)f0 | (v & 0x1fffff8);
			if (f3  >= 0) v = (v & 0x1ffffc7) | ((u32)f3 << 3);
			if (f6  >= 0) v = (v & 0x1fffe3f) | ((u32)f6 << 6);
			if (f9  >= 0) v = (v & 0x1fe01ff) | ((u32)f9 << 9);
			if (f17 >= 0) v = (v & 0x1ffff)   | ((u32)f17 << 17);

			lo = (u16)v;
			hi = (u16)(v >> 16) & 0x1ff;

			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, off_lo, 16, 1, &lo);
			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, off_hi, 16, 1, &hi);
		}
	}
}

static void b43_phy_ac_set_analog_tx_lpf(struct b43_wldev *dev, u16 stages,
					 int f0, int f6, int f3, int f9,
					 int f17, u32 only_core)
{
	u16 saved = b43_phy_ac_tbl_write_lock(dev);

	b43_phy_ac_set_analog_tx_lpf_locked(dev, stages, f0, f6, f3, f9, f17,
					    only_core);

	b43_phy_ac_tbl_write_unlock(dev, saved);
}

/*
 * Wait for the RF sequencer to clear @busy in 0x0403: the bit of the command
 * kicked in 0x0402, bit 0 for the sample play. One read, then 10 us and
 * another while busy, for up to @turns times 10 us.
 */
static bool b43_phy_ac_rfseq_wait_done(struct b43_wldev *dev, u16 busy,
				       unsigned int turns)
{
	u16 stat;

	return !read_poll_timeout_atomic(b43_phy_read_log, stat, !(stat & busy),
					 10, 10 * turns, false,
					 dev, B43_PHY_AC_RF_SEQ_STATUS);
}

static void b43_phy_ac_chan_tables(struct b43_wldev *dev);

static void b43_phy_ac_rx_evm_shaping_override(struct b43_wldev *dev);

/*
 * The width the PHY and the MAC run at. 20 MHz with HT and without it are
 * one configuration to both; mac80211 tells them apart for what the BSS
 * announces. The PHY code takes its width from here, so it never sees
 * NL80211_CHAN_WIDTH_20_NOHT.
 */
static enum nl80211_chan_width
b43_phy_ac_width(const struct cfg80211_chan_def *chandef)
{
	return chandef->width == NL80211_CHAN_WIDTH_20_NOHT ?
	       NL80211_CHAN_WIDTH_20 : chandef->width;
}

/*
 * The chanspec of a configuration, in the layout of B43_PHY_AC_CHANSPEC_*.
 *
 * The centre is the primary at 20 MHz and center_freq1 otherwise; the
 * sideband is the primary's distance from the lowest channel of the block,
 * in steps of four channels.
 */
static u16 b43_phy_ac_chanspec(const struct cfg80211_chan_def *chandef)
{
	const struct ieee80211_channel *chan = chandef->chan;
	int prim = chan->hw_value;
	int centre = prim;
	int half = 0;
	u16 spec;

	switch (chandef->width) {
	case NL80211_CHAN_WIDTH_80:
		spec = B43_PHY_AC_CHANSPEC_BW80;
		half = 6;
		break;
	case NL80211_CHAN_WIDTH_40:
		spec = B43_PHY_AC_CHANSPEC_BW40;
		half = 2;
		break;
	default:
		spec = B43_PHY_AC_CHANSPEC_BW20;
		break;
	}
	if (half)
		centre += ((int)chandef->center_freq1 - (int)chan->center_freq) / 5;

	spec |= centre;
	spec |= FIELD_PREP(B43_PHY_AC_CHANSPEC_SB_MASK,
			   (prim - (centre - half)) / 4);
	if (chan->band == NL80211_BAND_5GHZ)
		spec |= B43_PHY_AC_CHANSPEC_BAND_5G;
	return spec;
}

/*
 * The MAC's operating width, @bw the chanspec's width field
 * (B43_PHY_AC_CHANSPEC_BW*).
 * At the bus the stock driver reads MACCONTROL, clears PHY0 (0x3e6), sets
 * the PHY bandwidth clock of the core's IOCTL and reads MACCONTROL again.
 */
static void b43_mac_bw_set(struct b43_wldev *dev, u32 bw)
{
	u32 clk = bw == B43_PHY_AC_CHANSPEC_BW80 ? B43_BCMA_IOCTL_PHY_BW_80MHZ :
		  bw == B43_PHY_AC_CHANSPEC_BW40 ? B43_BCMA_IOCTL_PHY_BW_40MHZ :
						   B43_BCMA_IOCTL_PHY_BW_20MHZ;

	b43_read32(dev, B43_MMIO_MACCTL);
	b43_write16(dev, B43_MMIO_PHY0, 0);
	b43_phy_bw_clk_set(dev, clk);
	b43_read32(dev, B43_MMIO_MACCTL);
}

/*
 * Write the chanspec the ucode reads out of shared memory.
 *
 * On the AC-PHY the core leaves B43_SHM_SH_CHAN to the PHY, which writes it
 * at the head of the RF bring-up and, when it changes, at the head of a
 * channel switch, as the stock driver does.
 *
 * The values come from phy.chandef: at the head of the RF bring-up no
 * channel setup has run yet, so the cal_* fields are stale or zero.
 * b43_phy_init() points phy.chandef at the hardware config before
 * switch_analog() and b43_software_rfkill() (which calls this), and
 * b43_op_config() repoints it on every channel change.
 *
 * Right after the chanspec the stock driver tells the MAC the width when it
 * changed (MAC.BW in the wl-diag captures); b43_mac_bw_set() does the same.
 */
void b43_phy_ac_write_chanspec(struct b43_wldev *dev)
{
	const struct cfg80211_chan_def *chandef = dev->phy.chandef;
	struct b43_phy_ac *ac = dev->phy.ac;
	u16 spec = b43_phy_ac_chanspec(chandef);
	u16 old = ac->chanspec;

	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_CHAN, spec);
	ac->chanspec = spec;

	if ((spec ^ old) & B43_PHY_AC_CHANSPEC_BW_MASK)
		b43_mac_bw_set(dev, spec & B43_PHY_AC_CHANSPEC_BW_MASK);
}

static void b43_phy_ac_chanspec_tail(struct b43_wldev *dev);

/*
 * The block that follows rfseq_tbl_init: quiesce the unwired RX cores, lock
 * the table-write gate and write 0x01ec, whose meaning is not known: the
 * stock driver writes 0x9c40 on 5 GHz and 0x0002 on 2.4 GHz. Returns the
 * lock's saved value; the caller unlocks.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   6905-6950]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   2575-2620]
 */
static u16 b43_phy_ac_post_rfseq_misc_setup(struct b43_wldev *dev)
{
	B43_AC_FN();
	u16 gate;

	/* Diagnostic peek. */
	b43_phy_read_log(dev, 0x000b);

	/*
	 * num_cores is 0x000b & 0x07, 3 on both the 4352 and the 4360; the
	 * coremask comes from the SROM rxchain. Only when they disagree: the
	 * agcombo (rxchain 7) has no write of 0x16d8 at all, the d6220 (rxchain
	 * 3) has the sequence.
	 */
	if (hweight8(dev->phy.ac->coremask) != dev->phy.ac->num_cores)
		b43_phy_ac_rxcore_setstate(dev, dev->phy.ac->coremask);

	gate = b43_phy_ac_tbl_write_lock(dev);
	b43_phy_write(dev, 0x01ec,
		      b43_current_band(dev->wl) == NL80211_BAND_2GHZ ?
		      0x0002 : 0x9c40);
	return gate;
}

/*
 * Per-core radio setup, step 1, the same on the d6220 and the agcombo:
 *   1. once, program 0x0548-0x054c and clear bit 0 of 0x040b;
 *   2. per core, seven masksets: 0x001a three times, the shared 0x054b/c,
 *      then 0x0017, 0x001f and 0x0170, at a +0x200 stride.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7090-7157]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   2760-2827]
 */
static void b43_phy_ac_radio_percore_setup_1(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int core;
	unsigned int num_cores = dev->phy.ac->num_cores;

	b43_radio_maskset(dev, 0x0548, (u16)~0x0001, 0x0001);
	b43_radio_write(dev, 0x0549, 0x0000);
	b43_radio_write(dev, 0x054a, 0x0000);
	b43_radio_write(dev, 0x054b, 0x0000);
	b43_radio_write(dev, 0x054c, 0x0000);
	b43_radio_maskset(dev, 0x040b, (u16)~0x0001, 0x0000);

	for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
		u16 stride = (u16)(core * 0x200);
		/*
		 * 0x054b and 0x054c hold one byte per core: core 0 is 0x054b
		 * high, core 1 0x054b low, core 2 0x054c high (seen on the 3x3
		 * agcombo).
		 */
		u16 sh_reg  = (u16)(0x054b + core / 2);
		u16 sh_mask = (core & 1) ? 0x00ff : 0xff00;
		u16 sh_val  = (core & 1) ? 0x0001 : 0x0100;

		b43_radio_maskset(dev, 0x001a + stride,
				  (u16)~0x00f0, 0x0010);
		b43_radio_maskset(dev, 0x001a + stride,
				  (u16)~0x0004, 0x0004);
		b43_radio_maskset(dev, sh_reg, (u16)~sh_mask, sh_val);
		b43_radio_maskset(dev, 0x001a + stride,
				  (u16)~0x0300, 0x0000);
		b43_radio_maskset(dev, 0x0017 + stride,
				  (u16)~0x0002, 0x0000);
		b43_radio_maskset(dev, 0x001f + stride,
				  (u16)~0x0004, 0x0000);
		b43_radio_maskset(dev, 0x0170 + stride,
				  (u16)~0x0100, 0x0100);
	}
}

/*
 * Coefficient bank init, 48 ops. It is the same across channels within
 * 5 GHz at a given width (d6220 ch36/ch44) and across chips (agcombo and
 * d6220 ch36), and differs per width: one LUT per width, each constant over
 * every cold segment of that width. 2 GHz has none: no capture, and
 * switch_channel does not reach this on that band.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7220-7269]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   2890-2939]
 */
static void b43_phy_ac_coeff_bank_init(struct b43_wldev *dev)
{
	B43_AC_FN();
	const enum b43_ppr_bw bw = b43_ppr_bw(dev->wl->hw->conf.chandef.width);
	static const u16 lut_bw20[21] = {
		/* 0x0180 */ 0x0015,  /* mask=0x001f, the rest 0x07ff */
		/* 0x0181 */ 0x0146,
		/* 0x0182 */ 0x0088,
		/* 0x0183 */ 0x0146,
		/* 0x0184 */ 0x076e,
		/* 0x0185 */ 0x01a8,
		/* 0x0186 */ 0x00a3,
		/* 0x0187 */ 0x00f4,
		/* 0x0188 */ 0x00a3,
		/* 0x0189 */ 0x0684,
		/* 0x018a */ 0x00ad,
		/* 0x018b */ 0x00e5,
		/* 0x018c */ 0x0068,
		/* 0x018d */ 0x00e5,
		/* 0x018e */ 0x06be,
		/* 0x018f */ 0x019e,
		/* 0x0190 */ 0x0073,
		/* 0x0191 */ 0x00b2,
		/* 0x0192 */ 0x0073,
		/* 0x0193 */ 0x05fe,
		/* 0x0194 */ 0x00cc,
	};
	static const u16 lut_bw40[21] = {
		0x000b, 0x0181, 0x005a, 0x0181, 0x0793, 0x01b7, 0x00c1,
		0x0102, 0x00c1, 0x06c0, 0x00a9, 0x0162, 0x0042, 0x0162,
		0x075c, 0x01b3, 0x00b1, 0x00ed, 0x00b1, 0x0692, 0x00af,
	};
	static const u16 lut_bw80[21] = {
		0x0005, 0x017a, 0x009e, 0x017a, 0x07ca, 0x01b2, 0x00bd,
		0x0114, 0x00bd, 0x06d6, 0x00a2, 0x016c, 0x006f, 0x016c,
		0x0793, 0x01b2, 0x00b6, 0x00ff, 0x00b6, 0x06b4, 0x00a8,
	};
	const u16 *lut = (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_80)
		? lut_bw80
		: (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_40) ? lut_bw40
								    : lut_bw20;
	unsigned int i;
	unsigned int core;
	unsigned int num_cores = dev->phy.ac->num_cores;

	/*
	 * Called from channel_setup(): channel_switch_prep() has frozen RX
	 * (RX_WAITED plus CLIP_ALL_DIS) and the MAC is still enabled.
	 */
	B43_PHY_AC_REQUIRE_HELD(dev, 0);

	/*
	 * 1. Bandwidth selector: the field in 0x0076 is the width index (1 at
	 * 20 MHz, 2 at 40, 3 at 80), and CLASSCTL_BW20 and bit 4 of 0x0164
	 * are set at 20 MHz and clear on a bonded channel. All 26 cold segments
	 * agree.
	 */
	{
		u16 idx = (u16)(b43_ppr_bw(dev->phy.ac->cal_width) + 1);
		u16 narrow = (idx == 1) ? ~0 : 0;

		b43_phy_maskset(dev, 0x0076, (u16)~0x0007, idx);
		b43_phy_maskset(dev, B43_PHY_AC_CLASSCTL,
				(u16)~B43_PHY_AC_CLASSCTL_BW20,
				B43_PHY_AC_CLASSCTL_BW20 & narrow);
		b43_phy_maskset(dev, 0x0164, (u16)~0x0010, 0x0010 & narrow);
	}

	/* 2. LUT 0x0180-0x0194: mask 0x001f on 0x0180, 0x07ff on the rest. */
	b43_phy_maskset(dev, 0x0180, (u16)~0x001f, lut[0]);
	for (i = 1; i < 21; i++)
		b43_phy_maskset(dev, (u16)(0x0180 + i),
				(u16)~0x07ff, lut[i]);

	/*
	 * 3. Extra register setup. Three depend on the bandwidth (D6220 sweep,
	 * 26 configurations over 52 segments):
	 *
	 *              20 MHz   40 MHz   80 MHz
	 *   0x0250        25       50       50
	 *   0x0262       200      400      400
	 *   0x0263        25       50       50
	 *
	 * They saturate at 40 MHz. The DSL captures show a pure doubling to
	 * 25/50/100 instead: the structure carries across boards, the values
	 * are the d6220's.
	 *
	 * 0x0261 follows the same pattern, 0x14 at 20 MHz and 0x28 from 40 on;
	 * 0x01b5 is 0x8b at 40 MHz and 0x97 at 20 and 80. 0x025b is written
	 * only by the DSL.
	 */
	b43_phy_maskset(dev, 0x01b5, (u16)~0x00ff,
			bw == B43_PPR_BW_40 ? 0x008b : 0x0097);
	/*
	 * On 2.4 GHz wl 7.14 keeps the 20 MHz values at 40 MHz (RT-AC66U B1,
	 * ch6/20 and ch6/40); the doubling is a 5 GHz one.
	 */
	{
		bool wide = bw != B43_PPR_BW_20 &&
			    b43_current_band(dev->wl) != NL80211_BAND_2GHZ;

		b43_phy_maskset(dev, 0x0250, (u16)~0x00ff, wide ? 50 : 25);
		b43_phy_maskset(dev, 0x0261, (u16)~0x0fff,
				wide ? 0x0028 : 0x0014);
		b43_phy_maskset(dev, 0x0262, (u16)~0x0fff, wide ? 400 : 200);
		b43_phy_maskset(dev, 0x0263, (u16)~0x0fff, wide ? 50 : 25);
	}
	/*
	 * These two drop at 80 MHz only: 0x13 at 20 and 40 MHz, 0x09 at 80, in
	 * the low byte of 0x0312 and the high byte of 0x0313.
	 */
	b43_phy_maskset(dev, 0x0312, (u16)~0x00ff,
			bw == B43_PPR_BW_80 ? 0x0009 : 0x0013);
	b43_phy_maskset(dev, 0x0313, (u16)~0xff00,
			bw == B43_PPR_BW_80 ? 0x0900 : 0x1300);

	/*
	 * The 0x034d-0x0353 ladder (13 bits each) with 0x028d and 0x04d7/0x04db.
	 * Unwritten they keep the power-on set (lo), or what wl left before a
	 * warm reboot. Under wl 7.14 they read back lo at
	 * 5 GHz 20 and 80 MHz and hi at 5 GHz 40 MHz (RT-AC66U B1). On 2.4 GHz
	 * they read back lo at ch1/20 and hi at ch6/20, ch11/20 and ch6/40, so
	 * band and width do not decide the set there. No write of them by wl
	 * is in any capture (the cold 2g6/20, 2g6/40 and 5g36/80 traces of the
	 * RT-AC66U B1 and the R7000), so what sets them is not known. On that
	 * board b43 needs hi at 5 GHz 80 MHz: with lo the AP's 80 MHz downlink
	 * drops to 3-30 Mbit/s or stops, with hi it carries 153-160 Mbit/s.
	 * Elsewhere lo.
	 */
	{
		static const u16 lo[7] = { 0x012c, 0x0145, 0x015e, 0x0177,
					   0x0320, 0x0384, 0x03b6 };
		static const u16 hi[7] = { 0x001e, 0x0055, 0x0080, 0x00aa,
					   0x02bc, 0x0320, 0x0384 };
		bool use_hi = bw == B43_PPR_BW_80 &&
			      b43_current_band(dev->wl) == NL80211_BAND_5GHZ;
		const u16 *ladder = use_hi ? hi : lo;
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(lo); i++)
			b43_phy_maskset(dev, 0x034d + i, (u16)~0x1fff, ladder[i]);
		b43_phy_write(dev, 0x028d, use_hi ? 0x090d : 0x0d11);
		b43_phy_write(dev, 0x04d7, use_hi ? 0x2055 : 0x206a);
		b43_phy_write(dev, 0x04db, use_hi ? 0x2055 : 0x206a);
	}

	/* 4. Per-core LUT 0x06ed/0x06ef, every silicon core. */
	for (core = 0; core < num_cores; core++) {
		u16 stride = (u16)(core * 0x200);

		/* 0x0a at 20 MHz, 0x14 from 40 on. */
		b43_phy_maskset(dev, 0x06ed + stride,
				(u16)~0x00ff,
				bw == B43_PPR_BW_20 ? 0x000a : 0x0014);
		/*
		 * In the D6220 sweep 0x06ef[7:0] takes two values per
		 * bandwidth, so there are two writes:
		 *
		 *              20 MHz   40 MHz   80 MHz
		 *   this one     0x17     0x2a     0x54     (23 / 42 / 84)
		 *   step 6       0x0f     0x1e     0x3c     (15 / 30 / 60)
		 *
		 * Only the second doubles.
		 */
		b43_phy_maskset(dev, 0x06ef + stride, (u16)~0x00ff,
				bw == B43_PPR_BW_20 ? 0x0017 :
				bw == B43_PPR_BW_40 ? 0x002a : 0x0054);
		/* The high byte: 0x0e, 0x16, 0x2c. */
		b43_phy_maskset(dev, 0x06ef + stride, (u16)~0xff00,
				bw == B43_PPR_BW_20 ? 0x0e00 :
				bw == B43_PPR_BW_40 ? 0x1600 : 0x2c00);
	}

	/* 5. Per-core 0x06ef[7:0], second write: 15 / 30 / 60. */
	for (core = 0; core < num_cores; core++) {
		u16 stride = (u16)(core * 0x200);

		b43_phy_maskset(dev, 0x06ef + stride, (u16)~0x00ff,
				(u16)(15 << bw));
	}
}

/*
 * Power-detector setup: 14 one-shot writes. @full selects the long variant,
 * which includes 0x0358-0x035a.
 *
 * Not per-core: no capture shows 0x0750/0x0950/0x0b50. The values are
 * transcribed. The watchdog's peek, b43_phy_ac_wd_peek(), rewrites 0x0554
 * and 0x0555.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   1202-1214, 5253-5268]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   568-580, 923-938]
 */
static void b43_phy_ac_set_pdet_on_reset(struct b43_wldev *dev, bool full)
{
	B43_AC_FN();
	/*
	 * The stock driver sets 0x0ffd on the value read (it keeps bits 15:12
	 * and 1), at both call sites (op_init and set_channel): pmap XOR runs
	 * on wl 7.14.164.18 (#90).
	 */
	b43_phy_set(dev, 0x0550, 0x0ffd);
	b43_phy_maskset(dev, 0x0551, (u16)~0x000f, 0x000f);
	b43_phy_maskset(dev, 0x0551, (u16)~0x00f0, 0x00f0);
	b43_phy_write(dev, 0x0552, 0x0001);
	b43_phy_write(dev, 0x0553, 0x0001);
	b43_phy_write(dev, 0x0554, 0x03e8);
	b43_phy_write(dev, 0x0555, 0x03e8);
	b43_phy_write(dev, 0x0556, 0x01f4);
	b43_phy_write(dev, 0x0557, 0x01f4);
	b43_phy_write(dev, 0x0558, 0xb8d8);
	b43_phy_write(dev, 0x0559, 0x0005);
	if (!full)
		return;
	b43_phy_write(dev, 0x0358, 0xc07f);
	b43_phy_write(dev, 0x0359, 0x0064);
	b43_phy_write(dev, 0x035a, 0x0064);
}

/*
 * The low word of the RX-LPF cell in table 7, by operating width (20, 40,
 * 80 MHz) and core.
 */
static const u16 b43_phy_ac_rxlpf_lo_cell[3][3] = {
	{ 0x140, 0x150, 0x160 },
	{ 0x141, 0x151, 0x161 },
	{ 0x441, 0x443, 0x445 },
};

/*
 * Analog reset-time sub-setups, run under the caller's table-write lock:
 * FEM control, TX-LPF, TX AFE dacbuf cap, RX-LPF, in the stock driver's
 * order. Verified on phy rev 1 only.
 *
 * The LPF and dacbuf caps are those b43_radio_2069_rccal() measured, from
 * op_software_rfkill, before the first channel setup that reaches here.
 *
 * The per-core loops use the active-core mask (SROM rxchain), which on the
 * sampled boards equals the PHY TX/RX core mask; a board with
 * phytxchain != rxchain needs this revisited.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5253-6264]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   923-1934]
 */
static void b43_phy_ac_analog_on_reset(struct b43_wldev *dev, u16 *saved_outer_out)
{
	B43_AC_FN();
	struct b43_phy_ac *aphy = dev->phy.ac;
	u8 core, num_cores = dev->phy.ac->num_cores;
	u16 saved;

	b43_phy_ac_set_pdet_on_reset(dev, true);

	/*
	 * Outer table-write gate: taken here, released by the caller after
	 * rfseq_tbl_init(), with no intermediate unlock in the stock sequence.
	 * The nested sub-locks emit idempotent masksets, as in the capture.
	 */
	*saved_outer_out = b43_phy_ac_tbl_write_lock(dev);

	b43_phy_ac_set_regtbl_on_femctrl(dev);

	/*
	 * TX-LPF stage entries in table 7, right after the idempotent close of
	 * set_regtbl_on_femctrl().
	 */
	b43_phy_ac_set_analog_tx_lpf(dev, 0x1ff, -1, -1, -1,
				     aphy->lpf_cap0, aphy->lpf_cap1, 0xffffffff);


	/*
	 * TX AFE dacbuf cap: dacbuf_cap into the 6-bit cap field (bits 0..5 or
	 * 6..11 by stage) of all 9 stages on every active core, keeping the
	 * base the cell carries (0x0b20 for stages 0-7, 0x0020 for stage 8).
	 * dacbuf_cap is (RCCAL_G & 0x03e0) >> 5: DSL RCCAL_G=0x0186 gives
	 * 0x0b2c, agcombo 0x1a8 gives 0x0b2d, the d6220 writes 0x0b2e.
	 */
	{
		static const u16 base[3]  = { 0x3f0, 0x60, 0xd0 };
		static const u8  add[9]   = { 0xb, 0xb, 0xc, 0xc, 0xe, 0xe, 0xf, 0xf, 0xa };
		static const u8  shift[9] = { 0, 6, 0, 6, 0, 6, 0, 6, 0 };
		unsigned int stage;

		saved = b43_phy_ac_tbl_write_lock(dev);
		for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
			for (stage = 0; stage < 9; stage++) {
				u16 off = base[core] + add[stage];
				u16 cur, out, field;

				b43_actab_read_bulk(dev, B43_ACTAB_RFSEQ, off, 16, 1, &cur);
				field = ((cur >> shift[stage]) & 0x20) | aphy->dacbuf_cap;
				if (shift[stage] == 0)
					out = field | (cur & 0xfc0);
				else
					out = (u16)(field << 6) | (cur & 0x3f);

				b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, off, 16, 1, &out);
			}
		}
		b43_phy_ac_tbl_write_unlock(dev, saved);
	}

	/*
	 * RX-LPF: the table-7 {lo,hi} cells carry a per-row base (lo bits 0-5 =
	 * 0x00/0x09/0x12, hi 0) that the RMW keeps, rewriting the cap fields f6
	 * (bits 6..13) and f17 (bits 17..): f17 = lpf_cap1, f6 = (lpf_cap0 *
	 * rx_k[row]) >> 8 with rx_k = {221, 215, 215}. Verified on the d6220
	 * (0xa8 -> 0x91/0x8d/0x8d) and the agcombo (0xae -> 0x96/0x92/0x92);
	 * the DSL's wl 6.30 does not scale (rx_k = 256).
	 *
	 * The rows are the three operating widths;
	 * b43_phy_ac_rxgain_set() reads back the current width's.
	 *
	 * TODO: the coefficients are fitted on two cap samples (221/222 and
	 * 215/216 both match); a third lpf_cap0 would pin them.
	 */
	{
		const u16 (*lo_off)[3] = b43_phy_ac_rxlpf_lo_cell;
		static const u16 hi_off[3][3] = {
			{ 0x360, 0x370, 0x380 },
			{ 0x361, 0x371, 0x381 },
			{ 0x440, 0x442, 0x444 },
		};
		static const u16 rx_k[3] = { 221, 215, 215 };
		unsigned int stage;

		for (stage = 0; stage < 3; stage++) {
			saved = b43_phy_ac_tbl_write_lock(dev);
			for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
				u16 off_lo, off_hi;
				u16 lo, hi;
				u32 v;


				off_lo = lo_off[stage][core];
				off_hi = hi_off[stage][core];

				b43_actab_read_bulk(dev, B43_ACTAB_RFSEQ, off_lo, 16, 1, &lo);
				b43_actab_read_bulk(dev, B43_ACTAB_RFSEQ, off_hi, 16, 1, &hi);
				v = ((u32)hi << 16) | lo;
				v = (v & 0x1ffc03f) |
				    ((u32)(((u32)aphy->lpf_cap0 * rx_k[stage]) >> 8) << 6);
				v = (v & 0x1ffff)   | ((u32)aphy->lpf_cap1 << 17);
				lo = (u16)v;
				hi = (u16)(v >> 16) & 0x1ff;

				b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, off_lo, 16, 1, &lo);
				b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, off_hi, 16, 1, &hi);
			}
			b43_phy_ac_tbl_write_unlock(dev, saved);
		}
	}
}

/*
 * RF sequencer command tables (table 7) and the spexp TXV (table 0x10):
 * the table-load half of the reset-time setup, under the outer gate
 * analog_on_reset() took. The boardflags2-gated write of cell 0x80 is in
 * b43_phy_ac_set_regtbl_on_femctrl(), where wl 7.14 has it.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   6265-6903]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   1935-2573]
 */
static void b43_phy_ac_rfseq_tbl_init(struct b43_wldev *dev)
{
	B43_AC_FN();
	static const u16 spexp_pad = 0x0020;
	static const u16 spexp_off[] = { 0x3c6, 0x3c7, 0x3d6, 0x3d7, 0x3e6, 0x3e7 };
	size_t i;

	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x020, 16, 16, b43_actab_rfseq_reset2rx_cmd);
	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x090, 16, 16, b43_actab_rfseq_reset2rx_dly);
	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x121, 16,  2, b43_actab_rfseq_updl_lpf_hpc);
	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x131, 16,  2, b43_actab_rfseq_updl_lpf_hpc);
	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x124, 16,  2, b43_actab_rfseq_updl_tia_hpc);
	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x137, 16,  2, b43_actab_rfseq_updl_tia_hpc);
	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x000, 16, 16, b43_actab_rfseq_rx2tx_cmd);
	b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x010, 16, 16, b43_actab_rfseq_tx2rx_cmd);

	for (i = 0; i < ARRAY_SIZE(spexp_off); i++)
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, spexp_off[i], 16, 1, &spexp_pad);

	b43_actab_write_bulk(dev, 0x10, 0x4c4, 32, 243, b43_actab_txv_for_spexp);
}

/*
 * Reset-time PHY register block (phy rev 1, the only verified rev). The
 * backplane MAC-PHY clock enable is b43_mac_phy_clock_set(); the CCA reset
 * mid-sequence is b43_phy_ac_reset_cca().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5128-5158]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   798-828]
 */
static void b43_phy_ac_set_reg_on_reset(struct b43_wldev *dev)
{
	B43_AC_FN();
	u8 c, num_cores = dev->phy.ac->num_cores;

	/*
	 * The RF-seq override gate back to what channel_switch_prep() found
	 * (clear in the captures) before the reset block: pmap #90.
	 */
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE,
			(u16)~B43_PHY_AC_RF_SEQ_OVERRIDE_GATE,
			dev->phy.ac->gate_prep_saved &
			B43_PHY_AC_RF_SEQ_OVERRIDE_GATE);
	b43_phy_set(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, 0x01c0);
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE,
			(u16)~0x0200, 0x0200);
	if (dev->phy.rev == 1)
		b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x003c, 0x0010);
	b43_phy_write(dev, 0x01f2, 0x00c8);
	if (dev->phy.rev == 1)
		b43_phy_write(dev, 0x0026, 0x0092);
	b43_phy_write(dev, 0x0025, 0x0030);

	b43_phy_maskset(dev, 0x040f, (u16)~0x0200, 0);

	/*
	 * Clip mask: all the bit-5 clears first, then all the low-byte 0x55
	 * writes, in the stock driver's order.
	 */
	b43_phy_maskset(dev, 0x02f1, (u16)~0x0020, 0);
	b43_phy_maskset(dev, 0x02ed, (u16)~0x0020, 0);
	b43_phy_maskset(dev, 0x02f9, (u16)~0x0020, 0);
	b43_phy_maskset(dev, 0x02f5, (u16)~0x0020, 0);
	b43_phy_maskset(dev, 0x02ef, (u16)~0x00ff, 0x0055);
	b43_phy_maskset(dev, 0x02eb, (u16)~0x00ff, 0x0055);
	b43_phy_maskset(dev, 0x02f7, (u16)~0x00ff, 0x0055);
	b43_phy_maskset(dev, 0x02f3, (u16)~0x00ff, 0x0055);

	b43_phy_write(dev, B43_PHY_AC_RFCTL1, 0x0000);
	if (dev->phy.rev == 1)
		b43_phy_maskset(dev, 0x01ca, (u16)~0x1000, 0);

	b43_phy_ac_reset_cca(dev);

	b43_phy_maskset(dev, 0x0072, (u16)~0x0004, 0x0004);
	b43_phy_maskset(dev, 0x01b0, (u16)~0x0020, 0);
	b43_phy_maskset(dev, 0x01b1, (u16)~0x1000, 0x1000);
	b43_phy_maskset(dev, 0x01b6, (u16)~0x8000, 0);

	for (c = 0; c < num_cores; c++) {
		b43_phy_maskset(dev, 0x0690 + c * 0x0200, (u16)~0x0200, 0x0200);
		b43_phy_maskset(dev, 0x0690 + c * 0x0200, (u16)~0x0400, 0x0400);
	}

	b43_phy_write(dev, 0x01e6, 0x0030);
}

/*
 * AvVmid: gain and mid-point voltage of each chain's power-detector input,
 * one pair per chain and band, written into RFSEQ 0x03cd + 0x10 * core as
 * (Vmid << 3) | Av.
 *
 * The board may give it in NVRAM as AvVmid_c0..2 (Av,Vmid for 2g, 5gl,
 * 5gml, 5gmu, 5gh), which the stock driver uses only when boardflags3 has
 * BFL3_AvVim ("load AvVim from nvram"). Otherwise the pair is the default
 * set indexed by pdgain2g on 2.4 GHz and pdgain5g on 5 GHz. All four boards
 * here have boardflags3=0 and no AvVmid in NVRAM.
 *
 * The default sets are the stock driver's avvmid_set[] (wlD6220.o, 7.14.89,
 * 720 bytes of .rodata): 24 sets, five bands each, the three chains' Av
 * then their Vmid. Set 10 is what the d6220, the DSL-3580L and the agcombo
 * write (pdgain5g=10), set 19 what the tg789vac writes (pdgain5g=19) on all
 * 43 cold segments. Band 0 is 2.4 GHz, bands 1-4 follow
 * b43_phy_ac_pa5g_group().
 *
 * The R7000 (pdgain2g=14, pdgain5g=4) writes set 14 band 0 on 2.4 GHz,
 * (134 << 3) | 1 = 0x0431 for all three chains, and set 4 on 5 GHz.
 * [capture-ref: router-data/r7000/mmio-cold-2g6.zip; records
 *   #12325-#12341]
 * [capture-ref: router-data/r7000/mmio-cold-5g36-80.zip; records
 *   #9108-#9124]
 */
#define B43_BFL3_AVVIM	0x40000000

static const u8 b43_phy_ac_avvmid_set[24][5][2][3] = {
	/*  0 */ {
		{ { 2, 1, 2 }, { 107, 150, 110 } },
		{ { 2, 2, 1 }, { 157, 153, 160 } },
		{ { 2, 2, 1 }, { 157, 153, 161 } },
		{ { 2, 2, 0 }, { 157, 153, 186 } },
		{ { 2, 2, 0 }, { 157, 153, 187 } },
	},
	/*  1 */ {
		{ { 1, 0, 1 }, { 159, 174, 161 } },
		{ { 1, 0, 1 }, { 160, 185, 156 } },
		{ { 1, 0, 1 }, { 163, 185, 162 } },
		{ { 1, 0, 1 }, { 169, 187, 167 } },
		{ { 1, 0, 1 }, { 152, 188, 160 } },
	},
	/*  2 */ {
		{ { 1, 1, 1 }, { 159, 166, 166 } },
		{ { 2, 2, 4 }, { 140, 151, 100 } },
		{ { 2, 2, 3 }, { 143, 153, 116 } },
		{ { 2, 2, 2 }, { 143, 153, 140 } },
		{ { 2, 2, 2 }, { 145, 160, 154 } },
	},
	/*  3 */ {
		{ { 1, 1, 2 }, { 130, 131, 106 } },
		{ { 1, 1, 2 }, { 130, 131, 106 } },
		{ { 1, 1, 2 }, { 128, 127,  97 } },
		{ { 0, 1, 3 }, { 159, 137,  75 } },
		{ { 0, 0, 3 }, { 164, 162,  76 } },
	},
	/*  4 */ {
		{ { 1, 1, 1 }, { 156, 160, 158 } },
		{ { 1, 1, 1 }, { 156, 160, 158 } },
		{ { 1, 1, 1 }, { 156, 160, 158 } },
		{ { 1, 1, 1 }, { 156, 160, 158 } },
		{ { 1, 1, 1 }, { 156, 160, 158 } },
	},
	/*  5 */ {
		{ { 2, 2, 2 }, { 104, 108, 106 } },
		{ { 2, 2, 2 }, { 104, 108, 106 } },
		{ { 2, 2, 2 }, { 104, 108, 106 } },
		{ { 2, 2, 2 }, { 104, 108, 106 } },
		{ { 2, 2, 2 }, { 104, 108, 106 } },
	},
	/*  6 */ {
		{ { 2, 0, 2 }, { 102, 170, 104 } },
		{ { 3, 4, 3 }, {  82, 102,  82 } },
		{ { 1, 3, 1 }, { 134, 122, 136 } },
		{ { 1, 3, 1 }, { 134, 124, 136 } },
		{ { 2, 3, 2 }, { 104, 122, 108 } },
	},
	/*  7 */ {
		{ { 0, 0, 0 }, { 180, 180, 180 } },
		{ { 0, 0, 0 }, { 180, 180, 180 } },
		{ { 0, 0, 0 }, { 180, 180, 180 } },
		{ { 0, 0, 0 }, { 180, 180, 180 } },
		{ { 0, 0, 0 }, { 180, 180, 180 } },
	},
	/*  8 */ {
		{ { 2, 1, 2 }, { 102, 138, 104 } },
		{ { 3, 5, 3 }, {  82, 100,  82 } },
		{ { 1, 4, 1 }, { 134, 116, 136 } },
		{ { 1, 3, 1 }, { 134, 136, 136 } },
		{ { 2, 3, 2 }, { 104, 136, 108 } },
	},
	/*  9 */ {
		{ { 3, 2, 3 }, {  90, 106,  86 } },
		{ { 3, 1, 3 }, {  90, 158,  90 } },
		{ { 2, 1, 2 }, { 114, 158, 112 } },
		{ { 2, 1, 1 }, { 116, 158, 142 } },
		{ { 2, 1, 1 }, { 116, 158, 142 } },
	},
	/* 10 */ {
		{ { 2, 2, 2 }, { 152, 156, 156 } },
		{ { 2, 2, 2 }, { 152, 156, 156 } },
		{ { 2, 2, 2 }, { 152, 156, 156 } },
		{ { 2, 2, 2 }, { 152, 156, 156 } },
		{ { 2, 2, 2 }, { 152, 156, 156 } },
	},
	/* 11 */ {
		{ { 1, 1, 1 }, { 134, 134, 134 } },
		{ { 1, 1, 1 }, { 136, 136, 136 } },
		{ { 1, 1, 1 }, { 136, 136, 136 } },
		{ { 1, 1, 1 }, { 136, 136, 136 } },
		{ { 1, 1, 1 }, { 136, 136, 136 } },
	},
	/* 12 */ {
		{ { 3, 3, 3 }, {  90,  92,  86 } },
		{ { 3, 3, 3 }, {  90,  86,  90 } },
		{ { 2, 3, 2 }, { 114,  86, 112 } },
		{ { 2, 2, 1 }, { 116, 109, 142 } },
		{ { 2, 2, 1 }, { 116, 110, 142 } },
	},
	/* 13 */ {
		{ { 2, 2, 2 }, { 112, 114, 112 } },
		{ { 2, 2, 2 }, { 114, 114, 114 } },
		{ { 2, 2, 2 }, { 114, 114, 114 } },
		{ { 2, 2, 2 }, { 113, 114, 112 } },
		{ { 2, 2, 2 }, { 113, 114, 112 } },
	},
	/* 14 */ {
		{ { 1, 1, 1 }, { 134, 134, 134 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
	},
	/* 15 */ {
		{ { 0, 0, 0 }, { 172, 172, 172 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
	},
	/* 16 */ {
		{ { 3, 2, 3 }, {  90, 106,  86 } },
		{ { 3, 0, 3 }, {  90, 186,  90 } },
		{ { 2, 0, 2 }, { 114, 186, 112 } },
		{ { 2, 0, 1 }, { 116, 186, 142 } },
		{ { 2, 0, 1 }, { 116, 186, 142 } },
	},
	/* 17 */ {
		{ { 4, 4, 4 }, {  50,  45,  50 } },
		{ { 3, 3, 3 }, {  82,  82,  82 } },
		{ { 3, 3, 3 }, {  82,  82,  82 } },
		{ { 3, 3, 3 }, {  82,  82,  82 } },
		{ { 3, 3, 3 }, {  82,  82,  82 } },
	},
	/* 18 */ {
		{ { 5, 5, 5 }, {  61,  61,  61 } },
		{ { 2, 2, 2 }, { 122, 122, 122 } },
		{ { 2, 2, 2 }, { 122, 122, 122 } },
		{ { 2, 2, 2 }, { 122, 122, 122 } },
		{ { 2, 2, 2 }, { 122, 122, 122 } },
	},
	/* 19 */ {
		{ { 2, 2, 2 }, { 152, 156, 156 } },
		{ { 1, 1, 1 }, { 165, 165, 165 } },
		{ { 1, 1, 1 }, { 160, 160, 160 } },
		{ { 1, 1, 1 }, { 152, 150, 160 } },
		{ { 1, 1, 1 }, { 152, 150, 160 } },
	},
	/* 20 */ {
		{ { 3, 3, 3 }, { 108, 108, 108 } },
		{ { 1, 1, 1 }, { 160, 160, 160 } },
		{ { 1, 1, 1 }, { 160, 160, 160 } },
		{ { 1, 1, 1 }, { 160, 160, 160 } },
		{ { 1, 1, 1 }, { 160, 160, 160 } },
	},
	/* 21 */ {
		{ { 2, 2, 2 }, { 110, 110, 110 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
		{ { 0, 0, 0 }, { 168, 168, 168 } },
	},
	/* 22 */ {
		{ { 6, 6, 6 }, {  40,  40,  40 } },
		{ { 2, 2, 1 }, { 115, 115, 142 } },
		{ { 1, 2, 1 }, { 142, 115, 142 } },
		{ { 1, 1, 1 }, { 142, 142, 142 } },
		{ { 1, 1, 1 }, { 142, 142, 142 } },
	},
	/* 23 */ {
		{ { 1, 1, 1 }, { 156, 160, 158 } },
		{ { 6, 6, 6 }, {  47,  45,  48 } },
		{ { 1, 1, 1 }, { 147, 146, 148 } },
		{ { 1, 1, 1 }, { 146, 146, 152 } },
		{ { 1, 1, 1 }, { 146, 146, 152 } },
	},
};

static u16 b43_phy_ac_avvmid_cell(struct b43_wldev *dev, unsigned int core,
				  bool band2g, unsigned int grp)
{
	const struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	unsigned int band = band2g ? 0 : 1 + grp;
	u8 pdgain = band2g ? sprom->pdgain2g : sprom->pdgain5g;
	u8 av, vmid;

	if ((sprom->boardflags3 & B43_BFL3_AVVIM) &&
	    (sprom->avvmid_valid & BIT(core))) {
		av = sprom->avvmid[core][band][0];
		vmid = sprom->avvmid[core][band][1];
	} else if (pdgain < ARRAY_SIZE(b43_phy_ac_avvmid_set)) {
		av = b43_phy_ac_avvmid_set[pdgain][band][0][core];
		vmid = b43_phy_ac_avvmid_set[pdgain][band][1][core];
	} else {
		b43warn(dev->wl,
			"AC-PHY: pdgain%s=%u has no AvVmid default set and the board gives none; chain %u left at reset\n",
			band2g ? "2g" : "5g", pdgain, core);
		return 0x0c02;
	}
	return (u16)((vmid << 3) | (av & 0x7));
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5128-7533]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   798-3203]
 */
static void b43_phy_ac_channel_setup(struct b43_wldev *dev,
				     const struct b43_phy_ac_channeltab_e_radio2069 *e,
				     struct ieee80211_channel *new_channel)
{
	B43_AC_FN();
	unsigned int i;
	u16 gate, inner;

	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_AFE_OFF);

	if (!e) {
		b43err(dev->wl, "AC-PHY: no channel table entry, skipping setup\n");
		return;
	}

	/* Reset-time register block (includes the CCA reset). */
	b43_phy_ac_set_reg_on_reset(dev);

	/*
	 * RXIQ coefficient seed (per-core, 2 bytes each), emitted before the
	 * second AFE/LPF stage call.
	 */
	b43_phy_maskset(dev, 0x02d1, (u16)~0x00f0, 0x0040);
	b43_phy_maskset(dev, 0x02d1, (u16)~0x0f00, 0x0400);
	b43_phy_maskset(dev, 0x02d2, (u16)~0x00f0, 0x0040);
	b43_phy_maskset(dev, 0x02d2, (u16)~0x0f00, 0x0400);

	/* Per-chain AFE/LPF stage, second call. */
	b43_radio_2069_afe_lpf_stage(dev, 0x0000);

	/*
	 * analog_on_reset() opens the outer gate and it covers rfseq_tbl_init()
	 * too: the stock driver emits no unlock or relock between the two
	 * blocks, the last RX-LPF inner unlock being immediately followed by
	 * the first table write of the second.
	 */
	{
		u16 saved_outer;

		b43_phy_ac_analog_on_reset(dev, &saved_outer);
		b43_phy_ac_rfseq_tbl_init(dev);

		b43_phy_ac_tbl_write_unlock(dev, saved_outer);
	}

	gate = b43_phy_ac_post_rfseq_misc_setup(dev);

	/* Table 0x20: the band's TX gain table, 128 cells of 48 bits. */
	b43_actab_write_bulk(dev, B43_ACTAB_TXGAIN, 0x0000, 48, 128,
			     b43_actab_get_tx_gain_table(dev)[0]);

	/*
	 * Per-chain PHY setup after table 0x20, the same on the d6220 and the
	 * agcombo, filtered by the coremask.
	 */
	{
		unsigned int core;
		unsigned int num_cores = dev->phy.ac->num_cores;

		for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
			u16 stride = (u16)(core * 0x200);

			b43_phy_maskset(dev, 0x0072, (u16)~0x0004, 0x0004);
			b43_phy_maskset(dev, 0x0727 + stride,
					(u16)~0x0004, 0x0004);
			b43_phy_maskset(dev, 0x073c + stride,
					(u16)~0x0010, 0x0000);
		}
	}

	b43_phy_ac_radio_percore_setup_1(dev);

	/*
	 * Not filtered by the coremask: the stock driver emits this for the
	 * d6220's unwired core 2 as well.
	 */
	{
		unsigned int core;
		unsigned int num_cores = dev->phy.ac->num_cores;

		for (core = 0; core < num_cores; core++) {
			u16 stride = (u16)(core * 0x200);

			b43_phy_maskset(dev, 0x0728 + stride,
					(u16)~0x3800, 0x0800);
			b43_phy_maskset(dev, 0x0721 + stride,
					(u16)~0x4000, 0x4000);
		}
	}

	/*
	 * Not filtered by the coremask either. Bit 12 of 0x?21 adds to the bit
	 * 14 the previous loop set.
	 */
	{
		unsigned int core;
		unsigned int num_cores = dev->phy.ac->num_cores;

		for (core = 0; core < num_cores; core++) {
			u16 phy_stride = (u16)(core * 0x200);
			u16 rad_stride = (u16)(core * 0x200);

			b43_phy_maskset(dev, 0x0729 + phy_stride,
					(u16)~0x1000, 0x1000);
			b43_phy_maskset(dev, 0x0721 + phy_stride,
					(u16)~0x1000, 0x1000);
			b43_radio_maskset(dev, 0x0033 + rad_stride,
					  (u16)~0xf000, 0x4000);
		}
	}

	/*
	 * Per-chain clear, filtered by the coremask: both captures skip core 2.
	 */
	{
		unsigned int core;
		unsigned int num_cores = dev->phy.ac->num_cores;

		for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
			u16 tbl_off = (u16)(0x0060 + core * 4);
			u16 rad_stride = (u16)(core * 0x200);
			u16 phy_stride = (u16)(core * 0x200);


			b43_actab_zerofill(dev, B43_ACTAB_IQLOCAL, tbl_off, 16, 2);
			b43_actab_zerofill(dev, B43_ACTAB_IQLOCAL, (u16)(tbl_off + 2), 16, 1);
			b43_radio_write(dev, 0x0002 + rad_stride, 0);
			b43_radio_write(dev, 0x0003 + rad_stride, 0);
			b43_radio_write(dev, 0x0004 + rad_stride, 0);
			b43_radio_write(dev, 0x0005 + rad_stride, 0);
			b43_phy_write(dev, 0x06a0 + phy_stride, 0);
			b43_phy_write(dev, 0x06a1 + phy_stride, 0);
		}
	}

	b43_phy_ac_tbl_write_unlock(dev, gate);
	gate = b43_phy_ac_tbl_write_lock(dev);
	b43_phy_ac_coeff_bank_init(dev);

	/*
	 * Second pass of set_analog_tx_lpf, on stage 8 only, under a lock
	 * nested in coeff_bank_init()'s, hence the _locked variant.
	 *
	 * This is where the bandwidth shows: the first pass lays down the 20
	 * MHz base on every width, and this one replaces stage 8 with the base
	 * the width selects, 0x0db at 20 MHz, 0x123 at 40, 0x16b at 80. Stages
	 * 0 to 7 are the same on every width.
	 *
	 * These are the driver's defaults: no board defines ofdmanalogfiltbw5g,
	 * and the 4360 and the 4352 write the same bases, differing only in the
	 * rccal cap in the high byte.
	 */
	inner = b43_phy_ac_tbl_write_lock(dev);
	{
		static const u16 stage8_base[3] = { 0x00db, 0x0123, 0x016b };
		u16 base = stage8_base[b43_ppr_bw(dev->phy.ac->cal_width)];

		b43_phy_ac_set_analog_tx_lpf_locked(dev, 0x100,
						    base & 7,
						    (base >> 6) & 7,
						    (base >> 3) & 7,
						    dev->phy.ac->lpf_cap0,
						    dev->phy.ac->lpf_cap0,
						    0xffffffff);
	}
	b43_phy_ac_tbl_write_unlock(dev, inner);

	b43_phy_ac_rx_evm_shaping_override(dev);

	/*
	 * Per-core masksets before the second rfseq setup, filtered by the
	 * coremask.
	 */
	{
		unsigned int core;
		unsigned int num_cores = dev->phy.ac->num_cores;

		for_each_set_bit(core, &dev->phy.ac->coremask, num_cores) {
			u16 stride = (u16)(core * 0x200);


			b43_phy_maskset(dev, 0x073a + stride,
					(u16)~0x0080, 0x0080);
			b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + stride,
					(u16)~0x0200, 0x0200);
		}
	}

	{
		unsigned int core;
		unsigned int num_cores = dev->phy.ac->num_cores;
		bool wide = dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_80;
		const u16 (*cmd_tbl)[8] = b43_actab_rfseq_2_cmd[wide];
		const u16 (*dly_tbl)[8] = b43_actab_rfseq_2_dly[wide];

		/*
		 * At 80 MHz the sequence opens with three 48-bit cells of
		 * table 0x14, one write each; absent at 20 and 40 MHz.
		 */
		if (wide) {
			static const u16 t14_bw80[3][3] = {
				{ 0x0fd2, 0x0096, 0x0000 },
				{ 0x0fc2, 0x0086, 0x0000 },
				{ 0x0fd2, 0x0086, 0x0000 },
			};
			unsigned int k;

			for (k = 0; k < ARRAY_SIZE(t14_bw80); k++)
				b43_actab_write_bulk(dev, 0x0014, 0x0030 + k,
						     48, 1, t14_bw80[k]);
		}

		for (core = 0; core < num_cores && core < 3; core++) {
			u16 cmd_off = (u16)(0x0030 + core * 0x10);
			u16 dly_off = (u16)(0x00a0 + core * 0x10);

			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, cmd_off, 16, 8,
					     cmd_tbl[core]);
			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, dly_off, 16, 8,
					     dly_tbl[core]);
		}
	}

	/*
	 * 0x0197 and 0x0198, then unlock coeff_bank_init()'s gate so that the
	 * raw PHY writes that follow get through. Both step once from 20 to
	 * 40 MHz and hold: 0x14 and 0x10 at 20 MHz, 0x1e and 0x14 from 40 on, on
	 * every channel.
	 */
	if (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_20) {
		b43_phy_write(dev, 0x0197, 0x0014);
		b43_phy_write(dev, 0x0198, 0x0010);
	} else {
		b43_phy_write(dev, 0x0197, 0x001e);
		b43_phy_write(dev, 0x0198, 0x0014);
	}
	b43_phy_ac_tbl_write_unlock(dev, gate);

	/*
	 * Clear bits of 0x0410 and of the per-core 0x0?3a/0x0?25, not filtered
	 * by the coremask.
	 */
	b43_phy_maskset(dev, 0x0410, (u16)~0x0008, 0x0000);
	b43_phy_maskset(dev, 0x0410, (u16)~0x0380, 0x0000);
	{
		unsigned int core;
		unsigned int num_cores = dev->phy.ac->num_cores;

		for (core = 0; core < num_cores; core++) {
			u16 stride = (u16)(core * 0x200);

			b43_phy_maskset(dev, 0x073a + stride,
					(u16)~0x0008, 0x0000);
			b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + stride,
					(u16)~0x0040, 0x0000);
			b43_phy_maskset(dev, 0x073a + stride,
					(u16)~0x0010, 0x0000);
			b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + stride,
					(u16)~0x0080, 0x0000);
			b43_phy_maskset(dev, 0x073a + stride,
					(u16)~0x0007, 0x0000);
			b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + stride,
					(u16)~0x0020, 0x0000);
		}
	}

	b43_phy_ac_farrow_setup(dev, new_channel);

	/* The gate for the RFSEQ 0x03cd/0x03dd accesses that follow. */
	gate = b43_phy_ac_tbl_write_lock(dev);

	/*
	 * The AvVmid of each wired chain, into RFSEQ 0x03cd + 0x10 * core: read,
	 * then write. The read returns 0x0c02 everywhere. See
	 * b43_phy_ac_avvmid_cell().
	 */
	{
		struct b43_phy_ac *ac = dev->phy.ac;
		unsigned int grp = b43_phy_ac_pa5g_group(dev, new_channel->center_freq);
		unsigned int c;

		for_each_set_bit(c, &ac->coremask, ac->num_cores) {
			u16 off = (u16)(0x03cd + 0x10 * c);
			u16 val = b43_phy_ac_avvmid_cell(dev, c,
					new_channel->band == NL80211_BAND_2GHZ, grp);

			b43_actab_read_log(dev, B43_ACTAB_RFSEQ, off, 1);
			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, off, 16, 1, &val);
		}
	}

	b43_phy_ac_tbl_write_unlock(dev, gate);

	/*
	 * Per-channel PHY 0x371-0x376, the 2069 path of
	 * set_regtbl_on_chan_change: phy_reg_write(0x371 + i, ci[0x68 + 2*i]),
	 * entries u16[52..57] of the channel table. Checked against the stock
	 * sweep on all 16 20 MHz channels by `b43trace check-channeltab`.
	 */
	for (i = 0; i < 6; i++)
		b43_phy_write(dev, B43_PHY_AC_BW1A + i, e->phy_bw[i]);

	b43_phy_ac_chanspec_tail(dev);
}

/*
 * Table id 0x11, 464 cells of 48 bits, written one cell at a time.
 *
 * The twelve cells at the head and the four at the tail are constants. The
 * 448 between them repeat one value per sub-band, built
 * from the SROM's rpcal word for that sub-band (rpcal2g on 2.4 GHz,
 * rpcal5gb0..3 on the four pa5g sub-bands): each of its two bytes gives a
 * 24-bit coefficient, the low byte in bits 23:0 of the cell and the high byte
 * in bits 47:24.
 */
#define B43_PHY_AC_TBL11_FILL_OFF	12
#define B43_PHY_AC_TBL11_FILL_LEN	448
#define B43_PHY_AC_TBL11_TAIL_LEN	4

/* round(512 * sin(k * 2 pi / 256)) for k = 0..63. */
static const u16 b43_phy_ac_sin512_q[64] = {
	  0,  13,  25,  38,  50,  63,  75,  88, 100, 112, 124, 137, 149,
	161, 172, 184, 196, 207, 219, 230, 241, 252, 263, 274, 284, 295,
	305, 315, 325, 334, 344, 353, 362, 371, 379, 388, 396, 404, 411,
	419, 426, 433, 439, 445, 452, 457, 463, 468, 473, 478, 482, 486,
	490, 493, 497, 500, 502, 504, 506, 508, 510, 511, 511, 512,
};

static u16 b43_phy_ac_rpcal(struct b43_wldev *dev)
{
	const struct ssbn_sprom *sp = dev->dev->bus_sprom;

	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ)
		return sp->rpcal2g;
	return sp->rpcal5gb[b43_phy_ac_pa5g_group(dev, dev->phy.ac->cal_freq)];
}

/*
 * One rpcal byte as a 24-bit coefficient: bits 5:0 index the
 * quarter-wave table, bits 7:6 pick the quadrant, I goes in bits 10:0 and Q
 * in bits 21:11, both as 11-bit two's complement, and bit 22 is set.
 */
static u32 b43_phy_ac_rpcal_coeff(u8 v)
{
	unsigned int k = v & 0x3f;
	s16 a = b43_phy_ac_sin512_q[63 - k];
	s16 b = b43_phy_ac_sin512_q[k];
	s16 i, q;

	switch (v >> 6) {
	case 0:
		i = a;
		q = -b;
		break;
	case 1:
		i = -b;
		q = -a;
		break;
	case 2:
		i = -a;
		q = b;
		break;
	default:
		i = b;
		q = a;
		break;
	}
	return BIT(22) | (u32)(q & 0x7ff) << 11 | (u32)(i & 0x7ff);
}

static void b43_phy_ac_tbl11_fill(struct b43_wldev *dev, u16 cell[3])
{
	u16 rpcal = b43_phy_ac_rpcal(dev);
	u64 v = b43_phy_ac_rpcal_coeff(rpcal & 0xff) |
		(u64)b43_phy_ac_rpcal_coeff(rpcal >> 8) << 24;

	b43_cal_begin(dev, B43_CAL_RPCAL);
	b43_cal_report(dev, AC_CAL_RPCAL, rpcal, (u32)(v & 0xffffff),
		       (u32)(v >> 24));

	cell[0] = (u16)v;
	cell[1] = (u16)(v >> 16);
	cell[2] = (u16)(v >> 32);
}

/*
 * Per-channel table loads, radio rev 4 on 5 GHz: the twin coefficients at
 * 0x00ec-0x00f5, table 0x11 at 464 words, tables 0x0b and 0x15, and the
 * per-core 0x44/0x45 pair broadcast to num_cores.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7534-10317]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   3204-5987]
 */
static void b43_phy_ac_chan_tables(struct b43_wldev *dev)
{
	B43_AC_FN();
	u16 saved, fill[3];
	unsigned int k;

	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	/*
	 * Table 0x11, one 48-bit cell per table write, so id and offset are
	 * reselected for every cell. The load takes the 0x019e gate and gives
	 * it back; the noise-shaping tables (0x0b, 0x15, the per-core
	 * 0x44/0x45) are emitted by op_switch_channel().
	 *
	 * Loaded only where the SROM carries rpcal: on the d6220 and the
	 * agcombo, not on the tg789vac or the DSL-3580L, whose five rpcal words
	 * are zero. There the gate cycle around it is absent too. The 6.30
	 * hybrid loads it regardless.
	 */
	{
		const struct ssbn_sprom *sp = dev->dev->bus_sprom;

		if (!sp->rpcal2g && !sp->rpcal5gb[0] && !sp->rpcal5gb[1] &&
		    !sp->rpcal5gb[2] && !sp->rpcal5gb[3])
			return;
	}

	b43_phy_ac_tbl11_fill(dev, fill);

	saved = b43_phy_ac_tbl_write_lock(dev);
	for (k = 0; k < ARRAY_SIZE(b43_actab_tbl11_head); k++)
		b43_actab_write_bulk(dev, 0x11, k, 48, 1, b43_actab_tbl11_head[k]);
	for (k = 0; k < B43_PHY_AC_TBL11_FILL_LEN; k++)
		b43_actab_write_bulk(dev, 0x11, B43_PHY_AC_TBL11_FILL_OFF + k,
				     48, 1, fill);
	for (k = 0; k < B43_PHY_AC_TBL11_TAIL_LEN; k++)
		b43_actab_zerofill(dev, 0x11, B43_PHY_AC_TBL11_FILL_OFF +
				   B43_PHY_AC_TBL11_FILL_LEN + k, 48, 1);
	b43_phy_ac_tbl_write_unlock(dev, saved);
}

/*
 * rx_evm_shaping override in table 0x04: two runs of three words, at 0x0001
 * and 0x003d, under the gate channel_setup() holds.
 *
 * {8, 6, 4} and {4, 6, 8} at 20 MHz; zeroes, i.e. disabled, on a bonded
 * channel, on every channel of each width.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7323-7338]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   2993-3008]
 */
static void b43_phy_ac_rx_evm_shaping_override(struct b43_wldev *dev)
{
	B43_AC_FN();
	static const u16 narrow_lo[3] = { 0x0008, 0x0006, 0x0004 };
	static const u16 narrow_hi[3] = { 0x0004, 0x0006, 0x0008 };
	static const u16 wide[3]      = { 0x0000, 0x0000, 0x0000 };
	bool narrow = dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_20;
	const u16 *blk_lo = narrow ? narrow_lo : wide;
	const u16 *blk_hi = narrow ? narrow_hi : wide;

	B43_PHY_AC_REQUIRE_HELD(dev, 0);

	b43_actab_write_bulk(dev, 0x04, 0x0001, 16, 3, blk_lo);
	b43_actab_write_bulk(dev, 0x04, 0x003d, 16, 3, blk_hi);
}

/*
 * The rx gain fields a core takes on the current channel: rxgains2g on
 * 2.4 GHz; on 5 GHz rxgains5g below channel 100 and rxgains5gh from 100
 * up, as the R7000 (wl 7.14.164.18, subband5gver 4) takes them on channels
 * 36, 52, 100, 116, 132 and 149, and rxgains5gm on none of them. A core
 * whose 5gh byte is erased (7, 15, 1) keeps rxgains5g: the d6220, the
 * tg789vac and the agcombo, all with that byte erased, write their 5g
 * values on every channel. They run older builds (7.14.89, 7.14.43), so a
 * build that never takes 5gh fits them as well; no capture tells the two
 * apart. An NVRAM board without the rxgains5gh keys reads them as 0, not
 * as erased.
 * [capture-ref: router-data/r7000/mmio-rxgains5g-subbands.zip; s5-b to
 *   s5-h, README.txt]
 */
static const struct ssbn_sprom_rxgains *
b43_phy_ac_rxgains(struct b43_wldev *dev, unsigned int core)
{
	const struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	const struct ssbn_sprom_rxgains *gh = &sprom->rxgains_5gh;

	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ)
		return &sprom->rxgains_2g;
	if (dev->phy.chandef->chan->hw_value < 100 ||
	    (gh->elnagain[core] == 7 && gh->triso[core] == 15 &&
	     gh->trelnabyp[core] == 1))
		return &sprom->rxgains_5gl;
	return gh;
}

/*
 * The post-noise-shaping block programs five RX gain settings per core,
 * one in each pair 0x06dc/0x06dd, 0x06de/0x06df, 0x06e0/0x06e1,
 * 0x06e2/0x06e3 and 0x06e4/0x06e5, and the first of them once more in
 * table 7 at 0xf9 + core. Read as gain codes, the first word of a pair is
 * 0x0100 | lna2 << 4 | lna1 << 1 and the second biq1 << 8 | biq0 << 4 |
 * tia, with tia 4 in the first two settings and 8 in the others; the table
 * cell is biq1 << 13 | biq0 << 10 | 2 << 6 | lna2 << 3 | lna1. The names
 * are an interpretation; the values are not.
 *
 * In dB, LNA1 and LNA2 are the rows of wlD6220.o's .data below, a biquad
 * step is 3, and the eLNA is 2 * (elnagain + 3), the header
 * b43_phy_ac_rxgain_init() writes to table 0x44. Under wl 7.14 the
 * settings then follow from the core's rx gain fields,
 * b43_phy_ac_rxgains(), with a few constants:
 *
 * - The first two: the highest front end, eLNA + LNA1 + LNA2, not above
 *   a cap, LNA1 lowered only when no LNA2 from lna2_min up fits; then the
 *   biquads in whole steps up to the setting's total, biq1 first up to 6
 *   in the first setting, biq0 first in the second.
 * - The last three: LNA1 and LNA2 at the top, LNA2 lowered until the front
 *   end is below 2 * triso + md (third) or + lo (fourth and fifth), then
 *   biq0 and biq1 in whole steps up to it.
 * - On 5 GHz wl then moves one step from biq0 to biq1 in 0x06dd when biq0
 *   is not 0, with table 7 keeping the setting from before the move.
 *
 * LNA2's top index is 6, but 4 on 2.4 GHz, as the RT-AC66U B1 reads its
 * gain table back; the one 2.4 GHz combination with elnagain 0 uses 6.
 *
 * Under wl 7.14 that gives 197 of the 200 words and all 20 table cells of
 * the twenty combinations it was derived from: the RT-AC66U B1's SROM
 * sweep on both bands and its 5 GHz trace (triso 7, 9 and 8 on its three
 * cores), the R7000 on both bands (triso 7, 6 and 5 on 5 GHz) and the
 * d6220. The EA6900's 2.4 GHz (4, 7, 1), which came later, from the R7000
 * with its SROM changed (#20), is as computed here in all ten words and
 * the cell; on the R7000, (3, 7, 1), (6, 13, 1) and (6, 7, 1) give what
 * the RT-AC66U B1 gives, so the settings follow the fields, not the board.
 * The three misses are read-backs at 2.4 GHz, (3, 13, 1), (0, 15, 1) and
 * (6, 13, 0), where wl ended up one step moved from biq0 to biq1 with
 * table 7 still holding the setting computed here; no 2.4 GHz trace has
 * such a move.
 * The wl 6.30 hybrid of the archer-t5e and the MacBookAir6,1, whose rx
 * gain combinations played no part in the constants, writes the first two
 * settings as computed here on all six of its band and core combinations
 * and the third on five; its last two are lower.
 * [read-back: router-data/rt-ac66u-b1/srom-sweep.zip!summary.txt]
 * [capture-ref: router-data/rt-ac66u-b1/mmio-cold-2g6.zip; records
 *   #12454-#12589, #26691-#26826]
 * [capture-ref: router-data/rt-ac66u-b1/mmio-txbf-5g36-80.zip; nobf, records
 *   #12497-#12644, #30440-#30587]
 * [capture-ref: router-data/r7000/mmio-cold-2g6.zip; records
 *   #15448-#15583]
 * [capture-ref: router-data/r7000/mmio-cold-5g36-80.zip; records
 *   #12502-#12637, #30559-#30694]
 */
struct b43_phy_ac_agc_band {
	const s8 *lna1;		/* dB by index, 6 entries */
	const s8 *lna2;		/* dB by index, 7 entries */
	u8 lna2_min;		/* lowest LNA2 of the first two settings */
	s8 cap[2];		/* front-end cap of the first two settings */
	s8 total[2];		/* total gain of the first two settings */
	s8 md, lo;		/* 2 * triso + md, + lo: the other three */
	bool move;		/* the biq0-to-biq1 step on 0x06dd */
};

/* ac_lna1_2g, ac_lna2_2g_gm2, ac_lna1_5g, ac_lna2_5g of wlD6220.o. */
static const s8 b43_phy_ac_lna1_2g[6] = { -10, -1, 6, 12, 18, 25 };
static const s8 b43_phy_ac_lna2_2g[7] = { -12, -8, -4, -1, 2, 5, 9 };
static const s8 b43_phy_ac_lna1_5g[6] = { -7, -2, 4, 10, 16, 23 };
static const s8 b43_phy_ac_lna2_5g[7] = { -11, -8, -5, -2, 2, 5, 9 };

static const struct b43_phy_ac_agc_band b43_phy_ac_agc_2g = {
	.lna1 = b43_phy_ac_lna1_2g, .lna2 = b43_phy_ac_lna2_2g,
	.lna2_min = 3, .cap = { 42, 42 }, .total = { 67, 46 },
	.md = 40, .lo = 26, .move = false,
};

static const struct b43_phy_ac_agc_band b43_phy_ac_agc_5g = {
	.lna1 = b43_phy_ac_lna1_5g, .lna2 = b43_phy_ac_lna2_5g,
	.lna2_min = 0, .cap = { 47, 41 }, .total = { 63, 42 },
	.md = 37, .lo = 22, .move = true,
};

struct b43_phy_ac_gain {
	u8 lna1, lna2, biq0, biq1;
};

static void b43_phy_ac_agc_front(const struct b43_phy_ac_agc_band *b,
				 int elna, int cap, int lna2_max,
				 struct b43_phy_ac_gain *g)
{
	int l1, l2;

	for (l1 = 5; l1 >= 0; l1--) {
		for (l2 = lna2_max; l2 >= b->lna2_min; l2--) {
			if (elna + b->lna1[l1] + b->lna2[l2] <= cap) {
				g->lna1 = l1;
				g->lna2 = l2;
				return;
			}
		}
	}
	g->lna1 = 0;
	g->lna2 = b->lna2_min;
}

/* Whole biquad steps from the front end of @g up to @total. */
static unsigned int b43_phy_ac_agc_steps(const struct b43_phy_ac_agc_band *b,
					 int elna, int total,
					 const struct b43_phy_ac_gain *g)
{
	int rest = total - elna - b->lna1[g->lna1] - b->lna2[g->lna2];

	return rest > 0 ? rest / 3 : 0;
}

static void b43_phy_ac_agc_clip(const struct b43_phy_ac_agc_band *b,
				int elna, int total, int lna2_max,
				struct b43_phy_ac_gain *g)
{
	unsigned int n;
	int l2;

	g->lna1 = 5;
	g->lna2 = 0;
	for (l2 = lna2_max; l2 >= 0; l2--) {
		if (elna + b->lna1[5] + b->lna2[l2] < total) {
			g->lna2 = l2;
			break;
		}
	}
	n = b43_phy_ac_agc_steps(b, elna, total, g);
	g->biq0 = min(n, 7u);
	g->biq1 = min(n - g->biq0, 7u);
}

/*
 * The core's five settings, in register order: the first is the one before
 * the 5 GHz move, which b43_phy_ac_post_noise_shaping_rx_regprog_core()
 * applies the way wl does.
 */
static const struct b43_phy_ac_agc_band *
b43_phy_ac_agc_settings(struct b43_wldev *dev, unsigned int core,
			struct b43_phy_ac_gain g[5])
{
	bool band_2g = b43_current_band(dev->wl) == NL80211_BAND_2GHZ;
	const struct b43_phy_ac_agc_band *b =
		band_2g ? &b43_phy_ac_agc_2g : &b43_phy_ac_agc_5g;
	const struct ssbn_sprom_rxgains *rx = b43_phy_ac_rxgains(dev, core);
	int elna = 2 * (rx->elnagain[core] + 3);
	int md = 2 * rx->triso[core] + b->md;
	int lo = 2 * rx->triso[core] + b->lo;
	int lna2_max = band_2g && rx->elnagain[core] ? 4 : 6;
	unsigned int n, i;

	for (i = 0; i < 2; i++) {
		b43_phy_ac_agc_front(b, elna, b->cap[i], lna2_max, &g[i]);
		n = b43_phy_ac_agc_steps(b, elna, b->total[i], &g[i]);
		if (i == 0) {
			g[i].biq1 = min(n, 6u);
			g[i].biq0 = min(n - g[i].biq1, 7u);
		} else {
			g[i].biq0 = min(n, 7u);
			g[i].biq1 = min(n - g[i].biq0, 7u);
		}
	}
	b43_phy_ac_agc_clip(b, elna, md, lna2_max, &g[2]);
	b43_phy_ac_agc_clip(b, elna, lo, lna2_max, &g[3]);
	g[4] = g[3];
	return b;
}

/*
 * 0x06ee, bits 1:0 in the body and 3:2 in the transition: on 2.4 GHz the
 * values the RT-AC66U B1 reads back for the combinations of its sweep,
 * which follow no rule found, and (4, 7, 1) as the R7000 writes it (#20);
 * the R7000 writes the sweep's values for the three combinations both
 * boards have. With any other combination, and on 5 GHz, 1 at 20 MHz and
 * 2 from 40 on, then 2.
 * [read-back: router-data/rt-ac66u-b1/srom-sweep.zip!summary.txt]
 */
struct b43_phy_ac_agc_ee {
	u8 elnagain, triso, trelnabyp;
	u8 ee;
};

static const struct b43_phy_ac_agc_ee b43_phy_ac_agc_ee_2g[] = {
	{ 6, 13, 1, 0xa }, { 6, 13, 0, 0xa }, { 6, 7, 1, 0x9 },
	{ 6, 3, 1, 0x9 }, { 7, 13, 1, 0x9 }, { 3, 13, 1, 0xa },
	{ 3, 7, 1, 0x6 }, { 0, 15, 1, 0x6 }, { 4, 7, 1, 0x9 },
};

static u16 b43_phy_ac_agc_ee(struct b43_wldev *dev, unsigned int core)
{
	const struct ssbn_sprom_rxgains *rx = &dev->dev->bus_sprom->rxgains_2g;
	unsigned int i;

	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ) {
		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_agc_ee_2g); i++) {
			const struct b43_phy_ac_agc_ee *e =
				&b43_phy_ac_agc_ee_2g[i];

			if (e->elnagain == rx->elnagain[core] &&
			    e->triso == rx->triso[core] &&
			    e->trelnabyp == rx->trelnabyp[core])
				return e->ee;
		}
	}
	return (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_20 ? 0x1 : 0x2) |
	       0x8;
}

/*
 * Per-core body of the post-noise-shaping block, at a 0x200 stride: peek
 * 0x06dc, write 0x06dc/0x06dd, write table 0x07 at 0xf9 + core, unlock the
 * outer gate, five groups of (clear bit 1 of 0x06e3, two writes), eight
 * peeks, the 5 GHz move on 0x06dd, and a MOD of 0x06ee.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11060-11101, 11113-11154, 11166-11207]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   6730-6771, 6783-6824, 6836-6877]
 */
static void
b43_phy_ac_post_noise_shaping_rx_regprog_core(struct b43_wldev *dev,
					      unsigned int core)
{
	B43_AC_FN();
	struct b43_phy_ac_gain g[5];
	const struct b43_phy_ac_agc_band *b = b43_phy_ac_agc_settings(dev, core, g);
	u16 stride = (u16)(core * 0x200);
	u16 tbl_off = (u16)(0x00f9 + core);
	u16 tbl_val = g[0].biq1 << 13 | g[0].biq0 << 10 | 2 << 6 |
		      g[0].lna2 << 3 | g[0].lna1;
	u16 w[10];
	unsigned int i;

	for (i = 0; i < 5; i++) {
		w[2 * i] = 0x0100 | g[i].lna2 << 4 | g[i].lna1 << 1;
		w[2 * i + 1] = g[i].biq1 << 8 | g[i].biq0 << 4 |
			       (i < 2 ? 0x4 : 0x8);
	}

	b43_phy_read_log(dev, 0x06dc + stride);
	b43_phy_write(dev, 0x06dc + stride, w[0]);
	b43_phy_write(dev, 0x06dd + stride, w[1]);

	b43_actab_write_bulk_scoped(dev, B43_ACTAB_RFSEQ, tbl_off, 16, 1, &tbl_val);

	/* Five groups: clear bit 1 of 0x06e3, then two writes. */
	b43_phy_maskset(dev, 0x06e3 + stride, (u16)~0x0002, 0x0000);
	b43_phy_write(dev, 0x06de + stride, w[2]);
	b43_phy_write(dev, 0x06df + stride, w[3]);
	b43_phy_maskset(dev, 0x06e3 + stride, (u16)~0x0002, 0x0000);
	b43_phy_write(dev, 0x06e0 + stride, w[4]);
	b43_phy_write(dev, 0x06e1 + stride, w[5]);
	b43_phy_maskset(dev, 0x06e3 + stride, (u16)~0x0002, 0x0000);
	b43_phy_write(dev, 0x06e4 + stride, w[8]);
	b43_phy_write(dev, 0x06e5 + stride, w[9]);
	b43_phy_maskset(dev, 0x06e3 + stride, (u16)~0x0002, 0x0000);
	b43_phy_write(dev, 0x06e2 + stride, w[6]);
	b43_phy_write(dev, 0x06e3 + stride, w[7]);
	b43_phy_maskset(dev, 0x06e3 + stride, (u16)~0x0002, 0x0000);

	/* Five peeks of 0x06dc, three of 0x06dd. */
	b43_phy_read_log(dev, 0x06dc + stride);
	b43_phy_read_log(dev, 0x06dc + stride);
	b43_phy_read_log(dev, 0x06dc + stride);
	b43_phy_read_log(dev, 0x06dc + stride);
	b43_phy_read_log(dev, 0x06dc + stride);
	b43_phy_read_log(dev, 0x06dd + stride);
	b43_phy_read_log(dev, 0x06dd + stride);
	b43_phy_read_log(dev, 0x06dd + stride);

	if (b->move && g[0].biq0) {
		b43_phy_maskset(dev, 0x06dd + stride, (u16)~0x00f0,
				(g[0].biq0 - 1) << 4);
		b43_phy_maskset(dev, 0x06dd + stride, (u16)~0x0f00,
				(g[0].biq1 + 1) << 8);
	}

	b43_phy_maskset(dev, 0x06ee + stride, (u16)~0x0003,
			b43_phy_ac_agc_ee(dev, core) & 0x0003);
}

/*
 * Core transition, after every core's body including the last: radio
 * 0x0045 and 0x0033, PHY 0x06dc and 0x06ee. radio_maskset() expands to
 * MOD + RD + WR with the mirror value radio_2069_channel_setup() left: an
 * active core gives 0x73bf/0x4181, an inactive one 0x7380/0x4180.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11102-11112, 11155-11165, 11208-11218]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   6772-6782, 6825-6835, 6878-6888]
 */
static void
b43_phy_ac_post_noise_shaping_core_transition(struct b43_wldev *dev,
					      unsigned int core)
{
	B43_AC_FN();
	u16 stride = (u16)(core * 0x200);

	/*
	 * At 20 MHz radio 0x0045 gets bits 9:8 set, on a bonded channel bit 6
	 * cleared instead (a different mask, not just a different value); radio
	 * 0x0033's nibble goes from 0x80 to 0xc0. The 0x06ee field is
	 * b43_phy_ac_agc_ee()'s.
	 *
	 * Those are 5 GHz captures. On 2.4 GHz at 20 MHz wl 7.14 on the R7000
	 * (BCM4360, femctrl 3 sub 3, ch 11) has 0x0045 bits 9:8 clear and bit 6
	 * set (0x70ff) and the 0x0033 nibble at 0x60 (0x4060); with the 5 GHz
	 * values QPSK and 16-QAM 1/2 lost 17 % of their frames on the EA6900.
	 */
	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ &&
	    dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_20)
		b43_radio_maskset(dev, 0x0045 + stride, (u16)~0x0340, 0x0040);
	else if (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_20)
		b43_radio_maskset(dev, 0x0045 + stride, (u16)~0x0300, 0x0300);
	else
		b43_radio_maskset(dev, 0x0045 + stride, (u16)~0x0040, 0x0000);
	b43_phy_read_log(dev, 0x06dc + stride);
	b43_phy_maskset(dev, 0x06ee + stride, (u16)~0x000c,
			b43_phy_ac_agc_ee(dev, core) & 0x000c);
	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ &&
	    dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_20)
		b43_radio_maskset(dev, 0x0033 + stride, (u16)~0x00f0, 0x0060);
	else
		b43_radio_maskset(dev, 0x0033 + stride, (u16)~0x00f0,
				  dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_20
					? 0x0080 : 0x00c0);
}

/*
 * Post-noise-shaping block: for every silicon core (num_cores, not the
 * coremask) the body and the transition: the five RX gain settings of
 * b43_phy_ac_agc_settings().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11058-11218]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   6728-6888]
 */
static void b43_phy_ac_post_noise_shaping_rx_regprog(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int core;
	u8 num_cores = dev->phy.ac->num_cores;

	B43_PHY_AC_REQUIRE_HELD(dev, 0);

	for (core = 0; core < num_cores; core++) {
		b43_phy_ac_post_noise_shaping_rx_regprog_core(dev, core);
		b43_phy_ac_post_noise_shaping_core_transition(dev, core);
	}
}

/*
 * RX gain-control registers a core saves before a measurement and restores
 * after it, in the stock driver's order: rx_gain_regs_program() saves them
 * into rxgain_saved[], b43_phy_ac_tempsense() restores them.
 */
static const u16 b43_phy_ac_rxgain_regs[14] = {
	0x073e, 0x0727, 0x073c, 0x0721, 0x0729, 0x0720, 0x0728,
	0x0724, 0x0736, 0x0725, 0x0739, 0x073a, 0x0722, 0x0734,
};

/*
 * The four fields of the RX gain block that depend on the width, and only
 * on it: each value is the same on every channel of its width in the sweep
 * (36 to 140, DFS included). The other 22 fields do not move.
 *
 * Three measured rows: 0x0739[6:1] holds between 20 and 40 and changes at
 * 80, 0x073a[6:5] does the opposite. There is no 160 MHz row.
 */
struct b43_phy_ac_rxgain_bw {
	u16 f73a_07, f739_7e, f73a_08, f73a_60;
};

static const struct b43_phy_ac_rxgain_bw b43_phy_ac_rxgain_bw_tab[3] = {
	{ 0x0003, 0x007a, 0x0000, 0x0040 },	/* 20 MHz */
	{ 0x0002, 0x007a, 0x0000, 0x0000 },	/* 40 MHz */
	{ 0x0000, 0x007e, 0x0008, 0x0000 },	/* 80 MHz */
};

static const struct b43_phy_ac_rxgain_bw *
b43_phy_ac_rxgain_bw(struct b43_wldev *dev)
{
	return &b43_phy_ac_rxgain_bw_tab[b43_ppr_bw(dev->phy.ac->cal_width)];
}

/*
 * Program one chain's RX gain-control block, 0x0720-0x073e: open the
 * override bracket on 0x?73e, re-read the 13 saved registers in the stock
 * order, then the 26 programming ops, all masksets as in the capture.
 *
 * Emitted for every wired chain at the head of b43_phy_ac_tempsense().
 * 0x?736 = 0x0154 is a constant of this site (the other two sites have
 * 0x0152 in the b2j bank and 0x022a in txiq_setup()).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   14412-14466, 14467-14521, 32825-32879, 32880-32934, 35471-35525,
 *   35526-35580]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   9826-9880, 9881-9935, 27221-27275, 27276-27330]
 */
static void b43_phy_ac_rx_gain_regs_program(struct b43_wldev *dev,
					    unsigned int core)
{
	B43_AC_FN();
	u16 s = (u16)(core * 0x200);

	const struct b43_phy_ac_rxgain_bw *g = b43_phy_ac_rxgain_bw(dev);

	u16 *saved = dev->phy.ac->rxgain_saved[core];
	unsigned int i;

	saved[0] = b43_phy_read_log(dev, b43_phy_ac_rxgain_regs[0] + s);
	b43_phy_write(dev,    0x073e + s, 0x0440);
	for (i = 1; i < ARRAY_SIZE(b43_phy_ac_rxgain_regs); i++)
		saved[i] = b43_phy_read_log(dev, b43_phy_ac_rxgain_regs[i] + s);

	b43_phy_maskset(dev, 0x0727 + s, (u16)~0x0002, 0x0002);
	b43_phy_maskset(dev, 0x073c + s, (u16)~0x000e, 0x0002);
	b43_phy_maskset(dev, 0x0727 + s, (u16)~0x0001, 0x0001);
	b43_phy_maskset(dev, 0x073c + s, (u16)~0x0001, 0x0001);
	b43_phy_maskset(dev, 0x0721 + s, (u16)~0x0100, 0x0100);
	b43_phy_maskset(dev, 0x0729 + s, (u16)~0x0100, 0x0000);
	b43_phy_maskset(dev, 0x0720 + s, (u16)~0x0020, 0x0020);
	b43_phy_maskset(dev, 0x0728 + s, (u16)~0x0020, 0x0020);
	b43_phy_maskset(dev, 0x0720 + s, (u16)~0x0040, 0x0040);
	b43_phy_maskset(dev, 0x0728 + s, (u16)~0x0040, 0x0000);
	b43_phy_maskset(dev, 0x0720 + s, (u16)~0x0010, 0x0010);
	b43_phy_maskset(dev, 0x0728 + s, (u16)~0x0010, 0x0010);
	b43_phy_write(dev,   0x0736 + s, 0x0154);
	/*
	 * A constant, not the SROM's tssifloor: wl writes 0x03ff here also with
	 * the tssifloor variables removed from the R7000's NVRAM (issue #16).
	 */
	b43_phy_write(dev,   0x0724 + s, 0x03ff);
	b43_phy_maskset(dev, 0x073a + s, (u16)~0x0007, g->f73a_07);
	b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + s, (u16)~0x0020, 0x0020);
	b43_phy_maskset(dev, B43_PHY_AC_AFE_C1_OVER + s, (u16)~0x007e, g->f739_7e);
	b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + s, (u16)~0x0002, 0x0002);
	b43_phy_maskset(dev, 0x073a + s, (u16)~0x0008, g->f73a_08);
	b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + s, (u16)~0x0040, 0x0040);
	b43_phy_maskset(dev, 0x073a + s, (u16)~0x0010, 0x0010);
	b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + s, (u16)~0x0080, 0x0080);
	b43_phy_maskset(dev, 0x073a + s, (u16)~0x0060, g->f73a_60);
	b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + s, (u16)~0x0100, 0x0100);
	b43_phy_maskset(dev, 0x0734 + s, (u16)~0x0007, 0x0000);
	b43_phy_maskset(dev, 0x0722 + s, (u16)~0x0004, 0x0004);
}


/* Per-core ADC registers, used by both phases of the setup. */
static const u16 b43_phy_ac_adc_hi[8] = { 0x33a, 0x33b, 0x33e, 0x33f,
					  0x342, 0x343, 0x346, 0x347 }; /* = 0x03ac */
static const u16 b43_phy_ac_adc_lo[8] = { 0x33c, 0x33d, 0x340, 0x341,
					  0x344, 0x345, 0x348, 0x349 }; /* = 0x032c */

/*
 * One cell of the gain curve, table 0x0020.
 *
 * The cell is 48 bits, read as three words through the data port 0x0011:
 * the first is the bbmult, the other two the 32 bits the stock driver
 * unpacks into the three coefficient cells of table 0x0007, as fields of
 * 8/16/8 bits from bit 0. The first field goes into the high byte of its
 * cell.
 *
 * Checked on 0x0040, which reads (0x0035, 0x1300, 0xf32f) and the stock
 * driver writes (0x0000, 0x2f13, 0x00f3) with bbmult 0x35; on 0x0000,
 * (0x0044, 0x7f00, 0xf3ff) and (0x0000, 0xff7f, 0x00f3) with bbmult 0x44;
 * and on the 2.4 GHz entry 0x000a, (0x0041, 0xffff, 0xa787) and
 * (0xff00, 0x87ff, 0x00a7), the only one of the three whose first field is
 * not zero. Over the d6220, tg789vac, DSL-3580L and MacBookAir6,1
 * captures, 1001 unpacks: the 36 with that field non-zero, all on 2.4 GHz,
 * put it in the high byte.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11284-11301, 28531-28554]
 */
struct b43_phy_ac_gaincurve {
	u8 bbmult;
	u16 coeff[3];
};

static void b43_phy_ac_read_gaincurve(struct b43_wldev *dev, u16 offset,
				      struct b43_phy_ac_gaincurve *gc)
{
	u16 cell[3];
	u32 packed;

	b43_actab_read_bulk(dev, B43_ACTAB_TXGAIN, offset, 48, 1, cell);
	packed = ((u32)cell[2] << 16) | cell[1];

	gc->bbmult = cell[0] & 0xff;
	gc->coeff[0] = (u16)((packed & 0xff) << 8);
	gc->coeff[1] = (u16)((packed >> 8) & 0xffff);
	gc->coeff[2] = (u16)(packed >> 24);
}

/*
 * Whether chain @c is calibrated with chain 0's settings: chain 0 itself,
 * and on the tg789vac chain 2 from ch149 up. There the stock driver reads
 * chain 0's GAINCTRLBBMULT entry for chain 2's TX cal and loads chain 0's
 * ladder in table 0x000c, at every width, on all nine UNII-3 segments and
 * none of the others (the d6220's chain 2 is unwired, the agcombo has no
 * UNII-3 capture). The rxgains and maxp5ga the port reads are equal on the
 * three chains, so the rule is transcribed: why UNII-3 differs is unknown.
 */
static bool b43_phy_ac_cal_like_chain0(struct b43_wldev *dev, unsigned int c)
{
	return c == 0 || (c == 2 && dev->phy.ac->pa5g_grp == 3);
}

/*
 * The GAINCTRLBBMULT entry of a chain's TX cal: 0x14 for chain 0's
 * settings, 0x1e otherwise.
 */
static u16 b43_phy_ac_gaincurve_off(struct b43_wldev *dev, unsigned int c)
{
	return b43_phy_ac_cal_like_chain0(dev, c) ? 0x0014 : 0x001e;
}

/*
 * Read each wired chain's entry: the bbmult and the three TX gain code cells
 * the cal writes back, unlocking after each read as the stock driver does.
 */
static void b43_phy_ac_read_chain_gaincurves(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	struct b43_phy_ac_gaincurve gc;
	unsigned int c, i;

	for_each_set_bit(c, &ac->coremask, ac->num_cores) {
		b43_phy_ac_read_gaincurve(dev, b43_phy_ac_gaincurve_off(dev, c), &gc);
		ac->bbmult_cal[c] = gc.bbmult;
		for (i = 0; i < ARRAY_SIZE(gc.coeff); i++)
			ac->gaincurve_coeff[c][i] = gc.coeff[i];
		b43_cal_report(dev, AC_CAL_TXIQLO_GAINCURVE, c, gc.bbmult,
			       gc.coeff[0], gc.coeff[1], gc.coeff[2]);
		b43_phy_ac_tbl_write_gate(dev, false);
	}
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11299-11388]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   6969-7058]
 */
static void b43_phy_ac_adc_reset(struct b43_wldev *dev)
{
	B43_AC_FN();
	u8 c, num_cores = dev->phy.ac->num_cores;

	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	/*
	 * The RX-chain arm/restore on 0x0739/0x0725/0x073a is not part of this:
	 * it is b43_radio_2069_afecal()'s save-arm-restore, which runs right
	 * before, inside its RCCAL_EN1 bracket. adc_reset proper begins at the
	 * gain table.
	 *
	 * Per active core: read the gain curve at 0x40, then the ADC gain words
	 * into tables 7 and 0xc. These are the words of
	 * b43_phy_ac_txpwr_by_index(0x40), open-coded because the trace has
	 * them only here, wrapped in the gain-curve read-back.
	 */
	for_each_set_bit(c, &dev->phy.ac->coremask, num_cores) {
		struct b43_phy_ac_gaincurve gc;
		u16 bbmult, saved, inner;

		saved = b43_phy_ac_tbl_write_lock(dev);

		/*
		 * Gain curve read-back at 0x40 (agcombo cold01 #17178, #17223,
		 * #17268).
		 */
		b43_phy_ac_read_gaincurve(dev, 0x40, &gc);
		bbmult = gc.bbmult;

		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x100 + c, 16, 1, &gc.coeff[0]);
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x103 + c, 16, 1, &gc.coeff[1]);
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, 0x106 + c, 16, 1, &gc.coeff[2]);

		/* The table 0x0c group, under its own nested lock. */
		inner = b43_phy_ac_tbl_write_lock(dev);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, 0x63 + c * 4, 16, 1, &bbmult);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, 0x73 + c * 4, 16, 1, &bbmult);
		b43_phy_ac_tbl_write_unlock(dev, inner);

		b43_phy_ac_tbl_write_unlock(dev, saved);
	}
}

/*
 * TX power-control enable, the second PHY phase of the setup.
 *
 * The boundary with b43_phy_ac_adc_reset(), which set_channel calls just
 * before, is this block's marker: PHY.WR 0x1641, once in the cold capture.
 *
 * The power-target writes on 0x0644/0x0646 per core are a different phase,
 * after the core's BSS config: b43_phy_txpower_check() from b43_op_config().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   11389-11445]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   7059-7133]
 */
static void b43_phy_ac_txpwrctrl_enable(struct b43_wldev *dev)
{
	B43_AC_FN();
	u8 c, num_cores = dev->phy.ac->num_cores;
	unsigned int i;

	/*
	 * TX power-control enable (0x70[15:13]), framed by 0x1641, the
	 * broadcast gain register: peek 0x0070, clear 15:13, 0x1641 = 0x7f18,
	 * set 15:13, then per active core 0x0644 and 0x0678.
	 */
	b43_phy_read_log(dev, 0x0070);
	b43_phy_maskset(dev, 0x0070, (u16)~0xe000, 0x0000);
	b43_phy_write(dev, 0x1641, 0x7f18);
	b43_phy_maskset(dev, 0x0070, (u16)~0xe000, 0xe000);

	/*
	 * The 0x0644 pair is absent on a first bring-up. The 0x14 is not
	 * derivable from the SROM; see docs/retrace-todo.md.
	 */
	if (!(dev->phy.ac->status_mask & B43_PHY_AC_STATE_FIRST_BRINGUP)) {
		for_each_set_bit(c, &dev->phy.ac->coremask, num_cores) {
			b43_phy_maskset(dev, 0x0644 + c * 0x200,
					(u16)~0x007f, 0x0014);
		}
	}

	for_each_set_bit(c, &dev->phy.ac->coremask, num_cores) {
		b43_phy_maskset(dev, 0x0678 + c * 0x200, (u16)~0x0004, 0x0000);
	}

	/*
	 * PLL lock check, the counterpart of channel_switch_prep(). The stock
	 * driver reads radio 0x090b once here, before releasing the RX freeze,
	 * after tens of milliseconds of setup; this polls instead, in case the
	 * PLL has not locked.
	 */
	{
		u16 stat;

		if (read_poll_timeout_atomic(b43_radio_read, stat,
					     stat & 0x0100, 10, 1000, true,
					     dev, 0x090b))
			b43warn(dev->wl,
			       "radio 2069: PLL lock timeout (0x90b=0x%04x)\n",
			       stat);
	}

	b43_phy_ac_cca_pulse(dev);

	/*
	 * Release the RX gate and hold the ADC bracket, with a full write of
	 * 0x0140 as the stock driver does, so that bit 0x0800 ends up in the
	 * same state.
	 */
	b43_phy_ac_rx_gate_with_adc_hold(dev, false);

	b43_phy_write(dev, 0x0339, 0x0fff);
	/*
	 * The radar detector, armed or not. Not armed is MHF slot 0 bit 13
	 * (B43_HF_RADARW) clear through b43_mhf_maskset():
	 * b43_hf_write() covers three slots, the AC-PHY uses five.
	 */
	b43_phy_ac_radar_arm(dev, dev->radar_arm);

	/*
	 * ADC config: 0x03ac/0x032c, then, from the second bring-up on, a
	 * second round with 0x03bf/0x0340.
	 */
	for (i = 0; i < 8; i++)
		b43_phy_write(dev, b43_phy_ac_adc_hi[i], 0x03ac);
	for (i = 0; i < 8; i++)
		b43_phy_write(dev, b43_phy_ac_adc_lo[i], 0x032c);
	if (!(dev->phy.ac->status_mask & B43_PHY_AC_STATE_FIRST_BRINGUP)) {
		for (i = 0; i < 8; i++)
			b43_phy_write(dev, b43_phy_ac_adc_hi[i], 0x03bf);
		for (i = 0; i < 8; i++)
			b43_phy_write(dev, b43_phy_ac_adc_lo[i], 0x0340);
	}

	b43_phy_maskset(dev, 0x016e, (u16)~0x0002, 0x0002);
	b43_phy_maskset(dev, 0x016e, (u16)~0x0001, 0x0001);
	b43_phy_maskset(dev, 0x016e, (u16)~0x0010, 0x0010);
	b43_phy_write(dev, 0x016f, 0x07d0);
	b43_phy_write(dev, 0x0170, 0x07d0);

	/*
	 * Arm the RX gate and drop the ADC bracket: the open of the bracket the
	 * idle-TSSI measurement runs in, so it goes with the measurement. Where
	 * that does not run the stock driver does not arm either (cold05:
	 * 0x0140, 0x0339 and 0x02ed counts match).
	 */
	if (!b43_phy_ac_may_calibrate_tx(dev))
		return;

	b43_phy_ac_rx_gate_with_adc_hold(dev, true);
	b43_phy_write(dev, 0x0339, 0x0000);

	/* The per-core TSSI-path enable is idle_tssi_meas()'s, not here. */
	b43_phy_ac_cca_pulse(dev);
}


/*
 * CRS clip-detector thresholds: eight registers, four per core at a +0xc
 * stride, interleaved between cores. The low byte gets the bandwidth
 * threshold in chanspec_tail() (0x31 at 20 MHz on 5 GHz, 0x36 at 40 and 80)
 * and 0x34 in block E of cal_restore().
 */
static const u16 b43_phy_ac_crs_regs[8] = {
	0x0324, 0x0330,
	0x0321, 0x032d,
	0x032a, 0x0336,
	0x0327, 0x0333,
};

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7501-7508, 30902-30909]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   3171-3178, 26062-26069]
 */
static void b43_phy_ac_crs_regs_write(struct b43_wldev *dev, u16 val)
{
	B43_AC_FN();
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_crs_regs); i++)
		b43_phy_maskset(dev, b43_phy_ac_crs_regs[i],
				(u16)~0x00ff, val);

	dev->phy.ac->crs_low = val;
}

/*
 * CRS min-power threshold, the low byte of 0x0321 through 0x0336: an entry of
 * the current width's row, plus 4 when cold or on PHY revs 0 and 1.
 *
 * wl 7.14.164 (wlc_phy_crs_min_pwr_cal_acphy) adds 4 to all three rows
 * whenever pi->pubpi.phy_rev <= 1, not only when cold: the RT-AC66U B1
 * (BCM4360, PHY rev 1) reads 58/61, 64 and 59 at 20, 40 and 80 MHz, every
 * one a ladder entry plus 4, in every capture.
 *
 * The ladder is the D6220's: three zero-terminated rows of fifteen u8, from
 * the .rodata of the 7.14.89 blob at +0x40e84, +0x40e94 and +0x40ea4; see
 * docs/crs-min-power.md. The agcombo uses the same: on both its sweeps every
 * threshold and every 0x0910 bank value is an entry of these rows.
 */
static const u8 b43_phy_ac_crs_ladder[3][15] = {
	/* BW20 */ { 45, 48, 51, 53, 54, 57, 60, 63, 66, 68, 70, 72, 75, 78, 80 },
	/* BW40 */ { 44, 46, 48, 50, 52, 54, 56, 58, 60, 63, 66, 69, 71, 74, 76 },
	/* BW80 */ { 41, 44, 46, 48, 50, 52, 55, 57, 60, 63, 65, 68, 70, 72, 74 },
};

/*
 * From the noise sample to the ladder index, per chain. The watchdog latches
 * the SHM window 0x0308-0x0314, one 32-bit cell per chain (0x0308, 0x030c,
 * 0x0310; zero on the 4352's third), and each sample becomes
 *
 *   n     = sample >> bandwidth step
 *   v     = how many thresholds of b43_phy_ac_crs_noise_th[] n reaches
 *   index = b43_phy_ac_crs_noise_idx[v] + the width's anchor
 *
 * The chain's index in force is the mean of its last four, rounded up.
 * Chain 0 gives the threshold common to the eight CRS registers, the others
 * the 0x0910 bank (b43_phy_ac_prog_bank_0910()). Verified on every CRS block
 * preceded by a sample in both sweeps of the D6220 and of the agcombo, 125
 * common thresholds and 148 bank values; a window of three, five or six gets
 * 3 to 10 of 126 wrong on the D6220 cold sweep.
 *
 * The sample is a power integrated over the channel (median 1384 at 20 MHz,
 * 2525 at 40, 3832 at 80); scaled by the width the thresholds are the same,
 * and the anchor is 0 at 20 MHz and +2 when bonded. The captures pin 1536
 * and 2048 to three units, 1024 between 1001 and 1025 and 3072 between 2914
 * and 3147; 4096 -> 7 rests on a single sample, and above it nothing is
 * known.
 */
static const u16 b43_phy_ac_crs_noise_th[] = { 1024, 1536, 2048, 3072, 4096 };
static const u8 b43_phy_ac_crs_noise_idx[] = { 0, 1, 3, 4, 6, 7 };
static const u8 b43_phy_ac_crs_noise_anchor[3] = { 0, 2, 2 };

/*
 * Fold one latch of the noise window into the per-chain rings. Called from
 * the watchdog, where the window is latched; @sample holds one value per
 * chain.
 */
static void b43_phy_ac_crs_note_noise(struct b43_wldev *dev, const u16 *sample)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int bw = b43_ppr_bw(ac->cal_width);
	unsigned int slot = ac->crs_ring_head;
	unsigned int core;

	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		unsigned int n = sample[core] >> bw;
		unsigned int v = 0;
		while (v < ARRAY_SIZE(b43_phy_ac_crs_noise_th) &&
		       n >= b43_phy_ac_crs_noise_th[v])
			v++;

		ac->crs_ring[core][slot] = b43_phy_ac_crs_noise_idx[v] +
					   b43_phy_ac_crs_noise_anchor[bw];
	}

	ac->crs_ring_head = (slot + 1) % ARRAY_SIZE(ac->crs_ring[0]);
	if (ac->crs_ring_len < ARRAY_SIZE(ac->crs_ring[0]))
		ac->crs_ring_len++;
}

/*
 * The rings are emptied when the sub-band changes, on pa5g_group's
 * partition (5250 and 5500 MHz), not b43_ppr_sprom_r11_subband()'s.
 *
 * The reset is at the channel change, not in the index getter: in the
 * post-bring-up tail the sample latch precedes the block that reads the
 * index by a few ops, and a lazy reset there would drop it.
 *
 * Open: the cold sweeps cannot tell (every segment is a module load), and
 * on the hot sweep the first block of an `up` fits neither emptied rings
 * nor rings carried over from the previous segment.
 */
static void b43_phy_ac_crs_note_channel(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	u8 sb = (u8)b43_phy_ac_pa5g_group(dev, ac->cal_freq);

	if (sb != ac->crs_subband) {
		ac->crs_subband = sb;
		ac->crs_ring_len = 0;
		ac->crs_ring_head = 0;
	}
}

/*
 * Ladder index in force for @core: the ceiling of the mean of its ring. An
 * empty ring gives the floor.
 */
static unsigned int b43_phy_ac_crs_index(struct b43_wldev *dev,
					 unsigned int core)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int i, sum = 0;

	if (!ac->crs_ring_len)
		return 0;

	for (i = 0; i < ac->crs_ring_len; i++)
		sum += ac->crs_ring[core][i];

	return DIV_ROUND_UP(sum, ac->crs_ring_len);
}

/*
 * Record what a CRS write left on the hardware: chain 0 at @idx0, the common
 * threshold, and every other chain at the index its bank was taken from.
 */
static void b43_phy_ac_crs_note_prog(struct b43_wldev *dev, unsigned int idx0)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core;

	ac->crs_prog[0] = (u8)idx0;
	for (core = 1; core < B43_PHY_AC_MAX_CORES; core++)
		ac->crs_prog[core] = (u8)(ac->crs_ring_len
					  ? b43_phy_ac_crs_index(dev, core)
					  : idx0);
}

/*
 * Whether a noise latch moves the thresholds enough to be written: some
 * chain's index in force three ladder steps or more from the one it carries.
 * Only then does the stock driver rewrite the block on a latch; after a
 * calibration it writes regardless.
 *
 * On the 85 cold segments of the d6220 and the tg789vac, +-3 steps gives
 * every latch-driven block and no other on 80; +-2 gives 68.
 */
#define B43_PHY_AC_CRS_HYST	3

static bool b43_phy_ac_crs_moved(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core;

	if (!ac->crs_ring_len)
		return false;

	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		int d = (int)b43_phy_ac_crs_index(dev, core) - ac->crs_prog[core];

		if (abs(d) >= B43_PHY_AC_CRS_HYST)
			return true;
	}
	return false;
}

static u8 b43_phy_ac_crs_min_pwr(struct b43_wldev *dev, unsigned int idx,
				 bool cold)
{
	u8 crs = b43_phy_ac_crs_ladder[b43_ppr_bw(dev->phy.ac->cal_width)][idx];

	if (cold || dev->phy.rev <= 1)
		crs = (u8)(crs + 4);	/* cold bump */

	return crs;
}

/*
 * The 0x0910-0x0913 bank: for every chain past chain 0, the distance between
 * its own CRS threshold and the common one written just before, which is
 * chain 0's. Four registers per chain at a 0x200 stride from 0x0710 (chain
 * 0's, never written). Only the chains the board wires: the d6220 has three
 * cores and two chains, and writes one bank. The value is a signed byte
 * (0xfb is -5) repeated in both halves of all four registers.
 *
 * Both thresholds come from b43_phy_ac_crs_index(), so the cold bump
 * cancels. Derivation and verification: docs/crs-min-power.md.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7509-7516, 30910-30917]
 */
static void b43_phy_ac_prog_bank_0910(struct b43_wldev *dev)
{
	const u8 *row =
		b43_phy_ac_crs_ladder[b43_ppr_bw(dev->phy.ac->cal_width)];
	unsigned int ref = row[b43_phy_ac_crs_index(dev, 0)];
	unsigned int core;
	unsigned long others = dev->phy.ac->coremask & ~BIT(0);

	B43_AC_FN();

	for_each_set_bit(core, &others, dev->phy.ac->num_cores) {
		u16 base = 0x0710 + core * 0x200;
		s16 off = (s16)row[b43_phy_ac_crs_index(dev, core)] - (s16)ref;
		u16 hi = (u16)((off & 0xff) << 8);
		u16 lo = (u16)(off & 0xff);
		b43_phy_maskset(dev, base + 0, (u16)~0xff00, hi);
		b43_phy_maskset(dev, base + 0, (u16)~0x00ff, lo);
		b43_phy_maskset(dev, base + 2, (u16)~0xff00, hi);
		b43_phy_maskset(dev, base + 2, (u16)~0x00ff, lo);
		b43_phy_maskset(dev, base + 1, (u16)~0x00ff, lo);
		b43_phy_maskset(dev, base + 1, (u16)~0xff00, hi);
		b43_phy_maskset(dev, base + 3, (u16)~0x00ff, lo);
		b43_phy_maskset(dev, base + 3, (u16)~0xff00, hi);
	}
}

/*
 * The one place the CRS min-power threshold is written and reported: the
 * eight registers at ladder entry @idx, then with @bank the 0x0910 bank of
 * the other chains. pwork_60sec() writes the common threshold alone.
 */
static void b43_phy_ac_crs_write(struct b43_wldev *dev, unsigned int idx,
				 bool cold, bool bank)
{
	u8 crs = b43_phy_ac_crs_min_pwr(dev, idx, cold);

	b43_phy_ac_crs_regs_write(dev, crs);
	__atomic_store_n(&dev->wl->hw_crs_low, crs, __ATOMIC_RELAXED);
	if (bank) {
		b43_phy_ac_prog_bank_0910(dev);
		b43_phy_ac_crs_note_prog(dev, idx);
	} else {
		dev->phy.ac->crs_prog[0] = (u8)idx;
	}

	b43_cal_begin(dev, B43_CAL_CRS);
	b43_cal_report(dev, AC_CAL_CRS_WRITTEN, idx, crs);
}

static void b43_phy_ac_op_pwork_60sec(struct b43_wldev *dev)
{
	bool cold = (dev->phy.ac->cal_cycles < 2);
	unsigned int idx;
	u8 crs;

	B43_AC_FN();
	B43_AC_BLOCK(dev, "pwork_60sec");

	idx = b43_phy_ac_crs_index(dev, 0);
	crs = b43_phy_ac_crs_min_pwr(dev, idx, cold);

	if (dev->phy.ac->cal_cycles < 2)
		dev->phy.ac->cal_cycles++;

	/*
	 * Only when the threshold changes. The core calls this every minute,
	 * and the stock driver does not rewrite on a cadence: over the 43 cold
	 * segments the CRS writes are chanspec_tail() and block E, plus at most
	 * one or two at bss-up, never at a multiple of 60 s (none of the six
	 * segments past 120 turns has one at turn 121).
	 */
	if (crs == dev->phy.ac->crs_low)
		return;

	b43_phy_ac_crs_write(dev, idx, cold, false);
}

/*
 * The AFE gain registers, emitted at the end of cal_restore() (block E)
 * and in b43_phy_ac_down() through b43_phy_ac_afe_gain_regs_reemit(), and
 * after txpwrctrl_setup() with their own condition:
 *   0x0070 set 0xe000        top-3 gain enable bits
 *   0x?644 = 0x14, mask 0x7f per-core AFE gain word
 *   0x?678 clear bit 2       per-core AFE bypass
 * The per-core writes go to every wired chain.
 *
 * The gain word belongs to the IQ/LO state, not to the AFE gain: it is
 * emitted wherever @iqlo_saved holds and nowhere else (cold05 and every
 * segment above 5250 MHz have the other three with no 0x?644). Block E
 * always qualifies, so the re-emit reads the flag rather than taking it.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   30728-30732, 36462-36466]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   26010-26014, 29004-29008]
 */
static void b43_phy_ac_afe_gain_regs(struct b43_wldev *dev, bool gain_word)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int c;

	B43_AC_FN();
	b43_phy_maskset(dev, 0x0070, (u16)~0xe000, 0xe000);
	if (gain_word)
		for_each_set_bit(c, &ac->coremask, ac->num_cores)
			b43_phy_maskset(dev, 0x0644 + c * 0x200, (u16)~0x007f,
					0x0014);
	for_each_set_bit(c, &ac->coremask, ac->num_cores)
		b43_phy_maskset(dev, 0x0678 + c * 0x200, (u16)~0x0004, 0);
}

static void b43_phy_ac_afe_gain_regs_reemit(struct b43_wldev *dev)
{
	b43_phy_ac_afe_gain_regs(dev, dev->phy.ac->iqlo_saved);
}

/*
 * Chanspec tail: the 35 ops right after the BW1A/BW1F loop in
 * channel_setup(), with the 0x019e gate held by the caller:
 *   1. clear bit 4 of 0x0164, undoing coeff_bank_init()'s set
 *   2. clear bits 14 and 15 of 0x030f
 *   3. the gain into 0x031c-0x031f: 0x00bf at 20 MHz on 5 GHz, 0x0100 at
 *      80 MHz on 5 GHz, 0x00ff on 2.4 GHz
 *   4. the eight CRS registers
 *   5. the 0x0910-0x0913 bank
 *   6. peek 0x03a9, then clear bits 0-6 and bit 11
 *   7. ten raw writes to 0x00ec-0x00f5, identical on all 104 segments of
 *      the d6220 cold and hot and agcombo cold sweeps
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7495-7533]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   3165-3203]
 */
static void b43_phy_ac_chanspec_tail(struct b43_wldev *dev)
{
	B43_AC_FN();
	static const struct { u16 reg; u16 val; } post_bw1f_raw[10] = {
		{ 0x00ec, 0x0b54 }, { 0x00ed, 0x0290 }, { 0x00ee, 0x0004 },
		{ 0x00ef, 0x0a40 }, { 0x00f0, 0x0290 }, { 0x00f1, 0x0005 },
		{ 0x00f2, 0x0a06 }, { 0x00f3, 0x0240 }, { 0x00f4, 0x0005 },
		{ 0x00f5, 0x0080 },
	};
	u16 gain = 0x00bf;
	unsigned int crs_idx;
	unsigned int i;

	if (b43_current_band(dev->wl) != NL80211_BAND_5GHZ)
		gain = 0x00ff;
	else if (dev->wl->hw->conf.chandef.width == NL80211_CHAN_WIDTH_80)
		gain = 0x0100;

	/*
	 * CRS minimum power. The sample is latched by the watchdog, which runs
	 * after this, so the index in force is the one the previous cycle left:
	 * the first block of a cycle repeats the standing value, and only a
	 * sub-band change resets it to the floor.
	 */
	if (dev->phy.ac->status_mask & B43_PHY_AC_STATE_FIRST_BRINGUP ||
	    dev->phy.ac->cal_width != NL80211_CHAN_WIDTH_20) {
		/*
		 * First bring-up, or any bonded width: the observed constant,
		 * 0x3a at 20 MHz, 0x3c at 40 and 0x3d at 80, the first CRS
		 * value of every cold segment. On the ladder it is entry 4, 6
		 * and 7 with the cold bump.
		 */
		static const u8 first_idx[3] = { 4, 6, 7 };

		crs_idx = first_idx[b43_ppr_bw(dev->phy.ac->cal_width)];
	} else
		crs_idx = b43_phy_ac_crs_index(dev, 0);

	/*
	 * The clear of 0x0164 bit 4 is skipped at 80 MHz, where the bandwidth
	 * selector left the bit clear: the stock driver writes it twice per
	 * cycle at 20 and 40 MHz and once at 80.
	 */
	if (dev->phy.ac->cal_width != NL80211_CHAN_WIDTH_80)
		b43_phy_maskset(dev, 0x0164, (u16)~0x0010, 0x0000);
	b43_phy_maskset(dev, 0x030f, (u16)~0xc000, 0x0000);

	b43_phy_write(dev, 0x031c, gain);
	b43_phy_write(dev, 0x031d, gain);
	b43_phy_write(dev, 0x031e, gain);
	b43_phy_write(dev, 0x031f, gain);

	b43_phy_ac_crs_write(dev, crs_idx, true, true);

	/* wl clears bit 6 only (keeps 0xffbf), pmap #90 */
	b43_phy_mask(dev, 0x03a9, (u16)~0x0040);
	b43_phy_maskset(dev, 0x03a9, (u16)~0x0800, 0x0000);

	for (i = 0; i < ARRAY_SIZE(post_bw1f_raw); i++)
		b43_phy_write(dev, post_bw1f_raw[i].reg, post_bw1f_raw[i].val);
}

/*
 * Seed for one chain's RX gain LUT, emitted during the noise-shaping
 * tables. Two of the three fields come from the SPROM:
 *
 *   gainctx  = ((triso[core] + 4) << 1) + 2   -- the +2 is wl 7's
 *   hdr      = (elnagain[core] + 3) << 1      -- eLNA header
 *   lna1_idx = 0x02                           -- pinned by the stock driver
 *
 * lna1_idx is not read back from table 0x45 at 0x20 because that is written
 * three ops later, with fill_02, whose first element is that same 0x02.
 *
 * The core loop is the caller's; the stock driver emits this for every
 * silicon core, 2x2 boards included.
 *
 * The fields are b43_phy_ac_rxgains()'s: the archer-t5e has elnagain 4 in
 * rxgains2g and 3 in rxgains5g, and writes the header as 0x0e on 2.4 GHz
 * and 0x0c on 5 GHz; the R7000 writes 0x?6f9 and the header from its 5gh
 * fields from channel 100 up.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   10578-10621, 10738-10781, 10898-10941]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   6248-6291, 6408-6451, 6568-6611]
 */
static void b43_phy_ac_rxgain_init(struct b43_wldev *dev, unsigned int core)
{
	B43_AC_FN();
	static const u16 fill_07[10] = { 7, 7, 7, 7, 7, 7, 7, 7, 7, 7 };
	static const u16 fill_03[10] = { 3, 3, 3, 3, 3, 3, 3, 3, 3, 3 };
	static const u16 fill_02[10] = { 2, 2, 2, 2, 2, 2, 2, 2, 2, 2 };
	bool band_2g = b43_current_band(dev->wl) == NL80211_BAND_2GHZ;
	const struct ssbn_sprom_rxgains *rxgains = b43_phy_ac_rxgains(dev, core);
	u16 ps = (u16)(core * 0x0200);
	u16 ta = (u16)(0x0044 + core * 0x0020);
	u16 tb = (u16)(0x0045 + core * 0x0020);
	u16 gainctx = (u16)(((rxgains->triso[core] + 4) << 1) + 2);
	u16 hdr_val = (u16)((rxgains->elnagain[core] + 3) << 1);
	u16 lna1_idx = fill_02[0];
	u16 hdr_arr[2] = { hdr_val, hdr_val };

	/* bits 10 and 7:6 cleared, the rest as read: pmap #90 */
	b43_phy_write(dev,    0x073e + ps,
		      b43_phy_read_log(dev, 0x073e + ps) & ~0x04c0);
	b43_phy_maskset(dev,  0x06f9 + ps, (u16)~0x7f00,
			(u16)((gainctx << 8) & 0x7f00));
	b43_phy_maskset(dev,  0x06f9 + ps, (u16)~0x007f, lna1_idx & 0x007f);

	b43_actab_write_bulk(dev, ta, 0x0000, 16, 2, hdr_arr);
	/*
	 * wl 7.14's gain table setup (BCM4360, radio 2069): 0x2c on 5 GHz,
	 * 0x18 on 2.4 GHz; 0x1c there while its watchdog flag at pi_ac+0xe6a
	 * is set, which b43 does not model.
	 */
	b43_phy_write(dev,    0x173b, band_2g ? 0x0018 : 0x002c);
	b43_phy_write(dev,    0x1726, 0x000c);
	/* 2.4 GHz: 3, as the MacBook's wl leaves ch6; see the noise shaping. */
	b43_actab_write_bulk(dev, ta, 0x0020, 16, ARRAY_SIZE(fill_07),
			     band_2g ? fill_03 : fill_07);
	b43_actab_write_bulk(dev, tb, 0x0020, 16, ARRAY_SIZE(fill_02), fill_02);
}

/*
 * Whether this channel carries the radar-detection duty at all
 * (IEEE80211_CHAN_RADAR, set by the regulatory domain). The detector poll
 * depends on this alone.
 */
static bool b43_phy_ac_chan_has_radar_duty(struct b43_wldev *dev)
{
	return !!(dev->phy.chandef->chan->flags & IEEE80211_CHAN_RADAR);
}

/*
 * Whether the calibrations that transmit may run on this channel. They
 * drive the tone generator, and on a channel with the radar duty nothing may
 * transmit until the channel availability check has completed; mac80211
 * tells the driver when it has (see ac->cac_pending in phy_ac.h).
 *
 * The captures agree: PHY 0x0380 (tone generator command) and radio 0x0b22
 * are accessed on every cold segment from ch48 down and on none from ch52
 * up, while the hot sweep runs them at every channel. A 5250 MHz threshold
 * would fit the captures as well, but would wrongly suppress U-NII-3, which
 * has no radar duty and no capture.
 *
 * The CAC owner differs: wl runs its own inside the attach, mac80211 runs
 * it after tuning the hardware. On b43 the check has finished by the time
 * an AP comes up, so these run where the cold captures have them absent;
 * see docs/retrace-todo.md.
 */
static bool b43_phy_ac_may_calibrate_tx(struct b43_wldev *dev)
{
	if (!b43_phy_ac_chan_has_radar_duty(dev))
		return true;
	return !dev->phy.ac->cac_pending;
}

/*
 * The state the calibration block leaves, read back once it has run, so that
 * a run on a board can be put next to the stock driver's values for the same
 * board and channel.
 */
static void b43_phy_ac_cal_readback(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int c;

	if (!b43_cal_on(dev))
		return;

	b43_cal_report(dev, AC_CAL_TEMP_CAL, ac->temp_cal, ac->temp_cal_valid);
	B43_CAL_PEEK(dev, 1);
	for_each_set_bit(c, &ac->coremask, ac->num_cores) {
		u16 s = (u16)(c * 0x200);

		b43_cal_report(dev, AC_CAL_RXIQ_COMP, c,
			       b43_phy_read(dev, 0x06a0 + s),
			       b43_phy_read(dev, 0x06a1 + s));
	}
	B43_CAL_PEEK(dev, 0);
}

static void b43_phy_ac_pwr_report(struct b43_wldev *dev)
{
	const struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	struct b43_phy_ac *ac = dev->phy.ac;
	const struct b43_ppr *ppr = &ac->txpwr_ppr;
	bool g = b43_current_band(dev->wl) == NL80211_BAND_2GHZ;
	u32 v[1 + B43_PPR_CCK_RATES + B43_PPR_OFDM_RATES + B43_PPR_MCS_RATES];
	unsigned int bw, sb, c, i, n;

	if (!b43_cal_on(dev))
		return;

	bw = b43_ppr_bw(ac->cal_width);
	sb = b43_ppr_sprom_r11_subband(ac->cal_channel, ac->cal_width);

	b43_cal_report(dev, AC_CAL_TXPWR_TARGET, ac->txpwr_calc_ceiling,
		       ac->txpwr_maxp, b43_ppr_get_max(ppr), ac->pa5g_grp,
		       ac->thermal_throttled);

	for_each_set_bit(c, &ac->coremask, ac->num_cores) {
		const struct ssbn_sprom_core_pwr_info *pi =
			&sprom->core_pwr_info[c];
		const u16 *pa = g ? pi->pa2ga : &pi->pa5ga[ac->pa5g_grp * 3];
		u16 lut[128], sub[9];

		b43_phy_ac_est_pwr_lut(dev, c, ac->pa5g_grp, lut);
		for (i = 0; i < 8; i++)
			sub[i] = lut[i * 16];
		sub[8] = lut[127];
		b43_cal_report_vec16(dev, AC_CAL_TXPWR_CORE,
				     (const u32[]){ c, ac->txpwr_max[c],
					g ? pi->maxp2ga : pi->maxp5ga[sb],
					pa[0], pa[1], pa[2] }, 6,
				     sub, ARRAY_SIZE(sub));
	}

	/* The rev 11 loader fills the SISO rows only: the target is their max. */
	n = 0;
	v[n++] = bw;
	for (i = 0; i < B43_PPR_CCK_RATES; i++)
		v[n++] = ppr->cck[i];
	for (i = 0; i < B43_PPR_OFDM_RATES; i++)
		v[n++] = ppr->ofdm[bw][B43_PPR_SISO][i];
	for (i = 0; i < B43_PPR_MCS_RATES; i++)
		v[n++] = ppr->mcs[bw][B43_PPR_SISO][i];
	b43_cal_report_values(dev, AC_CAL_TXPWR_PPR, v, n);

	/* The per-rate offsets below the target, as the TX path writes them. */
	n = 0;
	v[n++] = ac->rate_po_cck;
	for (i = 0; i < ARRAY_SIZE(ac->rate_po_ofdm); i++)
		v[n++] = ac->rate_po_ofdm[i];
	for (i = 0; i < B43_PPR_MCS_RATES; i++)
		v[n++] = ac->rate_po_vht[bw][i];
	b43_cal_report_values(dev, AC_CAL_TXPWR_RATE_PO, v, n);

	B43_CAL_PEEK(dev, 1);
	b43_cal_report(dev, AC_CAL_TXPWR_REGS, b43_phy_read(dev, 0x0070),
		       b43_phy_read(dev, 0x0071), b43_phy_read(dev, 0x0072));
	for_each_set_bit(c, &ac->coremask, ac->num_cores) {
		u16 s = (u16)(c * 0x200);

		b43_cal_report(dev, AC_CAL_TXPWR_CORE_REGS, c,
			       b43_phy_read(dev, 0x0644 + s),
			       b43_phy_read(dev, 0x0645 + s),
			       b43_phy_read(dev, 0x0646 + s));
	}
	B43_CAL_PEEK(dev, 0);

	b43_cal_report(dev, AC_CAL_TXPWR_BOARD,
		       (u32)sprom->boardflags_hi << 16 | sprom->boardflags_lo,
		       (u32)sprom->boardflags2_hi << 16 | sprom->boardflags2_lo,
		       sprom->boardflags3, sprom->femctrl, sprom->txchain,
		       sprom->rxchain, sprom->antenna_gain_qdb[0],
		       sprom->antenna_gain_qdb[1]);
	b43_cal_report(dev, AC_CAL_TXPWR_PDOFF,
		       sprom->pdoffset40ma[0], sprom->pdoffset40ma[1],
		       sprom->pdoffset80ma[0], sprom->pdoffset80ma[1],
		       sprom->pdoffset2g40ma[0], sprom->pdoffset2g40ma[1],
		       sprom->pdoffset2g40mvalid, ac->chipctl_set);
}

/*
 * On a radar channel the bss-up is when the channel becomes available:
 * mac80211 tuned the hardware before the check, cfg80211 kept its timer,
 * and hostapd starts the AP on the same channel, where b43_op_config()
 * does not switch again. What the switch deferred starts here, which is
 * where the capture puts it: the AMT row restored and, three ops later,
 * the calibration block, between watchdog turns and detector polls.
 *
 * The check's duration is not the driver's: in the captures the restore
 * comes 62.9-76.4 s after the arm, always between two watchdog turns, an
 * event of the stack. The measure block and latch that go with it belong
 * here too, not to the surrounding watchdog turn.
 *
 * op_channel_calibrate() with cac_done, entered with the MAC suspended.
 * Nothing to do on a channel without the radar duty, where the switch
 * already calibrated.
 */
static void b43_phy_ac_bss_up(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;

	if (!ac->cac_pending) {
		b43_mac_enable(dev);
		return;
	}

	B43_AC_FN();
	ac->cac_pending = false;

	/*
	 * The bss-up opens its calibrations with b43_phy_ac_tempsense(), with
	 * the MAC suspended, right after the AMT row restore. The watchdog's
	 * reading has its own cadence; see b43_phy_ac_watchdog().
	 */
	if (b43_phy_ac_cal_reads_temp(dev))
		b43_phy_ac_tempsense(dev);
	b43_mac_enable(dev);

	if (!b43_phy_ac_calibrate(dev))
		return;

	/*
	 * The window latch and CRS block E close the calibrations but are not
	 * emitted here: the latch is the incoming sample,
	 * b43_phy_ac_noise_sample_done(), which brings block E with it, as
	 * after the first watchdog turn of a switch. Emitting the latch here
	 * too gives two where the stock driver has one.
	 */
	ac->crs_update_pending = true;
}

/*
 * The calibrations after the channel setup, b43_phy_ac_calibrate(), and
 * the tail that follows them.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   14968-36041]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   10382-28591]
 */
static void b43_phy_ac_post_switch_calibrations(struct b43_wldev *dev)
{
	B43_AC_FN();
	/*
	 * Entered with the MAC enabled and the classifier in WAITED mode
	 * (MAC_EN | RX_OFDM | RX_WAITED); cal_idle_tssi() sets CLIP_ALL_DIS
	 * and suspends the MAC itself. RX_WAITED is the minimum precondition,
	 * and CCA_RESET is incompatible with any radio operation.
	 */
	B43_PHY_AC_REQUIRE(dev,
			   B43_PHY_AC_STATE_RX_WAITED,
			   B43_PHY_AC_STATE_CCA_RESET);

	/*
	 * The whole procedure transmits, so where b43_phy_ac_may_calibrate_tx()
	 * says no none of it runs, and b43_phy_ac_bss_up() runs it once the
	 * check completes. The gate is on the whole because the captures show
	 * it so: on cold05 (ch52/20) the port's surplus was a single run of
	 * 1714 ops from here to the end of cal_restore(), bounded on both
	 * sides by matched ops. The registers only one phase touches (OBJ
	 * 0x00b8, PHY 0x0640/0x0840, 0x0211, 0x040f = 0x09ff of
	 * cal_restore(), table 0x000e, the IQ coefficient tables, the
	 * radio IQ-cal registers) are present on every cold segment below 5250
	 * MHz and absent on all above. On the hot sweep, with the check long
	 * done, all of it runs everywhere.
	 *
	 * cal_restore() being inside the gate also means the coefficients
	 * it saves for b43_phy_ac_down() keep a previous bring-up's values, as
	 * in the stock driver.
	 */
	if (!b43_phy_ac_may_calibrate_tx(dev)) {
		b43_phy_ac_post_bringup_tail(dev);
		return;
	}

	if (!b43_phy_ac_calibrate(dev))
		return;
	b43_phy_ac_post_bringup_tail(dev);
}


/*
 * The TX power adjust that follows a channel switch.
 *
 * b43 reaches it from b43_op_config() through b43_phy_txpower_check() and
 * the txpower_adjust_work, after b43_switch_channel() has returned and the
 * core has written the BSS configuration. The boundary is in the data: the
 * last op of the switch is the basic-rate map, the first of this one the
 * PLCP, with the core's BSS block in between.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   13665-14082]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   9295-9714]
 */
static void b43_phy_ac_txpwr_adjust(struct b43_wldev *dev)
{
	B43_AC_FN();
	struct b43_phy_ac *ac = dev->phy.ac;
	u16 gate;

	b43_cal_begin(dev, B43_CAL_TXPWR);

	/*
	 * This pass takes the 20-in-40/80 cap of the primary channel on the
	 * operating row, and the legacy rates their 20 MHz limit; the pass
	 * after it goes back to the channel's own numbers.
	 */
	if (b43_phy_ac_locale_20in_ceiling(ac)) {
		ac->txpwr_pass2 = true;
		b43_phy_ac_txpwr_recalc(dev);
	}

	b43_phy_ac_bss_cc_update(dev, B43_PHY_AC_CHAIN_TXPWR);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BEACPWROFF_AC,
			b43_phy_ac_beacon_phyctl1(dev, B43_PHY_AC_CHAIN_TXPWR));
	b43_shm_write16(dev, B43_SHM_SHARED, 0x00d0, 0x0000);

	/* Second pass of the twelve-rate loop. */
	b43_phy_ac_chainmask_block(dev, B43_PHY_AC_CHAIN_TXPWR);
	b43_phy_ac_prb_rsp_rate_po(dev, B43_PHY_AC_CHAIN_TXPWR);
	gate = b43_phy_ac_tbl_write_lock(dev);

	/*
	 * Second txpwrctrl_setup(), the same sequence op for op: the LUT comes
	 * from the same SPROM coefficients and the ppr values are unchanged.
	 */
	b43_phy_ac_txpwrctrl_setup(dev, 5000 + 5 * ac->cal_channel);

	/*
	 * Then the AFE gain registers, whose gain word is absent on a first
	 * bring-up.
	 */
	b43_phy_ac_tbl_write_unlock(dev, gate);
	b43_phy_ac_afe_gain_regs(dev, !(dev->phy.ac->status_mask &
				       B43_PHY_AC_STATE_FIRST_BRINGUP));

	if (ac->txpwr_pass2) {
		ac->txpwr_pass2 = false;
		b43_phy_ac_txpwr_recalc(dev);
	}
	b43_phy_ac_pwr_report(dev);
}

/*
 * Saved by tempsense_radio_setup(), restored by tempsense_radio_restore(),
 * in the stock driver's order.
 */
static const u16 b43_phy_ac_tempsense_radio_regs[7] = {
	0x016e, 0x000e, 0x0161, 0x0017, 0x015f, 0x0024, 0x0025,
};

/*
 * Radio side of one chain: read the seven registers above, then nine
 * masksets, each a MOD/RD/WR triplet in the trace -- 7 + 9 * 3 ops.
 */
static void b43_phy_ac_tempsense_radio_setup(struct b43_wldev *dev, u8 core)
{
	B43_AC_FN();
	u16 s = (u16)(core * 0x200);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_tempsense_radio_regs); i++)
		dev->phy.ac->tempsense_radio_saved[core][i] =
			b43_radio_read(dev,
				       b43_phy_ac_tempsense_radio_regs[i] + s);

	b43_radio_maskset(dev, 0x0161 + s, (u16)~0x4000, 0x4000);
	b43_radio_maskset(dev, 0x000e + s, (u16)~0x0001, 0x0001);
	b43_radio_maskset(dev, 0x0161 + s, (u16)~0x1000, 0x1000);
	b43_radio_maskset(dev, 0x0017 + s, (u16)~0x0001, 0x0001);
	b43_radio_maskset(dev, 0x0017 + s, (u16)~0x0002, 0x0000);
	b43_radio_maskset(dev, 0x015f + s, (u16)~0x2000, 0x2000);
	b43_radio_maskset(dev, 0x0025 + s, (u16)~0x03ff, 0x0091);
	b43_radio_maskset(dev, 0x015f + s, (u16)~0x4000, 0x4000);
	b43_radio_maskset(dev, 0x0024 + s, (u16)~0x0700, 0x0300);
}

static void b43_phy_ac_tempsense_radio_restore(struct b43_wldev *dev, u8 core)
{
	B43_AC_FN();
	u16 s = (u16)(core * 0x200);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_tempsense_radio_regs); i++)
		b43_radio_write(dev, b43_phy_ac_tempsense_radio_regs[i] + s,
				dev->phy.ac->tempsense_radio_saved[core][i]);
}

/*
 * One chain's measurement: arm the sampler on the chain (0x0394 = 0x0110 |
 * core), then four configurations of bits 1 and 2 of radio 0x?00e, each
 * through its gate on 0x?16e and followed by eight reads of PHY 0x0013. The
 * step order is fixed. What the bits select is not established: the reading
 * is in the difference between the steps with bit 1 set and clear, and bit
 * 2 moves it by a few LSB.
 */
static void b43_phy_ac_tempsense_chain(struct b43_wldev *dev, u8 core)
{
	B43_AC_FN();
	static const struct { u16 bit1, bit2; } step[4] = {
		{ 0x0002, 0x0000 },
		{ 0x0000, 0x0000 },
		{ 0x0002, 0x0004 },
		{ 0x0000, 0x0004 },
	};
	u16 s = (u16)(core * 0x200);
	unsigned int k, i;
	u16 r0393;

	/* wl sets bit 15 on the value read (pmap, #90) */
	r0393 = b43_phy_read(dev, 0x0393);
	b43_phy_write(dev, 0x0394, (u16)(0x0110 | core));
	b43_phy_write(dev, 0x0393, r0393 | 0x8000);

	for (k = 0; k < ARRAY_SIZE(step); k++) {
		b43_radio_maskset(dev, 0x016e + s, (u16)~0x0002, 0x0002);
		b43_radio_maskset(dev, 0x000e + s, (u16)~0x0002, step[k].bit1);
		b43_radio_maskset(dev, 0x016e + s, (u16)~0x0001, 0x0001);
		b43_radio_maskset(dev, 0x000e + s, (u16)~0x0004, step[k].bit2);
		udelay(10);
		for (i = 0; i < 8; i++)
			dev->phy.ac->tempsense_samples[core][k][i] =
				b43_phy_read_log(dev, 0x0013);
	}
}

/*
 * Temperature sense: a four-step measurement on every wired chain, with the
 * chain's RX gain block and radio in a measurement configuration and put
 * back at the end; on all 100 blocks of the two cold sweeps every register a
 * chain drives is restored to the value read at the head.
 *
 * Three sites run it, with the MAC suspended: before the full calibration
 * (b43_phy_ac_op_channel_calibrate() when the channel is available at once,
 * b43_phy_ac_bss_up() after the availability check, where brcmsmac's
 * PHY_PERICAL_UP_BSS reads the temperature) and from the watchdog every
 * b43_phy_ac_temps_period() turns, after the SROM's temps_period (10 s on
 * the d6220, 5 s on the tg789vac). The reading drifts with the device's
 * thermal state.
 *
 * The bss-up reading is not unconditional: the tg789vac skips it on one of
 * 40 cold segments, and nothing in the trace tells that cycle apart; see
 * "Tempsense at bss-up" in docs/retrace-todo.md.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   14407-14966, 32820-33379, 35466-36025]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   9821-10380, 27216-27775]
 */
static void b43_phy_ac_tempsense(struct b43_wldev *dev)
{
	B43_AC_FN();
	struct b43_phy_ac *ac = dev->phy.ac;
	struct b43_phy_ac_meas_ctl ctl;
	u16 gate, gate_meas;
	unsigned int c, i;

	b43_cal_begin(dev, B43_CAL_TEMP);
	B43_PHY_AC_REQUIRE(dev,
			   B43_PHY_AC_STATE_RX_WAITED | B43_PHY_AC_STATE_RX_OFDM,
			   B43_PHY_AC_STATE_RX_CCK | B43_PHY_AC_STATE_CLIP_ALL_DIS |
			   B43_PHY_AC_STATE_CCA_RESET | B43_PHY_AC_STATE_MAC_EN);

	gate = b43_phy_read(dev, B43_PHY_AC_REG_TBL_WRITE_GATE);
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0040, 0);
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0080, 0);
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0100, 0);

	for_each_set_bit(c, &ac->coremask, ac->num_cores)
		b43_phy_ac_rx_gain_regs_program(dev, c);
	for_each_set_bit(c, &ac->coremask, ac->num_cores)
		b43_phy_ac_tempsense_radio_setup(dev, c);

	gate_meas = b43_phy_read(dev, B43_PHY_AC_REG_TBL_WRITE_GATE);
	b43_phy_ac_meas_ctl_save(dev, &ctl);
	b43_phy_ac_rxgain_perchan_tail(dev);

	for_each_set_bit(c, &ac->coremask, ac->num_cores)
		b43_phy_ac_tempsense_chain(dev, c);

	b43_phy_write(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, gate);
	for_each_set_bit(c, &ac->coremask, ac->num_cores) {
		u16 s = (u16)(c * 0x200);

		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_rxgain_regs); i++)
			b43_phy_write(dev, b43_phy_ac_rxgain_regs[i] + s,
				      ac->rxgain_saved[c][i]);
	}
	for_each_set_bit(c, &ac->coremask, ac->num_cores)
		b43_phy_ac_tempsense_radio_restore(dev, c);

	b43_phy_ac_tbl_write_gate(dev, true);
	b43_phy_ac_meas_ctl_restore(dev, &ctl);
	b43_phy_ac_tbl_write_unlock(dev, gate_meas);
	b43_phy_ac_temp_update(dev);
}

/*
 * The temperature of the last reading. The samples are 12-bit two's
 * complement; on each chain the thermal signal is
 * ((step 1 - step 0) + (step 3 - step 2)) / 2 over the eight-sample means,
 * and the chains are averaged. On an RT-AC56U's BCM4352 under wl 6.30.163,
 * 63 `wl phy_tempsense` calls traced one by one between 42 and 53 deg C
 * give 1/15 deg C a count, 117 at zero, rounded: that reproduces 58 of
 * them exactly and the rest within one degree. The agcombo BCM4360's warm
 * points (-936 at 54, -905 at 56) lie within a degree of the same line
 * (docs/tempsense-wiring-evidence.md). Outside 42-56 deg C it is an
 * extrapolation.
 */
static void b43_phy_ac_temp_update(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	const u16 (*smp)[8];
	int sum = 0, n = 0;
	unsigned int c, k, i;

	for_each_set_bit(c, &ac->coremask, ac->num_cores) {
		int m[4] = { 0 };

		smp = ac->tempsense_samples[c];
		for (k = 0; k < 4; k++)
			for (i = 0; i < 8; i++)
				m[k] += sign_extend32(smp[k][i], 11);
		b43_cal_report(dev, AC_CAL_TEMP_SUMS, c, m[0], m[1], m[2], m[3]);
		sum += (m[1] - m[0]) + (m[3] - m[2]);
		n++;
	}
	if (!n)
		return;
	/* sum is 16 times the signal per chain. */
	ac->temp = DIV_ROUND_CLOSEST(sum, 16 * 15 * n) + 117;
	ac->temp_valid = true;
	b43_cal_report(dev, AC_CAL_TEMP, sum, n, ac->temp);
}

/*
 * How far the temperature may move from the last calibration's before the
 * watchdog runs the calibrations again: the SROM's phycal_tempdelta in
 * deg C, none when it is 0 (b43_phy_ac_cal_reads_temp()), and 40 above 64,
 * which takes in 255, unprogrammed. That is the rule of the D6220's wl
 * (wlc_phy_read_tempdelta_settings() in its wl.o), and the 40 the
 * DSL-3580L's wl reports for its 255 through `wl phycal_tempdelta`.
 */
static int b43_phy_ac_temp_delta(struct b43_wldev *dev)
{
	u8 d = dev->dev->bus_sprom->phycal_tempdelta;

	return d > 64 ? 40 : d;
}

/* Record the last reading as the temperature of the completed calibration. */
static void b43_phy_ac_temp_cal_mark(struct b43_phy_ac *ac)
{
	ac->temp_cal = ac->temp;
	ac->temp_cal_valid = ac->temp_valid;
}

static bool b43_phy_ac_temp_recal_due(struct b43_wldev *dev)
{
	const struct b43_phy_ac *ac = dev->phy.ac;
	int delta = b43_phy_ac_temp_delta(dev);

	return delta && ac->temp_valid && ac->temp_cal_valid &&
	       abs(ac->temp - ac->temp_cal) >= delta;
}

/*
 * Whether a full calibration opens with a temperature reading: when
 * phycal_tempdelta is set, as brcmsmac does for the N-PHY on the bss-up
 * (PHY_PERICAL_UP_BSS). The captures agree on both calibrations that open
 * with one: the tg789vac (phycal_tempdelta=0 in NVRAM) reads on the 39
 * segments captured with `wl phycal_tempdelta 40` and skips both readings
 * on the four without; the d6220, the DSL-3580L and the agcombo (255 in
 * NVRAM) always read.
 *
 * 255 is the unprogrammed value, and the DSL-3580L reports 40 through
 * `wl phycal_tempdelta` with 255 in NVRAM; whether 40 is the driver's
 * default or set by its userspace is unverified. Only zero against non-zero
 * matters here.
 */
static bool b43_phy_ac_cal_reads_temp(struct b43_wldev *dev)
{
	return dev->dev->bus_sprom->phycal_tempdelta != 0;
}

/*
 * channel_calibrate: the calibrations that close a channel switch, run by
 * b43_op_config() in place of its final mac_enable. The temperature reading
 * needs the MAC suspended and the calibrations after it need it running,
 * so the enable sits between the two, where the stock driver emits it
 * (cold01 #14406-#14968, checked with annotate_enables.py). On a channel
 * with the radar duty it also starts the detector poll
 * (b43_phy_ac_radar_work()), which requeues itself while dev->radar_arm
 * holds: every tune passes here, and only a tune changes dev->radar_arm.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   14407-36041]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   9821-28591]
 */
static void b43_phy_ac_op_channel_calibrate(struct b43_wldev *dev,
					    bool cac_done)
{
	if (cac_done) {
		b43_phy_ac_bss_up(dev);
		return;
	}
	B43_AC_FN();
	if (dev->radar_arm)
		ieee80211_queue_delayed_work(dev->wl->hw, &dev->phy.work,
				msecs_to_jiffies(B43_RADAR_POLL_MS));
	if (b43_phy_ac_cal_reads_temp(dev)) {
		B43_AC_BLOCK(dev, "tempsense");
		b43_phy_ac_tempsense(dev);
	}
	b43_mac_enable(dev);
	B43_AC_BLOCK(dev, "post_switch_calibrations");
	b43_phy_ac_post_switch_calibrations(dev);
}

/*
 * Read the RF-chain inventory into ac->{num_cores, coremask}.
 *
 * Called from both op_init and op_software_rfkill, since b43_phy_init()
 * calls software_rfkill(false) before ops->init; a no-op once num_cores is
 * set.
 *
 * num_cores is the physical core count from PHY 0x000b, 3 on the 4352 and
 * the 4360 alike, and bounds every per-core access: touching a core past it
 * hangs the device. coremask is the chains wired to the front end, the
 * board's RX chains (b43_board_chains()): 0x3 on the 4352, whose core 2 is
 * present but unconnected, 0x7 on the 4360. Per-core loops follow one or
 * the other as the stock driver does.
 */
static void b43_phy_ac_probe_cores(struct b43_wldev *dev)
{
	B43_AC_FN();
	struct b43_phy_ac *ac = dev->phy.ac;
	u8 rx, tx;

	if (ac->num_cores)
		return;

	ac->num_cores = b43_phy_read(dev, 0x000b) & 0x07;
	if (ac->num_cores > B43_PHY_AC_MAX_CORES)
		ac->num_cores = B43_PHY_AC_MAX_CORES;

	b43_board_chains(dev, &rx, &tx);
	ac->coremask = rx;

	b43dbg(dev->wl, "phy-ac: num_cores=%u coremask=0x%lx\n",
	       ac->num_cores, ac->coremask);
}

/*
 * Pre-op_init analog front end, after the radio bring-up
 * (op_software_rfkill): pdet and the per-core RF front-end gates, so that
 * init_regs and the first channel_setup see a settled analog state. The
 * stock driver does it again inside channel_setup.
 *
 * pdet is the short form (no 0x0358 trio). Per core: PHY 0x0?29/0x0?21
 * bit 12, RAD 0x0?33 nibble -> 0x4000. Closes with PHY 0x01b0 bit 15.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   1202-1234]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   568-600]
 */
static void b43_phy_ac_pre_init_frontend(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int core, num_cores = dev->phy.ac->num_cores;

	b43_phy_ac_set_pdet_on_reset(dev, false);

	for (core = 0; core < num_cores; core++) {
		u16 stride = (u16)(core * 0x200);

		b43_phy_maskset(dev, 0x0729 + stride, (u16)~0x1000, 0x1000);
		b43_phy_maskset(dev, 0x0721 + stride, (u16)~0x1000, 0x1000);
		b43_radio_maskset(dev, 0x0033 + stride, (u16)~0xf000, 0x4000);
	}

	b43_phy_maskset(dev, 0x01b0, (u16)~0x8000, 0x8000);

	/* The stock driver reads PHY 0x0000 here, before the PMU regctl. */
	b43_phy_read_log(dev, 0x0000);
}

/*
 * The seven MHF clears the stock driver emits twice during a cold attach:
 * in the analog-on preamble, and again after the two MHF sets further on.
 * What the bits mean is unknown; this is transcribed.
 */
static void b43_phy_ac_mhf_bringup_clears(struct b43_wldev *dev)
{
	b43_mhf_maskset(dev, 0, (u16)~0x0010, 0);
	b43_mhf_maskset(dev, 1, (u16)~0x0100, 0);
	b43_mhf_maskset(dev, 2, (u16)~0x2000, 0);
	b43_mhf_maskset(dev, 1, (u16)~0x0200, 0);
	b43_mhf_maskset(dev, 2, (u16)~0x1504, 0);
	b43_mhf_maskset(dev, 2, (u16)~0x1000, 0);
	b43_mhf_maskset(dev, 4, (u16)~0x0006, 0);
}

/*
 * PHY attach/init entry (.init op). Each step carries its own capture range
 * on its own function. The first op on the wire is the num_cores read, the
 * last the trailing PMU regctl/GPIO pair.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   1202-5006]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   568-676]
 */
static int b43_phy_ac_op_init(struct b43_wldev *dev)
{
	B43_AC_FN();
	dev->phy.ac->tuned = false;
	if (dev->dev->bus_type != B43_BUS_BCMA) {
		b43err(dev->wl, "AC-PHY is supported only on BCMA bus!\n");
		return -EOPNOTSUPP;
	}

	if (dev->dev->chip_id != 0x4352 && dev->dev->chip_id != 0x4360) {
		b43err(dev->wl,
		       "AC-PHY: chip 0x%04x not in the implemented acphychipid dispatch {0x4352,0x4360}\n",
		       dev->dev->chip_id);
		return -EOPNOTSUPP;
	}

	/*
	 * PLLCTL3 is set before this runs, and its value depends on the board
	 * more than on the chip: the DSL-3580L (4352) only reads the PLL, the
	 * D6220 (4352) and the agcombo (4360) write 0xc31 and 0x100e early.
	 * 0x00133333 is the DSL's, not the 4352's, so it is only logged: there
	 * is no sound condition to refuse on.
	 */
	{
		u32 pllctl3 = bcmn_chipco_pll_read(&dev->dev->bdev->bus->drv_cc,
						   BCMN_CC_PMU_PLL_CTL3);
		b43dbg(dev->wl, "AC-PHY: PLLCTL3 = 0x%08x on op_init entry\n",
		       pllctl3);
	}

	B43_AC_BLOCK(dev, "probe_cores");
	b43_phy_ac_probe_cores(dev);

	/*
	 * Analog front end, run by the stock driver between the radio bring-up
	 * and op_init proper, before the PMU regctl strobe.
	 */
	B43_AC_BLOCK(dev, "pre_init_frontend");
	b43_phy_ac_pre_init_frontend(dev);

	/*
	 * PMU regctl chip-dependent field [24:20] (0x1 on 4352, 0x2 on 4360)
	 * and GPIO.CTL clear. The PLLCTL2/3 writes and the regctl 0x2 strobe of
	 * this window are in bcmn_pmu_{pll,resources}_init.
	 */
	B43_AC_BLOCK(dev, "pmu_regctl_gpio");
	if (dev->dev->chip_id == 0x4360)
		bcmn_chipco_regctl_maskset(&dev->dev->bdev->bus->drv_cc, 0, ~0x01f00000, 0x200000);
	else
		bcmn_chipco_regctl_maskset(&dev->dev->bdev->bus->drv_cc, 0, ~0x01f00000, 0x100000);

	bcmn_chipco_gpio_control(&dev->dev->bdev->bus->drv_cc, 0xffff, 0);

	B43_AC_BLOCK(dev, "mode_init");
	b43_phy_ac_mode_init(dev);

	/*
	 * tables_init runs on a first bring-up only: its rows are PHY constants
	 * or PAPD state a warm cycle must not clear. The ids it writes that
	 * appear in a warm capture (0x04, 0x40, 0x42, 0x60, 0x62) come from
	 * txpwrctrl_setup() and the RX-IQ path; the first table select of a
	 * warm cycle is id 0x0a.
	 */
	if (dev->phy.do_full_init) {
		B43_AC_BLOCK(dev, "tables_init");
		b43_phy_ac_tables_init(dev);
	}

	B43_AC_BLOCK(dev, "init_regs");
	b43_phy_ac_init_regs(dev);

	if (dev->phy.do_full_init)
		dev->phy.ac->status_mask |= B43_PHY_AC_STATE_FIRST_BRINGUP;
	else
		dev->phy.ac->status_mask &= ~B43_PHY_AC_STATE_FIRST_BRINGUP;

	/*
	 * No trailing mac_suspend: the MAC is already disabled here, so it
	 * would only raise the refcount, and the suspend/enable pairs of
	 * op_switch_channel(), which b43_phy_init() calls next, would all
	 * become no-ops.
	 */
	return 0;
}

/*
 * Program the PHY analog front-end bank (the AFE_C1 registers at +0x1000,
 * 0x1720-0x173e) for @mode; see enum b43_phy_ac_afe_mode.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   554-561, 573-580, 1262-1265, 36531-36538]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   628-631, 29073-29080]
 */
static void b43_phy_ac_enable_afe(struct b43_wldev *dev,
				  enum b43_phy_ac_afe_mode mode)
{
	B43_AC_FN();
	switch (mode) {
	case B43_PHY_AC_AFE_OFF:
		b43_phy_write(dev, 0x173e, 0x0000);
		b43_phy_write(dev, 0x1739, 0x0000);
		b43_phy_write(dev, 0x173a, 0x0000);
		b43_phy_write(dev, 0x1725, 0x1fff);
		b43_phy_write(dev, 0x1729, 0x0000);
		b43_phy_write(dev, 0x1721, 0xffff);
		b43_phy_write(dev, 0x1728, 0x0000);
		b43_phy_write(dev, 0x1720, 0x03ff);
		dev->phy.ac->status_mask |= B43_PHY_AC_STATE_AFE_OFF;
		break;
	case B43_PHY_AC_AFE_ON:
		b43_phy_write(dev, 0x1728, 0x0080);
		b43_phy_write(dev, 0x1720, 0x0180);
		b43_phy_write(dev, 0x1729, 0x0000);
		b43_phy_write(dev, 0x1721, 0x5000);
		dev->phy.ac->status_mask &= ~B43_PHY_AC_STATE_AFE_OFF;
		break;
	}
}

/*
 * The analog arm: the AFE bank, the chan-select bit and the 0x0417/0x0416
 * pair, in that order.
 *
 * Three sites emit it, differing only in the pair: the entry of
 * b43_phy_ac_switch_analog_once() and its cold tail put back what the entry
 * saved, the bss-up step at the end of b43_phy_ac_cal_restore() writes
 * 0x0000 and 0x0001 (26 cold and 51 of 52 warm segments).
 */
static void b43_phy_ac_afe_arm(struct b43_wldev *dev,
			       enum b43_phy_ac_afe_mode mode,
			       u16 v417, u16 v416)
{
	b43_phy_ac_enable_afe(dev, mode);
	b43_phy_maskset(dev, B43_PHY_AC_RFCTL_CMD, (u16)~0x0002, 0);
	b43_phy_write(dev, 0x0417, v417);
	b43_phy_write(dev, 0x0416, v416);
}

/*
 * regctl 0 bit 1 is a PMU resource request that the 7.14 drivers keep
 * raised while the radio is powered down: raised right after the radio
 * power-down at the end of the attach and of every `wl down` (0x0416 = 1),
 * dropped at the start of the next bring-up, before the radio comes up, on
 * the 4352 and the 4360 alike. 6.30.102 never writes it. The bit cannot be
 * read back, so its state is tracked.
 */
static void b43_phy_ac_pmu_req(struct b43_wldev *dev, bool on)
{
	struct bcmn_drv_cc *cc = &dev->dev->bdev->bus->drv_cc;

	bcmn_chipco_regctl_maskset(cc, 0x0000, ~0x00000002u,
				   on ? 0x00000002u : 0x00000000u);
	if (on)
		dev->phy.ac->status_mask |= B43_PHY_AC_STATE_PMU_REQ;
	else
		dev->phy.ac->status_mask &= ~B43_PHY_AC_STATE_PMU_REQ;
}

/*
 * Whether the cold preamble is due on this entry into switch_analog().
 *
 * b43 calls switch_analog(dev, true) from four sites: the attach reset
 * (right after b43_phy_allocate()), the core-init reset, b43_chip_init()
 * and b43_phy_init(). The stock driver splits the preamble between its
 * attach and its first up: the attach reset takes the first part (see
 * b43_phy_ac_op_switch_analog()), and one of the other three the rest.
 *
 * That one is the first entry with a channel: b43_phy_init() points
 * phy->chandef at the hardware config right before switch_analog(), and
 * nothing sets it earlier. The state bit keeps later entries out;
 * op_prepare_structs() clears it on every ifconfig up. Cold, this picks the
 * b43_phy_init() entry, warm the b43_chip_init() one, the same position in
 * the op stream.
 */
static bool b43_phy_ac_cold_preamble_due(struct b43_wldev *dev)
{
	if (!dev->phy.do_full_init)
		return false;
	if (dev->phy.ac->status_mask & B43_PHY_AC_STATE_COLD_PREAMBLE)
		return false;
	if (!dev->phy.chandef || !dev->phy.chandef->chan)
		return false;
	return true;
}

/*
 * The end of the stock attach: the PMU resource request goes up, and stays
 * up until b43_phy_ac_cold_mac_preamble() in the first bring-up; three host
 * flags reach the shadow only.
 */
static void b43_phy_ac_attach_mac_preamble(struct b43_wldev *dev)
{
	B43_AC_FN();

	b43_phy_ac_pmu_req(dev, true);

	b43_mhf_maskset(dev, 2, (u16)~0x0040, 0);
	b43_mhf_maskset(dev, 3, (u16)~0x0040, 0x0040);
	b43_mhf_maskset(dev, 3, (u16)~0x0040, 0x0040);
}

/*
 * Host-flag preamble of a cold bring-up, up to the release of the PMU
 * request raised at attach. The stock driver interleaves it with core work
 * b43 does from main.c on its own schedule: the MACCONTROL write of each
 * core reset, the PSM jump and start around the ucode upload, and the GPOUT
 * clear and GPIO setup of b43_gpio_init(). Those stay out of the PHY: this
 * runs after the ucode is up, and a PSM_JMP0 would restart it.
 */
static void b43_phy_ac_cold_mac_preamble(struct b43_wldev *dev)
{
	B43_AC_FN();

	B43_AC_CORE_SITE(dev, CORE_RESET);

	b43_mhf_maskset(dev, 4, (u16)~0x0080, 0x0080);
	B43_AC_CORE_SITE(dev, CORE_RESET);
	B43_AC_CORE_SITE(dev, CORE_RESET);
	/*
	 * From here on a HOSTFn change reaches the cell: the slot 4 write above
	 * leaves no OBJ.WR, the slot 0 write below does.
	 */
	dev->mhf_hold = false;
	b43_mhf_maskset(dev, 0, (u16)~0x0100, 0x0100);
	B43_AC_CORE_SITE(dev, CORE_RESET);

	/*
	 * Second write of the radar pulse threshold, only on channels with the
	 * radar duty: one write on ch36-48 and ch144-165, three from ch52 to
	 * ch140, on all 43 segments. The third is in the channel-setup tail,
	 * which no site here emits; see docs/retrace-todo.md.
	 */
	if (b43_phy_ac_chan_has_radar_duty(dev))
		b43_phy_ac_radar_thresh(dev);

	b43_phy_ac_pmu_req(dev, false);

	B43_AC_CORE_SITE(dev, UCODE_LOAD);
	b43_phy_ac_mhf_bringup_clears(dev);
	B43_AC_CORE_SITE(dev, UCODE_START);
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   528-583]
 */
static void b43_phy_ac_switch_analog_once(struct b43_wldev *dev, bool on,
					  bool cold)
{
	B43_AC_FN();
	u16 saved_417, saved_416;

	/*
	 * Only the cold entry, the attach reset, emits anything: the stock
	 * driver arms the AFE in its attach, 2.3 s before its up on cold01, and
	 * in the cold capture the AFE_ON bank appears three times, twice in
	 * this entry and once at bss-up. An emitting entry would also re-read
	 * the ten save registers each time.
	 *
	 * Nor is anything emitted on the way down: over 26 insmod/up/down/rmmod
	 * cycles there is no PHY, RAD or TBL op between the last PHY op and the
	 * rmmod, and the power-down bank appears once per cycle, from
	 * b43_phy_ac_mode_init(). b43_wireless_core_exit() must not touch the
	 * front end.
	 */
	if (!cold)
		return;

	/*
	 * The generic b43_phyop_switch_analog_generic() writes B43_MMIO_PHY0
	 * (0x3e6), which the stock driver never touches; like the N, HT and LCN
	 * PHYs, the AC drives its own analog front end.
	 *
	 * The unit is save, AFE bank, restore, twice back to back at the top of
	 * a cold attach: ten reads, the AFE bank on the override page, then
	 * chan-select bit 1 cleared and 0x0417/0x0416 put back. The first five
	 * reads are the registers the bank then masks through the 0x17xx
	 * override page (0x1739/0x173a/0x1725/0x1729/0x1721). Only 0x0417 and
	 * 0x0416 are restored. In pmap's runs (#90) the bank's 0x17xx writes
	 * stay constant with the reads changed and the attach writes none of
	 * the seven 0x07xx registers; the 0x17xx values derived from
	 * 0x0725/0x073a are b43_phy_ac_mode_init()'s. Whether a later write
	 * puts one of the seven back cannot be told from the later reads.
	 */
	b43_phy_read_log(dev, B43_PHY_AC_AFE_C1_OVER);
	b43_phy_read_log(dev, 0x073a);
	b43_phy_read_log(dev, B43_PHY_AC_AFE_C1);
	b43_phy_read_log(dev, 0x0729);
	b43_phy_read_log(dev, 0x0721);
	b43_phy_read_log(dev, 0x0728);
	b43_phy_read_log(dev, 0x0720);
	b43_phy_read_log(dev, B43_PHY_AC_RFCTL_CMD);
	saved_417 = b43_phy_read_log(dev, 0x0417);
	saved_416 = b43_phy_read_log(dev, 0x0416);

	b43_phy_ac_afe_arm(dev, on ? B43_PHY_AC_AFE_OFF : B43_PHY_AC_AFE_ON,
			   saved_417, saved_416);

	/*
	 * The radar pulse threshold, right after the unit above and before the
	 * MHF block and the second copy of the unit. One op on that register in
	 * the cold preamble of both boards, 0x0f00 on the 4352 and the 4360
	 * alike. A later bring-up of the d6220 does not touch 0x02e4. The
	 * 0x0800 set_channel writes on the 4360 is a different site.
	 */
	b43_phy_ac_radar_thresh(dev);

	/*
	 * Tail of the preamble: the seven MHF clears, then the second copy of
	 * the AFE bank and the triplet, reusing the values saved above.
	 *
	 * The cold-only gate for 0x02e4 is backed by the d6220's down-to-up
	 * path not emitting it; for the MHF clears it is by analogy, since the
	 * down-to-up captures start after this phase.
	 */
	b43_phy_ac_mhf_bringup_clears(dev);

	b43_phy_ac_afe_arm(dev, B43_PHY_AC_AFE_OFF, saved_417, saved_416);
}

/*
 * The analog block, once per entry.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   528-645]
 */
static void b43_phy_ac_op_switch_analog(struct b43_wldev *dev, bool on)
{
	bool attach = on && !dev->phy.ac->attach_preamble_done;

	B43_AC_FN();
	b43_phy_ac_switch_analog_once(dev, on, attach);

	if (attach) {
		b43_phy_ac_attach_mac_preamble(dev);
		dev->phy.ac->attach_preamble_done = true;
	} else if (on && b43_phy_ac_cold_preamble_due(dev)) {
		b43_phy_ac_cold_mac_preamble(dev);
		dev->phy.ac->status_mask |= B43_PHY_AC_STATE_COLD_PREAMBLE;
	}
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   691-1201, 36045-36542]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   72-567, 28595-29084]
 */
static void b43_phy_ac_op_software_rfkill(struct b43_wldev *dev, bool blocked)
{
	B43_AC_FN();
	if (dev->dev->chip_id != 0x4352 && dev->dev->chip_id != 0x4360) {
		b43err(dev->wl,	"AC-PHY: chip 0x%04x not in the implemented {0x4352,0x4360}\n",
			dev->dev->chip_id);
		return;
	}

	if (dev->phy.radio_ver != 0x2069) {
		b43err(dev->wl,	"AC-PHY: radio unsupported: 0x%04x \n", dev->phy.radio_ver);
		return;
	}

	/*
	 * RF blocked is the PHY half of `wl down`: b43_phy_exit() calls this
	 * from b43_wireless_core_exit(), and the stock down phase is one
	 * contiguous burst ending with the AFE_OFF bank and the PMU release,
	 * all of b43_phy_ac_down(). switch_analog(false), which b43 calls after
	 * it, has nothing left to emit, matching the capture.
	 */
	if (blocked) {
		b43_phy_ac_down(dev);
		return;
	}

	/*
	 * The stock driver never powers the radio up with the PMU request
	 * raised: every radio power-down raises it and the next power-up
	 * starts by dropping it. A bring-up arrives here with the cold
	 * preamble's drop done; a channel change on a running interface
	 * (b43_phy_recycle()) arrives straight from b43_phy_ac_down().
	 */
	if (dev->phy.ac->status_mask & B43_PHY_AC_STATE_PMU_REQ)
		b43_phy_ac_pmu_req(dev, false);

	/*
	 * The chanspec heads the radio bring-up: right before the radio
	 * prologue on the cold attach, right before b43_radio_2069_init() on a
	 * warm cycle.
	 */
	b43_phy_ac_write_chanspec(dev);

	/*
	 * b43_phy_init() calls this with blocked=false before ops->init, so the
	 * core inventory is probed here as well.
	 */
	b43_phy_ac_probe_cores(dev);

	if (dev->phy.ac->num_cores == 0 || dev->phy.ac->coremask == 0) {
		b43err(dev->wl,	"AC-PHY: not initialized correctly\n");
		return;
	}

	b43_radio_2069_init(dev);
	b43_radio_2069_pwron(dev);
	b43_radio_2069_rccal(dev);

	/*
	 * Per-core AFE / radio-LPF stage, right after RC-cal, after the 0x08ea
	 * RCCAL_EN cleanup and before the op_init analog reset.
	 */
	b43_radio_2069_afe_lpf_stage(dev, 0x0800);
}

/*
 * The RX gate armed for a calibration step (classifier armed, ADC bracket
 * dropped, clip detect disabled), then 0x0339 = 0 and a CCA pulse.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   14968-14980, 15744-15756, 16532-16544]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   10382-10394, 11158-11170, 11946-11958]
 */
static void b43_phy_ac_cal_rx_gate(struct b43_wldev *dev)
{
	B43_AC_FN();
	b43_phy_ac_classctl_write_peeked(dev, true);
	b43_phy_ac_adc_hold(dev, false);
	b43_phy_ac_clip_det(dev, false);

	b43_phy_write(dev, 0x0339, 0);
	b43_phy_ac_cca_pulse(dev);
}

/*
 * Post-cal finalize: the second idle-TSSI iteration, with the MAC up
 * (enabled at the end of op_switch_channel()). The base index is measured
 * each time; iteration 2 gives 0x0207 on core 0 where iteration 1 gave
 * 0x0206, and 0x0200 on core 1.
 */
static void b43_phy_ac_cal_idle_tssi(struct b43_wldev *dev)
{
	B43_PHY_AC_REQUIRE(dev,
			   B43_PHY_AC_STATE_MAC_EN | B43_PHY_AC_STATE_RX_OFDM |
			   B43_PHY_AC_STATE_RX_WAITED,
			   B43_PHY_AC_STATE_RX_CCK | B43_PHY_AC_STATE_CCA_RESET |
			   B43_PHY_AC_STATE_CLIP_ALL_DIS);


	b43_phy_ac_cal_rx_gate(dev);
	b43_phy_ac_idle_tssi_meas(dev);
}

/*
 * Suspend the MAC, if it is not, with the CTS-to-self duration armed. On a
 * MAC suspend with B43_SHM_SH_CTS_DURATION nonzero the microcode sends a
 * CTS-to-self of that duration first, and each microcode's driver arms it
 * its own way (struct b43_shm_layout): 6.30, the driver of 784, writes
 * 4400 us once the MAC is suspended (router-data/dsl3580l/
 * cold01-ch36-bw20.txt, #12394-12395); 6.30.223 and 7.14, the drivers of
 * 832 and 928, write 29000 us right before the suspend. With no layout
 * nothing is armed. A MAC cell, here for the same reason as
 * b43_phy_ac_shm_readback_block().
 *
 * No nesting: op_switch_channel() may have suspended the MAC already, and
 * a second suspend would leave the refcount at 2, turning the pairs in
 * cal_restore() into no-ops.
 */
static bool b43_phy_ac_cal_mac_suspend(struct b43_wldev *dev)
{
	const struct b43_shm_layout *shm = dev->fw.layout.shm;

	if (shm && !shm->cts_suspended)
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_CTS_DURATION,
				shm->cts_duration);
	if (!dev->mac_suspended && !b43_mac_try_suspend(dev)) {
		/* RX is held and the first idle-TSSI pass has run. Recover the
		 * partially programmed PHY through normal controller reinit.
		 */
		b43_controller_restart(dev, "AC-PHY calibration suspend timeout");
		return false;
	}
	if (shm && shm->cts_suspended)
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_CTS_DURATION,
				shm->cts_duration);
	return true;
}

/*
 * RX-cal iteration 3, the third and last idle-TSSI measurement: an RX
 * suspend, the statistics clear, the MAC suspend with the CTS duration, a
 * diagnostic preamble, the RX gate armed and the measurement, whose base index
 * returns to iteration 1's. What follows is b43_phy_ac_txcal_setup().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   15728-16503]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   11142-11917]
 */
static bool b43_phy_ac_cal_idle_tssi_suspended(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int c;

	B43_PHY_AC_REQUIRE_RET(dev,
			   B43_PHY_AC_STATE_MAC_EN | B43_PHY_AC_STATE_RX_OFDM |
			   B43_PHY_AC_STATE_RX_WAITED,
			   B43_PHY_AC_STATE_RX_CCK | B43_PHY_AC_STATE_CCA_RESET |
			   B43_PHY_AC_STATE_CLIP_ALL_DIS, false);


	/*
	 * RX suspend: the same 0x0339 = 0x0fff that closes iteration 1 in
	 * op_switch_channel(), without the MHF and gate relock that follow it
	 * there.
	 */
	b43_phy_write(dev, 0x0339, 0x0fff);

	/*
	 * The statistics window clear and the noise-sample request, as on a
	 * watchdog tick; both skipped over a sample in flight.
	 */
	if (!dev->phy.ac->noise_pending) {
		b43_phy_ac_wd_stats_clear(dev);
		b43_phy_ac_noise_sample_request(dev);
	}

	/* The caller expects the MAC suspended on return. */
	if (!b43_phy_ac_cal_mac_suspend(dev))
		return false;

	/* Diagnostic preamble: 0x0070, 0x?640 per wired chain, then 0x0070. */
	b43_phy_read_log(dev, 0x0070);
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores)
		b43_phy_read_log(dev, 0x0640 + c * 0x200);
	b43_phy_maskset(dev, 0x0070, (u16)~0xe000, 0);

	b43_phy_ac_cal_rx_gate(dev);
	b43_phy_ac_idle_tssi_meas(dev);
	return true;
}

/*
 * B2j write-back table: the 56 ops (54 MODs and two writes) the stock
 * driver emits to configure the gain stages after the RX-IQ measurement,
 * as core 0's registers, +0x200 for core 1. An entry is
 * { reg_off, mask_bits, val }: a non-zero mask_bits is a maskset, zero a
 * raw write.
 *
 * These are not per-chain I/Q coefficients: both chains and both phases
 * get the same values, while the coefficients differ. They are an arm and
 * disarm of the tone generator, the same on all 26 d6220 configurations;
 * the 0x0736 value is this call site's constant.
 */
struct b43_ac_b2j_op {
	u16 reg_off;
	u16 mask_bits;   /* 0 = raw write */
	u16 val;
	/*
	 * Added to the value per bandwidth step, in the field's weight: [2:0]
	 * grows by 1, [10:8] by 0x100, [13:11] by 0x800. See b43_ppr_bw().
	 */
	u16 bw_step;
	/*
	 * Where the value comes from when not the literal: one of the
	 * per-width fields of b43_phy_ac_rxgain_bw(), or the calling site's
	 * constant (different for 0x0736 between the two sites).
	 */
	u8 from;
};

enum {
	B2J_LIT = 0,
	B2J_73A_07,
	B2J_739_7E,
	B2J_73A_08,
	B2J_73A_60,
	B2J_SITE,
	/* f6 of the current width's RX-LPF cell, read back by the caller. */
	B2J_LPF,
};

static u16 b43_phy_ac_rxgain_field(const struct b43_phy_ac_rxgain_bw *g,
				   u8 from, u16 lit)
{
	switch (from) {
	case B2J_73A_07: return g->f73a_07;
	case B2J_739_7E: return g->f739_7e;
	case B2J_73A_08: return g->f73a_08;
	case B2J_73A_60: return g->f73a_60;
	}
	return lit;
}

static const struct b43_ac_b2j_op b43_phy_ac_b2j_ops[] = {

	{ 0x0728, 0x0002, 0x0000 },
	{ 0x0720, 0x0002, 0x0002 },
	{ 0x0721, 0x0040, 0x0040 },
	{ 0x0729, 0x0040, 0x0000 },
	{ 0x0721, 0x0080, 0x0080 },
	{ 0x0729, 0x0080, 0x0000 },
	{ 0x0721, 0x0020, 0x0020 },
	{ 0x0729, 0x0020, 0x0000 },
	{ 0x0721, 0x2000, 0x2000 },
	{ 0x0729, 0xe000, 0x0000 },

	{ 0x0721, 0x0800, 0x0800 },
	{ 0x0729, 0x0800, 0x0000 },
	{ 0x0721, 0x0400, 0x0400 },
	{ 0x0729, 0x0400, 0x0000 },
	{ 0x0721, 0x4000, 0x4000 },
	{ 0x0728, 0x3800, 0x0000 },
	{ 0x0721, 0x1000, 0x1000 },
	{ 0x0729, 0x1000, 0x0000 },

	{ 0x0720, 0x0020, 0x0020 },
	{ 0x0728, 0x0020, 0x0020 },
	{ 0x0720, 0x0040, 0x0040 },
	{ 0x0728, 0x0040, 0x0040 },
	{ 0x0720, 0x0010, 0x0010 },
	{ 0x0728, 0x0010, 0x0010 },
	{ 0x0721, 0x0100, 0x0100 },
	{ 0x0729, 0x0100, 0x0100 },
	{ 0x0727, 0x0004, 0x0004 },
	{ 0x073c, 0x0010, 0x0010 },
	{ 0x0724, 0x0000, 0x03ff },
	{ 0x0736, 0x0000, 0x0000, .from = B2J_SITE },

	{ 0x073a, 0x0007, 0x0000, .from = B2J_73A_07 },
	{ 0x0725, 0x0020, 0x0020 },
	{ 0x0739, 0x007e, 0x0000, .from = B2J_739_7E },
	{ 0x0725, 0x0002, 0x0002 },
	{ 0x073a, 0x0008, 0x0000, .from = B2J_73A_08 },
	{ 0x0725, 0x0040, 0x0040 },
	{ 0x073a, 0x0010, 0x0010 },
	{ 0x0725, 0x0080, 0x0080 },
	{ 0x073a, 0x0060, 0x0000, .from = B2J_73A_60 },
	{ 0x0725, 0x0100, 0x0100 },

	{ 0x0723, 0x0008, 0x0008 },
	{ 0x0723, 0x0010, 0x0010 },
	{ 0x0723, 0x0800, 0x0800 },
	/*
	 * Three fields that grow by one per bandwidth doubling: 0x0735[10:8]
	 * and 0x0735[13:11] go 3/4/5, like 0x0738[2:0] (cold17, cold18 at 40
	 * MHz and cold24 at 80; above 5250 MHz this calibration does not run
	 * cold).
	 */
	{ 0x0735, 0x0700, 0x0300, .bw_step = 0x0100 },
	{ 0x0735, 0x3800, 0x1800, .bw_step = 0x0800 },
	{ 0x0738, 0x0007, 0x0003, .bw_step = 1 },
	{ 0x0723, 0x0001, 0x0001 },
	{ 0x0735, 0x0001, 0x0000 },
	{ 0x0723, 0x0020, 0x0020 },
	{ 0x0735, 0x4000, 0x0000 },
	{ 0x0723, 0x0002, 0x0002 },
	{ 0x0735, 0x001e, 0x0008 },
	{ 0x0727, 0x0002, 0x0002 },
	{ 0x073c, 0x000e, 0x0004 },
	{ 0x0727, 0x0001, 0x0001 },
	{ 0x073c, 0x0001, 0x0001 },
};

/*
 * The RF control overrides of one chain for a TX calibration, 79 ops; the
 * B2g preamble (peek the gate, tone generator off) is emitted once by the
 * caller.
 *   B2h,  8 ops: 0x073e: write 0, clear bits 4-7, set bits 10 and 12
 *   B2i, 15 ops: save the gain registers 0x0720-0x073c
 *   B2j, 56 ops: write-back from b43_phy_ac_b2j_ops
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   16631-16725, 16726-16820]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   12045-12139, 12140-12234]
 */
static void b43_phy_ac_cal_rfctrl_core(struct b43_wldev *dev,
					       u16 core_off, u16 site_0736)
{
	B43_AC_FN();
	/*
	 * B2i's order. The B2h and B2i reads are saves: txcal_restore() writes
	 * them back whole (pmap #90).
	 */
	static const u16 b2i_regs[15] = {
		B43_PHY_AC_AFE_C1, B43_PHY_AC_AFE_C1_OVER, 0x073a, 0x0721,
		0x0729, 0x0720, 0x0728, 0x0724, 0x0736, 0x0723, 0x0735, 0x0737,
		0x0738, 0x0727, 0x073c,
	};
	const struct b43_phy_ac_rxgain_bw *g = b43_phy_ac_rxgain_bw(dev);
	u16 *saved = dev->phy.ac->rfctrl_saved[core_off / 0x200];
	unsigned int i;

	/* B2h: 0x073e config: clear bits 4-7, set bits 10/12 */
	saved[0x073e - 0x0720] = b43_phy_read_log(dev, 0x073e + core_off);
	b43_phy_write(dev,   0x073e + core_off, 0);
	b43_phy_maskset(dev, 0x073e + core_off, (u16)~0x0010, 0);
	b43_phy_maskset(dev, 0x073e + core_off, (u16)~0x0020, 0);
	b43_phy_maskset(dev, 0x073e + core_off, (u16)~0x0040, 0);
	b43_phy_maskset(dev, 0x073e + core_off, (u16)~0x0080, 0);
	b43_phy_maskset(dev, 0x073e + core_off, (u16)~0x1000, 0x1000);
	b43_phy_maskset(dev, 0x073e + core_off, (u16)~0x0400, 0x0400);

	/* B2i: save the gain registers */
	for (i = 0; i < ARRAY_SIZE(b2i_regs); i++)
		saved[b2i_regs[i] - 0x0720] =
			b43_phy_read_log(dev, b2i_regs[i] + core_off);

	/* B2j: write-back from the table */
	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_b2j_ops); i++) {
		const struct b43_ac_b2j_op *op = &b43_phy_ac_b2j_ops[i];
		u16 addr = op->reg_off + core_off;
		u16 val = op->val;

		if (op->bw_step)
			val = (u16)(val + op->bw_step *
				    b43_ppr_bw(dev->phy.ac->cal_width));
		val = op->from == B2J_SITE ? site_0736 :
		      b43_phy_ac_rxgain_field(g, op->from, val);

		if (op->mask_bits == 0)
			b43_phy_write(dev, addr, val);
		else
			b43_phy_maskset(dev, addr,
					(u16)~op->mask_bits, val);
	}
}

static const u16 b43_phy_ac_chain_range_regs[7] = {
	0x001a, 0x001b, 0x001c, 0x001e, 0x001f, 0x0024, 0x0170,
};

static void b43_phy_ac_chain_range_save(struct b43_wldev *dev,
					unsigned int core)
{
	u16 *saved = dev->phy.ac->chain_range_saved[core];
	u16 s = (u16)(core * 0x200);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_chain_range_regs); i++)
		saved[i] = b43_radio_read(dev,
					  b43_phy_ac_chain_range_regs[i] + s);
}

/*
 * Radio setup of the calibration loopback, per chain, after saving the
 * registers for the restore: six MODs, each a read and a write, in the
 * stock driver's order. Used by txcal_setup() (B2f) and
 * cal_chain_restore() (3o-3r), before the TX IQ/LO and the RX-IQ
 * calibrations.
 *
 * The values depend on the band. 5 GHz: 0x?1a[7:4] = 0xb, 0x?1f bit 2 and
 * 0x?170 bit 8 set, 0x?170 bit 14 and 0x?1e bit 2 clear. 2.4 GHz:
 * 0x?1a[7:4] = 0x8, 0x?1f bit 2 and 0x?170 bit 8 clear, 0x?170 bit 14 and
 * 0x?1e bit 2 set. With the 5 GHz values on 2.4 GHz the TX IQ/LO
 * calibration returns large results that change on every run, and the
 * RX-IQ calibration, which measures its tone through the TX path, inherits
 * them.
 * [capture-ref: router-data/r7000/mmio-cold-2g6.zip; records
 *   #20232-#20288 and #26566-#26622]
 * [capture-ref: router-data/r7000/mmio-cold-5g36-80.zip; records
 *   #46863-#46919 and #52715-#52771]
 */
static void b43_phy_ac_cal_radio_setup(struct b43_wldev *dev,
				       unsigned int core)
{
	bool g = b43_current_band(dev->wl) == NL80211_BAND_2GHZ;
	u16 s = (u16)(core * 0x200);

	b43_phy_ac_chain_range_save(dev, core);
	b43_radio_maskset(dev, 0x001a + s, (u16)~0x00f0, g ? 0x0080 : 0x00b0);
	b43_radio_maskset(dev, 0x001f + s, (u16)~0x0004, g ? 0 : 0x0004);
	b43_radio_maskset(dev, 0x0170 + s, (u16)~0x0100, g ? 0 : 0x0100);
	b43_radio_maskset(dev, 0x0170 + s, (u16)~0x4000, g ? 0x4000 : 0);
	b43_radio_maskset(dev, 0x001e + s, (u16)~0x0004, g ? 0x0004 : 0);
	b43_radio_maskset(dev, 0x001a + s, (u16)~0x0300, 0);
}

/* Save 0x040f for a later write-back, then clear its bit 9. */
static void b43_phy_ac_cal_040f_save(struct b43_wldev *dev)
{
	dev->phy.ac->cal_040f_saved = b43_phy_read(dev, 0x040f);
	b43_phy_maskset(dev, 0x040f, (u16)~0x0200, 0);
}

/*
 * Setup of the TX calibrations, called with the MAC suspended:
 *
 *   B2a,  1 op:  write 0x0339 = 0x0fff, an RX suspend
 *   B2b, 14 ops: read the gain curve entries at 0x14 and 0x1e of table 0x20
 *   B2c,  6 ops: peek then clear bit 0 of 0x?678, on all three cores
 *                regardless of the coremask
 *   B2d, 12 ops: b43_phy_ac_cal_rx_gate()
 *   B2e,  3 ops: two peeks of 0x0140, then a write of 0x0df4
 *   B2f, 50 ops: per-core radio commit, coremask-guarded
 *   B2g,  3 ops: peek the gate, tone generator off, once
 *   B2h-B2j:     per core, 79 ops, coremask-guarded
 *   B2k,  3 ops: set bits 6, 7 and 8 of 0x019e
 *   B2l, 18 ops: tone generator configuration, forward then reversed
 *   B2m, 32 ops: write back to table 0x0007 the gain codes B2b read
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   16504-16973]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   11918-12387]
 */
static void b43_phy_ac_txcal_setup(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE(dev,
			   B43_PHY_AC_STATE_RX_OFDM | B43_PHY_AC_STATE_RX_WAITED,
			   B43_PHY_AC_STATE_MAC_EN | B43_PHY_AC_STATE_RX_CCK |
			   B43_PHY_AC_STATE_CCA_RESET | B43_PHY_AC_STATE_CLIP_ALL_DIS);

	/* B2a: RX suspend before the new cal block. */
	b43_phy_write(dev, 0x0339, 0x0fff);

	/* B2b: read the gain curve entries, unlocking after each read. */
	b43_phy_ac_read_chain_gaincurves(dev);

	/*
	 * B2c: bit 0 of 0x?678 cleared on all three cores with no coremask
	 * check, like clip_det() on 0x?d4.
	 */
	/* the peeks are saves: 3f puts these values back (pmap #90) */
	dev->phy.ac->r0678_txcal[0] = b43_phy_read(dev, 0x0678);
	b43_phy_maskset(dev, 0x0678, (u16)~0x0001, 0);
	dev->phy.ac->r0678_txcal[1] = b43_phy_read(dev, 0x0878);
	b43_phy_maskset(dev, 0x0878, (u16)~0x0001, 0);
	dev->phy.ac->r0678_txcal[2] = b43_phy_read(dev, 0x0a78);
	b43_phy_maskset(dev, 0x0a78, (u16)~0x0001, 0);

	/* B2d */
	b43_phy_ac_cal_rx_gate(dev);

	/* B2e: extra classifier reset: a peek, then the peeked write. */
	b43_phy_read_log(dev, B43_PHY_AC_CLASSCTL);
	b43_phy_ac_classctl_write_peeked(dev, true);

	/*
	 * B2f, 50 ops: per-core radio commit, coremask-guarded unlike B2c.
	 */
	{
		u8 c;
		u8 num_cores = dev->phy.ac->num_cores;

		for_each_set_bit(c, &dev->phy.ac->coremask, num_cores)
			b43_phy_ac_cal_radio_setup(dev, c);
	}

	/*
	 * B2g once, then B2h to B2j per wired chain.
	 */
	{
		u8 c;
		u8 num_cores = dev->phy.ac->num_cores;

		dev->phy.ac->cal_gate_saved =
			b43_phy_read(dev, B43_PHY_AC_REG_TBL_WRITE_GATE);
		b43_phy_ac_cal_040f_save(dev);

		for_each_set_bit(c, &dev->phy.ac->coremask, num_cores) {
			u16 s = (u16)(c * 0x200);
			b43_phy_ac_cal_rfctrl_core(dev, s, 0x0152);
		}

		/* B2k: set bits 6/7/8 of the gate register. */
		b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0040, 0x0040);
		b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0080, 0x0080);
		b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0100, 0x0100);

		/*
		 * B2l: tone generator configuration, a forward pass then a
		 * reversed one; see b43_phy_ac_rxgain_perchan_tail().
		 */
		b43_phy_ac_rxgain_perchan_tail(dev);

		/* B2m: the chains' gain-curve entries into table 0x0007. */
		b43_phy_ac_tx_gain_bbmult_load(dev);
	}
}

/*
 * The ladders the calibrations load into table 0x000c before measuring a
 * chain: eighteen cells per chain (0x00-0x11 for the LO step, 0x20-0x31 for
 * the IQ step), a gain in the high byte and an index in the low one. The
 * stock driver loads one before each chain it measures:
 *
 *   at the end of each txcal_tone_play()              chain 0
 *   before chain 1 of txiqlo_run()                    chain 1
 *   before chain 2 of txiqlo_run(), first bring-up    chain 2
 *   after chain 0 of txiq_run()                       chain 1
 *   after chain 1 of txiq_run(), if chain 2 is wired  chain 2
 *
 * The bbmult of b43_txcal_ladder() is the one of the chain's calibration
 * TX gain: 64 gives the ladder the 5 GHz captures load for chain 0 and the
 * 2.4 GHz end state of wl 7.14, 60 the one they load for the chains
 * calibrated at index 0x1e. A chain that is not wired gets the bare index
 * ramp, a bbmult of 0 (d6220).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   17999-18218, 18723-18942]
 */
static void b43_phy_ac_gain_ladder_write(struct b43_wldev *dev,
					 unsigned int chain)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	u16 bbmult = ac->coremask & BIT(chain) ? ac->bbmult_cal[chain] : 0;
	unsigned int i;
	u16 gate, lo, iq;

	B43_AC_FN();
	gate = b43_phy_ac_tbl_write_lock(dev);
	for (i = 0; i < B43_TXCAL_LADDER_STEPS; i++) {
		b43_txcal_ladder(i, bbmult, &lo, &iq);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, 0x00 + i, 16, 1, &lo);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, 0x20 + i, 16, 1, &iq);
	}
	b43_phy_ac_tbl_write_unlock(dev, gate);
}

/*
 * End of a TX calibration's tone: the play stopped, each chain's calibration
 * bbmult written into its cells, a CCA pulse, then the IQLOCAL control
 * cleared and the clock force of b43_phy_ac_txcal_tone_play() released.
 */
static void b43_phy_ac_txcal_tone_stop(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core;

	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	b43_phy_read_log(dev, 0x0464);
	b43_phy_mask(dev, 0x0382, (u16)~0x8000);
	b43_phy_mask(dev, B43_PHY_AC_SAMP_PLAY_CTL, (u16)~0x0004);
	for_each_set_bit(core, &ac->coremask, ac->num_cores)
		b43_phy_ac_bbmult_write(dev, core, &ac->bbmult_cal[core]);
	b43_phy_ac_cca_pulse(dev);
	b43_phy_write(dev, 0x0382, 0x0000);
	b43_phy_force_clock(dev, false);
}

/*
 * The tone of a TX calibration: the IQLOCAL control armed, the result cells
 * of each core cleared, the IQ pair and with @lo the LO cells too, the tone
 * loaded and played through the IQLOCAL control, the ladder of chain 0.
 *
 * The clock force stays up from the arm to the 0x0382 = 0 of
 * b43_phy_ac_txcal_tone_stop(), not only across a CCA pulse: the capture
 * has PHY.FGC 1 right before the arm and 0 right after the clear, with a
 * cca_pulse nested inside (FGC 1,1,0,0 rather than 1,0,1,0). Only the
 * core's clock: at the bus PSM_PHY_HDR moves for the nested CCA reset
 * alone.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   16974-17422, 23378-23752]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   12388-12836, 18506-18880]
 */
static void b43_phy_ac_txcal_tone_play(struct b43_wldev *dev, bool lo)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	static const u16 zero[2];
	unsigned int c;

	b43_phy_force_clock(dev, true);
	b43_phy_write(dev, 0x0382, 0x8a09);

	for (c = 0; c < dev->phy.ac->num_cores; c++) {
		u16 base = (u16)(0x40 + c * 0x08);

		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, base, 16, 2, zero);
		if (!lo)
			continue;
		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, base + 3, 16, 1, zero);
		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, base + 4, 16, 1, zero);
		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, base + 5, 16, 1, zero);
	}

	b43_phy_ac_tone_table_write(dev, B43_PHY_AC_DDS_TONE_AMP, 1);
	b43_phy_ac_bbmult_peek(dev);
	b43_phy_ac_run_samples(dev, b43_phy_ac_tone_nsamp(dev), true);
	udelay(5);

	for (c = 0; c < dev->phy.ac->num_cores; c++) {
		u16 st = (u16)(c * 0x200);

		b43_phy_maskset(dev, 0x073a + st, (u16)~0x0100, 0);
		b43_phy_maskset(dev, B43_PHY_AC_AFE_C1 + st, (u16)~0x0400, 0x0400);
	}

	b43_phy_ac_gain_ladder_write(dev, 0);
}

/*
 * Keep a command's result if it is one of the six txiqlo_run()
 * copies to the coefficient cells: each chain's IQ pair and LO word.
 */
static void b43_phy_ac_txiqlo_res_store(struct b43_wldev *dev, u16 off,
				     const u16 *v, u8 n)
{
	static const u16 wanted[6] = { 0x40, 0x43, 0x48, 0x4b, 0x50, 0x53 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(wanted); i++) {
		if (wanted[i] != off)
			continue;
		dev->phy.ac->txiqlo_res[i].off = off;
		dev->phy.ac->txiqlo_res[i].n = n;
		dev->phy.ac->txiqlo_res[i].v[0] = v[0];
		if (n > 1)
			dev->phy.ac->txiqlo_res[i].v[1] = v[1];
		b43_cal_report_vec16(dev, AC_CAL_TXIQLO_RES,
				     (const u32[]){ off, n }, 2, v, n);
		return;
	}
}

/*
 * One command of the TX IQ/LO calibration engine:
 *   write 0x0381               cal parameter A
 *   optional pre-clears of table 0x000c
 *   write 0x0383 = 0x003d      cal parameter B
 *   write 0x0380 = CMD         the armed command, bit 15 set
 *   poll while 0x0380 & 0x8000
 *   read radio 0x0144 + core_off, the per-core result
 *   read table 0x000c at 0x8X (scratch), unlock by hand
 *   write table 0x000c at 0x4X with the result
 *
 * core_off is 0x0000 for the 0x8XXX command group (core 0), 0x0200 for
 * 0x9XXX (core 1) and 0x0400 for 0xaXXX (core 2).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   17423-17530, 17531-17628, 17629-17719, 17720-17855, 17856-17966,
 *   17967-17998, 18219-18318, 18319-18414, 18415-18507, 18508-18641,
 *   18642-18676, 18677-18722, 18943-19050, 19051-19148, 19149-19241,
 *   19242-19377, 19378-19496, 19497-19556, 23753-23847, 23848-23974,
 *   24195-24237, 24238-24286, 24287-24327, 24328-24448]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   12837-12942, 12943-13040, 13041-13135, 13136-13267, 13268-13348,
 *   13349-13418, 13639-13716, 13717-13768, 13769-13859, 13860-13995,
 *   13996-14118, 14119-14210, 14211-14318, 14319-14362, 14363-14437,
 *   14438-14535, 14536-14622, 14623-14684, 18881-18975, 18976-19098,
 *   19319-19411, 19412-19490, 19491-19565, 19566-19660]
 */
static void b43_phy_ac_txiqlo_cmd(struct b43_wldev *dev,
				      u16 cmd, u16 core_off,
				      const u16 *pre_clear_offs, u8 n_pre_clear,
				      u16 rd_off, u8 rw_len, u16 wr_off)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	static const u16 zero = 0;
	u8 i;
	u16 result[2];

	/*
	 * Cal parameter A, 0x11 per bandwidth step: 0x7976 at 20 MHz, 0x7987 at
	 * 40, 0x7998 at 80.
	 */
	b43_phy_write(dev, 0x0381,
		      (u16)(0x7976 +
			    0x11 * b43_ppr_bw(dev->phy.ac->cal_width)));
	for (i = 0; i < n_pre_clear; i++)
		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, pre_clear_offs[i],
					    16, 1, &zero);
	b43_phy_write(dev, 0x0383, 0x003d);
	b43_phy_write(dev, 0x0380, cmd);

	/*
	 * Wait for bit 15 to clear, with a finite budget: on an untested
	 * channel or board this must not spin in the kernel. Giving up degrades
	 * the calibration but is not fatal.
	 */
	{
		u16 v;

		if (read_poll_timeout_atomic(b43_phy_read, v, !(v & 0x8000),
					     10, 10000, false, dev, 0x0380))
			b43err(dev->wl,
			       "AC-PHY: TX IQ/LO cal busy timeout (0x0380 stuck, cmd=0x%04x)\n",
			       cmd);
	}

	b43_radio_read_log(dev, 0x0144 + core_off);
	/* What is read is written back: 0x80 + n to 0x40 + n. */
	b43_actab_read_bulk(dev, B43_ACTAB_IQLOCAL, rd_off, 16, rw_len, result);
	b43_phy_ac_tbl_write_gate(dev, false);
	b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, wr_off, 16, rw_len, result);
	b43_phy_ac_txiqlo_res_store(dev, wr_off, result, rw_len);
}

/*
 * The commands of the TX IQ/LO calibration, the same on each chain. @k is the
 * cell of the chain's block of IQLOCAL: the result is read at 0x80 +
 * 7 * core + k and committed at 0x40 + 8 * core + k. The first @n_clr of
 * the cells 0x43 and 0x44 + 8 * core are cleared before the command.
 */
static const struct {
	u16 cmd;
	u8 k, len, n_clr;
} b43_phy_ac_txiqlo_cmds[] = {
	{ 0x0434, 5, 1, 2 },
	{ 0x0334, 4, 1, 1 },
	{ 0x0084, 0, 2, 0 },
	{ 0x0267, 3, 1, 0 },
	{ 0x0056, 0, 2, 0 },
	{ 0x0234, 3, 1, 0 },
};

/*
 * b43_phy_ac_txiqlo_cmds[] on each of the three chains whatever the
 * coremask, the chain in the command's top nibble, with the ladder of
 * chains 1 and 2 loaded before them, chain 2's on a first bring-up only.
 * Then each chain's results go to its coefficient cells at 0x60 + 4 * core,
 * IQ at +0 and LO at +2, and again 0x10 above.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   17423-19694]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   12837-14822]
 */
static void b43_phy_ac_txiqlo_run(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int core, i;

	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	for (core = 0; core < B43_PHY_AC_MAX_CORES; core++) {
		const u16 clr[2] = { 0x43 + 8 * core, 0x44 + 8 * core };

		if (core == 1 ||
		    (core == 2 && (dev->phy.ac->status_mask &
				   B43_PHY_AC_STATE_FIRST_BRINGUP)))
			b43_phy_ac_gain_ladder_write(dev, core);

		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_txiqlo_cmds); i++) {
			u8 k = b43_phy_ac_txiqlo_cmds[i].k;

			b43_phy_ac_txiqlo_cmd(dev,
				(u16)((0x8 + core) << 12 |
				      b43_phy_ac_txiqlo_cmds[i].cmd),
				(u16)(core * 0x200), clr,
				b43_phy_ac_txiqlo_cmds[i].n_clr,
				(u16)(0x80 + 7 * core + k),
				b43_phy_ac_txiqlo_cmds[i].len,
				(u16)(0x40 + 8 * core + k));
		}
	}

	for (i = 0; i < ARRAY_SIZE(dev->phy.ac->txiqlo_res); i++) {
		const u16 *v = dev->phy.ac->txiqlo_res[i].v;
		u8 n = dev->phy.ac->txiqlo_res[i].n;
		u16 off = (u16)(0x60 + 2 * i);

		if (!n)
			continue;
		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, off, 16, n, v);
		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, off + 0x10,
					    16, n, v);
	}

	memcpy(dev->phy.ac->txiqlo_res_cal, dev->phy.ac->txiqlo_res,
	       sizeof(dev->phy.ac->txiqlo_res_cal));
	for (i = 0; i < ARRAY_SIZE(dev->phy.ac->txiqlo_res_cal); i++)
		if (dev->phy.ac->txiqlo_res_cal[i].n)
			b43_cal_report_vec16(dev, AC_CAL_TXIQLO_CAL,
				(const u32[]){ dev->phy.ac->txiqlo_res_cal[i].off,
					       dev->phy.ac->txiqlo_res_cal[i].n }, 2,
				dev->phy.ac->txiqlo_res_cal[i].v,
				dev->phy.ac->txiqlo_res_cal[i].n);
}

/*
 * The LOFT LUTs 0x0042/0x0062/0x0082 are two 8-bit fields per word, the LO
 * leakage compensation (di, dq) that the hardware picks by TX power index.
 * Arithmetic on them is per field: a borrow must not cross into the other.
 */
static u16 b43_phy_ac_loft_add(u16 a, u16 b)
{
	return (u16)((((a >> 8) + (b >> 8)) & 0xff) << 8 |
		     ((a + b) & 0xff));
}

/*
 * Base LOFT LUT entry per core and index: what loft_lut_reset()
 * writes and what the calibrated word is added onto.
 *
 * A step function whose step (where and how much) follows the channel's
 * pa5g group, as does the base. Read on the reset pass, which writes the
 * bare base, on all 87 segments of the two sweeps that run the phase:
 *
 *   group       0x0042      0x0062                    0x0082
 *   0 and 1     0           0                         f8fc, f6f2 from 0x21
 *   2           0           0                         fafb, f6f6 from 0x1d
 *   3           0           f6fb, ec00 from 0x1b      fafb, f6f6 from 0x1d
 *
 * Why the base exists, why the step falls where it does and why it follows
 * the pa5g partition is not known; only that it does.
 *
 * The table is a 5 GHz one. On 2.4 GHz the base is 0 on every core: the
 * R7000 at ch 6 writes the bare calibrated word in the fill pass (0x0001,
 * 0x0101 and 0xfe00, the words it committed to IQLOCAL) and zero in the
 * reset pass, on all 128 entries of all three LUTs. A pa5g group taken
 * from "5000 + 5 * channel" has no meaning there: it is always group 0,
 * which gave 0x0082 the f8fc/f6f2 step.
 * [capture-ref: router-data/r7000/mmio-cold-2g6.zip; records
 *   #23244-#26308 (fill), #28389-#31453 (reset)]
 * [capture-ref: router-data/r7000/mmio-cold-5g36-80.zip; records
 *   #54546-#57594 (0x0082 reset: f8fc, f6f2 from 0x21)]
 */
static u16 b43_phy_ac_loft_lut_base(struct b43_wldev *dev, unsigned int core,
				    unsigned int off)
{
	unsigned int grp;

	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ)
		return 0x0000;
	grp = b43_phy_ac_pa5g_group(dev, 5000 + 5 * dev->phy.ac->cal_channel);

	if (core == 0)
		return 0x0000;
	if (core == 1) {
		if (grp < 3)
			return 0x0000;
		return off <= 0x1a ? 0xf6fb : 0xec00;
	}
	if (grp < 2)
		return off <= 0x20 ? 0xf8fc : 0xf6f2;
	return off <= 0x1c ? 0xfafb : 0xf6f6;
}

/*
 * Fill the LOFT LUTs from the TX IQ/LO calibration: 128 indices over three
 * cores, one self-contained write each to 0x42, 0x62 and 0x82. Every entry
 * of a core's LUT is the LO leakage word txiqlo_run() committed for that core
 * (IQLOCAL 0x62 + 4 * core) added per field onto the base entry; the
 * captured LUTs follow it entry for entry. The word changes from run to run
 * because the calibration does.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   19695-22769]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   14823-17897]
 */
static void b43_phy_ac_loft_lut_fill(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	u16 lo[3];
	unsigned int core, i;

	for (core = 0; core < dev->phy.ac->num_cores; core++)
		lo[core] = dev->phy.ac->txiqlo_res[2 * core + 1].v[0];

	for (i = 0; i < 0x80; i++) {
		for (core = 0; core < dev->phy.ac->num_cores; core++) {
			u16 v = b43_phy_ac_loft_add(lo[core],
					b43_phy_ac_loft_lut_base(dev, core, i));

			b43_actab_write_bulk_scoped(dev, B43_ACTAB_LOFT(core), (u16)i,
						    16, 1, &v);
		}
	}
}

/*
 * End of a TX calibration: the TX gain of the default index, the RF control
 * overrides 0x0720-0x073e of every active chain back to what the setup's
 * cal_rfctrl_core() saved, the gate and 0x040f the setup saved, then the
 * commit pulse.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   22770-22877, 27560-27667]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   17898-18005, 22772-22879]
 */
static void b43_phy_ac_txcal_restore(struct b43_wldev *dev)
{
	B43_AC_FN();
	b43_phy_ac_txpwr_by_index(dev, B43_PHY_AC_TXPWR_INDEX_DEFAULT);
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	/*
	 * wl writes back whole the values B2h and B2i read (0x0000, 0x5000,
	 * 0x1000, 0x0180, 0x0880, ... in the captures): pmap #90.
	 */
	static const u16 gain_cfg[16] = {
		0x073e, 0x0721, 0x0729, 0x0720, 0x0728, 0x0724, 0x0736, 0x0723,
		0x0735, 0x0737, 0x0738, 0x0727, 0x073c, 0x0725, 0x0739, 0x073a,
	};
	unsigned int core, k;

	for_each_set_bit(core, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 stride = (u16)(core * 0x200);

		for (k = 0; k < ARRAY_SIZE(gain_cfg); k++)
			b43_phy_write(dev, gain_cfg[k] + stride,
				      dev->phy.ac->rfctrl_saved[core]
						[gain_cfg[k] - 0x0720]);
	}

	/* The gate and 0x040f the previous step saved, then the commit pulse. */
	b43_phy_write(dev, B43_PHY_AC_REG_TBL_WRITE_GATE,
		      dev->phy.ac->cal_gate_saved);
	b43_phy_write(dev, 0x040f, dev->phy.ac->cal_040f_saved);
	b43_phy_ac_cca_pulse(dev);
}

/*
 * Mixed RX and TX chain setup: restore the per-chain radio registers saved
 * by the previous step of the cal, open a bracket (classifier, ADC hold,
 * clip detect) that closes to a net zero, and with @with_tune add per-chain
 * read-back and tuning. The steps are labelled 3a to 3r in the stock
 * driver's order.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   22878-23027, 27668-27709]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   18006-18155, 22880-22921]
 */
static void b43_phy_ac_cal_chain_restore(struct b43_wldev *dev, bool with_tune)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	unsigned int core, k;

	/* 3a: restore the chain range registers saved last */
	for_each_set_bit(core, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 stride = (u16)(core * 0x200);

		for (k = 0; k < ARRAY_SIZE(b43_phy_ac_chain_range_regs); k++)
			b43_radio_write(dev,
					b43_phy_ac_chain_range_regs[k] + stride,
					dev->phy.ac->chain_range_saved[core][k]);
	}

	/*
	 * 3b: open the bracket: arm the classifier, then the peeked release, so
	 * that the peek samples the armed state.
	 */
	b43_phy_ac_classctl_write(dev, true);
	b43_phy_ac_classctl_write_peeked(dev, false);

	/* 3c-3d: ADC hold, clip detect enabled (RX released). */
	b43_phy_ac_adc_hold(dev, true);
	b43_phy_ac_clip_det(dev, true);

	b43_phy_write(dev, 0x0339, 0x0fff);

	/*
	 * 3f: 0x?78 put back as txcal_setup()'s B2c read it (0x0008 in the
	 * captures; wl writes the value read, pmap #90)
	 */
	for (core = 0; core < dev->phy.ac->num_cores; core++)
		b43_phy_write(dev, 0x0678 + core * 0x200,
			      dev->phy.ac->r0678_txcal[core]);

	/* 3g: read the chains' gain curve entries, full variant only. */
	if (with_tune) {
		b43_phy_ac_read_chain_gaincurves(dev);

		/* 3h: peek and clear bit 0 of 0x?78 on every silicon core */
		for (core = 0; core < dev->phy.ac->num_cores; core++) {
			u16 reg = 0x0678 + core * 0x200;

			/* a save: rxgain_restore() puts it back (pmap #90) */
			dev->phy.ac->r0678_rxgain[core] = b43_phy_read(dev, reg);
			b43_phy_maskset(dev, reg, (u16)~0x0001, 0);
		}
	}

	/*
	 * 3i-3k: close the bracket, a net zero against the state on entry.
	 */
	b43_phy_ac_rx_gate_with_adc_hold(dev, true);

	b43_phy_write(dev, 0x0339, 0x0000);

	/* 3m: commit pulse */
	b43_phy_ac_cca_pulse(dev);

	if (!with_tune)
		return;

	/* 3n: a diagnostic peek, then arm the classifier. */
	b43_phy_read_log(dev, B43_PHY_AC_CLASSCTL);
	b43_phy_ac_classctl_write_peeked(dev, true);

	/* 3o-3r: per chain, seven radio reads and six radio MODs. */
	for_each_set_bit(core, &dev->phy.ac->coremask, dev->phy.ac->num_cores)
		b43_phy_ac_cal_radio_setup(dev, core);
}

/*
 * Tail shared by txiq_setup(), b43_phy_ac_rx_tone_play() and the B2l block
 * of txcal_setup(): per active chain, read 0x?739, 0x?73a and 0x?725 and
 * write them back with bit 7, nothing and bit 2 set; then, from the highest
 * chain down, put back what was read. The same at every occurrence.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   16824-16847, 23226-23249, 28483-28506, 28855-28878, 29231-29254,
 *   29556-29579, 29779-29802, 30081-30104, 33044-33067, 35690-35713]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   12238-12261, 18354-18377, 23695-23718, 24067-24090, 24443-24466,
 *   24768-24791, 24991-25014, 25415-25438, 27440-27463]
 */
static void b43_phy_ac_rxgain_perchan_tail(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int num_cores = dev->phy.ac->num_cores;
	u8 coremask = dev->phy.ac->coremask;
	unsigned int c;

	/* Per-chain gain state: saved, driven, put back in reverse order. */
	u16 s739[3], s73a[3], s725[3];

	for_each_set_bit(c, &dev->phy.ac->coremask, num_cores) {
		u16 s = (u16)(c * 0x200);


		s739[c] = b43_phy_read_log(dev, B43_PHY_AC_AFE_C1_OVER + s);
		b43_phy_write(dev,    B43_PHY_AC_AFE_C1_OVER + s, s739[c] | 0x0080);
		s73a[c] = b43_phy_read_log(dev, 0x073a + s);
		b43_phy_write(dev,    0x073a + s, s73a[c]);
		s725[c] = b43_phy_read_log(dev, B43_PHY_AC_AFE_C1 + s);
		b43_phy_write(dev,    B43_PHY_AC_AFE_C1 + s, s725[c] | 0x0004);
	}

	/* Reverse pass, highest chain first. */
	for (c = num_cores; c-- > 0; ) {
		u16 s = (u16)(c * 0x200);

		if (!((coremask >> c) & 1))
			continue;

		b43_phy_write(dev, B43_PHY_AC_AFE_C1 + s, s725[c]);
		b43_phy_write(dev, 0x073a + s, s73a[c]);
		b43_phy_write(dev, B43_PHY_AC_AFE_C1_OVER + s, s739[c]);
	}
}

/*
 * The RF control setup of the second TX calibration, as txcal_setup()'s
 * for the first.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   23028-23249]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   18156-18377]
 */
static void b43_phy_ac_txiq_setup(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core;

	dev->phy.ac->cal_gate_saved =
		b43_phy_read(dev, B43_PHY_AC_REG_TBL_WRITE_GATE);
	b43_phy_ac_cal_040f_save(dev);

	/*
	 * Per active chain, the same body as the B2 of txcal_setup() (0x073e,
	 * the 15 reads and b43_phy_ac_b2j_ops), with 0x022a on 0x0736. The
	 * tg789vac-v2 does it on core 2 too (its cold01).
	 */
	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		b43_phy_ac_cal_rfctrl_core(dev, (u16)(core * 0x200),
						   0x022a);
	}

	/* Bridge: set bits 6/7/8 of the gate register. */
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0040, 0x0040);
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0080, 0x0080);
	b43_phy_maskset(dev, B43_PHY_AC_REG_TBL_WRITE_GATE, (u16)~0x0100, 0x0100);

	/* Common tail; see b43_phy_ac_rxgain_perchan_tail(). */
	b43_phy_ac_rxgain_perchan_tail(dev);
}

/*
 * Load each wired chain's GAINCTRLBBMULT entry, as read by
 * b43_phy_ac_read_chain_gaincurves(): its three TX gain code cells into
 * table 0x0007 at 0x100 + core + 3 * i, each read back first and discarded,
 * then its bbmult into 0x63/0x73 + 4 * core, saving the cell first. With
 * 0x14 and 0x1e that is (0x0000, 0x4f7f, 0x00f3) with bbmult 0x40 and
 * (0x0000, 0x2f7f, 0x00f3) with 0x3c on every board.
 */
static void b43_phy_ac_tx_gain_bbmult_load(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core, i;
	u16 gate;

	gate = b43_phy_ac_tbl_write_lock(dev);

	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		u16 lo = (u16)(0x0063 + 4 * core);
		u16 hi = (u16)(0x0073 + 4 * core);
		u16 inner;

		for (i = 0; i < 3; i++)
			b43_actab_read_log(dev, B43_ACTAB_RFSEQ, 0x0100 + core + 3 * i, 1);
		for (i = 0; i < 3; i++)
			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, (u16)(0x0100 + core + 3 * i),
					     16, 1, &ac->gaincurve_coeff[core][i]);

		b43_actab_read_bulk(dev, B43_ACTAB_IQLOCAL, lo, 16, 1, &ac->bbmult_saved[core]);
		inner = b43_phy_ac_tbl_write_lock(dev);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, lo, 16, 1, &ac->bbmult_cal[core]);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL, hi, 16, 1, &ac->bbmult_cal[core]);
		b43_phy_ac_tbl_write_unlock(dev, inner);
	}

	b43_phy_ac_tbl_write_unlock(dev, gate);
}

/*
 * The calibration TX gain of each chain: the TX gain codes in table 0x0007
 * (the area txpwr_by_index() uses) and the baseband multiplier.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   23250-23377]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   18378-18505]
 */
static void b43_phy_ac_txcal_gain_load(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	b43_phy_ac_tx_gain_bbmult_load(dev);
}

/*
 * The IQ commands of b43_phy_ac_txiqlo_cmds[], 0x?084 then 0x?056, on each
 * chain, the ladder of the next chain loaded after a chain if it is wired.
 * Both commands commit at the same cell, so txiqlo_res ends up with the
 * second's result.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   23753-24448]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   18881-19660]
 */
static void b43_phy_ac_txiq_run(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	static const u16 cmds[] = { 0x0084, 0x0056 };
	unsigned int core, i;

	for (core = 0; core < B43_PHY_AC_MAX_CORES; core++) {
		for (i = 0; i < ARRAY_SIZE(cmds); i++)
			b43_phy_ac_txiqlo_cmd(dev,
				(u16)((0x8 + core) << 12 | cmds[i]),
				(u16)(core * 0x200), NULL, 0,
				(u16)(0x80 + 7 * core), 2,
				(u16)(0x40 + 8 * core));
		if (dev->phy.ac->coremask & ~GENMASK(core, 0))
			b43_phy_ac_gain_ladder_write(dev, core + 1);
	}
}

/*
 * The LOFT LUTs back to their base (2688 ops).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   24488-27559]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   19700-22771]
 */
static void b43_phy_ac_loft_lut_reset(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	unsigned int off, core;

	for (off = 0; off < 128; off++) {
		for (core = 0; core < dev->phy.ac->num_cores; core++) {
			u16 v = b43_phy_ac_loft_lut_base(dev, core, off);

			b43_actab_write_bulk_scoped(dev, B43_ACTAB_LOFT(core), (u16)off,
						    16, 1, &v);
		}
	}
}

/*
 * Setup of the RX IQ calibration (47 ops): RST2RX, the RX IQ coefficients
 * cleared, and the TX IQ coefficients b43_phy_ac_txiq_run() measured in
 * the coefficient cells.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   27710-27768]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   22922-22980]
 */
static void b43_phy_ac_rxiqcal_setup(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	unsigned int c;

	b43_phy_ac_force_rf_sequence(dev, B43_PHY_AC_RF_SEQ_RST2RX);

	/* Zero 0x?6a0/0x?6a1 on every wired chain. */
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		b43_phy_write(dev, 0x06a0 + c * 0x200, 0x0000);
		b43_phy_write(dev, 0x06a1 + c * 0x200, 0x0000);
	}

	/* A real MOD (mask=0x0001), not a normalised AND. */
	b43_phy_maskset(dev, 0x0211, (u16)~0x0001, 0);

	/*
	 * One read/write pair per wired chain; txiqlo_res holds each chain's
	 * result at 2 * core, see txiqlo_res_store().
	 */
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 off = (u16)(0x0060 + 4 * c);

		b43_actab_read_log(dev, B43_ACTAB_IQLOCAL, off, 2);
		b43_phy_ac_tbl_write_gate(dev, false);
		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, off, 16, 2,
					    dev->phy.ac->txiqlo_res[2 * c].v);
	}

}

/*
 * RX gain configuration a core carries across the RX-IQ cal, in the stock
 * read order: rxgain_save() saves it, rxgain_restore() restores it (0x0727
 * before 0x0726 there).
 */
static const u16 b43_phy_ac_rxgain_cfg_regs[25] = {
		0x0720, 0x0721, 0x0722, 0x0723, 0x0724, 0x0725, 0x0726, 0x0727,
		0x0728, 0x0729, 0x0732, 0x0733, 0x0730, 0x0731, 0x0734, 0x0735,
		0x0737, 0x0738, 0x0736, 0x0739, 0x073a, 0x073b, 0x073c, 0x073d,
		0x0747,
};

static u16 b43_phy_ac_rxgain_cfg_saved(const struct b43_phy_ac *ac,
				       unsigned int core, u16 reg)
{
	unsigned int i;

	if (reg == 0x073e)
		return ac->rxgain_cfg_saved[core][25];
	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_rxgain_cfg_regs); i++)
		if (b43_phy_ac_rxgain_cfg_regs[i] == reg)
			return ac->rxgain_cfg_saved[core][i];
	WARN_ON(1);
	return 0;
}

/*
 * RX gain configuration read-back (94 ops).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   27769-27930]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   22981-23142]
 */
static void b43_phy_ac_rxgain_save(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	static const u16 bbmult_off[B43_PHY_AC_MAX_CORES] = {
		0x0063, 0x0067, 0x006b
	};
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core, i;

	b43_phy_ac_cal_040f_save(dev);

	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		u16 stride = (u16)(core * 0x200);

		/* The 25 gain registers, in the observed order. */
		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_rxgain_cfg_regs); i++)
			ac->rxgain_cfg_saved[core][i] =
				b43_phy_read_log(dev, b43_phy_ac_rxgain_cfg_regs[i] + stride);

		/* The bbmult cell, read and discarded. */
		b43_actab_read_log(dev, B43_ACTAB_IQLOCAL, bbmult_off[core], 1);

		/*
		 * The three gain codes of table 7 at 0x0100 + core + 3 * i,
		 * which rxgain_restore() writes back.
		 */
		for (i = 0; i < 3; i++)
			b43_actab_read_bulk(dev, B43_ACTAB_RFSEQ,
					    (u16)(0x0100 + core + i * 3), 16, 1,
					    &ac->rfseq_gain_saved[core][i]);

		ac->rxgain_cfg_saved[core][25] = b43_phy_read_log(dev, 0x073e + stride);
	}
}

/*
 * RX gain configuration apply (146 ops).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   27932-28084]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   23144-23296]
 */
static void b43_phy_ac_rxgain_set(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	/*
	 * Phase 1: per-core MODs, as core 0's registers (+0x200 per core), in
	 * the capture's order.
	 */
	struct mod_op { u16 reg; u16 mask; u16 val; u16 bw_step; u8 from; };
	static const struct mod_op phase1[52] = {
		{ 0x073e, 0x0010, 0x0000 }, { 0x073e, 0x0020, 0x0000 },
		{ 0x073e, 0x1000, 0x1000 }, { 0x0721, 0x0001, 0x0001 },
		{ 0x0729, 0x0001, 0x0001 }, { 0x073a, 0x0007, 0, .from = B2J_73A_07 },
		{ 0x0725, 0x0020, 0x0020 }, { 0x0739, 0x007e, 0, .from = B2J_739_7E },
		{ 0x0725, 0x0002, 0x0002 }, { 0x073a, 0x0008, 0, .from = B2J_73A_08 },
		{ 0x0725, 0x0040, 0x0040 }, { 0x073a, 0x0010, 0x0010 },
		{ 0x0725, 0x0080, 0x0080 }, { 0x073a, 0x0060, 0, .from = B2J_73A_60 },
		{ 0x0725, 0x0100, 0x0100 }, { 0x0729, 0x0020, 0x0000 },
		{ 0x0721, 0x0020, 0x0020 }, { 0x0729, 0x0040, 0x0000 },
		{ 0x0721, 0x0040, 0x0040 }, { 0x0729, 0x1000, 0x0000 },
		{ 0x0721, 0x1000, 0x1000 }, { 0x0729, 0xe000, 0x0000 },
		{ 0x0721, 0x2000, 0x2000 }, { 0x0728, 0x3800, 0x0000 },
		{ 0x0721, 0x4000, 0x4000 }, { 0x0729, 0x0400, 0x0000 },
		{ 0x0721, 0x0400, 0x0400 }, { 0x0728, 0x0002, 0x0000 },
		{ 0x0720, 0x0002, 0x0002 }, { 0x0729, 0x0020, 0x0020 },
		{ 0x0729, 0x0200, 0x0200 }, { 0x0721, 0x0200, 0x0200 },
		{ 0x0736, 0x0040, 0x0000 }, { 0x0724, 0x0040, 0x0040 },
		{ 0x0736, 0x0100, 0x0000 }, { 0x0724, 0x0100, 0x0100 },
		{ 0x0736, 0x0010, 0x0000 }, { 0x0724, 0x0010, 0x0010 },
		{ 0x0736, 0x0200, 0x0200 }, { 0x0724, 0x0200, 0x0200 },
		{ 0x0736, 0x0020, 0x0020 }, { 0x0724, 0x0020, 0x0020 },
		{ 0x0736, 0x0008, 0x0008 }, { 0x0724, 0x0008, 0x0008 },
		{ 0x0736, 0x0080, 0x0000 }, { 0x0724, 0x0080, 0x0080 },
		{ 0x0736, 0x0004, 0x0000 }, { 0x0724, 0x0004, 0x0004 },
		{ 0x0736, 0x0002, 0x0000 }, { 0x0724, 0x0002, 0x0002 },
		{ 0x0736, 0x0001, 0x0001 }, { 0x0724, 0x0001, 0x0001 },
	};
	/*
	 * Phase 2: 12 MODs after the table read. 0x0735[10:8] and [13:11] are
	 * the bandwidth step, 0/1/2 in their weight, on all 43 d6220 cold
	 * segments. 0x0737[7:0] is the f6 field of the current width's RX-LPF
	 * cell just read back, (cell >> 6) & 0xff, on every d6220 and agcombo
	 * segment.
	 */
	static const struct mod_op phase2[12] = {
		{ 0x0735, 0x0700, 0x0000, .bw_step = 0x0100 }, { 0x0723, 0x0008, 0x0008 },
		{ 0x0735, 0x3800, 0x0000, .bw_step = 0x0800 }, { 0x0723, 0x0010, 0x0010 },
		{ 0x0737, 0x00ff, 0x0000, .from = B2J_LPF }, { 0x0723, 0x0200, 0x0200 },
		{ 0x0735, 0x4000, 0x0000 }, { 0x0723, 0x0020, 0x0020 },
		{ 0x0735, 0x0001, 0x0001 }, { 0x0723, 0x0001, 0x0001 },
		{ 0x0729, 0x0100, 0x0100 }, { 0x0721, 0x0100, 0x0100 },
	};
	const struct b43_phy_ac_rxgain_bw *g = b43_phy_ac_rxgain_bw(dev);
	unsigned int bw = b43_ppr_bw(dev->phy.ac->cal_width);
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core, i;
	u16 lpf;

	/* Header: a save of 0x0401 for rxgain_restore() (pmap #90), two MODs. */
	ac->rfseq_mode_saved = b43_phy_read_log(dev, B43_PHY_AC_RF_SEQ_MODE);
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x0007, (u16)ac->coremask);
	b43_phy_maskset(dev, B43_PHY_AC_RF_SEQ_MODE, (u16)~0x7000, 0x0000);

	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		u16 stride = (u16)(core * 0x200);


		for (i = 0; i < ARRAY_SIZE(phase1); i++)
			b43_phy_maskset(dev, phase1[i].reg + stride,
					(u16)~phase1[i].mask,
					b43_phy_ac_rxgain_field(g, phase1[i].from,
								phase1[i].val));

		b43_actab_read_bulk(dev, B43_ACTAB_RFSEQ,
				    b43_phy_ac_rxlpf_lo_cell[bw][core],
				    16, 1, &lpf);

		for (i = 0; i < ARRAY_SIZE(phase2); i++) {
			u16 val = phase2[i].from == B2J_LPF
				? (u16)((lpf >> 6) & 0xff)
				: (u16)(phase2[i].val + phase2[i].bw_step * bw);

			b43_phy_maskset(dev, phase2[i].reg + stride,
					(u16)~phase2[i].mask, val);
		}

		/* Peek and clear bit 0 of 0x?78. */
		b43_phy_read_log(dev, 0x0678 + stride);
		b43_phy_maskset(dev, 0x0678 + stride, (u16)~0x0001, 0);
	}
}

/* The radio registers loopback_radio_setup() saves and clears. */
static const u16 b43_phy_ac_iqcal_radio_regs[6] = {
	0x0020, 0x0021, 0x0022, 0x0023, 0x003a, 0x003d,
};

struct b43_phy_ac_rad_mod_op {
	u16 reg;
	u16 mask;
	u16 val;
};

/*
 * The ten bit-field MODs of loopback_radio_setup() on 5 GHz, in the order
 * the stock driver emits them.
 */
static const struct b43_phy_ac_rad_mod_op b43_phy_ac_iqcal_config_5g[10] = {
	{ 0x0023, 0x0100, 0x0000 },
	{ 0x003d, 0x0010, 0x0000 },
	{ 0x0023, 0x0020, 0x0000 },
	{ 0x0023, 0x0040, 0x0000 },
	{ 0x0021, 0x0020, 0x0000 },
	{ 0x0021, 0x0004, 0x0004 },
	{ 0x0023, 0x0001, 0x0001 },
	{ 0x0023, 0x0200, 0x0200 },
	{ 0x0021, 0x0003, 0x0000 },
	{ 0x0023, 0x0006, 0x0000 },
};

/*
 * The same ten on 2.4 GHz: 0x0022, 0x003a and 0x0020 where 5 GHz has
 * 0x0023, 0x003d and 0x0021, and the two bits set in 0x0022 are 9 and 7
 * (0x0280 at the end, 0x0201 in 0x0023 on 5 GHz). The masks are the 5 GHz
 * table's on the 2.4 GHz registers, except entries 7 and 8: pmap XOR runs
 * on wl 7.14.164.18 with the R7000's 2.4 GHz radio (b43-next#90), the same
 * on all three cores and all six loopbacks of the capture.
 */
static const struct b43_phy_ac_rad_mod_op b43_phy_ac_iqcal_config_2g[10] = {
	{ 0x0022, 0x0100, 0x0000 },
	{ 0x003a, 0x0010, 0x0000 },
	{ 0x0022, 0x0020, 0x0000 },
	{ 0x0022, 0x0040, 0x0000 },
	{ 0x0020, 0x0020, 0x0000 },
	{ 0x0020, 0x0004, 0x0004 },
	{ 0x0022, 0x0200, 0x0200 },
	{ 0x0022, 0x0080, 0x0080 },
	{ 0x0020, 0x0003, 0x0000 },
	{ 0x0022, 0x0006, 0x0000 },
};

/*
 * Radio 2069 IQ-cal configuration, per core (84 ops): save the six
 * registers for loopback_radio_restore(), zero them, then ten bit-field MODs
 * in the observed order, on the band's registers.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   28085-28200]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   23297-23412]
 */
static void b43_phy_ac_loopback_radio_setup(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	const struct b43_phy_ac_rad_mod_op *configs =
		b43_current_band(dev->wl) == NL80211_BAND_2GHZ ?
		b43_phy_ac_iqcal_config_2g : b43_phy_ac_iqcal_config_5g;
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int core, i;

	for_each_set_bit(core, &ac->coremask, ac->num_cores) {
		u16 stride = (u16)(core * 0x200);

		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_iqcal_radio_regs); i++)
			ac->iqcal_radio_saved[core][i] = b43_radio_read(dev,
				b43_phy_ac_iqcal_radio_regs[i] + stride);

		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_iqcal_radio_regs); i++)
			b43_radio_write(dev,
					b43_phy_ac_iqcal_radio_regs[i] + stride, 0);

		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_iqcal_config_5g); i++)
			b43_radio_maskset(dev, configs[i].reg + stride,
					  (u16)~configs[i].mask,
					  configs[i].val);
	}
}

/*
 * Gain control final apply (129 ops), one round of the loopback gain
 * search. @core_mask is the search round's set: the stock driver emits core
 * 2 on a two-chain board too. @r734_vals is indexed by core number.
 *
 * The loopback gains and the TX gain entry the tone goes out at follow the
 * band: 0x?730 = 0x00b0, 0x?731 = 0x0004 and entry 0 of table 0x20 on
 * 5 GHz, on 7.14 and 6.30 alike; 0x0080, 0x0000 and entry 10 on 2.4 GHz,
 * the same on both chains of the three 2.4 GHz calibrations of the
 * MacBookAir6,1 (two on ch1, one on ch6).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   28201-28359, 28579-28731, 28955-29107, 29331-29432]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   23413-23571, 23791-23943, 24167-24319, 24543-24644]
 */
static void b43_phy_ac_loopback_gain_apply(struct b43_wldev *dev,
					    bool with_peek_preamble,
					    u8 core_mask,
					    const u16 r734_vals[3])
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	bool band_2g = b43_current_band(dev->wl) == NL80211_BAND_2GHZ;
	u16 r730 = band_2g ? 0x0080 : 0x00b0;
	u16 r731 = band_2g ? 0x0000 : 0x0004;
	u16 txgain_entry = band_2g ? 0x000a : 0x0000;
	unsigned int core;

	if (with_peek_preamble) {
		/* Peek 0x?6dc on all three cores. */
		b43_phy_read_log(dev, 0x06dc);
		b43_phy_read_log(dev, 0x08dc);
		b43_phy_read_log(dev, 0x0adc);
	}

	for (core = 0; core < dev->phy.ac->num_cores; core++) {
		u16 stride = (u16)(core * 0x200);
		struct b43_phy_ac_gaincurve gc;
		u16 bbmult_val, gate, inner;

		if (!(core_mask & (1u << core)))
			continue;

		/* Gain registers; 0x?734 is the caller's, per core. */
		b43_phy_write(dev, 0x0730 + stride, r730);
		b43_phy_write(dev, 0x0731 + stride, r731);
		b43_phy_write(dev, 0x0734 + stride, r734_vals[core]);

		/* Set bits 1/2/3 of 0x?722. */
		b43_phy_maskset(dev, 0x0722 + stride, (u16)~0x0002, 0x0002);
		b43_phy_maskset(dev, 0x0722 + stride, (u16)~0x0004, 0x0004);
		b43_phy_maskset(dev, 0x0722 + stride, (u16)~0x0008, 0x0008);

		gate = b43_phy_ac_tbl_write_lock(dev);

		b43_phy_ac_read_gaincurve(dev, txgain_entry, &gc);
		dev->phy.ac->bbmult_meas = gc.bbmult;
		bbmult_val = gc.bbmult;

		/* Its three gain codes into table 0x0007. */
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, (u16)(0x0100 + core),
				     16, 1, &gc.coeff[0]);
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, (u16)(0x0103 + core),
				     16, 1, &gc.coeff[1]);
		b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ, (u16)(0x0106 + core),
				     16, 1, &gc.coeff[2]);

		/* The bbmult into both cells, under a nested lock. */
		inner = b43_phy_ac_tbl_write_lock(dev);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL,
				     (u16)(0x0063 + core * 4),
				     16, 1, &bbmult_val);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL,
				     (u16)(0x0073 + core * 4),
				     16, 1, &bbmult_val);
		b43_phy_ac_tbl_write_unlock(dev, inner);

		b43_phy_ac_tbl_write_unlock(dev, gate);
	}
}

/*
 * The loaded tone played for an RX measurement, 47 ops, shared by
 * loopback_gain_measure() and rxiqcal_tone_measure():
 *
 *   A: one self-contained bbmult read per wired chain
 *   B,  2 ops: commit pulse
 *   C, 13 ops: kick sequence variant
 *   D, 18 ops: b43_phy_ac_rxgain_perchan_tail()
 */
static void b43_phy_ac_rx_tone_play(struct b43_wldev *dev)
{

	b43_phy_ac_bbmult_peek(dev);

	/* B: commit pulse */
	b43_phy_ac_cca_pulse(dev);

	/* C: kick sequence variant */
	b43_phy_ac_run_samples(dev, b43_phy_ac_tone_nsamp(dev), false);

	/* D: common tail */
	b43_phy_ac_rxgain_perchan_tail(dev);
}

/*
 * Wait for the IQ estimator to finish. Bit 0 of 0x0270 is the start flag,
 * which the hardware clears on completion, and the stock driver re-reads it
 * while it stays high. The budget is finite, as for the 0x0380 poll, so that
 * hardware in an unexpected state does not block the kernel.
 */
static void b43_phy_ac_iqest_wait(struct b43_wldev *dev)
{
	u16 v;

	if (read_poll_timeout_atomic(b43_phy_read, v, !(v & 0x0001), 1, 1000,
				     false, dev, 0x0270))
		b43err(dev->wl,
		       "AC-PHY: IQ estimator busy timeout (0x0270 stuck)\n");
}

/*
 * One measurement of the loopback gain search (99 ops).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   28447-28578, 28819-28954, 29195-29330, 29520-29655]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   23659-23790, 24031-24166, 24407-24542, 24732-24867]
 */
static void b43_phy_ac_loopback_gain_measure(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	unsigned int c;

	/* Blocks A to D */
	b43_phy_ac_rx_tone_play(dev);

	/* E: set up 0x0272/0x0271/0x0270, arm, wait, final peek */
	b43_phy_write(dev,    0x0272, 0x0400);
	b43_phy_maskset(dev,  0x0271, (u16)~0x00ff, 0x0020);
	b43_phy_maskset(dev,  0x0270, (u16)~0x0002, 0);
	b43_phy_maskset(dev,  0x0270, (u16)~0x0001, 0x0001);
	b43_phy_ac_iqest_wait(dev);
	b43_phy_read_log(dev, 0x0270);

	/*
	 * F, 12 ops: peek the accumulators 0x?c0-0x?c5, in the observed order
	 * 0x?c3, 0x?c2, 0x?c5, 0x?c4, 0x?c1, 0x?c0.
	 */
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores)
		b43_phy_ac_iq_acc_peek(dev, c, false);

	/* G: per-core bbmult apply (variant) */
	b43_phy_read_log(dev, 0x0464);
	b43_phy_set(dev,      B43_PHY_AC_SAMP_PLAY_CTL, B43_PHY_AC_SAMP_PLAY_STOP);
	b43_phy_mask(dev,     B43_PHY_AC_SAMP_PLAY_CTL, (u16)~0x0004);
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores)
		b43_phy_ac_bbmult_write(dev, c, &dev->phy.ac->bbmult_meas);

	/* H: final pulse */
	b43_phy_ac_cca_pulse(dev);
}

/*
 * Gain sub-block of rxiqcal_tone_measure(), run before each core's
 * measurement on the other wired chains: four peeks and four MODs per chain
 * in core order, one arm and wait, four writes per chain in reverse core
 * order, and one extra peek. With two chains it is one chain each way; the agcombo and the
 * tg789vac run it on both of the other two.
 */
static void rxiqcal_meas_gain_prog_poll(struct b43_wldev *dev, unsigned long others)
{
	unsigned int core, n = 0;
	u8 order[B43_PHY_AC_MAX_CORES];
	/* 0x?20, 0x?28, 0x?21, 0x?29 as found, put back below (pmap #90) */
	u16 saved[B43_PHY_AC_MAX_CORES][4];

	for_each_set_bit(core, &others, dev->phy.ac->num_cores) {
		u16 stride = (u16)(core * 0x200);

		saved[n][0] = b43_phy_read_log(dev, 0x0720 + stride);
		saved[n][1] = b43_phy_read_log(dev, 0x0728 + stride);
		saved[n][2] = b43_phy_read_log(dev, 0x0721 + stride);
		saved[n][3] = b43_phy_read_log(dev, 0x0729 + stride);
		order[n++] = (u8)core;

		b43_phy_maskset(dev, 0x0720 + stride, (u16)~0x0001, 0x0001);
		b43_phy_maskset(dev, 0x0728 + stride, (u16)~0x0001, 0);
		b43_phy_maskset(dev, 0x0721 + stride, (u16)~0x0004, 0x0004);
		b43_phy_maskset(dev, 0x0729 + stride, (u16)~0x0002, 0);
	}

	/* Arm and wait. */
	b43_phy_maskset(dev, 0x0270, (u16)~0x0001, 0x0001);

	b43_phy_ac_iqest_wait(dev);

	/*
	 * Four writes per chain, in reverse core order: 0x?29, 0x?21, 0x?28,
	 * 0x?20, each the value read above (0x0321, 0x7761, 0x0080, 0x0182 in
	 * the captures): pmap #90.
	 */
	while (n--) {
		u16 stride = (u16)(order[n] * 0x200);

		b43_phy_write(dev, 0x0729 + stride, saved[n][3]);
		b43_phy_write(dev, 0x0721 + stride, saved[n][2]);
		b43_phy_write(dev, 0x0728 + stride, saved[n][1]);
		b43_phy_write(dev, 0x0720 + stride, saved[n][0]);
	}

	/* One extra peek of 0x0270. */
	b43_phy_read_log(dev, 0x0270);
}

/*
 * Loopback gain search. The mean power per sample is
 * round(ii / 1024) + round(qq / 1024) and is brought into the window
 * [PWR_LO, PWR_HI] through the index in bits 2:0 of 0x?734, one step of
 * which doubles it (x1.93 on each step the 2.4 GHz captures take).
 *
 * Above the window the index goes down by the steps the excess calls for,
 * at most half of it rounded up; below, it goes up by the steps the deficit
 * calls for. That reproduces the 7.14 sweeps, where every chain's sequence
 * is 4, 2, 1, 0 or a prefix (the halving binds), and the 6.30.223 ones of
 * the MacBookAir6,1: on 5 GHz 4 to 3 at 1.77 times PWR_HI, on 2.4 GHz 0 to
 * 4 from a sixteenth of PWR_LO and 4 to 5 from just under it.
 *
 * A search moves one way only. On 5 GHz it starts at 4, above the window,
 * and the 7.14 sweeps end chains at index 0 with a power under PWR_LO
 * (0x0b33) without raising them; on 2.4 GHz it starts at 0, below it, and
 * no chain comes down. Whether the stock driver would turn back is not in
 * any capture.
 * Derivation and check: "Structure" in docs/rxiq-cal-analysis.md.
 */
#define B43_PHY_AC_LOOPBACK_PWR_LO	0x0b57
#define B43_PHY_AC_LOOPBACK_PWR_HI	0x169e
#define B43_PHY_AC_LOOPBACK_IDX_5G	4
#define B43_PHY_AC_LOOPBACK_IDX_2G	0
#define B43_PHY_AC_LOOPBACK_IDX_MAX	7
#define B43_PHY_AC_LOOPBACK_REG		0x0734

/* Doubling steps from @from up to at least @to: ceil(log2(to / from)). */
static unsigned int b43_phy_ac_loopback_steps(u32 from, u32 to)
{
	unsigned int n = 0;

	if (!from)
		return B43_PHY_AC_LOOPBACK_IDX_MAX;
	while (from < to) {
		from <<= 1;
		n++;
	}
	return n;
}

/*
 * Update the index from the measurement. Returns true when the power is inside
 * the window, or the search cannot move further its way: the search is done
 * and *idx is the value to apply. @up is the search's direction.
 */
static bool b43_phy_ac_loopback_step(struct b43_wldev *dev, unsigned int core,
				     bool up, u8 *idx)
{
	const struct b43_phy_ac_iq_acc *acc;
	unsigned int n;
	u32 pwr;

	if (core >= B43_PHY_AC_MAX_CORES)
		return true;
	acc = &dev->phy.ac->iq_acc[core];
	pwr = b43_tone_pwr(acc->ii[0], acc->qq[0], 1024);

	if (!up && pwr > B43_PHY_AC_LOOPBACK_PWR_HI && *idx) {
		n = b43_phy_ac_loopback_steps(B43_PHY_AC_LOOPBACK_PWR_HI, pwr);
		*idx -= (u8)min_t(unsigned int, n, (*idx + 1) / 2);
		return false;
	}
	if (up && pwr < B43_PHY_AC_LOOPBACK_PWR_LO &&
	    *idx < B43_PHY_AC_LOOPBACK_IDX_MAX) {
		n = b43_phy_ac_loopback_steps(pwr, B43_PHY_AC_LOOPBACK_PWR_LO);
		*idx = (u8)min_t(unsigned int, *idx + n,
				 B43_PHY_AC_LOOPBACK_IDX_MAX);
		return false;
	}
	return true;
}

/*
 * Loopback gain search of b43_phy_ac_rxiqcal(), before the tone
 * measurements. Each round writes the current indices through
 * loopback_gain_apply(), loads the +1 tone and measures it
 * (loopback_gain_measure(), which reads the accumulators with
 * iq_acc_peek()), then advances the indices with b43_phy_ac_loopback_step()
 * until every measured core converges. A converged core leaves the round's
 * set, but the measurement still reads every core (ch132/40: round 4 writes
 * only core 1 and still reads core 0).
 *
 * A core the board does not wire is never measured and follows a fixed
 * schedule of {4, 1, 0}: core 2 on the d6220, on every channel and width.
 * Transcribed from 5 GHz; the rule behind it is unknown, and the 6.30.223
 * captures, the only ones on 2.4 GHz, write no unwired core on either band.
 *
 * With a read oracle it reproduces the d6220 ch36/20 sequence {4,4,4}
 * {2,2,1} {1,1,0} {0,0}, and the MacBookAir6,1's ch6/20 {0,0} {4,4} {4,5}.
 * The round cap is a safety budget; the most observed is 4.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   28201-29655]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   23413-24867]
 */
static void b43_phy_ac_loopback_gain_search(struct b43_wldev *dev)
{
	B43_AC_FN();
	static const u16 unwired_sched[3] = { 4, 1, 0 };
	struct b43_phy_ac *ac = dev->phy.ac;
	bool up = b43_current_band(dev->wl) == NL80211_BAND_2GHZ;
	unsigned long searching = ac->coremask;
	unsigned long unwired = GENMASK(ac->num_cores - 1, 0) & ~ac->coremask;
	u16 r734[B43_PHY_AC_MAX_CORES] = { 0 };
	u8 idx[B43_PHY_AC_MAX_CORES];
	unsigned int round, c;

	for (c = 0; c < B43_PHY_AC_MAX_CORES; c++)
		idx[c] = up ? B43_PHY_AC_LOOPBACK_IDX_2G
			    : B43_PHY_AC_LOOPBACK_IDX_5G;

	for (round = 0; searching; round++) {
		u8 mask = (u8)searching;

		if (round >= 8) {
			b43err(dev->wl,
			       "AC-PHY: loopback gain search did not converge\n");
			break;
		}

		for_each_set_bit(c, &searching, ac->num_cores)
			r734[c] = idx[c];
		if (round < ARRAY_SIZE(unwired_sched)) {
			mask |= (u8)unwired;
			for_each_set_bit(c, &unwired, ac->num_cores)
				r734[c] = unwired_sched[round];
		}

		b43_phy_ac_loopback_gain_apply(dev, round == 0, mask, r734);
		b43_phy_ac_rxiqcal_tone_load(dev, 1);
		b43_phy_ac_loopback_gain_measure(dev);

		for_each_set_bit(c, &searching, ac->num_cores)
			if (b43_phy_ac_loopback_step(dev, c, up, &idx[c]))
				__clear_bit(c, &searching);
	}
}

/*
 * Capture a core's six RX-IQ accumulators into the state: the peeks of
 * 0x?c0-0x?c5 the stock driver emits anyway, in its order (0x?c3, 0x?c2,
 * 0x?c5, 0x?c4, 0x?c1, 0x?c0), with the value kept.
 *
 * @measurement separates the passes that enter the mean from those of the
 * loopback gain search, which read the same registers and must not be
 * averaged; in the captures the search rounds are the only ones preceded by
 * loopback_gain_apply().
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   28517-28527, 28529-28539, 28893-28903, 28905-28915, 29269-29279,
 *   29281-29291, 29594-29604, 29606-29616, 29853-29863, 29908-29918,
 *   30213-30223, 30332-30342]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   23729-23739, 23741-23751, 24105-24115, 24117-24127, 24481-24491,
 *   24493-24503, 24806-24816, 24818-24828, 25125-25135, 25242-25252,
 *   25523-25533, 25614-25624]
 */
static void b43_phy_ac_iq_acc_peek(struct b43_wldev *dev, unsigned int core,
				   bool measurement)
{
	B43_AC_FN();
	struct b43_phy_ac_iq_acc *acc;
	u16 stride = (u16)(core * 0x200);
	u16 ii_hi, ii_lo, qq_hi, qq_lo, iq_hi, iq_lo;
	unsigned int i;
	s64 iq;

	ii_hi = b43_phy_read_log(dev, 0x06c3 + stride);
	ii_lo = b43_phy_read_log(dev, 0x06c2 + stride);
	qq_hi = b43_phy_read_log(dev, 0x06c5 + stride);
	qq_lo = b43_phy_read_log(dev, 0x06c4 + stride);
	iq_hi = b43_phy_read_log(dev, 0x06c1 + stride);
	iq_lo = b43_phy_read_log(dev, 0x06c0 + stride);

	if (core >= B43_PHY_AC_MAX_CORES)
		return;
	acc = &dev->phy.ac->iq_acc[core];

	iq = (s64)(s32)(((u32)iq_hi << 16) | iq_lo);
	if (measurement && !acc->measuring) {
		acc->measuring = true;
		acc->rounds = 0;
		acc->solved = false;
	} else if (!measurement) {
		acc->measuring = false;
	}

	for (i = B43_PHY_AC_IQ_ROUNDS - 1; i > 0; i--) {
		acc->ii[i] = acc->ii[i - 1];
		acc->qq[i] = acc->qq[i - 1];
		acc->iq[i] = acc->iq[i - 1];
	}
	acc->ii[0] = ((u32)ii_hi << 16) | ii_lo;
	acc->qq[0] = ((u32)qq_hi << 16) | qq_lo;
	acc->iq[0] = (s32)iq;
	acc->rounds++;
}

static void rxiqcal_meas_peek_c0_c5(struct b43_wldev *dev, unsigned int core)
{
	b43_phy_ac_iq_acc_peek(dev, core, true);
}

/*
 * Setup of rxiqcal_tone_measure(): 0x0272 is 0x4000 at 20 and 40 MHz and
 * 0x3000 at 80, on the d6220, the agcombo and the tg789vac.
 */
static void rxiqcal_meas_setup(struct b43_wldev *dev)
{
	b43_phy_write(dev,   0x0272,
		      dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_80 ?
		      0x3000 : 0x4000);
	b43_phy_maskset(dev, 0x0271, (u16)~0x00ff, 0x0020);
	b43_phy_maskset(dev, 0x0270, (u16)~0x0002, 0);
}

/* One measurement on every wired chain: arm, wait, peek them in order. */
static void rxiqcal_meas_arm_all(struct b43_wldev *dev, bool measurement)
{
	unsigned int c;

	b43_phy_maskset(dev, 0x0270, (u16)~0x0001, 0x0001);
	b43_phy_ac_iqest_wait(dev);
	b43_phy_read_log(dev, 0x0270);
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 s = (u16)(c * 0x200);

		if (measurement) {
			b43_phy_ac_iq_acc_peek(dev, c, true);
			continue;
		}
		b43_phy_read_log(dev, 0x06c3 + s);
		b43_phy_read_log(dev, 0x06c2 + s);
		b43_phy_read_log(dev, 0x06c5 + s);
		b43_phy_read_log(dev, 0x06c4 + s);
		b43_phy_read_log(dev, 0x06c1 + s);
		b43_phy_read_log(dev, 0x06c0 + s);
	}
}

/*
 * One measurement of the RX IQ calibration, at the loaded tone (143 ops).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   29743-29957, 30045-30381]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   24955-25291, 25379-25663]
 */
static void b43_phy_ac_rxiqcal_tone_measure(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	unsigned int c;

	/* Blocks A to D */
	b43_phy_ac_rx_tone_play(dev);

	rxiqcal_meas_setup(dev);

	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ) {
		/*
		 * On 2.4 GHz every chain is measured at once, twice: with the
		 * radio's IQ-cal loopback set up, then with it torn down, and
		 * the setup taken again for the next tone. No chain's gains are
		 * programmed, on wl 7.14 and 6.30 alike. The coefficients come
		 * from the first measurement; the second is read and not used:
		 * on the R7000 the first gives what wl writes to 0x?a0/0x?a1,
		 * the second and the two together do not.
		 * [capture-ref: router-data/r7000/mmio-cold-2g6.zip; records
		 *   33076-33882]
		 * [capture-ref: router-data/r7000/cold-2g20.zip; cold01-ch1-bw20]
		 * [capture-ref: router-data/macbookair6-1/
		 *   wl-init-20260926-132021.trace.xz; the ch6/20 calibration]
		 */
		rxiqcal_meas_arm_all(dev, true);
		b43_phy_ac_loopback_radio_restore(dev);
		b43_phy_ac_rxgain_perchan_tail(dev);
		rxiqcal_meas_setup(dev);
		rxiqcal_meas_arm_all(dev, false);
		b43_phy_ac_loopback_radio_setup(dev);
	} else {
		for_each_set_bit(c, &dev->phy.ac->coremask,
				 dev->phy.ac->num_cores) {
			rxiqcal_meas_gain_prog_poll(dev,
					       dev->phy.ac->coremask & ~BIT(c));
			rxiqcal_meas_peek_c0_c5(dev, c);
		}
	}

	/* G: per-core bbmult apply, as in loopback_gain_measure(). */
	b43_phy_read_log(dev, 0x0464);
	b43_phy_set(dev,      B43_PHY_AC_SAMP_PLAY_CTL, B43_PHY_AC_SAMP_PLAY_STOP);
	b43_phy_mask(dev,     B43_PHY_AC_SAMP_PLAY_CTL, (u16)~0x0004);
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores)
		b43_phy_ac_bbmult_write(dev, c, &dev->phy.ac->bbmult_meas);

	/* H: final pulse */
	b43_phy_ac_cca_pulse(dev);
}

/*
 * Solve one core's RX-IQ coefficients (a, b) from its measurement rounds,
 * one round per tone: +-f up to 40 MHz, +-f, +-3f, +-4f at 80.
 *
 * The stock driver's RX IQ calibration on the AC-PHY is the
 * frequency-dependent one: per tone the mismatch of b43_iq_mismatch(), the
 * angle and the magnitude averaged over the tones half away from zero, and
 * b43_rx_iq_comp_mismatch() of the means. On the 316 writes of 0x?a1 of
 * `b43trace rxiq-points` (cold d6220, agcombo and tg789vac, d6220 and
 * agcombo hot up) this gives a and b exact on all 316; the plain mean of
 * per-tone (a, b) gave 299 and 257.
 */
static void b43_phy_ac_rxiqcal_solve(struct b43_phy_ac_iq_acc *acc,
				s16 *a_out, s16 *b_out)
{
	unsigned int r, nr;
	s64 mag_sum = 0, ang_sum = 0;
	s32 mag, angle;

	if (acc->solved) {
		*a_out = acc->a;
		*b_out = acc->b;
		return;
	}
	if (acc->rounds < 2) {
		*a_out = 0;
		*b_out = 0;
		return;
	}

	nr = acc->rounds < B43_PHY_AC_IQ_ROUNDS ? acc->rounds
						: B43_PHY_AC_IQ_ROUNDS;
	for (r = 0; r < nr; r++) {
		s32 tone_angle;
		u32 tone_mag;

		if (!acc->ii[r]) {
			*a_out = 0;
			*b_out = 0;
			return;
		}
		b43_iq_mismatch(acc->iq[r], acc->ii[r], acc->qq[r],
				       &tone_angle, &tone_mag);
		ang_sum += tone_angle;
		mag_sum += tone_mag;
	}

	mag = b43_div_near(mag_sum, nr);
	angle = b43_div_near(ang_sum, nr);
	b43_rx_iq_comp_mismatch(angle, mag, &acc->a, &acc->b);
	acc->solved = true;
	*a_out = acc->a;
	*b_out = acc->b;
}

/*
 * The eleven-tap bank the stock driver programs per chain right after the RX
 * IQ coefficients, at 80 MHz only: PHY.WR 0x?6a4 is on every 80 MHz segment
 * that calibrates and on no 20 or 40 MHz one.
 *
 * Each row is an antisymmetric kernel around a 0x0400 centre tap (unity in
 * Q10), taps at distance k equal to c/(k + t) with alternating sign, t about
 * 0.01: the derivative kernel (-1)^k / k, so the frequency-dependent part of
 * the IQ imbalance. Five rows are seen, c = 0, ~60.5, ~121, ~182 and ~208,
 * the same on three boards and every channel.
 *
 * A chain's row follows the slope of its per-tone a over the tones at +-1,
 * +-3, +-4, the part b43_phy_ac_rxiqcal_solve() averages away. On the 56
 * 80 MHz points (d6220, tg789vac, agcombo, cold and hot, bss-up included)
 * the least-squares slope, in units of a per step, separates the rows:
 *
 *   row          0          A           D           B           C
 *   slope     -1.1..1.2  1.7..3.9    4.2..6.0    6.3..8.5    8.9..9.7
 *
 * The bin edges are midpoints of the gaps, not a rule; the bins are not
 * evenly spaced in this slope, so the stock estimator is not exactly this.
 *
 * A negative slope takes the row of its magnitude with the taps in reverse
 * order. On the RT-AC56U's BCM4352 at 36/80 this port measures core 1 at
 * -2.2 to -2.8 on every bring-up, and wl 6.30.163 writes row A reversed
 * there (0x08a4: -12, 15, -20, 30, -60, 0x0400, 61, -30, 20, -15, 12), on
 * both bring-ups read back; the R7000's captures have the same row on its
 * core 2 (0x0aa4 = 0xfff4, mmio-cold-5g36-80.zip and three more).
 */
static const s16 b43_phy_ac_bw80_fir[][11] = {
	{ 0, 0, 0, 0, 0, 0x0400, 0, 0, 0, 0, 0 },
	{ 12, -15, 20, -30, 61, 0x0400, -60, 30, -20, 15, -12 },
	{ 24, -30, 41, -61, 122, 0x0400, -120, 60, -40, 30, -24 },
	{ 37, -46, 61, -92, 184, 0x0400, -180, 91, -60, 45, -36 },
	{ 42, -52, 70, -105, 211, 0x0400, -206, 103, -69, 52, -42 },
};

/* Upper edges of the slope bins above, in units of a per step, times 10. */
static const s16 b43_phy_ac_bw80_fir_edge[] = { 15, 40, 61, 87 };

/*
 * The slope of the per-tone a over the measurement tones of @acc, times 10:
 * least squares over the tone steps, the newest round being the last step.
 */
static int b43_phy_ac_iq_slope10(const struct b43_phy_ac_iq_acc *acc,
				 unsigned int n)
{
	s64 num = 0, den = 0;
	unsigned int j;

	for (j = 0; j < n; j++) {
		int k = b43_phy_ac_tone_steps[n - 1 - j];
		s64 ii = acc->ii[j];
		s64 a16;

		if (!ii)
			return 0;
		a16 = div64_s64(-((s64)acc->iq[j] << 26), ii);	/* a in Q16 */
		num += k * a16;
		den += k * k;
	}
	if (!den)
		return 0;
	/* Q16 per step to tenths per step. */
	return (int)div64_s64(num * 10, den << 16);
}

static void b43_phy_ac_rxiqcal_fir_write(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int n = b43_phy_ac_meas_passes(dev);
	unsigned int c, i;

	if (ac->cal_width != NL80211_CHAN_WIDTH_80)
		return;

	for_each_set_bit(c, &ac->coremask, ac->num_cores) {
		u16 stride = (u16)(c * 0x200);
		const struct b43_phy_ac_iq_acc *acc = &ac->iq_acc[c];
		const s16 *tap;
		int s = acc->rounds >= n ? b43_phy_ac_iq_slope10(acc, n) : 0;
		unsigned int row = 0;

		while (row < ARRAY_SIZE(b43_phy_ac_bw80_fir_edge) &&
		       abs(s) >= b43_phy_ac_bw80_fir_edge[row])
			row++;

		b43_phy_maskset(dev, 0x0210, (u16)~0x0007, 0x0004);
		b43_phy_maskset(dev, 0x0211, (u16)~0x0004, 0);
		b43_phy_maskset(dev, 0x0211, (u16)~0x0002, 0);
		b43_phy_maskset(dev, 0x0212, (u16)~0x000f, 0x000a);
		tap = b43_phy_ac_bw80_fir[row];
		for (i = 0; i < 11; i++)
			b43_phy_write(dev, (u16)(0x06a4 + stride + i),
				      (u16)tap[s < 0 ? 10 - i : i]);
	}
	b43_phy_maskset(dev, 0x0211, (u16)~0x0001, 0x0001);
}

/*
 * Per-chain write of the RX-IQ correction coefficients, then the 80 MHz
 * FIR bank. The coefficients are computed from the accumulators the
 * measurement gathered; on the d6220 attach-to-bss-up capture core 0 gives
 * a = -17, b = 77 and core 1 a = -44, b = 59, what the stock driver writes.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   30382-30385]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   25664-25667]
 */
static void b43_phy_ac_rxiqcal_coeffs_write(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	unsigned int c;

	/* Per core: 0x?a0 (coefficient a) and 0x?a1 (coefficient b) */
	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 stride = (u16)(c * 0x200);
		s16 a, b;

		b43_phy_ac_rxiqcal_solve(&dev->phy.ac->iq_acc[c], &a, &b);
		b43_phy_write(dev, 0x06a0 + stride, (u16)(a & 0x03ff));
		b43_phy_write(dev, 0x06a1 + stride, (u16)(b & 0x03ff));
	}

	b43_phy_ac_rxiqcal_fir_write(dev);
}

/*
 * Radio 2069 IQ-cal teardown (12 ops): restore what loopback_radio_setup()
 * saved.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   30386-30397]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   25668-25679]
 */
static void b43_phy_ac_loopback_radio_restore(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	unsigned int c, i;

	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 stride = (u16)(c * 0x200);

		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_iqcal_radio_regs); i++)
			b43_radio_write(dev,
					b43_phy_ac_iqcal_radio_regs[i] + stride,
					dev->phy.ac->iqcal_radio_saved[c][i]);
	}
}

/*
 * The RX gain state rxgain_save() kept, back (185 ops): per wired chain, the
 * saved gain codes written back around a read of the gain curve at 0x40 and
 * its bbmult written twice, then the gain registers restored.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   30398-30613]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   25680-25895]
 */
static void b43_phy_ac_rxgain_restore(struct b43_wldev *dev)
{
	B43_AC_FN();
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	u16 bbmult_val;

	/*
	 * The gain registers restored, 27 per core in the stock driver's order,
	 * which is not by address (0x0727 before 0x0726, 0x0737 before 0x0736),
	 * as core 0's (+0x200 per core). 0x?678 gets 0x0008, the others the
	 * value rxgain_save() saved.
	 */
	static const u16 reset_regs[27] = {
		0x073e, 0x0678, 0x0720, 0x0721, 0x0722, 0x0723, 0x0724, 0x0725,
		0x0727, 0x0726, 0x0728, 0x0729, 0x0732, 0x0733, 0x0730, 0x0731,
		0x0734, 0x0735, 0x0737, 0x0738, 0x0736, 0x0739, 0x073a, 0x073b,
		0x073c, 0x073d, 0x0747,
	};
	unsigned int c, i;

	/* RF_SEQ_MODE as rxgain_set() found it (pmap #90) */
	b43_phy_write(dev, B43_PHY_AC_RF_SEQ_MODE, dev->phy.ac->rfseq_mode_saved);

	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
		u16 stride = (u16)(c * 0x200);
		struct b43_phy_ac_gaincurve gc;
		u16 outer, inner;

		/* The three saved gain codes */
		for (i = 0; i < 3; i++)
			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ,
					     (u16)(0x0100 + c + i * 3),
					     16, 1, &dev->phy.ac->rfseq_gain_saved[c][i]);

		outer = b43_phy_ac_tbl_write_lock(dev);

		/* Gain curve entry 0x0040 */
		b43_phy_ac_read_gaincurve(dev, 0x0040, &gc);
		bbmult_val = gc.bbmult;

		/* The three gain codes again, same values. */
		for (i = 0; i < 3; i++)
			b43_actab_write_bulk(dev, B43_ACTAB_RFSEQ,
					     (u16)(0x0100 + c + i * 3),
					     16, 1, &dev->phy.ac->rfseq_gain_saved[c][i]);

		/* The bbmult into both cells, nested in the gain codes' lock */
		inner = b43_phy_ac_tbl_write_lock(dev);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL,
				     (u16)(0x0063 + c * 4), 16, 1, &bbmult_val);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL,
				     (u16)(0x0073 + c * 4), 16, 1, &bbmult_val);
		b43_phy_ac_tbl_write_unlock(dev, inner);
		b43_phy_ac_tbl_write_unlock(dev, outer);

		/* The bbmult cells again, under a lock of their own */
		inner = b43_phy_ac_tbl_write_lock(dev);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL,
				     (u16)(0x0063 + c * 4), 16, 1, &bbmult_val);
		b43_actab_write_bulk(dev, B43_ACTAB_IQLOCAL,
				     (u16)(0x0073 + c * 4), 16, 1, &bbmult_val);
		b43_phy_ac_tbl_write_unlock(dev, inner);

		for (i = 0; i < ARRAY_SIZE(reset_regs); i++)
			b43_phy_write(dev,
				      (u16)(reset_regs[i] + stride),
				      reset_regs[i] == 0x0678 ?
				      dev->phy.ac->r0678_rxgain[c] :
				      b43_phy_ac_rxgain_cfg_saved(dev->phy.ac, c,
								  reset_regs[i]));
	}
}

/*
 * The registers of b43_phy_ac_probe_peek(). Reading the peeks and the mode
 * change on 0x0520[3:2] (probe_mode_next()) as a probe is an
 * interpretation; what they are for (a calibration measurement, an EVM
 * check) is not documented.
 */
static const u16 b43_phy_ac_probe_chain_regs[B43_PHY_AC_MAX_CORES][4] = {
	{ 0x07af, 0x07b3, 0x07ab, 0x07b1 },
	{ 0x09af, 0x09b3, 0x09ab, 0x09b1 },
	{ 0x0baf, 0x0bab, 0x0bb3, 0x0bb1 },
};

static const u16 b43_phy_ac_probe_tail_regs[4] = {
	0x0523, 0x0529, 0x0528, 0x0527,
};

/*
 * The peeks at the head of every probe iteration: four per wired chain,
 * then the four shared ones. Core 2 reads its four in a different order
 * (agcombo and tg789vac alike); the d6220 does not wire it.
 */
static void b43_phy_ac_probe_peek(struct b43_wldev *dev)
{
	unsigned int c, k;

	for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores)
		for (k = 0; k < ARRAY_SIZE(b43_phy_ac_probe_chain_regs[0]); k++)
			b43_phy_read_log(dev, b43_phy_ac_probe_chain_regs[c][k]);
	for (k = 0; k < ARRAY_SIZE(b43_phy_ac_probe_tail_regs); k++)
		b43_phy_read_log(dev, b43_phy_ac_probe_tail_regs[k]);
}

/*
 * Return the current 0x0520[3:2] and step it to the next wired chain: the
 * field selects a chain, walked in turn (0, 1 on the d6220, 0, 1, 2 on the
 * tg789vac). It lives in ac->probe_mode because the stock driver never
 * resets it: the walk runs on across probe blocks.
 */
static u16 probe_mode_next(struct b43_phy_ac *ac)
{
	u16 cur = ac->probe_mode;
	unsigned int c = find_next_bit(&ac->coremask, ac->num_cores,
				       (cur >> 2) + 1);

	if (c >= ac->num_cores)
		c = find_next_bit(&ac->coremask, ac->num_cores, 0);
	ac->probe_mode = (u16)(c << 2);
	return cur;
}

/*
 * The stock driver's read of a 32-bit SHM counter: high half, low half, high
 * half again. Nothing here consumes the counters; a consumer would have to
 * re-read the low half when the two high halves differ.
 */
static void b43_phy_ac_wd_shm_peek32(struct b43_wldev *dev, u16 lo_off)
{
	b43_shm_read16(dev, B43_SHM_SHARED, (u16)(lo_off + 2));
	b43_shm_read16(dev, B43_SHM_SHARED, lo_off);
	b43_shm_read16(dev, B43_SHM_SHARED, (u16)(lo_off + 2));
}

/*
 * Zero the six-word ucode statistics window, the clear half of the
 * latch-and-clear: b43_phy_ac_wd_stats_tail() reads the window, this zeroes
 * it, and without it the counters saturate. The latch reads up to 0x0314,
 * the clear stops at 0x0312, as in every capture.
 *
 * Two callers in different phases: the watchdog tick, after the TSSI peek,
 * and cal_idle_tssi_suspended(), after the RX suspend.
 */
static void b43_phy_ac_wd_stats_clear(struct b43_wldev *dev)
{
	u16 off;

	for (off = 0x0308; off <= 0x0312; off += 2)
		b43_shm_write16(dev, B43_SHM_SHARED, off, 0);
}

/*
 * Ask the microcode for a noise sample; it answers with
 * B43_IRQ_NOISESAMPLE_OK and the core calls b43_phy_ac_noise_sample_done().
 * The vendor writes the command bit alone, without reading MACCMD.
 */
static void b43_phy_ac_noise_sample_request(struct b43_wldev *dev)
{
	b43_write32(dev, B43_MMIO_MACCMD, B43_MACCMD_BGNOISE);
	dev->phy.ac->noise_pending = true;
}

/*
 * The phase peeks and, with @arm_tone, the tone generator pair.
 *
 * Separate from b43_phy_ac_wd_sample_phase_opt() because on entering the
 * probe phase the capture puts them between the four scattered cells of the
 * sweep and the mode change, while in steady state they come after both;
 * see docs/retrace-todo.md.
 */
static bool b43_phy_ac_wd_peek(struct b43_wldev *dev, bool arm_tone)
{
	if (!b43_mac_try_suspend(dev))
		return false;
	b43_phy_ac_probe_peek(dev);
	if (arm_tone) {
		b43_phy_write(dev, 0x0554, 0x0bb8);
		b43_phy_write(dev, 0x0555, 0x0bb8);
	}
	b43_mac_enable(dev);
	return true;
}

/* The mode change that closes the turn, separate for the same reason. */
static bool b43_phy_ac_wd_mode_next(struct b43_wldev *dev)
{
	if (!b43_mac_try_suspend(dev))
		return false;
	b43_phy_maskset(dev, 0x0520, (u16)~0x000c,
			probe_mode_next(dev->phy.ac));
	b43_mac_enable(dev);
	return true;
}

/*
 * Sampling phase: the phase peeks with the MAC suspended, the statistics
 * clear and the next 0x0520[3:2] mode, the same continuous walk as the probe
 * cycle (verified over 21 consecutive instances).
 *
 * The peek and the tone pair are optional because the probe-phase ticks
 * differ. On cold01 the twenty ticks are:
 *
 *   tick 0        poll, peek, 0x0554/0x0555, clear, mode
 *   ticks 1, 2    poll, latch, clear, mode              <- no peek
 *   ticks 3..18   poll, latch, peek, clear, mode        <- full shape
 *   tick 9        as above, with the tempsense after the poll
 *   tick 19       poll, tempsense, end of the phase
 *
 * The steady-state tick is the full shape.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   31063-31099, 31327-31335, 31496-31504, 31665-31699, 31860-31894,
 *   32055-32089, 32250-32284, 32445-32479, 32640-32674, 33397-33431,
 *   33592-33626, 33787-33821, 33982-34016, 34177-34211, 34372-34406,
 *   34567-34601, 34762-34796, 35024-35058, 35286-35320]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   26290-26473, 26660-26668, 26835-27070, 27793-27827, 27988-28022,
 *   28183-28217, 28384-28418]
 */
static bool b43_phy_ac_wd_sample_phase_opt(struct b43_wldev *dev, bool peek,
					   bool arm_tone)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	B43_AC_FN();

	if (peek && !b43_phy_ac_wd_peek(dev, arm_tone))
		return false;

	/*
	 * The window clear arms the next sample (in brcmsmac the four
	 * M_PWRIND_MAP are cleared and MCMD_BG_NOISE issued together), so it
	 * is not done over a sample in flight, as brcmsmac's
	 * sampling_in_progress does.
	 */
	if (!ac->noise_pending) {
		b43_phy_ac_wd_stats_clear(dev);
		b43_phy_ac_noise_sample_request(dev);
	}
	return b43_phy_ac_wd_mode_next(dev);
}

/*
 * SHM statistics poll, with the MAC active, in the reference tick's order:
 * four scattered words, the 0x0768-0x078a sweep, two hi/lo/hi passes over
 * the six 32-bit counters, the counters at 0x07e0, 0x07e4 and 0x07dc, the
 * 0x07d6-0x07da group and two trailing words. b43 has no use for the
 * counters: they are read for the stock driver's bus order.
 *
 * The three shapes the captures show:
 *
 *   @head_sweep, @ctr32_passes   where
 *   true, 2                      the full shape
 *   true, 0                      sweep only: the three polls of the up path
 *   false, 1                     second half, one pass: the MAC config block
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   12894-12956, 12961-13003, 13481-13523, 13540-13582, 30919-31061,
 *   31100-31309, 31336-31478, 31505-31647, 31700-31842, 31895-32037,
 *   32090-32232, 32285-32427, 32480-32622, 32675-32817, 33432-33574,
 *   33627-33769, 33822-33964, 34017-34159, 34212-34354, 34407-34549,
 *   34602-34744, 34797-35006, 35059-35268, 35321-35463]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   8581-8643, 8649-8691, 9173-9215, 9229-9271, 26124-26212, 26214-26272,
 *   26474-26616, 26669-26757, 26759-26817, 27071-27213, 27828-27970,
 *   28023-28165, 28218-28306, 28308-28366, 28419-28567, 28587-28591,
 *   29136-29140]
 */
static void b43_phy_ac_wd_stats_poll_opt(struct b43_wldev *dev,
					 bool head_sweep,
					 unsigned int ctr32_passes)
{
	B43_AC_FN();
	static const u16 ctr32[6] = {
		0x0768, 0x076c, 0x0770, 0x0774, 0x0778, 0x077c
	};
	unsigned int i, pass;
	u16 off;

	if (head_sweep) {
		b43_phy_ac_wd_head_words(dev, false);
		b43_phy_ac_wd_flat_sweep(dev);
	}

	if (!ctr32_passes)
		return;

	for (pass = 0; pass < ctr32_passes; pass++) {
		if (pass == 1)
			B43_AC_CORE_SITE(dev, BEACON_WD);
		for (i = 0; i < ARRAY_SIZE(ctr32); i++)
			b43_phy_ac_wd_shm_peek32(dev, ctr32[i]);
	}

	/* The poll closes with the three counters outside the list. */
	b43_phy_ac_wd_shm_peek32(dev, 0x07e0);
	b43_phy_ac_wd_shm_peek32(dev, 0x07e4);
	b43_phy_ac_wd_shm_peek32(dev, 0x07dc);

	for (off = 0x07d6; off <= 0x07da; off += 2)
		b43_shm_read16(dev, B43_SHM_SHARED, off);
	b43_shm_read16(dev, B43_SHM_SHARED, 0x015a);
	b43_shm_read16(dev, B43_SHM_SHARED, 0x014e);
}

/* Closing re-read of the window zeroed at the head, plus 0x008c. */
static void b43_phy_ac_wd_stats_tail(struct b43_wldev *dev)
{
	u32 pwr[B43_PHY_AC_MAX_CORES] = { 0 };
	u16 noise[B43_PHY_AC_MAX_CORES] = { 0 };
	u16 off;

	b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_JSSIAUX);
	for (off = 0x0308; off <= 0x0314; off += 2) {
		u16 v = b43_shm_read16(dev, B43_SHM_SHARED, off);
		unsigned int core = (off - 0x0308) / 4;

		/*
		 * One 32-bit cell per chain from 0x0308: the CRS thresholds
		 * follow its low word (b43_phy_ac_crs_note_noise()), the
		 * survey's noise the whole cell. 0x0314 is read for the
		 * latch-and-clear only.
		 */
		if (core >= B43_PHY_AC_MAX_CORES)
			continue;
		if (off & 2)
			pwr[core] |= (u32)v << 16;
		else
			pwr[core] = noise[core] = v;
	}
	b43_phy_ac_crs_note_noise(dev, noise);
	b43_noise_pwr_report(dev, pwr, dev->phy.ac->num_cores);
}

static void b43_phy_ac_wd_stats_poll(struct b43_wldev *dev)
{
	b43_phy_ac_wd_stats_poll_opt(dev, true, 2);
}

/*
 * The calibrations again when the temperature has moved by
 * b43_phy_ac_temp_delta() since the last ones, as b43_phy_ac_bss_up() runs
 * them on a live interface, where the channel allows it. The stock
 * driver's own trigger is not in a capture: none spans such a change.
 */
static bool b43_phy_ac_temp_recal(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;

	if (!b43_phy_ac_temp_recal_due(dev) ||
	    !b43_phy_ac_may_calibrate_tx(dev))
		return true;
	b43dbg(dev->wl, "AC-PHY: %d deg C, calibrated at %d: calibrating\n",
	       ac->temp, ac->temp_cal);
	if (!b43_phy_ac_calibrate(dev))
		return false;
	ac->crs_update_pending = true;
	return true;
}

/*
 * Thermal throttling, as the stock driver's
 * wlc_phy_stf_chain_temp_throttle_acphy() does it (the D6220's wl.o): at
 * or above tempthresh TX goes down to one chain, and comes back to all of
 * them at tempthresh - temps_hysteresis or below; RX keeps every chain.
 * The defaults are its wlc_phy_attach()'s: tempthresh 150 when the SROM
 * has 0 or 255, temps_hysteresis 5 when it has 0 or 15. On a BCM4360 of
 * boardtype 0x111 or 0x117 (the MacBookAir6,1's) it takes 120 whatever the
 * SROM says. Every BCM4360 here takes 120 at most: the readings are this
 * driver's (b43_phy_ac_temp_update()), and where the fit is off the
 * threshold moves with it.
 *
 * One chain carries one stream: the TX path sends every rate of a throttled
 * interface on one (b43_txhdr_ac_one_stream()), and the TX core cells of
 * the microcode's own frames follow b43_phy_ac_chain_pair().
 */
static int b43_phy_ac_tempthresh(struct b43_wldev *dev)
{
	u8 t = dev->dev->bus_sprom->tempthresh;
	int thresh = (t == 0 || t == 0xff) ? 150 : t;

	if (dev->dev->chip_id == 0x4360)
		thresh = min(thresh, 120);
	return thresh;
}

static int b43_phy_ac_temps_hysteresis(struct b43_wldev *dev)
{
	u8 h = dev->dev->bus_sprom->temps_hysteresis;

	return (h == 0 || h == 0xf) ? 5 : h;
}

static bool b43_phy_ac_temp_throttle(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	int thresh = b43_phy_ac_tempthresh(dev);
	bool throttle = ac->thermal_throttled;

	if (!ac->temp_valid)
		return true;
	if (!throttle && ac->temp >= thresh)
		throttle = true;
	else if (throttle &&
		 ac->temp <= thresh - b43_phy_ac_temps_hysteresis(dev))
		throttle = false;
	if (throttle == ac->thermal_throttled)
		return true;

	if (!b43_mac_try_suspend(dev))
		return false;
	if (throttle)
		b43warn(dev->wl,
			"AC-PHY: %d deg C, threshold %d: TX on one chain\n",
			ac->temp, thresh);
	else
		b43info(dev->wl, "AC-PHY: %d deg C: TX on every chain again\n",
			ac->temp);
	WRITE_ONCE(ac->thermal_throttled, throttle);
	b43_phy_ac_bss_cc_update(dev, B43_PHY_AC_CHAIN_TXPWR);
	b43_phy_ac_chainmask_block(dev, B43_PHY_AC_CHAIN_TXPWR);
	b43_mac_enable(dev);
	return true;
}

/*
 * The second half of a watchdog turn: statistics poll, optional
 * tempsense (@tempsense, MAC suspended), latch of the SHM window (@tail).
 */
static bool b43_phy_ac_wd_body(struct b43_wldev *dev, bool tempsense,
			       bool tail)
{
	b43_phy_ac_wd_stats_poll(dev);

	if (tempsense) {
		if (!b43_mac_try_suspend(dev))
			return false;
		b43_phy_ac_tempsense(dev);
		b43_mac_enable(dev);
		if (!b43_phy_ac_temp_recal(dev))
			return false;
		if (!b43_phy_ac_temp_throttle(dev))
			return false;
	}

	if (tail)
		b43_phy_ac_wd_stats_tail(dev);
	return true;
}

/*
 * Watchdog turns between two temperature readings: the SROM's
 * temps_period, or 10 when unprogrammed (the four-bit field reads 0xf; 0
 * is no programmed value either). The d6220, the agcombo and the DSL-3580L
 * leave it unprogrammed and measure every 10 s; the tg789vac programs 5.
 */
static unsigned int b43_phy_ac_temps_period(struct b43_wldev *dev)
{
	u8 p = dev->dev->bus_sprom->temps_period;

	return (p == 0 || p == 0xf) ? 10 : p;
}

/*
 * The region 0x00e0-0x015e read whole, one turn in thirty.
 *
 * The capture shows an `OBJ.BULKR len=128` and the 64 words, the tracer's
 * mark of a stock region read; b43 has no region accessor on shared memory,
 * so these are 64 single reads.
 *
 * Whether this runs on every channel or only on radar channels is not
 * known: the segments that reach thirty turns are exactly the radar ones.
 * Every channel is the simpler assumption.
 */
static void b43_phy_ac_wd_region_dump(struct b43_wldev *dev)
{
	u16 off;

	B43_AC_FN();
	for (off = 0x00e0; off <= 0x015e; off += 2)
		b43_shm_read16(dev, B43_SHM_SHARED, off);
}

/*
 * One watchdog turn in the stock driver's order: the sampling phase (peek
 * group, window clear, mode change), then the body (statistics, tempsense
 * where due, latch). In steady state the stock driver runs it about once a
 * second and a tempsense every temps_period turns; b43 calls it from
 * b43_phy_ac_op_pwork_1sec(). The poll latches and clears the ucode
 * statistics: 0x0308 is the noise sample the CRS thresholds follow, the rest
 * is cleared so that it does not saturate. Reference tick:
 * router-data/d6220/wl-diag-wl1-steady-tick-ch36-bw20.txt.
 *
 * @wd_turns counts from the bring-up and survives channel changes, like a
 * free-running timer: the tempsense falls every b43_phy_ac_temps_period()
 * turns, the region dump every thirty, and on hot cycles the phase starts
 * anywhere in the period. @wd_switch_turns counts from the channel change
 * and shapes the first turns:
 *
 *   turn 0        statistics only, no latch: the window cleared at the end
 *                 of the switch has not counted yet
 *   turn 1        peek, 0x0554/0x0555, clear, mode, statistics, latch,
 *                 then CRS block E where the availability check is
 *                 pending (otherwise at the end of the bring-up)
 *   turns 2, 3    clear, mode, statistics, latch        <- no peek
 *   turns 4..     full shape
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   29136-29140]
 */
void b43_phy_ac_watchdog(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int k = ac->wd_switch_turns;
	bool half_turn = false;

	B43_AC_FN();

	if (k == 0 && ac->wd_entry_turn) {
		/*
		 * The entry turn has the full shape: the four scattered cells,
		 * the peek with the tone, the mode change, then the whole
		 * sweep; the sample armed at the end of the bring-up has not
		 * arrived and the window has counted. See b43_phy_ac_wd_peek().
		 */
		b43_phy_ac_wd_head_words(dev, true);
		if (!b43_phy_ac_wd_peek(dev, true))
			return;
		/*
		 * The entry turn did the tone peek that turn 1 does in steady
		 * state: the next turn is 2.
		 */
		ac->wd_switch_turns = 1;
		/*
		 * After the entry turn there are three turns without a peek,
		 * not two: the stock driver resumes peeking one turn later.
		 * Extending the k rule to k == 4 would also hit cycles without
		 * an entry turn.
		 */
		ac->peek_skip_one = true;
		/*
		 * This is half of a stock callback: the mode change and the
		 * body come together with the next event, so the turn counter
		 * does not advance, or it would run one turn ahead of the stock
		 * driver's.
		 */
		half_turn = true;
	} else if (k == 0) {
		b43_phy_ac_wd_stats_poll(dev);
	} else {
		bool peek = k != 2 && k != 3;

		if (peek && ac->peek_skip_one) {
			peek = false;
			ac->peek_skip_one = false;
		}
		if (!b43_phy_ac_wd_sample_phase_opt(dev, peek, k == 1))
			return;

		/*
		 * On the 43 cold segments the stock driver emits it at turns
		 * 29, 59, 89 and 119 of the phase, and never on the 22 with
		 * fewer than 30 turns. On the 44 up segments the period is the
		 * same and the phase is not, since the counter survives channel
		 * changes.
		 */
		if (ac->wd_turns % 30 == 29)
			b43_phy_ac_wd_region_dump(dev);

		if (!b43_phy_ac_wd_body(dev,
					ac->wd_turns % b43_phy_ac_temps_period(dev) ==
					b43_phy_ac_temps_period(dev) - 1u,
					false))
			return;
	}

	if (!half_turn)
		ac->wd_turns++;
	if (ac->wd_switch_turns < 0xffff)
		ac->wd_switch_turns++;
}

static void b43_phy_ac_op_pwork_1sec(struct b43_wldev *dev)
{
	u16 sm = dev->phy.ac->status_mask;
	static const u16 want = B43_PHY_AC_STATE_RX_WAITED |
				B43_PHY_AC_STATE_RX_OFDM;
	static const u16 forbid = B43_PHY_AC_STATE_RX_CCK |
				  B43_PHY_AC_STATE_CLIP_ALL_DIS |
				  B43_PHY_AC_STATE_CCA_RESET;

	/*
	 * The first round of the periodic work runs with zero delay from
	 * b43_periodic_tasks_setup(), before switch_channel() has released the
	 * PHY. The stock driver runs the tick only in its run window, and
	 * outside that state the skip must be silent: reaching the tempsense's
	 * REQUIRE would set FAULTED, which is sticky and disables every gated
	 * function. MAC_EN is not forbidden: the watchdog suspends the MAC
	 * itself.
	 */
	if (sm & B43_PHY_AC_STATE_FAULTED)
		return;
	if ((sm & want) != want || (sm & forbid))
		return;

	B43_AC_BLOCK(dev, "watchdog");
	b43_phy_ac_watchdog(dev);
}

/*
 * The state the calibrations changed, back (about 2700 ops). @gate is the
 * table gate value of the lock the caller took before
 * rxgain_restore(); block A releases it.
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   30614-36041]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   25896-28591]
 */
void b43_phy_ac_cal_restore(struct b43_wldev *dev, u16 gate)
{
	B43_AC_FN();
	/*
	 * Block D saves the LO DAC and the TX IQ/LO coefficients into @lo_dac
	 * and @txiqlo_coef; b43_phy_ac_down() writes them back.
	 */
	u16 (*lo_dac)[4] = dev->phy.ac->lo_dac;
	u16 (*txiqlo_coef)[3] = dev->phy.ac->txiqlo_coef;
	/*
	 * Called with the MAC suspended, after rxgain_restore(),
	 * in the canonical calibration state: classifier in RX_WAITED, clip
	 * detect disabled on every core.
	 */
	B43_PHY_AC_REQUIRE_HELD(dev, B43_PHY_AC_STATE_MAC_EN);

	/*
	 * Block A, 10 ops: 0x040f as rxgain_save() found it, the
	 * RST2RX kick through force_rf_sequence() with the override gate, then
	 * the unlock of @gate.
	 */
	b43_phy_write(dev, 0x040f, dev->phy.ac->cal_040f_saved);
	b43_phy_ac_force_rf_sequence(dev, B43_PHY_AC_RF_SEQ_RST2RX);
	b43_phy_ac_tbl_write_unlock(dev, gate);

	/*
	 * Block B: one self-contained two-word write to table 0x000c per wired
	 * chain, reapplying at 0x60 + 4 * core the IQ results of the TX IQ/LO
	 * calibration (txiqlo_res_cal) over those of the TX IQ calibration.
	 */
	{
		unsigned int c;

		for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores)
			b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL,
						    (u16)(0x0060 + 4 * c), 16, 2,
						    dev->phy.ac->txiqlo_res_cal[2 * c].v);
	}

	/*
	 * Block C, 10 ops: the final RX release and a gate open,
	 * through the helpers so that status_mask follows the hardware.
	 */
	b43_phy_ac_classctl_write_peeked(dev, false);
	b43_phy_ac_adc_hold(dev, true);
	b43_phy_ac_clip_det(dev, true);
	b43_phy_write(dev, 0x0339, 0x0fff);

	/*
	 * Block D, 49 ops: a table write at 0x5f, then per core the save of the
	 * TX IQ/LO coefficients, four radio reads and the peeks of 0x?a0/0x?a1,
	 * the core's RX-IQ corrector state.
	 */
	{
		static const u16 tbl_5f_val = 0xacdc;
		unsigned int c;

		b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL, 0x005f, 16, 1,
					    &tbl_5f_val);

		for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
			u16 stride = (u16)(c * 0x200);

			/* Coefficients at 0x60 + 4 * c, two words */
			b43_actab_read_bulk(dev, B43_ACTAB_IQLOCAL,
					    (u16)(0x0060 + c * 4),
					    16, 2, &txiqlo_coef[c][0]);
			/* explicit unlock, closing actab_read_bulk()'s scope */
			b43_phy_ac_tbl_write_gate(dev, false);
			/* and at 0x62 + 4 * c, one word */
			b43_actab_read_bulk(dev, B43_ACTAB_IQLOCAL,
					    (u16)(0x0062 + c * 4),
					    16, 1, &txiqlo_coef[c][2]);
			b43_phy_ac_tbl_write_gate(dev, false);

			/*
			 * Radio 0x0002-0x0005 per core, the LO DAC leakage,
			 * kept because the per-core tail rewrites them: they
			 * are cal state, different between the warm and attach
			 * paths.
			 */
			lo_dac[c][0] = b43_radio_read(dev, 0x0002 + stride);
			lo_dac[c][1] = b43_radio_read(dev, 0x0003 + stride);
			lo_dac[c][2] = b43_radio_read(dev, 0x0004 + stride);
			lo_dac[c][3] = b43_radio_read(dev, 0x0005 + stride);
			b43_cal_report(dev, AC_CAL_TXIQLO_COEF, c,
				       txiqlo_coef[c][0], txiqlo_coef[c][1],
				       txiqlo_coef[c][2], lo_dac[c][0],
				       lo_dac[c][1], lo_dac[c][2], lo_dac[c][3]);

			/* Peek the RX-IQ correction coefficients. */
			b43_phy_read_log(dev, 0x06a0 + stride);
			b43_phy_read_log(dev, 0x06a1 + stride);
		}

		/* b43_phy_ac_down() has something to write back. */
		dev->phy.ac->iqlo_saved = true;
	}

	/*
	 * Block E: the AFE gain registers. The CRS registers and the
	 * 0x0910-0x0913 bank of the stock block come with the next noise
	 * sample, b43_phy_ac_crs_block_e().
	 */
	b43_phy_ac_afe_gain_regs_reemit(dev);

	/*
	 * The enable that closes the calibration: blocks A to E run with the
	 * MAC suspended, and what follows does not. It belongs here and not to
	 * the tail below, which on a channel where the calibration did not run
	 * is entered with the MAC already enabled by op_channel_calibrate().
	 */
	b43_mac_enable(dev);
}

/*
 * TX IQ/LO calibration: the six commands of b43_phy_ac_txiqlo_cmds[] on
 * each chain, the same list as the N-PHY rev3 full calibration, at the
 * calibration TX gain of txcal_setup().
 */
static void b43_phy_ac_txiqlo_cal(struct b43_wldev *dev)
{
	B43_AC_FN();
	b43_phy_ac_txcal_setup(dev);
	b43_phy_ac_txcal_tone_play(dev, true);
	b43_phy_ac_txiqlo_run(dev);
	b43_phy_ac_txcal_tone_stop(dev);
}

/*
 * A second TX calibration, the two IQ commands only, at the same TX gain and
 * with the LO cells left as the first one committed them.
 */
static void b43_phy_ac_txiq_cal(struct b43_wldev *dev)
{
	B43_AC_FN();
	b43_phy_ac_cal_chain_restore(dev, true);
	b43_phy_ac_txiq_setup(dev);
	b43_phy_ac_txcal_gain_load(dev);
	b43_phy_ac_txcal_tone_play(dev, false);
	b43_phy_ac_txiq_run(dev);
	b43_phy_ac_txcal_tone_stop(dev);
}

/*
 * RX IQ calibration, frequency dependent: the loopback gain search, one
 * measurement per tone, two up to 40 MHz and six at 80 at the steps of
 * b43_phy_ac_tone_steps, then the coefficients. Returns the gate lock that
 * b43_phy_ac_cal_restore() releases.
 */
static u16 b43_phy_ac_rxiqcal(struct b43_wldev *dev)
{
	B43_AC_FN();
	unsigned int pass, n = b43_phy_ac_meas_passes(dev);
	u16 gate;

	b43_phy_ac_cal_chain_restore(dev, false);
	b43_phy_ac_rxiqcal_setup(dev);
	gate = b43_phy_ac_tbl_write_lock(dev);
	b43_phy_ac_rxgain_save(dev);
	b43_phy_ac_rxgain_set(dev);
	b43_phy_ac_tbl_write_unlock(dev, gate);
	b43_phy_ac_loopback_radio_setup(dev);
	b43_phy_ac_loopback_gain_search(dev);

	for (pass = 0; pass < n; pass++) {
		b43_phy_ac_rxiqcal_tone_load(dev, b43_phy_ac_tone_steps[pass]);
		b43_phy_ac_rxiqcal_tone_measure(dev);
	}

	b43_phy_ac_rxiqcal_coeffs_write(dev);
	b43_phy_ac_loopback_radio_restore(dev);
	gate = b43_phy_ac_tbl_write_lock(dev);
	b43_phy_ac_rxgain_restore(dev);
	return gate;
}

/*
 * The calibrations proper, without the gate and the probe-phase tail. Two
 * callers: the channel bring-up, when the channel is available on entry,
 * and b43_phy_ac_bss_up(), where the capture puts them on a radar channel.
 * The LOFT LUTs are filled from the first TX calibration's LO result and
 * put back to their base after the second.
 */
static bool b43_phy_ac_calibrate(struct b43_wldev *dev)
{
	B43_AC_FN();

	b43_cal_begin(dev, B43_CAL_TXIQLO);
	b43_cal_begin(dev, B43_CAL_RXIQ);

	b43_phy_ac_cal_idle_tssi(dev);
	if (!b43_phy_ac_cal_idle_tssi_suspended(dev))
		return false;
	b43_phy_ac_txiqlo_cal(dev);
	b43_phy_ac_loft_lut_fill(dev);
	b43_phy_ac_txcal_restore(dev);
	b43_phy_ac_txiq_cal(dev);
	b43_phy_ac_loft_lut_reset(dev);
	b43_phy_ac_txcal_restore(dev);
	b43_phy_ac_cal_restore(dev, b43_phy_ac_rxiqcal(dev));
	b43_phy_ac_temp_cal_mark(dev->phy.ac);
	b43_phy_ac_cal_readback(dev);
	return true;
}

/*
 * The radar pulse detection threshold, field 13:8 of PHY 0x02e4.
 *
 * Between the two driver versions the captures cover, it is the only
 * detector register with a different value, and the pulse FIFOs follow it:
 * wl 6.30 on the DSL-3580L writes 0x08 and the FIFOs fill continuously up
 * to saturation, while wl 7.14 on the d6220 writes 0x0f and on about 22700
 * reads of both sweeps they are always empty. 7.14's value is used on every
 * board. The d6220's were empty because its radar was off: the FIFOs fill
 * only with the detector armed (b43_phy_ac_radar_arm()), and armed, bits
 * 13:8 from 0x04 to 0x15 change neither FIFO's sensitivity to known pulses
 * on the RT-AC66U B1.
 */
static void b43_phy_ac_radar_thresh(struct b43_wldev *dev)
{
	b43_phy_maskset(dev, 0x02e4, (u16)~0x3f00, 0x0f00);
}

/*
 * The radar detector armed or not, where the stock driver writes it on every
 * channel bring-up: after the ADC config write of 0x0339, before the 0x033a
 * ladder. Traced on the RT-AC66U B1 under wl 7.14.164.18 at ch 52/80 with
 * the radar on (router-data/rt-ac66u-b1/radar-fifo.zip, radar-on-5g52, ops
 * #10437-#10453):
 *
 *   PHY 025b 0261 0262 0263 0250 0255 0256 025d 0259 025f, SHM 0x0066,
 *   PHY 025c 0260 0264, HOSTF1 bit 13 (B43_HF_RADARW) set
 *
 * Its bring-ups at ch 36 and ch 52 without the radar have none of it but the
 * flag, cleared. The off values are wl's PHY read-back at ch 52/80 with the
 * radar off, the on values the trace's; 025d, 0259 and 025f are the same
 * both ways, and 0x025c bit 0 goes on.
 *
 * At 20 and 40 MHz (router-data/rt-ac66u-b1/radar-widths.zip, the same
 * block in the same order, and read back on the running AP) four of them
 * follow the width, 25/200/25 times the width over 20 MHz in 0x0250 (low
 * byte), 0x0262 and 0x0263, and 0x025b 0x0008 / 0x0010 / 0x001f at 20 / 40
 * / 80; 0x0261 is 0 at every width. 0x025b reads 0x001f with the radar
 * off, the power-on value no bring-up without the radar writes.
 *
 * SHM 0x0066 and the flag blank the detector during the AP's own
 * transmissions. On b43 at ch 36 with the PHY block in, idle, fifo 0 takes
 * two entries every 102.4 ms, the beacon (0x18c words in 5 s); with SHM
 * 0x0066 = 0x0030 and the flag, none; with SHM 0x0066 alone, the beacons
 * again; with the flag and SHM 0x0066 at 0, both FIFOs saturate. So SHM goes
 * before the flag on the way in, as wl writes them, and after it on the way
 * out.
 */
static const struct {
	u16 reg, on, off;
	bool bw_owned;
} b43_phy_ac_radar_block[] = {
	/* The on values of 025b, 0262, 0263 and 0250 are 80 MHz's. */
	{ 0x025b, 0x001f, 0x001f },
	{ 0x0261, 0x0000, 0x0028, true },
	{ 0x0262, 0x0320, 0x0190, true },
	{ 0x0263, 0x0064, 0x0032, true },
	{ 0x0250, 0xac64, 0xac32, true },
	{ 0x0255, 0x06b8, 0x06a8 },
	{ 0x0256, 0x0030, 0x0040 },
	{ 0x025d, 0x0000, 0x0000 },
	{ 0x0259, 0x7f09, 0x7f09 },
	{ 0x025f, 0x5f88, 0x5f88 },
	/* SHM 0x0066 */
	{ 0x025c, 0x0001, 0x0000 },
	{ 0x0260, 0x3206, 0x3207 },
	{ 0x0264, 0x0141, 0x0040 },
};
#define B43_PHY_AC_RADAR_BLOCK_SHM	10
#define B43_PHY_AC_RADAR_BLANK		0x0030

/* An entry's value with the radar on, at this channel's width. */
static u16 b43_phy_ac_radar_on(struct b43_wldev *dev, unsigned int i)
{
	unsigned int k = 1 << b43_ppr_bw(dev->wl->hw->conf.chandef.width);

	switch (b43_phy_ac_radar_block[i].reg) {
	case 0x025b:
		return k == 4 ? 0x001f : 0x0008 * k;
	case 0x0262:
		return 200 * k;
	case 0x0263:
		return 25 * k;
	case 0x0250:
		return 0xac00 | 25 * k;
	default:
		return b43_phy_ac_radar_block[i].on;
	}
}

static void b43_phy_ac_radar_arm(struct b43_wldev *dev, bool on)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	unsigned int i;

	if (!on) {
		b43_mhf_maskset(dev, 0, (u16)~B43_HF_RADARW, 0);
		/*
		 * A bring-up without the radar writes only the flag; what the
		 * arm changed goes back only after an arm.
		 */
		if (!ac->radar_armed)
			return;
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_RADAR, 0);
		/*
		 * Back only what the arm alone changed: the bw_owned registers
		 * belong to the bandwidth setup, which has written them for this
		 * bring-up's width, and 025d, 0259 and 025f are the same both
		 * ways. 0x025b went in for the width of the arm, which may not
		 * be this bring-up's: it goes back whatever the width.
		 */
		for (i = 0; i < ARRAY_SIZE(b43_phy_ac_radar_block); i++)
			if (!b43_phy_ac_radar_block[i].bw_owned &&
			    (b43_phy_ac_radar_block[i].reg == 0x025b ||
			     b43_phy_ac_radar_block[i].on !=
			     b43_phy_ac_radar_block[i].off))
				b43_phy_write(dev,
					      b43_phy_ac_radar_block[i].reg,
					      b43_phy_ac_radar_block[i].off);
		ac->radar_armed = false;
		return;
	}

	B43_AC_FN();
	for (i = 0; i < ARRAY_SIZE(b43_phy_ac_radar_block); i++) {
		if (i == B43_PHY_AC_RADAR_BLOCK_SHM)
			b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_RADAR,
					B43_PHY_AC_RADAR_BLANK);
		b43_phy_write(dev, b43_phy_ac_radar_block[i].reg,
			      b43_phy_ac_radar_on(dev, i));
	}
	b43_mhf_maskset(dev, 0, (u16)~B43_HF_RADARW, B43_HF_RADARW);
	ac->radar_armed = true;
	b43_radar_reset(&ac->radar);
	ac->radar.shift = 2 - b43_ppr_bw(dev->wl->hw->conf.chandef.width);
}

/*
 * One FIFO drained: all the words its level says, as the stock driver reads
 * them, decoded four at a time.
 */
static void b43_phy_ac_radar_fifo(struct b43_wldev *dev, unsigned int fifo,
				  u16 level)
{
	u16 n = min_t(u16, level, B43_RADAR_FIFO_WORDS);
	u16 port = fifo ? 0x0254 : 0x0253;
	u16 w[4];
	unsigned int i;

	for (i = 0; i < n; i++) {
		w[i % 4] = b43_phy_read(dev, port);
		if (i % 4 == 3)
			b43_radar_entry(&dev->phy.ac->radar, fifo, w);
	}
}

/*
 * A turn: the levels, the FIFOs drained, the pulses matched. Returns whether
 * they matched a radar type. 0x0251 and 0x0252 are the fill levels in 16-bit
 * words of the two radar pulse FIFOs, 0x0253 and 0x0254 their data ports:
 * four words a pulse, the levels saturating at 0x05fc. radar_ac.c has the
 * decode and the matching.
 */
static bool b43_phy_ac_cac_poll(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;
	const struct b43_radar_type *t;
	u16 level0, level1;

	/*
	 * The duty alone, not the calibration gate: the poll is in-service
	 * monitoring and outlives the check (cold05: detector read 706 times
	 * from +10.7 s to +147.5 s, 305 of them after the check settles at
	 * +73.6 s).
	 */
	if (!b43_phy_ac_chan_has_radar_duty(dev))
		return false;

	B43_AC_FN();
	b43_mac_suspend(dev);
	level0 = b43_phy_read_log(dev, 0x0251);
	level1 = b43_phy_read_log(dev, 0x0252);
	b43_phy_ac_radar_fifo(dev, 0, level0);
	b43_phy_ac_radar_fifo(dev, 1, level1);
	b43_mac_enable(dev);

	if (!ac->radar_armed)
		return false;
	ac->radar.region = READ_ONCE(dev->wl->radar_region);
	t = b43_radar_match(&ac->radar);
	if (t)
		b43info(dev->wl, "radar: %s pulses\n", b43_radar_type_name(t));
	return !!t;
}

bool b43_phy_ac_radar_poll(struct b43_wldev *dev)
{
	/*
	 * Drained in any case; reported only while mac80211 asks for radar
	 * detection, read here because it does not always say so on a
	 * config call (b43_phy_ac_radar_work()).
	 */
	return b43_phy_ac_cac_poll(dev) && dev->wl->hw->conf.radar_enabled;
}

/*
 * The detector is read while the AP is on a channel with the radar duty
 * (dev->radar_arm), which is the availability check and, after it, the whole
 * time the AP stays on the channel.
 *
 * Not while mac80211 asks for radar detection: a driver without channel
 * contexts learns that from conf->radar_enabled, but not always on a config
 * call. mac80211 creates the context with radar_enabled false, tunes, and
 * turns it on after (_ieee80211_link_use_channel(),
 * ieee80211_recalc_radar_chanctx()); the chandef has not changed, so the
 * emulated change_chanctx does not call the driver. After the check, when
 * start_ap takes the channel again, the poll keyed on radar_enabled stopped
 * for good and the FIFOs filled up undrained. radar_enabled is read here
 * instead, to report. B43_RADAR_POLL_MS is radar_ac.h's.
 */
static void b43_phy_ac_radar_work(struct work_struct *work)
{
	struct b43_wldev *dev = container_of(work, struct b43_wldev,
					     phy.work.work);
	struct b43_wl *wl = dev->wl;

	mutex_lock(&wl->mutex);
	if (likely(b43_status(dev) == B43_STAT_STARTED) && dev->radar_arm) {
		/*
		 * The PHY matches the pulses against the radar types, and
		 * reports a match while mac80211 asks for detection.
		 */
		if (b43_phy_ac_radar_poll(dev))
			ieee80211_radar_detected(wl->hw, NULL);
		ieee80211_queue_delayed_work(wl->hw, &dev->phy.work,
				msecs_to_jiffies(B43_RADAR_POLL_MS));
	}
	mutex_unlock(&wl->mutex);
}

/*
 * The channel availability check. On a channel with the radar duty a first
 * bring-up may not transmit until it completes, so the transmitting
 * calibrations do not run (b43_phy_ac_may_calibrate_tx()) and the check
 * does: an arm and a detector poll.
 *
 * The arm is one maskset on PHY 0x02e4, right after the host-flag clear that
 * opens the post-bring-up tail, with the BSS match row suspended and a first
 * poll turn. A turn is mac_suspend, reads of PHY 0x0251 and 0x0252,
 * mac_enable, on a 150 ms timer: on cold05 680 of 705 gaps are 151 ms, the
 * rest 1.3-1.4 s where the tempsense holds the thread. The timer outlives
 * the check (305 of 706 turns fall after it): its condition is the duty, not
 * the calibration gate.
 */
static void b43_phy_ac_cac_arm(struct b43_wldev *dev)
{
	if (b43_phy_ac_may_calibrate_tx(dev))
		return;

	B43_AC_FN();
	b43_phy_ac_radar_thresh(dev);
	B43_AC_CORE_SITE(dev, CAC_CLOSE);
	b43_phy_ac_cac_poll(dev);
}

/*
 * Block E: the CRS thresholds and the 0x0910 bank, which depend on the
 * sample just latched.
 */
static void b43_phy_ac_crs_block_e(struct b43_wldev *dev)
{
	b43_mac_suspend(dev);

	/*
	 * The eight CRS registers under mask 0x00ff (see b43_phy_ac_crs_regs
	 * for the order), then the per-chain bank. Both come from the noise
	 * rings, whose newest sample was latched just before.
	 */
	b43_phy_ac_crs_write(dev, b43_phy_ac_crs_index(dev, 0), true, true);

	/*
	 * The MAC goes back up and stays up: what follows (the tick's
	 * statistics poll, or CAC turns) runs with the MAC active, each user
	 * suspending it itself. cold01 has a single enable here.
	 */
	b43_mac_enable(dev);
}

/*
 * Completion of the noise sample: the statistics window is read here, and
 * CRS block E follows if the bring-up tail armed it or the index moved.
 * Not the tail of another PHY function but an entry point the core calls
 * from its tasklet, as brcmsmac's brcms_c_dpc() on MI_BG_NOISE.
 *
 * The captures show it is a separate context: of the op classes with at
 * least twenty occurrences, the only ones on a single CPU are the eight
 * reads of this block (0x008c and the 0x0308-0x0314 window, 2665 times
 * each, all on cpu1), while everything around them spreads over both; the
 * last poll read before the latch is on cpu0 1298 times, the latch one op
 * later on cpu1 every time.
 *
 * That the sample is the noise sample is a hypothesis: brcmsmac has no AC
 * PHY, and there the callback does not touch the CRS thresholds.
 */
void b43_phy_ac_noise_sample_done(struct b43_wldev *dev)
{
	struct b43_phy_ac *ac = dev->phy.ac;

	B43_AC_FN();
	b43_phy_ac_wd_stats_tail(dev);

	if (ac->crs_update_pending || b43_phy_ac_crs_moved(dev)) {
		ac->crs_update_pending = false;
		b43_phy_ac_crs_block_e(dev);
	}

	ac->noise_pending = false;
}

/*
 * Everything the driver emits once the bring-up is over: the host-flag
 * clear that opens it, the CAC arm, the noise-sample arm, then events (the
 * watchdog turns, the radar polls, the bss-up, the core's beacon reloads).
 *
 * Separate from b43_phy_ac_cal_restore() because this runs where
 * b43_phy_ac_may_calibrate_tx() says no and the calibration does not: on
 * cold05 the stock driver goes straight from op_channel_calibrate()'s
 * mac_enable to the host-flag clear.
 */
static void b43_phy_ac_post_bringup_tail(struct b43_wldev *dev)
{
	B43_AC_FN();

	/*
	 * Origin of the 0x0520[3:2] walk: 0x0000 on a first bring-up, 0x0004 on
	 * a later channel switch.
	 */
	dev->phy.ac->probe_mode =
		(dev->phy.ac->status_mask & B43_PHY_AC_STATE_FIRST_BRINGUP)
		? 0x0000 : 0x0004;

	b43_mhf_maskset(dev, 0, (u16)~0x4000, 0);

	/* Between the host-flag clear and the beacon reloads, as captured. */
	b43_phy_ac_cac_arm(dev);

	/*
	 * A cell set to 0xffff once per segment, between the LED GPIOs and the
	 * window latch. b43.h does not name it and its purpose is unknown; the
	 * position is invariant.
	 */
	B43_AC_CORE_SITE(dev, BEACON_START);
	b43_shm_write16(dev, B43_SHM_SHARED, 0x0026, 0xffff);

	/*
	 * When the calibrations ran, their last iteration requested a noise
	 * sample, whose completion brings block E; otherwise block E comes
	 * after the latch of the watchdog's first full turn. The latch and
	 * block E come from b43_phy_ac_noise_sample_done(), which the core
	 * calls when the sample is ready.
	 */
	if (b43_phy_ac_may_calibrate_tx(dev))
		dev->phy.ac->crs_update_pending = true;

	/*
	 * The bring-up tail ends here; from now on the flow is events: watchdog
	 * turns, one callback a second, until the radio goes down; radar polls
	 * every 150 ms on radar channels; the bss-up, which there closes the
	 * check and brings the calibrations; the core's template reloads.
	 */
	{
		struct b43_phy_ac *ac = dev->phy.ac;

		ac->wd_switch_turns = 0;
		ac->last_cal_channel = ac->cal_channel;
	}
}

/*
 * The PHY half of `wl down`, emitted when the interface goes down: about
 * 460 ops over 19 ms, ending with the AFE_OFF bank and the PMU release that
 * pairs with the cold preamble's request. Every cold segment has it a
 * second before the rmmod, and every hot up/down segment has it with no
 * rmmod at all.
 *
 * It is not the tail of the channel setup: on cold04 the calibration ends
 * at t=869.844, the watchdog turns run to 889.993, and this block sits at
 * 890.450-890.469. Only the coefficient write-back is cal state, which is
 * why @lo_dac and @txiqlo_coef live in the phy state.
 *
 * b43 reaches it from b43_phy_exit() through software_rfkill(blocked=true).
 * [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   36045-36542]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   28595-29084]
 */
static void b43_phy_ac_down(struct b43_wldev *dev)
{
	B43_AC_FN();
	u16 (*lo_dac)[4] = dev->phy.ac->lo_dac;
	u16 (*txiqlo_coef)[3] = dev->phy.ac->txiqlo_coef;
	u16 gate;

	/*
	 * Entered with the MAC suspended by b43_wireless_core_stop(). The stock
	 * down reads one more statistics counter and drops beacon promiscuity
	 * before its own suspend; both are the core's.
	 *
	 * Third and last pass of the twelve-rate loop, with the second one's
	 * shm prologue: chain mask into the beacon PHY control word, beacon
	 * power offset, zero into 0x00d0, then the chain-mask block. Three
	 * beacon power offset writes on every cold segment and four on every
	 * hot up segment, on every channel and width, unlike the beacon
	 * reloads, whose count the host decides.
	 *
	 * 0x00d0 is a bitfield the ucode slices, left at zero on all 849 writes
	 * of the three boards; a condition that sets it would require revising
	 * this.
	 */
	b43_phy_ac_bss_cc_update(dev, B43_PHY_AC_CHAIN_SETUP);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BEACPWROFF_AC,
			b43_phy_ac_beacon_phyctl1(dev, B43_PHY_AC_CHAIN_SETUP));
	b43_shm_write16(dev, B43_SHM_SHARED, 0x00d0, 0x0000);
	b43_phy_ac_chainmask_block(dev, B43_PHY_AC_CHAIN_SETUP);
	b43_phy_ac_prb_rsp_rate_po(dev, B43_PHY_AC_CHAIN_SETUP);

	/*
	 * Final AFE configuration: peek and lock the gate, then the programming
	 * of txpwrctrl_setup() again on its cached sub-band; the gate stays
	 * locked. The three writes of table 0x21 carry the same payload on
	 * every cold segment, and on 3-core boards this covers 0x0a44 and the
	 * core-2 LUT 0x80 (tg789vac-v2 cold01 #42170-#42579). The bits on
	 * 0x0070/0x0072 (0x8000, 0x4000, 0x0100, 0x0700) are not documented.
	 */
	gate = b43_phy_ac_tbl_write_lock(dev);
	b43_phy_ac_txpwrctrl_program(dev, dev->phy.ac->pa5g_grp);

	b43_phy_ac_tbl_write_unlock(dev, gate);
	b43_phy_ac_afe_gain_regs_reemit(dev);

	/*
	 * Here the stock driver leaves the BSS (INFRA off, DISCPMQ on, then AP
	 * off), toggling the MAC around each write. That is
	 * b43_adjust_opmode()'s from remove_interface, and b43 keeps the MAC
	 * suspended through the down, so a toggle from here would not reach the
	 * register.
	 */
	B43_AC_CORE_SITE(dev, DOWN_OPMODE);
	b43_mhf_maskset(dev, 0, (u16)~0x4000, 0);
	B43_AC_CORE_SITE(dev, DOWN_OPMODE_END);

	/*
	 * Per core: restore the TX IQ/LO coefficients saved in block D ({a, b}
	 * at 0x60 + 4*core, the LO leakage word at 0x62 + 4*core), then the LO
	 * DAC registers and the solved RX-IQ coefficients. Only where block D
	 * ran; see @iqlo_saved in phy_ac.h.
	 *
	 * The solver runs again over the same accumulators and writes the same
	 * pair as the first apply. The stock pair here is what block D's peek
	 * returned, but using the peek would hide the solver's residual on b
	 * from the score (see VAL_TOLERANCE in test/unit/compare.py).
	 */
	if (dev->phy.ac->iqlo_saved) {
		unsigned int c;

		for_each_set_bit(c, &dev->phy.ac->coremask, dev->phy.ac->num_cores) {
			u16 stride = (u16)(c * 0x200);
			s16 a, b;

			b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL,
						    (u16)(0x0060 + c * 4),
						    16, 2, &txiqlo_coef[c][0]);
			b43_actab_write_bulk_scoped(dev, B43_ACTAB_IQLOCAL,
						    (u16)(0x0062 + c * 4),
						    16, 1, &txiqlo_coef[c][2]);
			b43_radio_write(dev, 0x0002 + stride, lo_dac[c][0]);
			b43_radio_write(dev, 0x0003 + stride, lo_dac[c][1]);
			b43_radio_write(dev, 0x0004 + stride, lo_dac[c][2]);
			b43_radio_write(dev, 0x0005 + stride, lo_dac[c][3]);

			b43_phy_ac_rxiqcal_solve(&dev->phy.ac->iq_acc[c], &a, &b);
			b43_phy_write(dev, 0x06a0 + stride, (u16)(a & 0x03ff));
			b43_phy_write(dev, 0x06a1 + stride, (u16)(b & 0x03ff));
		}
	}

	/*
	 * Here the stock down path toggles the MAC once more, switches the LEDs
	 * off and resets the core: b43_wireless_core_stop() and
	 * b43_wireless_core_exit() own that.
	 */
	B43_AC_CORE_SITE(dev, CORE_DOWN);

	/*
	 * The front end powered down, without a save of its own, then the PMU
	 * release.
	 */
	b43_phy_ac_afe_arm(dev, B43_PHY_AC_AFE_OFF, 0x0000, 0x0001);
	b43_phy_ac_pmu_req(dev, true);
}

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   5007-13592]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   677-9281]
 */
/*
 * The secondary carrier sense, IHR 0x06c8: a mask of the 20 MHz sub-channels
 * in the half of the bonded block that does not hold the primary, bit 0 the
 * lowest (#90). wl 7.14 on the 4360 writes 0x000c / 0x0003 at 80 MHz with the
 * primary in the lower / upper 40, 0x0002 / 0x0001 at 40 MHz with it in the
 * lower / upper 20, and nothing at 20 MHz, where this returns 0.
 */
static u16 b43_phy_ac_seccrs_mask(u16 chanspec)
{
	unsigned int sb = b43_phy_ac_chanspec_sb(chanspec), half;

	switch (chanspec & B43_PHY_AC_CHANSPEC_BW_MASK) {
	case B43_PHY_AC_CHANSPEC_BW80:
		half = 2;
		break;
	case B43_PHY_AC_CHANSPEC_BW40:
		half = 1;
		break;
	default:
		return 0;
	}
	return GENMASK(half - 1, 0) << (sb < half ? half : 0);
}

static int b43_phy_ac_op_switch_channel(struct b43_wldev *dev, unsigned int new_channel)
{
	B43_AC_FN();
	struct ieee80211_channel *channel = dev->wl->hw->conf.chandef.chan;
	const struct cfg80211_chan_def *chandef = &dev->wl->hw->conf.chandef;
	enum nl80211_chan_width width = b43_phy_ac_width(chandef);
	const struct b43_phy_ac_channeltab_e_radio2069 *e2069;
	struct b43_phy *phy = &dev->phy;
	u16 off, ifs, gate, freq, seccrs;
	bool stale;

	/*
	 * b43 keeps the MAC active between channel switches, and this runs with
	 * it suspended. Suspend only if not already suspended: on bring-up the
	 * MAC arrives disabled from the core init, and a nested suspend would
	 * raise the refcount without writing, turning the calibration's
	 * enable/suspend pairs into no-ops. The enable is the caller's.
	 *
	 * MAC_EN in status_mask is maintained by b43_mac_suspend() and
	 * b43_mac_enable(); setting it here would desynchronise it from the
	 * refcount.
	 */
	if (!dev->mac_suspended)
		b43_mac_suspend(dev);

	b43info(dev->wl, "phy-ac: set_channel ch%u (%u MHz) start\n",
	       channel->hw_value, channel->center_freq);

	if (phy->radio_ver != 0x2069)
		return -ESRCH;

	if (phy->radio_rev != 4)
		return -ESRCH;

	/*
	 * The table is keyed on the frequency the radio is tuned to, which for
	 * a bonded configuration is the centre of the block: it has rows every
	 * 10 MHz. The primary would pick a 20 MHz row and mistune the
	 * synthesiser (radio 0x08dc in the cold sweep takes radio_raw[3] from
	 * this row).
	 */
	freq = width == NL80211_CHAN_WIDTH_20 ? channel->center_freq
					      : chandef->center_freq1;
	e2069 = b43_phy_ac_get_channeltab_e_r2069(dev, freq);
	if (!e2069)
		return -ESRCH;

	if (dev->dev->chip_id != 0x4352 && dev->dev->chip_id != 0x4360) {
		b43warn(dev->wl,
			"AC-PHY: chip 0x%04x not validated: the transcribed "
			"values are those of the 4352/4360\n",
			dev->dev->chip_id);
		return -EOPNOTSUPP;
	}

	if (dev->phy.ac->tuned &&
	    dev->phy.ac->cal_channel == channel->hw_value &&
	    dev->phy.ac->cal_width == width &&
	    dev->phy.ac->cac_pending == dev->cac_pending &&
	    dev->phy.ac->radar_armed == dev->radar_arm)
		return 0;

	/*
	 * A previous switch released the forced HT clock at its end; hold it
	 * again while the PHY is reprogrammed. After a core reset it is held
	 * already and tuned is clear.
	 */
	if (dev->phy.ac->tuned)
		bcmn_core_set_clockmode(dev->dev->bdev, BCMN_CLKMODE_FAST);

	/*
	 * The chanspec heads a channel switch, right before its first PHY op.
	 * On the first switch after the RF bring-up it is already there, and
	 * the stock driver writes it once.
	 */
	if (dev->phy.ac->chanspec != b43_phy_ac_chanspec(chandef))
		b43_phy_ac_write_chanspec(dev);

	dev->phy.ac->cac_pending = dev->cac_pending;
	dev->phy.ac->tuned = false;
	dev->phy.ac->cal_channel = channel->hw_value;
	dev->phy.ac->cal_width = width;
	dev->phy.ac->cal_freq = freq;
	B43_AC_BLOCK(dev, "channel_state");
	b43_phy_ac_crs_note_channel(dev);
	b43_phy_ac_txpwr_recalc(dev);

	/*
	 * The MAC is suspended here and no precondition is put on the
	 * classifier or clip detect: after attach they are clear, on a channel
	 * change they hold the previous channel's state; both are set further
	 * down.
	 */
	B43_PHY_AC_REQUIRE_RET(dev,
			       0,
			       B43_PHY_AC_STATE_MAC_EN | B43_PHY_AC_STATE_CCA_RESET,
			       -EINVAL);

	/*
	 * Drop the PMU request before reconfiguring the channel, only if
	 * raised: on the attach path the preamble has already dropped it.
	 */
	if (dev->phy.ac->status_mask & B43_PHY_AC_STATE_PMU_REQ)
		b43_phy_ac_pmu_req(dev, false);

	/*
	 * Freeze the RX path before the channel reconfiguration: classifier
	 * WAITED only, clip detectors frozen, CCA reset. Everything up to
	 * b43_phy_ac_txpwrctrl_enable(), after the ADC reset, runs frozen;
	 * that is where RX is released.
	 */
	B43_AC_BLOCK(dev, "switch_prep");
	b43_phy_ac_channel_switch_prep(dev);

	B43_AC_BLOCK(dev, "radio_channel_setup");
	b43_radio_2069_channel_setup(dev, e2069);
	B43_AC_BLOCK(dev, "phy_channel_setup");
	b43_phy_ac_channel_setup(dev, e2069, channel);

	B43_AC_BLOCK(dev, "chan_tables");
	b43_phy_ac_chan_tables(dev);

	B43_AC_BLOCK(dev, "noise_shaping");
	/*
	 * Noise-shaping table init: per-core noise variance (table 0x15), gain
	 * limit (0x0b) and noise-shaping coefficients (0x44/0x45 per core,
	 * table ID stride 0x20), from the d6220 ch36 trace.
	 */
	{
		const struct b43_actab_nshp *t =
			b43_current_band(dev->wl) == NL80211_BAND_2GHZ ?
			&b43_actab_nshp_2g : &b43_actab_nshp_5g;
		u16 saved, inner, r016c;
		unsigned int core;

		/*
		 * Phase 1: gate cycle, enable, shared tables, under the
		 * noise-shaping tables' own lock of the 0x019e gate.
		 */
		saved = b43_phy_ac_tbl_write_lock(dev);

		r016c = b43_phy_read(dev, 0x016c);                    /* save */
		b43_phy_maskset(dev, 0x016c, (u16)~0x0040, 0x0040);

		/*
		 * Per-core nvar, three writes to table 0x15 before table 0x0b,
		 * on the d6220 and the tg789vac alike; the agcombo's older
		 * driver has no op on table 0x15. Each core has 0x18 cells:
		 * 5 GHz takes 0x20-0x24 at +8, 2.4 GHz 0-4 at +0, on the R7000
		 * and the RT-AC66U B1 alike.
		 * [capture-ref: router-data/r7000/mmio-cold-2g6.zip;
		 *   records 15219-15241]
		 * [capture-ref: router-data/rt-ac66u-b1/mmio-cold-2g6.zip]
		 * [capture-ref: router-data/r7000/mmio-cold-5g36-80.zip]
		 */
		for (core = 0; core < dev->phy.ac->num_cores; core++)
			b43_actab_write_bulk(dev, 0x15, t->nvar_off[core], 16, 5, t->nvar);

		/* Gain limit, two writes to table 0x0b. */
		b43_actab_write_bulk(dev, 0x0b, 0x0008, 16, 6, b43_actab_glim_a);
		b43_actab_write_bulk(dev, 0x0b, 0x0010, 16, 7, b43_actab_glim_b);

		/* Phases 2 and 2b: each a lock nested in phase 1's. */
		inner = b43_phy_ac_tbl_write_lock(dev);

		for (core = 0; core < dev->phy.ac->num_cores; core++) {
			u16 ta = 0x44 + core * 0x20;	/* core 0=0x44, 1=0x64, 2=0x84 */
			u16 tb = 0x45 + core * 0x20;

			b43_actab_read_log(dev, 0x15, t->nvar_off[core], 6);
			b43_actab_write_bulk(dev, ta, 0x0008, 16, 6, t->a8);
			b43_actab_write_bulk(dev, tb, 0x0008, 16, 6, t->b8);
		}

		b43_phy_ac_tbl_write_unlock(dev, inner);
		inner = b43_phy_ac_tbl_write_lock(dev);

		for (core = 0; core < dev->phy.ac->num_cores; core++) {
			u16 ta = 0x44 + core * 0x20;
			u16 tb = 0x45 + core * 0x20;

			b43_actab_write_bulk(dev, ta, 0x0010, 16, 7, t->a10);
			b43_actab_write_bulk(dev, tb, 0x0010, 16, 7, t->b10);
		}

		b43_phy_ac_tbl_write_unlock(dev, inner);

		/*
		 * Phase 3: per-core commit and read-back, gate still locked, on
		 * every silicon core with no coremask filter.
		 */
		for (core = 0; core < dev->phy.ac->num_cores; core++) {
			u16 ta = (u16)(0x44 + core * 0x20);
			u16 tb = (u16)(0x45 + core * 0x20);

			b43_phy_ac_rxgain_init(dev, core);

			b43_actab_read_log(dev, tb, 0x0000, 1);
			b43_actab_read_log(dev, tb, 0x0020, 10);
			b43_actab_read_log(dev, ta, 0x0060, 8);
			b43_actab_read_log(dev, ta, 0x0070, 8);
			b43_actab_read_log(dev, tb, 0x0060, 8);
			b43_actab_read_log(dev, tb, 0x0070, 8);
		}

		/*
		 * Close phase 1: 0x016c put back as saved (wl writes back the
		 * value read, pmap #90), then its lock.
		 */
		b43_phy_write(dev, 0x016c, r016c);
		b43_phy_ac_tbl_write_unlock(dev, saved);
	}

	B43_AC_BLOCK(dev, "rx_regprog");
	b43_phy_ac_post_noise_shaping_rx_regprog(dev);

	/*
	 * Right after the post-noise-shaping block: two diagnostic peeks and
	 * 0x3600 under mask 0xff00 into the eight CRS registers (the high byte;
	 * chanspec_tail() and block E write the low one). Transcribed.
	 */
	B43_AC_BLOCK(dev, "crs_thresholds");
	b43_phy_read_log(dev, 0x06dc);
	b43_phy_read_log(dev, 0x06dd);
	b43_phy_maskset(dev, 0x0324, (u16)~0xff00, 0x3600);
	b43_phy_maskset(dev, 0x0330, (u16)~0xff00, 0x3600);
	b43_phy_maskset(dev, 0x0321, (u16)~0xff00, 0x3600);
	b43_phy_maskset(dev, 0x032d, (u16)~0xff00, 0x3600);
	b43_phy_maskset(dev, 0x032a, (u16)~0xff00, 0x3600);
	b43_phy_maskset(dev, 0x0336, (u16)~0xff00, 0x3600);
	b43_phy_maskset(dev, 0x0327, (u16)~0xff00, 0x3600);
	b43_phy_maskset(dev, 0x0333, (u16)~0xff00, 0x3600);

	/* BW select per core, before reset_cca/afecal. */
	b43_phy_write(dev, 0x0304, 0x4e51);
	b43_phy_write(dev, 0x0307, 0x4e51);
	b43_phy_write(dev, 0x030a, 0x4e51);
	b43_phy_write(dev, 0x030d, 0x4e51);

	/*
	 * Two writes on 2.4 GHz only, on all 41 2.4 GHz segments of the
	 * MacBookAir6,1 and the archer-t5e and on no 5 GHz one. Meaning not
	 * identified.
	 */
	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ) {
		b43_phy_write(dev, 0x0299, 0x4477);
		b43_phy_write(dev, 0x03c1, 0x0010);
	}

	B43_AC_BLOCK(dev, "reset_cca");
	b43_phy_ac_reset_cca(dev);
	udelay(1);

	B43_AC_BLOCK(dev, "afecal");
	b43_radio_2069_afecal(dev);

	/*
	 * ADC reset (cal time), after afecal and before the idle-TSSI capture,
	 * then the 0x70[15:13] TX power control enable.
	 */
	B43_AC_BLOCK(dev, "adc_reset_txpwrctrl");
	b43_phy_ac_adc_reset(dev);
	b43_phy_ac_txpwrctrl_enable(dev);

	/*
	 * Idle-TSSI measurement, iteration 1. The REQUIRE preconditions are per
	 * call: iterations 2 and 3 run with different MAC states.
	 */
	B43_AC_BLOCK(dev, "idle_tssi");
	if (b43_phy_ac_may_calibrate_tx(dev)) {
		B43_PHY_AC_REQUIRE_RET(dev, B43_PHY_AC_STATE_HELD,
				       B43_PHY_AC_STATE_HELD_FORBID |
				       B43_PHY_AC_STATE_MAC_EN, -EINVAL);
		b43_phy_ac_idle_tssi_meas(dev);

		/*
		 * Settle before txpwrctrl reads the idle-TSSI result. The trace
		 * gap is about 35 ms, read as the stock driver's scheduling
		 * since idle_tssi_meas() polls its own busy bit. If the base
		 * index comes out wrong on hardware, mdelay(35) is the first
		 * thing to try.
		 */
		udelay(35);

		/*
		 * The close of the bracket txpwrctrl_enable() opened: 0x0339
		 * back to 0x0fff, with the measurement for the same reason as
		 * the arm (cold05: two accesses, both from the channel setup).
		 */
		b43_phy_write(dev, 0x0339, 0x0fff);
	}

	/*
	 * idle_tssi to txpwrctrl transition: the shared-memory block, SPUWKUP,
	 * MHF slot 4 set 0x0008, RFATT, the direct-map scan, the key table
	 * site, then the MAC config block. No RX gate arm here:
	 * txpwrctrl_setup() runs with the gate released from the idle_tssi
	 * phase.
	 */
	B43_AC_BLOCK(dev, "shm_readback");
	b43_phy_ac_shm_readback_block(dev);
	/*
	 * The synthesizer pre-wakeup in microseconds (M_SYNTHPU_DLY, 0x4a*2).
	 * The constant is per PHY type: brcmsmac has 3700 for A-PHY, 1050 for
	 * B-PHY, 2048 for N-PHY rev >= 3 and 300 for LCN, chosen in
	 * brcms_b_upd_synthpu(); 512 is the AC member of that family.
	 *
	 * b43_set_synth_pu_delay() in main.c rewrites the cell with the same
	 * value. Its 500 for adhoc and idle is not in brcmsmac but is in the
	 * stock driver: 7.14.43 writes it at the start of the bring-up,
	 * 6.30.223 alternates 500 and 512 on every hop of a scan.
	 */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_SPUWKUP, 512);
	b43_mhf_maskset(dev, 4, (u16)~0x0008, 0x0008);
	/*
	 * RFATT, right after the HOSTF5 write-through the call above causes:
	 * 0x0480 on all 26 d6220 cold segments, once each, and the same on the
	 * DSL at the same position. Constant over channel and width; its
	 * purpose on an AC-PHY is not known.
	 */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_RFATT, 0x0480);
	/*
	 * Read-only scan of the two direct-map tables, sixteen entries each,
	 * closed by the read of 0x0056; b43_phy_ac_basic_rate_map() takes its
	 * pointers from it.
	 */
	b43_rate_dirmap_read(dev);
	b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_KTP);
	/*
	 * 0x0056 is the key table pointer, B43_SHM_SH_KTP: 0x087a, the key
	 * material at 0x10f4. Here the stock driver zeroes it (480 words up to
	 * 0x14b2), then the corerev 42 key index block at 0x05e0-0x0666
	 * (the layout's keyidxblock, 68 words), then the key rows of the
	 * address match table: the key table init of the stock up (cold01
	 * #12311-#12858). In b43 it is b43_security_init()'s, at core init.
	 */
	B43_AC_CORE_SITE(dev, KEYS_CLEAR);
	/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
	 *   12859-13592]
	 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
	 *   8546-9281]
	 */
	B43_AC_BLOCK(dev, "shm_mac_config");
	b43_mhf_maskset(dev, 0, (u16)~0x4000, 0);
	b43_phy_ac_shm_mac_config_block(dev);
	/* Second half of the poll with a single pass: no head and no sweep. */
	b43_phy_ac_wd_stats_poll_opt(dev, false, 1);
	/*
	 * Invariant across all 26 segments; purpose unknown. Between these and
	 * the poll below the capture has a TPL.RAMW, the core's template RAM.
	 */
	b43_shm_write16(dev, B43_SHM_SHARED, 0x018a, 0xffce);
	b43_shm_write16(dev, B43_SHM_SHARED, 0x018c, 0xffba);
	B43_AC_CORE_SITE(dev, MACFILTER_FIRST);
	b43_phy_ac_wd_stats_poll_opt(dev, true, 0);
	b43_phy_ac_chainmask_block(dev, B43_PHY_AC_CHAIN_SETUP);
	b43_phy_ac_prb_rsp_rate_po(dev, B43_PHY_AC_CHAIN_SETUP);
	gate = b43_phy_ac_tbl_write_lock(dev);

	B43_AC_BLOCK(dev, "txpwrctrl_setup");
	b43_phy_ac_txpwrctrl_setup(dev, channel->center_freq);

	b43_phy_ac_tbl_write_unlock(dev, gate);
	/*
	 * TX power control enable. The gain word is absent on a first bring-up,
	 * here and in adc_reset(); cal_restore() has it wherever block D ran.
	 */
	B43_AC_BLOCK(dev, "afe_gain");
	b43_phy_ac_afe_gain_regs(dev, !(dev->phy.ac->status_mask &
				       B43_PHY_AC_STATE_FIRST_BRINGUP));
	b43_mhf_maskset(dev, 3, (u16)~0x0040, 0x0040);
	b43_phy_ac_ofdm_pctl1_readback(dev);
	/*
	 * No timeout for the firmware's probe response, what b43_chip_init()
	 * writes. It overrides the 1 that b43_wireless_core_init() writes
	 * before the PHY comes up; the offload stays off through HOSTF2 bit 0,
	 * below.
	 */
	B43_AC_BLOCK(dev, "shm_tail");
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PRMAXTIME, 0x0000);
	/*
	 * Only the first of the map's two passes carries these. MBURST_TXOP
	 * (10 ms) is invariant across all 26 segments; the other two are what
	 * b43_chip_init_mac() writes on an HT core.
	 */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBURST_TXOP, 0x2710);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MIMO_MAXSYM, 0xffff);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_WATCHDOG_8TU, 0x000a);
	b43_phy_ac_chainmask_block(dev, B43_PHY_AC_CHAIN_SETUP);
	b43_phy_ac_basic_rate_map(dev);
	B43_AC_BLOCK(dev, "mac_toggles");
	B43_AC_CORE_SITE(dev, OPMODE_FILTERS);
	b43_mac_enable(dev);
	/*
	 * The four PWRIND_BLKS cells preceding the 0x0308 that crs_note_noise()
	 * samples, read right after the MAC is re-enabled; nothing consumes
	 * them.
	 */
	for (off = 0x0300; off <= 0x0306; off += 2)
		b43_shm_read16(dev, B43_SHM_SHARED, off);
	b43_phy_ac_wd_stats_poll_opt(dev, true, 0);
	/*
	 * HOSTF5 bit 15 hands the probe requests to the microcode: 784 reads
	 * it at 0x0AF2 and 0x0CAC on the RX path of a probe request, and with
	 * it set answers from the probe-response template and flushes the
	 * frame (r20 bit 0, 0x0A27), with it clear passes the frame to the
	 * host. The stock driver sets it here and runs the offload, which on a
	 * first bring-up is the change that writes the cell; b43 leaves the
	 * probe responses to hostapd, keeps the bit clear and writes the word
	 * as it stands at the same point.
	 */
	if (dev->phy.ac->status_mask & B43_PHY_AC_STATE_FIRST_BRINGUP)
		b43_mhf_write(dev, 4);
	/*
	 * HOSTF2 bit 0 keeps the microcode from answering a probe request
	 * itself: 784 tests it at 0x0ACF, its only use, and with it clear
	 * queues the response (frame code 0x14) that 0x0271 sends from the
	 * probe-response template, with PHY control word 0 taken from shm
	 * 0x0098. b43 writes neither, so that response is the initvals'
	 * template on cores 0x7, a PHY TX error on a board with fewer chains.
	 * The stock driver, which runs the offload, clears it on a first
	 * bring-up and sets it on a later one; b43 keeps it set. The ucode
	 * load clears the cell, and where the shadow has the bit already the
	 * maskset writes nothing, so a first bring-up writes the word out.
	 */
	stale = (dev->phy.ac->status_mask & B43_PHY_AC_STATE_FIRST_BRINGUP) &&
		(dev->mhfs[1] & 0x0001);
	b43_mhf_maskset(dev, 1, (u16)~0x0001, 0x0001);
	if (stale)
		b43_mhf_write(dev, 1);
	b43_mac_suspend(dev);
	/* Invariant across all 26 cold segments: an aging threshold of 800. */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_AGING_THRSH, 0x0320);
	b43_mhf_maskset(dev, 3, (u16)~0x0020, 0x0020);
	b43_mac_enable(dev);
	/*
	 * Here the stock driver stops forcing the HT clock, which it holds
	 * since the core reset, and writes two IFS registers of the IHR around
	 * the IFSCTL1 copy: 0x06c6 takes the shm value, as the 928 ucode copies it
	 * there itself. Neither the 928 nor the 784 ucode touches 0x06c8, so
	 * its value is the driver's: the secondary carrier sense, which depends
	 * on the width and the primary's position in the block (see
	 * b43_phy_ac_seccrs_mask()). wl leaves it alone at 20 MHz.
	 *
	 * The IFSCTL1 copy depends on the width alone, 0x0f0f at 20 and 80 MHz and
	 * 0x0303 at 40, the same value in both bytes. Why 40 MHz differs is not
	 * known.
	 */
	bcmn_core_set_clockmode(dev->dev->bdev, BCMN_CLKMODE_DYNAMIC);
	seccrs = b43_phy_ac_seccrs_mask(dev->phy.ac->chanspec);
	if (seccrs)
		b43_write16(dev, 0x06c8, seccrs);
	ifs = (dev->phy.ac->cal_width == NL80211_CHAN_WIDTH_40) ? 0x0303 : 0x0f0f;
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_IFSCTL1, ifs);
	b43_write16(dev, 0x06c6, ifs);
	b43_phy_maskset(dev, 0x0042, (u16)~0x8000, 0x8000);
	b43_mhf_maskset(dev, 1, (u16)~0x0020, 0x0020);
	b43_mac_suspend(dev);
	b43_phy_ac_wd_stats_poll_opt(dev, true, 0);
	B43_AC_CORE_SITE(dev, MACFILTER);
	b43_phy_ac_basic_rate_map(dev);

	/*
	 * The mac_enable and the post-channel calibrations the stock driver
	 * emits next are the caller's: the calibrations need the MAC active,
	 * and leaving the enable out keeps the window in which the core writes
	 * the BSS configuration with the MAC suspended.
	 */
	B43_AC_BLOCK(dev, "done");
	dev->phy.ac->txpwr_adjust_due = true;
	dev->phy.ac->tuned = true;
	return 0;
}

static u16 b43_phy_ac_op_read(struct b43_wldev *dev, u16 reg)
{
	if (B43_WARN_ON(reg == 0xFFFF))
		return 0;
	b43_write16f(dev, B43_MMIO_PHY_CONTROL, reg);
	return b43_read16(dev, B43_MMIO_PHY_DATA);
}

static void b43_phy_ac_op_write(struct b43_wldev *dev, u16 reg, u16 value)
{
	if (B43_WARN_ON(reg == 0xFFFF))
		return;
	b43_write16f(dev, B43_MMIO_PHY_CONTROL, reg);
	b43_write16(dev, B43_MMIO_PHY_DATA, value);
}

/* The calibration statistics; est_pwr_lut holds the LUT at 0, 16 .. 112, 127 */
B43_CAL_TABLE(b43_phy_ac_cal_entries) = {
	B43_CAL_ENTRY(AC_CAL_RCCAL_TIMEOUT, RCCAL, "timeout", EVALUATED, 3,
		      B43_CAL_U(pass)),
	B43_CAL_ENTRY(AC_CAL_RCCAL_EF, RCCAL, "ef", SAMPLED, 1,
		      B43_CAL_X(e, 4), B43_CAL_X(f, 4)),
	B43_CAL_ENTRY(AC_CAL_RCCAL_LPF_CAP, RCCAL, "lpf_cap", COMPUTED, 1,
		      B43_CAL_X(cap, 2)),
	B43_CAL_ENTRY(AC_CAL_RCCAL_CODE, RCCAL, "code", COMPUTED, 1,
		      B43_CAL_X(code, 2)),
	B43_CAL_ENTRY(AC_CAL_RCCAL_DACBUF_CAP, RCCAL, "dacbuf_cap", COMPUTED, 1,
		      B43_CAL_X(cap, 2)),
	B43_CAL_ENTRY(AC_CAL_AFE_RADIO, AFE, "radio", SAMPLED, 3,
		      B43_CAL_U(core), B43_CAL_X(ctrl, 4), B43_CAL_XV(stat, 4, 2)),
	B43_CAL_ENTRY(AC_CAL_TXIQLO_RES, TXIQLO, "res", SAMPLED, 24,
		      B43_CAL_X(off, 4), B43_CAL_U(n), B43_CAL_XV(v, 4, 2)),
	B43_CAL_ENTRY(AC_CAL_TXIQLO_CAL, TXIQLO, "cal", COMPUTED, 6,
		      B43_CAL_X(off, 4), B43_CAL_U(n), B43_CAL_XV(v, 4, 2)),
	B43_CAL_ENTRY(AC_CAL_IDLE_TSSI_PASS, IDLE_TSSI, "pass", SAMPLED, 16,
		      B43_CAL_U(core), B43_CAL_U(pass), B43_CAL_X(r013, 4),
		      B43_CAL_X(r012, 4)),
	B43_CAL_ENTRY(AC_CAL_IDLE_TSSI_SUM, IDLE_TSSI, "sum", EVALUATED, 3,
		      B43_CAL_U(core), B43_CAL_U(sum), B43_CAL_U(passes)),
	B43_CAL_ENTRY(AC_CAL_IDLE_TSSI_IDX, IDLE_TSSI, "idx", COMPUTED, 3,
		      B43_CAL_U(core), B43_CAL_X(idx, 4), B43_CAL_X(r464, 4)),
	B43_CAL_ENTRY(AC_CAL_RPCAL, RPCAL, "coef", COMPUTED, 1,
		      B43_CAL_X(rpcal, 4), B43_CAL_XV(coef, 8, 2)),
	B43_CAL_ENTRY(AC_CAL_TXIQLO_GAINCURVE, TXIQLO, "gaincurve", SAMPLED, 3,
		      B43_CAL_U(core), B43_CAL_X(bbmult, 4),
		      B43_CAL_XV(coeff, 4, 3)),
	B43_CAL_ENTRY(AC_CAL_TXIQLO_COEF, TXIQLO, "coef", COMPUTED, 3,
		      B43_CAL_U(core), B43_CAL_XV(coef, 4, 3),
		      B43_CAL_XV(lo_dac, 4, 4)),
	B43_CAL_ENTRY(AC_CAL_RXIQ_COMP, RXIQ, "comp", READBACK, 3,
		      B43_CAL_U(core), B43_CAL_X(a, 4), B43_CAL_X(b, 4)),
	B43_CAL_ENTRY(AC_CAL_TEMP_SUMS, TEMP, "sums", SAMPLED, 3,
		      B43_CAL_U(core), B43_CAL_SV(sums, 4)),
	B43_CAL_ENTRY(AC_CAL_TEMP, TEMP, "temp", COMPUTED, 4,
		      B43_CAL_S(signal), B43_CAL_U(chains), B43_CAL_S(temp)),
	B43_CAL_ENTRY(AC_CAL_TEMP_CAL, TEMP, "cal", READBACK, 1,
		      B43_CAL_S(temp), B43_CAL_U(valid)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_TARGET, TXPWR, "target", COMPUTED, 2,
		      B43_CAL_U(ceiling), B43_CAL_U(maxp), B43_CAL_U(ppr_max),
		      B43_CAL_U(pa_grp), B43_CAL_U(throttled)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_CORE, TXPWR, "core", COMPUTED, 3,
		      B43_CAL_U(core), B43_CAL_U(target), B43_CAL_U(sprom_maxp),
		      B43_CAL_XV(pa, 4, 3), B43_CAL_XV(est_pwr_lut, 2, 9)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_PPR, TXPWR, "ppr", COMPUTED, 1,
		      B43_CAL_U(bw), B43_CAL_UV(cck, B43_PPR_CCK_RATES),
		      B43_CAL_UV(ofdm, B43_PPR_OFDM_RATES),
		      B43_CAL_UV(mcs, B43_PPR_MCS_RATES)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_RATE_PO, TXPWR, "rate_po", COMPUTED, 1,
		      B43_CAL_U(cck), B43_CAL_UV(ofdm, 8),
		      B43_CAL_UV(vht, B43_PPR_MCS_RATES)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_REGS, TXPWR, "regs", READBACK, 1,
		      B43_CAL_X(r070, 4), B43_CAL_X(r071, 4), B43_CAL_X(r072, 4)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_CORE_REGS, TXPWR, "core_regs", READBACK, 3,
		      B43_CAL_U(core), B43_CAL_X(r644, 4), B43_CAL_X(r645, 4),
		      B43_CAL_X(r646, 4)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_BOARD, TXPWR, "board", READBACK, 1,
		      B43_CAL_X(bf, 8), B43_CAL_X(bf2, 8), B43_CAL_X(bf3, 8),
		      B43_CAL_U(femctrl), B43_CAL_X(txchain, 2),
		      B43_CAL_X(rxchain, 2), B43_CAL_SV(antgain, 2)),
	B43_CAL_ENTRY(AC_CAL_TXPWR_PDOFF, TXPWR, "pdoff", READBACK, 1,
		      B43_CAL_XV(pdoff40, 4, 2), B43_CAL_XV(pdoff80, 4, 2),
		      B43_CAL_XV(pdoff2g40, 2, 2), B43_CAL_U(valid),
		      B43_CAL_X(chipctl_set, 8)),
	B43_CAL_ENTRY(AC_CAL_CRS_WRITTEN, CRS, "written", COMPUTED, 4,
		      B43_CAL_U(idx), B43_CAL_X(crs, 2)),
};

const struct b43_phy_operations b43_phyops_ac = {
	.allocate		= b43_phy_ac_op_allocate,
	.free			= b43_phy_ac_op_free,
	.prepare_structs	= b43_phy_ac_op_prepare_structs,
	.init			= b43_phy_ac_op_init,
	.phy_read		= b43_phy_ac_op_read,
	.phy_write		= b43_phy_ac_op_write,
	.phy_maskset		= b43_phy_ac_op_maskset,
	.radio_read		= b43_phy_ac_op_radio_read,
	.radio_write		= b43_phy_ac_op_radio_write,
	.software_rfkill	= b43_phy_ac_op_software_rfkill,
	.switch_analog		= b43_phy_ac_op_switch_analog,
	.switch_channel		= b43_phy_ac_op_switch_channel,
	.get_default_chan	= b43_phy_ac_op_get_default_chan,
	.recalc_txpower		= b43_phy_ac_op_recalc_txpower,
	.adjust_txpower		= b43_phy_ac_op_adjust_txpower,
	.pwork_1sec		= b43_phy_ac_op_pwork_1sec,
	.pwork_60sec		= b43_phy_ac_op_pwork_60sec,
	.channel_calibrate	= b43_phy_ac_op_channel_calibrate,
	.noise_sample_done	= b43_phy_ac_noise_sample_done,
	.beacon_rate_set	= b43_phy_ac_op_beacon_rate_set,
	B43_CAL_OPS(b43_phy_ac_cal_entries)
};

/*
 * Farrow resampler ratio and deltaphase, functions of the centre frequency
 * and the bandwidth mode:
 *
 *   ratio  = round(f_MHz * 2^18 * M / D)
 *   dphase = round(K / (M * f_MHz))
 *
 * with (D, M, K) = (60, 1, 0x7_8000_0000) at 20 and 40 MHz and (45, 1,
 * 0xB_4000_0000) at 80. The 26-bit ratio goes 15:0 to 0x019a, 23:16 to
 * 0x019b and 25:24 to 8:7 of 0x0199, above the mode field. Bit 24 is set on
 * every 5 GHz channel but 5775 MHz at 80, where the ratio crosses 2^25 and
 * 0x0199 goes from 0x0084 to 0x0104. The 80 MHz mode also swaps the low
 * field of 0x0199/0x01a0 and 0x019c/0x01a3: a sample-rate mode rather than
 * a per-bandwidth scaling.
 *
 * Exact on every configuration of the d6220 and tg789vac cold sweeps (25
 * channels at 20 MHz, 12 at 40, 6 at 80), both registers and both cores. On
 * 2.4 GHz it is the same block with D/M = 80/3, K = D * 2^29 and 0x1400 in
 * 0x019c/0x01a3, exact on ch1-13 of the MacBookAir6,1 and ch1-11 of the
 * archer-t5e, both 20 MHz scans.
 */

struct b43_phy_ac_farrow_mode {
	u16 div;		/* D in the ratio */
	u16 mul;		/* M in the ratio and the deltaphase */
	u64 dphase_num;		/* K in the deltaphase */
	u16 mu;			/* 0x0199 / 0x01a0, bits 6:0 */
	u16 cfg;		/* 0x019c / 0x01a3 */
};

static const struct b43_phy_ac_farrow_mode b43_phy_ac_farrow_mode_20_40 = {
	.div = 60, .mul = 1, .dphase_num = 0x780000000ull, .mu = 0x0027,
	.cfg = 0x0f00,
};

static const struct b43_phy_ac_farrow_mode b43_phy_ac_farrow_mode_80 = {
	.div = 45, .mul = 1, .dphase_num = 0xb40000000ull, .mu = 0x0004,
	.cfg = 0x0b40,
};

static const struct b43_phy_ac_farrow_mode b43_phy_ac_farrow_mode_2g_20 = {
	.div = 80, .mul = 3, .dphase_num = 0xa00000000ull, .mu = 0x0027,
	.cfg = 0x1400,
};

/* [capture-ref: router-data/d6220/cold-sweep.zip!cold01-ch36-bw20.txt;
 *   7444-7458]
 * [capture-ref: router-data/d6220/hot-sweep.zip!segmenti/01-up-ch36-bw20.txt;
 *   3114-3128]
 */
static void b43_phy_ac_farrow_setup(struct b43_wldev *dev,
				    struct ieee80211_channel *channel)
{
	/* Core 0's 0x0601, propagated to every core through the broadcast alias. */
	u16 core0;
	B43_AC_FN();
	const struct b43_phy_ac_farrow_mode *m = &b43_phy_ac_farrow_mode_20_40;
	const struct cfg80211_chan_def *chandef = &dev->wl->hw->conf.chandef;
	enum nl80211_chan_width width = b43_phy_ac_width(chandef);
	unsigned int freq;
	u32 ratio, dphase;
	u16 mu;

	B43_PHY_AC_REQUIRE_HELD(dev, 0);

	/*
	 * 2.4 GHz uses its own mode at 20 and 40 MHz: wl 7.14 on the
	 * RT-AC66U B1 at ch6/40 (centre 2447 MHz) writes the ratio and
	 * deltaphase of this formula, 0x16f0ccd and 0x594621.
	 */
	if (b43_current_band(dev->wl) == NL80211_BAND_2GHZ)
		m = &b43_phy_ac_farrow_mode_2g_20;

	/*
	 * The operating channel's centre frequency, and the mode that goes
	 * with the width. A 20 MHz channel is centred on itself; a bonded one
	 * is centred on chandef.center_freq1, which is the only place the
	 * bonded centre exists.
	 */
	if (width == NL80211_CHAN_WIDTH_80) {
		m = &b43_phy_ac_farrow_mode_80;
		freq = chandef->center_freq1;
	} else if (width == NL80211_CHAN_WIDTH_40) {
		freq = chandef->center_freq1;
	} else {
		freq = channel->center_freq;
	}

	ratio = (u32)DIV_ROUND_CLOSEST(freq * m->mul * (1u << 18), m->div);
	dphase = (u32)DIV_ROUND_CLOSEST_ULL(m->dphase_num, m->mul * freq);
	mu = (u16)(m->mu | ((ratio >> 24) & 0x3) << 7);

	/*
	 * The stock order: the low half of each 32-bit value before its high
	 * half, core 0 then core 1, then core 0's 0x0601 propagated through the
	 * broadcast alias. 14 ops.
	 */
	b43_phy_write(dev, 0x019a, ratio & 0xffff);
	b43_phy_write(dev, 0x019b, (ratio >> 16) & 0xff);
	b43_phy_write(dev, 0x019c, m->cfg);
	b43_phy_write(dev, 0x0199, mu);

	b43_phy_write(dev, 0x01a1, ratio & 0xffff);
	b43_phy_write(dev, 0x01a2, (ratio >> 16) & 0xff);
	b43_phy_write(dev, 0x01a3, m->cfg);
	b43_phy_write(dev, 0x01a0, mu);

	b43_phy_write(dev, 0x1603, dphase & 0xffff);
	b43_phy_write(dev, 0x1602, dphase >> 16);
	b43_phy_write(dev, 0x1607, dphase & 0xffff);
	b43_phy_write(dev, 0x1606, dphase >> 16);

	core0 = b43_phy_read_log(dev, 0x0601);

	b43_phy_write(dev, 0x1601, core0);

}
