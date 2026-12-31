/* SPDX-License-Identifier: GPL-2.0 */
#ifndef B43_PHY_LCN_H_
#define B43_PHY_LCN_H_

#include "phy_common.h"
#include "phy_lcn_common.h"


#define B43_PHY_LCN_RF_CTL5			B43_PHY_OFDM(0x0B7)


/*
 * The temperature based control's mode in wl: its 0x4a4 bits are the
 * hardware control's, which it stands for on a board without the TSSI one
 */
#define B43_LCN_TX_PWR_CTRL_TEMPBASED		0xe001

/* Where the hardware control starts from, as wl */
#define B43_LCN_TX_PWR_CTRL_START_NPT		0
/* The packets from the first target on, and the most the watchdog sets */
#define B43_LCN_TX_PWR_CTRL_RESET_NPT		1
#define B43_LCN_TX_PWR_CTRL_MAX_NPT		2

struct b43_phy_lcn {
	bool hw_pwr_ctl;
	bool hw_pwr_ctl_capable;
	bool temp_pwr_ctl_capable;
	u8 tx_pwr_curr_idx;
	s8 tx_pwr_idx_override;

	/* The next turn-on's index and npt; the frames at the last estimate */
	u16 tssi_idx;
	u8 tssi_npt;
	u16 tssi_tx_cnt;

	/* The target, 0 until the first recalculation, and the rates' offsets */
	u8 tx_pwr_target;
	s16 tx_pwr_offset[B43_LCN_TX_PWR_RATES];

	/* 0x476 and 0x477 at the last watchdog turn, 9 bits signed */
	s16 sense[2];

	/* The AGC's values at the init, brcmsmac's wlc_lcnphy_agc_temp_init() */
	struct {
		s8 ofdm_gain_idx_offset;
		s8 dsss_gain_idx_offset;
		s8 tr_r_gain;
		s8 tr_t_gain;
		s8 input_pwr_offset_db;
		u8 med_low_gain_db;
		u8 very_low_gain_db;
		u32 gain_idx_14[2];
	} agc;

	/* A PAPD ran, index 0 of the TX gain table not written back since */
	bool papd_entry0;

	/* The init's calibration, which a channel switch loads again */
	bool cal_done;
	/* When the last calibration ran, in jiffies */
	unsigned long cal_time;
	s16 txiqcc[2];
	u16 txdidq;
	u16 loft[4];
	u16 rxiqcomp[2];
};


struct b43_phy_operations;
extern const struct b43_phy_operations b43_phyops_lcn;

#endif /* B43_PHY_LCN_H_ */
