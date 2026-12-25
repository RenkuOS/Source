/* SPDX-License-Identifier: GPL-2.0 */
#ifndef B43_PHY_LCN_COMMON_H_
#define B43_PHY_LCN_COMMON_H_

#include <linux/delay.h>
#include "phy_common.h"
#include "calibrate.h"

/* What the LCN-PHY and the LCN40-PHY share of their registers */
#define B43_PHY_LCN_TABLE_ADDR			B43_PHY_OFDM(0x055) /* Table address */
#define B43_PHY_LCN_TABLE_DATALO		B43_PHY_OFDM(0x056) /* Table data low */
#define B43_PHY_LCN_TABLE_DATAHI		B43_PHY_OFDM(0x057) /* Table data high */

/*
 * By the names brcmsmac's LCN-PHY keeps in its variables and macros, the
 * LP-PHY's at the same address, or ours from how wl uses them
 */
#define B43_PHY_LCN_AFE_DAC_CTL			0x439
#define B43_PHY_LCN_AFE_CTL_OVR			0x43b
#define B43_PHY_LCN_AFE_CTL_OVR_VAL		0x43c
#define B43_PHY_LCN_RF_OVR0			0x44c
#define B43_PHY_LCN_RF_OVR_VAL0			0x44d
#define B43_PHY_LCN_RF_OVR1			0x44e
#define B43_PHY_LCN_IQLO_CAL_CMD		0x451
#define B43_PHY_LCN_IQLO_CAL_NUM		0x452
#define B43_PHY_LCN_IQLO_CAL_G_CTL		0x453
#define B43_PHY_LCN_TX_PWR_CTRL_CUR_IDX		0x473
#define B43_PHY_LCN_TX_PWR_CTRL_CMD		0x4a4
#define B43_PHY_LCN_TX_PWR_CTRL_NNUM		0x4a5
#define B43_PHY_LCN_TX_PWR_CTRL_IDLE_TSSI	0x4a6
#define B43_PHY_LCN_TX_PWR_CTRL_TARGET		0x4a7
#define B43_PHY_LCN_RF_OVR2			0x4b0
#define B43_PHY_LCN_RF_OVR_VAL2			0x4b1
#define B43_PHY_LCN_TX_GAIN_OVR_VAL0		0x4b5
#define B43_PHY_LCN_TX_PWR_CTRL_RF_CTL2		0x4db
#define B43_PHY_LCN_RF_OVR3			0x4f9
#define B43_PHY_LCN_RF_OVR_VAL3			0x4fa
#define B43_PHY_LCN_TX_GAIN_OVR_VAL1		0x4fb
#define B43_PHY_LCN_CORE1_TX_CTL		0x631
#define B43_PHY_LCN_CALIB_CLK_EN		0x6da
#define B43_PHY_LCN_RXFE_CLK_EN			0x6db
#define B43_PHY_LCN_RF_OVR4			0x938
#define B43_PHY_LCN_RF_OVR_VAL4			0x939

/* The TX power control's mode, in B43_PHY_LCN_TX_PWR_CTRL_CMD */
#define B43_LCN_TX_PWR_CTRL_MASK		0xe000
#define B43_LCN_TX_PWR_CTRL_OFF			0x0000
#define B43_LCN_TX_PWR_CTRL_HW			0xe000
#define B43_LCN_TX_PWR_CTRL_START_IDX		180

/* The offsets from the target of the 4 CCK, 8 OFDM and 8 MCS rates */
#define B43_LCN_TX_PWR_CTRL_RATE_OFFSET		0x340
#define B43_LCN_TX_PWR_RATES			20
/* The offsets of the frames by the TX power index their MAC selects */
#define B43_LCN_TX_PWR_CTRL_MAC_OFFSET		0x080
#define B43_LCN_TX_PWR_MACS			64

/* wlc_lcnphy_tssi2dbm: the power of a TSSI, from the PA's SROM parameters */
static inline s32 b43_lcn_tssi2dbm(s32 tssi, s32 a1, s32 b0, s32 b1)
{
	s32 a = 32768 + a1 * tssi;
	s32 b = 1024 * b0 + 64 * b1 * tssi;

	return (2 * b + a) / (2 * a);
}

/* wl's latch of a TX filter's coefficients */
static inline void b43_lcn_latch_tx_iir_filter(struct b43_wldev *dev)
{
	b43_phy_set(dev, B43_PHY_LCN_CALIB_CLK_EN, 0x8000);
	b43_phy_set(dev, 0x6d3, 0x8000);
	b43_phy_mask(dev, 0x6d3, (u16)~0x8000);
	b43_phy_mask(dev, B43_PHY_LCN_CALIB_CLK_EN, (u16)~0x8000);
}

/*
 * One period of a tone of @freq kHz and amplitude @max at @rate MHz, packed
 * for table 0x15: the number of samples.
 */
static inline u16 b43_lcn_tone_samples(s32 freq, u16 max, u16 rate,
				       u32 *samples)
{
	s32 rot = b43_tone_rot(freq, rate);
	u16 n, k;

	for (k = 1; ; k++) {
		n = rate * 1000 * k / abs(freq);
		if (n * abs(freq) == rate * 1000 * k)
			break;
	}
	for (k = 0; k < n; k++)
		samples[k] = b43_tone_pack10(b43_tone_sample(k * rot, max));
	return n;
}

static inline bool b43_lcn_iqcal_active(struct b43_wldev *dev)
{
	return b43_phy_read(dev, B43_PHY_LCN_IQLO_CAL_CMD) & 0xc000;
}

/* wlc_lcnphy_iqcal_wait */
static inline bool b43_lcn_iqcal_wait(struct b43_wldev *dev)
{
	int i;

	for (i = 0; i <= 5000 && b43_lcn_iqcal_active(dev); i++)
		usleep_range(100, 200);
	return !b43_lcn_iqcal_active(dev);
}

#endif /* B43_PHY_LCN_COMMON_H_ */
