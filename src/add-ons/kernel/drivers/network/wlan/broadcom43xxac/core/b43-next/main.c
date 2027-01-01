// SPDX-License-Identifier: GPL-2.0-or-later
/*

  Broadcom B43 wireless driver

  Copyright (c) 2005 Martin Langer <martin-langer@gmx.de>
  Copyright (c) 2005 Stefano Brivio <stefano.brivio@polimi.it>
  Copyright (c) 2005-2009 Michael Buesch <m@bues.ch>
  Copyright (c) 2005 Danny van Dyk <kugelfang@gentoo.org>
  Copyright (c) 2005 Andreas Jaggi <andreas.jaggi@waterwave.ch>
  Copyright (c) 2010-2011 Rafał Miłecki <zajec5@gmail.com>
  Copyright (c) 2026 Alessio Ferri <alessio.ferri.3012@gmail.com>
  Copyright (c) 2026 Andreas Wendleder <andreas.wendleder@proton.me>
  Copyright (c) 2026 Ville Takio <ville+git@takio.fi>

  SDIO support
  Copyright (c) 2009 Albert Herranz <albert_herranz@yahoo.es>

  Some parts of the code in this file are derived from the ipw2200
  driver  Copyright(c) 2003 - 2004 Intel Corporation.


*/

#include <linux/delay.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/if_arp.h>
#include <linux/etherdevice.h>
#include <linux/workqueue.h>
#include <linux/skbuff.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/bitfield.h>
#include <linux/of_net.h>

#include "b43.h"
#include "main.h"
#include "debugfs.h"
#include "fw.h"
#include "phy_common.h"
#include "phy_g.h"
#include "phy_n.h"
#include "phy_ht.h"
#include "dma.h"
#include "pio.h"
#include "sysfs.h"
#include "rates.h"
#include "xmit.h"
#include "radar_ac.h"
#include "beacon.h"
#include "lo.h"
#include "sdio.h"
#include <linux/mmc/sdio_func.h>

MODULE_DESCRIPTION("Broadcom B43 wireless driver");
MODULE_AUTHOR("Martin Langer");
MODULE_AUTHOR("Stefano Brivio");
MODULE_AUTHOR("Michael Buesch");
MODULE_AUTHOR("Gábor Stefanik");
MODULE_AUTHOR("Rafał Miłecki");
MODULE_LICENSE("GPL");

MODULE_FIRMWARE("b43/ucode11.fw");
MODULE_FIRMWARE("b43/ucode13.fw");
MODULE_FIRMWARE("b43/ucode14.fw");
MODULE_FIRMWARE("b43/ucode15.fw");
MODULE_FIRMWARE("b43/ucode16_lp.fw");
MODULE_FIRMWARE("b43/ucode16_mimo.fw");
MODULE_FIRMWARE("b43/ucode24_lcn.fw");
MODULE_FIRMWARE("b43/ucode25_lcn.fw");
MODULE_FIRMWARE("b43/ucode25_mimo.fw");
MODULE_FIRMWARE("b43/ucode26_mimo.fw");
MODULE_FIRMWARE("b43/ucode29_mimo.fw");
MODULE_FIRMWARE("b43/ucode33_lcn40.fw");
MODULE_FIRMWARE("b43/ucode30_mimo.fw");
MODULE_FIRMWARE("b43/ucode5.fw");
MODULE_FIRMWARE("b43/ucode40.fw");
MODULE_FIRMWARE("b43/ucode42.fw");
MODULE_FIRMWARE("b43/ucode9.fw");

static int modparam_bad_frames_preempt;
module_param_named(bad_frames_preempt, modparam_bad_frames_preempt, int, 0444);
MODULE_PARM_DESC(bad_frames_preempt,
		 "enable(1) / disable(0) Bad Frames Preemption");

static int modparam_hwpctl;
module_param_named(hwpctl, modparam_hwpctl, int, 0444);
MODULE_PARM_DESC(hwpctl, "Enable hardware-side power control (default off)");

static int modparam_nohwcrypt;
module_param_named(nohwcrypt, modparam_nohwcrypt, int, 0444);

/*
 * Off by default, as the stock driver's: a station that announces SU
 * beamformee without doing it (rtl8821ae on rtlwifi) loses its link and
 * hangs to the sounding; one that does (MediaTek, OnePlus Nord 2) gains
 * nothing measurable at one or two rooms.
 */
static int modparam_txbf;
module_param_named(txbf, modparam_txbf, int, 0444);
MODULE_PARM_DESC(txbf, "AC-PHY: beamform to VHT beamformees (default off)");

/*
 * VHT on 2.4 GHz, Broadcom's TurboQAM: VHT MCS 0-9 at 20 and 40 MHz, which
 * adds 256-QAM (MCS 8 and 9) to HT. 802.11 has no VHT on 2.4 GHz; wl does
 * it as an extension when vht_features bit 0 is set (FreshTomato sets 3
 * there; Broadcom's vendor element carries the VHT capabilities and
 * operation on that band). Off by default: mainline mac80211 gives no peer
 * VHT on a band without an 80 MHz channel, so without a mac80211 that
 * allows it only injected frames use it.
 */
static int modparam_vht2g;
module_param_named(vht2g, modparam_vht2g, int, 0444);
MODULE_PARM_DESC(vht2g, "AC-PHY: VHT (256-QAM) on 2.4 GHz, non-standard (default off)");
MODULE_PARM_DESC(nohwcrypt, "Disable hardware encryption.");

static int modparam_hwtkip;
module_param_named(hwtkip, modparam_hwtkip, int, 0444);
MODULE_PARM_DESC(hwtkip, "Enable hardware tkip.");

static int modparam_qos = 1;
module_param_named(qos, modparam_qos, int, 0444);
MODULE_PARM_DESC(qos, "Enable QOS support (default on)");

static int modparam_btcoex = 1;
module_param_named(btcoex, modparam_btcoex, int, 0444);
MODULE_PARM_DESC(btcoex, "Enable Bluetooth coexistence (default on)");

int b43_modparam_verbose = B43_VERBOSITY_DEFAULT;

module_param_named(verbose, b43_modparam_verbose, int, 0644);
MODULE_PARM_DESC(verbose, "Log message verbosity: 0=error, 1=warn, 2=info(default), 3=debug");

static int b43_modparam_pio;
module_param_named(pio, b43_modparam_pio, int, 0644);
MODULE_PARM_DESC(pio, "Use PIO accesses by default: 0=DMA, 1=PIO");

static unsigned int modparam_rx_lazy = 300;
module_param_named(rx_lazy, modparam_rx_lazy, uint, 0444);
MODULE_PARM_DESC(rx_lazy, "Delay the RX interrupt by up to this many us, to receive frames in batches (default 300, 0 = off)");

static int modparam_allhwsupport = 1;
module_param_named(allhwsupport, modparam_allhwsupport, int, 0444);
MODULE_PARM_DESC(allhwsupport, "Enable support for all hardware (even it if overlaps with the brcmsmac driver)");

#ifdef CONFIG_B43_NEXT_BCMA
static const struct bcmn_device_id b43_bcma_tbl[] = {
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x11, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x15, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x16, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x17, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x18, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x1C, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x1D, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x1E, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x21, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x28, BCMN_ANY_CLASS),
	BCMN_CORE(BCMN_MANUF_BCM, BCMN_CORE_80211, 0x2A, BCMN_ANY_CLASS),
	{},
};
#endif

#ifdef CONFIG_B43_NEXT_SSB
static const struct ssbn_device_id b43_ssb_tbl[] = {
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 5),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 6),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 7),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 9),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 10),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 11),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 12),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 13),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 15),
	SSBN_DEVICE(SSBN_VENDOR_BROADCOM, SSBN_DEV_80211, 16),
	{},
};
#endif

/* Channel and ratetables are shared for all devices.
 * They can't be const, because ieee80211 puts some precalculated
 * data in there. This data is the same for all devices, so we don't
 * get concurrency issues */
#define RATETAB_ENT(_rateid, _flags) \
	{								\
		.bitrate	= B43_RATE_TO_BASE100KBPS(_rateid),	\
		.hw_value	= (_rateid),				\
		.flags		= (_flags),				\
	}

/*
 * NOTE: When changing this, sync with xmit.c's
 *	 b43_plcp_get_bitrate_idx_* functions!
 */
static struct ieee80211_rate __b43_ratetable[] = {
	RATETAB_ENT(B43_CCK_RATE_1MB, 0),
	RATETAB_ENT(B43_CCK_RATE_2MB, IEEE80211_RATE_SHORT_PREAMBLE),
	RATETAB_ENT(B43_CCK_RATE_5MB, IEEE80211_RATE_SHORT_PREAMBLE),
	RATETAB_ENT(B43_CCK_RATE_11MB, IEEE80211_RATE_SHORT_PREAMBLE),
	RATETAB_ENT(B43_OFDM_RATE_6MB, 0),
	RATETAB_ENT(B43_OFDM_RATE_9MB, 0),
	RATETAB_ENT(B43_OFDM_RATE_12MB, 0),
	RATETAB_ENT(B43_OFDM_RATE_18MB, 0),
	RATETAB_ENT(B43_OFDM_RATE_24MB, 0),
	RATETAB_ENT(B43_OFDM_RATE_36MB, 0),
	RATETAB_ENT(B43_OFDM_RATE_48MB, 0),
	RATETAB_ENT(B43_OFDM_RATE_54MB, 0),
};

#define b43_a_ratetable		(__b43_ratetable + 4)
#define b43_a_ratetable_size	8
#define b43_b_ratetable		(__b43_ratetable + 0)
#define b43_b_ratetable_size	4
#define b43_g_ratetable		(__b43_ratetable + 0)
#define b43_g_ratetable_size	12

#define CHAN2G(_channel, _freq, _flags) {			\
	.band			= NL80211_BAND_2GHZ,		\
	.center_freq		= (_freq),			\
	.hw_value		= (_channel),			\
	.flags			= (_flags),			\
	.max_antenna_gain	= 0,				\
	.max_power		= 30,				\
}
static struct ieee80211_channel b43_2ghz_chantable[] = {
	CHAN2G(1, 2412, 0),
	CHAN2G(2, 2417, 0),
	CHAN2G(3, 2422, 0),
	CHAN2G(4, 2427, 0),
	CHAN2G(5, 2432, 0),
	CHAN2G(6, 2437, 0),
	CHAN2G(7, 2442, 0),
	CHAN2G(8, 2447, 0),
	CHAN2G(9, 2452, 0),
	CHAN2G(10, 2457, 0),
	CHAN2G(11, 2462, 0),
	CHAN2G(12, 2467, 0),
	CHAN2G(13, 2472, 0),
	CHAN2G(14, 2484, 0),
};

/* No support for the last 3 channels (12, 13, 14) */
#define b43_2ghz_chantable_limited_size		11
/* No support for channel 14 */
#define b43_2ghz_chantable_no_ch14_size		13
#undef CHAN2G

#define CHAN4G(_channel, _flags) {				\
	.band			= NL80211_BAND_5GHZ,		\
	.center_freq		= 4000 + (5 * (_channel)),	\
	.hw_value		= (_channel),			\
	.flags			= (_flags),			\
	.max_antenna_gain	= 0,				\
	.max_power		= 30,				\
}
#define CHAN5G(_channel, _flags) {				\
	.band			= NL80211_BAND_5GHZ,		\
	.center_freq		= 5000 + (5 * (_channel)),	\
	.hw_value		= (_channel),			\
	.flags			= (_flags),			\
	.max_antenna_gain	= 0,				\
	.max_power		= 30,				\
}
static struct ieee80211_channel b43_5ghz_nphy_chantable[] = {
	CHAN4G(184, 0),		CHAN4G(186, 0),
	CHAN4G(188, 0),		CHAN4G(190, 0),
	CHAN4G(192, 0),		CHAN4G(194, 0),
	CHAN4G(196, 0),		CHAN4G(198, 0),
	CHAN4G(200, 0),		CHAN4G(202, 0),
	CHAN4G(204, 0),		CHAN4G(206, 0),
	CHAN4G(208, 0),		CHAN4G(210, 0),
	CHAN4G(212, 0),		CHAN4G(214, 0),
	CHAN4G(216, 0),		CHAN4G(218, 0),
	CHAN4G(220, 0),		CHAN4G(222, 0),
	CHAN4G(224, 0),		CHAN4G(226, 0),
	CHAN4G(228, 0),
	CHAN5G(32, 0),		CHAN5G(34, 0),
	CHAN5G(36, 0),		CHAN5G(38, 0),
	CHAN5G(40, 0),		CHAN5G(42, 0),
	CHAN5G(44, 0),		CHAN5G(46, 0),
	CHAN5G(48, 0),		CHAN5G(50, 0),
	CHAN5G(52, 0),		CHAN5G(54, 0),
	CHAN5G(56, 0),		CHAN5G(58, 0),
	CHAN5G(60, 0),		CHAN5G(62, 0),
	CHAN5G(64, 0),		CHAN5G(66, 0),
	CHAN5G(68, 0),		CHAN5G(70, 0),
	CHAN5G(72, 0),		CHAN5G(74, 0),
	CHAN5G(76, 0),		CHAN5G(78, 0),
	CHAN5G(80, 0),		CHAN5G(82, 0),
	CHAN5G(84, 0),		CHAN5G(86, 0),
	CHAN5G(88, 0),		CHAN5G(90, 0),
	CHAN5G(92, 0),		CHAN5G(94, 0),
	CHAN5G(96, 0),		CHAN5G(98, 0),
	CHAN5G(100, 0),		CHAN5G(102, 0),
	CHAN5G(104, 0),		CHAN5G(106, 0),
	CHAN5G(108, 0),		CHAN5G(110, 0),
	CHAN5G(112, 0),		CHAN5G(114, 0),
	CHAN5G(116, 0),		CHAN5G(118, 0),
	CHAN5G(120, 0),		CHAN5G(122, 0),
	CHAN5G(124, 0),		CHAN5G(126, 0),
	CHAN5G(128, 0),		CHAN5G(130, 0),
	CHAN5G(132, 0),		CHAN5G(134, 0),
	CHAN5G(136, 0),		CHAN5G(138, 0),
	CHAN5G(140, 0),		CHAN5G(142, 0),
	CHAN5G(144, 0),		CHAN5G(145, 0),
	CHAN5G(146, 0),		CHAN5G(147, 0),
	CHAN5G(148, 0),		CHAN5G(149, 0),
	CHAN5G(150, 0),		CHAN5G(151, 0),
	CHAN5G(152, 0),		CHAN5G(153, 0),
	CHAN5G(154, 0),		CHAN5G(155, 0),
	CHAN5G(156, 0),		CHAN5G(157, 0),
	CHAN5G(158, 0),		CHAN5G(159, 0),
	CHAN5G(160, 0),		CHAN5G(161, 0),
	CHAN5G(162, 0),		CHAN5G(163, 0),
	CHAN5G(164, 0),		CHAN5G(165, 0),
	CHAN5G(166, 0),		CHAN5G(168, 0),
	CHAN5G(170, 0),		CHAN5G(172, 0),
	CHAN5G(174, 0),		CHAN5G(176, 0),
	CHAN5G(178, 0),		CHAN5G(180, 0),
	CHAN5G(182, 0),
};

static struct ieee80211_channel b43_5ghz_nphy_chantable_limited[] = {
	CHAN5G(36, 0),		CHAN5G(40, 0),
	CHAN5G(44, 0),		CHAN5G(48, 0),
	CHAN5G(149, 0),		CHAN5G(153, 0),
	CHAN5G(157, 0),		CHAN5G(161, 0),
	CHAN5G(165, 0),
};

static struct ieee80211_channel b43_5ghz_aphy_chantable[] = {
	CHAN5G(34, 0),		CHAN5G(36, 0),
	CHAN5G(38, 0),		CHAN5G(40, 0),
	CHAN5G(42, 0),		CHAN5G(44, 0),
	CHAN5G(46, 0),		CHAN5G(48, 0),
	CHAN5G(52, 0),		CHAN5G(56, 0),
	CHAN5G(60, 0),		CHAN5G(64, 0),
	CHAN5G(100, 0),		CHAN5G(104, 0),
	CHAN5G(108, 0),		CHAN5G(112, 0),
	CHAN5G(116, 0),		CHAN5G(120, 0),
	CHAN5G(124, 0),		CHAN5G(128, 0),
	CHAN5G(132, 0),		CHAN5G(136, 0),
	CHAN5G(140, 0),		CHAN5G(149, 0),
	CHAN5G(153, 0),		CHAN5G(157, 0),
	CHAN5G(161, 0),		CHAN5G(165, 0),
	CHAN5G(184, 0),		CHAN5G(188, 0),
	CHAN5G(192, 0),		CHAN5G(196, 0),
	CHAN5G(200, 0),		CHAN5G(204, 0),
	CHAN5G(208, 0),		CHAN5G(212, 0),
	CHAN5G(216, 0),
};

/* 802.11ac UNII 20 MHz channels supported by the BCM4352/4360 AC-PHY. */
static struct ieee80211_channel b43_5ghz_acphy_chantable[] = {
	CHAN5G(36, 0),		CHAN5G(40, 0),
	CHAN5G(44, 0),		CHAN5G(48, 0),
	CHAN5G(52, 0),		CHAN5G(56, 0),
	CHAN5G(60, 0),		CHAN5G(64, 0),
	CHAN5G(100, 0),		CHAN5G(104, 0),
	CHAN5G(108, 0),		CHAN5G(112, 0),
	CHAN5G(116, 0),		CHAN5G(120, 0),
	CHAN5G(124, 0),		CHAN5G(128, 0),
	CHAN5G(132, 0),		CHAN5G(136, 0),
	CHAN5G(140, 0),		CHAN5G(144, 0),
	CHAN5G(149, 0),		CHAN5G(153, 0),
	CHAN5G(157, 0),		CHAN5G(161, 0),
	CHAN5G(165, 0),
};

/* The HT-PHY's: the channels radio_2059.c has tuning values for. */
static struct ieee80211_channel b43_5ghz_htphy_chantable[] = {
	CHAN5G(36, 0),		CHAN5G(40, 0),
	CHAN5G(44, 0),		CHAN5G(48, 0),
	CHAN5G(52, 0),		CHAN5G(56, 0),
	CHAN5G(60, 0),		CHAN5G(64, 0),
	CHAN5G(100, 0),		CHAN5G(104, 0),
	CHAN5G(108, 0),		CHAN5G(112, 0),
	CHAN5G(116, 0),		CHAN5G(120, 0),
	CHAN5G(124, 0),		CHAN5G(128, 0),
	CHAN5G(132, 0),		CHAN5G(136, 0),
	CHAN5G(140, 0),		CHAN5G(149, 0),
	CHAN5G(153, 0),		CHAN5G(157, 0),
	CHAN5G(161, 0),		CHAN5G(165, 0),
};
#undef CHAN4G
#undef CHAN5G

static struct ieee80211_supported_band b43_band_5GHz_nphy = {
	.band		= NL80211_BAND_5GHZ,
	.channels	= b43_5ghz_nphy_chantable,
	.n_channels	= ARRAY_SIZE(b43_5ghz_nphy_chantable),
	.bitrates	= b43_a_ratetable,
	.n_bitrates	= b43_a_ratetable_size,
};

static struct ieee80211_supported_band b43_band_5GHz_nphy_limited = {
	.band		= NL80211_BAND_5GHZ,
	.channels	= b43_5ghz_nphy_chantable_limited,
	.n_channels	= ARRAY_SIZE(b43_5ghz_nphy_chantable_limited),
	.bitrates	= b43_a_ratetable,
	.n_bitrates	= b43_a_ratetable_size,
};

static struct ieee80211_supported_band b43_band_5GHz_htphy = {
	.band		= NL80211_BAND_5GHZ,
	.channels	= b43_5ghz_htphy_chantable,
	.n_channels	= ARRAY_SIZE(b43_5ghz_htphy_chantable),
	.bitrates	= b43_a_ratetable,
	.n_bitrates	= b43_a_ratetable_size,
};

static struct ieee80211_supported_band b43_band_5GHz_aphy = {
	.band		= NL80211_BAND_5GHZ,
	.channels	= b43_5ghz_aphy_chantable,
	.n_channels	= ARRAY_SIZE(b43_5ghz_aphy_chantable),
	.bitrates	= b43_a_ratetable,
	.n_bitrates	= b43_a_ratetable_size,
};

static struct ieee80211_supported_band b43_band_5GHz_acphy = {
	.band		= NL80211_BAND_5GHZ,
	.channels	= b43_5ghz_acphy_chantable,
	.n_channels	= ARRAY_SIZE(b43_5ghz_acphy_chantable),
	.bitrates	= b43_a_ratetable,
	.n_bitrates	= b43_a_ratetable_size,
};

static struct ieee80211_supported_band b43_band_2GHz = {
	.band		= NL80211_BAND_2GHZ,
	.channels	= b43_2ghz_chantable,
	.n_channels	= ARRAY_SIZE(b43_2ghz_chantable),
	.bitrates	= b43_g_ratetable,
	.n_bitrates	= b43_g_ratetable_size,
};

static struct ieee80211_supported_band b43_band_2ghz_limited = {
	.band		= NL80211_BAND_2GHZ,
	.channels	= b43_2ghz_chantable,
	.n_channels	= b43_2ghz_chantable_limited_size,
	.bitrates	= b43_g_ratetable,
	.n_bitrates	= b43_g_ratetable_size,
};

static struct ieee80211_supported_band b43_band_2ghz_no_ch14 = {
	.band		= NL80211_BAND_2GHZ,
	.channels	= b43_2ghz_chantable,
	.n_channels	= b43_2ghz_chantable_no_ch14_size,
	.bitrates	= b43_g_ratetable,
	.n_bitrates	= b43_g_ratetable_size,
};

static void b43_wireless_core_exit(struct b43_wldev *dev);
static int b43_wireless_core_init(struct b43_wldev *dev);
static struct b43_wldev * b43_wireless_core_stop(struct b43_wldev *dev);
static int b43_wireless_core_start(struct b43_wldev *dev);
static void b43_op_bss_info_changed(struct ieee80211_hw *hw,
				    struct ieee80211_vif *vif,
				    struct ieee80211_bss_conf *conf,
				    u64 changed);

/* mac80211 reports the channel and global limit in conf.power_level, and
 * the interface's user and AP (power constraint) limit in bss_conf.txpower.
 * @force checks the TX power even when the limit stays. */
static void b43_update_txpower(struct b43_wldev *dev, bool force)
{
	struct b43_wl *wl = dev->wl;
	int power = wl->hw->conf.power_level;

	if (wl->vif && wl->vif->bss_conf.txpower > 0)
		power = power ? min(power, wl->vif->bss_conf.txpower) :
				wl->vif->bss_conf.txpower;
	if (power && power != dev->phy.desired_txpower) {
		dev->phy.desired_txpower = power;
		force = true;
	}
	if (force)
		b43_phy_txpower_check(dev, B43_TXPWR_IGNORE_TIME |
					   B43_TXPWR_IGNORE_TSSI);
}

static int b43_ratelimit(struct b43_wl *wl)
{
	if (!wl || !wl->current_dev)
		return 1;
	if (b43_status(wl->current_dev) < B43_STAT_STARTED)
		return 1;
	/* We are up and running.
	 * Ratelimit the messages to avoid DoS over the net. */
	return net_ratelimit();
}

void b43info(struct b43_wl *wl, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (b43_modparam_verbose < B43_VERBOSITY_INFO)
		return;
	if (!b43_ratelimit(wl))
		return;

	va_start(args, fmt);

	vaf.fmt = fmt;
	vaf.va = &args;

	printk(KERN_INFO "b43-%s: %pV",
	       (wl && wl->hw) ? wiphy_name(wl->hw->wiphy) : "wlan", &vaf);

	va_end(args);
}

void b43err(struct b43_wl *wl, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (b43_modparam_verbose < B43_VERBOSITY_ERROR)
		return;
	if (!b43_ratelimit(wl))
		return;

	va_start(args, fmt);

	vaf.fmt = fmt;
	vaf.va = &args;

	printk(KERN_ERR "b43-%s ERROR: %pV",
	       (wl && wl->hw) ? wiphy_name(wl->hw->wiphy) : "wlan", &vaf);

	va_end(args);
}

/*
 * An error that ends in a controller restart, and so happens at most once
 * per restart: not rate-limited, or the messages of the bring-up the restart
 * interrupted use up net_ratelimit()'s budget and the cause is never seen.
 */
void b43err_restart(struct b43_wl *wl, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (b43_modparam_verbose < B43_VERBOSITY_ERROR)
		return;

	va_start(args, fmt);

	vaf.fmt = fmt;
	vaf.va = &args;

	printk(KERN_ERR "b43-%s ERROR: %pV",
	       (wl && wl->hw) ? wiphy_name(wl->hw->wiphy) : "wlan", &vaf);

	va_end(args);
}

void b43warn(struct b43_wl *wl, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (b43_modparam_verbose < B43_VERBOSITY_WARN)
		return;
	if (!b43_ratelimit(wl))
		return;

	va_start(args, fmt);

	vaf.fmt = fmt;
	vaf.va = &args;

	printk(KERN_WARNING "b43-%s warning: %pV",
	       (wl && wl->hw) ? wiphy_name(wl->hw->wiphy) : "wlan", &vaf);

	va_end(args);
}

void b43dbg(struct b43_wl *wl, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (b43_modparam_verbose < B43_VERBOSITY_DEBUG)
		return;

	va_start(args, fmt);

	vaf.fmt = fmt;
	vaf.va = &args;

	printk(KERN_DEBUG "b43-%s debug: %pV",
	       (wl && wl->hw) ? wiphy_name(wl->hw->wiphy) : "wlan", &vaf);

	va_end(args);
}

static void b43_ram_write(struct b43_wldev *dev, u16 offset, u32 val)
{
	u32 macctl;

	B43_WARN_ON(offset % 4 != 0);

	macctl = b43_read32(dev, B43_MMIO_MACCTL);
	if (macctl & B43_MACCTL_BE)
		val = swab32(val);

	b43_write32(dev, B43_MMIO_RAM_CONTROL, offset);
	b43_write32(dev, B43_MMIO_RAM_DATA, val);
}

static void b43_ram_seq_write(struct b43_wldev *dev, struct b43_ram_seq *seq,
			      u16 offset, u32 val)
{
	B43_WARN_ON(offset % 4 != 0);

	if (offset != seq->next)
		b43_write32(dev, B43_MMIO_RAM_CONTROL, offset);
	b43_write32(dev, B43_MMIO_RAM_DATA, seq->swap ? swab32(val) : val);
	seq->next = offset + sizeof(u32);
}

/*
 * Whether wl writes the template RAM of this core in sequence, the pointer
 * once and then the words: the AC's and the LCN-PHY's, in their captures.
 */
bool b43_ram_in_sequence(struct b43_wldev *dev)
{
	return dev->phy.type == B43_PHYTYPE_AC ||
	       dev->phy.type == B43_PHYTYPE_LCN;
}

/* brcms_b_write_template_ram(): the pointer, the byte order, the words */
static void b43_ram_write_buf(struct b43_wldev *dev, u16 offset,
			      const u32 *buf, unsigned int n)
{
	unsigned int i;
	bool swap;

	b43_write32(dev, B43_MMIO_RAM_CONTROL, offset);
	swap = b43_read32(dev, B43_MMIO_MACCTL) & B43_MACCTL_BE;
	for (i = 0; i < n; i++)
		b43_write32(dev, B43_MMIO_RAM_DATA, swap ? swab32(buf[i]) : buf[i]);
}

/* A template word: in sequence where wl writes so, one by one elsewhere. */
void b43_tpl_write(struct b43_wldev *dev, struct b43_ram_seq *seq,
		   u16 offset, u32 val)
{
	if (seq)
		b43_ram_seq_write(dev, seq, offset, val);
	else
		b43_ram_write(dev, offset, val);
}

u32 b43_shm_read32(struct b43_wldev *dev, u16 routing, u16 offset)
{
	u32 ret;

	if (routing == B43_SHM_SHARED) {
		B43_WARN_ON(offset & 0x0001);
		if (offset & 0x0003) {
			/* Unaligned access */
			b43_shm_control_word(dev, routing, offset >> 2);
			ret = b43_read16(dev, B43_MMIO_SHM_DATA_UNALIGNED);
			b43_shm_control_word(dev, routing, (offset >> 2) + 1);
			ret |= ((u32)b43_read16(dev, B43_MMIO_SHM_DATA)) << 16;

			goto out;
		}
		offset >>= 2;
	}
	b43_shm_control_word(dev, routing, offset);
	ret = b43_read32(dev, B43_MMIO_SHM_DATA);
out:
	return ret;
}

u16 b43_shm_read16(struct b43_wldev *dev, u16 routing, u16 offset)
{
	u16 ret;

	if (routing == B43_SHM_SHARED) {
		B43_WARN_ON(offset & 0x0001);
		if (offset & 0x0003) {
			/* Unaligned access */
			b43_shm_control_word(dev, routing, offset >> 2);
			ret = b43_read16(dev, B43_MMIO_SHM_DATA_UNALIGNED);

			goto out;
		}
		offset >>= 2;
	}
	b43_shm_control_word(dev, routing, offset);
	ret = b43_read16(dev, B43_MMIO_SHM_DATA);
out:
	return ret;
}

void b43_shm_write32(struct b43_wldev *dev, u16 routing, u16 offset, u32 value)
{
	if (routing == B43_SHM_SHARED) {
		B43_WARN_ON(offset & 0x0001);
		if (offset & 0x0003) {
			/* Unaligned access */
			b43_shm_control_word(dev, routing, offset >> 2);
			b43_write16(dev, B43_MMIO_SHM_DATA_UNALIGNED,
				    value & 0xFFFF);
			b43_shm_control_word(dev, routing, (offset >> 2) + 1);
			b43_write16(dev, B43_MMIO_SHM_DATA,
				    (value >> 16) & 0xFFFF);
			return;
		}
		offset >>= 2;
	}
	b43_shm_control_word(dev, routing, offset);
	b43_write32(dev, B43_MMIO_SHM_DATA, value);
}

void b43_shm_write16(struct b43_wldev *dev, u16 routing, u16 offset, u16 value)
{
	if (routing == B43_SHM_SHARED) {
		B43_WARN_ON(offset & 0x0001);
		if (offset & 0x0003) {
			/* Unaligned access */
			b43_shm_control_word(dev, routing, offset >> 2);
			b43_write16(dev, B43_MMIO_SHM_DATA_UNALIGNED, value);
			return;
		}
		offset >>= 2;
	}
	b43_shm_control_word(dev, routing, offset);
	b43_write16(dev, B43_MMIO_SHM_DATA, value);
}

/* The HOSTFn cells are not contiguous: HOSTF4 is +0x18 from HOSTF3, HOSTF5
 * +0x5c from HOSTF4. */
static const u16 b43_hostf_regs[] = {
	B43_SHM_SH_HOSTF1,
	B43_SHM_SH_HOSTF2,
	B43_SHM_SH_HOSTF3,
	B43_SHM_SH_HOSTF4,
	B43_SHM_SH_HOSTF5,
};

/* Write one HOSTFn word as it stands, changed or not */
void b43_mhf_write(struct b43_wldev *dev, unsigned int slot)
{
	if (WARN_ON(slot >= ARRAY_SIZE(b43_hostf_regs)))
		return;
	b43_shm_write16(dev, B43_SHM_SHARED, b43_hostf_regs[slot],
			dev->mhfs[slot]);
}

/*
 * brcms_b_mhf(): update one HOSTFn word, slot 0..4, keeping the bits of
 * @mask and setting @set; the cell follows if the word changes and the
 * shadow is not held.
 */
void b43_mhf_maskset(struct b43_wldev *dev, unsigned int slot, u16 mask,
		     u16 set)
{
	u16 old;

	if (WARN_ON(slot >= ARRAY_SIZE(b43_hostf_regs)))
		return;
	old = dev->mhfs[slot];
	dev->mhfs[slot] = (old & mask) | set;
	if (!dev->mhf_hold && dev->mhfs[slot] != old)
		b43_mhf_write(dev, slot);
}

/* The first three words as one value, the B43_HF_* flags */
u64 b43_hf_read(struct b43_wldev *dev)
{
	return (u64)dev->mhfs[2] << 32 | (u64)dev->mhfs[1] << 16 |
	       dev->mhfs[0];
}

void b43_hf_write(struct b43_wldev *dev, u64 value)
{
	b43_mhf_maskset(dev, 0, 0, FIELD_GET(GENMASK_ULL(15, 0), value));
	b43_mhf_maskset(dev, 1, 0, FIELD_GET(GENMASK_ULL(31, 16), value));
	b43_mhf_maskset(dev, 2, 0, FIELD_GET(GENMASK_ULL(47, 32), value));
}

void b43_tsf_read(struct b43_wldev *dev, u64 *tsf)
{
	u32 low, high;

	B43_WARN_ON(dev->dev->core_rev < 3);

	/* The hardware guarantees us an atomic read, if we
	 * read the low register first. */
	low = b43_read32(dev, B43_MMIO_REV3PLUS_TSF_LOW);
	high = b43_read32(dev, B43_MMIO_REV3PLUS_TSF_HIGH);

	*tsf = high;
	*tsf <<= 32;
	*tsf |= low;
}

void b43_time_lock(struct b43_wldev *dev)
{
	b43_macctl_maskset(dev, ~0, B43_MACCTL_TBTTHOLD);
	/* Commit the write */
	b43_read32(dev, B43_MMIO_MACCTL);
}

void b43_time_unlock(struct b43_wldev *dev)
{
	b43_macctl_maskset(dev, ~B43_MACCTL_TBTTHOLD, 0);
	/* Commit the write */
	b43_read32(dev, B43_MMIO_MACCTL);
}

static void b43_tsf_write_locked(struct b43_wldev *dev, u64 tsf)
{
	u32 low, high;

	B43_WARN_ON(dev->dev->core_rev < 3);

	low = lower_32_bits(tsf);
	high = upper_32_bits(tsf);
	/* The hardware guarantees us an atomic write, if we
	 * write the low register first. */
	b43_write32(dev, B43_MMIO_REV3PLUS_TSF_LOW, low);
	b43_write32(dev, B43_MMIO_REV3PLUS_TSF_HIGH, high);
}

void b43_tsf_write(struct b43_wldev *dev, u64 tsf)
{
	dev->rx_ht_valid = false;
	b43_time_lock(dev);
	b43_tsf_write_locked(dev, tsf);
	b43_time_unlock(dev);
}

/* Whether the address match table has the wide layout: 64 rows with a flags
 * half-word, rather than the plain address rows the older cores take.
 *
 * 42 is the revision the captures report, on all three boards they come from,
 * and the one on which the stock driver's MACFILTER writer is never entered. 41
 * has not been seen and lower revisions are untested, so they keep the old
 * path: getting this boundary wrong downwards would leave the receive filter
 * unprogrammed, while getting it wrong upwards only leaves things as they are
 * today.
 *
 * The number is comparable with what the captures show directly: the value the
 * driver puts in B43_SHM_SH_WLCOREREV is this same field. */
static bool b43_amt_wide(struct b43_wldev *dev)
{
	return dev->dev->core_rev >= 42;
}

/*
 * One entry of the address match table.
 *
 * Same routing and the same address packing keymac_write() has always used --
 * B43_SHM_RCMTA, one word pair per index, low byte first -- with the flags
 * half-word the AC cores keep above the last two address bytes. Passing
 * B43_AMT_KEEP_FLAGS leaves the flags alone, which is what the callers that
 * only set an address want.
 *
 * The entry is two words at index * 2. The second is written 32 bits wide so
 * the flags go with it: writing 16 bits, as keymac_write() did, leaves
 * whatever the flags were. Both words are read before they are written, as
 * the stock driver does on every row at the bus; the flags B43_AMT_KEEP_FLAGS
 * keeps are the ones that read returns.
 */
#define B43_AMT_KEEP_FLAGS	0xffff

/* Rows available for keys and matches. The wide layout has 64, and reserves the
 * top two for the station address and the BSSID. */
static u16 b43_amt_entries(struct b43_wldev *dev)
{
	return b43_amt_wide(dev) ? B43_AMT_WIDE_ENTRIES : B43_NR_PAIRWISE_KEYS;
}

static void b43_amt_write(struct b43_wldev *dev, u16 index, const u8 *addr,
			  u16 flags)
{
	u32 lo = 0, hi = 0, old_hi;

	b43_shm_read32(dev, B43_SHM_RCMTA, (index * 2) + 0);
	old_hi = b43_shm_read32(dev, B43_SHM_RCMTA, (index * 2) + 1);

	if (addr) {
		lo = get_unaligned_le32(addr);
		hi = get_unaligned_le16(addr + 4);
	}

	if (flags == B43_AMT_KEEP_FLAGS)
		hi |= old_hi & 0xffff0000;
	else
		hi |= (u32)flags << 16;

	b43_shm_write32(dev, B43_SHM_RCMTA, (index * 2) + 0, lo);
	b43_shm_write32(dev, B43_SHM_RCMTA, (index * 2) + 1, hi);
}

static
void b43_macfilter_set(struct b43_wldev *dev, u16 offset, const u8 *mac)
{
	static const u8 zero_addr[ETH_ALEN] = { 0 };
	u16 data;

	if (!mac)
		mac = zero_addr;

	/*
	 * On the wide layout the hardware does not read this port: the address
	 * match table replaces it, its two top rows holding these addresses. A
	 * capture with the stock driver's writer for the port traced never
	 * enters it, while the table is written throughout the bring-up.
	 */
	if (b43_amt_wide(dev)) {
		u16 index, flags;

		switch (offset) {
		case B43_MACFILTER_SELF:
			index = B43_AMT_SELF;
			flags = B43_AMT_F_SELF;
			break;
		case B43_MACFILTER_BSSID:
			index = B43_AMT_BSSID;
			flags = B43_AMT_F_BSSID;
			break;
		default:
			B43_WARN_ON(1);
			return;
		}
		b43_amt_write(dev, index, mac, flags);
		return;
	}

	offset |= 0x0020;
	b43_write16(dev, B43_MMIO_MACFILTER_CONTROL, offset);

	data = mac[0];
	data |= mac[1] << 8;
	b43_write16(dev, B43_MMIO_MACFILTER_DATA, data);
	data = mac[2];
	data |= mac[3] << 8;
	b43_write16(dev, B43_MMIO_MACFILTER_DATA, data);
	data = mac[4];
	data |= mac[5] << 8;
	b43_write16(dev, B43_MMIO_MACFILTER_DATA, data);
}

/* The station address in AC template RAM, padded to eight bytes. */
#define B43_TPL_AC_MACADDR	0x0048

static void b43_write_macaddr_template_ac(struct b43_wldev *dev, const u8 *mac)
{
	struct b43_ram_seq seq = {
		.next = U16_MAX,
		.swap = !!(b43_read32(dev, B43_MMIO_MACCTL) & B43_MACCTL_BE),
	};

	b43_ram_seq_write(dev, &seq, B43_TPL_AC_MACADDR,
			  get_unaligned_le32(mac));
	b43_ram_seq_write(dev, &seq, B43_TPL_AC_MACADDR + sizeof(u32),
			  get_unaligned_le16(mac + 4));
}

static void b43_write_mac_bssid_templates(struct b43_wldev *dev)
{
	const u8 *mac;
	const u8 *bssid;
	u8 mac_bssid[ETH_ALEN * 2] __aligned(2);
	int i;
	u32 tmp;

	bssid = dev->wl->bssid;
	mac = dev->wl->mac_addr;

	b43_macfilter_set(dev, B43_MACFILTER_BSSID, bssid);

	/* On the AC the station address goes to B43_TPL_AC_MACADDR. */
	if (dev->phy.type == B43_PHYTYPE_AC)
		return;

	ether_addr_copy(mac_bssid, mac);
	ether_addr_copy(mac_bssid + ETH_ALEN, bssid);

	/* Write our MAC address and BSSID to template ram */
	for (i = 0; i < ARRAY_SIZE(mac_bssid); i += sizeof(u32)) {
		tmp = (u32) (mac_bssid[i + 0]);
		tmp |= (u32) (mac_bssid[i + 1]) << 8;
		tmp |= (u32) (mac_bssid[i + 2]) << 16;
		tmp |= (u32) (mac_bssid[i + 3]) << 24;
		b43_ram_write(dev, 0x20 + i, tmp);
	}
	if (b43_ht_enabled(dev)) {
		b43_ram_write(dev, B43_RAM_BA_TA, get_unaligned_le32(mac));
		b43_ram_write(dev, B43_RAM_BA_TA + 4,
			      get_unaligned_le16(mac + 4));
	}
}

/* Shared-memory copy of the station address, AC PHY only. Three words at
 * B43_SHM_SH_AC_MACADDR, low byte of each address pair first, which is the
 * same packing b43_macfilter_set() uses for the MACFILTER port. */
static void b43_shm_macaddr_set(struct b43_wldev *dev, const u8 *mac)
{
	unsigned int i;

	for (i = 0; i < ETH_ALEN; i += 2)
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_AC_MACADDR + i,
				get_unaligned_le16(mac + i));
}

/*
 * One beamformee's slot, as wl 7.14 fills it when a beamformee joins on the
 * RT-AC66U B1 (router-data/rt-ac66u-b1/mmio-txbf-5g36-80.zip and
 * mmio-txbf2.zip, slot 0 at byte 0x080c, slot 1 at 0x082c): word 4 0x0015,
 * word 5, word 6 0x000d with the width (0x000d / 0x200d / 0x400d at 20 / 40
 * / 80 MHz, the same in every slot) and words 9-11 our address. Words 7 and
 * 8 it does not write: they keep the microcode's 0x1471 and 0x8492 at every
 * width and in every slot. Written with the MAC suspended.
 *
 * Word 5 is 0x0002 | (the station has more than one stream): 0x0003 for a
 * OnePlus Nord 2 (two streams), 0x0002 for an rtl8821ae (one). Bit 0 stays
 * clear here: with it the downlink to the Nord 2 drops now and then under
 * 784.2 (103, 145, 159, 186 Mbit/s against a steady 204-209 without).
 */
static void b43_txbf_write_slot(struct b43_wldev *dev, unsigned int slot)
{
	const struct b43_txbf_link *l = &dev->txbf[slot];
	enum nl80211_chan_width width = dev->wl->hw->conf.chandef.width;
	u16 b = dev->txbf_base * 2 + slot * 0x20;
	u16 w0c = 0x000d;

	if (width == NL80211_CHAN_WIDTH_80)
		w0c |= 0x4000;
	else if (width == NL80211_CHAN_WIDTH_40)
		w0c |= 0x2000;

	b43_shm_write16(dev, B43_SHM_SHARED, b + 0x08, 0x0015);
	b43_shm_write16(dev, B43_SHM_SHARED, b + 0x0a, 0x0002);
	b43_shm_write16(dev, B43_SHM_SHARED, b + 0x0c, w0c);
	b43_shm_write16(dev, B43_SHM_SHARED, b + 0x12,
			get_unaligned_le16(l->addr));
	b43_shm_write16(dev, B43_SHM_SHARED, b + 0x14,
			get_unaligned_le16(l->addr + 2));
	b43_shm_write16(dev, B43_SHM_SHARED, b + 0x16,
			get_unaligned_le16(l->addr + 4));
}

/*
 * The key's row in the per-row table: 0x1000 | slot << 13, as wl 7.14 marks
 * them with WPA2 (mmio-txbf2.zip: 0x0668 0x1000 for slot 0, 0x066a 0x3000
 * for slot 1), cleared when the key goes.
 */
static void b43_txbf_set_row(struct b43_wldev *dev, u8 row, int slot)
{
	u16 off = B43_SHM_SH_AMT_INFO + row * 2;
	u16 v = b43_shm_read16(dev, B43_SHM_SHARED, off) & 0x0fff;

	if (slot >= 0)
		v |= B43_AMT_INFO_TXBF |
		     FIELD_PREP(B43_AMT_INFO_TXBF_SLOT, slot);
	b43_shm_write16(dev, B43_SHM_SHARED, off, v);
}

/*
 * The block, as wl 7.14 sets it up at every bring-up, with and without
 * txbf (router-data/rt-ac66u-b1/mmio-txbf-5g36-80.zip): the sounding period
 * 6250 at +0xE0 (byte 0x08ec there) and the control word at +0x6E0 (0x0eec)
 * written 0. Nothing when the board transmits on one chain. The slots of
 * before go: the keys they hung on go with the core.
 */
static void b43_txbf_init(struct b43_wldev *dev)
{
	unsigned int i;
	u16 base;

	for (i = 0; i < B43_TXBF_SLOTS; i++) {
		if (dev->txbf[i].bsta)
			WRITE_ONCE(dev->txbf[i].bsta->txbf_slot, 0);
		dev->txbf[i].bsta = NULL;
	}
	dev->txbf_base = 0;
	if (!modparam_txbf || dev->phy.type != B43_PHYTYPE_AC ||
	    !dev->fw.layout.txbf ||
	    hweight8(dev->txchain) < 2)
		return;

	base = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_TXBF_BLK);
	if (!base || base >= 0x1000 - B43_TXBF_CTL / 2)
		return;
	b43_shm_write16(dev, B43_SHM_SHARED, base * 2 + B43_TXBF_SOUNDING,
			B43_TXBF_SOUNDING_DEFAULT);
	b43_shm_write16(dev, B43_SHM_SHARED, base * 2 + B43_TXBF_CTL, 0);
	dev->txbf_base = base;
	b43dbg(dev->wl, "TX beamforming block at 0x%04x\n", base);
}

/*
 * A VHT station that takes a beamformed frame gets a slot when its pairwise
 * key is in, and the key's address match row points at it; frames to it are
 * then beamformed (b43_txhdr_ac_txbf()). wl 7.14 fills the slot when the
 * station joins and marks the row when the key goes in, right after the
 * key's address match entry (mmio-txbf2.zip, WPA2: 0x0668 0x0000 ->
 * 0x1000); on an open BSS it beamforms without a row (mmio-txbf-5g36-80.zip:
 * the slot is filled, no row is marked). A station whose frames are not
 * encrypted in hardware has no key here: it gets its slot when it is
 * authorized, with no row (B43_TXBF_NO_ROW, b43_op_sta_state()).
 */
static void b43_txbf_link(struct b43_wldev *dev, struct ieee80211_vif *vif,
			  struct ieee80211_sta *sta, u8 row)
{
	struct b43_sta *bsta = (struct b43_sta *)sta->drv_priv;
	u32 cap = sta->deflink.vht_cap.cap;
	unsigned int i;

	/* Not on 2.4 GHz: VHT there (vht2g) announces no beamformer. */
	if (!dev->txbf_base || !sta->deflink.vht_cap.vht_supported ||
	    b43_current_band(dev->wl) != NL80211_BAND_5GHZ ||
	    !(cap & IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE) ||
	    bsta->txbf_slot)
		return;
	for (i = 0; i < B43_TXBF_SLOTS; i++)
		if (!dev->txbf[i].bsta)
			break;
	if (i == B43_TXBF_SLOTS)
		return;

	dev->txbf[i].bsta = bsta;
	dev->txbf[i].row = row;
	ether_addr_copy(dev->txbf[i].addr, vif->addr);
	b43_mac_suspend(dev);
	b43_txbf_write_slot(dev, i);
	if (row != B43_TXBF_NO_ROW)
		b43_txbf_set_row(dev, row, i);
	b43_mac_enable(dev);
	WRITE_ONCE(bsta->txbf_slot, i + 1);
	b43dbg(dev->wl, "TX beamforming to %pM in slot %u\n", sta->addr, i);
}

static void b43_txbf_unlink(struct b43_wldev *dev, struct ieee80211_sta *sta)
{
	struct b43_sta *bsta = (struct b43_sta *)sta->drv_priv;
	unsigned int slot = bsta->txbf_slot;

	if (!slot || slot > B43_TXBF_SLOTS || dev->txbf[slot - 1].bsta != bsta)
		return;
	WRITE_ONCE(bsta->txbf_slot, 0);
	if (dev->txbf[slot - 1].row != B43_TXBF_NO_ROW)
		b43_txbf_set_row(dev, dev->txbf[slot - 1].row, -1);
	dev->txbf[slot - 1].bsta = NULL;
}

/* A new width: the slots carry it. */
static void b43_txbf_update_slots(struct b43_wldev *dev)
{
	unsigned int i;

	for (i = 0; i < B43_TXBF_SLOTS; i++)
		if (dev->txbf_base && dev->txbf[i].bsta)
			b43_txbf_write_slot(dev, i);
}

static int b43_mbss_slot(struct b43_wl *wl, const struct ieee80211_vif *vif)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(wl->mbss_vif); i++)
		if (vif && wl->mbss_vif[i] == vif)
			return i;
	return -1;
}

static void b43_mbss_amt_upload(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;
	unsigned int i;

	/*
	 * Only the rows in use: the core init clears the whole table before
	 * this, and removing an interface clears its row, so with one AP the
	 * table gets no write the stock driver does not make.
	 */
	if (!b43_amt_wide(dev))
		return;
	for (i = 0; i < ARRAY_SIZE(wl->mbss_vif); i++)
		if (wl->mbss_vif[i])
			b43_amt_write(dev, B43_AMT_MBSS(i), wl->mbss_vif[i]->addr,
				      B43_AMT_F_MBSS);
}

/* Whether further APs are matched by the SHM base address (BCM4331) */
static bool b43_mbss_shm(struct b43_wldev *dev)
{
	return !b43_amt_wide(dev) &&
	       b43_mbss_shm_core(dev->dev->core_rev) &&
	       dev->fw.rev == B43_MBSS_SHM_FW_REV;
}

/* The address of the first further AP, which sets their block */
static const u8 *b43_mbss_block(struct b43_wl *wl)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(wl->mbss_vif); i++)
		if (wl->mbss_vif[i])
			return wl->mbss_vif[i]->addr;
	return NULL;
}

/*
 * The base address and mask the BCM4331's ucode compares the receiver
 * address with (SHM_MBSS_BSSID0-2 in Broadcom's d11.h; ucode 784 at
 * 0x083B-0x0842): the block of the further APs' addresses while they run,
 * zero otherwise. The first AP is matched by its own address, so it may
 * lie outside the block and keep the factory address. Reading SHM back
 * while Broadcom's driver runs one, two and four APs on an R6400 v2 shows
 * the same: base 0 with one AP; with more, the block with mask 0x000f.
 */
static void b43_mbss_shm_upload(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;
	u16 mask = B43_MBSS_MAX - 1;
	const u8 *m;

	if (!b43_mbss_shm(dev))
		return;
	m = b43_mbss_block(wl);
	if (!m) {
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_BASE, 0);
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_BASE + 2, 0);
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_BASE + 4, 0);
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_MASK, 0);
		return;
	}
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_BASE,
			get_unaligned_le16(m));
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_BASE + 2,
			get_unaligned_le16(m + 2));
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_BASE + 4,
			m[4] | (m[5] & ~mask) << 8);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MBSS_MASK, mask);
	b43dbg(wl, "Multi-AP: base %pM mask 0x%x\n", m, mask);
}

/* A further AP's row in the wide table, or the BCM4331's base address */
static void b43_mbss_match(struct b43_wldev *dev, unsigned int i,
			   const u8 *addr)
{
	if (b43_amt_wide(dev))
		b43_amt_write(dev, B43_AMT_MBSS(i), addr,
			      addr ? B43_AMT_F_MBSS : 0);
	else
		b43_mbss_shm_upload(dev);
}

static void b43_upload_card_macaddress(struct b43_wldev *dev)
{
	b43_mbss_amt_upload(dev);
	b43_mbss_shm_upload(dev);
	b43_write_mac_bssid_templates(dev);
	b43_macfilter_set(dev, B43_MACFILTER_SELF, dev->wl->mac_addr);
	if (dev->phy.type == B43_PHYTYPE_AC) {
		b43_write_macaddr_template_ac(dev, dev->wl->mac_addr);
		b43_shm_macaddr_set(dev, dev->wl->mac_addr);
	}
}

static void b43_set_slot_time(struct b43_wldev *dev, u16 slot_time)
{
	/* slot_time is in usec. */

	/*
	 * The shared-memory slot time was left alone here because writing it
	 * hurt the transmit rate on BCM4311, and that was never understood. It
	 * is still left alone on those cores. From revision 42 both are
	 * written on either band, the IFS slot register first: the bus
	 * captures of the agcombo (7.14) and of the MacBookAir6,1 (6.30) write
	 * 0x0207 and then 9 on 5 GHz. The BCM43227 takes both too: without it
	 * the shared-memory slot time stays 20 us in a short-slot BSS. The
	 * BCM4313's wl writes both, as brcms_b_update_slot_timing().
	 */
	if (dev->dev->core_rev >= 42 || dev->phy.nphy_ht ||
	    dev->phy.type == B43_PHYTYPE_LCN) {
		b43_write16(dev, B43_MMIO_IFSSLOT, 510 + slot_time);
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_SLOTT,
				slot_time);
		return;
	}

	if (b43_current_band(dev->wl) == NL80211_BAND_5GHZ)
		return;
	b43_write16(dev, B43_MMIO_IFSSLOT, 510 + slot_time);
}

static void b43_short_slot_timing_enable(struct b43_wldev *dev)
{
	b43_set_slot_time(dev, 9);
}

static void b43_short_slot_timing_disable(struct b43_wldev *dev)
{
	b43_set_slot_time(dev, 20);
}

/* DummyTransmission function, as documented on
 * https://bcm-v4.sipsolutions.net/802.11/DummyTransmission
 */
void b43_dummy_transmission(struct b43_wldev *dev, bool ofdm, bool pa_on)
{
	struct b43_phy *phy = &dev->phy;
	unsigned int i, max_loop;
	u16 value;
	u32 buffer[5] = {
		0x00000000,
		0x00D40000,
		0x00000000,
		0x01000000,
		0x00000000,
	};

	if (ofdm) {
		max_loop = 0x1E;
		buffer[0] = 0x000201CC;
	} else {
		max_loop = 0xFA;
		buffer[0] = 0x000B846E;
	}

	if (b43_ram_in_sequence(dev))
		b43_ram_write_buf(dev, 0, buffer, ARRAY_SIZE(buffer));
	else
		for (i = 0; i < ARRAY_SIZE(buffer); i++)
			b43_ram_write(dev, i * 4, buffer[i]);

	b43_write16(dev, B43_MMIO_XMTSEL, 0x0000);

	if (dev->dev->core_rev < 11)
		b43_write16(dev, B43_MMIO_WEPCTL, 0x0000);
	else
		b43_write16(dev, B43_MMIO_WEPCTL, 0x0100);

	value = (ofdm ? 0x41 : 0x40);
	b43_write16(dev, B43_MMIO_TXE0_PHYCTL, value);
	if (phy->type == B43_PHYTYPE_N || phy->type == B43_PHYTYPE_LP ||
	    phy->type == B43_PHYTYPE_LCN || phy->type == B43_PHYTYPE_LCN40 ||
	    phy->type == B43_PHYTYPE_AC)
		b43_write16(dev, B43_MMIO_TXE0_PHYCTL1, 0x1A02);

	b43_write16(dev, B43_MMIO_TXE0_WM_0, 0x0000);
	b43_write16(dev, B43_MMIO_TXE0_WM_1, 0x0000);

	b43_write16(dev, B43_MMIO_XMTTPLATETXPTR, 0x0000);
	b43_write16(dev, B43_MMIO_XMTTXCNT, 0x0014);
	b43_write16(dev, B43_MMIO_XMTSEL, 0x0826);
	b43_write16(dev, B43_MMIO_TXE0_CTL, 0x0000);

	if (!pa_on && phy->type == B43_PHYTYPE_N) {
		; /*b43_nphy_pa_override(dev, false) */
	}

	switch (phy->type) {
	case B43_PHYTYPE_N:
	case B43_PHYTYPE_LCN:
	case B43_PHYTYPE_LCN40:
		b43_write16(dev, B43_MMIO_TXE0_AUX, 0x00D0);
		break;
	case B43_PHYTYPE_LP:
		b43_write16(dev, B43_MMIO_TXE0_AUX, 0x0050);
		break;
	default:
		b43_write16(dev, B43_MMIO_TXE0_AUX, 0x0030);
	}
	b43_read16(dev, B43_MMIO_TXE0_AUX);

	if (phy->radio_ver == 0x2050 && phy->radio_rev <= 0x5)
		b43_radio_write16(dev, 0x0051, 0x0017);
	for (i = 0x00; i < max_loop; i++) {
		value = b43_read16(dev, B43_MMIO_TXE0_STATUS);
		if (value & 0x0080)
			break;
		udelay(10);
	}
	for (i = 0x00; i < 0x0A; i++) {
		value = b43_read16(dev, B43_MMIO_TXE0_STATUS);
		if (value & 0x0400)
			break;
		udelay(10);
	}
	for (i = 0x00; i < 0x19; i++) {
		value = b43_read16(dev, B43_MMIO_IFSSTAT);
		if (!(value & 0x0100))
			break;
		udelay(10);
	}
	if (phy->radio_ver == 0x2050 && phy->radio_rev <= 0x5)
		b43_radio_write16(dev, 0x0051, 0x0037);
}

static void key_write(struct b43_wldev *dev,
		      u8 index, u8 algorithm, const u8 *key)
{
	unsigned int i;
	u32 offset;
	u16 value;
	u16 kidx;

	/* Key index/algo block. */
	kidx = b43_kidx_to_fw(dev, index);
	if (dev->fw.layout.kidx_empty_zero && algorithm == B43_SEC_ALGO_NONE)
		value = 0;
	else
		value = (kidx << 4) | b43_sec_algo_fw(dev, algorithm);
	b43_shm_write16(dev, B43_SHM_SHARED,
			dev->fw.layout.keyidxblock + (kidx * 2), value);

	/* Write the key to the Key Table Pointer offset */
	offset = dev->ktp + (index * B43_SEC_KEYSIZE);
	for (i = 0; i < B43_SEC_KEYSIZE; i += 2) {
		value = key[i];
		value |= (u16) (key[i + 1]) << 8;
		b43_shm_write16(dev, B43_SHM_SHARED, offset + i, value);
	}
}

static void keymac_write(struct b43_wldev *dev, u8 index, const u8 *addr)
{
	u8 pairwise_keys_start = B43_NR_GROUP_KEYS * 2;

	if (dev->fw.layout.new_kidx_api)
		pairwise_keys_start = B43_NR_GROUP_KEYS;

	B43_WARN_ON(index < pairwise_keys_start);
	/* We have four default TX keys and possibly four default RX keys.
	 * Physical mac 0 is mapped to physical key 4 or 8, depending
	 * on the firmware version.
	 * So we must adjust the index here.
	 */
	index -= pairwise_keys_start;
	B43_WARN_ON(index >= b43_amt_entries(dev));

	/*
	 * Receive match transmitter address (RCMTA) mechanism. On the wide
	 * layout a key row says it is live in its flags: the agcombo's 7.14.43
	 * writes B43_AMT_F_KEY above the station's address when it installs
	 * its pairwise key and clears the row with the key
	 * (router-data/vd625-agcombo/rxtx-1s-ht-ampdu.zip). Elsewhere the
	 * flags are kept.
	 */
	if (b43_amt_wide(dev))
		b43_amt_write(dev, index, addr, addr ? B43_AMT_F_KEY : 0);
	else
		b43_amt_write(dev, index, addr, B43_AMT_KEEP_FLAGS);
}

/* The ucode will use phase1 key with TEK key to decrypt rx packets.
 * When a packet is received, the iv32 is checked.
 * - if it doesn't the packet is returned without modification (and software
 *   decryption can be done). That's what happen when iv16 wrap.
 * - if it does, the rc4 key is computed, and decryption is tried.
 *   Either it will success and B43_RX_MAC_DEC is returned,
 *   either it fails and B43_RX_MAC_DEC|B43_RX_MAC_DECERR is returned
 *   and the packet is not usable (it got modified by the ucode).
 * So in order to never have B43_RX_MAC_DECERR, we should provide
 * a iv32 and phase1key that match. Because we drop packets in case of
 * B43_RX_MAC_DECERR, if we have a correct iv32 but a wrong phase1key, all
 * packets will be lost without higher layer knowing (ie no resync possible
 * until next wrap).
 *
 * NOTE : this should support 50 key like RCMTA because
 * (B43_SHM_SH_KEYIDXBLOCK - B43_SHM_SH_TKIPTSCTTAK)/14 = 50
 */
static void rx_tkip_phase1_write(struct b43_wldev *dev, u8 index, u32 iv32,
		u16 *phase1key)
{
	unsigned int i;
	u32 offset;
	u8 pairwise_keys_start = B43_NR_GROUP_KEYS * 2;

	if (!modparam_hwtkip || !dev->fw.layout.hw_tkip)
		return;

	if (dev->fw.layout.new_kidx_api)
		pairwise_keys_start = B43_NR_GROUP_KEYS;

	B43_WARN_ON(index < pairwise_keys_start);
	/* We have four default TX keys and possibly four default RX keys.
	 * Physical mac 0 is mapped to physical key 4 or 8, depending
	 * on the firmware version.
	 * So we must adjust the index here.
	 */
	index -= pairwise_keys_start;
	B43_WARN_ON(index >= B43_NR_PAIRWISE_KEYS);

	if (b43_debug(dev, B43_DBG_KEYS)) {
		b43dbg(dev->wl, "rx_tkip_phase1_write : idx 0x%x, iv32 0x%x\n",
				index, iv32);
	}
	/* Write the key to the  RX tkip shared mem */
	offset = B43_SHM_SH_TKIPTSCTTAK + index * (10 + 4);
	for (i = 0; i < 10; i += 2) {
		b43_shm_write16(dev, B43_SHM_SHARED, offset + i,
				phase1key ? phase1key[i / 2] : 0);
	}
	b43_shm_write16(dev, B43_SHM_SHARED, offset + i, iv32);
	b43_shm_write16(dev, B43_SHM_SHARED, offset + i + 2, iv32 >> 16);
}

static void b43_op_update_tkip_key(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif,
				   struct ieee80211_key_conf *keyconf,
				   struct ieee80211_sta *sta,
				   u32 iv32, u16 *phase1key)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;
	int index = keyconf->hw_key_idx;

	if (B43_WARN_ON(!modparam_hwtkip))
		return;

	/* This is only called from the RX path through mac80211, where
	 * our mutex is already locked. */
	B43_WARN_ON(!mutex_is_locked(&wl->mutex));
	dev = wl->current_dev;
	B43_WARN_ON(!dev || b43_status(dev) < B43_STAT_INITIALIZED);

	keymac_write(dev, index, NULL);	/* First zero out mac to avoid race */

	rx_tkip_phase1_write(dev, index, iv32, phase1key);
	/* only pairwise TKIP keys are supported right now */
	if (WARN_ON(!sta))
		return;
	keymac_write(dev, index, sta->addr);
}

static void do_key_write(struct b43_wldev *dev,
			 u8 index, u8 algorithm,
			 const u8 *key, size_t key_len, const u8 *mac_addr)
{
	u8 buf[B43_SEC_KEYSIZE] = { 0, };
	u8 pairwise_keys_start = B43_NR_GROUP_KEYS * 2;

	if (dev->fw.layout.new_kidx_api)
		pairwise_keys_start = B43_NR_GROUP_KEYS;

	B43_WARN_ON(index >= ARRAY_SIZE(dev->key));
	B43_WARN_ON(key_len > B43_SEC_KEYSIZE);

	/*
	 * First zero out mac, so that the old address does not match with the
	 * new key. A clear writes the zero address at the end anyway, and the
	 * stock driver writes such a row once.
	 */
	if (index >= pairwise_keys_start && mac_addr)
		keymac_write(dev, index, NULL);
	if (algorithm == B43_SEC_ALGO_TKIP) {
		/*
		 * We should provide an initial iv32, phase1key pair.
		 * We could start with iv32=0 and compute the corresponding
		 * phase1key, but this means calling ieee80211_get_tkip_key
		 * with a fake skb (or export other tkip function).
		 * Because we are lazy we hope iv32 won't start with
		 * 0xffffffff and let's b43_op_update_tkip_key provide a
		 * correct pair.
		 */
		rx_tkip_phase1_write(dev, index, 0xffffffff, (u16*)buf);
	} else if (index >= pairwise_keys_start) /* clear it */
		rx_tkip_phase1_write(dev, index, 0, NULL);
	if (key)
		memcpy(buf, key, key_len);
	key_write(dev, index, algorithm, buf);
	if (index >= pairwise_keys_start)
		keymac_write(dev, index, mac_addr);

	dev->key[index].algorithm = algorithm;
	/* A reused slot is a new aggregation context even at the same index. */
	b43_dma_ac_epoch_invalidate(dev);
}

static int b43_key_write(struct b43_wldev *dev,
			 int index, u8 algorithm,
			 const u8 *key, size_t key_len,
			 const u8 *mac_addr,
			 struct ieee80211_key_conf *keyconf)
{
	int i;
	int pairwise_keys_start;

	/* For ALG_TKIP the key is encoded as a 256-bit (32 byte) data block:
	 * 	- Temporal Encryption Key (128 bits)
	 * 	- Temporal Authenticator Tx MIC Key (64 bits)
	 * 	- Temporal Authenticator Rx MIC Key (64 bits)
	 *
	 * 	Hardware only store TEK
	 */
	if (algorithm == B43_SEC_ALGO_TKIP && key_len == 32)
		key_len = 16;
	if (key_len > B43_SEC_KEYSIZE)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(dev->key); i++) {
		/* Check that we don't already have this key. */
		B43_WARN_ON(dev->key[i].keyconf == keyconf);
	}
	if (index < 0) {
		/* Pairwise key. Get an empty slot for the key. */
		if (dev->fw.layout.new_kidx_api)
			pairwise_keys_start = B43_NR_GROUP_KEYS;
		else
			pairwise_keys_start = B43_NR_GROUP_KEYS * 2;
		for (i = pairwise_keys_start;
		     i < pairwise_keys_start + B43_NR_PAIRWISE_KEYS;
		     i++) {
			B43_WARN_ON(i >= ARRAY_SIZE(dev->key));
			if (!dev->key[i].keyconf) {
				/* found empty */
				index = i;
				break;
			}
		}
		if (index < 0) {
			b43warn(dev->wl, "Out of hardware key memory\n");
			return -ENOSPC;
		}
	} else
		B43_WARN_ON(index > 3);

	do_key_write(dev, index, algorithm, key, key_len, mac_addr);
	if ((index <= 3) && !dev->fw.layout.new_kidx_api) {
		/* Default RX key */
		B43_WARN_ON(mac_addr);
		do_key_write(dev, index + 4, algorithm, key, key_len, NULL);
	}
	keyconf->hw_key_idx = index;
	dev->key[index].keyconf = keyconf;
	if (mac_addr)
		ether_addr_copy(dev->key[index].addr, mac_addr);
	else
		eth_zero_addr(dev->key[index].addr);

	return 0;
}

static int b43_key_clear(struct b43_wldev *dev, int index)
{
	if (B43_WARN_ON((index < 0) || (index >= ARRAY_SIZE(dev->key))))
		return -EINVAL;
	do_key_write(dev, index, B43_SEC_ALGO_NONE,
		     NULL, B43_SEC_KEYSIZE, NULL);
	if ((index <= 3) && !dev->fw.layout.new_kidx_api) {
		do_key_write(dev, index + 4, B43_SEC_ALGO_NONE,
			     NULL, B43_SEC_KEYSIZE, NULL);
	}
	dev->key[index].keyconf = NULL;

	return 0;
}

static void b43_clear_keys(struct b43_wldev *dev)
{
	int i, count;

	if (dev->fw.layout.new_kidx_api)
		count = B43_NR_GROUP_KEYS + B43_NR_PAIRWISE_KEYS;
	else
		count = B43_NR_GROUP_KEYS * 2 + B43_NR_PAIRWISE_KEYS;
	for (i = 0; i < count; i++)
		b43_key_clear(dev, i);
}

/*
 * A core init clears the key memory (b43_security_init()) without telling
 * mac80211, so a controller restart would lose the keys it believes
 * installed. The restart copies the slots before the core goes down and
 * writes them back once it is up, in slot order, so that each pairwise key
 * lands in the slot it had. The key_conf pointers are mac80211's and stay
 * valid: a DISABLE_KEY clears its slot under the same mutex, before the copy
 * or after the restore.
 */
static struct b43_key *b43_keys_save(struct b43_wldev *dev)
{
	return kmemdup(dev->key, sizeof(dev->key), GFP_KERNEL);
}

static void b43_keys_restore(struct b43_wldev *dev, struct b43_key *saved)
{
	unsigned int i;

	if (!saved)
		return;
	for (i = 0; i < ARRAY_SIZE(dev->key); i++) {
		struct ieee80211_key_conf *k = saved[i].keyconf;
		bool pairwise;

		if (!k)
			continue;
		pairwise = k->flags & IEEE80211_KEY_FLAG_PAIRWISE;
		if (b43_key_write(dev, pairwise ? -1 : i, saved[i].algorithm,
				  k->key, k->keylen,
				  pairwise ? saved[i].addr : NULL, k))
			b43warn(dev->wl, "Key %u not restored\n", i);
	}
	kfree(saved);
}

static void b43_dump_keymemory(struct b43_wldev *dev)
{
	unsigned int i, index, count, offset, pairwise_keys_start;
	__le16 keybuf[B43_SEC_KEYSIZE / 2], tkipbuf[7];
	const char *mark;
	u8 mac[ETH_ALEN];
	u16 algo;
	u32 rcmta0;
	u16 rcmta1;
	u64 hf;
	struct b43_key *key;

	if (!b43_debug(dev, B43_DBG_KEYS))
		return;

	hf = b43_hf_read(dev);
	b43dbg(dev->wl, "Hardware key memory dump:  USEDEFKEYS=%u\n",
	       !!(hf & B43_HF_USEDEFKEYS));
	if (dev->fw.layout.new_kidx_api) {
		pairwise_keys_start = B43_NR_GROUP_KEYS;
		count = B43_NR_GROUP_KEYS + B43_NR_PAIRWISE_KEYS;
	} else {
		pairwise_keys_start = B43_NR_GROUP_KEYS * 2;
		count = B43_NR_GROUP_KEYS * 2 + B43_NR_PAIRWISE_KEYS;
	}
	for (index = 0; index < count; index++) {
		key = &dev->key[index];
		mark = key->keyconf ? "*" : " ";
		offset = dev->ktp + (index * B43_SEC_KEYSIZE);
		for (i = 0; i < ARRAY_SIZE(keybuf); i++)
			keybuf[i] = cpu_to_le16(b43_shm_read16(dev,
					B43_SHM_SHARED, offset + i * 2));
		algo = b43_shm_read16(dev, B43_SHM_SHARED,
				      dev->fw.layout.keyidxblock +
				      (index * 2));

		if (index < pairwise_keys_start) {
			wiphy_printk(KERN_DEBUG, dev->wl->hw->wiphy,
				     "Key slot %02u: %s%*phN   Algo: %04X/%02X   DEFAULT KEY\n",
				     index, mark, (int)sizeof(keybuf), keybuf, algo,
				     key->algorithm);
			continue;
		}

		rcmta0 = b43_shm_read32(dev, B43_SHM_RCMTA,
					((index - pairwise_keys_start) * 2) + 0);
		rcmta1 = b43_shm_read16(dev, B43_SHM_RCMTA,
					((index - pairwise_keys_start) * 2) + 1);
		put_unaligned_le32(rcmta0, &mac[0]);
		put_unaligned_le16(rcmta1, &mac[4]);

		if (key->algorithm != B43_SEC_ALGO_TKIP) {
			wiphy_printk(KERN_DEBUG, dev->wl->hw->wiphy,
				     "Key slot %02u: %s%*phN   Algo: %04X/%02X   MAC: %pM\n",
				     index, mark, (int)sizeof(keybuf), keybuf, algo,
				     key->algorithm, mac);
			continue;
		}

		offset = B43_SHM_SH_TKIPTSCTTAK + (index - 4) * (10 + 4);
		for (i = 0; i < ARRAY_SIZE(tkipbuf); i++)
			tkipbuf[i] = cpu_to_le16(b43_shm_read16(dev,
					B43_SHM_SHARED, offset + i * 2));
		wiphy_printk(KERN_DEBUG, dev->wl->hw->wiphy,
			     "Key slot %02u: %s%*phN   Algo: %04X/%02X   TKIP: %*phN   MAC: %pM\n",
			     index, mark, (int)sizeof(keybuf), keybuf, algo,
			     key->algorithm, (int)sizeof(tkipbuf), tkipbuf, mac);
	}
}

void b43_power_saving_ctl_bits(struct b43_wldev *dev, unsigned int ps_flags)
{
	u32 macctl, old;
	u16 ucstat;
	bool hwps;
	bool awake;

	B43_WARN_ON((ps_flags & B43_PS_ENABLED) &&
		    (ps_flags & B43_PS_DISABLED));
	B43_WARN_ON((ps_flags & B43_PS_AWAKE) && (ps_flags & B43_PS_ASLEEP));

	if (ps_flags & B43_PS_ENABLED) {
		hwps = true;
	} else if (ps_flags & B43_PS_DISABLED) {
		hwps = false;
	} else {
		hwps = dev->hwps;
	}
	if (ps_flags & B43_PS_AWAKE) {
		awake = true;
	} else if (ps_flags & B43_PS_ASLEEP) {
		awake = false;
	} else {
		/* The microcode sleeps between beacons unless held awake:
		 * until a beacon has checked the TBTT timer after power save
		 * started, and from a PS-Poll until its response.
		 */
		awake = !(dev->ps && hwps) || !dev->ps_tbtt || dev->ps_poll ||
			dev->mac_suspended;
	}

	/*
	 * As the HT-PHY's stock driver: on an AP that does not beacon yet
	 * it lets the ucode sleep whenever it enables the MAC (MACCONTROL
	 * 0x00160403, AWAKE clear, six times between `wl ssid` and `wl bss up`
	 * on the R6400 v1), and wakes it for the suspend after.
	 */
	if (dev->phy.type == B43_PHYTYPE_HT && !(ps_flags & B43_PS_AWAKE) &&
	    b43_is_mode(dev->wl, NL80211_IFTYPE_AP) &&
	    !(dev->wl->vif && dev->wl->vif->bss_conf.enable_beacon))
		awake = false;

	old = b43_read32(dev, B43_MMIO_MACCTL);
	macctl = old;
	if (hwps)
		macctl |= B43_MACCTL_HWPS;
	else
		macctl &= ~B43_MACCTL_HWPS;
	if (awake)
		macctl |= B43_MACCTL_AWAKE;
	else
		macctl &= ~B43_MACCTL_AWAKE;
	/* Already so: the microcode is in the state asked, nothing to wait for */
	if (macctl == old)
		return;
	b43_macctl_write(dev, macctl);
	/* Commit write */
	b43_read32(dev, B43_MMIO_MACCTL);
	/* Wait for the microcode to wake up. */
	if (awake && dev->dev->core_rev >= 5)
		read_poll_timeout_atomic(b43_shm_read16, ucstat,
					 ucstat != B43_SHM_SH_UCODESTAT_SLEEP,
					 10, 1000, false, dev, B43_SHM_SHARED,
					 B43_SHM_SH_UCODESTAT);
}

/* https://bcm-v4.sipsolutions.net/802.11/PHY/BmacCorePllReset */
void b43_wireless_core_phy_pll_reset(struct b43_wldev *dev)
{
	struct bcmn_drv_cc *bcmn_cc __maybe_unused;
	struct ssbn_chipcommon *ssbn_cc __maybe_unused;

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		bcmn_cc = &dev->dev->bdev->bus->drv_cc;

		bcmn_cc_write32(bcmn_cc, BCMN_CC_PMU_CHIPCTL_ADDR, 0);
		bcmn_cc_mask32(bcmn_cc, BCMN_CC_PMU_CHIPCTL_DATA, ~0x4);
		bcmn_cc_set32(bcmn_cc, BCMN_CC_PMU_CHIPCTL_DATA, 0x4);
		bcmn_cc_mask32(bcmn_cc, BCMN_CC_PMU_CHIPCTL_DATA, ~0x4);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		ssbn_cc = &dev->dev->sdev->bus->chipco;

		chipco_write32(ssbn_cc, SSBN_CHIPCO_CHIPCTL_ADDR, 0);
		chipco_mask32(ssbn_cc, SSBN_CHIPCO_CHIPCTL_DATA, ~0x4);
		chipco_set32(ssbn_cc, SSBN_CHIPCO_CHIPCTL_DATA, 0x4);
		chipco_mask32(ssbn_cc, SSBN_CHIPCO_CHIPCTL_DATA, ~0x4);
		break;
#endif
	}
}

/*
 * The BCM43142's request of the PHY PLL. wl makes it in psm_corectlsts where
 * brcms_b_core_phypll_ctl() makes the other chips' in clk_ctl_st: at the end
 * of every core reset, and it takes it back before it disables the core.
 * What it waits for in its two reads after the request is not known: every
 * read of the captures has bits 13-15 set.
 */
static void b43_bcm43142_phy_pll_ctl(struct b43_wldev *dev, bool on)
{
	if (on) {
		b43_maskset16(dev, B43_MMIO_PSM_CORECTLSTS, 0xffff,
			      B43_PSM_CORECTLSTS_PHY_PLL_REQ);
		b43_read16(dev, B43_MMIO_PSM_CORECTLSTS);
	} else {
		b43_maskset16(dev, B43_MMIO_PSM_CORECTLSTS,
			      ~B43_PSM_CORECTLSTS_PHY_PLL_REQ, 0);
	}
	b43_read16(dev, B43_MMIO_PSM_CORECTLSTS);
}

#ifdef CONFIG_B43_NEXT_BCMA
static void b43_bcma_phy_reset(struct b43_wldev *dev)
{
	u32 flags;

	/* Put PHY into reset */
	flags = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
	flags |= B43_BCMA_IOCTL_PHY_RESET;
	flags |= dev->phy.bw_clkbits ?: B43_BCMA_IOCTL_PHY_BW_20MHZ;

	/*
	 * The AC's stock driver, 6.30 and 7.14 alike, forces the clock while
	 * the PHY is in reset: 0x14f. b43_phy_take_out_of_reset() continues.
	 */
	if (b43_is_ac_core(dev))
		flags |= BCMN_IOCTL_FGC;
	bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, flags);
	udelay(2);

	b43_phy_take_out_of_reset(dev);
}

static void b43_bcma_wireless_core_reset(struct b43_wldev *dev, bool gmode)
{
	u32 req = B43_BCMA_CLKCTLST_80211_PLL_REQ |
		  B43_BCMA_CLKCTLST_PHY_PLL_REQ;
	u32 status = B43_BCMA_CLKCTLST_80211_PLL_ST |
		     B43_BCMA_CLKCTLST_PHY_PLL_ST;
	u32 flags;

	flags = B43_BCMA_IOCTL_PHY_CLKEN;
	if (gmode)
		flags |= B43_BCMA_IOCTL_GMODE;
	b43_device_enable(dev, flags);

	/*
	 * wl on the BCM43142 turns the MAC's side of the PHY clock on at every
	 * core reset, before MACCTL enables the IHR, so through the object
	 * window (IHR word n is MMIO 0x400 + 2n): bit 14 with it first, then
	 * the clock alone. What bit 14 is is not known.
	 */
	if (dev->dev->chip_id == BCMN_CHIP_ID_BCM43142) {
		u16 hdr = (B43_MMIO_PSM_PHY_HDR - 0x400) / 2;

		b43_shm_write16(dev, B43_SHM_HW, hdr,
				0x4000 | B43_PSM_HDR_MAC_PHY_CLOCK_EN);
		b43_shm_write16(dev, B43_SHM_HW, hdr, B43_PSM_HDR_MAC_PHY_CLOCK_EN);
	}

	if (b43_is_ac_core(dev)) {
		u16 tmp;

		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		tmp &= ~B43_BCMA_IOCTL_DAC;
		tmp |= 0x100;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);

		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		tmp &= ~B43_BCMA_IOCTL_PHY_CLKEN;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);

		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		tmp |= B43_BCMA_IOCTL_PHY_CLKEN;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
	}

	bcmn_core_set_clockmode(dev->dev->bdev, BCMN_CLKMODE_FAST);
	b43_bcma_phy_reset(dev);
	/*
	 * Neither stock driver requests the two PLLs on the AC, 6.30 and 7.14
	 * alike: both status bits are already up when it reads clk_ctl_st.
	 * Requesting them only when they are not keeps that sequence and does
	 * not leave the core without them on a board where they are down.
	 * On the BCM43142 wl requests neither there.
	 */
	if (dev->dev->chip_id == BCMN_CHIP_ID_BCM43142)
		b43_bcm43142_phy_pll_ctl(dev, true);
	else if (!b43_is_ac_core(dev) ||
		 (bcmn_read32(dev->dev->bdev, BCMN_CLKCTLST) & status) != status)
		bcmn_core_pll_ctl(dev->dev->bdev, req, status, true);
}
#endif

#ifdef CONFIG_B43_NEXT_SSB
static void b43_ssb_wireless_core_reset(struct b43_wldev *dev, bool gmode)
{
	u32 flags = 0;

	if (gmode)
		flags |= B43_TMSLOW_GMODE;
	flags |= B43_TMSLOW_PHYCLKEN;
	flags |= B43_TMSLOW_PHYRESET;
	if (dev->phy.type == B43_PHYTYPE_N)
		flags |= B43_TMSLOW_PHY_BANDWIDTH_20MHZ; /* Make 20 MHz def */
	b43_device_enable(dev, flags);
	fsleep(2000);		/* Wait for the PLL to turn on. */

	b43_phy_take_out_of_reset(dev);
}
#endif

void b43_wireless_core_reset(struct b43_wldev *dev, bool gmode)
{
	u32 macctl;

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		b43_bcma_wireless_core_reset(dev, gmode);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		b43_ssb_wireless_core_reset(dev, gmode);
		break;
#endif
	}

	/* Turn Analog ON, but only if we already know the PHY-type.
	 * This protects against very early setup where we don't know the
	 * PHY-type, yet. wireless_core_reset will be called once again later,
	 * when we know the PHY-type. */
	if (dev->phy.ops)
		dev->phy.ops->switch_analog(dev, 1);

	macctl = b43_read32(dev, B43_MMIO_MACCTL);
	macctl &= ~B43_MACCTL_GMODE;
	if (gmode)
		macctl |= B43_MACCTL_GMODE;
	macctl |= B43_MACCTL_IHR_ENABLED;
	/*
	 * The AC's stock driver keeps the ucode awake whenever the MAC is
	 * disabled, from the first reset on: 0x04000400 here. b43 forces it
	 * around a suspend; before the first b43_mac_enable() nothing did.
	 */
	if (b43_is_ac_core(dev))
		macctl |= B43_MACCTL_AWAKE;
	b43_macctl_write(dev, macctl);
}

#define B43_TXST_AC_INTERMEDIATE	0x00000004
#define B43_TXST_AC_PM_INDICATED	0x00000008
#define B43_TXST_AC_SUPP		0x000000f0
#define B43_TXST_AC_MPDUS		0x00007f00
#define B43_TXST_AC_ACKED		0x00008000

/*
 * One TX status of the AC microcode: two packages of four words, read as two
 * passes over XMITSTAT_0..3. Bit 0 of the first word says an entry is there,
 * and the second package has it set too, so the entry is read whole before
 * the next one is looked at. Returns false when the queue is empty.
 *
 * In the first package word 0 holds the frame ID in its high half and the
 * status bits in its low half, words 2 and 3 the transmit attempts at rate
 * blocks 0-1 and 2-3, in bits 7:0 and 23:16, as the hybrid 6.30.223 reports
 * them under 832. On a frame with FIX_RATE, one block, bits 23:16 read 1
 * once it is acknowledged, which is not an attempt: frame_count is block
 * 0's alone, and b43_fill_txstatus_report() takes the others only on a
 * frame with more blocks.
 *
 * A status covers bits 14:8 of word 0 MPDUs, posted in a row from the frame
 * ID on. Word 1 holds the sequence number of the first, and words 1 and 2
 * of the second package the block ack bitmap from it on, as the agcombo's
 * 7.14.43 reports its A-MPDUs (router-data/vd625-agcombo/
 * rxtx-1s-ht-ampdu.zip). Bits 15:8 and 31:24 of words 2 and 3 count
 * acknowledged MPDUs at each rate, but not always all of them: in 1 to 16 %
 * of the A-MPDUs, depending on the link, they fall short of what the bitmap
 * has acknowledged, at times to a few of its MPDUs. The acknowledged MPDUs
 * are counted from the bitmap instead (b43_txstatus_mpdu_acked()).
 */
static bool b43_txstatus_read_ac(struct b43_wldev *dev,
				 struct b43_txstatus *stat)
{
	static const u16 reg[] = {
		B43_MMIO_XMITSTAT_0, B43_MMIO_XMITSTAT_1,
		B43_MMIO_XMITSTAT_2, B43_MMIO_XMITSTAT_3,
	};
	u32 w[ARRAY_SIZE(reg)];
	int i;

	w[0] = b43_read32(dev, reg[0]);
	if (!(w[0] & 0x00000001))
		return false;
	for (i = 1; i < ARRAY_SIZE(reg); i++)
		w[i] = b43_read32(dev, reg[i]);

	memset(stat, 0, sizeof(*stat));
	for (i = 0; i < ARRAY_SIZE(reg); i++) {
		stat->raw[i] = w[i];
		stat->raw[i + 4] = b43_read32(dev, reg[i]);
	}
	stat->cookie = w[0] >> 16;
	stat->acked = !!(w[0] & B43_TXST_AC_ACKED);
	stat->intermediate = !!(w[0] & B43_TXST_AC_INTERMEDIATE);
	stat->pm_indicated = !!(w[0] & B43_TXST_AC_PM_INDICATED);
	stat->supp_reason = FIELD_GET(B43_TXST_AC_SUPP, w[0]);
	stat->frame_count = w[2] & 0xff;
	stat->rate_tries[0] = w[2] & 0xff;
	stat->rate_tries[1] = (w[2] >> 16) & 0xff;
	stat->rate_tries[2] = w[3] & 0xff;
	stat->rate_tries[3] = (w[3] >> 16) & 0xff;
	stat->mpdus = FIELD_GET(B43_TXST_AC_MPDUS, w[0]);
	stat->ba_ssn = w[1] & IEEE80211_MAX_SN;
	stat->ba_bitmap = stat->raw[5] | ((u64)stat->raw[6] << 32);
	return true;
}

/* An A-MPDU's block ack bitmap starts at its status's sequence number. */
static void b43_decode_txstatus(u32 v0, u32 v1, struct b43_txstatus *stat)
{
	u16 tmp;

	stat->cookie = (v0 >> 16);
	stat->seq = (v1 & 0x0000FFFF);
	stat->phy_stat = v1 >> 16;
	tmp = (v0 & 0x0000FFFF);
	stat->frame_count = ((tmp & 0xF000) >> 12);
	stat->rts_count = ((tmp & 0x0F00) >> 8);
	stat->supp_reason = ((tmp & 0x001C) >> 2);
	stat->pm_indicated = !!(tmp & 0x0080);
	stat->intermediate = !!(tmp & 0x0040);
	stat->for_ampdu = !!(tmp & 0x0020);
	stat->acked = !!(tmp & 0x0002);
	stat->ba_ssn = IEEE80211_SEQ_TO_SN(stat->seq);
	stat->ba_bitmap = 0;
}

void b43_txstatus_poll_ac(struct b43_wldev *dev)
{
	struct b43_txstatus stat = {};

	while (b43_txstatus_read_ac(dev, &stat))
		b43_handle_txstatus(dev, &stat);
}

void b43_txstatus_poll_fw4(struct b43_wldev *dev)
{
	u32 v0, v1;
	struct b43_txstatus stat = {};

	while (1) {
		v0 = b43_read32(dev, B43_MMIO_XMITSTAT_0);
		if (dev->ampdu_txstat_pending) {
			/* The Block Ack bitmap follows an acked A-MPDU status
			 * as a second package. */
			if (!(v0 & 0x00000001) &&
			    read_poll_timeout_atomic(b43_read32, v0,
						     v0 & 0x00000001, 1, 10,
						     true, dev,
						     B43_MMIO_XMITSTAT_0))
				break;
			v1 = b43_read32(dev, B43_MMIO_XMITSTAT_1);
			b43_decode_txstatus(dev->ampdu_txstat[0],
					    dev->ampdu_txstat[1], &stat);
			dev->ampdu_txstat_pending = false;
			if ((v0 & 0x0060) == 0x0020) {
				stat.ba_bitmap = stat.frame_count |
					((u64)((v0 >> 1) & 0xF) << 4) |
					((u64)(v0 >> 8) << 8) |
					((u64)v1 << 32);
				b43_handle_txstatus(dev, &stat);
				continue;
			}
			/* Not a bitmap package: complete without Block Ack and
			 * decode this word pair as a new status. */
			b43dbg(dev->wl,
			       "Missing A-MPDU Block Ack status 0x%08X\n", v0);
			b43_handle_txstatus(dev, &stat);
		} else {
			if (!(v0 & 0x00000001))
				break;
			v1 = b43_read32(dev, B43_MMIO_XMITSTAT_1);
		}

		b43_decode_txstatus(v0, v1, &stat);
		if (stat.for_ampdu && stat.acked) {
			/* Bitmap bits 0-3 replace the frame count. */
			dev->ampdu_txstat[0] = v0;
			dev->ampdu_txstat[1] = v1;
			dev->ampdu_txstat_pending = true;
			continue;
		}
		b43_handle_txstatus(dev, &stat);
	}
}

void b43_txstatus_drain_ac(struct b43_wldev *dev)
{
	struct b43_txstatus stat;

	while (b43_txstatus_read_ac(dev, &stat))
		;
}

void b43_txstatus_drain_fw4(struct b43_wldev *dev)
{
	u32 dummy;

	while (1) {
		dummy = b43_read32(dev, B43_MMIO_XMITSTAT_0);
		if (!(dummy & 0x00000001))
			break;
		dummy = b43_read32(dev, B43_MMIO_XMITSTAT_1);
	}
}

static void drain_txstatus_queue(struct b43_wldev *dev)
{
	dev->ampdu_txstat_pending = false;
	if (dev->dev->core_rev < 5)
		return;
	/* Read all entries from the microcode TXstatus FIFO
	 * and throw them away.
	 */
	dev->fw.layout.hdr->txstatus_drain(dev);
}

static u32 b43_jssi_read(struct b43_wldev *dev)
{
	u32 val = 0;

	val = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_JSSI1);
	val <<= 16;
	val |= b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_JSSI0);

	return val;
}

static void b43_jssi_write(struct b43_wldev *dev, u32 jssi)
{
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_JSSI0,
			(jssi & 0x0000FFFF));
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_JSSI1,
			(jssi & 0xFFFF0000) >> 16);
}

void b43_generate_noise_sample(struct b43_wldev *dev)
{
	int i;

	if (dev->phy.type == B43_PHYTYPE_N) {
		for (i = 0; i < 2; i++)
			b43_shm_write32(dev, B43_SHM_SHARED,
					B43_SHM_SH_NOISEPWR + 4 * i, 0);
	} else {
		b43_jssi_write(dev, 0x7F7F7F7F);
	}
	b43_write32(dev, B43_MMIO_MACCMD,
		    b43_read32(dev, B43_MMIO_MACCMD) | B43_MACCMD_BGNOISE);
}

static void b43_calculate_link_quality(struct b43_wldev *dev)
{
	/* Top half of Link Quality calculation. */

	if (dev->phy.type != B43_PHYTYPE_G && dev->phy.type != B43_PHYTYPE_N)
		return;
	if (dev->noisecalc.calculation_running)
		return;
	dev->noisecalc.calculation_running = true;
	dev->noisecalc.nr_samples = 0;

	b43_generate_noise_sample(dev);
}

/*
 * The noise sample of a PHY that requests and reads its own: the AC-PHY's,
 * at the same SHM 0x308, taken with the N-PHY's offset until a comparison
 * with wl says otherwise.
 */
void b43_noise_pwr_report(struct b43_wldev *dev, const u32 *pwr,
			  unsigned int cores)
{
	int noise;

	if (dev->wl->hw->conf.flags & IEEE80211_CONF_OFFCHANNEL)
		return;
	noise = b43_noise_pwr_dbm(pwr, cores, -103);
	if (noise)
		dev->stats.link_noise = noise;
}

static void handle_irq_noise(struct b43_wldev *dev)
{
	struct b43_phy_g *phy = dev->phy.g;
	u16 tmp;
	u8 noise[4];
	u8 i, j;
	s32 average;

	if (dev->phy.ops->noise_sample_done) {
		dev->phy.ops->noise_sample_done(dev);
		return;
	}

	/* Bottom half of Link Quality calculation. */

	if (dev->phy.type != B43_PHYTYPE_G)
		return;

	/* Possible race condition: It might be possible that the user
	 * changed to a different channel in the meantime since we
	 * started the calculation. We ignore that fact, since it's
	 * not really that much of a problem. The background noise is
	 * an estimation only anyway. Slightly wrong results will get damped
	 * by the averaging of the 8 sample rounds. Additionally the
	 * value is shortlived. So it will be replaced by the next noise
	 * calculation round soon. */

	B43_WARN_ON(!dev->noisecalc.calculation_running);
	*((__le32 *)noise) = cpu_to_le32(b43_jssi_read(dev));
	if (noise[0] == 0x7F || noise[1] == 0x7F ||
	    noise[2] == 0x7F || noise[3] == 0x7F)
		goto generate_new;

	/* Get the noise samples. */
	B43_WARN_ON(dev->noisecalc.nr_samples >= 8);
	i = dev->noisecalc.nr_samples;
	noise[0] = clamp_val(noise[0], 0, ARRAY_SIZE(phy->nrssi_lt) - 1);
	noise[1] = clamp_val(noise[1], 0, ARRAY_SIZE(phy->nrssi_lt) - 1);
	noise[2] = clamp_val(noise[2], 0, ARRAY_SIZE(phy->nrssi_lt) - 1);
	noise[3] = clamp_val(noise[3], 0, ARRAY_SIZE(phy->nrssi_lt) - 1);
	dev->noisecalc.samples[i][0] = phy->nrssi_lt[noise[0]];
	dev->noisecalc.samples[i][1] = phy->nrssi_lt[noise[1]];
	dev->noisecalc.samples[i][2] = phy->nrssi_lt[noise[2]];
	dev->noisecalc.samples[i][3] = phy->nrssi_lt[noise[3]];
	dev->noisecalc.nr_samples++;
	if (dev->noisecalc.nr_samples == 8) {
		/* Calculate the Link Quality by the noise samples. */
		average = 0;
		for (i = 0; i < 8; i++) {
			for (j = 0; j < 4; j++)
				average += dev->noisecalc.samples[i][j];
		}
		average /= (8 * 4);
		average *= 125;
		average += 64;
		average /= 128;
		tmp = b43_shm_read16(dev, B43_SHM_SHARED, 0x40C);
		tmp = (tmp / 128) & 0x1F;
		if (tmp >= 8)
			average += 2;
		else
			average -= 25;
		if (tmp == 8)
			average -= 72;
		else
			average -= 48;

		dev->stats.link_noise = average;
		dev->noisecalc.calculation_running = false;
		return;
	}
generate_new:
	b43_generate_noise_sample(dev);
}

static void handle_irq_tbtt_indication(struct b43_wldev *dev)
{
	if (b43_beacon_tbtt(dev)) {
		/* An AP: the further APs' beacons are queued. */
	} else if (dev->phy.nphy_ht &&
		   b43_is_mode(dev->wl, NL80211_IFTYPE_STATION)) {
		/* Stations only start the TBTT timer for power save. */
		dev->irq_mask &= ~B43_IRQ_TBTT_INDI;
	} else {
		if (1 /*FIXME: the last PSpoll frame was sent successfully */ )
			b43_power_saving_ctl_bits(dev, 0);
	}
	if (b43_is_mode(dev->wl, NL80211_IFTYPE_ADHOC))
		dev->dfq_valid = true;
}

static void handle_irq_atim_end(struct b43_wldev *dev)
{
	if (dev->dfq_valid) {
		b43_write32(dev, B43_MMIO_MACCMD,
			    b43_read32(dev, B43_MMIO_MACCMD)
			    | B43_MACCMD_DFQ_VALID);
		dev->dfq_valid = false;
	}
}

/* Entries read from the power management queue before the handler gives up. */
#define B43_PMQ_DRAIN_MAX	256

/*
 * Pop the power management queue: the head entry's word (bit 3 while there
 * is one), then its station address, which moves the read pointer on, then
 * a 16-bit delete of the entries before the read pointer.
 */
static void handle_irq_pmq(struct b43_wldev *dev)
{
	unsigned int i;
	u32 tmp;

	for (i = 0; i < B43_PMQ_DRAIN_MAX; i++) {
		tmp = b43_read32(dev, B43_MMIO_PS_STATUS);
		if (!(tmp & B43_PMQ_NOT_EMPTY))
			return;
		b43_read32(dev, B43_MMIO_PMQ_ADDR_LO);
		b43_read32(dev, B43_MMIO_PMQ_ADDR_HI);
		/* 16bit write is odd, but correct. */
		b43_write16(dev, B43_MMIO_PS_STATUS, B43_PMQ_DEL_MULT);
	}
	b43warn(dev->wl, "Power management queue not drained: 0x%08x\n", tmp);
}

/* Check if the use of the antenna that ieee80211 told us to
 * use is possible. This will fall back to DEFAULT.
 * "antenna_nr" is the antenna identifier we got from ieee80211. */
u8 b43_ieee80211_antenna_sanitize(struct b43_wldev *dev,
				  u8 antenna_nr)
{
	u8 antenna_mask;

	if (antenna_nr == 0) {
		/* Zero means "use default antenna". That's always OK. */
		return 0;
	}

	/* Get the mask of available antennas. */
	if (dev->phy.gmode)
		antenna_mask = dev->dev->bus_sprom->ant_available_bg;
	else
		antenna_mask = dev->dev->bus_sprom->ant_available_a;

	if (!(antenna_mask & BIT(antenna_nr - 1))) {
		/* This antenna is not available. Fall back to default. */
		return 0;
	}

	return antenna_nr;
}

/* Convert a b43 antenna number value to the PHY TX control value. */
u16 b43_antenna_to_phyctl(struct b43_wldev *dev, int antenna)
{
	/*
	 * The mask of TX cores: 0x01c0 in wl's ACK/CTS, probe response and
	 * beacon words on the R6400 v1's three.
	 */
	if (b43_phyctl_coremask(dev))
		return FIELD_PREP(B43_TXH_PHY_ANT, dev->txchain);

	switch (antenna) {
	case B43_ANTENNA0:
		return B43_TXH_PHY_ANT0;
	case B43_ANTENNA1:
		return B43_TXH_PHY_ANT1;
	case B43_ANTENNA2:
		return B43_TXH_PHY_ANT2;
	case B43_ANTENNA3:
		return B43_TXH_PHY_ANT3;
	case B43_ANTENNA_AUTO0:
	case B43_ANTENNA_AUTO1:
		/* brcmsmac's _brcms_c_stf_phy_txant_upd(), as wl writes it */
		if (dev->phy.type == B43_PHYTYPE_LCN)
			return B43_TXH_PHY_ANT_LCN_LAST;
		return B43_TXH_PHY_ANT01AUTO;
	}
	B43_WARN_ON(1);
	return 0;
}

/* The TBTT after the current TSF: where the 64-bit TSF is a multiple of the
 * beacon interval.
 */
static u32 b43_sta_next_tbtt(struct b43_wldev *dev, u16 beacon_int)
{
	u32 interval = ieee80211_tu_to_usec(beacon_int);
	u32 rem;
	u64 tsf;

	b43_tsf_read(dev, &tsf);
	div_u64_rem(tsf, interval, &rem);
	return tsf + interval - rem;
}

/* In power save the microcode wakes up for beacons at the TBTT timer. Its
 * start is compared with the low 32 bits of the TSF and advances by the
 * interval, so start it at the next TBTT.
 */
static void b43_set_sta_tbtt(struct b43_wldev *dev, u16 beacon_int)
{
	b43_time_lock(dev);
	b43_write32(dev, B43_MMIO_TSF_CFP_REP, beacon_int << 16);
	b43_write32(dev, B43_MMIO_TSF_CFP_START,
		    b43_sta_next_tbtt(dev, beacon_int));
	b43_time_unlock(dev);
}

static void b43_handle_firmware_panic(struct b43_wldev *dev)
{
	u16 reason;

	/* Read the register that contains the reason code for the panic. */
	reason = b43_shm_read16(dev, B43_SHM_SCRATCH, B43_FWPANIC_REASON_REG);
	b43err_restart(dev->wl, "Whoopsy, firmware panic! Reason: %u\n",
		       reason);

	switch (reason) {
	default:
		b43err_restart(dev->wl, "The panic reason is unknown.\n");
		fallthrough;
	case B43_FWPANIC_DIE:
		/* Do not restart the controller or firmware.
		 * The device is nonfunctional from now on.
		 * Restarting would result in this panic to trigger again,
		 * so we avoid that recursion. */
		break;
	case B43_FWPANIC_RESTART:
		b43_controller_restart(dev, "Microcode panic");
		break;
	}
}

static void handle_irq_ucode_debug(struct b43_wldev *dev)
{
	unsigned int i, j;
	u16 r[8];
	u16 reason, marker_id, marker_line;
	__le16 *buf;

	/* The proprietary firmware doesn't have this IRQ. */
	if (!dev->fw.opensource)
		return;

	/* Read the register that contains the reason code for this IRQ. */
	reason = b43_shm_read16(dev, B43_SHM_SCRATCH, B43_DEBUGIRQ_REASON_REG);

	switch (reason) {
	case B43_DEBUGIRQ_PANIC:
		b43_handle_firmware_panic(dev);
		break;
	case B43_DEBUGIRQ_DUMP_SHM:
		if (!B43_DEBUG)
			break; /* Only with driver debugging enabled. */
		buf = kmalloc(4096, GFP_ATOMIC);
		if (!buf) {
			b43dbg(dev->wl, "SHM-dump: Failed to allocate memory\n");
			goto out;
		}
		for (i = 0; i < 4096; i += 2) {
			u16 tmp = b43_shm_read16(dev, B43_SHM_SHARED, i);
			buf[i / 2] = cpu_to_le16(tmp);
		}
		b43info(dev->wl, "Shared memory dump:\n");
		print_hex_dump(KERN_INFO, "", DUMP_PREFIX_OFFSET,
			       16, 2, buf, 4096, 1);
		kfree(buf);
		break;
	case B43_DEBUGIRQ_DUMP_REGS:
		if (!B43_DEBUG)
			break; /* Only with driver debugging enabled. */
		b43info(dev->wl, "Microcode register dump:\n");
		for (i = 0; i < 64; i += ARRAY_SIZE(r)) {
			for (j = 0; j < ARRAY_SIZE(r); j++)
				r[j] = b43_shm_read16(dev, B43_SHM_SCRATCH,
						      i + j);
			wiphy_info(dev->wl->hw->wiphy,
				   "r%02u: %04X %04X %04X %04X %04X %04X %04X %04X\n",
				   i, r[0], r[1], r[2], r[3], r[4], r[5], r[6],
				   r[7]);
		}
		break;
	case B43_DEBUGIRQ_MARKER:
		if (!B43_DEBUG)
			break; /* Only with driver debugging enabled. */
		marker_id = b43_shm_read16(dev, B43_SHM_SCRATCH,
					   B43_MARKER_ID_REG);
		marker_line = b43_shm_read16(dev, B43_SHM_SCRATCH,
					     B43_MARKER_LINE_REG);
		b43info(dev->wl, "The firmware just executed the MARKER(%u) "
			"at line number %u\n",
			marker_id, marker_line);
		break;
	default:
		b43dbg(dev->wl, "Debug-IRQ triggered for unknown reason: %u\n",
		       reason);
	}
out:
	/* Acknowledge the debug-IRQ, so the firmware can continue. */
	b43_shm_write16(dev, B43_SHM_SCRATCH,
			B43_DEBUGIRQ_REASON_REG, B43_DEBUGIRQ_ACK);
}

/*
 * Not rate-limited: a dump is one line per rate, and net_ratelimit() would
 * cut it short. Its callers limit it instead.
 */
static __printf(2, 3) void b43_ac_state_print(struct b43_wl *wl,
					      const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (b43_modparam_verbose < B43_VERBOSITY_INFO)
		return;

	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	printk(KERN_INFO "b43-%s: %pV", wiphy_name(wl->hw->wiphy), &vaf);
	va_end(args);
}

#define B43_AC_TXERR_DUMP_INTERVAL	secs_to_jiffies(60)
/* Words of a rate block: the direct maps point ten words apart. */
#define B43_AC_RT_BLOCK_WORDS		10

/* A rate's slot in the direct and basic maps, which are picked by its class. */
static u16 b43_rate_map_slot(u16 hw_value, u16 *direct, u16 *basic)
{
	if (b43_is_cck_rate(hw_value)) {
		*direct = B43_SHM_SH_CCKDIRECT;
		*basic = B43_SHM_SH_CCKBASIC;
		return b43_plcp_get_ratecode_cck(hw_value) & 0xF;
	}
	*direct = B43_SHM_SH_OFDMDIRECT;
	*basic = B43_SHM_SH_OFDMBASIC;
	return b43_plcp_get_ratecode_ofdm(hw_value) & 0xF;
}

/* The byte offset of the rate block the direct map points a rate at. */
u16 b43_rate_block(struct b43_wldev *dev, u16 hw_value)
{
	u16 direct, basic, slot;

	slot = b43_rate_map_slot(hw_value, &direct, &basic);
	return 2 * b43_shm_read16(dev, B43_SHM_SHARED, direct + 2 * slot);
}

/*
 * What the AC microcode builds its own frames from: the beacon's PHY control
 * words, the TX core table, the probe-response cells and, for each rate of
 * the band, its direct and basic map entries and the rate block the direct
 * map points to.
 */
static void b43_ac_dump_tx_state(struct b43_wldev *dev, const char *why)
{
	struct b43_wl *wl = dev->wl;
	const struct ieee80211_supported_band *sband =
		wl->hw->wiphy->bands[b43_current_band(wl)];
	u16 phyctl[3], cores[5], blk[B43_AC_RT_BLOCK_WORDS];
	unsigned int i, j;

	b43_ac_state_print(wl, "%s: width %d, tuned %d, MACCTL 0x%08x, "
			   "HOSTF5 0x%04x, PRMAXTIME %u, PRTLEN %u, "
			   "PRSSIDLEN 0x%04x\n",
			   why, wl->hw->conf.chandef.width,
			   dev->tuned_chandef.width,
			   b43_read32(dev, B43_MMIO_MACCTL),
			   b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_HOSTF5),
			   b43_shm_read16(dev, B43_SHM_SHARED,
					  B43_SHM_SH_PRMAXTIME),
			   b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_PRTLEN),
			   b43_shm_read16(dev, B43_SHM_SHARED,
					  B43_SHM_SH_PRSSIDLEN));

	for (j = 0; j < ARRAY_SIZE(phyctl); j++)
		phyctl[j] = b43_shm_read16(dev, B43_SHM_SHARED,
					   B43_SHM_SH_BEACPHYCTL_AC + 2 * j);
	for (j = 0; j < ARRAY_SIZE(cores); j++)
		cores[j] = b43_shm_read16(dev, B43_SHM_SHARED,
					  B43_SHM_SH_TXCORE_AC + 2 * j);
	b43_ac_state_print(wl, "%s: beacon phyctl %04x %04x %04x, "
			   "TX cores %04x %04x %04x %04x %04x\n",
			   why, phyctl[0], phyctl[1], phyctl[2],
			   cores[0], cores[1], cores[2], cores[3], cores[4]);

	for (i = 0; i < sband->n_bitrates; i++) {
		const struct ieee80211_rate *rate = &sband->bitrates[i];
		u16 direct, basic, slot, ptr;

		slot = b43_rate_map_slot(rate->hw_value, &direct, &basic);
		ptr = b43_shm_read16(dev, B43_SHM_SHARED, direct + 2 * slot);
		for (j = 0; j < ARRAY_SIZE(blk); j++)
			blk[j] = ptr ? b43_shm_read16(dev, B43_SHM_SHARED,
						      2 * ptr + 2 * j) : 0;
		b43_ac_state_print(wl, "%s: %u.%u Mb/s direct 0x%04x basic "
				   "0x%04x, block %04x %04x %04x %04x %04x "
				   "%04x %04x %04x %04x %04x\n",
				   why, rate->bitrate / 10, rate->bitrate % 10,
				   ptr,
				   b43_shm_read16(dev, B43_SHM_SHARED,
						  basic + 2 * slot),
				   blk[0], blk[1], blk[2], blk[3], blk[4],
				   blk[5], blk[6], blk[7], blk[8], blk[9]);
	}
}

static void b43_ac_report_phy_txerr(struct b43_wldev *dev)
{
	u16 base = dev->fw.layout.shm ? dev->fw.layout.shm->txerr : 0;
	u16 ctl[3], plcp[7];
	unsigned int i;

	if (!base) {
		if (__ratelimit(&dev->txerr_dump_rs))
			b43warn(dev->wl, "PHY transmission error; no TX fault copy "
				"known for firmware %u\n", dev->fw.rev);
		return;
	}
	if (!b43_shm_read16(dev, B43_SHM_SHARED, base)) {
		if (__ratelimit(&dev->txerr_dump_rs))
			b43warn(dev->wl, "PHY transmission error; the ucode saved "
				"no TX fault\n");
		return;
	}
	for (i = 0; i < ARRAY_SIZE(ctl); i++)
		ctl[i] = b43_shm_read16(dev, B43_SHM_SHARED,
					base + B43_TXERR_PHYCTL + 2 * i);
	for (i = 0; i < ARRAY_SIZE(plcp); i++)
		plcp[i] = b43_shm_read16(dev, B43_SHM_SHARED,
					 base + B43_TXERR_PLCP + 2 * i);
	if (__ratelimit(&dev->txerr_dump_rs)) {
		b43warn(dev->wl, "PHY transmission error; first TX fault saved by the "
			"ucode: reg 0x%04x, frame 0x%04x, "
			"phyctl %04x %04x %04x, plcp %04x %04x %04x %04x %04x %04x %04x\n",
			b43_shm_read16(dev, B43_SHM_SHARED, base + B43_TXERR_STATUS),
			b43_shm_read16(dev, B43_SHM_SHARED, base + B43_TXERR_FRAME),
			ctl[0], ctl[1], ctl[2], plcp[0], plcp[1], plcp[2], plcp[3],
			plcp[4], plcp[5], plcp[6]);
		b43_ac_dump_tx_state(dev, "TX fault");
	}
	b43_shm_write16(dev, B43_SHM_SHARED, base, 0);
}

static void b43_do_interrupt_thread(struct b43_wldev *dev)
{
	u32 reason;
	u32 dma_reason[ARRAY_SIZE(dev->dma_reason)];
	u32 merged_dma_reason = 0;
	int i;

	if (unlikely(b43_status(dev) != B43_STAT_STARTED))
		return;

	reason = dev->irq_reason;
	for (i = 0; i < ARRAY_SIZE(dma_reason); i++) {
		dma_reason[i] = dev->dma_reason[i];
		merged_dma_reason |= dma_reason[i];
	}

	if (unlikely(reason & B43_IRQ_MAC_TXERR))
		b43err(dev->wl, "MAC transmission error\n");

	/*
	 * The AC runs with PHY_TXERR unmasked, as the stock driver does, and
	 * like brcmsmac does not restart on it; the other PHYs mask it outside
	 * debug, where this handler counts towards a restart.
	 */
	if (unlikely(reason & B43_IRQ_PHY_TXERR) &&
	    dev->phy.type == B43_PHYTYPE_AC)
		b43_ac_report_phy_txerr(dev);
	if (unlikely(reason & B43_IRQ_PHY_TXERR) &&
	    dev->phy.type != B43_PHYTYPE_AC) {
		b43err(dev->wl, "PHY transmission error\n");
		rmb();
		if (unlikely(atomic_dec_and_test(&dev->phy.txerr_cnt))) {
			atomic_set(&dev->phy.txerr_cnt,
				   B43_PHY_TX_BADNESS_LIMIT);
			b43err_restart(dev->wl, "Too many PHY TX errors, "
					"restarting the controller\n");
			b43_controller_restart(dev, "PHY TX errors");
		}
	}

	if (unlikely(merged_dma_reason & (B43_DMAIRQ_FATALMASK))) {
		b43err_restart(dev->wl,
			"Fatal DMA error: 0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X\n",
			dma_reason[0], dma_reason[1],
			dma_reason[2], dma_reason[3],
			dma_reason[4], dma_reason[5]);
		b43err_restart(dev->wl, "This device does not support DMA "
			       "on your system. It will now be switched to PIO.\n");
		/* Fall back to PIO transfers if we get fatal DMA errors! */
		dev->use_pio = true;
		b43_controller_restart(dev, "DMA error");
		return;
	}

	if (unlikely(reason & B43_IRQ_UCODE_DEBUG))
		handle_irq_ucode_debug(dev);
	if (dev->phy.type == B43_PHYTYPE_AC || dev->phy.nphy_ht) {
		/* As brcmsmac: the PSM watchdog resets, the timer is stopped. */
		if (unlikely(reason & B43_IRQ_TIMER0)) {
			b43err_restart(dev->wl,
				       "PSM microcode watchdog fired\n");
			b43_controller_restart(dev, "PSM watchdog");
			return;
		}
		if (reason & B43_IRQ_TIMEOUT)
			b43_write32(dev, B43_MMIO_GPTIMER, 0);
	}
	if (reason & B43_IRQ_TBTT_INDI)
		handle_irq_tbtt_indication(dev);
	if (reason & B43_IRQ_ATIM_END)
		handle_irq_atim_end(dev);
	if (reason & B43_IRQ_BEACON)
		b43_beacon_irq(dev);
	if (reason & B43_IRQ_PMQ)
		handle_irq_pmq(dev);
	if (reason & B43_IRQ_TXFIFO_FLUSH_OK) {
		;/* TODO */
	}
	if (reason & B43_IRQ_NOISESAMPLE_OK)
		handle_irq_noise(dev);

	/*
	 * Check the DMA reason registers for received data. An underrun is a
	 * full ring, and reading it gives the buffers back.
	 */
	if (dma_reason[0] & B43_DMAIRQ_RDESC_UFLOW) {
		b43warn(dev->wl, "RX descriptor underrun\n");
		/* Frames were lost: an A-MPDU's HT-SIG may not apply. */
		dev->rx_ht_valid = false;
	}
	if (dma_reason[0] & (B43_DMAIRQ_RX_DONE | B43_DMAIRQ_RDESC_UFLOW)) {
		if (b43_using_pio_transfers(dev))
			b43_pio_rx(dev->pio.rx_queue);
		else
			b43_dma_rx(dev->dma.rx_ring);
	}
	B43_WARN_ON(dma_reason[1] & B43_DMAIRQ_RX_DONE);
	B43_WARN_ON(dma_reason[2] & B43_DMAIRQ_RX_DONE);
	B43_WARN_ON(dma_reason[3] & B43_DMAIRQ_RX_DONE);
	B43_WARN_ON(dma_reason[4] & B43_DMAIRQ_RX_DONE);
	B43_WARN_ON(dma_reason[5] & B43_DMAIRQ_RX_DONE);

	if (reason & B43_IRQ_TX_OK)
		dev->fw.layout.hdr->txstatus_poll(dev);

	/* Re-enable interrupts on the device by restoring the current interrupt mask. */
	b43_write32(dev, B43_MMIO_GEN_IRQ_MASK, dev->irq_mask);

#if B43_DEBUG
	if (b43_debug(dev, B43_DBG_VERBOSESTATS)) {
		dev->irq_count++;
		for (i = 0; i < ARRAY_SIZE(dev->irq_bit_count); i++) {
			if (reason & BIT(i))
				dev->irq_bit_count[i]++;
		}
	}
#endif
}

/* Interrupt thread handler. Handles device interrupts in thread context. */
/*
 * Hand the frames b43_rx() queued to mac80211. This runs after the
 * interrupt thread has dropped wl->mutex: mac80211 passes each frame on
 * through the bridge or the IP stack from here, and with the mutex held
 * that kept b43_tx_work() (and with it every TCP ACK of a download from a
 * station) spinning on the mutex for as long as the receive path ran. The
 * interrupt thread is the only caller, so the RX calls stay serialized as
 * mac80211 requires.
 */
static void b43_rx_deliver(struct b43_wl *wl)
{
	struct sk_buff *skb;
	LIST_HEAD(list);

	if (skb_queue_empty(&wl->rx_queue) &&
	    skb_queue_empty(&wl->txstatus_queue))
		return;

	local_bh_disable();
	/*
	 * The TX status too: mac80211 enables bottom halves on the way, and
	 * the softirqs that then run (the Ethernet NAPI poll, the bridge, the
	 * next frames for b43) would otherwise run under wl->mutex as well.
	 */
	while ((skb = skb_dequeue(&wl->txstatus_queue)))
		ieee80211_tx_status_skb(wl->hw, skb);
	rcu_read_lock();
	while ((skb = skb_dequeue(&wl->rx_queue)))
		ieee80211_rx_list(wl->hw, NULL, skb, &list);
	rcu_read_unlock();
	netif_receive_skb_list(&list);
	local_bh_enable();
}

static irqreturn_t b43_interrupt_thread_handler(int irq, void *dev_id)
{
	struct b43_wldev *dev = dev_id;

	scoped_guard(mutex, &dev->wl->mutex)
		b43_do_interrupt_thread(dev);
	b43_rx_deliver(dev->wl);

	return IRQ_HANDLED;
}

static irqreturn_t b43_do_interrupt(struct b43_wldev *dev)
{
	u32 reason;

	/* This code runs under wl->hardirq_lock, but _only_ on non-SDIO busses.
	 * On SDIO, this runs under wl->mutex. */

	reason = b43_read32(dev, B43_MMIO_GEN_IRQ_REASON);
	if (reason == 0xffffffff)	/* shared IRQ */
		return IRQ_NONE;
	reason &= dev->irq_mask;
	if (!reason)
		return IRQ_NONE;

	dev->dma_reason[0] = b43_read32(dev, B43_MMIO_DMA0_REASON)
	    & 0x0001FC00;
	dev->dma_reason[1] = b43_read32(dev, B43_MMIO_DMA1_REASON)
	    & 0x0000DC00;
	dev->dma_reason[2] = b43_read32(dev, B43_MMIO_DMA2_REASON)
	    & 0x0000DC00;
	dev->dma_reason[3] = b43_read32(dev, B43_MMIO_DMA3_REASON)
	    & 0x0001DC00;
	dev->dma_reason[4] = b43_read32(dev, B43_MMIO_DMA4_REASON)
	    & 0x0000DC00;
/* Unused ring
	dev->dma_reason[5] = b43_read32(dev, B43_MMIO_DMA5_REASON)
	    & 0x0000DC00;
*/

	/* ACK the interrupt. */
	b43_write32(dev, B43_MMIO_GEN_IRQ_REASON, reason);
	b43_write32(dev, B43_MMIO_DMA0_REASON, dev->dma_reason[0]);
	b43_write32(dev, B43_MMIO_DMA1_REASON, dev->dma_reason[1]);
	b43_write32(dev, B43_MMIO_DMA2_REASON, dev->dma_reason[2]);
	b43_write32(dev, B43_MMIO_DMA3_REASON, dev->dma_reason[3]);
	b43_write32(dev, B43_MMIO_DMA4_REASON, dev->dma_reason[4]);
/* Unused ring
	b43_write32(dev, B43_MMIO_DMA5_REASON, dev->dma_reason[5]);
*/

	/* Disable IRQs on the device. The IRQ thread handler will re-enable them. */
	b43_write32(dev, B43_MMIO_GEN_IRQ_MASK, 0);
	/* Save the reason bitmasks for the IRQ thread handler. */
	dev->irq_reason = reason;

	return IRQ_WAKE_THREAD;
}

/* Interrupt handler top-half. This runs with interrupts disabled. */
static irqreturn_t b43_interrupt_handler(int irq, void *dev_id)
{
	struct b43_wldev *dev = dev_id;

	if (unlikely(b43_status(dev) < B43_STAT_STARTED))
		return IRQ_NONE;

	guard(spinlock)(&dev->wl->hardirq_lock);
	return b43_do_interrupt(dev);
}

/* SDIO interrupt handler. This runs in process context. */
static void b43_sdio_interrupt_handler(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;
	irqreturn_t ret;

	scoped_guard(mutex, &wl->mutex) {
		ret = b43_do_interrupt(dev);
		if (ret == IRQ_WAKE_THREAD)
			b43_do_interrupt_thread(dev);
	}
	b43_rx_deliver(wl);
}

static int b43_one_core_attach(struct b43_bus_dev *dev, struct b43_wl *wl);
static void b43_one_core_detach(struct b43_bus_dev *dev);
static int b43_rng_init(struct b43_wl *wl);

static void b43_request_firmware(struct work_struct *work)
{
	struct b43_wl *wl = container_of(work,
			    struct b43_wl, firmware_load);
	struct b43_wldev *dev = wl->current_dev;
	int err;

	err = b43_load_firmware(dev);
	if (err)
		return;

	/* mac80211 needs four queues for HT */
	wl->hw->queues = B43_QOS_QUEUE_NUM;
	if (!modparam_qos || dev->fw.opensource)
		wl->hw->queues = 1;

	b43_leds_create_triggers(dev);
	err = ieee80211_register_hw(wl->hw);
	if (err)
		return;
	wl->hw_registered = true;
	b43_leds_register(wl->current_dev);

	/* Register HW RNG driver */
	b43_rng_init(wl);
}

/* Initialize the GPIOs
 * https://bcm-specs.sipsolutions.net/GPIO
 */

#ifdef CONFIG_B43_NEXT_SSB
static struct ssbn_device *b43_ssb_gpio_dev(struct b43_wldev *dev)
{
	struct ssbn_bus *bus = dev->dev->sdev->bus;

#ifdef CONFIG_SSBN_DRIVER_PCICORE
	return (bus->chipco.dev ? bus->chipco.dev : bus->pcicore.dev);
#else
	return bus->chipco.dev;
#endif
}
#endif

#ifdef CONFIG_B43_NEXT_BCMA
/*
 * The GPIO setup of the AC cores' stock driver, wl 6.30 and 7.14 alike: the
 * MAC gets no pin, and the ChipCommon drives the LED pins, under the LED
 * timer, written dark before their outputs are enabled. b43_led_turn_on()
 * drives them there on these cores.
 *
 * b43 puts the pins under the timer only when the board gives a duty cycle
 * (leddc). Without one the bus programs its default into the timer, 10 % on
 * and 90 % off, and the LEDs would run at that duty cycle.
 */
static void b43_gpio_init_ac(struct b43_wldev *dev)
{
	const struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	struct bcmn_drv_cc *cc = &dev->dev->bdev->bus->drv_cc;
	u32 leds = b43_leds_gpio_mask(dev->wl);
	u32 gated = 0;

	if (sprom->leddc_on_time && sprom->leddc_off_time)
		gated = leds;

	b43_macctl_maskset(dev, ~B43_MACCTL_GPOUTSMSK, 0);
	b43_write16(dev, B43_MMIO_GPIO_MASK, 0);

	bcmn_chipco_gpio_control(cc, leds, 0);
	bcmn_cc_maskset32(cc, BCMN_CC_GPIOTOUTM, ~leds, gated);
	bcmn_chipco_gpio_out(cc, leds, b43_leds_gpio_activelow(dev->wl));
	bcmn_chipco_gpio_outen(cc, leds, leds);
}
#endif

/* A BCM4313 BT board from rev 0x1250, brcmsmac's p250 */
static bool b43_4313_p250(struct b43_wldev *dev)
{
	return dev->dev->bus_sprom->boardflags_hi & B43_BFH_FEM_BT &&
	       dev->dev->board_rev >= 0x1250;
}

static bool b43_4313_epa(struct b43_wldev *dev)
{
	return dev->dev->chip_id == 0x4313 &&
	       dev->dev->bus_sprom->boardflags_lo & B43_BFL_FEM;
}

/*
 * wl's on a BCM4313, as brcmsmac's with BFL_FEM: MHF4_EXTPA_ENABLE with a
 * FEM but on the p250 boards, MHF5_4313_GPIOCTRL on the other BT boards,
 * those without a FEM (the CQ57) too: the virtual CQ57's runs with
 * BFL_FEM, BFH_FEM_BT and the board rev changed. HOSTF4 0x0040 is there
 * but with boardflags2 bit 14, HOSTF5 0x0080 with any boardflags.
 */
static void b43_4313_hostflags(struct b43_wldev *dev)
{
	if (dev->dev->chip_id != 0x4313)
		return;
	if (!(dev->dev->bus_sprom->boardflags2_lo & 0x4000))
		b43_mhf_maskset(dev, 3, 0xffff, 0x0040);
	b43_mhf_maskset(dev, 4, 0xffff, 0x0080);
	if (b43_4313_epa(dev) && !b43_4313_p250(dev))
		b43_mhf_maskset(dev, 3, (u16)~B43_MHF4_EXTPA_ENABLE,
				B43_MHF4_EXTPA_ENABLE);
	else if (dev->dev->bus_sprom->boardflags_hi & B43_BFH_FEM_BT)
		b43_mhf_maskset(dev, 4, (u16)~B43_MHF5_4313_GPIOCTRL,
				B43_MHF5_4313_GPIOCTRL);
}

static int b43_gpio_init(struct b43_wldev *dev)
{
#ifdef CONFIG_B43_NEXT_SSB
	struct ssbn_device *gpiodev;
#endif
	u32 leds = b43_leds_gpio_mask(dev->wl);
	u32 mask, set;

#ifdef CONFIG_B43_NEXT_BCMA
	if (b43_is_ac_core(dev)) {
		b43_gpio_init_ac(dev);
		return 0;
	}
#endif

	b43_macctl_maskset(dev, ~B43_MACCTL_GPOUTSMSK, 0);
	b43_maskset16(dev, B43_MMIO_GPIO_MASK, ~0, 0xF | leds);

	mask = 0x0000001F | leds;
	set = 0x0000000F | leds;
	if (dev->dev->chip_id == 0x4301) {
		mask |= 0x0060;
		set |= 0x0060;
	} else if (dev->dev->chip_id == 0x5354) {
		/* Don't allow overtaking buttons GPIOs */
		set &= 0x2; /* 0x2 is LED GPIO on BCM5354 */
	}

	if (0 /* FIXME: conditional unknown */ ) {
		b43_write16(dev, B43_MMIO_GPIO_MASK,
			    b43_read16(dev, B43_MMIO_GPIO_MASK)
			    | 0x0100);
		/* BT Coexistance Input */
		mask |= 0x0080;
		set |= 0x0080;
		/* BT Coexistance Out */
		mask |= 0x0100;
		set |= 0x0100;
	}
	if (b43_4313_epa(dev)) {
		/*
		 * The external PA's enable, brcmsmac's ai_epa_4313war(); wl
		 * also takes gpio 5 on BT boards from rev 0x1250
		 */
		mask |= 0x0040;
		set |= 0x0040;
		if (b43_4313_p250(dev)) {
			mask |= 0x0020;
			set |= 0x0020;
		}
	}
	if (dev->dev->bus_sprom->boardflags_lo & B43_BFL_PACTRL) {
		/* PA is controlled by gpio 9, let ucode handle it */
		b43_write16(dev, B43_MMIO_GPIO_MASK,
			    b43_read16(dev, B43_MMIO_GPIO_MASK)
			    | 0x0200);
		mask |= 0x0200;
		set |= 0x0200;
	}

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		bcmn_chipco_gpio_control(&dev->dev->bdev->bus->drv_cc, mask, set);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		gpiodev = b43_ssb_gpio_dev(dev);
		if (gpiodev)
			ssbn_write32(gpiodev, B43_GPIO_CONTROL,
				    (ssbn_read32(gpiodev, B43_GPIO_CONTROL)
				    & ~mask) | set);
		break;
#endif
	}

	return 0;
}

/* Turn off all GPIO stuff. Call this on module unload, for example. */
static void b43_gpio_cleanup(struct b43_wldev *dev)
{
#ifdef CONFIG_B43_NEXT_SSB
	struct ssbn_device *gpiodev;
#endif

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		bcmn_chipco_gpio_control(&dev->dev->bdev->bus->drv_cc, ~0, 0);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		gpiodev = b43_ssb_gpio_dev(dev);
		if (gpiodev)
			ssbn_write32(gpiodev, B43_GPIO_CONTROL, 0);
		break;
#endif
	}
}

/* http://bcm-specs.sipsolutions.net/EnableMac */
static void b43_mac_resume(struct b43_wldev *dev)
{
	b43_macctl_maskset(dev, ~0, B43_MACCTL_ENABLED);
	b43_write32(dev, B43_MMIO_GEN_IRQ_REASON,
		    B43_IRQ_MAC_SUSPENDED);
	/* Commit writes */
	b43_read32(dev, B43_MMIO_MACCTL);
	b43_read32(dev, B43_MMIO_GEN_IRQ_REASON);
	b43_power_saving_ctl_bits(dev, 0);
}

void b43_mac_enable(struct b43_wldev *dev)
{
	if (b43_debug(dev, B43_DBG_FIRMWARE)) {
		u16 fwstate;

		fwstate = b43_shm_read16(dev, B43_SHM_SHARED,
					 B43_SHM_SH_UCODESTAT);
		if ((fwstate != B43_SHM_SH_UCODESTAT_SUSP) &&
		    (fwstate != B43_SHM_SH_UCODESTAT_SLEEP)) {
			b43err(dev->wl, "b43_mac_enable(): The firmware "
			       "should be suspended, but current state is %u\n",
			       fwstate);
		}
	}

	dev->mac_suspended--;
	B43_WARN_ON(dev->mac_suspended < 0);
	if (dev->mac_suspended == 0)
		b43_mac_resume(dev);
}

/* https://bcm-specs.sipsolutions.net/SuspendMAC */
static bool b43_mac_request_suspend(struct b43_wldev *dev)
{
	u32 tmp;

	might_sleep();
	B43_WARN_ON(dev->mac_suspended < 0);

	if (dev->mac_suspended == 0) {
		b43_power_saving_ctl_bits(dev, B43_PS_AWAKE);
		b43_macctl_maskset(dev, ~B43_MACCTL_ENABLED, 0);
		/* force pci to flush the write */
		b43_read32(dev, B43_MMIO_MACCTL);
		/*
		 * Spin briefly first. If it takes longer, poll with a short
		 * sleep: msleep(1) sleeps at least a jiffy, 10-20 ms at
		 * HZ=100, while the MAC needs a few ms at most.
		 */
		if (read_poll_timeout_atomic(b43_read32, tmp,
					     tmp & B43_IRQ_MAC_SUSPENDED,
					     10, 350, false, dev,
					     B43_MMIO_GEN_IRQ_REASON) &&
		    read_poll_timeout(b43_read32, tmp,
				      tmp & B43_IRQ_MAC_SUSPENDED,
				      50, 100 * USEC_PER_MSEC, false, dev,
				      B43_MMIO_GEN_IRQ_REASON)) {
			b43err(dev->wl, "MAC suspend failed\n");
			return false;
		}
	}
	return true;
}

bool b43_mac_try_suspend(struct b43_wldev *dev)
{
	if (!b43_mac_request_suspend(dev)) {
		/* Cancel the request before returning to the running MAC. */
		b43_mac_resume(dev);
		return false;
	}
	dev->mac_suspended++;
	return true;
}

void b43_mac_suspend(struct b43_wldev *dev)
{
	/* Existing callers always pair this operation with an enable. */
	b43_mac_request_suspend(dev);
	dev->mac_suspended++;
}

/* https://bcm-v4.sipsolutions.net/802.11/PHY/N/MacPhyClkSet */
void b43_mac_phy_clock_set(struct b43_wldev *dev, bool on)
{
	u32 tmp;

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		if (on)
			tmp |= B43_BCMA_IOCTL_MACPHYCLKEN;
		else
			tmp &= ~B43_BCMA_IOCTL_MACPHYCLKEN;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSLOW);
		if (on)
			tmp |= B43_TMSLOW_MACPHYCLKEN;
		else
			tmp &= ~B43_TMSLOW_MACPHYCLKEN;
		ssbn_write32(dev->dev->sdev, SSBN_TMSLOW, tmp);
		break;
#endif
	}
}

/* brcms_b_switch_macfreq */
void b43_mac_switch_freq(struct b43_wldev *dev, u8 spurmode)
{
	u16 chip_id = dev->dev->chip_id;

	if (chip_id == BCMN_CHIP_ID_BCM4352 || chip_id == BCMN_CHIP_ID_BCM4360) {
		/*
		 * bcma programs the PMU PLL of these chips with
		 * pllcontrol[2..3] = 0x0c31, 0x100e: the VCO runs at
		 * 40 MHz * (24 + 0x100e / 2^24) and the MAC at a sixth of it,
		 * 160.0016 MHz, so 2^26 / 160.0016 = 0x66662. The stock driver
		 * writes it after reading the PLL back, with no spur mode
		 * involved.
		 */
		b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x6662);
		b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0x6);
	} else if (chip_id == BCMN_CHIP_ID_BCM4331) {
		switch (spurmode) {
		case 2: /* 168 Mhz: 2^26/168 = 0x61862 */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x1862);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0x6);
			break;
		case 1: /* 164 Mhz: 2^26/164 = 0x63e70 */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x3e70);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0x6);
			break;
		default: /* 160 Mhz: 2^26/160 = 0x66666 */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x6666);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0x6);
			break;
		}
	} else if (chip_id == BCMN_CHIP_ID_BCM43131 ||
	    chip_id == BCMN_CHIP_ID_BCM43217 ||
	    chip_id == BCMN_CHIP_ID_BCM43222 ||
	    chip_id == BCMN_CHIP_ID_BCM43224 ||
	    chip_id == BCMN_CHIP_ID_BCM43225 ||
	    chip_id == BCMN_CHIP_ID_BCM43227 ||
	    chip_id == BCMN_CHIP_ID_BCM43228) {
		switch (spurmode) {
		case 2: /* 126 Mhz */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x2082);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0x8);
			break;
		case 1: /* 123 Mhz */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x5341);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0x8);
			break;
		default: /* 120 Mhz */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x8889);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0x8);
			break;
		}
	} else if (dev->phy.type == B43_PHYTYPE_LCN40) {
		/*
		 * 97 MHz, the BCM43142's 485 MHz PLL over 5: wl writes it after
		 * reading PLL control 0 (frequency target 0x307fe at 20 MHz).
		 */
		b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x8E83);
		b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0xA);
	} else if (dev->phy.type == B43_PHYTYPE_LCN) {
		switch (spurmode) {
		case 1: /* 82 Mhz */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0x7CE0);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0xC);
			break;
		default: /* 80 Mhz */
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_LOW, 0xCCCD);
			b43_write16(dev, B43_MMIO_TSF_CLK_FRAC_HIGH, 0xC);
			break;
		}
	}
}

static void b43_adjust_opmode(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;
	u32 ctl;
	u16 cfp_pretbtt;

	ctl = b43_read32(dev, B43_MMIO_MACCTL);
	/* Reset status to STA infrastructure mode. */
	ctl &= ~B43_MACCTL_AP;
	ctl &= ~B43_MACCTL_KEEP_CTL;
	ctl &= ~B43_MACCTL_KEEP_BADPLCP;
	ctl &= ~B43_MACCTL_KEEP_BAD;
	ctl &= ~B43_MACCTL_PROMISC;
	ctl &= ~B43_MACCTL_BEACPROMISC;
	ctl |= B43_MACCTL_INFRA;

	if ((b43_is_mode(wl, NL80211_IFTYPE_AP) ||
	     b43_is_mode(wl, NL80211_IFTYPE_MESH_POINT)) && !dev->cac_pending)
		ctl |= B43_MACCTL_AP;
	else if (b43_is_mode(wl, NL80211_IFTYPE_ADHOC))
		ctl &= ~B43_MACCTL_INFRA;

	if (wl->filter_flags & FIF_CONTROL)
		ctl |= B43_MACCTL_KEEP_CTL;
	/*
	 * A mesh point runs the microcode as an AP, which drops a mesh peer's
	 * group-addressed data (from-DS set) unless bad frames are kept.
	 */
	if ((wl->filter_flags & FIF_FCSFAIL) || b43_nphy_ht_enabled(dev) ||
	    b43_is_mode(wl, NL80211_IFTYPE_MESH_POINT))
		ctl |= B43_MACCTL_KEEP_BAD;
	if (wl->filter_flags & FIF_PLCPFAIL)
		ctl |= B43_MACCTL_KEEP_BADPLCP;
	if (wl->filter_flags & FIF_BCN_PRBRESP_PROMISC)
		ctl |= B43_MACCTL_BEACPROMISC;
	/*
	 * Frames of other BSSes and control frames not addressed to us, as
	 * FIF_PROMISC_IN_BSS asked for before mac80211 folded it into
	 * FIF_OTHER_BSS.
	 */
	if (wl->filter_flags & FIF_OTHER_BSS)
		ctl |= B43_MACCTL_PROMISC;
	/*
	 * The AC, HT and LCN40 cores' stock driver runs an AP with beacon
	 * promiscuity on (MACCONTROL 0x0416040x at the bus on every board
	 * captured, the R6400 v1 and the HP 2230 too); it sets it wherever an
	 * AP is active on an HT-capable band.
	 */
	if ((ctl & B43_MACCTL_AP) && (dev->phy.type == B43_PHYTYPE_AC ||
				      dev->phy.type == B43_PHYTYPE_HT ||
				      dev->phy.type == B43_PHYTYPE_LCN40))
		ctl |= B43_MACCTL_BEACPROMISC;

	/* Workaround: On old hardware the HW-MAC-address-filter
	 * doesn't work properly, so always run promisc in filter
	 * it in software. */
	if (dev->dev->core_rev <= 4)
		ctl |= B43_MACCTL_PROMISC;

	b43_macctl_write(dev, ctl);

	cfp_pretbtt = 2;
	if ((ctl & B43_MACCTL_INFRA) && !(ctl & B43_MACCTL_AP)) {
		if (dev->dev->chip_id == 0x4306 &&
		    dev->dev->chip_rev == 3)
			cfp_pretbtt = 100;
		else
			cfp_pretbtt = 50;
	}
	b43_write16(dev, 0x612, cfp_pretbtt);

	/*
	 * Beacon TSF offset. Both the 6.30 and the 7.14 AC microcode start from
	 * 0x183, the band initvals' value; 7.14 moves it to 0x3a in the BSS
	 * setup of an AP, and the 6.30 station keeps 0x183. IBSS, which also
	 * beacons, has no capture and takes the AP value.
	 */
	if (dev->dev->core_rev >= 42) {
		bool sta = (ctl & B43_MACCTL_INFRA) && !(ctl & B43_MACCTL_AP);

		/* A beaconing BSS restarts its DTIM count, as on the agcombo. */
		if (!sta)
			b43_shm_write16(dev, B43_SHM_SCRATCH,
					B43_SHM_SC_DTIMC, 0);
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BTSFOFF,
				sta ? 0x0183 : 0x003a);
	}

	/*
	 * Keep the power management queue discarded, also on an AP: mac80211
	 * follows the stations' power save from their frames, and a queue
	 * taken fills up without B43_IRQ_PMQ and then stops reception.
	 */
	b43_macctl_maskset(dev, ~0, B43_MACCTL_DISCPMQ);
}

static void b43_rate_memory_write(struct b43_wldev *dev, u16 rate, int is_ofdm)
{
	u16 offset;

	if (is_ofdm) {
		offset = 0x480;
		offset += (b43_plcp_get_ratecode_ofdm(rate) & 0x000F) * 2;
	} else {
		offset = 0x4C0;
		offset += (b43_plcp_get_ratecode_cck(rate) & 0x000F) * 2;
	}
	b43_shm_write16(dev, B43_SHM_SHARED, offset + 0x20,
			b43_shm_read16(dev, B43_SHM_SHARED, offset));
}

static void b43_rate_memory_init(struct b43_wldev *dev)
{
	switch (dev->phy.type) {
	case B43_PHYTYPE_G:
	case B43_PHYTYPE_N:
	case B43_PHYTYPE_LP:
	case B43_PHYTYPE_HT:
		b43_rate_memory_write(dev, B43_OFDM_RATE_6MB, 1);
		b43_rate_memory_write(dev, B43_OFDM_RATE_9MB, 1);
		b43_rate_memory_write(dev, B43_OFDM_RATE_12MB, 1);
		b43_rate_memory_write(dev, B43_OFDM_RATE_18MB, 1);
		b43_rate_memory_write(dev, B43_OFDM_RATE_24MB, 1);
		b43_rate_memory_write(dev, B43_OFDM_RATE_36MB, 1);
		b43_rate_memory_write(dev, B43_OFDM_RATE_48MB, 1);
		b43_rate_memory_write(dev, B43_OFDM_RATE_54MB, 1);
		fallthrough;
	case B43_PHYTYPE_B:
		b43_rate_memory_write(dev, B43_CCK_RATE_1MB, 0);
		b43_rate_memory_write(dev, B43_CCK_RATE_2MB, 0);
		b43_rate_memory_write(dev, B43_CCK_RATE_5MB, 0);
		b43_rate_memory_write(dev, B43_CCK_RATE_11MB, 0);
		break;
	case B43_PHYTYPE_AC:
	case B43_PHYTYPE_LCN:
	case B43_PHYTYPE_LCN40:
		/*
		 * The AC and LCN microcodes reach their rate blocks through the
		 * direct and basic maps at B43_SHM_SH_OFDMDIRECT and following,
		 * and 0x480-0x4ff is no table of theirs: the BCM4313's wl
		 * never touches it, nor does the BCM43142's. Their basic maps
		 * are written at the init, by b43_phy_ac_basic_rate_map() and
		 * b43_basic_rates_init(), and by b43_update_basic_rates().
		 */
		break;
	default:
		B43_WARN_ON(1);
	}
}

/* Set the default values for the PHY TX Control Words. */
static void b43_set_phytxctl_defaults(struct b43_wldev *dev)
{
	u16 ctl = 0;

	/*
	 * The BCM4313's wl keeps the initvals' words and sets only their
	 * antenna, which b43_mgmtframe_txantenna() does
	 * (brcms_c_ucode_txant_set()).
	 */
	if (!dev->fw.layout.phytxctl_shm || dev->phy.type == B43_PHYTYPE_LCN)
		return;

	ctl |= B43_TXH_PHY_ENC_CCK;
	ctl |= b43_antenna_to_phyctl(dev, B43_ANTENNA_DEFAULT);
	/* wl leaves the power field clear on the LCN40-PHY: 0x0040 */
	if (dev->phy.type != B43_PHYTYPE_LCN40)
		ctl |= B43_TXH_PHY_TXPWR;

	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BEACPHYCTL, ctl);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_ACKCTSPHYCTL, ctl);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PRPHYCTL, ctl);
}

/*
 * The HT microcode's TX core table, a word per class: CCK, OFDM, one, two
 * and three streams. It replaces a frame's core mask in PHY control word 0
 * with bits 7:0 and its spatial expansion in word 1 with bits 12:8 (ucode29
 * 0x0ED2-0x0ED4, ucode26 0x0E1D-0x0E1F), so without it every frame leaves
 * with neither. The expansion is wl's code of the streams over the cores:
 * 1 for one stream on two, 2 for one on three, 3 for two on three, else 0;
 * a class with more streams than cores is 0. On the R6400's three cores wl
 * writes 0x0207 0x0207 0x0207 0x0307 0x0007, on cores 0 and 1 0x0103 0x0103
 * 0x0103 0x0003 0x0000.
 */
u16 b43_ht_txcore(struct b43_wldev *dev, unsigned int nsts)
{
	unsigned int cores = hweight8(dev->txchain);
	u16 exp = 0;

	if (nsts > cores)
		return 0;
	if (cores == 2 && nsts == 1)
		exp = 1;
	else if (cores == 3 && nsts < 3)
		exp = nsts + 1;
	return exp << 8 | dev->txchain;
}

static void b43_ht_txcore_write(struct b43_wldev *dev)
{
	static const u8 nsts[] = { 1, 1, 1, 2, 3 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(nsts); i++)
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_TXCORE_HT + 2 * i,
				b43_ht_txcore(dev, nsts[i]));
}

/* Set the TX-Antenna for management frames sent by firmware. */
static void b43_mgmtframe_txantenna(struct b43_wldev *dev, int antenna)
{
	u16 ant;
	u16 tmp;

	if (!dev->fw.layout.phytxctl_shm)
		return;
	ant = b43_antenna_to_phyctl(dev, antenna);

	/* Probe responses, then ACK/CTS, as brcms_c_ucode_txant_set() */
	tmp = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_PRPHYCTL);
	tmp = (tmp & ~B43_TXH_PHY_ANT) | ant;
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PRPHYCTL, tmp);
	tmp = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_ACKCTSPHYCTL);
	tmp = (tmp & ~B43_TXH_PHY_ANT) | ant;
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_ACKCTSPHYCTL, tmp);

	/*
	 * The BCM4313's wl then answers on antenna 0, on antenna 1 with
	 * boardflags2 bit 23 (#31517 of the CQ57's attach)
	 */
	if (dev->dev->chip_id == 0x4313 && antenna == B43_ANTENNA_DEFAULT) {
		if (dev->dev->bus_sprom->boardflags2_hi & B43_BFH2_4313_RSP_ANT1)
			ant = B43_TXH_PHY_ANT_LCN1;
		else
			ant = B43_TXH_PHY_ANT_LCN0;
		tmp = (tmp & ~B43_TXH_PHY_ANT) | ant;
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_ACKCTSPHYCTL, tmp);
	}
}


/*
 * TX FIFO geometry of the 802.11 core revision 42.
 *
 * The stock driver programs it right after the initvals and before touching
 * the PHY: it flushes the FIFO block pool, allocates blocks to the template
 * FIFO (selector 0x17) and to FIFOs 0-5 (selectors 0x10-0x15), then chains
 * the 42 blocks of the pool, each entry naming a block and the two after it.
 * Nothing in this block is documented for this core; the register names are
 * the ones b43.h carries for the same offsets on the older layout, and the
 * values are the stock driver's, the same on every bring-up of a BCM4352 and a
 * BCM4360. The microcode does not size the FIFOs by itself, so without this
 * they keep whatever geometry the previous driver left in the hardware.
 *
 * Both waits are the stock driver's, as the bus shows them on the agcombo. The
 * flush polls the command's busy bit and reads it once more to check it.
 * Each chain entry waits for its command field to clear, 21 retries 10 us
 * apart, and on these chips it never does: all 22 reads of every entry
 * return the command with the go bit already clear, the same on each
 * bring-up. So the wait always runs out, and what says whether the entry was
 * taken is the go bit.
 */
#define B43_TXFIFO_CHAIN_RETRIES	21
#define B43_TXFIFO_BLOCKS_REV42		42
#define B43_TXFIFO_CHAIN_GO		0x8000
#define B43_TXFIFO_CHAIN_CMD		0x0007

static void b43_txfifo_alloc(struct b43_wldev *dev, u16 rqpri, u16 txptr,
			     u16 def, u16 aux, u16 sel)
{
	b43_write16(dev, B43_MMIO_XMTFIFORQPRI, rqpri);
	b43_write16(dev, B43_MMIO_XMTTPLATETXPTR, txptr);
	b43_write16(dev, B43_MMIO_XMTFIFODEF, def);
	b43_write16(dev, B43_MMIO_XMTFIFO_54E, aux);
	b43_write16(dev, B43_MMIO_XMTTPLATEPTR, 0x740c);
	b43_write16(dev, B43_MMIO_XMTFIFOPRIRDY, sel);
}

static int b43_txfifo_init_rev42(struct b43_wldev *dev)
{
	const unsigned int n = B43_TXFIFO_BLOCKS_REV42;
	unsigned int i, fifo;
	u16 v;

	b43_write16(dev, B43_MMIO_XMTFIFOFLUSH, 0x0600);
	b43_write16(dev, B43_MMIO_XMTFIFOCMD, 0x0005);
	read_poll_timeout_atomic(b43_read16, v, !(v & 0x0001), 10, 1000, false,
				 dev, B43_MMIO_XMTFIFOCMD);
	if (b43_read16(dev, B43_MMIO_XMTFIFOCMD) & 0x0001)
		return -ETIMEDOUT;

	b43_txfifo_alloc(dev, 0x002a, 0x002a, 0x002a, 0x262a, 0x17);
	for (fifo = 0; fifo < 6; fifo++)
		b43_txfifo_alloc(dev, 0x05d6, 0x0020, 0x000b, 0x1216, 0x10 | fifo);

	for (i = 0; i < n; i++) {
		b43_write16(dev, B43_MMIO_AGGFIFODATA2, i);
		b43_write16(dev, B43_MMIO_AGGFIFODATA3, min(i + 2, n - 1));
		b43_write16(dev, B43_MMIO_AGGFIFODATA1, min(3u, n - i));
		b43_write16(dev, B43_MMIO_AGGFIFODATA0,
			    B43_TXFIFO_CHAIN_GO | (i << 4) | B43_TXFIFO_CHAIN_CMD);
		if (read_poll_timeout_atomic(b43_read16, v,
					     !(v & B43_TXFIFO_CHAIN_CMD), 10,
					     10 * B43_TXFIFO_CHAIN_RETRIES,
					     false, dev,
					     B43_MMIO_AGGFIFODATA0) &&
		    (v & B43_TXFIFO_CHAIN_GO))
			return -ETIMEDOUT;
	}
	return 0;
}

/*
 * The aggregation queue manager, which builds the A-MPDUs the microcode
 * sends. The stock drivers write it right after the TX FIFOs, 6.30.223
 * under 832 (router-data/archer-t5e/mmiotrace.zip) and 7.14.43 under 928
 * (router-data/vd625-agcombo/rxtx-1s-ht-ampdu.zip, its 16-bit lanes
 * swapped by the big-endian bus) alike: AQMConfig once per FIFO pair
 * index, 0x02 with the index in bits 5:4, then AQMAggParams 0x103f,
 * AQMMaxIdx 64, an A-MPDU of at most 65535 bytes and no minimum MPDU
 * length, which leaves the spacing to the descriptor. What the values mean
 * beyond the names is not known.
 */
static void b43_aqm_init_rev42(struct b43_wldev *dev)
{
	unsigned int i;

	for (i = 0; i < 4; i++)
		b43_write16(dev, B43_MMIO_AQMCONFIG, (i << 4) | 0x0002);
	b43_write16(dev, B43_MMIO_AQMAGGPARAMS, 0x103f);
	b43_write16(dev, B43_MMIO_AQMMAXIDX, 0x0040);
	b43_write16(dev, B43_MMIO_AQMMAXAGGLEN_LO, 0xffff);
	b43_write16(dev, B43_MMIO_AQMMAXAGGLEN_HI, 0x0000);
	b43_write16(dev, B43_MMIO_AQMMINMPDULEN, 0x0000);
}

/*
 * What the AC cores' stock driver writes after the band initvals, the same
 * on the agcombo (7.14) and on the MacBookAir6,1 (6.30), where it repeats
 * on every band init:
 *
 *  - four cells whose meaning is not known: 0x000c = 0x00c0,
 *    0x000e = 0x000a, 0x17d2 = 0x042b, 0x17d4 = 0x0100;
 *  - for each OFDM rate, in the block the direct map points to, SIFS plus
 *    the airtime of a 14-, 32- and 20-byte frame (ACK, BlockAck, RTS) at
 *    +6, +16 and +18;
 *  - the first three words of the 9 Mb/s block, the one rate the initvals
 *    leave empty: 0x0014, 0x01c0 | SIGNAL rate, 0x0002.
 */
#define B43_RT_ACK_TIME		6
#define B43_RT_BA_TIME		16
#define B43_RT_RTS_TIME		18
#define B43_SIFS_5GHZ		16

static void b43_bsinit_ac(struct b43_wldev *dev)
{
	static const u8 rates[] = {
		B43_OFDM_RATE_6MB, B43_OFDM_RATE_9MB, B43_OFDM_RATE_12MB,
		B43_OFDM_RATE_18MB, B43_OFDM_RATE_24MB, B43_OFDM_RATE_36MB,
		B43_OFDM_RATE_48MB, B43_OFDM_RATE_54MB,
	};
	unsigned int i;

	b43_shm_write16(dev, B43_SHM_SHARED, 0x000c, 0x00c0);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_EDCFSTAT, 0x000a);
	b43_shm_write16(dev, B43_SHM_SHARED, 0x17d2, 0x042b);
	b43_shm_write16(dev, B43_SHM_SHARED, 0x17d4, 0x0100);

	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		u8 signal = b43_plcp_get_ratecode_ofdm(rates[i]);
		u16 block = b43_rate_block(dev, rates[i]);

		if (rates[i] == B43_OFDM_RATE_9MB) {
			b43_shm_write16(dev, B43_SHM_SHARED, block, 0x0014);
			b43_shm_write16(dev, B43_SHM_SHARED, block + 2,
					0x01c0 | signal);
			b43_shm_write16(dev, B43_SHM_SHARED, block + 4, 0x0002);
		}
		b43_shm_write16(dev, B43_SHM_SHARED, block + B43_RT_ACK_TIME,
				B43_SIFS_5GHZ + b43_ofdm_airtime(rates[i], 14));
		b43_shm_write16(dev, B43_SHM_SHARED, block + B43_RT_BA_TIME,
				B43_SIFS_5GHZ + b43_ofdm_airtime(rates[i], 32));
		b43_shm_write16(dev, B43_SHM_SHARED, block + B43_RT_RTS_TIME,
				B43_SIFS_5GHZ + b43_ofdm_airtime(rates[i], 20));
	}
}

static int b43_bsinit(struct b43_wldev *dev)
{
	unsigned int slot;
	int err;

	/*
	 * brcms_c_ucode_bsinit(): the five words, then the band's initvals.
	 * Under @mhf_hold, the AC-PHY's first bring-up, they go out from its
	 * own point, see b43_phy_ac_cold_mac_preamble().
	 */
	if (!dev->mhf_hold)
		for (slot = 0; slot < ARRAY_SIZE(b43_hostf_regs); slot++)
			b43_mhf_write(dev, slot);
	err = b43_upload_initvals_band(dev);

	if (!err && dev->phy.type == B43_PHYTYPE_AC)
		b43_bsinit_ac(dev);
	return err;
}

/* This is the opposite of b43_chip_init() */
static void b43_chip_exit(struct b43_wldev *dev)
{
	b43_phy_exit(dev);
	b43_gpio_cleanup(dev);
	/* firmware is released later */
}

/*
 * Energy-detect carrier sense in IFSCTL1 and in the copy that the firmware
 * restores it from, with its 20 MHz lower and 40 MHz bits set at 40 MHz and
 * cleared at 20, as wl on the BCM43217 at its up: at the core init and at
 * the width changes, which b43 makes without one.
 */
static void b43_edcrs_set(struct b43_wldev *dev)
{
	u16 width = B43_MMIO_IFSCTL1_EDCRS_20L | B43_MMIO_IFSCTL1_EDCRS_40;
	u16 set = B43_MMIO_IFSCTL1_EDCRS;
	u16 ifsctl1;

	if (!dev->fw.layout.edcrs)
		return;
	if (b43_is_40mhz(dev))
		set |= width;
	ifsctl1 = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_IFSCTL1);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_IFSCTL1,
			(ifsctl1 & ~width) | set);
	b43_maskset16(dev, B43_MMIO_IFSCTL1, ~width, set);
}

/* Initialize the chip
 * https://bcm-specs.sipsolutions.net/ChipInit
 */
/*
 * The MAC half of the chip init: the operating mode, the TSF CFP timings, the
 * interrupt masks, the MAC-PHY clock and the power-up delay.
 */
static void b43_chip_init_mac(struct b43_wldev *dev)
{
	b43_write32(dev, 0x0100, 0x01000000);
	if (dev->dev->core_rev < 5)
		b43_write32(dev, 0x010C, 0x01000000);

	b43_macctl_maskset(dev, ~B43_MACCTL_INFRA, 0);
	b43_macctl_maskset(dev, ~0, B43_MACCTL_INFRA);

	/* Probe Response Timeout value */
	/* FIXME: Default to 0, has to be set by ioctl probably... :-/ */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PRMAXTIME, 0);
	if (b43_ht_enabled(dev)) {
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_MIMO_MAXSYM, 0xFFFF);
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_WATCHDOG_8TU, 10);
	}
	b43_edcrs_set(dev);

	/* Initially set the wireless operation mode. */
	b43_adjust_opmode(dev);

	if (dev->dev->core_rev < 3) {
		b43_write16(dev, 0x060E, 0x0000);
		b43_write16(dev, 0x0610, 0x8000);
		b43_write16(dev, 0x0604, 0x0000);
		b43_write16(dev, 0x0606, 0x0200);
	} else {
		b43_write32(dev, 0x0188, 0x80000000);
		b43_write32(dev, 0x018C, 0x02000000);
	}
	b43_write32(dev, B43_MMIO_GEN_IRQ_REASON, 0x00004000);
	b43_write32(dev, B43_MMIO_DMA0_IRQ_MASK, 0x0001FC00);
	b43_write32(dev, B43_MMIO_DMA1_IRQ_MASK, 0x0000DC00);
	b43_write32(dev, B43_MMIO_DMA2_IRQ_MASK, 0x0000DC00);
	b43_write32(dev, B43_MMIO_DMA3_IRQ_MASK, 0x0001DC00);
	b43_write32(dev, B43_MMIO_DMA4_IRQ_MASK, 0x0000DC00);
	b43_write32(dev, B43_MMIO_DMA5_IRQ_MASK, 0x0000DC00);

	b43_mac_phy_clock_set(dev, true);

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		/*
		 * FIXME: 0xE74 is quite common, but should be read from CC.
		 * The AC cores' stock driver writes 1500 us, on the BCM4352 and
		 * the BCM4360 and with both driver versions captured.
		 */
		b43_write16(dev, B43_MMIO_POWERUP_DELAY,
			    dev->phy.type == B43_PHYTYPE_AC ? 1500 : 0xE74);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		b43_write16(dev, B43_MMIO_POWERUP_DELAY,
			    dev->dev->sdev->bus->chipco.fast_pwrup_delay);
		break;
#endif
	}
}

/*
 * Whether the PHY's init tunes the channel itself and its stock driver goes
 * from there to the up without another switch: the LCN40-PHY's
 */
static bool b43_phy_init_tunes(struct b43_wldev *dev)
{
	return dev->phy.type == B43_PHYTYPE_LCN40;
}

/* Turn the Analog on and initialize the PHY, then the antenna defaults. */
static int b43_phy_bringup(struct b43_wldev *dev)
{
	struct b43_phy *phy = &dev->phy;
	int err;

	phy->ops->switch_analog(dev, 1);
	err = b43_phy_init(dev);
	if (err)
		return err;
	if (b43_phy_init_tunes(dev))
		dev->tuned_chandef = *phy->chandef;

	/* Disable Interference Mitigation. */
	if (phy->ops->interf_mitigation)
		phy->ops->interf_mitigation(dev, B43_INTERFMODE_NONE);

	/* Select the antennae */
	if (phy->ops->set_rx_antenna)
		phy->ops->set_rx_antenna(dev, B43_ANTENNA_DEFAULT);
	b43_mgmtframe_txantenna(dev, B43_ANTENNA_DEFAULT);

	return 0;
}

static int b43_chip_init(struct b43_wldev *dev)
{
	struct b43_phy *phy = &dev->phy;
	int err;
	u32 macctl;
	u16 value16;

	/*
	 * Initialize the MAC control. The AC's stock drivers, 6.30 and 7.14,
	 * the HT-PHY's 7.14 on the R6400 v1 (0x04000400) and the LCN-PHY's
	 * 6.30 on the CQ57 (0x04000404) keep the ucode awake here and never
	 * set SHM_ENABLED, nor does brcmsmac (MCTL_SHM_EN); shared memory is
	 * reached through the object window all the same.
	 */
	macctl = B43_MACCTL_IHR_ENABLED;
	if (dev->phy.type == B43_PHYTYPE_AC || dev->phy.type == B43_PHYTYPE_HT ||
	    dev->phy.type == B43_PHYTYPE_LCN)
		macctl |= B43_MACCTL_AWAKE;
	else
		macctl |= B43_MACCTL_SHM_ENABLED;
	if (dev->phy.gmode)
		macctl |= B43_MACCTL_GMODE;
	macctl |= B43_MACCTL_INFRA;
	b43_macctl_write(dev, macctl);

	err = b43_upload_microcode(dev);
	if (err)
		goto out;	/* firmware is released later */

	b43dbg(dev->wl, "init: GPIO\n");
	err = b43_gpio_init(dev);
	if (err)
		goto out;	/* firmware is released later */

	b43dbg(dev->wl, "init: initvals\n");
	err = b43_upload_initvals(dev);
	if (err)
		goto err_gpio_clean;

	b43dbg(dev->wl, "init: band initvals\n");
	/*
	 * EDCF too, once the microcode has decided it. The AC-PHY's goes in at
	 * its bring-up point, see b43_phy_ac_cold_mac_preamble().
	 */
	if (dev->qos_enabled && phy->type != B43_PHYTYPE_AC)
		b43_hf_write(dev, b43_hf_read(dev) | B43_HF_EDCF);
	err = b43_bsinit(dev);
	if (err)
		goto err_gpio_clean;

	if (dev->dev->core_rev == 42) {
		b43dbg(dev->wl, "init: TX FIFOs\n");
		err = b43_txfifo_init_rev42(dev);
		if (err)
			goto err_gpio_clean;
		b43_aqm_init_rev42(dev);
		b43_mac_switch_freq(dev, 0);
	}

	/*
	 * The AC cores' stock driver sets the whole MAC up before it touches
	 * the PHY: the MAC init here, then the shared-memory cells, host
	 * flags, DMA rings and address tables of b43_wireless_core_init(),
	 * and the PHY init last. Its calibration during the PHY init also
	 * needs the MAC-PHY clock on. So the PHY is brought up at the end of
	 * b43_wireless_core_init() on the AC, and here on the other PHYs.
	 * The HT-PHY's 7.14 on the R6400 v1 sets the MAC up and the MAC-PHY
	 * clock on before the PHY too, but writes the shared memory after it.
	 */
	if (phy->type == B43_PHYTYPE_AC) {
		b43dbg(dev->wl, "init: MAC\n");
		b43_chip_init_mac(dev);
	} else {
		if (phy->type == B43_PHYTYPE_HT)
			b43_chip_init_mac(dev);
		err = b43_phy_bringup(dev);
		if (err)
			goto err_gpio_clean;
	}

	if (phy->type == B43_PHYTYPE_B) {
		value16 = b43_read16(dev, 0x005E);
		value16 |= 0x0004;
		b43_write16(dev, 0x005E, value16);
	}
	if (phy->type != B43_PHYTYPE_AC && phy->type != B43_PHYTYPE_HT)
		b43_chip_init_mac(dev);

	err = 0;
	b43dbg(dev->wl, "Chip initialized\n");
out:
	return err;

err_gpio_clean:
	b43_gpio_cleanup(dev);
	return err;
}

/*
 * The core's part of wl's 1 s watchdog, which comes before its PHY's and
 * which a PHY that follows wl's turn calls first in its pwork_1sec: the
 * PSM's first PC register, whose use is not known, the hardware radio
 * switch (brcmsmac's brcms_b_radio_read_hwdisabled()), the DMA channels'
 * status (brcms_b_fifoerrors()), whose errors b43 takes from the
 * interrupt, and the RX ring's index posted again (dma_rxfill()).
 */
void b43_watchdog_poll(struct b43_wldev *dev)
{
	int i;

	b43_read16(dev, B43_MMIO_PSM_PC_REG1);
	b43_is_hw_radio_enabled(dev);
	for (i = 0; i < 6; i++)
		b43_read32(dev, B43_MMIO_DMA0_REASON + i * 8);
	b43_dma_rx_repost(dev);
}

static void b43_periodic_every60sec(struct b43_wldev *dev)
{
	const struct b43_phy_operations *ops = dev->phy.ops;

	if (ops->pwork_60sec)
		ops->pwork_60sec(dev);

	/* Force check the TX power emission now. */
	b43_phy_txpower_check(dev, B43_TXPWR_IGNORE_TIME);
}

static void b43_periodic_every30sec(struct b43_wldev *dev)
{
	/* Update device statistics. */
	b43_calculate_link_quality(dev);
}

/* Add the changes of the microcode's statistics counters since their last
 * read to the low-level statistics: CTS frames received are successful RTS
 * frames, the other RTS frames failed. Read the 16-bit counters before they
 * wrap: every 15 s and every 1024 TX statuses, each of which covers at most
 * 16 RTS frames.
 */
void b43_macstat_update(struct b43_wldev *dev, bool count)
{
	struct ieee80211_low_level_stats *stats = &dev->wl->ieee_stats;
	u16 rts, cts, badfcs, rts_new, cts_new;

	rts = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_TXRTSFRM);
	cts = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_RXCTSUCAST);
	badfcs = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_RXBADFCS);
	if (count) {
		rts_new = rts - dev->macstat_txrts;
		cts_new = cts - dev->macstat_rxcts;
		stats->dot11RTSSuccessCount += cts_new;
		if (rts_new > cts_new)
			stats->dot11RTSFailureCount += rts_new - cts_new;
		stats->dot11FCSErrorCount +=
			(u16)(badfcs - dev->macstat_badfcs);
	}
	dev->macstat_txrts = rts;
	dev->macstat_rxcts = cts;
	dev->macstat_badfcs = badfcs;
	dev->macstat_txstatus = 0;
}

static void b43_periodic_every15sec(struct b43_wldev *dev)
{
	struct b43_phy *phy = &dev->phy;
	u16 wdr;

	if (dev->fw.opensource) {
		/* Check if the firmware is still alive.
		 * It will reset the watchdog counter to 0 in its idle loop. */
		wdr = b43_shm_read16(dev, B43_SHM_SCRATCH, B43_WATCHDOG_REG);
		if (unlikely(wdr)) {
			b43err_restart(dev->wl,
				       "Firmware watchdog: The firmware died!\n");
			b43_controller_restart(dev, "Firmware watchdog");
			return;
		} else {
			b43_shm_write16(dev, B43_SHM_SCRATCH,
					B43_WATCHDOG_REG, 1);
		}
	}

	if (phy->ops->pwork_15sec)
		phy->ops->pwork_15sec(dev);
	if (dev->phy.nphy_ht)
		b43_macstat_update(dev, true);

	atomic_set(&phy->txerr_cnt, B43_PHY_TX_BADNESS_LIMIT);
	wmb();

#if B43_DEBUG
	if (b43_debug(dev, B43_DBG_VERBOSESTATS)) {
		unsigned int i;

		b43dbg(dev->wl, "Stats: %7u IRQs/sec, %7u TX/sec, %7u RX/sec\n",
		       dev->irq_count / 15,
		       dev->tx_count / 15,
		       dev->rx_count / 15);
		dev->irq_count = 0;
		dev->tx_count = 0;
		dev->rx_count = 0;
		for (i = 0; i < ARRAY_SIZE(dev->irq_bit_count); i++) {
			if (dev->irq_bit_count[i]) {
				b43dbg(dev->wl, "Stats: %7u IRQ-%02u/sec (0x%08lX)\n",
				       dev->irq_bit_count[i] / 15, i, BIT(i));
				dev->irq_bit_count[i] = 0;
			}
		}
	}
#endif
}

/*
 * With a PHY that has 1-second work the periodic work ticks every second, and
 * the 15, 30 and 60 second tasks run on every fifteenth tick.
 */
static unsigned int b43_periodic_ticks_per_15sec(struct b43_wldev *dev)
{
	return dev->phy.ops->pwork_1sec ? 15 : 1;
}

static void b43_ac_rx_diag_poll(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;
	u16 badfcs;

	if (dev->phy.type != B43_PHYTYPE_AC)
		return;

	badfcs = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_RXBADFCS);
	if (wl->hw_badfcs_init) {
		u16 delta = (u16)(badfcs - wl->hw_badfcs_prev);
		__atomic_add_fetch(&wl->hw_rx_badfcs, delta, __ATOMIC_RELAXED);
	} else {
		wl->hw_badfcs_init = true;
	}
	wl->hw_badfcs_prev = badfcs;
}

void b43_get_rx_hw_diag(struct ieee80211_hw *hw, uint64_t *hw_rx_badfcs,
			uint64_t *drop_ftype, uint64_t *drop_dec,
			uint64_t *drop_amsdu, uint64_t *drop_underrun,
			uint64_t *drop_rate, uint8_t *hw_crs_low)
{
	struct b43_wl *wl = hw ? hw_to_b43_wl(hw) : NULL;
	if (!wl)
		return;
	if (hw_rx_badfcs)
		*hw_rx_badfcs = __atomic_load_n(&wl->hw_rx_badfcs, __ATOMIC_RELAXED);
	if (drop_ftype)
		*drop_ftype = __atomic_load_n(&wl->rx_drop_ftype, __ATOMIC_RELAXED);
	if (drop_dec)
		*drop_dec = __atomic_load_n(&wl->rx_drop_dec, __ATOMIC_RELAXED);
	if (drop_amsdu)
		*drop_amsdu = __atomic_load_n(&wl->rx_drop_amsdu, __ATOMIC_RELAXED);
	if (drop_underrun)
		*drop_underrun = __atomic_load_n(&wl->rx_drop_underrun, __ATOMIC_RELAXED);
	if (drop_rate)
		*drop_rate = __atomic_load_n(&wl->rx_drop_rate, __ATOMIC_RELAXED);
	if (hw_crs_low)
		*hw_crs_low = __atomic_load_n(&wl->hw_crs_low, __ATOMIC_RELAXED);
}

static void do_periodic_work(struct b43_wldev *dev)
{
	unsigned int ticks = b43_periodic_ticks_per_15sec(dev);
	unsigned int state;

	if (dev->phy.ops->pwork_1sec)
		dev->phy.ops->pwork_1sec(dev);
	b43_ac_rx_diag_poll(dev);

	if (dev->periodic_state % ticks)
		return;
	state = dev->periodic_state / ticks;
	if (state % 4 == 0)
		b43_periodic_every60sec(dev);
	if (state % 2 == 0)
		b43_periodic_every30sec(dev);
	b43_periodic_every15sec(dev);
}

/* Periodic work locking policy:
 * 	The whole periodic work handler is protected by
 * 	wl->mutex. If another lock is needed somewhere in the
 * 	pwork callchain, it's acquired in-place, where it's needed.
 */
static void b43_periodic_work_handler(struct work_struct *work)
{
	struct b43_wldev *dev = container_of(work, struct b43_wldev,
					     periodic_work.work);
	struct b43_wl *wl = dev->wl;
	unsigned long delay;

	guard(mutex)(&wl->mutex);

	if (unlikely(b43_status(dev) != B43_STAT_STARTED))
		return;
	if (!b43_debug(dev, B43_DBG_PWORK_STOP)) {
		do_periodic_work(dev);
		dev->periodic_state++;
	}

	if (b43_debug(dev, B43_DBG_PWORK_FAST))
		delay = msecs_to_jiffies(50);
	else if (b43_periodic_ticks_per_15sec(dev) > 1)
		delay = HZ;
	else
		delay = round_jiffies_relative(secs_to_jiffies(15));
	ieee80211_queue_delayed_work(wl->hw, &dev->periodic_work, delay);
}

static void b43_ampdu_kick_work(struct work_struct *work);

static void b43_periodic_tasks_setup(struct b43_wldev *dev)
{
	struct delayed_work *work = &dev->periodic_work;

	dev->periodic_state = 0;
	INIT_DELAYED_WORK(work, b43_periodic_work_handler);
	/* The 1 s tick starts 1 s after the core, as the stock driver's. */
	ieee80211_queue_delayed_work(dev->wl->hw, work,
				     b43_periodic_ticks_per_15sec(dev) > 1 ? HZ : 0);

	INIT_DELAYED_WORK(&dev->ampdu_kick_work, b43_ampdu_kick_work);
}

/* Check if communication with the device works correctly, as brcmsmac's
 * brcms_b_validate_chip_access() and wl do. */
static int b43_validate_chipaccess(struct b43_wldev *dev)
{
	u32 v, expected, backup;

	backup = b43_shm_read32(dev, B43_SHM_SHARED, 0);
	b43_shm_write32(dev, B43_SHM_SHARED, 0, 0xAA5555AA);
	if (b43_shm_read32(dev, B43_SHM_SHARED, 0) != 0xAA5555AA)
		goto error;
	b43_shm_write32(dev, B43_SHM_SHARED, 0, 0x55AAAA55);
	if (b43_shm_read32(dev, B43_SHM_SHARED, 0) != 0x55AAAA55)
		goto error;
	b43_shm_write32(dev, B43_SHM_SHARED, 0, backup);

	if ((dev->dev->core_rev >= 3) && (dev->dev->core_rev <= 10)) {
		/* The 32bit register shadows the two 16bit registers
		 * with update sideeffects. Validate this. */
		b43_write16(dev, B43_MMIO_TSF_CFP_START, 0xAAAA);
		b43_write32(dev, B43_MMIO_TSF_CFP_START, 0xCCCCBBBB);
		if (b43_read16(dev, B43_MMIO_TSF_CFP_START_LOW) != 0xBBBB)
			goto error;
		if (b43_read16(dev, B43_MMIO_TSF_CFP_START_HIGH) != 0xCCCC)
			goto error;
	}
	b43_write32(dev, B43_MMIO_TSF_CFP_START, 0);

	v = b43_read32(dev, B43_MMIO_MACCTL);
	v |= B43_MACCTL_GMODE;
	expected = B43_MACCTL_GMODE | B43_MACCTL_IHR_ENABLED;
	if (b43_is_ac_core(dev))
		expected |= B43_MACCTL_AWAKE;
	if (v != expected)
		goto error;

	return 0;
error:
	b43err(dev->wl, "Failed to validate the chipaccess\n");
	return -ENODEV;
}

static void b43_security_init(struct b43_wldev *dev)
{
	dev->ktp = b43_shm_read16(dev, B43_SHM_SHARED, B43_SHM_SH_KTP);
	/* KTP is a word address, but we address SHM bytewise.
	 * So multiply by two.
	 */
	dev->ktp *= 2;
	/* Number of RCMTA address slots. */
	if (dev->fw.layout.rcmta_count)
		b43_write16(dev, B43_MMIO_RCMTA_COUNT, B43_NR_PAIRWISE_KEYS);
	/* Clear the key memory. */
	b43_clear_keys(dev);
}

#ifdef CONFIG_B43_NEXT_HWRNG
static int b43_rng_read(struct hwrng *rng, void *data, size_t max, bool wait)
{
	struct b43_wl *wl = container_of(rng, struct b43_wl, rng);
	struct b43_wldev *dev;
	int count = -ENODEV;
	u16 val;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (likely(dev && b43_status(dev) >= B43_STAT_INITIALIZED)) {
		val = b43_read16(dev, B43_MMIO_RNG);
		count = min(max, sizeof(val));
		memcpy(data, &val, count);
	}

	return count;
}
#endif /* CONFIG_B43_NEXT_HWRNG */

static void b43_rng_exit(struct b43_wl *wl)
{
#ifdef CONFIG_B43_NEXT_HWRNG
	if (wl->rng_initialized)
		hwrng_unregister(&wl->rng);
#endif /* CONFIG_B43_NEXT_HWRNG */
}

static int b43_rng_init(struct b43_wl *wl)
{
	int err = 0;

#ifdef CONFIG_B43_NEXT_HWRNG
	snprintf(wl->rng_name, ARRAY_SIZE(wl->rng_name),
		 "%s_%s", KBUILD_MODNAME, wiphy_name(wl->hw->wiphy));
	wl->rng.name = wl->rng_name;
	wl->rng.read = b43_rng_read;
	wl->rng_initialized = true;
	err = hwrng_register(&wl->rng);
	if (err) {
		wl->rng_initialized = false;
		b43err(wl, "Failed to register the random "
		       "number generator (%d)\n", err);
	}
#endif /* CONFIG_B43_NEXT_HWRNG */

	return err;
}

static bool b43_tx_pull(struct b43_wldev *dev, bool ofdm_op);
static void b43_ps_release(struct b43_wl *wl);

/* Whether every queued frame has got its TX status. */
static bool b43_tx_empty(struct b43_wldev *dev)
{
	int queue_num;

	for (queue_num = 0; queue_num < B43_QOS_QUEUE_NUM; queue_num++) {
		if (!skb_queue_empty_lockless(&dev->wl->tx_queue[queue_num]))
			return false;
	}
	if (b43_using_pio_transfers(dev))
		return b43_pio_tx_empty(dev);
	return b43_dma_tx_empty(dev) && !b43_ampdu_tx_queued(dev->wl);
}

/* The user's dynamic power save timeout in ms, mac80211's default of 100 ms
 * if unset, or 0 for static power save.
 */
static int b43_ps_timeout(struct b43_wl *wl)
{
	int timeout = ieee80211_vif_to_wdev(wl->vif)->ps_timeout;

	return timeout < 0 ? 100 : timeout;
}

/* The microcode sets the PM bit of each frame from HWPS when it transmits
 * the frame, so take HWPS from the PM bit of frames to the AP: a null frame
 * with PM announces power save, and in dynamic power save any other frame
 * wakes the station up and restarts the timeout. In static power save,
 * frames keep PM and the AP sends a buffered frame after a PS-Poll. Only
 * the N-PHY cores with HT (phy.nphy_ht) run power save.
 */
void b43_tx_update_hwps(struct b43_wldev *dev, struct sk_buff *skb)
{
	struct b43_wl *wl = dev->wl;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
	bool hwps, ps_poll;

	/* TODO: opensource firmware */
	if (!dev->phy.nphy_ht || !b43_is_mode(wl, NL80211_IFTYPE_STATION) ||
	    info->flags & IEEE80211_TX_CTL_INJECTED ||
	    !ether_addr_equal(hdr->addr1, wl->bssid))
		return;
	if (ieee80211_has_pm(hdr->frame_control))
		hwps = true;
	else if (wl->ps_enabled && !b43_ps_timeout(wl))
		hwps = dev->hwps;
	else
		hwps = false;
	if (!hwps) {
		dev->ps = false;
		wl->ps_null_acked = false;
		wl->ps_last = jiffies;
		if (wl->ps_enabled)
			schedule_delayed_work(&wl->ps_work,
				msecs_to_jiffies(b43_ps_timeout(wl)));
	}
	ps_poll = dev->ps_poll || ieee80211_is_pspoll(hdr->frame_control);
	if (hwps == dev->hwps && ps_poll == dev->ps_poll)
		return;
	dev->hwps = hwps;
	dev->ps_poll = ps_poll;
	b43_power_saving_ctl_bits(dev, 0);
}

/* Whether @skb goes out with OFDM or HT modulation */
static bool b43_tx_is_ofdm(struct b43_wldev *dev, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	const struct ieee80211_rate *rate;

	if (info->control.rates[0].flags & IEEE80211_TX_RC_MCS)
		return true;
	rate = ieee80211_get_tx_rate(dev->wl->hw, info);

	return rate && b43_is_ofdm_rate(rate->hw_value);
}

static void b43_tx_work(struct work_struct *work)
{
	struct b43_wl *wl = container_of(work, struct b43_wl, tx_work);
	struct b43_wldev *dev;
	struct sk_buff *skb;
	bool ofdm_seen = false;
	int queue_num;
	int err = 0;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (unlikely(!dev || b43_status(dev) < B43_STAT_STARTED))
		return;

	if (atomic_xchg(&wl->ps_release, 0))
		b43_ps_release(wl);
again:
	for (queue_num = 0; queue_num < B43_QOS_QUEUE_NUM; queue_num++) {
		while (skb_queue_len(&wl->tx_queue[queue_num])) {
			skb = skb_dequeue(&wl->tx_queue[queue_num]);
			b43_tx_update_hwps(dev, skb);
			if (!ofdm_seen && dev->phy.ops->ofdm_tx &&
			    b43_tx_is_ofdm(dev, skb)) {
				dev->phy.ops->ofdm_tx(dev);
				ofdm_seen = true;
			}
			if (b43_using_pio_transfers(dev))
				err = b43_pio_tx(dev, skb);
			else
				err = b43_dma_tx(dev, skb);
			if (err == -ENOSPC) {
				wl->tx_queue_stopped[queue_num] = true;
				b43_stop_queue(dev, queue_num);
				skb_queue_head(&wl->tx_queue[queue_num], skb);
				break;
			}
			if (unlikely(err))
				ieee80211_free_txskb(wl->hw, skb);
			err = 0;
		}

		if (!err)
			wl->tx_queue_stopped[queue_num] = false;
	}
	if (b43_tx_pull(dev, !ofdm_seen && dev->phy.ops->ofdm_tx)) {
		/* The pull stopped before its first OFDM or HT frame. */
		dev->phy.ops->ofdm_tx(dev);
		ofdm_seen = true;
		goto again;
	}

#if B43_DEBUG
	dev->tx_count++;
#endif
}

static void b43_op_tx(struct ieee80211_hw *hw,
		      struct ieee80211_tx_control *control,
		      struct sk_buff *skb)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	u16 skb_queue_mapping;

	if (unlikely(skb->len < 2 + 2 + 6)) {
		/* Too short, this can't be a valid frame. */
		ieee80211_free_txskb(hw, skb);
		return;
	}
	B43_WARN_ON(skb_shinfo(skb)->nr_frags);
	if (unlikely(!b43_tx_rates_ok(wl->current_dev, IEEE80211_SKB_CB(skb)))) {
		const struct ieee80211_tx_rate *r =
			IEEE80211_SKB_CB(skb)->control.rates;

		b43warn(wl, "TX dropped: rate %d flags 0x%x not in the header\n",
			r[0].idx, r[0].flags);
		ieee80211_free_txskb(hw, skb);
		return;
	}

	if (IEEE80211_SKB_CB(skb)->flags & IEEE80211_TX_CTL_SEND_AFTER_DTIM) {
		int slot = b43_mbss_slot(wl, IEEE80211_SKB_CB(skb)->control.vif);

		if (slot >= 0) {
			/* b43_mbss_beacons() sends it. */
			skb_queue_tail(&wl->mbss_bc[slot], skb);
			if (skb_queue_len(&wl->mbss_bc[slot]) > B43_MBSS_BC_MAX) {
				skb = skb_dequeue(&wl->mbss_bc[slot]);
				if (skb)
					ieee80211_free_txskb(hw, skb);
			}
			return;
		}
	}

	skb_queue_mapping = skb_get_queue_mapping(skb);
	skb_queue_tail(&wl->tx_queue[skb_queue_mapping], skb);
	if (!wl->tx_queue_stopped[skb_queue_mapping])
		ieee80211_queue_work(wl->hw, &wl->tx_work);
	else
		b43_stop_queue(wl->current_dev, skb_queue_mapping);
}

/*
 * The AC cores with DMA pull their frames from the mac80211 TX queues, and
 * only while the ring of the access category has room: what does not fit
 * waits in mac80211, which builds A-MSDUs and keeps its fair queueing
 * there, instead of in wl->tx_queue. The other cores keep
 * ieee80211_handle_wake_tx_queue(), which pushes every frame to
 * b43_op_tx().
 */
/*
 * Only full-size MSDUs go into an A-MSDU: with a OnePlus Nord 2 two rooms
 * away, aggregating everything took its uplink from 121 to 85 Mbit/s (the
 * TCP ACKs we send it wait for a partner), aggregating MSDUs of 1000
 * bytes and more kept it (125) and its downlink (172 against 173).
 */
static bool b43_op_can_aggregate_in_amsdu(struct ieee80211_hw *hw,
					  struct sk_buff *head,
					  struct sk_buff *skb)
{
	return skb->len >= 1000;
}

static bool b43_tx_pulls(struct b43_wldev *dev)
{
	return dev && !b43_using_pio_transfers(dev) &&
	       (dev->phy.type == B43_PHYTYPE_AC || b43_ampdu_tx_host(dev));
}

/*
 * A core whose A-MPDUs b43 builds pulls as well, with DMA, as an A-MPDU
 * takes the frames of one station and TID: a TX queue with a block ack
 * session gives one A-MPDU per round (b43_ampdu_tx()) and keeps its place
 * while frames of the session wait in the driver, and the rounds go on
 * while they give frames and the ring has room. A dozing station's queues
 * wait until it wakes up (b43_ampdu_tx_sta_ps()).
 */
static bool b43_tx_pull_asleep(struct ieee80211_txq *txq)
{
	struct b43_ampdu_tx_tid *t;

	if (!txq->sta ||
	    !READ_ONCE(((struct b43_sta *)txq->sta->drv_priv)->asleep))
		return false;
	/* Its TIM bit announces the frames the driver holds for it. */
	t = b43_ampdu_txq(txq);
	if (t && !skb_queue_empty(&t->queue))
		ieee80211_sta_set_buffered(txq->sta, txq->tid, true);
	return true;
}

/*
 * One round over the TX queues of @ac. Returns the number of frames taken,
 * or -EAGAIN if @ofdm_op and the round stopped before it queued an OFDM or
 * HT frame: the ofdm_tx PHY op, which may sleep, wants to run first. A
 * single frame then waits at the head of wl->tx_queue, an A-MPDU in its TX
 * queue.
 */
static int b43_tx_pull_round(struct b43_wldev *dev, int ac, bool ofdm_op)
{
	struct b43_wl *wl = dev->wl;
	struct ieee80211_hw *hw = wl->hw;
	struct b43_ampdu_tx_tid *t;
	struct ieee80211_txq *txq;
	struct sk_buff *skb;
	bool ht = b43_ampdu_tx_host(dev);
	int err, taken = 0;
	bool ofdm = false;

	ieee80211_txq_schedule_start(hw, ac);
	while (b43_dma_tx_room(dev, ac) &&
	       (txq = ieee80211_next_txq(hw, ac))) {
		if (ht && b43_tx_pull_asleep(txq))
			continue;
		t = ht ? b43_ampdu_txq(txq) : NULL;
		if (t && ofdm_op) {
			ieee80211_return_txq(hw, txq,
					     !skb_queue_empty(&t->queue));
			ofdm = true;
			break;
		}
		if (t) {
			taken += b43_ampdu_tx(dev, txq, t);
			ieee80211_return_txq(hw, txq,
					     !skb_queue_empty(&t->queue));
			continue;
		}
		while (b43_dma_tx_room(dev, ac) &&
		       (skb = ieee80211_tx_dequeue(hw, txq))) {
			taken++;
			if (unlikely(skb->len < 2 + 2 + 6 ||
				     !b43_tx_rates_ok(dev,
						      IEEE80211_SKB_CB(skb)))) {
				ieee80211_free_txskb(hw, skb);
				continue;
			}
			if (ofdm_op && b43_tx_is_ofdm(dev, skb)) {
				skb_queue_head(&wl->tx_queue[ac], skb);
				ofdm = true;
				break;
			}
			b43_tx_update_hwps(dev, skb);
			err = b43_dma_tx(dev, skb);
			if (err == -ENOSPC) {
				skb_queue_head(&wl->tx_queue[ac], skb);
				wl->tx_queue_stopped[ac] = true;
				break;
			}
			if (unlikely(err))
				ieee80211_free_txskb(hw, skb);
		}
		ieee80211_return_txq(hw, txq, false);
		if (wl->tx_queue_stopped[ac] || ofdm)
			break;
	}
	ieee80211_txq_schedule_end(hw, ac);
	return ofdm ? -EAGAIN : taken;
}

/*
 * Pull the frames that fit. With @ofdm_op, returns true if it stopped
 * before the first OFDM or HT frame (b43_tx_pull_round()).
 */
static bool b43_tx_pull(struct b43_wldev *dev, bool ofdm_op)
{
	struct b43_wl *wl = dev->wl;
	int ac, taken = 0;

	if (!b43_tx_pulls(dev))
		return false;

	/* ieee80211_tx_dequeue() wants the bottom halves off. */
	local_bh_disable();
	for (ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		do {
			if (wl->tx_queue_stopped[ac] ||
			    skb_queue_len(&wl->tx_queue[ac]))
				break;
			taken = b43_tx_pull_round(dev, ac, ofdm_op);
		} while (b43_ampdu_tx_host(dev) && taken > 0);
		if (taken == -EAGAIN)
			break;
	}
	local_bh_enable();
	return taken == -EAGAIN;
}

/*
 * A frame release for a dozing station, packed into b43_sta::ps_release:
 * the TIDs, the number of frames, U-APSD rather than PS-Poll, and whether
 * mac80211 holds more frames.
 */
#define B43_PS_RELEASE_TIDS		GENMASK(15, 0)
#define B43_PS_RELEASE_FRAMES		GENMASK(23, 16)
#define B43_PS_RELEASE_UAPSD		BIT(24)
#define B43_PS_RELEASE_MORE_DATA	BIT(25)
#define B43_PS_RELEASE_VALID		BIT(31)

/*
 * Release the frames that wait for a dozing station in mac80211's TX
 * queues and in t->queue for a PS-Poll or a U-APSD service period. They
 * go out singly and in order from the VO queue. mac80211 asks from its RX
 * path, which b43 runs outside wl->mutex (b43_rx_deliver()), so the TX work
 * does it, under wl->mutex like the rest of the TX A-MPDU state. mac80211
 * asks for no other release before this one's service period ends.
 */
static void
b43_op_release_buffered_frames(struct ieee80211_hw *hw,
			       struct ieee80211_sta *sta, u16 tids, int nframes,
			       enum ieee80211_frame_release_type reason,
			       bool more_data)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_sta *bsta = (struct b43_sta *)sta->drv_priv;
	struct b43_wldev *dev = READ_ONCE(wl->current_dev);
	u32 req = B43_PS_RELEASE_VALID;

	if (!dev || !b43_ampdu_tx_host(dev))
		return;
	req |= FIELD_PREP(B43_PS_RELEASE_TIDS, tids);
	req |= FIELD_PREP(B43_PS_RELEASE_FRAMES, min(nframes, 255));
	if (reason == IEEE80211_FRAME_RELEASE_UAPSD)
		req |= B43_PS_RELEASE_UAPSD;
	if (more_data)
		req |= B43_PS_RELEASE_MORE_DATA;
	WRITE_ONCE(bsta->ps_release, req);
	atomic_set(&wl->ps_release, 1);
	ieee80211_queue_work(hw, &wl->tx_work);
}

static void b43_ps_release_sta(void *data, struct ieee80211_sta *sta)
{
	struct b43_wl *wl = data;
	struct ieee80211_hw *hw = wl->hw;
	struct b43_sta *bsta = (struct b43_sta *)sta->drv_priv;
	u32 req = xchg(&bsta->ps_release, 0);
	u16 tids = FIELD_GET(B43_PS_RELEASE_TIDS, req);
	int nframes = FIELD_GET(B43_PS_RELEASE_FRAMES, req);
	bool more_data = req & B43_PS_RELEASE_MORE_DATA;
	struct sk_buff_head frames;
	struct ieee80211_tx_info *info;
	struct ieee80211_hdr *hdr;
	struct sk_buff *skb;
	unsigned long count;
	int tid;

	if (!req)
		return;
	__skb_queue_head_init(&frames);
	for (tid = 0; tid < IEEE80211_NUM_TIDS; tid++) {
		struct b43_ampdu_tx_tid *t = &bsta->ampdu_tx[tid];

		if (!(tids & BIT(tid)))
			continue;
		while (nframes) {
			skb = b43_ampdu_tx_dequeue(t);
			if (!skb)
				skb = ieee80211_tx_dequeue(hw, sta->txq[tid]);
			if (!skb)
				break;
			__skb_queue_tail(&frames, skb);
			nframes--;
		}
		if (t->operational && skb_queue_empty(&t->queue))
			ieee80211_sta_set_buffered(sta, tid, false);
		ieee80211_txq_get_depth(sta->txq[tid], &count, NULL);
		if (count || (t->operational && !skb_queue_empty(&t->queue)))
			more_data = true;
	}
	if (skb_queue_empty(&frames)) {
		ieee80211_sta_eosp(sta);
		return;
	}

	skb_queue_walk(&frames, skb) {
		info = IEEE80211_SKB_CB(skb);
		hdr = (struct ieee80211_hdr *)skb->data;
		info->control.flags |= IEEE80211_TX_CTRL_PS_RESPONSE;
		skb_set_queue_mapping(skb, IEEE80211_AC_VO);
		if (!skb_queue_is_last(&frames, skb) || more_data)
			hdr->frame_control |=
				cpu_to_le16(IEEE80211_FCTL_MOREDATA);
		else
			hdr->frame_control &=
				cpu_to_le16(~IEEE80211_FCTL_MOREDATA);
	}
	skb = skb_peek_tail(&frames);
	info = IEEE80211_SKB_CB(skb);
	hdr = (struct ieee80211_hdr *)skb->data;
	info->flags |= IEEE80211_TX_STATUS_EOSP |
		       IEEE80211_TX_CTL_REQ_TX_STATUS;
	if ((req & B43_PS_RELEASE_UAPSD) &&
	    ieee80211_is_data_qos(hdr->frame_control))
		*ieee80211_get_qos_ctl(hdr) |= IEEE80211_QOS_CTL_EOSP;
	while ((skb = __skb_dequeue(&frames)))
		skb_queue_tail(&wl->tx_queue[IEEE80211_AC_VO], skb);
}

/* The releases b43_op_release_buffered_frames() asked for. Called under
 * wl->mutex. */
static void b43_ps_release(struct b43_wl *wl)
{
	/* ieee80211_tx_dequeue() wants the bottom halves off. */
	local_bh_disable();
	ieee80211_iterate_stations_atomic(wl->hw, b43_ps_release_sta, wl);
	local_bh_enable();
}

/* Send a null frame or a PS-Poll to the AP at the lowest rate. */
static void b43_ps_send(struct b43_wl *wl, struct sk_buff *skb, bool pm)
{
	if (!skb)
		return;
	if (pm)
		((struct ieee80211_hdr *)skb->data)->frame_control |=
			cpu_to_le16(IEEE80211_FCTL_PM);
	skb_set_queue_mapping(skb, IEEE80211_AC_VO);
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_USE_MINRATE;
	rcu_read_lock();
	if (ieee80211_tx_prepare_skb(wl->hw, wl->vif, skb,
				     b43_current_band(wl), NULL))
		b43_op_tx(wl->hw, NULL, skb);
	rcu_read_unlock();
}

static void b43_ps_send_null(struct b43_wl *wl, bool pm)
{
	b43_ps_send(wl, ieee80211_nullfunc_get(wl->hw, wl->vif, -1, true), pm);
}

/*
 * BCM4331 (ucode 784) at 2.4 GHz: now and then an A-MPDU gets no TX status
 * and the microcode sends nothing more on its FIFO until a frame goes out
 * on another FIFO. The cause is not known.
 *
 * So while an A-MPDU is out, check every B43_AMPDU_KICK_MS whether any
 * A-MPDU TX status came; if one is pending and none came, send the AP a
 * null frame on VO. Not while dozing (the null frame would wake the station
 * at the AP) and not as an AP, where no stall was seen.
 */
static bool b43_ampdu_kick_wanted(struct b43_wl *wl)
{
	return wl->vif && wl->vif->type == NL80211_IFTYPE_STATION &&
	       wl->vif->cfg.assoc;
}

void b43_ampdu_kick_arm(struct b43_wldev *dev)
{
	if (!b43_ampdu_kick_wanted(dev->wl))
		return;
	ieee80211_queue_delayed_work(dev->wl->hw, &dev->ampdu_kick_work,
				     msecs_to_jiffies(B43_AMPDU_KICK_MS));
}

static void b43_ampdu_kick_work(struct work_struct *work)
{
	struct b43_wldev *dev = container_of(work, struct b43_wldev,
					     ampdu_kick_work.work);
	struct b43_wl *wl = dev->wl;
	struct b43_dmaring *rings[] = {
		dev->dma.tx_ring_AC_BK, dev->dma.tx_ring_AC_BE,
		dev->dma.tx_ring_AC_VI, dev->dma.tx_ring_AC_VO,
	};
	bool pending = false, stuck = false;
	unsigned int i;

	guard(mutex)(&wl->mutex);
	if (b43_status(dev) < B43_STAT_STARTED ||
	    b43_using_pio_transfers(dev) || !b43_ampdu_kick_wanted(wl))
		return;
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		struct b43_dmaring *ring = rings[i];

		if (!ring)
			continue;
		if (ring->ampdu_pending) {
			pending = true;
			if (ring->ampdu_done == ring->ampdu_done_seen)
				stuck = true;
		}
		ring->ampdu_done_seen = ring->ampdu_done;
	}
	if (stuck && !dev->ps) {
		b43dbg(wl, "A-MPDU TX status overdue, a null frame on VO\n");
		b43_ps_send_null(wl, false);
	}
	if (pending)
		b43_ampdu_kick_arm(dev);
}

/* The AP has acknowledged the null frame with PM=1: doze. */
static void b43_ps_doze(struct b43_wldev *dev)
{
	struct ieee80211_vif *vif = dev->wl->vif;

	dev->wl->ps_null_acked = false;
	dev->ps = true;
	dev->ps_tbtt = false;
	dev->ps_poll = false;
	if (vif->bss_conf.beacon_int)
		b43_set_sta_tbtt(dev, vif->bss_conf.beacon_int);
	b43_power_saving_ctl_bits(dev, 0);
}

/* mac80211 leaves power save to b43 (SUPPORTS_DYNAMIC_PS), which runs it
 * like mac80211's software power save: after the dynamic timeout without
 * frames to or from the AP, or at once in static power save, a null frame
 * with PM=1 announces power save, and the microcode dozes once the AP has
 * acknowledged it.
 */
static void b43_ps_work(struct work_struct *work)
{
	struct b43_wl *wl = container_of(work, struct b43_wl, ps_work.work);
	struct b43_wldev *dev;
	unsigned long idle;
	int timeout;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (!dev || b43_status(dev) < B43_STAT_STARTED || !wl->ps_enabled ||
	    wl->ps_scanning || dev->ps)
		return;
	if (wl->ps_null_acked && dev->hwps) {
		b43_ps_doze(dev);
		return;
	}
	timeout = b43_ps_timeout(wl);
	idle = wl->ps_last + msecs_to_jiffies(timeout);
	if (time_before(jiffies, idle)) {
		schedule_delayed_work(&wl->ps_work, idle - jiffies);
		return;
	}
	if (!b43_tx_empty(dev)) {
		schedule_delayed_work(&wl->ps_work,
				      msecs_to_jiffies(max(timeout, 10)));
		return;
	}
	b43_ps_send_null(wl, true);
	/* Its TX status reschedules this, unless the frame is dropped. */
	schedule_delayed_work(&wl->ps_work, msecs_to_jiffies(max(timeout, 10)));
}

/* The TX status of a null frame with PM=1 to the AP, unless a frame with
 * PM=0 followed it.
 */
void b43_ps_tx_status(struct b43_wldev *dev, struct sk_buff *skb, bool acked)
{
	struct b43_wl *wl = dev->wl;
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;

	if (!wl->ps_enabled || wl->ps_scanning ||
	    IEEE80211_SKB_CB(skb)->flags & IEEE80211_TX_CTL_INJECTED ||
	    !ieee80211_is_any_nullfunc(hdr->frame_control) ||
	    !ieee80211_has_pm(hdr->frame_control) ||
	    !ether_addr_equal(hdr->addr1, wl->bssid))
		return;
	wl->ps_null_acked = acked && dev->hwps;
	/* Doze, or try again after the timeout. */
	mod_delayed_work(system_percpu_wq, &wl->ps_work, acked ? 0 :
			 msecs_to_jiffies(max(b43_ps_timeout(wl), 10)));
}

/* Called for frames from the AP while power save is enabled. In power save
 * the TSF follows the AP's from the first beacon after association, which
 * may come after power save started. When the TSF jumps, the timer start
 * does not follow if it is more than 2^31 us behind the new TSF, and
 * otherwise moves to a multiple of the interval in the low 32 bits of the
 * TSF only. So check it once a beacon has updated the TSF. A beacon whose
 * TIM has the station's bit wakes the station up in dynamic power save and
 * sends a PS-Poll in static power save, as does a buffered frame with More
 * Data. A frame to this station answers a PS-Poll, and the next beacon ends
 * the wait for an answer. Unicast data restarts the dynamic timeout.
 */
void b43_ps_rx(struct b43_wldev *dev, struct sk_buff *skb)
{
	struct b43_wl *wl = dev->wl;
	struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)skb->data;
	struct ieee80211_vif *vif = wl->vif;
	__le16 fc = mgmt->frame_control;
	bool held = !dev->ps_tbtt || dev->ps_poll;
	bool poll = false;
	const struct element *tim;
	int len;

	if (ieee80211_is_beacon(fc)) {
		len = skb->len - FCS_LEN -
		      offsetof(struct ieee80211_mgmt, u.beacon.variable);
		if (!dev->ps || len < 0)
			return;
		if (vif->bss_conf.beacon_int &&
		    b43_read32(dev, B43_MMIO_TSF_CFP_START) !=
		    b43_sta_next_tbtt(dev, vif->bss_conf.beacon_int))
			b43_set_sta_tbtt(dev, vif->bss_conf.beacon_int);
		dev->ps_tbtt = true;
		dev->ps_poll = false;
		tim = cfg80211_find_elem(WLAN_EID_TIM, mgmt->u.beacon.variable,
					 len);
		if (tim && ieee80211_check_tim((const void *)tim->data,
					       tim->datalen, vif->cfg.aid,
					       false)) {
			if (b43_ps_timeout(wl)) {
				dev->ps = false;
				b43_power_saving_ctl_bits(dev, 0);
				b43_ps_send_null(wl, false);
				return;
			}
			poll = true;
		}
	} else if (ether_addr_equal(mgmt->da, vif->addr)) {
		if (!ieee80211_has_morefrags(fc))
			dev->ps_poll = false;
		if (ieee80211_is_data(fc)) {
			wl->ps_last = jiffies;
			if (!dev->ps)
				schedule_delayed_work(&wl->ps_work,
					msecs_to_jiffies(b43_ps_timeout(wl)));
			poll = dev->ps && ieee80211_has_moredata(fc) &&
			       !b43_ps_timeout(wl);
		}
	}
	if (held != (!dev->ps_tbtt || dev->ps_poll))
		b43_power_saving_ctl_bits(dev, 0);
	if (poll)
		b43_ps_send(wl, ieee80211_pspoll_get(wl->hw, vif), true);
}

/* mac80211 allows power save while associated, with power save enabled. */
static void b43_ps_update(struct b43_wldev *dev, bool enabled)
{
	struct b43_wl *wl = dev->wl;

	wl->ps_enabled = enabled;
	wl->ps_null_acked = false;
	if (enabled) {
		wl->ps_last = jiffies;
		schedule_delayed_work(&wl->ps_work, 0);
		return;
	}
	cancel_delayed_work(&wl->ps_work);
	dev->ps = false;
	/* The AP would keep buffering until the station next transmits. */
	if (dev->hwps && wl->vif->cfg.assoc)
		b43_ps_send_null(wl, false);
	else
		dev->hwps = false;
	b43_power_saving_ctl_bits(dev, 0);
}

static void b43_op_wake_tx_queue(struct ieee80211_hw *hw,
				 struct ieee80211_txq *txq)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);

	if (b43_tx_pulls(READ_ONCE(wl->current_dev)))
		ieee80211_queue_work(hw, &wl->tx_work);
	else
		ieee80211_handle_wake_tx_queue(hw, txq);
}

static void b43_qos_params_upload(struct b43_wldev *dev,
				  const struct ieee80211_tx_queue_params *p,
				  u16 shm_offset)
{
	u16 params[B43_NR_QOSPARAMS] = {};
	int bslots, tmp;
	unsigned int i;

	if (!dev->qos_enabled)
		return;

	bslots = b43_read16(dev, B43_MMIO_RNG) & p->cw_min;

	params[B43_QOSPARAM_TXOP] = p->txop * 32;
	params[B43_QOSPARAM_CWMIN] = p->cw_min;
	params[B43_QOSPARAM_CWMAX] = p->cw_max;
	params[B43_QOSPARAM_CWCUR] = p->cw_min;
	params[B43_QOSPARAM_AIFS] = p->aifs;
	params[B43_QOSPARAM_BSLOTS] = bslots;
	params[B43_QOSPARAM_REGGAP] = bslots + p->aifs;

	for (i = 0; i < ARRAY_SIZE(params); i++) {
		if (i == B43_QOSPARAM_STATUS) {
			tmp = b43_shm_read16(dev, B43_SHM_SHARED,
					     shm_offset + (i * 2));
			/* Mark the parameters as updated. */
			tmp |= 0x100;
			b43_shm_write16(dev, B43_SHM_SHARED,
					shm_offset + (i * 2),
					tmp);
		} else {
			b43_shm_write16(dev, B43_SHM_SHARED,
					shm_offset + (i * 2),
					params[i]);
		}
	}
}

/* Mapping of mac80211 queue numbers to b43 QoS SHM offsets. */
static const u16 b43_qos_shm_offsets[] = {
	/* [mac80211-queue-nr] = SHM_OFFSET, */
	[0] = B43_QOS_VOICE,
	[1] = B43_QOS_VIDEO,
	[2] = B43_QOS_BESTEFFORT,
	[3] = B43_QOS_BACKGROUND,
};

/* Update all QOS parameters in hardware. */
static void b43_qos_upload_all(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;
	struct b43_qos_params *params;
	unsigned int i;

	if (!dev->qos_enabled)
		return;

	BUILD_BUG_ON(ARRAY_SIZE(b43_qos_shm_offsets) !=
		     ARRAY_SIZE(wl->qos_params));

	b43_mac_suspend(dev);
	for (i = 0; i < ARRAY_SIZE(wl->qos_params); i++) {
		params = &(wl->qos_params[i]);
		b43_qos_params_upload(dev, &(params->p),
				      b43_qos_shm_offsets[i]);
	}
	b43_mac_enable(dev);
}

static void b43_qos_clear(struct b43_wl *wl)
{
	struct b43_qos_params *params;
	unsigned int i;

	/* Initialize QoS parameters to sane defaults. */

	BUILD_BUG_ON(ARRAY_SIZE(b43_qos_shm_offsets) !=
		     ARRAY_SIZE(wl->qos_params));

	for (i = 0; i < ARRAY_SIZE(wl->qos_params); i++) {
		params = &(wl->qos_params[i]);

		switch (b43_qos_shm_offsets[i]) {
		case B43_QOS_VOICE:
			params->p.txop = 0;
			params->p.aifs = 2;
			params->p.cw_min = 0x0001;
			params->p.cw_max = 0x0001;
			break;
		case B43_QOS_VIDEO:
			params->p.txop = 0;
			params->p.aifs = 2;
			params->p.cw_min = 0x0001;
			params->p.cw_max = 0x0001;
			break;
		case B43_QOS_BESTEFFORT:
			params->p.txop = 0;
			params->p.aifs = 3;
			params->p.cw_min = 0x0001;
			params->p.cw_max = 0x03FF;
			break;
		case B43_QOS_BACKGROUND:
			params->p.txop = 0;
			params->p.aifs = 7;
			params->p.cw_min = 0x0001;
			params->p.cw_max = 0x03FF;
			break;
		default:
			B43_WARN_ON(1);
		}
	}
}

/* Initialize the core's QOS capabilities */
static void b43_qos_init(struct b43_wldev *dev)
{
	if (!dev->qos_enabled) {
		/* Disable QOS support. */
		b43_hf_write(dev, b43_hf_read(dev) & ~B43_HF_EDCF);
		b43_write16(dev, B43_MMIO_IFSCTL,
			    b43_read16(dev, B43_MMIO_IFSCTL)
			    & ~B43_MMIO_IFSCTL_USE_EDCF);
		b43dbg(dev->wl, "QoS disabled\n");
		return;
	}

	/* Upload the current QOS parameters. */
	b43_qos_upload_all(dev);

	/* Enable QOS support. */
	b43_hf_write(dev, b43_hf_read(dev) | B43_HF_EDCF);
	b43_write16(dev, B43_MMIO_IFSCTL,
		    b43_read16(dev, B43_MMIO_IFSCTL)
		    | B43_MMIO_IFSCTL_USE_EDCF);
	b43dbg(dev->wl, "QoS enabled\n");
}

static int b43_op_conf_tx(struct ieee80211_hw *hw,
			  struct ieee80211_vif *vif,
			  unsigned int link_id, u16 _queue,
			  const struct ieee80211_tx_queue_params *params)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;
	unsigned int queue = (unsigned int)_queue;

	if (queue >= ARRAY_SIZE(wl->qos_params)) {
		/* Queue not available or don't support setting
		 * params on this queue. Return success to not
		 * confuse mac80211. */
		return 0;
	}
	BUILD_BUG_ON(ARRAY_SIZE(b43_qos_shm_offsets) !=
		     ARRAY_SIZE(wl->qos_params));

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (unlikely(!dev || (b43_status(dev) < B43_STAT_INITIALIZED)))
		return -ENODEV;

	memcpy(&(wl->qos_params[queue].p), params, sizeof(*params));
	b43_mac_suspend(dev);
	b43_qos_params_upload(dev, &(wl->qos_params[queue].p),
			      b43_qos_shm_offsets[queue]);
	b43_mac_enable(dev);

	return 0;
}

static int b43_op_get_stats(struct ieee80211_hw *hw,
			    struct ieee80211_low_level_stats *stats)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (dev && dev->phy.nphy_ht && b43_status(dev) >= B43_STAT_INITIALIZED)
		b43_macstat_update(dev, true);
	memcpy(stats, &wl->ieee_stats, sizeof(*stats));

	return 0;
}

static u64 b43_op_get_tsf(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;
	u64 tsf;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;

	if (dev && (b43_status(dev) >= B43_STAT_INITIALIZED))
		b43_tsf_read(dev, &tsf);
	else
		tsf = 0;

	return tsf;
}

static void b43_op_set_tsf(struct ieee80211_hw *hw,
			   struct ieee80211_vif *vif, u64 tsf)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;

	if (dev && (b43_status(dev) >= B43_STAT_INITIALIZED))
		b43_tsf_write(dev, tsf);
}

static const char *band_to_string(enum nl80211_band band)
{
	switch (band) {
	case NL80211_BAND_5GHZ:
		return "5";
	case NL80211_BAND_2GHZ:
		return "2.4";
	default:
		break;
	}
	B43_WARN_ON(1);
	return "";
}

/*
 * A band change on the AC PHY, with the MAC suspended by b43_op_config(),
 * after the core's GMODE and the band initvals that b43_switch_band() writes
 * for every PHY. The stock driver crosses bands in place too, without a core
 * reset or a microcode load, but runs only its PHY band setup (the
 * MacBookAir6,1's wl, wl-firstload-20260926-190438.trace.xz). The port's PHY
 * has no step that rebuilds the other band's tables on a running PHY, so it
 * gets a full init, as a core init on that band gives it, and the slot time
 * the band's default until mac80211 sets the BSS's. DMA, interrupts and keys
 * stay; b43_op_config() then tunes the channel as after a core init.
 */
static int b43_ac_switch_band(struct b43_wldev *dev, bool gmode)
{
	struct b43_phy *phy = &dev->phy;
	int err;

	b43_macctl_maskset(dev, ~B43_MACCTL_GMODE,
			   gmode ? B43_MACCTL_GMODE : 0);
	phy->ops->prepare_structs(dev);
	phy->do_full_init = true;
	err = b43_phy_init(dev);
	if (err)
		return err;
	memset(&dev->tuned_chandef, 0, sizeof(dev->tuned_chandef));

	if (gmode)
		b43_short_slot_timing_disable(dev);
	else
		b43_short_slot_timing_enable(dev);
	return 0;
}

/* Expects wl->mutex locked */
static int b43_switch_band(struct b43_wldev *dev,
			   struct ieee80211_channel *chan)
{
	struct b43_phy *phy = &dev->phy;
	bool gmode;
	u32 tmp;

	switch (chan->band) {
	case NL80211_BAND_5GHZ:
		gmode = false;
		break;
	case NL80211_BAND_2GHZ:
		gmode = true;
		break;
	default:
		B43_WARN_ON(1);
		return -EINVAL;
	}

	if (!((gmode && phy->supports_2ghz) ||
	      (!gmode && phy->supports_5ghz))) {
		b43err(dev->wl, "This device doesn't support %s-GHz band\n",
		       band_to_string(chan->band));
		return -ENODEV;
	}

	if (!!phy->gmode == !!gmode) {
		/* This device is already running. */
		return 0;
	}

	b43dbg(dev->wl, "Switching to %s GHz band\n",
	       band_to_string(chan->band));

	/* Some new devices don't need disabling radio for band switching */
	if (!(phy->type == B43_PHYTYPE_N && phy->rev >= 3))
		b43_software_rfkill(dev, true);

	phy->gmode = gmode;
	b43_phy_put_into_reset(dev);
	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOCTL);
		if (gmode)
			tmp |= B43_BCMA_IOCTL_GMODE;
		else
			tmp &= ~B43_BCMA_IOCTL_GMODE;
		bcmn_awrite32(dev->dev->bdev, BCMN_IOCTL, tmp);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSLOW);
		if (gmode)
			tmp |= B43_TMSLOW_GMODE;
		else
			tmp &= ~B43_TMSLOW_GMODE;
		ssbn_write32(dev->dev->sdev, SSBN_TMSLOW, tmp);
		break;
#endif
	}
	b43_phy_take_out_of_reset(dev);

	b43_bsinit(dev);

	if (phy->type == B43_PHYTYPE_AC)
		return b43_ac_switch_band(dev, gmode);
	/*
	 * The HT-PHY's tables do not survive the PHY reset above: without
	 * a full init its tables stay at their reset values on the new band,
	 * table 9 among them (at 5 GHz an Apple BCM4331 then reports every
	 * frame about 26 dB weaker).
	 */
	if (phy->type == B43_PHYTYPE_HT)
		phy->do_full_init = true;
	b43_phy_init(dev);

	return 0;
}

static void b43_set_beacon_listen_interval(struct b43_wldev *dev, u16 interval)
{
	interval = min_t(u16, interval, (u16)0xFF);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_BCN_LI, interval);
}

/* Expects wl->mutex locked. Change the N-PHY or LCN40-PHY bandwidth with a
 * PHY reset and initialise the PHY again.
 */
static int b43_switch_bandwidth(struct b43_wldev *dev)
{
#ifdef CONFIG_B43_NEXT_BCMA
	u32 bits = b43_is_40mhz(dev) ? B43_BCMA_IOCTL_PHY_BW_40MHZ :
				       B43_BCMA_IOCTL_PHY_BW_20MHZ;
	int err;

	if (dev->dev->bus_type != B43_BUS_BCMA ||
	    (dev->phy.type != B43_PHYTYPE_N &&
	     dev->phy.type != B43_PHYTYPE_LCN40))
		return 0;
	if ((dev->phy.bw_clkbits ?: B43_BCMA_IOCTL_PHY_BW_20MHZ) == bits)
		return 0;

	b43_edcrs_set(dev);
	b43dbg(dev->wl, "Switching to %u MHz\n", b43_is_40mhz(dev) ? 40 : 20);
	/* The LCN40-PHY's init resets the PHY with the width, as wl's up */
	if (dev->phy.type == B43_PHYTYPE_N) {
		b43_phy_bw_clk_set(dev, bits);
		b43_bcma_phy_reset(dev);
	}
	err = b43_phy_init(dev);
	if (!err && b43_phy_init_tunes(dev))
		dev->tuned_chandef = *dev->phy.chandef;
	return err;
#else
	return 0;
#endif
}

/*
 * HT-PHY: the receiver locks onto any CCK frame it detects, also a weak
 * one of a distant BSS, and stays on it to its end: a 1 Mbit/s broadcast
 * of 200 bytes keeps it deaf for 2 ms, and a much stronger frame of our
 * own BSS that starts meanwhile is lost. Turn CCK reception off as an AP
 * when nothing of the BSS is sent in CCK: no basic rate is CCK, and no
 * peer supports a CCK rate. mac80211 sends management frames and EAPOL to
 * a peer at the lowest rate it supports, not at a basic rate, and a CCK
 * frame is answered in CCK. A station is added with the mandatory rates,
 * CCK ones among them, and keeps them until it associates. Keep CCK
 * reception while scanning, as other APs beacon at 1 Mbit/s, and while a
 * monitor interface is up. Not as a station: what its AP sends in CCK is up
 * to the AP, whatever rates it announces.
 */
struct b43_cck_peers {
	/* A station that changes state, counted as @present says */
	struct ieee80211_sta *sta;
	u32 cck;
	bool found;
};

static void b43_cck_peers_iter(void *data, struct ieee80211_sta *sta)
{
	struct b43_cck_peers *peers = data;

	if (sta != peers->sta &&
	    (sta->deflink.supp_rates[NL80211_BAND_2GHZ] & peers->cck))
		peers->found = true;
}

/*
 * Update the CCK reception for the stations known. @sta, if not NULL,
 * changes state: it counts if @present, and not if it is being removed.
 */
static void b43_update_cck_rx(struct b43_wldev *dev, struct ieee80211_sta *sta,
			      bool present)
{
	struct b43_wl *wl = dev->wl;
	struct ieee80211_vif *vif = wl->vif;
	struct ieee80211_supported_band *sband;
	struct b43_cck_peers peers = { .sta = sta };
	bool on = true;
	int i;

	if (dev->phy.type != B43_PHYTYPE_HT)
		return;

	/* At 5 GHz the PHY receives no CCK whatever is set */
	if (vif && !wl->radiotap_enabled && !wl->cck_scanning &&
	    b43_current_band(wl) == NL80211_BAND_2GHZ &&
	    vif->bss_conf.basic_rates &&
	    vif->type == NL80211_IFTYPE_AP) {
		sband = wl->hw->wiphy->bands[NL80211_BAND_2GHZ];
		for (i = 0; sband && i < sband->n_bitrates; i++)
			if (b43_is_cck_rate(sband->bitrates[i].hw_value))
				peers.cck |= BIT(i);

		ieee80211_iterate_stations_atomic(wl->hw, b43_cck_peers_iter,
						  &peers);
		on = (vif->bss_conf.basic_rates & peers.cck) || peers.found ||
		     (sta && present &&
		      (sta->deflink.supp_rates[NL80211_BAND_2GHZ] & peers.cck));
	}
	b43_phy_ht_set_cck_rx(dev, on);
}

/* Write the short and long frame retry limit values. */
static void b43_set_retry_limits(struct b43_wldev *dev,
				 unsigned int short_retry,
				 unsigned int long_retry)
{
	/* The retry limit is a 4-bit counter. Enforce this to avoid overflowing
	 * the chip-internal counter. */
	short_retry = min(short_retry, (unsigned int)0xF);
	long_retry = min(long_retry, (unsigned int)0xF);

	b43_shm_write16(dev, B43_SHM_SCRATCH, B43_SHM_SC_SRLIMIT,
			short_retry);
	b43_shm_write16(dev, B43_SHM_SCRATCH, B43_SHM_SC_LRLIMIT,
			long_retry);
}

/*
 * mac80211 runs the channel availability check, and the driver learns that it
 * is over when beaconing is enabled: after the check mac80211 releases the
 * channel, and start_ap tunes it again before it enables the beacon. So an AP
 * on a channel with the radar duty may not transmit until it beacons,
 * whichever of the two tunes this is.
 *
 * Not conf->radar_enabled: without channel contexts it is not set on the
 * config call that tunes the channel. mac80211 creates the context with it
 * off, tunes, and turns it on after without a config call (see
 * b43_phy_ac_radar_work()); on the RT-AC66U B1 every config call through a
 * check read it 0, so the gate never closed: MACCTL kept B43_MACCTL_AP and
 * the transmitting calibrations ran on the radar channel.
 */
static bool b43_ac_cac_needed(struct b43_wl *wl,
			      const struct ieee80211_conf *conf)
{
	return (conf->chandef.chan->flags & IEEE80211_CHAN_RADAR) &&
	       b43_is_mode(wl, NL80211_IFTYPE_AP) &&
	       !b43_beaconing(wl);
}

/*
 * Whether the radio is tuned to the AP's own channel and not to one of a
 * software scan's. b43 has no hw_scan, and mac80211 lets an AP on a channel
 * with the radar duty scan: each scan channel is a config call with that
 * channel, the DFS ones (ch 56-64, 100-140 seen from ch 52) included. Armed
 * there, the detector took in the scan channel's pulses (its FIFOs fill
 * during the dwell), and a match would have been reported as a radar on the
 * AP's channel. The tune back to the AP's channel at the end of the scan is a
 * config call too, and arms it again.
 *
 * The AP's channel is already in bss_conf.chanreq when the availability check
 * tunes it: mac80211 updates the link's chanreq before it assigns the channel
 * context (_ieee80211_link_use_channel()).
 */
static bool b43_ac_on_ap_channel(struct b43_wl *wl,
				 const struct ieee80211_conf *conf)
{
	return wl->vif &&
	       wl->vif->bss_conf.chanreq.oper.chan == conf->chandef.chan;
}

/*
 * Whether the AP on this channel detects radars: built with CONFIG_B43_NEXT_DFS,
 * an AP, on its own channel (b43_ac_on_ap_channel()) with the radar duty, at
 * 20, 40 or 80 MHz, the widths the detector setup is traced at
 * (b43_phy_ac_radar_arm()) and the ones b43_if_comb_dfs lets cfg80211 check
 * radars on.
 */
static bool b43_ac_radar_arm_wanted(struct b43_wl *wl,
				    const struct ieee80211_conf *conf)
{
	switch (conf->chandef.width) {
	case NL80211_CHAN_WIDTH_20_NOHT:
	case NL80211_CHAN_WIDTH_20:
	case NL80211_CHAN_WIDTH_40:
	case NL80211_CHAN_WIDTH_80:
		break;
	default:
		return false;
	}
	return IS_ENABLED(CONFIG_B43_NEXT_DFS) &&
	       (conf->chandef.chan->flags & IEEE80211_CHAN_RADAR) &&
	       b43_is_mode(wl, NL80211_IFTYPE_AP) &&
	       b43_ac_on_ap_channel(wl, conf);
}

/*
 * Whether this config call needs the radio retuned, on a PHY that retunes
 * with a later init (b43_phy_recycle()). mac80211 passes
 * IEEE80211_CONF_CHANGE_CHANNEL also when only radar_enabled changes, and
 * around a channel availability check it releases the channel -- 20 MHz
 * without HT on the same primary -- and tunes it again for start_ap. A
 * retune is a full channel setup with its calibrations, and none of these
 * calls needs one: the radio stays where it is, and nothing transmits while
 * nothing beacons. With OpenWrt's backports 7.2 (RT-AC66U B1, ch 52/80) the
 * release after the check goes to mac80211's default chandef instead, ch 36,
 * which is a retune, and start_ap retunes ch 52.
 */
static bool b43_retune_needed(struct b43_wldev *dev,
			      const struct cfg80211_chan_def *def)
{
	const struct cfg80211_chan_def *cur = &dev->tuned_chandef;

	if (!cur->chan)
		return true;
	if (cfg80211_chandef_identical(cur, def))
		return false;
	return !(def->chan == cur->chan &&
		 def->width == NL80211_CHAN_WIDTH_20_NOHT &&
		 !b43_beaconing(dev->wl));
}

/*
 * Whether the PHY's stock driver changes channel only through a down and an
 * up, which b43 replays on a running core as a later init
 * (b43_phy_recycle()): wl on the AC-PHY and on the HT-PHY.
 */
static bool b43_phy_recycles(struct b43_wldev *dev)
{
	return dev->phy.type == B43_PHYTYPE_AC ||
	       dev->phy.type == B43_PHYTYPE_HT;
}

/*
 * A channel change on a running interface of b43_phy_recycles(): the
 * stock driver's down and up, for the PHY. The up's core resets, ucode
 * load and PLL setup are left out: the PLL words are the same on every
 * channel of every capture. The PHY's state is kept: op_prepare_structs()
 * goes with the core reset of b43_wireless_core_init(), which clears the
 * hardware state the PHY tracks, and here nothing is reset.
 * phy->do_full_init stays false, so b43_phy_init() takes the later path.
 * The radio goes off as at the down; b43_phy_init() turns the HT-PHY's
 * off itself.
 *
 * A failed b43_phy_init() leaves the radio off and asks for a full init,
 * which a running core cannot take; the controller restart gives it one.
 */
static int b43_phy_recycle(struct b43_wldev *dev)
{
	int err;

	if (dev->phy.type != B43_PHYTYPE_HT)
		b43_software_rfkill(dev, true);
	err = b43_phy_init(dev);
	if (err)
		b43_controller_restart(dev, "PHY cycle failed");
	return err;
}

/*
 * The channel availability check mutes the MAC, so that the BSS neither
 * transmits nor answers on a channel it may not use yet. Three things, in the
 * order the stock driver writes them at the bus:
 *
 *  - the TX FIFOs are suspended, 1, 3, 0, 2, 4, and resumed in the same order;
 *    on the way in MACCONTROL is read before each;
 *  - the station row of the address match table is cleared, address and
 *    flags, and written again with both;
 *  - MACCONTROL does not carry B43_MACCTL_AP. b43_adjust_opmode() keeps
 *    it clear while the check is pending, the opening sets it.
 */
static void b43_ac_cac_match_gate(struct b43_wldev *dev, bool open)
{
	struct b43_dmaring *fifo[] = {
		dev->dma.tx_ring_AC_BE, dev->dma.tx_ring_AC_VO,
		dev->dma.tx_ring_AC_BK, dev->dma.tx_ring_AC_VI,
		dev->dma.tx_ring_mcast,
	};
	bool ap = b43_is_mode(dev->wl, NL80211_IFTYPE_AP);
	bool read = false;
	u32 macctl = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(fifo); i++) {
		if (b43_using_pio_transfers(dev) || !fifo[i])
			break;
		if (open) {
			fifo[i]->ops->tx_resume(fifo[i]);
			continue;
		}
		macctl = b43_read32(dev, B43_MMIO_MACCTL);
		read = true;
		fifo[i]->ops->tx_suspend(fifo[i]);
	}
	if (b43_amt_wide(dev))
		b43_amt_write(dev, B43_AMT_SELF,
			      open ? dev->wl->mac_addr : NULL,
			      open ? B43_AMT_F_SELF : 0);
	if (open) {
		if (ap)
			b43_macctl_maskset(dev, ~0, B43_MACCTL_AP);
		if (dev->phy.ops->channel_calibrate) {
			b43_mac_suspend(dev);
			dev->phy.ops->channel_calibrate(dev, true);
		}
		return;
	}
	/* The interface may have come up before the check started. */
	if (!read)
		macctl = b43_read32(dev, B43_MMIO_MACCTL);
	if (macctl & B43_MACCTL_AP)
		b43_macctl_maskset(dev, ~B43_MACCTL_AP, 0);
}

static int b43_op_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = wl->current_dev;
	struct b43_phy *phy = &dev->phy;
	struct ieee80211_conf *conf = &hw->conf;
	bool ac = phy->type == B43_PHYTYPE_AC;
	bool recycles = b43_phy_recycles(dev);
	bool tracks = recycles || b43_phy_init_tunes(dev);
	bool cac_was = dev->cac_pending;
	bool retune = true;
	bool switched = false;
	int antenna;
	int err = 0;

	guard(mutex)(&wl->mutex);
	b43_mac_suspend(dev);

	/* With a listen interval the BCM43227's microcode listened to every
	 * fifth beacon only in power save. */
	if (changed & IEEE80211_CONF_CHANGE_LISTEN_INTERVAL &&
	    !dev->phy.nphy_ht)
		b43_set_beacon_listen_interval(dev, conf->listen_interval);

	if (changed & IEEE80211_CONF_CHANGE_CHANNEL) {
		phy->chandef = &conf->chandef;
		phy->channel = conf->chandef.chan->hw_value;

		/* Switch the band (if necessary). */
		err = b43_switch_band(dev, conf->chandef.chan);
		if (err)
			goto out_mac_enable;
		err = b43_switch_bandwidth(dev);
		if (err)
			goto out_mac_enable;

		/*
		 * The check state is settled before the switch, which reads
		 * it. A retune starts from the new channel's own state; on the
		 * same channel only beaconing ends the check, in
		 * b43_op_bss_info_changed(), and the release in between leaves
		 * it as it is.
		 */
		if (tracks)
			retune = b43_retune_needed(dev, &conf->chandef);
		if (ac) {
			bool cac = b43_ac_cac_needed(wl, conf);

			if (cac || retune)
				dev->cac_pending = cac;
			/*
			 * With the tune only: a release on the same primary is
			 * no retune and leaves the detector as it is. A release
			 * to another channel disarms it, and start_ap's retune
			 * arms it again.
			 */
			if (retune)
				dev->radar_arm =
					b43_ac_radar_arm_wanted(wl, conf);
		}

		if (retune) {
			/* Switch to the requested channel.
			 * The firmware takes care of races with the TX handler.
			 */
			if (recycles && dev->tuned_chandef.chan) {
				err = b43_phy_recycle(dev);
				if (err)
					goto out_mac_enable;
			} else {
				b43_switch_channel(dev, phy->channel);
			}
			switched = true;
			if (tracks)
				dev->tuned_chandef = conf->chandef;
			if (ac)
				b43_txbf_update_slots(dev);
		}

		if (ac && dev->cac_pending != cac_was)
			b43_ac_cac_match_gate(dev, !dev->cac_pending);
	}

	if (changed & IEEE80211_CONF_CHANGE_RETRY_LIMITS)
		b43_set_retry_limits(dev, conf->short_frame_max_tx_count,
					  conf->long_frame_max_tx_count);
	/* Power save follows vif->cfg.ps (b43_ps_update()). */
	changed &= ~(IEEE80211_CONF_CHANGE_RETRY_LIMITS |
		     IEEE80211_CONF_CHANGE_PS);
	if (!changed)
		goto out_mac_enable;

	dev->wl->radiotap_enabled = !!(conf->flags & IEEE80211_CONF_MONITOR);
	b43_update_cck_rx(dev, NULL, false);

	/*
	 * Adjust the desired TX power level. After an AC-PHY switch the
	 * adjust also rewrites the beacon's PHY control word 1, which the down
	 * of b43_phy_recycle() left with the previous channel's subband.
	 */
	b43_update_txpower(dev, ac && switched);

	/* Antennas for RX and management frame TX. */
	antenna = B43_ANTENNA_DEFAULT;
	b43_mgmtframe_txantenna(dev, antenna);
	antenna = B43_ANTENNA_DEFAULT;
	if (phy->ops->set_rx_antenna)
		phy->ops->set_rx_antenna(dev, antenna);

	if (wl->radio_enabled != phy->radio_on) {
		if (wl->radio_enabled) {
			b43_software_rfkill(dev, false);
			b43info(dev->wl, "Radio turned on by software\n");
			if (!dev->radio_hw_enable) {
				b43info(dev->wl, "The hardware RF-kill button "
					"still turns the radio physically off. "
					"Press the button to turn it on.\n");
			}
		} else {
			b43_software_rfkill(dev, true);
			b43info(dev->wl, "Radio turned off by software\n");
		}
	}

out_mac_enable:
	if (switched && phy->ops->channel_calibrate &&
	    !(conf->flags & IEEE80211_CONF_OFFCHANNEL))
		phy->ops->channel_calibrate(dev, false);
	else
		b43_mac_enable(dev);

	return err;
}

/* The two direct maps, as wl scans them at the up */
void b43_rate_dirmap_read(struct b43_wldev *dev)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(dev->dirmap_ofdm); i++)
		dev->dirmap_ofdm[i] = b43_shm_read16(dev, B43_SHM_SHARED,
						     B43_SHM_SH_OFDMDIRECT + 2 * i);
	for (i = 0; i < ARRAY_SIZE(dev->dirmap_cck); i++)
		dev->dirmap_cck[i] = b43_shm_read16(dev, B43_SHM_SHARED,
						    B43_SHM_SH_CCKDIRECT + 2 * i);
	dev->dirmap_read = true;
}

static void b43_update_basic_rates(struct b43_wldev *dev, u32 brates)
{
	struct ieee80211_supported_band *sband =
		dev->wl->hw->wiphy->bands[b43_current_band(dev->wl)];
	const struct ieee80211_rate *rate;
	int i;
	u16 basic, direct, offset, basic_offset, rateptr;

	for (i = 0; i < sband->n_bitrates; i++) {
		rate = &sband->bitrates[i];

		if (b43_is_cck_rate(rate->hw_value)) {
			direct = B43_SHM_SH_CCKDIRECT;
			basic = B43_SHM_SH_CCKBASIC;
			offset = b43_plcp_get_ratecode_cck(rate->hw_value);
			offset &= 0xF;
		} else {
			direct = B43_SHM_SH_OFDMDIRECT;
			basic = B43_SHM_SH_OFDMBASIC;
			offset = b43_plcp_get_ratecode_ofdm(rate->hw_value);
			offset &= 0xF;
		}

		rate = ieee80211_get_response_rate(sband, brates, rate->bitrate);

		if (b43_is_cck_rate(rate->hw_value)) {
			basic_offset = b43_plcp_get_ratecode_cck(rate->hw_value);
			basic_offset &= 0xF;
		} else {
			basic_offset = b43_plcp_get_ratecode_ofdm(rate->hw_value);
			basic_offset &= 0xF;
		}

		/*
		 * Get the pointer that we need to point to
		 * from the direct map
		 */
		if (dev->dirmap_read)
			rateptr = direct == B43_SHM_SH_CCKDIRECT ?
				  dev->dirmap_cck[basic_offset] :
				  dev->dirmap_ofdm[basic_offset];
		else
			rateptr = b43_shm_read16(dev, B43_SHM_SHARED,
						 direct + 2 * basic_offset);
		/* and write it to the basic map */
		b43_shm_write16(dev, B43_SHM_SHARED, basic + 2 * offset,
				rateptr);
	}
}

/*
 * brcms_c_set_ratetable() at the init: the basic rate map of the mandatory
 * rates, the set wl starts with (1, 2, 5.5 and 11 Mb/s with 6, 12 and 24,
 * the compaq-cq57's #33252-#33274), until mac80211 hands its own.
 */
static void b43_basic_rates_init(struct b43_wldev *dev)
{
	struct ieee80211_supported_band *sband =
		dev->wl->hw->wiphy->bands[b43_current_band(dev->wl)];
	u32 brates = 0;
	int i;

	for (i = 0; i < sband->n_bitrates; i++) {
		switch (sband->bitrates[i].bitrate) {
		case 10: case 20: case 55: case 110:
		case 60: case 120: case 240:
			brates |= BIT(i);
		}
	}
	b43_update_basic_rates(dev, brates);
}

static void b43_op_bss_info_changed(struct ieee80211_hw *hw,
				    struct ieee80211_vif *vif,
				    struct ieee80211_bss_conf *conf,
				    u64 changed)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;

	guard(mutex)(&wl->mutex);

	dev = wl->current_dev;
	if (!dev || b43_status(dev) < B43_STAT_STARTED)
		return;

	/* A further BSS: beaconed at TBTT, the rest is the primary's. */
	if (b43_mbss_slot(wl, vif) >= 0)
		return;

	B43_WARN_ON(wl->vif != vif);

	if (changed & BSS_CHANGED_BSSID) {
		if (conf->bssid)
			ether_addr_copy(wl->bssid, conf->bssid);
		else
			eth_zero_addr(wl->bssid);
	}

	if (b43_status(dev) >= B43_STAT_INITIALIZED) {
		if (changed & BSS_CHANGED_BEACON)
			b43_beacon_update(wl);

		if (changed & BSS_CHANGED_BSSID)
			b43_write_mac_bssid_templates(dev);

		/* Beaconing ends the channel availability check. */
		if (dev->phy.type == B43_PHYTYPE_AC &&
		    changed & BSS_CHANGED_BEACON_ENABLED &&
		    conf->enable_beacon && dev->cac_pending) {
			dev->cac_pending = false;
			b43_ac_cac_match_gate(dev, true);
		}
	}

	if (changed & BSS_CHANGED_TXPOWER)
		b43_update_txpower(dev, false);

	b43_mac_suspend(dev);

	if (changed & BSS_CHANGED_BEACON_INT)
		b43_beacon_set_interval(dev, conf->beacon_int);

	if (changed & BSS_CHANGED_BEACON_INFO && dev->phy.nphy_ht &&
	    b43_is_mode(wl, NL80211_IFTYPE_STATION))
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_DTIMPER,
				conf->dtim_period);

	if (changed & BSS_CHANGED_BASIC_RATES)
		b43_update_basic_rates(dev, conf->basic_rates);
	if (changed & (BSS_CHANGED_BASIC_RATES | BSS_CHANGED_ASSOC))
		b43_update_cck_rx(dev, NULL, false);

	if (changed & BSS_CHANGED_ERP_SLOT) {
		if (conf->use_short_slot)
			b43_short_slot_timing_enable(dev);
		else
			b43_short_slot_timing_disable(dev);
	}

	if (dev->phy.type == B43_PHYTYPE_AC &&
	    changed & BSS_CHANGED_BEACON_ENABLED && conf->enable_beacon)
		b43_ac_dump_tx_state(dev, "beaconing");

	b43_mac_enable(dev);

	if (changed & BSS_CHANGED_PS && dev->phy.nphy_ht &&
	    b43_is_mode(wl, NL80211_IFTYPE_STATION))
		b43_ps_update(dev, vif->cfg.ps);
}

static int b43_op_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
			  struct ieee80211_vif *vif, struct ieee80211_sta *sta,
			  struct ieee80211_key_conf *key)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;
	u8 algorithm;
	u8 index;
	int err;
	static const u8 bcast_addr[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

	if (modparam_nohwcrypt)
		return -ENOSPC; /* User disabled HW-crypto */

	if ((vif->type == NL80211_IFTYPE_ADHOC ||
	     vif->type == NL80211_IFTYPE_MESH_POINT) &&
	    (key->cipher == WLAN_CIPHER_SUITE_TKIP ||
	     key->cipher == WLAN_CIPHER_SUITE_CCMP) &&
	    !(key->flags & IEEE80211_KEY_FLAG_PAIRWISE)) {
		/*
		 * For now, disable hw crypto for the RSN IBSS group keys. This
		 * could be optimized in the future, but until that gets
		 * implemented, use of software crypto for group addressed
		 * frames is a acceptable to allow RSN IBSS to be used.
		 */
		return -EOPNOTSUPP;
	}

	guard(mutex)(&wl->mutex);

	dev = wl->current_dev;
	if (!dev || b43_status(dev) < B43_STAT_INITIALIZED)
		return -ENODEV;

	if (dev->fw.pcm_request_failed || !dev->hwcrypto_enabled) {
		/* We don't have firmware for the crypto engine.
		 * Must use software-crypto. */
		return -EOPNOTSUPP;
	}

	err = -EINVAL;
	switch (key->cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
		algorithm = B43_SEC_ALGO_WEP40;
		break;
	case WLAN_CIPHER_SUITE_WEP104:
		algorithm = B43_SEC_ALGO_WEP104;
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		algorithm = B43_SEC_ALGO_TKIP;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		algorithm = B43_SEC_ALGO_AES;
		break;
	default:
		/* CCMP-256, GCMP and BIP keys are handled by mac80211 */
		return -EOPNOTSUPP;
	}
	index = (u8) (key->keyidx);
	if (index > 3)
		return -EINVAL;

	switch (cmd) {
	case SET_KEY:
		if (algorithm == B43_SEC_ALGO_TKIP &&
		    (!(key->flags & IEEE80211_KEY_FLAG_PAIRWISE) ||
		    !modparam_hwtkip || !dev->fw.layout.hw_tkip)) {
			/* We support only pairwise key */
			return -EOPNOTSUPP;
		}

		if (key->flags & IEEE80211_KEY_FLAG_PAIRWISE) {
			if (WARN_ON(!sta))
				return -EOPNOTSUPP;
			/* Pairwise key with an assigned MAC address. */
			err = b43_key_write(dev, -1, algorithm,
					    key->key, key->keylen,
					    sta->addr, key);
			if (!err && b43_amt_wide(dev))
				b43_txbf_link(dev, vif, sta,
					      key->hw_key_idx - B43_NR_GROUP_KEYS);
		} else if (b43_mbss_slot(wl, vif) >= 0 && !b43_amt_wide(dev)) {
			/*
			 * The BCM4331 has one set of group key slots and no
			 * per-row ones: a further AP's group key stays with
			 * mac80211, which encrypts its multicast in software.
			 */
			return -EOPNOTSUPP;
		} else if (b43_mbss_slot(wl, vif) >= 0) {
			/*
			 * The key index block has one set of group key slots,
			 * the first AP's. wl 7.14 puts the group key of a
			 * further BSS in a free per-row slot whose address
			 * match row has the zero address and B43_AMT_F_KEY
			 * (router-data/rt-ac66u-b1/mbss-keys.zip: slot 4,
			 * 0x0045, row 0 0x00000000/0x80040000); its multicast
			 * takes that slot from the TX header.
			 */
			static const u8 zero[ETH_ALEN];

			err = b43_key_write(dev, -1, algorithm,
					    key->key, key->keylen, zero, key);
		} else {
			/* Group key */
			err = b43_key_write(dev, index, algorithm,
					    key->key, key->keylen, NULL, key);
		}
		if (err)
			return err;

		if (!dev->fw.layout.hf_usedefkeys) {
			key->flags |= IEEE80211_KEY_FLAG_SW_MGMT_TX;
		} else if (algorithm == B43_SEC_ALGO_WEP40 ||
			   algorithm == B43_SEC_ALGO_WEP104) {
			b43_hf_write(dev, b43_hf_read(dev) | B43_HF_USEDEFKEYS);
		} else {
			b43_hf_write(dev,
				     b43_hf_read(dev) & ~B43_HF_USEDEFKEYS);
		}
		key->flags |= IEEE80211_KEY_FLAG_GENERATE_IV;
		if (algorithm == B43_SEC_ALGO_TKIP)
			key->flags |= IEEE80211_KEY_FLAG_GENERATE_MMIC;
		/*
		 * The hardware encrypts every frame as a data frame, which
		 * is wrong for robust management frames under MFP.
		 */
		if (algorithm == B43_SEC_ALGO_AES)
			key->flags |= IEEE80211_KEY_FLAG_SW_MGMT_TX;
		break;
	case DISABLE_KEY: {
		if (sta && (key->flags & IEEE80211_KEY_FLAG_PAIRWISE))
			b43_txbf_unlink(dev, sta);
		err = b43_key_clear(dev, key->hw_key_idx);
		if (err)
			return err;
		break;
	}
	default:
		B43_WARN_ON(1);
	}

	if (!err) {
		b43dbg(wl, "%s hardware based encryption for keyidx: %d, "
		       "mac: %pM\n",
		       cmd == SET_KEY ? "Using" : "Disabling", key->keyidx,
		       sta ? sta->addr : bcast_addr);
		b43_dump_keymemory(dev);
	}

	return err;
}

static void b43_op_configure_filter(struct ieee80211_hw *hw,
				    unsigned int changed, unsigned int *fflags,
				    u64 multicast)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (!dev) {
		*fflags = 0;
		return;
	}

	*fflags &= FIF_ALLMULTI |
		  FIF_FCSFAIL |
		  FIF_PLCPFAIL |
		  FIF_CONTROL |
		  FIF_OTHER_BSS |
		  FIF_BCN_PRBRESP_PROMISC;

	changed &= FIF_ALLMULTI |
		   FIF_FCSFAIL |
		   FIF_PLCPFAIL |
		   FIF_CONTROL |
		   FIF_OTHER_BSS |
		   FIF_BCN_PRBRESP_PROMISC;

	/* @changed is against mac80211's flags, which survive b43_op_start(). */
	changed |= wl->filter_flags ^ *fflags;
	wl->filter_flags = *fflags;

	if (changed && b43_status(dev) >= B43_STAT_INITIALIZED)
		b43_adjust_opmode(dev);
}

/* Locking: wl->mutex
 * Returns the current dev. This might be different from the passed in dev,
 * because the core might be gone away while we unlocked the mutex. */
static struct b43_wldev * b43_wireless_core_stop(struct b43_wldev *dev)
{
	struct b43_wl *wl;
	struct b43_wldev *orig_dev;
	u32 mask;
	int queue_num;

	if (!dev)
		return NULL;
	wl = dev->wl;
redo:
	if (!dev || b43_status(dev) < B43_STAT_STARTED)
		return dev;

	/* Cancel work. Unlock to avoid deadlocks. */
	mutex_unlock(&wl->mutex);
	cancel_delayed_work_sync(&dev->periodic_work);
	b43_phy_work_cancel(dev);
	cancel_work_sync(&wl->tx_work);
	/* After the TX work, which arms it */
	cancel_delayed_work_sync(&dev->ampdu_kick_work);
	cancel_delayed_work_sync(&wl->ps_work);
	b43_leds_stop(dev);
	mutex_lock(&wl->mutex);
	dev = wl->current_dev;
	if (!dev || b43_status(dev) < B43_STAT_STARTED) {
		/* Whoops, aliens ate up the device while we were unlocked. */
		return dev;
	}
	if (dev->phy.nphy_ht)
		b43_macstat_update(dev, true);

	/* Disable interrupts on the device. */
	b43_set_status(dev, B43_STAT_INITIALIZED);
	if (b43_bus_host_is_sdio(dev->dev)) {
		/* wl->mutex is locked. That is enough. */
		b43_write32(dev, B43_MMIO_GEN_IRQ_MASK, 0);
		b43_read32(dev, B43_MMIO_GEN_IRQ_MASK);	/* Flush */
	} else {
		guard(spinlock_irq)(&wl->hardirq_lock);
		b43_write32(dev, B43_MMIO_GEN_IRQ_MASK, 0);
		b43_read32(dev, B43_MMIO_GEN_IRQ_MASK);	/* Flush */
	}
	/* Synchronize and free the interrupt handlers. Unlock to avoid deadlocks. */
	orig_dev = dev;
	mutex_unlock(&wl->mutex);
	if (b43_bus_host_is_sdio(dev->dev))
		b43_sdio_free_irq(dev);
	else
		free_irq(dev->dev->irq, dev);
	mutex_lock(&wl->mutex);
	dev = wl->current_dev;
	if (!dev)
		return dev;
	if (dev != orig_dev) {
		if (b43_status(dev) >= B43_STAT_STARTED)
			goto redo;
		return dev;
	}
	mask = b43_read32(dev, B43_MMIO_GEN_IRQ_MASK);
	B43_WARN_ON(mask != 0xFFFFFFFF && mask);
	dev->rx_ht_valid = false;

	/* Drain all TX queues. */
	for (queue_num = 0; queue_num < B43_QOS_QUEUE_NUM; queue_num++) {
		while (skb_queue_len(&wl->tx_queue[queue_num])) {
			struct sk_buff *skb;

			skb = skb_dequeue(&wl->tx_queue[queue_num]);
			ieee80211_free_txskb(wl->hw, skb);
		}
		wl->tx_queue_stopped[queue_num] = false;
	}
	b43_ampdu_tx_purge(wl);
	for (queue_num = 0; queue_num < ARRAY_SIZE(wl->mbss_bc); queue_num++)
		ieee80211_purge_tx_queue(wl->hw, &wl->mbss_bc[queue_num]);
	skb_queue_purge(&wl->rx_queue);
	ieee80211_purge_tx_queue(wl->hw, &wl->txstatus_queue);

	b43_mac_suspend(dev);
	b43_leds_exit(dev);
	b43dbg(wl, "Wireless interface stopped\n");

	return dev;
}

/* Locking: wl->mutex */
static int b43_wireless_core_start(struct b43_wldev *dev)
{
	int err;

	B43_WARN_ON(b43_status(dev) != B43_STAT_INITIALIZED);

	drain_txstatus_queue(dev);
	if (b43_bus_host_is_sdio(dev->dev)) {
		err = b43_sdio_request_irq(dev, b43_sdio_interrupt_handler);
		if (err) {
			b43err(dev->wl, "Cannot request SDIO IRQ\n");
			goto out;
		}
	} else {
		err = request_threaded_irq(dev->dev->irq, b43_interrupt_handler,
					   b43_interrupt_thread_handler,
					   IRQF_SHARED, KBUILD_MODNAME, dev);
		if (err) {
			b43err(dev->wl, "Cannot request IRQ-%d\n",
			       dev->dev->irq);
			goto out;
		}
	}

	b43dbg(dev->wl, "start: enabling the MAC\n");

	/* We are ready to run. */
	ieee80211_wake_queues(dev->wl->hw);
	b43_set_status(dev, B43_STAT_STARTED);

	/* Start data flow (TX/RX). */
	b43_mac_enable(dev);
	b43_write32(dev, B43_MMIO_GEN_IRQ_MASK, dev->irq_mask);

	/* Start maintenance work */
	b43_periodic_tasks_setup(dev);

	b43_leds_init(dev);

	b43dbg(dev->wl, "Wireless interface started\n");
out:
	return err;
}

static char *b43_phy_name(struct b43_wldev *dev, u8 phy_type)
{
	switch (phy_type) {
	case B43_PHYTYPE_A:
		return "A";
	case B43_PHYTYPE_B:
		return "B";
	case B43_PHYTYPE_G:
		return "G";
	case B43_PHYTYPE_N:
		return "N";
	case B43_PHYTYPE_LP:
		return "LP";
	case B43_PHYTYPE_SSLPN:
		return "SSLPN";
	case B43_PHYTYPE_HT:
		return "HT";
	case B43_PHYTYPE_LCN:
		return "LCN";
	case B43_PHYTYPE_LCNXN:
		return "LCNXN";
	case B43_PHYTYPE_LCN40:
		return "LCN40";
	case B43_PHYTYPE_AC:
		return "AC";
	}
	return "UNKNOWN";
}

/* The N-PHY cores b43 runs with HT, microcode 784.2: D11 core rev 30 with
 * radio 2057, and core rev 17 with radio 2056.
 */
static const struct {
	u8 phy_rev;
	u8 radio_rev;
} b43_nphy_ht_cores[] = {
	{ 16, 9 },	/* BCM43227 */
	{ 17, 14 },	/* BCM43217 */
	{ 5, 7 },	/* BCM4716/BCM4718 */
};

static bool b43_nphy_ht_core(u8 phy_rev, u8 radio_rev)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b43_nphy_ht_cores); i++)
		if (b43_nphy_ht_cores[i].phy_rev == phy_rev &&
		    b43_nphy_ht_cores[i].radio_rev == radio_rev)
			return true;
	return false;
}

/* Get PHY and RADIO versioning numbers */
static int b43_phy_versioning(struct b43_wldev *dev)
{
	struct b43_phy *phy = &dev->phy;
	const u8 core_rev = dev->dev->core_rev;
	u32 tmp;
	u8 analog_type;
	u8 phy_type;
	u8 phy_rev;
	u16 radio_manuf;
	u16 radio_id;
	u16 radio_rev;
	u8 radio_ver;
	int unsupported = 0;

	/* Get PHY versioning */
	tmp = b43_read16(dev, B43_MMIO_PHY_VER);
	analog_type = FIELD_GET(B43_PHYVER_ANALOG, tmp);
	phy_type = FIELD_GET(B43_PHYVER_TYPE, tmp);
	phy_rev = (tmp & B43_PHYVER_VERSION);

	/* LCNXN is continuation of N which run out of revisions */
	if (phy_type == B43_PHYTYPE_LCNXN) {
		phy_type = B43_PHYTYPE_N;
		phy_rev += 16;
	}

	switch (phy_type) {
#ifdef CONFIG_B43_NEXT_PHY_G
	case B43_PHYTYPE_G:
		if (phy_rev > 9)
			unsupported = 1;
		break;
#endif
#ifdef CONFIG_B43_NEXT_PHY_N
	case B43_PHYTYPE_N:
		if (phy_rev >= 19)
			unsupported = 1;
		break;
#endif
#ifdef CONFIG_B43_NEXT_PHY_LP
	case B43_PHYTYPE_LP:
		if (phy_rev > 2)
			unsupported = 1;
		break;
#endif
#ifdef CONFIG_B43_NEXT_PHY_HT
	case B43_PHYTYPE_HT:
		if (phy_rev > 1)
			unsupported = 1;
		break;
#endif
#ifdef CONFIG_B43_NEXT_PHY_LCN
	case B43_PHYTYPE_LCN:
		if (phy_rev > 1)
			unsupported = 1;
		break;
#endif
#ifdef CONFIG_B43_NEXT_PHY_LCN40
	case B43_PHYTYPE_LCN40:
		if (phy_rev != 3)
			unsupported = 1;
		break;
#endif
#ifdef CONFIG_B43_NEXT_PHY_AC
	case B43_PHYTYPE_AC:
		if (phy_rev > 1)
			unsupported = 1;
		break;
#endif
	default:
		unsupported = 1;
	}
	if (unsupported) {
		b43err(dev->wl, "FOUND UNSUPPORTED PHY (Analog %u, Type %d (%s), Revision %u)\n",
		       analog_type, phy_type, b43_phy_name(dev, phy_type),
		       phy_rev);
		return -EOPNOTSUPP;
	}
	b43info(dev->wl, "Found PHY: Analog %u, Type %d (%s), Revision %u\n",
		analog_type, phy_type, b43_phy_name(dev, phy_type), phy_rev);

	/* Get RADIO versioning */
	if (b43_is_ac_core(dev) || phy_type == B43_PHYTYPE_LCN40) {
		radio_manuf = 0x17F;

		b43_write16f(dev, B43_MMIO_RADIO24_CONTROL, 0);
		radio_rev = b43_read16(dev, B43_MMIO_RADIO24_DATA);

		b43_write16f(dev, B43_MMIO_RADIO24_CONTROL, 1);
		radio_id = b43_read16(dev, B43_MMIO_RADIO24_DATA);

		radio_ver = 0; /* Is there version somewhere? */
	} else if (core_rev >= 24 || core_rev == 22) {
		/*
		 * D11 corerev 22 pairs an older 802.11 core with a 2057
		 * radio that requires the 24-bit indirect access path.
		 */
		u16 radio24[3];

		for (tmp = 0; tmp < 3; tmp++) {
			b43_write16f(dev, B43_MMIO_RADIO24_CONTROL, tmp);
			radio24[tmp] = b43_read16(dev, B43_MMIO_RADIO24_DATA);
		}

		radio_manuf = 0x17F;
		radio_id = (radio24[2] << 8) | radio24[1];
		radio_rev = (radio24[0] & 0xF);
		radio_ver = (radio24[0] & 0xF0) >> 4;
	} else {
		if (dev->dev->chip_id == 0x4317) {
			if (dev->dev->chip_rev == 0)
				tmp = 0x3205017F;
			else if (dev->dev->chip_rev == 1)
				tmp = 0x4205017F;
			else
				tmp = 0x5205017F;
		} else {
			b43_write16f(dev, B43_MMIO_RADIO_CONTROL,
				     B43_RADIOCTL_ID);
			tmp = b43_read16(dev, B43_MMIO_RADIO_DATA_LOW);
			b43_write16f(dev, B43_MMIO_RADIO_CONTROL,
				     B43_RADIOCTL_ID);
			tmp |= b43_read16(dev, B43_MMIO_RADIO_DATA_HIGH) << 16;
		}
		radio_manuf = (tmp & 0x00000FFF);
		radio_id = (tmp & 0x0FFFF000) >> 12;
		radio_rev = (tmp & 0xF0000000) >> 28;
		radio_ver = 0; /* Probably not available on old hw */
	}

	if (radio_manuf != 0x17F /* Broadcom */)
		unsupported = 1;
	switch (phy_type) {
	case B43_PHYTYPE_B:
		if ((radio_id & 0xFFF0) != 0x2050)
			unsupported = 1;
		break;
	case B43_PHYTYPE_G:
		if (radio_id != 0x2050)
			unsupported = 1;
		break;
	case B43_PHYTYPE_N:
		if (radio_id != 0x2055 && radio_id != 0x2056 &&
		    radio_id != 0x2057)
			unsupported = 1;
		if (radio_id == 0x2057 &&
		    !(radio_rev == 8 || radio_rev == 9 ||
		      radio_rev == 14))
			unsupported = 1;
		break;
	case B43_PHYTYPE_LP:
		if (radio_id != 0x2062 && radio_id != 0x2063)
			unsupported = 1;
		break;
	case B43_PHYTYPE_HT:
		if (radio_id != 0x2059)
			unsupported = 1;
		break;
	case B43_PHYTYPE_LCN:
		if (radio_id != 0x2064)
			unsupported = 1;
		break;
	case B43_PHYTYPE_LCN40:
		if (radio_id != 0x2065 || radio_rev != 0)
			unsupported = 1;
		break;
	case B43_PHYTYPE_AC:
		if (radio_id != 0x2069)
			unsupported = 1;
		break;
	default:
		B43_WARN_ON(1);
	}
	if (unsupported) {
		b43err(dev->wl,
		       "FOUND UNSUPPORTED RADIO (Manuf 0x%X, ID 0x%X, Revision %u, Version %u)\n",
		       radio_manuf, radio_id, radio_rev, radio_ver);
		return -EOPNOTSUPP;
	}
	b43info(dev->wl,
		"Found Radio: Manuf 0x%X, ID 0x%X, Revision %u, Version %u\n",
		radio_manuf, radio_id, radio_rev, radio_ver);

	/* FIXME: b43 treats "id" as "ver" and ignores the real "ver" */
	phy->radio_manuf = radio_manuf;
	phy->radio_ver = radio_id;
	phy->radio_rev = radio_rev;

	phy->analog = analog_type;
	phy->type = phy_type;
	phy->rev = phy_rev;
	phy->nphy_ht = (core_rev == 30 || core_rev == 17) &&
		       phy_type == B43_PHYTYPE_N &&
		       b43_nphy_ht_core(phy_rev, radio_rev);

	return 0;
}

static void setup_struct_phy_for_init(struct b43_wldev *dev,
				      struct b43_phy *phy)
{
	phy->hardware_power_control = !!modparam_hwpctl;
	phy->next_txpwr_check_time = jiffies;
	/* PHY TX errors counter. */
	atomic_set(&phy->txerr_cnt, B43_PHY_TX_BADNESS_LIMIT);

#if B43_DEBUG
	phy->phy_locked = false;
	phy->radio_locked = false;
#endif
}

static void setup_struct_wldev_for_init(struct b43_wldev *dev)
{
	dev->dfq_valid = false;
	dev->rx_ht_valid = false;
	dev->ps = false;
	dev->hwps = false;
	dev->ps_tbtt = false;
	dev->ps_poll = false;

	/* Assume the radio is enabled. If it's not enabled, the state will
	 * immediately get fixed on the first periodic work run. */
	dev->radio_hw_enable = true;

	/* Stats */
	memset(&dev->stats, 0, sizeof(dev->stats));

	setup_struct_phy_for_init(dev, &dev->phy);

	/* IRQ related flags */
	dev->irq_reason = 0;
	memset(dev->dma_reason, 0, sizeof(dev->dma_reason));
	if (dev->phy.type == B43_PHYTYPE_AC) {
		dev->irq_mask = B43_IRQ_MASKTEMPLATE_AC;
	} else {
		dev->irq_mask = B43_IRQ_MASKTEMPLATE;
		if (b43_modparam_verbose < B43_VERBOSITY_DEBUG)
			dev->irq_mask &= ~B43_IRQ_PHY_TXERR;
		/* The PSM microcode watchdog, as on the AC cores. */
		if (dev->phy.nphy_ht)
			dev->irq_mask |= B43_IRQ_TIMER0;
	}

	dev->mac_suspended = 1;

	/* Noise calculation context */
	memset(&dev->noisecalc, 0, sizeof(dev->noisecalc));

	/* The PHY init retunes, and its calibrations are owed again. */
	memset(&dev->tuned_chandef, 0, sizeof(dev->tuned_chandef));
}

static void b43_bluetooth_coext_enable(struct b43_wldev *dev)
{
	struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	u64 hf;

	if (!modparam_btcoex)
		return;
	if (!(sprom->boardflags_lo & B43_BFL_BTCOEXIST))
		return;
	if (dev->phy.type != B43_PHYTYPE_B && !dev->phy.gmode)
		return;
	/*
	 * The stock driver of the AC and LCN40 cores sets HOSTF1 bit 4 only
	 * on 2.4 GHz, together with HOSTF3 0x1100, the chipcommon SECI or ECI
	 * setup and the MAC's BTCX registers, none of which b43 programs: the
	 * flag alone would run the microcode's coexistence engine on
	 * unconfigured inputs. The AC microcodes also take the host flags
	 * from the PHY's shadow, which this write would bypass.
	 */
	if (dev->phy.type == B43_PHYTYPE_AC ||
	    dev->phy.type == B43_PHYTYPE_LCN40)
		return;
	/*
	 * The BCM4313's wl adds HOSTF3 0x0100 and the wires: the 3 wire only
	 * flag over BTC3WIRE, HOSTF3 0x1000 and ECI without either, which is
	 * left off as above (the virtual CQ57's, by boardflags2)
	 */
	if (dev->phy.type == B43_PHYTYPE_LCN &&
	    !(sprom->boardflags2_lo & B43_BFL2_BTC3WIRE) &&
	    !(sprom->boardflags2_hi & B43_BFH2_BTC3WIREONLY))
		return;

	hf = b43_hf_read(dev);
	if (sprom->boardflags_lo & B43_BFL_BTCMOD)
		hf |= B43_HF_BTCOEXALT;
	else
		hf |= B43_HF_BTCOEX;
	if (dev->phy.type == B43_PHYTYPE_LCN) {
		hf |= B43_HF_4313_BTC;
		if (sprom->boardflags2_hi & B43_BFH2_BTC3WIREONLY)
			hf |= B43_HF_4313_BTC3WIREONLY;
		else
			hf |= B43_HF_4313_BTC3WIRE;
	}
	b43_hf_write(dev, hf);
}

static void b43_bluetooth_coext_disable(struct b43_wldev *dev)
{
	if (!modparam_btcoex)
		return;
	//TODO
}

static void b43_imcfglo_timeouts_workaround(struct b43_wldev *dev)
{
	struct ssbn_bus *bus;
	u32 tmp;

#ifdef CONFIG_B43_NEXT_SSB
	if (dev->dev->bus_type != B43_BUS_SSB)
		return;
#else
	return;
#endif

	bus = dev->dev->sdev->bus;

	if ((bus->chip_id == 0x4311 && bus->chip_rev == 2) ||
	    (bus->chip_id == 0x4312)) {
		tmp = ssbn_read32(dev->dev->sdev, SSBN_IMCFGLO);
		tmp &= ~SSBN_IMCFGLO_REQTO;
		tmp &= ~SSBN_IMCFGLO_SERTO;
		tmp |= 0x3;
		ssbn_write32(dev->dev->sdev, SSBN_IMCFGLO, tmp);
		ssbn_commit_settings(bus);
	}
}

static void b43_set_synth_pu_delay(struct b43_wldev *dev, bool idle)
{
	u16 pu_delay;

	/* The time value is in microseconds. The AC cores' stock driver ends
	 * at 512, the value the AC-PHY writes, with wl 6.30 and 7.14; the
	 * BCM4313's at 200 (brcmsmac has 300 for the LCN-PHY). */
	if (dev->phy.type == B43_PHYTYPE_AC)
		pu_delay = 512;
	else if (dev->phy.type == B43_PHYTYPE_LCN)
		pu_delay = 200;
	else
		pu_delay = 1050;
	/* The BCM4313's wl writes its 200 at the up too (#31519) */
	if ((b43_is_mode(dev->wl, NL80211_IFTYPE_ADHOC) || idle) &&
	    dev->phy.type != B43_PHYTYPE_LCN)
		pu_delay = 500;
	if ((dev->phy.radio_ver == 0x2050) && (dev->phy.radio_rev == 8))
		pu_delay = max(pu_delay, (u16)2400);
	/* With less, the BCM43227's microcode wakes up too late for most
	 * beacons in power save.
	 */
	if (dev->phy.nphy_ht)
		pu_delay = 2048;

	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_SPUWKUP, pu_delay);
}

/* Set the TSF CFP pre-TargetBeaconTransmissionTime. */
static void b43_set_pretbtt(struct b43_wldev *dev)
{
	u16 pretbtt;

	/*
	 * The time value is in microseconds. The AC microcode builds the
	 * beacon from template RAM on its own, and its stock driver writes 2
	 * in AP mode too.
	 */
	if (b43_is_mode(dev->wl, NL80211_IFTYPE_ADHOC) ||
	    dev->phy.type == B43_PHYTYPE_AC)
		pretbtt = 2;
	else
		pretbtt = 250;
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PRETBTT, pretbtt);
	b43_write16(dev, B43_MMIO_TSF_CFP_PRETBTT, pretbtt);
}

/* Shutdown a wireless core */
/* Locking: wl->mutex */
static void b43_wireless_core_exit(struct b43_wldev *dev)
{
	B43_WARN_ON(dev && b43_status(dev) > B43_STAT_INITIALIZED);
	if (!dev || b43_status(dev) != B43_STAT_INITIALIZED)
		return;

	b43_set_status(dev, B43_STAT_UNINIT);

	/*
	 * The AC PHY's down sequence brackets its writes with MAC enable and
	 * suspend, which want the microcode running: the stock driver runs it
	 * before it resets the core, so the PHY goes down before the PSM
	 * stops here.
	 */
	if (dev->phy.type == B43_PHYTYPE_AC)
		b43_chip_exit(dev);

	/* Stop the microcode PSM. */
	b43_macctl_maskset(dev, ~B43_MACCTL_PSM_RUN, B43_MACCTL_PSM_JMP0);

	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		bcmn_host_pci_down(dev->dev->bdev->bus);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		/* TODO */
		break;
#endif
	}

	b43_rx_amsdu_free(dev);
	b43_dma_free(dev);
	b43_pio_free(dev);
	if (dev->phy.type != B43_PHYTYPE_AC)
		b43_chip_exit(dev);
	dev->phy.ops->switch_analog(dev, 0);
	b43_beacon_release(dev->wl);

	if (dev->dev->chip_id == BCMN_CHIP_ID_BCM43142)
		b43_bcm43142_phy_pll_ctl(dev, false);
	b43_device_disable(dev, 0);
	b43_bus_may_powerdown(dev);
}

static bool b43_txfifo_set(struct b43_wldev *dev,
			   const u16 definition[6][2], const u16 sizes[4],
			   u16 selector, u32 shm_control)
{
	bool valid = true;
	int i;

	for (i = 0; i < 6; i++) {
		u16 command = 0x8000 | (i << 8);

		b43_write16(dev, B43_MMIO_XMTFIFOCMD, command);
		b43_write16(dev, B43_MMIO_XMTFIFODEF, definition[i][0]);
		b43_write16(dev, B43_MMIO_XMTFIFODEF1, definition[i][1]);
		b43_write16(dev, B43_MMIO_XMTFIFOCMD, command);
	}
	for (i = 0; i < 4; i++)
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_SIZE01 + 2 * i,
				sizes[i]);
	for (i = 0; i < 6; i++) {
		b43_write16(dev, B43_MMIO_XMTFIFOCMD, i << 8);
		valid &= b43_read16(dev, B43_MMIO_XMTFIFOCMD) == (i << 8);
		valid &= b43_read16(dev, B43_MMIO_XMTFIFODEF) ==
			 definition[i][0];
		valid &= b43_read16(dev, B43_MMIO_XMTFIFODEF1) ==
			 definition[i][1];
	}
	for (i = 0; i < 4; i++)
		valid &= b43_shm_read16(dev, B43_SHM_SHARED,
					B43_SHM_SH_SIZE01 + 2 * i) == sizes[i];
	b43_write16(dev, B43_MMIO_XMTFIFOCMD, selector);
	b43_write32(dev, B43_MMIO_SHM_CONTROL, shm_control);
	valid &= b43_read16(dev, B43_MMIO_XMTFIFOCMD) == selector;
	valid &= b43_read32(dev, B43_MMIO_SHM_CONTROL) == shm_control;
	valid &= !(b43_read32(dev, B43_MMIO_MACCTL) & B43_MACCTL_ENABLED);

	return valid;
}

/*
 * The TX FIFOs of the pre-AC cores with HT, in 256-byte blocks from block 6,
 * BK/BE/VI/VO/BCMC/ATIM: the BCM43227's, the BCM4331's as wl 7.14 sizes
 * them on the R6400 v1 (mmio-cold), and the BCM43142's as wl sizes them on
 * the HP 2230 (mmio-attach), the same as wl 6.30 writes for the BCM4313 on
 * the compaq-cq57, brcmsmac's for core 24.
 */
static const u8 b43_txfifo_blocks_nphy[6] = { 9, 98, 22, 14, 14, 5 };
/* Core rev 17, as brcmsmac sizes them */
static const u8 b43_txfifo_blocks_rev17[6] = { 20, 192, 192, 21, 17, 5 };
static const u8 b43_txfifo_blocks_htphy[6] = { 150, 223, 223, 21, 17, 5 };
static const u8 b43_txfifo_blocks_lcn[6] = { 9, 58, 22, 14, 14, 5 };

static int b43_txfifo_init_ht(struct b43_wldev *dev)
{
	const u8 *blocks;
	u16 definition[6][2], sizes[4];
	u16 old_definition[6][2], old_sizes[4], selector, start = 6, end;
	u32 shm_control;
	bool valid = true;
	int i;

	dev->txfifo_blocks = NULL;
	if (!b43_bus_is_bcma(dev->dev) || dev->use_pio)
		return 0;
	if (b43_nphy_ht_enabled(dev) && dev->dev->core_rev == 17)
		blocks = b43_txfifo_blocks_rev17;
	else if (b43_nphy_ht_enabled(dev))
		blocks = b43_txfifo_blocks_nphy;
	else if (dev->phy.type == B43_PHYTYPE_HT)
		blocks = b43_txfifo_blocks_htphy;
	else if (dev->phy.type == B43_PHYTYPE_LCN ||
		 dev->phy.type == B43_PHYTYPE_LCN40)
		blocks = b43_txfifo_blocks_lcn;
	else
		return 0;
	for (i = 0; i < 6; i++) {
		end = start + blocks[i] - 1;
		definition[i][0] = (end & 0xff) << 8 | (start & 0xff);
		definition[i][1] = (end >> 8) << 8 | start >> 8;
		start = end + 1;
	}
	/* BE, VI, (VO << 8) | BK, (ATIM << 8) | BCMC */
	sizes[0] = blocks[1];
	sizes[1] = blocks[2];
	sizes[2] = blocks[3] << 8 | blocks[0];
	sizes[3] = blocks[5] << 8 | blocks[4];

	lockdep_assert_held(&dev->wl->mutex);
	/* Run only during core initialization, before allocating DMA rings.
	 * tx_work cannot submit before STARTED and holds this same mutex. */
	if (b43_status(dev) != B43_STAT_UNINIT || !dev->mac_suspended ||
	    (b43_read32(dev, B43_MMIO_MACCTL) & B43_MACCTL_ENABLED))
		return -EBUSY;
	for (i = 0; i < 6; i++) {
		u16 base = B43_MMIO_DMA64_BASE0 + 0x40 * i;
		u32 control = b43_read32(dev, base + B43_DMA64_TXCTL);
		u32 status = b43_read32(dev, base + B43_DMA64_TXSTATUS);
		u32 error = b43_read32(dev, base + B43_DMA64_TXERROR);

		if ((control & B43_DMA64_TXENABLE) ||
		    (status & B43_DMA64_TXSTAT) != B43_DMA64_TXSTAT_DISABLED)
			return -EBUSY;
		if (error & B43_DMA64_TXERR)
			return -EIO;
	}
	selector = b43_read16(dev, B43_MMIO_XMTFIFOCMD);
	if ((selector & ~0x0700) || selector > 0x0500)
		return -EIO;
	shm_control = b43_read32(dev, B43_MMIO_SHM_CONTROL);
	for (i = 0; i < 6; i++) {
		b43_write16(dev, B43_MMIO_XMTFIFOCMD, i << 8);
		valid &= b43_read16(dev, B43_MMIO_XMTFIFOCMD) == (i << 8);
		old_definition[i][0] = b43_read16(dev, B43_MMIO_XMTFIFODEF);
		old_definition[i][1] = b43_read16(dev, B43_MMIO_XMTFIFODEF1);
	}
	for (i = 0; i < 4; i++)
		old_sizes[i] = b43_shm_read16(dev, B43_SHM_SHARED,
					      B43_SHM_SH_SIZE01 + 2 * i);
	b43_write16(dev, B43_MMIO_XMTFIFOCMD, selector);
	b43_write32(dev, B43_MMIO_SHM_CONTROL, shm_control);
	if (!valid)
		return -EIO;

	if (b43_txfifo_set(dev, definition, sizes, selector, shm_control)) {
		dev->txfifo_blocks = blocks;
		return 0;
	}
	if (b43_read32(dev, B43_MMIO_MACCTL) & B43_MACCTL_ENABLED) {
		b43err(dev->wl, "Cannot restore TX FIFOs with MAC enabled\n");
		return -EIO;
	}
	if (!b43_txfifo_set(dev, old_definition, old_sizes,
			    selector, shm_control))
		b43err(dev->wl, "TX FIFO restoration failed\n");
	return -EIO;
}

/*
 * Coalesce the RX interrupt, which the DMA engine raises for every frame by
 * default: raise it rx_lazy us (at most 10 ms) after the first frame, or
 * once 32 frames are in. brcmsmac programs it on cores 16 to 30 only.
 */
static void b43_rx_lazy_init(struct b43_wldev *dev)
{
	u32 timeout = min(modparam_rx_lazy, 10000U);
	u32 frames = timeout ? 32 : 1;

	if (b43_using_pio_transfers(dev) || dev->dev->core_rev < 16 ||
	    dev->dev->core_rev > 30)
		return;
	b43_write32(dev, B43_MMIO_RX_LAZY,
		    FIELD_PREP(B43_RX_LAZY_FRAMES, frames) |
		    (timeout & B43_RX_LAZY_TIMEOUT));
}

/* Initialize a wireless core */
static int b43_wireless_core_init(struct b43_wldev *dev)
{
	struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	struct b43_phy *phy = &dev->phy;
	int err;
	u64 hf;

	B43_WARN_ON(b43_status(dev) != B43_STAT_UNINIT);

	/* The AC PHY comes up on the band of the configured channel. */
	if (phy->type == B43_PHYTYPE_AC && dev->wl->hw->conf.chandef.chan)
		phy->gmode = dev->wl->hw->conf.chandef.chan->band ==
			     NL80211_BAND_2GHZ;

	err = b43_bus_powerup(dev, 0);
	if (err)
		goto out;
	if (!b43_device_is_enabled(dev))
		b43_wireless_core_reset(dev, phy->gmode);

	/* Reset all data structures. */
	setup_struct_wldev_for_init(dev);
	phy->ops->prepare_structs(dev);

	/* Enable IRQ routing to this device. */
	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		bcmn_host_pci_irq_ctl(dev->dev->bdev->bus,
				      dev->dev->bdev, true);
		bcmn_host_pci_up(dev->dev->bdev->bus);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		ssbn_pcicore_dev_irqvecs_enable(&dev->dev->sdev->bus->pcicore,
					       dev->dev->sdev);
		break;
#endif
	}

	b43_imcfglo_timeouts_workaround(dev);
	b43_bluetooth_coext_disable(dev);
	if (phy->ops->prepare_hardware) {
		err = phy->ops->prepare_hardware(dev);
		if (err)
			goto err_busdown;
	}
	/* In the host flags before the bsinit writes them, as wl's attach */
	b43_bluetooth_coext_enable(dev);
	b43_4313_hostflags(dev);
	err = b43_chip_init(dev);
	if (err)
		goto err_busdown;
	b43_shm_write16(dev, B43_SHM_SHARED,
			B43_SHM_SH_WLCOREREV, dev->dev->core_rev);
	if (dev->fw.layout.dfq_valid)
		b43_write32(dev, B43_MMIO_MACCMD, B43_MACCMD_DFQ_VALID);
	hf = b43_hf_read(dev);
	if (phy->type == B43_PHYTYPE_G) {
		hf |= B43_HF_SYMW;
		if (phy->rev == 1)
			hf |= B43_HF_GDCW;
		if (sprom->boardflags_lo & B43_BFL_PACTRL)
			hf |= B43_HF_OFDMPABOOST;
	}
	if (phy->radio_ver == 0x2050) {
		if (phy->radio_rev == 6)
			hf |= B43_HF_4318TSSI;
		if (phy->radio_rev < 6)
			hf |= B43_HF_VCORECALC;
	}
	if (sprom->boardflags_lo & B43_BFL_XTAL_NOSLOW)
		hf |= B43_HF_DSCRQ; /* Disable slowclock requests from ucode. */
#if defined(CONFIG_B43_NEXT_SSB) && defined(CONFIG_SSBN_DRIVER_PCICORE)
	if (dev->dev->bus_type == B43_BUS_SSB &&
	    dev->dev->sdev->bus->bustype == SSBN_BUSTYPE_PCI &&
	    dev->dev->sdev->bus->pcicore.dev->id.revision <= 10)
		hf |= B43_HF_PCISCW; /* PCI slow clock workaround. */
#endif
	hf &= ~B43_HF_SKCFPUP;
	b43_hf_write(dev, hf);

	/* tell the ucode MAC capabilities */
	if (dev->dev->core_rev >= 13) {
		u32 mac_hw_cap = b43_read32(dev, B43_MMIO_MAC_HW_CAP);

		if (!dev->fw.layout.machw_bit31)
			mac_hw_cap &= ~0x80000000;

		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MACHW_L,
				mac_hw_cap & 0xffff);
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MACHW_H,
				(mac_hw_cap >> 16) & 0xffff);
	}

	b43_set_retry_limits(dev, B43_DEFAULT_SHORT_RETRY_LIMIT,
			     B43_DEFAULT_LONG_RETRY_LIMIT);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_SFFBLIM,
			B43_SHORT_FALLBACK_LIMIT);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_LFFBLIM,
			B43_LONG_FALLBACK_LIMIT);

	/*
	 * The initvals leave the four AIFSN entries at 2; brcmsmac's coreinit
	 * selects entry 0 and sets it to 1, as wl does on every core captured
	 * from rev 24 (BCM4313) on. IFSCTL's bit 3, which the initvals set,
	 * reads back clear on all of them.
	 */
	if (dev->dev->core_rev >= 24) {
		b43_maskset16(dev, B43_MMIO_IFSCTL, 0x0fff, 0);
		b43_write16(dev, B43_MMIO_IFSAIFSN, 1);
	}

	/*
	 * Cells the stock driver always writes over the microcode's defaults.
	 * The values are the same on a BCM4352 and a BCM4360, on every channel
	 * and both driver versions, so none is board data; most are known only
	 * by their b43.h names. wl writes the same on the BCM43142 but for
	 * HOSTF5 bit 3 (mmio-attach). The burst size and the antenna count are
	 * brcms_b_coreinit()'s; the BCM4313's wl writes them and RFATT as
	 * well, and 0x003c, the A-MPDU watchdog, only with HT (as
	 * b43_chip_init_mac() does). A cell the stock driver writes more than
	 * once (host flags 4 and 5 gain bits as it goes) takes its final value:
	 * the end state matches, not the order. The beacon TSF offset depends on
	 * the mode, see b43_adjust_opmode(). HOSTF4 bit 5 turns on the
	 * microcode's TX aging against AGING_THRSH (832.127 at 0x01B9): with
	 * the cell at 0, every other frame comes back suppressed on b43-tools'
	 * virtual chip. wl writes 800 there right before the bit on the
	 * BCM43142 (mmio-attach); on the AC-PHY
	 * b43_phy_ac_op_switch_channel() writes it.
	 *
	 * The probe-response offload stays off (HOSTF2 bit 0, set by
	 * b43_phy_ac_op_switch_channel(); the PRMAXTIME below is overwritten
	 * there), so its cells, PRSSID, PRSSIDLEN and PRTLEN, are left alone,
	 * and so is HOSTF5 bit 15, with which the microcode keeps probe
	 * requests for itself.
	 */
	if (dev->dev->core_rev >= 42 || phy->type == B43_PHYTYPE_LCN ||
	    phy->type == B43_PHYTYPE_LCN40) {
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_MAXBFRAMES, 8);
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_ANTSWAP, 0x000a);
		if (phy->type != B43_PHYTYPE_LCN)
			b43_shm_write16(dev, B43_SHM_SHARED,
					B43_SHM_SH_DEFAULTIV, 0x000a);
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_RFATT, 0x0480);
	}
	/* The AC-PHY scans them in b43_phy_ac_op_switch_channel() */
	if (phy->type == B43_PHYTYPE_LCN)
		b43_rate_dirmap_read(dev);
	if (dev->dev->core_rev >= 42 || phy->type == B43_PHYTYPE_LCN40) {
		if (phy->type == B43_PHYTYPE_LCN40)
			b43_shm_write16(dev, B43_SHM_SHARED,
					B43_SHM_SH_AGING_THRSH, 0x0320);
		b43_shm_write16(dev, B43_SHM_SHARED,
				B43_SHM_SH_HOSTF4, 0x0060);
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_HOSTF5,
				phy->type == B43_PHYTYPE_LCN40 ?
				0x0080 : 0x0088);
	}

	/*
	 * 5 GHz has one slot time and it is the short one, so set it here
	 * rather than waiting for mac80211 to report an ERP slot change that
	 * will never come. b43_set_slot_time() writes the shared-memory cell
	 * and leaves the 2.4 GHz IFS slot register alone on this band.
	 */
	if (b43_current_band(dev->wl) == NL80211_BAND_5GHZ)
		b43_short_slot_timing_enable(dev);
	else
		/* Unassociated, as brcmsmac's brcms_c_switch_shortslot() */
		b43_short_slot_timing_disable(dev);

	/* Disable sending probe responses from firmware.
	 * Setting the MaxTime to one usec will always trigger
	 * a timeout, so we never send any probe resp.
	 * A timeout of zero is infinite. */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PRMAXTIME, 1);

	b43_rate_memory_init(dev);
	if (phy->type == B43_PHYTYPE_LCN)
		b43_basic_rates_init(dev);
	b43_set_phytxctl_defaults(dev);

	/* Minimum Contention Window */
	if (phy->type == B43_PHYTYPE_B)
		b43_shm_write16(dev, B43_SHM_SCRATCH, B43_SHM_SC_MINCONT, 0x1F);
	else
		b43_shm_write16(dev, B43_SHM_SCRATCH, B43_SHM_SC_MINCONT, 0xF);
	/* Maximum Contention Window */
	b43_shm_write16(dev, B43_SHM_SCRATCH, B43_SHM_SC_MAXCONT, 0x3FF);

	/* write phytype and phyvers */
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PHYTYPE, phy->type);
	b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_PHYVER, phy->rev);
	if (phy->type == B43_PHYTYPE_HT)
		b43_ht_txcore_write(dev);

	err = b43_txfifo_init_ht(dev);
	if (err) {
		b43err(dev->wl, "Cannot initialize the TX FIFOs (%d)\n", err);
		goto err_chip_exit;
	}

	b43dbg(dev->wl, "init: DMA\n");

	if (b43_bus_host_is_pcmcia(dev->dev) ||
	    b43_bus_host_is_sdio(dev->dev)) {
		dev->__using_pio_transfers = true;
		err = b43_pio_init(dev);
	} else if (dev->use_pio && phy->type == B43_PHYTYPE_AC) {
		/*
		 * pio.c reads the receive header in the pre-AC layouts only, so
		 * the AC stays on DMA, also after a fatal DMA error asked for
		 * PIO.
		 */
		b43err(dev->wl, "PIO is not supported on the AC-PHY, using DMA\n");
		dev->use_pio = false;
		dev->__using_pio_transfers = false;
		err = b43_dma_init(dev);
	} else if (dev->use_pio) {
		b43warn(dev->wl, "Forced PIO by use_pio module parameter. "
			"This should not be needed and will result in lower "
			"performance.\n");
		dev->__using_pio_transfers = true;
		err = b43_pio_init(dev);
	} else {
		dev->__using_pio_transfers = false;
		err = b43_dma_init(dev);
	}
	if (err)
		goto err_chip_exit;
	if (phy->type == B43_PHYTYPE_LCN40)
		b43_mac_switch_freq(dev, 0);
	b43_rx_lazy_init(dev);
	/* The microcode drops longer frames, by default those over 2352
	 * bytes: a QoS data frame with CCMP and a 2304-byte MSDU is longer.
	 * DMA receives them into several buffers. */
	if ((b43_nphy_ht_enabled(dev) ||
	     ((phy->type == B43_PHYTYPE_LCN ||
	       phy->type == B43_PHYTYPE_LCN40) && b43_ht_enabled(dev))) &&
	    !b43_using_pio_transfers(dev))
		b43_shm_write16(dev, B43_SHM_SHARED, B43_SHM_SH_MAXRXFRMLEN,
				B43_DMA_RX_MAX_FRAME_LEN);
	if (dev->phy.nphy_ht)
		b43_macstat_update(dev, false);
	b43_ampdu_tx_restart(dev);
	b43_qos_init(dev);
	/* Both stock drivers captured at the bus write it once, here. */
	if (phy->type == B43_PHYTYPE_AC)
		b43_write32(dev, B43_MMIO_UNK_3DC, 10000000);
	b43_set_synth_pu_delay(dev, 1);

	b43_bus_powerup(dev, !(sprom->boardflags_lo & B43_BFL_XTAL_NOSLOW));
	/*
	 * Clear the whole address match table before anything is put in it. The
	 * stock driver does this from its own core init, all 64 rows, and it
	 * matters because a row left over with its valid flag set matches an
	 * address nobody asked for.
	 */
	if (b43_amt_wide(dev)) {
		u16 i;

		for (i = 0; i < B43_AMT_WIDE_ENTRIES; i++)
			b43_amt_write(dev, i, NULL, 0);
	}

	b43dbg(dev->wl, "init: address match and keys\n");
	/* Wake for every DTIM until mac80211 says otherwise, as brcms_c_init() */
	b43_set_beacon_listen_interval(dev, 0);
	b43_upload_card_macaddress(dev);
	b43_security_init(dev);
	/* The AC's comes with its PHY's init, see b43_phy_ac_shm_mac_config_block() */
	if (phy->type != B43_PHYTYPE_AC)
		b43_shm_mac_config_block(dev, 1, 1);
	b43_txbf_init(dev);

	/* The AC PHY comes up after the MAC is set up, see b43_chip_init(). */
	if (phy->type == B43_PHYTYPE_AC) {
		b43dbg(dev->wl, "init: PHY\n");
		err = b43_phy_bringup(dev);
		if (err)
			goto err_dma_free;
	}

	ieee80211_wake_queues(dev->wl->hw);

	b43_set_status(dev, B43_STAT_INITIALIZED);

out:
	return err;

err_dma_free:
	b43_dma_free(dev);
	b43_pio_free(dev);
	b43_gpio_cleanup(dev);
	goto err_busdown;
err_chip_exit:
	if (phy->type == B43_PHYTYPE_AC)
		b43_gpio_cleanup(dev);
	else
		b43_chip_exit(dev);
err_busdown:
	b43_bus_may_powerdown(dev);
	B43_WARN_ON(b43_status(dev) != B43_STAT_UNINIT);
	return err;
}

static int b43_op_add_interface(struct ieee80211_hw *hw,
				struct ieee80211_vif *vif)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;
	int err = -EOPNOTSUPP;

	/* TODO: allow AP devices to coexist */

	if (vif->type != NL80211_IFTYPE_AP &&
	    vif->type != NL80211_IFTYPE_MESH_POINT &&
	    vif->type != NL80211_IFTYPE_STATION &&
	    vif->type != NL80211_IFTYPE_ADHOC)
		return -EOPNOTSUPP;

	mutex_lock(&wl->mutex);
	dev = wl->current_dev;
	if (wl->operating) {
		unsigned int i;

		const u8 *block;

		if (vif->type != NL80211_IFTYPE_AP ||
		    wl->if_type != NL80211_IFTYPE_AP)
			goto out_mutex_unlock;
		if (b43_mbss_shm_core(dev->dev->core_rev) &&
		    !b43_mbss_shm(dev)) {
			b43warn(wl, "Further APs need ucode %u, not %u.%u\n",
				B43_MBSS_SHM_FW_REV, dev->fw.rev, dev->fw.patch);
			goto out_mutex_unlock;
		}
		if (!b43_mbss_shm(dev) &&
		    (dev->phy.type != B43_PHYTYPE_AC || !b43_amt_wide(dev)))
			goto out_mutex_unlock;
		/*
		 * The BCM4331's ucode matches one base address under a mask:
		 * an AP outside that block gets no frames at all. Only warn:
		 * refusing it makes hostapd fail every AP on the radio.
		 */
		block = b43_mbss_block(wl);
		if (b43_mbss_shm(dev) && block &&
		    (memcmp(vif->addr, block, ETH_ALEN - 1) ||
		     ((vif->addr[5] ^ block[5]) & ~(B43_MBSS_MAX - 1))))
			b43warn(wl, "AP %pM gets no frames: outside the BSSID block of %pM\n",
				vif->addr, block);
		for (i = 0; i < ARRAY_SIZE(wl->mbss_vif); i++) {
			if (wl->mbss_vif[i])
				continue;
			wl->mbss_vif[i] = vif;
			if (b43_status(dev) >= B43_STAT_INITIALIZED)
				b43_mbss_match(dev, i, vif->addr);
			b43dbg(wl, "Adding further AP interface %u\n", i);
			err = 0;
			break;
		}
		mutex_unlock(&wl->mutex);
		return err;
	}

	b43dbg(wl, "Adding Interface type %d\n", vif->type);

	if (vif->type != NL80211_IFTYPE_STATION && !dev->fw.layout.tpl)
		goto out_mutex_unlock;

	wl->operating = true;
	wl->vif = vif;
	wl->if_type = vif->type;
	ether_addr_copy(wl->mac_addr, vif->addr);

	b43_adjust_opmode(dev);
	b43_set_pretbtt(dev);
	b43_set_synth_pu_delay(dev, 0);
	b43_upload_card_macaddress(dev);

	err = 0;
 out_mutex_unlock:
	mutex_unlock(&wl->mutex);

	if (err == 0)
		b43_op_bss_info_changed(hw, vif, &vif->bss_conf, ~0);

	return err;
}

static void b43_op_remove_interface(struct ieee80211_hw *hw,
				    struct ieee80211_vif *vif)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = wl->current_dev;
	struct ieee80211_vif *next = NULL;
	unsigned int i;
	int slot;

	b43dbg(wl, "Removing Interface type %d\n", vif->type);

	mutex_lock(&wl->mutex);

	slot = b43_mbss_slot(wl, vif);
	if (slot >= 0) {
		wl->mbss_vif[slot] = NULL;
		ieee80211_purge_tx_queue(hw, &wl->mbss_bc[slot]);
		if (b43_status(dev) >= B43_STAT_INITIALIZED)
			b43_mbss_match(dev, slot, NULL);
		mutex_unlock(&wl->mutex);
		return;
	}

	B43_WARN_ON(!wl->operating);
	B43_WARN_ON(wl->vif != vif);

	/* A further AP interface takes over the beacon template. */
	for (i = 0; i < ARRAY_SIZE(wl->mbss_vif); i++) {
		next = wl->mbss_vif[i];
		if (next)
			break;
	}
	if (next) {
		wl->mbss_vif[i] = NULL;
		ieee80211_purge_tx_queue(hw, &wl->mbss_bc[i]);
		if (b43_amt_wide(dev))
			b43_amt_write(dev, B43_AMT_MBSS(i), NULL, 0);
		wl->vif = next;
		ether_addr_copy(wl->mac_addr, next->addr);
		b43_upload_card_macaddress(dev);
		mutex_unlock(&wl->mutex);
		b43_op_bss_info_changed(hw, next, &next->bss_conf, ~0);
		return;
	}
	wl->vif = NULL;
	wl->ps_enabled = false;

	wl->operating = false;

	b43_adjust_opmode(dev);
	eth_zero_addr(wl->mac_addr);
	b43_upload_card_macaddress(dev);

	mutex_unlock(&wl->mutex);
}

static int b43_op_start(struct ieee80211_hw *hw)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = wl->current_dev;
	int did_init = 0;
	int err = 0;

	/* Kill all old instance specific information to make sure
	 * the card won't use it in the short timeframe between start
	 * and mac80211 reconfiguring it. */
	eth_zero_addr(wl->bssid);
	eth_zero_addr(wl->mac_addr);
	wl->filter_flags = 0;
	wl->radiotap_enabled = false;
	b43_qos_clear(wl);
	b43_beacon_reset(wl);
	wl->radio_enabled = true;

	mutex_lock(&wl->mutex);

	if (b43_status(dev) < B43_STAT_INITIALIZED) {
		err = b43_wireless_core_init(dev);
		if (err)
			goto out_mutex_unlock;
		did_init = 1;
	}

	if (b43_status(dev) < B43_STAT_STARTED) {
		err = b43_wireless_core_start(dev);
		if (err) {
			if (did_init)
				b43_wireless_core_exit(dev);
			goto out_mutex_unlock;
		}
	}

	/* XXX: only do if device doesn't support rfkill irq */
	wiphy_rfkill_start_polling(hw->wiphy);

 out_mutex_unlock:
	mutex_unlock(&wl->mutex);

	/*
	 * Configuration may have been overwritten during initialization.
	 * Reload the configuration, but only if initialization was
	 * successful. Reloading the configuration after a failed init
	 * may hang the system.
	 */
	if (!err)
		b43_op_config(hw, -1, ~0);

	return err;
}

static void b43_op_stop(struct ieee80211_hw *hw, bool suspend)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = wl->current_dev;

	b43_beacon_stop(wl);

	if (!dev)
		goto out;

	mutex_lock(&wl->mutex);
	if (b43_status(dev) >= B43_STAT_STARTED) {
		dev = b43_wireless_core_stop(dev);
		if (!dev)
			goto out_unlock;
	}
	b43_wireless_core_exit(dev);
	wl->radio_enabled = false;

out_unlock:
	mutex_unlock(&wl->mutex);
out:
	cancel_work_sync(&(wl->txpower_adjust_work));
	cancel_delayed_work_sync(&wl->ps_work);
}

static int b43_op_beacon_set_tim(struct ieee80211_hw *hw,
				 struct ieee80211_sta *sta, bool set)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);

	b43_beacon_update(wl);

	return 0;
}

static void b43_op_sta_notify(struct ieee80211_hw *hw,
			      struct ieee80211_vif *vif,
			      enum sta_notify_cmd notify_cmd,
			      struct ieee80211_sta *sta)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = READ_ONCE(wl->current_dev);

	B43_WARN_ON(!vif || (wl->vif != vif && b43_mbss_slot(wl, vif) < 0));
	if (dev && b43_ampdu_tx_host(dev))
		b43_ampdu_tx_sta_ps(wl, sta, notify_cmd == STA_NOTIFY_SLEEP);
}

static void b43_op_sta_pre_rcu_remove(struct ieee80211_hw *hw,
				      struct ieee80211_vif *vif,
				      struct ieee80211_sta *sta)
{
	b43_ampdu_tx_sta_drop(hw_to_b43_wl(hw), sta);
}

/*
 * An AP's station that is authorized without a slot has no pairwise key in
 * the hardware: an open BSS, or keys left to mac80211. It is beamformed as
 * wl 7.14 does on an open BSS, without an address match row; it loses the
 * slot when it is no longer authorized. With a key, the key took the slot
 * first (b43_op_set_key()).
 */
static int b43_op_sta_state(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    struct ieee80211_sta *sta,
			    enum ieee80211_sta_state old_state,
			    enum ieee80211_sta_state new_state)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;
	bool removed = old_state == IEEE80211_STA_NONE &&
		       new_state == IEEE80211_STA_NOTEXIST;

	if (old_state == IEEE80211_STA_NOTEXIST &&
	    new_state == IEEE80211_STA_NONE)
		((struct b43_sta *)sta->drv_priv)->vif = vif;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (!dev || b43_status(dev) < B43_STAT_INITIALIZED)
		return 0;

	/* The rates of a station are known once it associates */
	if ((old_state == IEEE80211_STA_NOTEXIST &&
	     new_state == IEEE80211_STA_NONE) ||
	    removed || new_state == IEEE80211_STA_ASSOC)
		b43_update_cck_rx(dev, sta, !removed);

	if (vif->type == NL80211_IFTYPE_AP) {
		if (old_state == IEEE80211_STA_ASSOC &&
		    new_state == IEEE80211_STA_AUTHORIZED)
			b43_txbf_link(dev, vif, sta, B43_TXBF_NO_ROW);
		else if (old_state == IEEE80211_STA_AUTHORIZED &&
			 new_state == IEEE80211_STA_ASSOC)
			b43_txbf_unlink(dev, sta);
	}
	return 0;
}

static void b43_op_sw_scan_start_notifier(struct ieee80211_hw *hw,
					  struct ieee80211_vif *vif,
					  const u8 *mac_addr)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (dev && (b43_status(dev) >= B43_STAT_INITIALIZED)) {
		/* Disable CFP update during scan on other channels. */
		b43_hf_write(dev, b43_hf_read(dev) | B43_HF_SKCFPUP);
		wl->cck_scanning = true;
		b43_update_cck_rx(dev, NULL, false);
	}
	/* mac80211 announces power save to the AP before leaving its
	 * channel, and the station stays awake until the scan completes.
	 */
	wl->ps_scanning = true;
	cancel_delayed_work(&wl->ps_work);
	if (dev && b43_status(dev) >= B43_STAT_STARTED && dev->ps) {
		dev->ps = false;
		b43_power_saving_ctl_bits(dev, 0);
	}
}

static void b43_op_sw_scan_complete_notifier(struct ieee80211_hw *hw,
					     struct ieee80211_vif *vif)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (dev && (b43_status(dev) >= B43_STAT_INITIALIZED)) {
		/* Re-enable CFP update. */
		b43_hf_write(dev, b43_hf_read(dev) & ~B43_HF_SKCFPUP);
		wl->cck_scanning = false;
		b43_update_cck_rx(dev, NULL, false);
	}
	wl->ps_scanning = false;
	if (wl->ps_enabled) {
		wl->ps_last = jiffies;
		schedule_delayed_work(&wl->ps_work,
				      msecs_to_jiffies(b43_ps_timeout(wl)));
	}
}

/* Whether every frame from mac80211 has got its TX status. */
static bool b43_tx_flushed(struct b43_wl *wl)
{
	struct b43_wldev *dev;
	bool flushed = true;

	guard(mutex)(&wl->mutex);
	dev = wl->current_dev;
	if (dev && b43_status(dev) >= B43_STAT_STARTED)
		flushed = b43_tx_empty(dev);

	return flushed;
}

/* Wait up to 500 ms for the queued frames, whether or not mac80211 asks to
 * drop them. */
static void b43_op_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 u32 queues, bool drop)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	bool flushed;

	if (read_poll_timeout(b43_tx_flushed, flushed, flushed,
			      2000, 500 * USEC_PER_MSEC, false, wl))
		b43dbg(wl, "TX flush timed out\n");
}

static int b43_op_get_survey(struct ieee80211_hw *hw, int idx,
			     struct survey_info *survey)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = wl->current_dev;
	struct ieee80211_conf *conf = &hw->conf;

	if (idx != 0)
		return -ENOENT;

	survey->channel = conf->chandef.chan;
	/* link_noise stays 0 until a noise measurement completes. */
	if (dev->stats.link_noise) {
		survey->filled = SURVEY_INFO_NOISE_DBM;
		survey->noise = dev->stats.link_noise;
	}

	return 0;
}

/* mac80211 sends a peer only MCS that are in our own RX MCS set, up to the
 * TX stream limit.
 */
static void b43_ht_set_chains_cap(struct b43_wldev *dev,
				  struct ieee80211_sta_ht_cap *ht)
{
	unsigned int tx_streams = hweight8(dev->txchain);
	unsigned int rx_streams = hweight8(dev->rxchain);
	unsigned int highest, i;

	/* MCS 7 per stream, at the widest width and guard interval announced */
	if (ht->cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40)
		highest = ht->cap & IEEE80211_HT_CAP_SGI_40 ? 150 : 135;
	else
		highest = ht->cap & IEEE80211_HT_CAP_SGI_20 ? 72 : 65;

	for (i = 1; i < 4; i++)
		ht->mcs.rx_mask[i] = i < rx_streams ? 0xff : 0;
	ht->mcs.rx_highest = cpu_to_le16(highest * rx_streams);
	ht->mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;
	if (tx_streams != rx_streams)
		ht->mcs.tx_params |= IEEE80211_HT_MCS_TX_RX_DIFF |
				     FIELD_PREP(IEEE80211_HT_MCS_TX_MAX_STREAMS_MASK,
						tx_streams - 1);
	/* STBC sends one stream on both cores. Without this, mac80211 also
	 * hides the peer's RX STBC from rate control. wl announces none on
	 * the HT-PHY.
	 */
	if (tx_streams > 1 && dev->phy.nphy_ht)
		ht->cap |= IEEE80211_HT_CAP_TX_STBC;
	else
		ht->cap &= ~IEEE80211_HT_CAP_TX_STBC;
}

/* Both bands with HT: the 2.4 GHz one, and the HT-PHY's 5 GHz one */
static void b43_ht_set_chains(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;

	if (wl->band_2ghz_ht.ht_cap.ht_supported)
		b43_ht_set_chains_cap(dev, &wl->band_2ghz_ht.ht_cap);
	if (wl->band_5ghz_ht.ht_cap.ht_supported)
		b43_ht_set_chains_cap(dev, &wl->band_5ghz_ht.ht_cap);
}

/* mac80211 allows this only while the device is stopped. */
static int b43_op_set_antenna(struct ieee80211_hw *hw, int radio_idx,
			      u32 tx_ant, u32 rx_ant)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = wl->current_dev;

	if (!tx_ant || !rx_ant)
		return -EINVAL;

	guard(mutex)(&wl->mutex);
	dev->txchain = tx_ant;
	dev->rxchain = rx_ant;
	if (b43_ht_enabled(dev))
		b43_ht_set_chains(dev);

	return 0;
}

static int b43_op_get_antenna(struct ieee80211_hw *hw, int radio_idx,
			      u32 *tx_ant, u32 *rx_ant)
{
	struct b43_wl *wl = hw_to_b43_wl(hw);
	struct b43_wldev *dev = wl->current_dev;

	guard(mutex)(&wl->mutex);
	*tx_ant = dev->txchain;
	*rx_ant = dev->rxchain;

	return 0;
}

static const struct ieee80211_ops b43_hw_ops = {
	.add_chanctx = ieee80211_emulate_add_chanctx,
	.remove_chanctx = ieee80211_emulate_remove_chanctx,
	.change_chanctx = ieee80211_emulate_change_chanctx,
	.switch_vif_chanctx = ieee80211_emulate_switch_vif_chanctx,
	.tx			= b43_op_tx,
	.wake_tx_queue		= b43_op_wake_tx_queue,
	.can_aggregate_in_amsdu	= b43_op_can_aggregate_in_amsdu,
	.conf_tx		= b43_op_conf_tx,
	.add_interface		= b43_op_add_interface,
	.remove_interface	= b43_op_remove_interface,
	.config			= b43_op_config,
	.bss_info_changed	= b43_op_bss_info_changed,
	.configure_filter	= b43_op_configure_filter,
	.set_key		= b43_op_set_key,
	.update_tkip_key	= b43_op_update_tkip_key,
	.get_stats		= b43_op_get_stats,
	.get_tsf		= b43_op_get_tsf,
	.set_tsf		= b43_op_set_tsf,
	.start			= b43_op_start,
	.stop			= b43_op_stop,
	.set_tim		= b43_op_beacon_set_tim,
	.sta_notify		= b43_op_sta_notify,
	.release_buffered_frames = b43_op_release_buffered_frames,
	.sta_pre_rcu_remove	= b43_op_sta_pre_rcu_remove,
	.sta_state		= b43_op_sta_state,
	.sw_scan_start		= b43_op_sw_scan_start_notifier,
	.sw_scan_complete	= b43_op_sw_scan_complete_notifier,
	.flush			= b43_op_flush,
	.get_survey		= b43_op_get_survey,
	.ampdu_action		= b43_ampdu_action,
	.set_antenna		= b43_op_set_antenna,
	.get_antenna		= b43_op_get_antenna,
	.rfkill_poll		= b43_rfkill_poll,
};

/* Hard-reset the chip. Do not call this directly.
 * Use b43_controller_restart()
 */
static void b43_chip_reset(struct work_struct *work)
{
	struct b43_wldev *dev =
	    container_of(work, struct b43_wldev, restart_work);
	struct b43_wl *wl = dev->wl;
	struct b43_key *keys = NULL;
	int err = 0;
	int prev_status;

	mutex_lock(&wl->mutex);

	prev_status = b43_status(dev);
	/* Bring the device down... */
	if (prev_status >= B43_STAT_STARTED) {
		dev = b43_wireless_core_stop(dev);
		if (!dev) {
			err = -ENODEV;
			goto out;
		}
	}
	if (prev_status >= B43_STAT_INITIALIZED) {
		keys = b43_keys_save(dev);
		b43_wireless_core_exit(dev);
	}

	/* ...and up again. */
	if (prev_status >= B43_STAT_INITIALIZED) {
		err = b43_wireless_core_init(dev);
		if (err)
			goto out;
		b43_keys_restore(dev, keys);
		keys = NULL;
	}
	if (prev_status >= B43_STAT_STARTED) {
		err = b43_wireless_core_start(dev);
		if (err) {
			b43_wireless_core_exit(dev);
			goto out;
		}
	}
out:
	kfree(keys);
	if (err)
		wl->current_dev = NULL; /* Failed to init the dev. */
	mutex_unlock(&wl->mutex);

	if (err) {
		b43err_restart(wl, "Controller restart FAILED\n");
		return;
	}

	/* reload configuration */
	b43_op_config(wl->hw, -1, ~0);
	if (wl->vif)
		b43_op_bss_info_changed(wl->hw, wl->vif, &wl->vif->bss_conf, ~0);

	b43info(wl, "Controller restarted\n");
}

/*
 * Up to B43_MBSS_MAX APs on one channel and beacon interval (AC, BCM4331,
 * BCM43217).
 */
static const struct ieee80211_iface_limit b43_if_limits_ac[] = {
	{ .max = B43_MBSS_MAX, .types = BIT(NL80211_IFTYPE_AP) },
};

static const struct ieee80211_iface_combination b43_if_comb_ac = {
	.limits = b43_if_limits_ac,
	.n_limits = ARRAY_SIZE(b43_if_limits_ac),
	.max_interfaces = B43_MBSS_MAX,
	.num_different_channels = 1,
	.beacon_int_infra_match = true,
};

static const struct ieee80211_iface_combination b43_if_comb_dfs = {
	.limits = b43_if_limits_ac,
	.n_limits = ARRAY_SIZE(b43_if_limits_ac),
	.max_interfaces = B43_MBSS_MAX,
	.num_different_channels = 1,
	.beacon_int_infra_match = true,
	.radar_detect_widths = BIT(NL80211_CHAN_WIDTH_20_NOHT) |
			       BIT(NL80211_CHAN_WIDTH_20) |
			       BIT(NL80211_CHAN_WIDTH_40) |
			       BIT(NL80211_CHAN_WIDTH_80),
};

/*
 * What the AC PHY tells cfg80211 and mac80211 it can do in HT and VHT. The
 * starting point is what the stock driver puts in its beacon (agcombo,
 * 7.14.43, ch36/80): HT 20/40 with the short guard interval on both, SM
 * power save disabled; VHT at 80 MHz with the short guard interval; MCS 0-7
 * and 0-9 on every receive chain; A-MPDUs of up to 64 KiB in HT and 1 MiB
 * in VHT (exponent 7), MPDUs 8 us apart (A-MPDU parameters 0x1b, VHT
 * capabilities 0x0f8259b2). Left out, because b43 does not do them:
 *
 *  - transmitting on more streams than the board has TX chains: HT MCS
 *    and VHT MCS 0-9 go out on up to the txchain's, in the layout of the
 *    stock drivers' descriptors (b43_txhdr_ac_ht(), b43_txhdr_ac_vht());
 *  - the long MPDUs and A-MSDUs, beyond the receive buffer;
 *  - beamformee and the link adaptation the stock driver announces on VHT:
 *    nothing configures or decodes them; SU beamformer is announced and
 *    done (b43_txbf_link()).
 *
 * LDPC reception is announced on HT and VHT, as the stock beacon does: the
 * PHY decodes it with 0x01b0 as wl leaves it, 0xa6cb (the R7000's
 * mmio-cold-5g36-80, records #6600 and #24657; the RT-AC66U B1's
 * read-backs), which b43's PHY init writes as well. A VHT frame is sent
 * with LDPC when mac80211 asks, for a station that receives it, as every
 * VHT frame of the stock driver's is.
 *
 * The stock beacon carries the 4360's three streams; the streams here are
 * the board's chains (b43_setup_chains()), the ones the PHY also uses for
 * receiving and transmitting.
 */
static void b43_ac_set_ht_vht_cap(struct b43_wldev *dev,
				  struct ieee80211_supported_band *band)
{
	struct ieee80211_sta_ht_cap *ht = &band->ht_cap;
	struct ieee80211_sta_vht_cap *vht = &band->vht_cap;
	unsigned int nss = hweight8(dev->rxchain);
	unsigned int tx_nss = hweight8(dev->txchain);
	unsigned int i;
	u16 map = 0, tx_map = 0;

	memset(ht, 0, sizeof(*ht));
	ht->ht_supported = true;
	ht->cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		  IEEE80211_HT_CAP_LDPC_CODING |
		  IEEE80211_HT_CAP_SGI_20 |
		  IEEE80211_HT_CAP_SGI_40 |
		  FIELD_PREP(IEEE80211_HT_CAP_SM_PS, WLAN_HT_CAP_SM_PS_DISABLED);
	ht->ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K;
	ht->ampdu_density = IEEE80211_HT_MPDU_DENSITY_8;
	for (i = 0; i < nss; i++)
		ht->mcs.rx_mask[i] = 0xff;
	ht->mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;
	if (tx_nss != nss)
		ht->mcs.tx_params |= IEEE80211_HT_MCS_TX_RX_DIFF |
			FIELD_PREP(IEEE80211_HT_MCS_TX_MAX_STREAMS_MASK, tx_nss - 1);

	for (i = 0; i < 8; i++) {
		map |= (i < nss ? IEEE80211_VHT_MCS_SUPPORT_0_9 :
				  IEEE80211_VHT_MCS_NOT_SUPPORTED) << (2 * i);
		tx_map |= (i < tx_nss ? IEEE80211_VHT_MCS_SUPPORT_0_9 :
					IEEE80211_VHT_MCS_NOT_SUPPORTED) << (2 * i);
	}
	memset(vht, 0, sizeof(*vht));
	vht->vht_supported = true;
	vht->cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_3895 |
		   IEEE80211_VHT_CAP_RXLDPC |
		   IEEE80211_VHT_CAP_SHORT_GI_80 |
		   IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK;
	vht->vht_mcs.rx_mcs_map = cpu_to_le16(map);
	vht->vht_mcs.tx_mcs_map = cpu_to_le16(tx_map);
	/*
	 * Beamforming to a beamformee, on the chains (b43_txbf_link()), as wl
	 * 7.14's beacon announces it with txbf (mmio-txbf-5g36-80.zip: VHT
	 * capabilities 0x0f824832, SU beamformer and two sounding dimensions
	 * on three chains, against 0x03800032 without).
	 */
	if (modparam_txbf && tx_nss > 1)
		vht->cap |= IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE |
			    FIELD_PREP(IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK,
				       tx_nss - 1);
}

/*
 * The board's RX and TX chains, as masks of the PHY's cores: the SROM's (or
 * NVRAM's) rxchain and txchain, within the chains the PHY can have. Those are
 * three on the AC-PHY (the 4366's four would need wider masks), two on its
 * 2x2 parts: the BCM4352, whose core 2 is present but not wired, and the
 * BCM4360 of the MacBooks (boardtype 0x117, the MacBookAir6,1, and 0x137),
 * whose SROM has rxchain 3. Three on the HT-PHY, two on the N-PHY, one on
 * the older PHYs. An unset rxchain is all of them (the R7000's 2.4 GHz card
 * has none), an unset txchain the RX chains. On the AC-PHY, whose TX core
 * table follows the RX chains (the coremask), the TX chains stay within
 * those.
 *
 * It needs only the SROM and the ids. The AC-PHY takes its coremask, the
 * chains wired to the front end, from here too, so that it does not follow
 * dev->rxchain should set_antenna ever change that.
 */
void b43_board_chains(struct b43_wldev *dev, u8 *rxchain, u8 *txchain)
{
	const struct ssbn_sprom *sprom = dev->dev->bus_sprom;
	u16 chip = dev->dev->chip_id;
	u16 board = dev->dev->board_type;
	u8 cap, rx, tx;

	switch (dev->phy.type) {
	case B43_PHYTYPE_AC:
		if (chip == 0x4352 ||
		    (chip == 0x4360 && (board == 0x117 || board == 0x137)))
			cap = 0x3;
		else
			cap = 0x7;
		break;
	case B43_PHYTYPE_HT:
		cap = 0x7;
		break;
	case B43_PHYTYPE_N:
		cap = 0x3;
		break;
	default:
		cap = 0x1;
	}

	rx = sprom->rxchain & cap ? : cap;
	tx = sprom->txchain & cap ? : rx;
	if (dev->phy.type == B43_PHYTYPE_AC)
		tx = tx & rx ? : rx;
	*rxchain = rx;
	*txchain = tx;
}

/*
 * dev->rxchain and dev->txchain, for every PHY. Only the cores with HT and
 * the AC-PHY use them; on the others no frame has HT rates.
 */
static void b43_setup_chains(struct b43_wldev *dev)
{
	b43_board_chains(dev, &dev->rxchain, &dev->txchain);
}

static int b43_setup_bands(struct b43_wldev *dev,
			   bool have_2ghz_phy, bool have_5ghz_phy)
{
	struct ieee80211_hw *hw = dev->wl->hw;
	struct b43_phy *phy = &dev->phy;
	struct ieee80211_supported_band *band_2g = &b43_band_2GHz;
	bool limited_5g;

	/* We don't support all 2 GHz channels on some devices */
	if (phy->radio_ver == 0x2057 && phy->radio_rev == 9)
		band_2g = &b43_band_2ghz_no_ch14;
	else if (phy->radio_ver == 0x2057 && phy->radio_rev == 14)
		band_2g = &b43_band_2ghz_limited;
	limited_5g = phy->radio_ver == 0x2057 &&
		     phy->radio_rev == 9;

	b43_setup_chains(dev);

	if (have_2ghz_phy)
		hw->wiphy->bands[NL80211_BAND_2GHZ] = band_2g;
	if (dev->phy.type == B43_PHYTYPE_AC && have_2ghz_phy) {
		struct ieee80211_supported_band *band = &dev->wl->band_2ghz_ht;

		/*
		 * HT on 2.4 GHz as on 5 GHz, at 20 and 40 MHz. VHT only with
		 * vht2g, and then without what needs 80 MHz or the sounding:
		 * the short guard interval at 80 MHz and the beamformer.
		 */
		*band = b43_band_2GHz;
		b43_ac_set_ht_vht_cap(dev, band);
		if (modparam_vht2g)
			band->vht_cap.cap &=
				~(IEEE80211_VHT_CAP_SHORT_GI_80 |
				  IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE |
				  IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK);
		else
			memset(&band->vht_cap, 0, sizeof(band->vht_cap));
		hw->wiphy->bands[NL80211_BAND_2GHZ] = band;
	}
	if (dev->phy.type == B43_PHYTYPE_AC) {
		/* A rate and its fallbacks, a block each. */
		hw->max_rates = B43_TXH_AC_RATES;
		ieee80211_hw_set(hw, AMPDU_AGGREGATION);
		/*
		 * A-MSDUs come in pieces, which b43_rx_amsdu() joins. They
		 * are not asked for inside A-MPDUs (SUPPORTS_AMSDU_IN_AMPDU):
		 * joining copies every piece, which costs a three-stream
		 * client's upload a fifth on a BCM4708 (EA6900, 386 against
		 * 310 Mbit/s), and gains a two-stream one nothing (RT-AC66U
		 * B1 with a OnePlus Nord 2, near and at -74 dBm).
		 */
		/*
		 * mac80211 builds A-MSDUs from what waits (b43_tx_pull()), on
		 * its fast transmit path only, of frames that are worth it
		 * (b43_op_can_aggregate_in_amsdu()).
		 */
		ieee80211_hw_set(hw, TX_AMSDU);
		/*
		 * The subframes stay on the frag_list, each mapped into a DMA
		 * slot of its own (dma_tx_map_payload()): otherwise mac80211
		 * copies every A-MSDU into one buffer first.
		 */
		ieee80211_hw_set(hw, TX_FRAG_LIST);
		hw->max_tx_fragments = B43_TX_MAX_FRAGS;
		ieee80211_hw_set(hw, SUPPORT_FAST_XMIT);
		/*
		 * Airtime queue limits: mac80211 estimates each frame's
		 * airtime when it hands it out and takes it back on its
		 * status, which every frame gets (b43_dma_handle_txstatus(),
		 * free_descriptor_buffer()), and holds what a station has in
		 * flight to its limit, so the rings do not fill with one
		 * station's backlog.
		 */
		wiphy_ext_feature_set(hw->wiphy, NL80211_EXT_FEATURE_AQL);
		hw->max_tx_aggregation_subframes = IEEE80211_MAX_AMPDU_BUF_HT;
		hw->max_rx_aggregation_subframes = IEEE80211_MAX_AMPDU_BUF_HT;
		if (have_5ghz_phy) {
			struct ieee80211_supported_band *band =
				&dev->wl->band_5ghz_ac;

			*band = b43_band_5GHz_acphy;
			b43_ac_set_ht_vht_cap(dev, band);
			hw->wiphy->bands[NL80211_BAND_5GHZ] = band;
		}
	} else
	if (dev->phy.type == B43_PHYTYPE_N) {
		if (have_5ghz_phy)
			hw->wiphy->bands[NL80211_BAND_5GHZ] = limited_5g ?
				&b43_band_5GHz_nphy_limited :
				&b43_band_5GHz_nphy;
	} else if (dev->phy.type == B43_PHYTYPE_HT) {
		if (have_5ghz_phy)
			hw->wiphy->bands[NL80211_BAND_5GHZ] =
				&b43_band_5GHz_htphy;
	} else {
		if (have_5ghz_phy)
			hw->wiphy->bands[NL80211_BAND_5GHZ] = &b43_band_5GHz_aphy;
	}

	if (dev->phy.nphy_ht) {
		hw->wiphy->available_antennas_tx = dev->txchain;
		hw->wiphy->available_antennas_rx = dev->rxchain;
		/* Station power save, off by default (b43_ps_update()). */
		ieee80211_hw_set(hw, SUPPORTS_PS);
		ieee80211_hw_set(hw, SUPPORTS_DYNAMIC_PS);
		hw->wiphy->flags &= ~WIPHY_FLAG_PS_ON_BY_DEFAULT;
		/* Every frame's TX status says whether it was acknowledged,
		 * also for each A-MPDU member.
		 */
		ieee80211_hw_set(hw, REPORTS_TX_ACK_STATUS);
	}
	/* An HT STA is a QoS STA. The shared legacy band templates stay
	 * unchanged.
	 */
	if (b43_ht_core(dev) && modparam_qos) {
		struct ieee80211_sta_ht_cap ht_cap = { }, *ht = &ht_cap;

		ht->ht_supported = true;
		/* Every RX chain stays awake. The HT-PHY sends BCC only, and
		 * runs 20 and 40 MHz as wl 7.14's beacons on the R6400
		 * announce it: the short guard interval at both widths, CCK
		 * in a 40 MHz BSS (HT capabilities 0x187f at 40 MHz, 0x083d
		 * at 20). The LCN40-PHY as wl 7.14's on the HP 2230 at 40 MHz:
		 * 0x1062, A-MPDU spacing 8 us. The LCN-PHY as wl 6.30's probe
		 * requests on the BCM4313 (the virtual CQ57): 0x182c, A-MPDU
		 * spacing 4 us.
		 */
		ht->cap = IEEE80211_HT_CAP_SM_PS | IEEE80211_HT_CAP_SGI_20;
		if (dev->phy.type == B43_PHYTYPE_HT)
			ht->cap |= IEEE80211_HT_CAP_LDPC_CODING |
				   IEEE80211_HT_CAP_GRN_FLD |
				   IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				   IEEE80211_HT_CAP_SGI_40 |
				   IEEE80211_HT_CAP_DSSSCCK40;
		if (dev->phy.type == B43_PHYTYPE_LCN)
			ht->cap |= IEEE80211_HT_CAP_MAX_AMSDU |
				   IEEE80211_HT_CAP_DSSSCCK40;
		if (dev->phy.type == B43_PHYTYPE_LCN40)
			ht->cap |= IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				   IEEE80211_HT_CAP_SGI_40 |
				   IEEE80211_HT_CAP_DSSSCCK40;
		if (dev->phy.nphy_ht)
			ht->cap |= IEEE80211_HT_CAP_MAX_AMSDU |
				   IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				   IEEE80211_HT_CAP_SGI_40 |
				   IEEE80211_HT_CAP_DSSSCCK40 |
				   FIELD_PREP(IEEE80211_HT_CAP_RX_STBC, 1);
		ht->ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K;
		ht->ampdu_density = dev->phy.type == B43_PHYTYPE_LCN40 ?
				    IEEE80211_HT_MPDU_DENSITY_8 :
				    IEEE80211_HT_MPDU_DENSITY_4;
		ht->mcs.rx_mask[0] = 0xff;
		if (have_2ghz_phy) {
			struct ieee80211_supported_band *band =
				&dev->wl->band_2ghz_ht;

			*band = *hw->wiphy->bands[NL80211_BAND_2GHZ];
			band->ht_cap = ht_cap;
			hw->wiphy->bands[NL80211_BAND_2GHZ] = band;
		}
		/* The HT-PHY's 5 GHz band, the same as its 2.4 GHz one */
		if (dev->phy.type == B43_PHYTYPE_HT && have_5ghz_phy) {
			struct ieee80211_supported_band *band =
				&dev->wl->band_5ghz_ht;

			*band = *hw->wiphy->bands[NL80211_BAND_5GHZ];
			band->ht_cap = ht_cap;
			hw->wiphy->bands[NL80211_BAND_5GHZ] = band;
		}
		b43_ht_set_chains(dev);
	}
	if (b43_ampdu_tx_host(dev)) {
		ieee80211_hw_set(hw, AMPDU_AGGREGATION);
		hw->max_tx_aggregation_subframes = B43_AMPDU_TX_WINDOW;
	}
	if (b43_nphy_ht_enabled(dev) ||
	    (dev->phy.type == B43_PHYTYPE_LCN40 && b43_ht_enabled(dev))) {
		/* mac80211 builds A-MSDUs from what waits (b43_tx_pull()),
		 * on its fast transmit path only, and linearizes them: an
		 * A-MPDU member takes two DMA slots (b43_dma_tx_ampdu()).
		 */
		ieee80211_hw_set(hw, TX_AMSDU);
		ieee80211_hw_set(hw, SUPPORT_FAST_XMIT);
		hw->max_rx_aggregation_subframes = IEEE80211_MAX_AMPDU_BUF_HT;
	}

	dev->phy.supports_2ghz = have_2ghz_phy;
	dev->phy.supports_5ghz = have_5ghz_phy;

	/*
	 * The BCM4331 the same, by its SHM base address; its ucode version is
	 * not known yet here, b43_op_add_interface() checks it.
	 */
	if ((dev->phy.type == B43_PHYTYPE_AC && b43_amt_wide(dev)) ||
	    (dev->phy.type == B43_PHYTYPE_HT &&
	     dev->dev->core_rev == B43_MBSS_SHM_CORE_REV) ||
	    (dev->phy.type == B43_PHYTYPE_N &&
	     dev->dev->core_rev == B43_MBSS_SHM_CORE_REV_N)) {
		hw->wiphy->iface_combinations = &b43_if_comb_ac;
		hw->wiphy->n_iface_combinations = 1;
	}

	/*
	 * An AP on a radar channel needs the combination to say which widths
	 * radar detection covers, or cfg80211 refuses the check. Behind
	 * CONFIG_B43_NEXT_DFS, as ath9k and ath10k do; the pulses are matched
	 * against the short-pulse radar types (radar_ac.c). 20, 40 and 80 MHz:
	 * the widths the detector setup is traced at (b43_phy_ac_radar_arm()).
	 * It is the one above with those widths: the same APs on a radar
	 * channel as on any other (detection is per channel), and on a
	 * channel without radar duty cfg80211 does not look at the widths.
	 */
	if (IS_ENABLED(CONFIG_B43_NEXT_DFS) && have_5ghz_phy &&
	    dev->phy.type == B43_PHYTYPE_AC) {
		hw->wiphy->iface_combinations = &b43_if_comb_dfs;
		hw->wiphy->n_iface_combinations = 1;
	}

	return 0;
}

static void b43_wireless_core_detach(struct b43_wldev *dev)
{
	/* We release firmware that late to not be required to re-request
	 * is all the time when we reinit the core. */
	b43_release_firmware(dev);
	b43_phy_free(dev);
}

static void b43_supported_bands(struct b43_wldev *dev, bool *have_2ghz_phy,
				bool *have_5ghz_phy)
{
	u16 dev_id = 0;

#ifdef CONFIG_B43_NEXT_BCMA
	if (dev->dev->bus_type == B43_BUS_BCMA &&
	    dev->dev->bdev->bus->hosttype == BCMN_HOSTTYPE_PCI)
		dev_id = dev->dev->bdev->bus->host_pci->device;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	if (dev->dev->bus_type == B43_BUS_SSB &&
	    dev->dev->sdev->bus->bustype == SSBN_BUSTYPE_PCI)
		dev_id = dev->dev->sdev->bus->host_pci->device;
#endif
	/* Override with SPROM value if available */
	if (dev->dev->bus_sprom->dev_id)
		dev_id = dev->dev->bus_sprom->dev_id;

	/* Note: below IDs can be "virtual" (not maching e.g. real PCI ID) */
	switch (dev_id) {
	case 0x4324: /* BCM4306 */
	case 0x4312: /* BCM4311 */
	case 0x4319: /* BCM4318 */
	case 0x4328: /* BCM4321 */
	case 0x432b: /* BCM4322 */
	case 0x4350: /* BCM43222 */
	case 0x4353: /* BCM43224 */
	case 0x0576: /* BCM43224 */
	case 0x435f: /* BCM6362 */
	case 0x4331: /* BCM4331 */
	case 0x4359: /* BCM43228 */
	case 0x43a0: /* BCM4360 */
	case 0x43b1: /* BCM4352 */
		/* Dual band devices */
		*have_2ghz_phy = true;
		*have_5ghz_phy = true;
		return;
	case 0x4321: /* BCM4306 */
		/* There are 14e4:4321 PCI devs with 2.4 GHz BCM4321 (N-PHY) */
		if (dev->phy.type != B43_PHYTYPE_G)
			break;
		fallthrough;
	case 0x4313: /* BCM4311 */
	case 0x431a: /* BCM4318 */
	case 0x432a: /* BCM4321 */
	case 0x432d: /* BCM4322 */
	case 0x4352: /* BCM43222 */
	case 0x435a: /* BCM43228 */
	case 0x4333: /* BCM4331 */
	case 0x43a2: /* BCM4360 */
	case 0x43b3: /* BCM4352 */
		/* 5 GHz only devices */
		*have_2ghz_phy = false;
		*have_5ghz_phy = true;
		return;
	case 0x43a1: /* BCM4360 */
	case 0x43b2: /* BCM4352 */
		/* 2.4 GHz only devices */
		*have_2ghz_phy = true;
		*have_5ghz_phy = false;
		return;
	}

	/* As a fallback, try to guess using PHY type */
	switch (dev->phy.type) {
	case B43_PHYTYPE_AC:
		/* Dual-band (BCM4352/4360). Real dev_ids are resolved above;
		 * this only guards the by-PHY fallback. */
		*have_2ghz_phy = true;
		*have_5ghz_phy = true;
		return;
	case B43_PHYTYPE_G:
	case B43_PHYTYPE_N:
	case B43_PHYTYPE_LP:
	case B43_PHYTYPE_HT:
	case B43_PHYTYPE_LCN:
	case B43_PHYTYPE_LCN40:
		*have_2ghz_phy = true;
		*have_5ghz_phy = false;
		return;
	}

	B43_WARN_ON(1);
}

static int b43_wireless_core_attach(struct b43_wldev *dev)
{
	struct b43_wl *wl = dev->wl;
	struct b43_phy *phy = &dev->phy;
	int err;
	u32 tmp;
	bool have_2ghz_phy = false, have_5ghz_phy = false;

	/* Do NOT do any device initialization here.
	 * Do it in wireless_core_init() instead.
	 * This function is for gathering basic information about the HW, only.
	 * Also some structs may be set up here. But most likely you want to have
	 * that in core_init(), too.
	 */

	err = b43_bus_powerup(dev, 0);
	if (err) {
		b43err(wl, "Bus powerup failed\n");
		goto out;
	}

	phy->do_full_init = true;

	/* Try to guess supported bands for the first init needs */
	switch (dev->dev->bus_type) {
#ifdef CONFIG_B43_NEXT_BCMA
	case B43_BUS_BCMA:
		tmp = bcmn_aread32(dev->dev->bdev, BCMN_IOST);
		have_2ghz_phy = !!(tmp & B43_BCMA_IOST_2G_PHY);
		have_5ghz_phy = !!(tmp & B43_BCMA_IOST_5G_PHY);
		break;
#endif
#ifdef CONFIG_B43_NEXT_SSB
	case B43_BUS_SSB:
		if (dev->dev->core_rev >= 5) {
			tmp = ssbn_read32(dev->dev->sdev, SSBN_TMSHIGH);
			have_2ghz_phy = !!(tmp & B43_TMSHIGH_HAVE_2GHZ_PHY);
			have_5ghz_phy = !!(tmp & B43_TMSHIGH_HAVE_5GHZ_PHY);
		} else
			B43_WARN_ON(1);
		break;
#endif
	}

	dev->phy.gmode = have_2ghz_phy;
	b43_wireless_core_reset(dev, dev->phy.gmode);

	/* Get the PHY type. */
	err = b43_phy_versioning(dev);
	if (err)
		goto err_powerdown;

	/* Get real info about supported bands */
	b43_supported_bands(dev, &have_2ghz_phy, &have_5ghz_phy);

	/* We don't support 5 GHz on some PHYs yet */
	if (have_5ghz_phy) {
		switch (dev->phy.type) {
		case B43_PHYTYPE_G:
		case B43_PHYTYPE_LP:
			b43warn(wl, "5 GHz band is unsupported on this PHY\n");
			have_5ghz_phy = false;
		}
	}

	if (!have_2ghz_phy && !have_5ghz_phy) {
		b43err(wl, "b43 can't support any band on this device\n");
		err = -EOPNOTSUPP;
		goto err_powerdown;
	}

	err = b43_phy_allocate(dev);
	if (err)
		goto err_powerdown;

	dev->phy.gmode = have_2ghz_phy;
	b43_wireless_core_reset(dev, dev->phy.gmode);

	err = b43_validate_chipaccess(dev);
	if (err)
		goto err_phy_free;
	err = b43_setup_bands(dev, have_2ghz_phy, have_5ghz_phy);
	if (err)
		goto err_phy_free;

	/* Now set some default "current_dev" */
	if (!wl->current_dev)
		wl->current_dev = dev;
	INIT_WORK(&dev->restart_work, b43_chip_reset);

	dev->phy.ops->switch_analog(dev, 0);
	if (dev->dev->chip_id == BCMN_CHIP_ID_BCM43142)
		b43_bcm43142_phy_pll_ctl(dev, false);
	b43_device_disable(dev, 0);
	b43_bus_may_powerdown(dev);

out:
	return err;

err_phy_free:
	b43_phy_free(dev);
err_powerdown:
	b43_bus_may_powerdown(dev);
	return err;
}

static void b43_one_core_detach(struct b43_bus_dev *dev)
{
	struct b43_wldev *wldev;

	/* Do not cancel ieee80211-workqueue based work here.
	 * See comment in b43_remove(). */

	wldev = b43_bus_get_wldev(dev);
	b43_debugfs_remove_device(wldev);
	b43_wireless_core_detach(wldev);
	list_del(&wldev->list);
	b43_bus_set_wldev(dev, NULL);
}

static int b43_one_core_attach(struct b43_bus_dev *dev, struct b43_wl *wl)
{
	struct b43_wldev *wldev;
	int err;

	wldev = devm_kzalloc(dev->dev, sizeof(*wldev), GFP_KERNEL);
	if (!wldev)
		return -ENOMEM;

	wldev->use_pio = b43_modparam_pio;
	wldev->dev = dev;
	wldev->wl = wl;
	b43_set_status(wldev, B43_STAT_UNINIT);
	wldev->bad_frames_preempt = modparam_bad_frames_preempt;
	INIT_LIST_HEAD(&wldev->list);
	init_completion(&wldev->fw_load_complete);
	if (wldev->fw_load_complete.sem == NULL)
		return -ENOMEM;
	ratelimit_state_init(&wldev->txerr_dump_rs,
			     B43_AC_TXERR_DUMP_INTERVAL, 1);
	ratelimit_set_flags(&wldev->txerr_dump_rs, RATELIMIT_MSG_ON_RELEASE);

	err = b43_wireless_core_attach(wldev);
	if (err)
		return err;

	b43_bus_set_wldev(dev, wldev);
	b43_debugfs_add_device(wldev);

	return 0;
}

#define IS_PDEV(pdev, _vendor, _device, _subvendor, _subdevice)		( \
	(pdev->vendor == PCI_VENDOR_ID_##_vendor) &&			\
	(pdev->device == _device) &&					\
	(pdev->subsystem_vendor == PCI_VENDOR_ID_##_subvendor) &&	\
	(pdev->subsystem_device == _subdevice)				)

#ifdef CONFIG_B43_NEXT_SSB
static void b43_sprom_fixup(struct ssbn_bus *bus)
{
	struct pci_dev *pdev;

	/* boardflags workarounds */
	if (bus->boardinfo.vendor == SSBN_BOARDVENDOR_DELL &&
	    bus->chip_id == 0x4301 && bus->sprom.board_rev == 0x74)
		bus->sprom.boardflags_lo |= B43_BFL_BTCOEXIST;
	if (bus->boardinfo.vendor == PCI_VENDOR_ID_APPLE &&
	    bus->boardinfo.type == 0x4E && bus->sprom.board_rev > 0x40)
		bus->sprom.boardflags_lo |= B43_BFL_PACTRL;
	if (bus->bustype == SSBN_BUSTYPE_PCI) {
		pdev = bus->host_pci;
		if (IS_PDEV(pdev, BROADCOM, 0x4318, ASUSTEK, 0x100F) ||
		    IS_PDEV(pdev, BROADCOM, 0x4320,    DELL, 0x0003) ||
		    IS_PDEV(pdev, BROADCOM, 0x4320,      HP, 0x12f8) ||
		    IS_PDEV(pdev, BROADCOM, 0x4320, LINKSYS, 0x0015) ||
		    IS_PDEV(pdev, BROADCOM, 0x4320, LINKSYS, 0x0014) ||
		    IS_PDEV(pdev, BROADCOM, 0x4320, LINKSYS, 0x0013) ||
		    IS_PDEV(pdev, BROADCOM, 0x4320, MOTOROLA, 0x7010))
			bus->sprom.boardflags_lo &= ~B43_BFL_BTCOEXIST;
	}
}

static void b43_wireless_exit(struct b43_bus_dev *dev, struct b43_wl *wl)
{
	struct ieee80211_hw *hw = wl->hw;

	ssbn_set_devtypedata(dev->sdev, NULL);
	ieee80211_free_hw(hw);
}
#endif

/*
 * cfg80211 calls this when the wiphy registers and on every change of the
 * regulatory domain: the radar types to match follow its DFS region.
 */
static void b43_reg_notifier(struct wiphy *wiphy,
			     struct regulatory_request *request)
{
	struct b43_wl *wl = hw_to_b43_wl(wiphy_to_ieee80211_hw(wiphy));
	u8 region;

	switch (request->dfs_region) {
	case NL80211_DFS_FCC:
		region = B43_RADAR_FCC;
		break;
	case NL80211_DFS_ETSI:
		region = B43_RADAR_ETSI;
		break;
	default:
		region = B43_RADAR_ALL;
		break;
	}
	WRITE_ONCE(wl->radar_region, region);
}

/*
 * An address from the firmware node (mac-address, local-mac-address or an
 * NVMEM cell) overrides the SPROM one. A core without a node of its own,
 * such as one on a PCI bus, takes the node of its parent device.
 */
static int b43_get_mac_address(struct b43_bus_dev *dev, u8 *mac)
{
	struct device *d = dev->dev;
	int err;

	err = of_get_mac_address(d->of_node, mac);
	if (err == -ENODEV && d->parent)
		err = of_get_mac_address(d->parent->of_node, mac);
	return err;
}

static struct b43_wl *b43_wireless_init(struct b43_bus_dev *dev)
{
	struct ssbn_sprom *sprom = dev->bus_sprom;
	struct ieee80211_hw *hw;
	struct b43_wl *wl;
	u8 mac[ETH_ALEN];
	char chip_name[6];
	int queue_num;
	int err;

	err = b43_get_mac_address(dev, mac);
	if (err == -EPROBE_DEFER)
		return ERR_PTR(err);
	if (err)
		ether_addr_copy(mac, is_valid_ether_addr(sprom->et1mac) ?
				     sprom->et1mac : sprom->il0mac);

	hw = ieee80211_alloc_hw(sizeof(*wl), &b43_hw_ops);
	if (!hw) {
		b43err(NULL, "Could not allocate ieee80211 device\n");
		return ERR_PTR(-ENOMEM);
	}
	wl = hw_to_b43_wl(hw);

	/* fill hw info */
	ieee80211_hw_set(hw, RX_INCLUDES_FCS);
	ieee80211_hw_set(hw, SIGNAL_DBM);
	ieee80211_hw_set(hw, MFP_CAPABLE);
	hw->wiphy->interface_modes =
		BIT(NL80211_IFTYPE_AP) |
		BIT(NL80211_IFTYPE_MESH_POINT) |
		BIT(NL80211_IFTYPE_STATION) |
		BIT(NL80211_IFTYPE_ADHOC);

	hw->wiphy->flags |= WIPHY_FLAG_IBSS_RSN;
	/* channel switch announcements: the beacon countdown, beacon.c */
	if (IS_ENABLED(CONFIG_B43_NEXT_CSA))
		hw->wiphy->flags |= WIPHY_FLAG_HAS_CHANNEL_SWITCH;
	if (IS_ENABLED(CONFIG_B43_NEXT_DFS))
		hw->wiphy->reg_notifier = b43_reg_notifier;

	wiphy_ext_feature_set(hw->wiphy, NL80211_EXT_FEATURE_CQM_RSSI_LIST);

	wl->hw_registered = false;
	hw->max_rates = 2;
	hw->sta_data_size = sizeof(struct b43_sta);
	SET_IEEE80211_DEV(hw, dev->dev);
	if (b43_mbss_shm_core(dev->core_rev)) {
		/*
		 * The BCM4331's further APs must lie in one aligned block (the
		 * ucode compares one base address under a mask). The first AP
		 * keeps the factory address; the further ones get the locally
		 * administered form of it with the next low bits, so the block
		 * never holds the global addresses of the wired ports, as
		 * under Broadcom's driver. Userspace assigns the list to the
		 * APs in order.
		 */
		unsigned int i;

		ether_addr_copy(wl->mbss_addrs[0].addr, mac);
		for (i = 1; i < B43_MBSS_MAX; i++) {
			u8 *a = wl->mbss_addrs[i].addr;

			ether_addr_copy(a, mac);
			a[0] |= 0x02;
			a[5] = (a[5] & ~(B43_MBSS_MAX - 1)) |
			       ((a[5] + i) & (B43_MBSS_MAX - 1));
		}
		SET_IEEE80211_PERM_ADDR(hw, wl->mbss_addrs[0].addr);
		hw->wiphy->addresses = wl->mbss_addrs;
		hw->wiphy->n_addresses = B43_MBSS_MAX;
	} else {
		SET_IEEE80211_PERM_ADDR(hw, mac);
	}

	/* Initialize struct b43_wl */
	wl->hw = hw;
	mutex_init(&wl->mutex);
	spin_lock_init(&wl->hardirq_lock);
	b43_beacon_init(wl);
	INIT_WORK(&wl->txpower_adjust_work, b43_phy_txpower_adjust_work);
	INIT_WORK(&wl->tx_work, b43_tx_work);
	INIT_DELAYED_WORK(&wl->ps_work, b43_ps_work);

	/* Initialize queues and flags. */
	for (queue_num = 0; queue_num < B43_QOS_QUEUE_NUM; queue_num++) {
		skb_queue_head_init(&wl->tx_queue[queue_num]);
		wl->tx_queue_stopped[queue_num] = false;
	}
	for (queue_num = 0; queue_num < ARRAY_SIZE(wl->mbss_bc); queue_num++)
		skb_queue_head_init(&wl->mbss_bc[queue_num]);
	skb_queue_head_init(&wl->rx_queue);
	skb_queue_head_init(&wl->txstatus_queue);

	snprintf(chip_name, ARRAY_SIZE(chip_name),
		 (dev->chip_id > 0x9999) ? "%d" : "%04X", dev->chip_id);
	b43info(wl, "Broadcom %s WLAN found (core revision %u)\n", chip_name,
		dev->core_rev);
	return wl;
}

#ifdef CONFIG_B43_NEXT_BCMA
static int b43_bcma_probe(struct bcmn_device *core)
{
	struct b43_bus_dev *dev;
	struct b43_wl *wl;
	int err;

	if (!modparam_allhwsupport &&
	    (core->id.rev == 0x17 || core->id.rev == 0x18)) {
		pr_err("Support for cores revisions 0x17 and 0x18 disabled by module param allhwsupport=0. Try b43.allhwsupport=1\n");
		return -ENOTSUPP;
	}

	dev = b43_bus_dev_bcma_init(core);
	if (!dev)
		return -ENODEV;

	wl = b43_wireless_init(dev);
	if (IS_ERR(wl))
		return PTR_ERR(wl);

	err = b43_one_core_attach(dev, wl);
	if (err) {
		ieee80211_free_hw(wl->hw);
		return err;
	}

	/* setup and start work to load firmware */
	INIT_WORK(&wl->firmware_load, b43_request_firmware);
	schedule_work(&wl->firmware_load);

	return 0;
}

static void b43_bcma_remove(struct bcmn_device *core)
{
	struct b43_wldev *wldev = bcmn_get_drvdata(core);
	struct b43_bus_dev *dev = wldev->dev;
	struct b43_wl *wl = wldev->wl;

	/* We must cancel any work here before unregistering from ieee80211,
	 * as the ieee80211 unreg will destroy the workqueue. */
	cancel_work_sync(&wldev->restart_work);
	cancel_work_sync(&wl->firmware_load);

	B43_WARN_ON(!wl);
	if (wl->current_dev == wldev && wl->hw_registered) {
		b43_leds_stop(wldev);
		ieee80211_unregister_hw(wl->hw);
	}

	b43_one_core_detach(dev);

	/* Unregister HW RNG driver */
	b43_rng_exit(wl);

	b43_leds_unregister(wl);
	ieee80211_free_hw(wl->hw);
}

static struct bcmn_driver b43_bcma_driver = {
	.name		= KBUILD_MODNAME,
	.id_table	= b43_bcma_tbl,
	.probe		= b43_bcma_probe,
	.remove		= b43_bcma_remove,
};
#endif

#ifdef CONFIG_B43_NEXT_SSB
static
int b43_ssb_probe(struct ssbn_device *sdev, const struct ssbn_device_id *id)
{
	struct b43_bus_dev *dev;
	struct b43_wl *wl;
	int err;

	dev = b43_bus_dev_ssb_init(sdev);
	if (!dev)
		return -ENOMEM;

	wl = ssbn_get_devtypedata(sdev);
	if (wl) {
		b43err(NULL, "Dual-core devices are not supported\n");
		return -ENOTSUPP;
	}

	b43_sprom_fixup(sdev->bus);

	wl = b43_wireless_init(dev);
	if (IS_ERR(wl))
		return PTR_ERR(wl);
	ssbn_set_devtypedata(sdev, wl);
	B43_WARN_ON(ssbn_get_devtypedata(sdev) != wl);

	err = b43_one_core_attach(dev, wl);
	if (err) {
		b43_wireless_exit(dev, wl);
		return err;
	}

	/* setup and start work to load firmware */
	INIT_WORK(&wl->firmware_load, b43_request_firmware);
	schedule_work(&wl->firmware_load);

	return 0;
}

static void b43_ssb_remove(struct ssbn_device *sdev)
{
	struct b43_wl *wl = ssbn_get_devtypedata(sdev);
	struct b43_wldev *wldev = ssbn_get_drvdata(sdev);
	struct b43_bus_dev *dev = wldev->dev;

	/* We must cancel any work here before unregistering from ieee80211,
	 * as the ieee80211 unreg will destroy the workqueue. */
	cancel_work_sync(&wldev->restart_work);
	cancel_work_sync(&wl->firmware_load);

	B43_WARN_ON(!wl);
	if (wl->current_dev == wldev && wl->hw_registered) {
		b43_leds_stop(wldev);
		ieee80211_unregister_hw(wl->hw);
	}

	b43_one_core_detach(dev);

	/* Unregister HW RNG driver */
	b43_rng_exit(wl);

	b43_leds_unregister(wl);
	b43_wireless_exit(dev, wl);
}

static struct ssbn_driver b43_ssb_driver = {
	.name		= KBUILD_MODNAME,
	.id_table	= b43_ssb_tbl,
	.probe		= b43_ssb_probe,
	.remove		= b43_ssb_remove,
};
#endif /* CONFIG_B43_NEXT_SSB */

/* Perform a hardware reset. This can be called from any context. */
void b43_controller_restart(struct b43_wldev *dev, const char *reason)
{
	/* Must avoid requeueing, if we are in shutdown. */
	if (b43_status(dev) < B43_STAT_INITIALIZED) {
		b43info(dev->wl, "Controller RESET (%s) ignored, device down\n",
			reason);
		return;
	}
	b43err_restart(dev->wl, "Controller RESET (%s) ...\n", reason);
	ieee80211_queue_work(dev->wl->hw, &dev->restart_work);
}

static void b43_print_driverinfo(void)
{
	const char *feat_pci = "", *feat_nphy = "",
		   *feat_leds = "", *feat_sdio = "";

#ifdef CONFIG_B43_NEXT_PCI_AUTOSELECT
	feat_pci = "P";
#endif
#ifdef CONFIG_B43_NEXT_PHY_N
	feat_nphy = "N";
#endif
#ifdef CONFIG_B43_NEXT_LEDS
	feat_leds = "L";
#endif
#ifdef CONFIG_B43_NEXT_SDIO
	feat_sdio = "S";
#endif
	pr_info("Broadcom 43xx driver loaded [ Features: %s%s%s%s ]\n",
		feat_pci, feat_nphy, feat_leds, feat_sdio);
}

#ifdef CONFIG_B43_NEXT_BCMA
static int __init b43_bcma_driver_init(void)
{
	return bcmn_driver_register(&b43_bcma_driver);
}

static void b43_bcma_driver_exit(void)
{
	bcmn_driver_unregister(&b43_bcma_driver);
}
#endif

#ifdef CONFIG_B43_NEXT_SSB
static int __init b43_ssb_driver_init(void)
{
	return ssbn_driver_register(&b43_ssb_driver);
}

static void b43_ssb_driver_exit(void)
{
	ssbn_driver_unregister(&b43_ssb_driver);
}
#endif

static int __init b43_debugfs_step_init(void)
{
	b43_debugfs_init();
	return 0;
}

/*
 * Module load steps, in order. Each step's exit undoes its init; a failed
 * load and module unload both run the exits in reverse order.
 * The init pointers are only used by b43_init().
 */
static const struct b43_init_step {
	int (*init)(void);
	void (*exit)(void);
} b43_init_steps[] = {
#ifndef CONFIG_B43_NEXT_KERNEL_BUS
#ifdef CONFIG_B43_NEXT_SSB
	{ ssbn_modinit, ssbn_modexit },
#endif
#ifdef CONFIG_B43_NEXT_BCMA
	{ bcmn_modinit, bcmn_modexit },
#endif
#endif
	{ b43_debugfs_step_init, b43_debugfs_exit },
	{ b43_sdio_init, b43_sdio_exit },
#ifdef CONFIG_B43_NEXT_BCMA
	{ b43_bcma_driver_init, b43_bcma_driver_exit },
#endif
#ifdef CONFIG_B43_NEXT_SSB
	{ b43_ssb_driver_init, b43_ssb_driver_exit },
#endif
};

static void b43_unwind(unsigned int n)
{
	while (n--)
		b43_init_steps[n].exit();
}

static int __init b43_init(void)
{
	unsigned int i;
	int err;

	for (i = 0; i < ARRAY_SIZE(b43_init_steps); i++) {
		err = b43_init_steps[i].init();
		if (err) {
			b43_unwind(i);
			return err;
		}
	}
	b43_print_driverinfo();

	return 0;
}

static void __exit b43_exit(void)
{
	b43_unwind(ARRAY_SIZE(b43_init_steps));
}

module_init(b43_init)
module_exit(b43_exit)
