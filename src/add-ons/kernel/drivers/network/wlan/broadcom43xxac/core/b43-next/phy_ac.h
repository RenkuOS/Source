/* SPDX-License-Identifier: GPL-2.0 */
#ifndef B43_PHY_AC_H_
#define B43_PHY_AC_H_

#include <linux/bitfield.h>
#include "phy_common.h"
#include "ppr.h"
#include "radar_ac.h"

struct ieee80211_channel;


/* PHY register offsets, relative to PHY MMIO space. */

#define B43_PHY_AC_BBCFG			0x001
#define  B43_PHY_AC_BBCFG_RSTCCA		0x4000	/* Reset CCA */
#define B43_PHY_AC_BANDCTL			0x003	/* Band control */
/*
 * Set on 5 GHz, clear on 2.4 GHz: the MacBookAir6,1's wl writes 0x0100
 * when it switches to a 5 GHz channel and 0 to a 2.4 GHz one. Left set on
 * 2.4 GHz, the microcode faults on every CCK frame.
 */
#define  B43_PHY_AC_BANDCTL_5GHZ		0x0100
#define B43_PHY_AC_TABLE_ID			0x00d
#define B43_PHY_AC_TABLE_OFFSET			0x00e
/*
 * The three data registers. LO and HI are written as a pair for a 32-bit
 * cell; DATA_2 is the alternate port tables 0x11, 0x14 and 0x20 go through.
 */
#define B43_PHY_AC_TABLE_DATA_LO		0x00f
#define B43_PHY_AC_TABLE_DATA_HI		0x010
#define B43_PHY_AC_TABLE_DATA_2		0x011
#define B43_PHY_AC_CLASSCTL			0x140	/* Classifier control */
#define  B43_PHY_AC_CLASSCTL_CCKEN		0x0001	/* CCK enable */
#define  B43_PHY_AC_CLASSCTL_OFDMEN		0x0002	/* OFDM enable */
#define  B43_PHY_AC_CLASSCTL_WAITEDEN		0x0004	/* Waited enable */
#define  B43_PHY_AC_CLASSCTL_BW20		0x0800	/* Set at 20 MHz */
/* Bits the stock driver keeps set, not identified */
#define  B43_PHY_AC_CLASSCTL_FIXED		0x05f0


/* RF Control & RF Sequencer. */
#define B43_PHY_AC_RFCTL1			0x400	/* override save/restore + OR 0x3 */
#define B43_PHY_AC_RF_SEQ_MODE			0x401
#define B43_PHY_AC_RF_SEQ_TRIG			0x402
#define B43_PHY_AC_RF_SEQ_STATUS		0x403

/*
 * Trigger values for RF_SEQ_TRIG (and corresponding bits read from
 * RF_SEQ_STATUS). force_rfseq commands 3, 4 and 5 are 0x04, 0x08 and 0x10.
 */
#define  B43_PHY_AC_RF_SEQ_RX2TX		0x0001	/* force_rfseq cmd 0 */
#define  B43_PHY_AC_RF_SEQ_TX2RX		0x0002	/* force_rfseq cmd 1 */
#define  B43_PHY_AC_RF_SEQ_RST2RX		0x0020	/* force_rfseq cmd 2 */

/*
 * Status reads before giving up, 10 us apart: the vendor's limits for a
 * forced RF sequence and for a sample play.
 */
#define B43_PHY_AC_RF_SEQ_FORCE_TURNS		20001
#define B43_PHY_AC_RUN_SAMPLES_TURNS		101

/*
 * PHY-side sample-play (tone) engine. The CORDIC tone / IQ buffer lives in
 * table 0x000e; this block mirrors the N-PHY runsamples control registers
 * (brcmsmac 0xc3-0xc6) by behaviour, not by address -- same fields in the same
 * order below NSAMP. NSAMP is verified: it tracks the tone-table length across
 * the three bandwidths (0x27/0x4f/0x9f = num_samps-1), see
 * b43_phy_ac_tone_nsamp().
 */
#define B43_PHY_AC_SAMP_PLAY_CTL		0x460	/* start (bit0) / stop (bit1) */
#define  B43_PHY_AC_SAMP_PLAY_START		0x0001
#define  B43_PHY_AC_SAMP_PLAY_STOP		0x0002
/*
 * LOOPS and WAIT are named after the N-PHY block order, LOOPS = 0xffff as
 * its "continuous" convention; the WAIT value (0x3c) is not cross-checked.
 */
#define B43_PHY_AC_SAMP_PLAY_LOOPS		0x461
#define B43_PHY_AC_SAMP_PLAY_WAIT		0x462
#define B43_PHY_AC_SAMP_PLAY_NSAMP		0x463	/* num_samps - 1 */

/*
 * Per-channel PHY resampler and bandwidth registers 0x371-0x376, from
 * chan_tuning u16[52..57] (the phy_bw[] field), not from the radio's
 * chan_raw6.
 */
#define B43_PHY_AC_BW1A				0x371
#define B43_PHY_AC_BW2				0x372
#define B43_PHY_AC_BW3				0x373
#define B43_PHY_AC_BW4				0x374
#define B43_PHY_AC_BW5				0x375
#define B43_PHY_AC_BW6				0x376
#define B43_PHY_AC_RFCTL_CMD			0x408

/* Analog Front End (AFE), per RF core. */
#define B43_PHY_AC_AFE_C1			0x725
#define B43_PHY_AC_AFE_C1_OVER			0x739
#define B43_PHY_AC_AFE_C2			0x925	/* by stride from C1 */
#define B43_PHY_AC_AFE_C2_OVER			0x939

/* Not used by name: b43_phy_ac_clip_det() writes 0x06d4 + core * 0x200. */
#define B43_PHY_AC_C1_CLIP			0x6d4
#define  B43_PHY_AC_C1_CLIP_DIS			0x4000
#define B43_PHY_AC_C2_CLIP			0x8d4
#define  B43_PHY_AC_C2_CLIP_DIS			0x4000
#define B43_PHY_AC_C3_CLIP			0xad4
#define  B43_PHY_AC_C3_CLIP_DIS			0x4000

/* PHY-table-write gate. */
#define B43_PHY_AC_REG_TBL_WRITE_GATE		0x19E
#define  B43_PHY_AC_TBL_WRITE_GATE_LOCK		0x0002
/*
 * Bit 0 of the same register is not a second lock, and the two names below are
 * the same bit. The stock driver raises it around the 2069's PLL bank, then
 * reinitialises the register with 0x01c0, 0x0200 and 0x003c, and also around
 * each RF-sequencer command in b43_phy_ac_force_rf_sequence(). Whether those
 * are one function or two is not established; only the second name is used.
 */
#define  B43_PHY_AC_TBL_WRITE_GATE_RADIO_TUNE	0x0001
#define  B43_PHY_AC_RF_SEQ_OVERRIDE_GATE	0x0001

/*
 * Software mirror of hardware enable/gate bits that gate correctness of
 * downstream PHY sequences. Every mutation of one of the tracked HW
 * registers must update status_mask in the same code path so the mirror
 * stays in sync. Precondition checks read this field via
 * B43_PHY_AC_REQUIRE() below; a failed check sets STATE_FAULTED sticky
 * and every subsequent tracked entry point bails immediately, keeping
 * the driver from touching HW in an inconsistent state.
 *
 * Bit assignments mirror the raw HW bits tracked by
 * `b43trace annotate-enables`, so the trace annotator and the
 * driver agree on the state model.
 */
#define B43_PHY_AC_STATE_MAC_EN		0x0001	/* MAC.MCTRL bit 0: MAC running */
#define B43_PHY_AC_STATE_RX_CCK		0x0002	/* CLASSCTL bit 0: CCK classifier on */
#define B43_PHY_AC_STATE_RX_OFDM	0x0004	/* CLASSCTL bit 1: OFDM classifier on */
#define B43_PHY_AC_STATE_RX_WAITED	0x0008	/* CLASSCTL bit 2: WAITED classifier on */
#define B43_PHY_AC_STATE_RX_ANY		(B43_PHY_AC_STATE_RX_CCK  | \
					 B43_PHY_AC_STATE_RX_OFDM | \
					 B43_PHY_AC_STATE_RX_WAITED)
#define B43_PHY_AC_STATE_CLIP_C0_DIS	0x0010	/* PHY 0x6d4 bit 0x4000 */
#define B43_PHY_AC_STATE_CLIP_C1_DIS	0x0020	/* PHY 0x8d4 bit 0x4000 */
#define B43_PHY_AC_STATE_CLIP_C2_DIS	0x0040	/* PHY 0xad4 bit 0x4000 */
#define B43_PHY_AC_STATE_CLIP_ALL_DIS	(B43_PHY_AC_STATE_CLIP_C0_DIS | \
					 B43_PHY_AC_STATE_CLIP_C1_DIS | \
					 B43_PHY_AC_STATE_CLIP_C2_DIS)
#define B43_PHY_AC_STATE_PHY_RUN	0x0080	/* BBCFG bit 0x8000: running */
#define B43_PHY_AC_STATE_CCA_RESET	0x0100	/* BBCFG bit 0x4000 (RSTCCA active) */
/* RF front end powered down (enable_afe OFF): 0x1720 bit 9 */
#define B43_PHY_AC_STATE_AFE_OFF	0x0200
/*
 * The PHY held for reconfiguration: the WAITED classifier alone and every
 * core's clip detector frozen, with CCA out of reset. The channel setup and
 * the calibrations run in it, most of them with the MAC suspended.
 */
#define B43_PHY_AC_STATE_HELD		(B43_PHY_AC_STATE_RX_WAITED | \
					 B43_PHY_AC_STATE_CLIP_ALL_DIS)
#define B43_PHY_AC_STATE_HELD_FORBID	(B43_PHY_AC_STATE_RX_CCK | \
					 B43_PHY_AC_STATE_RX_OFDM | \
					 B43_PHY_AC_STATE_CCA_RESET)
/*
 * First bring-up. b43_phy_init() clears phy->do_full_init between ops->init
 * and set_channel, so from set_channel on that flag is always false. op_init
 * latches it here while it is still valid, for the constants the stock driver
 * selects by phase.
 */
#define B43_PHY_AC_STATE_FIRST_BRINGUP	0x0800
/*
 * The PMU resource request, regctl 0 bit 1, as raised by the driver. The
 * hardware bit cannot be read back through the bcma API, so it is tracked
 * here to tell "needs lowering" from "already low", the way the refcount does
 * for the MAC.
 */
#define B43_PHY_AC_STATE_PMU_REQ	0x0400
/*
 * The bring-up part of the cold preamble -- the front-end GPIO block and the
 * host flags up to the PMU release -- has been emitted for this core init.
 * b43 calls switch_analog() from four sites and the vendor emits the preamble
 * once; see b43_phy_ac_cold_preamble_due().
 */
#define B43_PHY_AC_STATE_COLD_PREAMBLE	0x1000
#define B43_PHY_AC_STATE_FAULTED	0x8000	/* sticky: a precondition failed */

/*
 * Hard maximum of RF chains the driver programs. Every per-core array here
 * and in phy_ac.c is sized on this, and num_cores is
 * clamped to it in b43_phy_ac_probe_cores.
 */
#define B43_PHY_AC_MAX_CORES		3

/*
 * Rate classes of the microcode's TX core table, shm 0x05d4 on, one cell
 * each: CCK, OFDM, then one per space-time stream count.
 */
enum b43_phy_ac_txcore {
	B43_PHY_AC_TXCORE_CCK,
	B43_PHY_AC_TXCORE_OFDM,
	B43_PHY_AC_TXCORE_NSTS1,
	B43_PHY_AC_TXCORE_NUM = B43_PHY_AC_TXCORE_NSTS1 + B43_PHY_AC_MAX_CORES,
};

/*
 * Measurement passes the window keeps: two up to 40 MHz, six at 80 on the
 * d6220, seven on agcombo.
 */
#define B43_PHY_AC_IQ_ROUNDS	8

/*
 * Per-core RX-IQ accumulators. The reads of 0x?c0-0x?c5 happen inside the
 * measurement, which runs several times, and the solve, in another function,
 * averages the passes.
 */

struct b43_phy_ac_iq_acc {
	/* Sliding window over the passes; [0] is the newest. */
	u32 ii[B43_PHY_AC_IQ_ROUNDS];
	u32 qq[B43_PHY_AC_IQ_ROUNDS];
	s32 iq[B43_PHY_AC_IQ_ROUNDS];
	/* Measurement passes in the window, loopback search excluded. */
	unsigned int rounds;
	bool measuring;
	/*
	 * The solved coefficients, computed once per measurement and
	 * reapplied: the stock driver writes the same values again on the
	 * second apply. A new measurement window invalidates them.
	 */
	s16 a;
	s16 b;
	bool solved;
};

#define B43_PHY_AC_NUM_RATES_CCK		4
#define B43_PHY_AC_NUM_RATES_OFDM		8
#define B43_PHY_AC_NUM_RATES_MCS		8

/*
 * Per-rate TX power limits, in quarter-dBm.
 *
 * Same shape and units as struct txpwr_limits in brcmsmac/phy/phy_hal.h,
 * since it is filled by the same computation. The register this feeds,
 * 0x0646, is in the same unit; the SROM and regulatory values are in whole
 * dB.
 *
 * Each modulation, bandwidth and stream count has its own row, so no single
 * constant fits the captured 0x0646 values. The AC-PHY reduces this to the
 * maximum over rates, written per core to 0x0646[7:0], and the per-rate
 * distance from it, in table 0x21 (ppr[24]); hence ppr is channel-invariant
 * while 0x0646 is not.
 */
struct b43_phy_ac_txpwr_limits {
	u8 cck[B43_PHY_AC_NUM_RATES_CCK];
	u8 ofdm[B43_PHY_AC_NUM_RATES_OFDM];
	u8 ofdm_cdd[B43_PHY_AC_NUM_RATES_OFDM];
	u8 ofdm_40_siso[B43_PHY_AC_NUM_RATES_OFDM];
	u8 ofdm_40_cdd[B43_PHY_AC_NUM_RATES_OFDM];
	u8 mcs_20_siso[B43_PHY_AC_NUM_RATES_MCS];
	u8 mcs_20_cdd[B43_PHY_AC_NUM_RATES_MCS];
	u8 mcs_20_stbc[B43_PHY_AC_NUM_RATES_MCS];
	u8 mcs_20_mimo[B43_PHY_AC_NUM_RATES_MCS];
	u8 mcs_40_siso[B43_PHY_AC_NUM_RATES_MCS];
	u8 mcs_40_cdd[B43_PHY_AC_NUM_RATES_MCS];
	u8 mcs_40_stbc[B43_PHY_AC_NUM_RATES_MCS];
	u8 mcs_40_mimo[B43_PHY_AC_NUM_RATES_MCS];
};

/*
 * Flat rate index into the limit and target arrays, with the segmentation
 * and numbering of the TXP_* defines in brcmsmac/phy/phy_int.h, so the two
 * can be read side by side.
 */
#define B43_PHY_AC_TXP_FIRST_CCK		0
#define B43_PHY_AC_TXP_LAST_CCK			3
#define B43_PHY_AC_TXP_FIRST_OFDM		4
#define B43_PHY_AC_TXP_LAST_OFDM		11
#define B43_PHY_AC_TXP_FIRST_OFDM_20_CDD	12
#define B43_PHY_AC_TXP_LAST_OFDM_20_CDD		19
#define B43_PHY_AC_TXP_FIRST_MCS_20_SISO	20
#define B43_PHY_AC_TXP_LAST_MCS_20_SISO		27
#define B43_PHY_AC_TXP_FIRST_MCS_20_CDD		28
#define B43_PHY_AC_TXP_LAST_MCS_20_CDD		35
#define B43_PHY_AC_TXP_FIRST_MCS_20_STBC	36
#define B43_PHY_AC_TXP_LAST_MCS_20_STBC		43
#define B43_PHY_AC_TXP_FIRST_MCS_20_SDM		44
#define B43_PHY_AC_TXP_LAST_MCS_20_SDM		51
#define B43_PHY_AC_TXP_FIRST_OFDM_40_SISO	52
#define B43_PHY_AC_TXP_LAST_OFDM_40_SISO	59
#define B43_PHY_AC_TXP_FIRST_OFDM_40_CDD	60
#define B43_PHY_AC_TXP_LAST_OFDM_40_CDD		67
#define B43_PHY_AC_TXP_FIRST_MCS_40_SISO	68
#define B43_PHY_AC_TXP_LAST_MCS_40_SISO		75
#define B43_PHY_AC_TXP_FIRST_MCS_40_CDD		76
#define B43_PHY_AC_TXP_LAST_MCS_40_CDD		83
#define B43_PHY_AC_TXP_FIRST_MCS_40_STBC	84
#define B43_PHY_AC_TXP_LAST_MCS_40_STBC		91
#define B43_PHY_AC_TXP_FIRST_MCS_40_SDM		92
#define B43_PHY_AC_TXP_LAST_MCS_40_SDM		99
#define B43_PHY_AC_TXP_NUM_RATES		101

/*
 * Chanspec, as the AC microcode reads it out of shared memory at
 * B43_SHM_SH_CHAN: the *centre* channel in the low byte, the position of
 * the primary 20 MHz channel inside the block in bits 8-10, the width in
 * bits 11-13 and the band in bits 14-15, the same with wl 6.30 and 7.14.
 * ch36 gives 0xd024 at 20 MHz, 0xd826 at 40 -- centre 38 of the 36+40 pair
 * -- and 0xe02a at 80, centre 42 of the 36..48 block; ch157 at 80 is 0xe29b,
 * the third channel of the 149..161 block; ch1 at 20 is 0x1001.
 *
 * The width field is also the argument the stock driver passes to
 * b43_mac_bw_set().
 */
#define B43_PHY_AC_CHANSPEC_SB_MASK		0x0700
#define B43_PHY_AC_CHANSPEC_BW_MASK		0x3800
#define B43_PHY_AC_CHANSPEC_BW20		0x1000
#define B43_PHY_AC_CHANSPEC_BW40		0x1800
#define B43_PHY_AC_CHANSPEC_BW80		0x2000
#define B43_PHY_AC_CHANSPEC_BAND_5G		0xc000

/* The primary's position in the block, the subband of PHY control word 1. */
static inline u16 b43_phy_ac_chanspec_sb(u16 chanspec)
{
	return FIELD_GET(B43_PHY_AC_CHANSPEC_SB_MASK, chanspec);
}

void b43_phy_ac_write_chanspec(struct b43_wldev *dev);

/*
 * Measurement field of PHY 0x0012, the idle-TSSI readback. Bit 11 is set on
 * every sample the captures contain; a sample whose measurement field is zero
 * carries no reading and the average skips it.
 */
#define B43_PHY_AC_IDLE_TSSI_MEAS		0x07ff
/* Bit 11 of the same readback, surviving the shift by two. */
#define B43_PHY_AC_IDLE_TSSI_BASE		0x0200

/* A TX IQ/LO calibration result: @n words at @off of the IQ/LO table. */
struct b43_phy_ac_txiqlo_res {
	u16 off;
	u16 v[2];
	u8 n;
};

struct b43_phy_ac {
	/* physical core count (PHY reg 0x0b & 0x07), set by probe_cores */
	u8 num_cores;
	/*
	 * Wired-chain bitmask (SROM rxchain), set by probe_cores; unsigned long
	 * so that for_each_set_bit() walks it directly.
	 */
	unsigned long coremask;
	/* Chipcommon chipcontrol bits set by the FEM setup, cleared on free. */
	u32 chipctl_set;
	/* LPF and DAC-buffer caps, measured by b43_radio_2069_rccal(). */
	u8 lpf_cap0;
	u8 lpf_cap1;
	u8 dacbuf_cap;
	/* Software mirror of tracked HW gate bits; see B43_PHY_AC_STATE_*. */
	u16 status_mask;
	/*
	 * State of the 0x0520[3:2] walk of the probe cycles. The stock driver
	 * steps it at every group of peeks and never restarts it, not even
	 * across a channel switch (31 of 31 transitions over the d6220's 32
	 * warm cycles).
	 */
	u16 probe_mode;
	/*
	 * Channel of the last completed calibration, 0 when none has run;
	 * nothing in the driver reads it yet. The irregular first probe group
	 * follows a channel change, not a first bring-up: across the d6220's
	 * 32 warm cycles it appears in exactly the 16 that follow a channel
	 * change.
	 */
	u16 last_cal_channel;
	/*
	 * Whether a channel availability check is outstanding on the current
	 * channel; the calibrations that transmit wait for it, see
	 * b43_phy_ac_may_calibrate_tx().
	 *
	 * mac80211 runs the check, and the core keeps its state in
	 * dev->cac_pending: set by the config call that tunes the channel with
	 * hw->conf.radar_enabled, cleared when beaconing starts.
	 * op_switch_channel() copies it, and op_channel_calibrate() at the
	 * end of the check, b43_phy_ac_bss_up(), clears it.
	 */
	bool cac_pending;
	/*
	 * Watchdog turns since the bring-up. The tempsense and the region dump
	 * fall on this count, which a channel change does not reset: it is the
	 * driver's period, not the channel's, so on hot cycles the phase starts
	 * anywhere in it. @wd_switch_turns counts from the channel change.
	 */
	u16 wd_turns;
	u16 wd_switch_turns;
	/*
	 * CRS block E is due with the next noise sample: the bring-up tail sets
	 * this, b43_phy_ac_noise_sample_done() emits the block and clears it.
	 */
	bool crs_update_pending;
	/*
	 * A sample is in flight, armed and not consumed yet; no turn arms
	 * another meanwhile.
	 */
	bool noise_pending;
	/*
	 * The radar detector is armed (b43_phy_ac_radar_arm()): the stock
	 * driver's radar-on block is in and its own transmissions blanked.
	 */
	bool radar_armed;
	/* The pulses of the radar FIFOs, matched against the radar types. */
	struct b43_radar radar;
	/* One more turn without a peek, after the entry turn. */
	bool peek_skip_one;
	/*
	 * The first turn after the bring-up has the full shape (the four
	 * scattered cells in entry order, the tone peek, the mode change)
	 * instead of the sweep alone.
	 *
	 * Whether it does depends on when the first callback arrives, not on
	 * the driver: over the 87 segments of the two sweeps the full shape
	 * goes with a first callback within a millisecond of the bring-up tail
	 * (44 of 44 hot `up` segments, and cold01 only among the cold ones),
	 * while a callback 1.0-1.3 s later is the sweep alone. The caller sets
	 * it; `b43trace timeline` reads it from the order of the four
	 * cells.
	 */
	bool wd_entry_turn;
	/*
	 * Calibration cycles this session, gating the cold bump of the crsmin
	 * path: the blob bumps the ladder for the first two calibrations.
	 */
	u8 cal_cycles;
	/*
	 * Low byte of the CRS min-power threshold as b43_phy_ac_crs_write()
	 * last wrote it, so that the periodic hook does not rewrite it
	 * unchanged; see b43_phy_ac_op_pwork_60sec(). Zero means never written: the ladder
	 * starts at 41.
	 */
	u16 crs_low;
	/* RX-IQ accumulators of the measurement, consumed by the solve. */
	struct b43_phy_ac_iq_acc iq_acc[B43_PHY_AC_MAX_CORES];
	/*
	 * Saved by tempsense_radio_setup(), restored by
	 * tempsense_radio_restore().
	 */
	u16 tempsense_radio_saved[B43_PHY_AC_MAX_CORES][7];
	/*
	 * TX baseband multiplier, IQLOCAL 0x63 + 4*core mirrored at 0x73 +
	 * 4*core. bbmult_cal[core] is the GAINCTRLBBMULT entry (table 0x20)
	 * read for the TX cal, bbmult_meas the entry at index 0 read for the
	 * RX-IQ measurement, bbmult_saved[core] the cell as read before a cal
	 * and written back after.
	 */
	u16 bbmult_cal[B43_PHY_AC_MAX_CORES];
	/*
	 * The rest of the same GAINCTRLBBMULT entry: the three TX gain code
	 * cells the cal writes into table 0x0007 at 0x100 + core + 3 * i.
	 */
	u16 gaincurve_coeff[B43_PHY_AC_MAX_CORES][3];
	u16 bbmult_meas;
	u16 bbmult_saved[B43_PHY_AC_MAX_CORES];
	/*
	 * The fourteen RX gain-control registers of each core that
	 * rx_gain_regs_program() reads before driving them, in
	 * b43_phy_ac_rxgain_regs[] order, written back by b43_phy_ac_tempsense().
	 */
	u16 rxgain_saved[B43_PHY_AC_MAX_CORES][14];
	/*
	 * Cal state saved in block D of cal_restore() and written back by
	 * b43_phy_ac_down() at `wl down`: the LO DAC read-back of radio
	 * 0x?002-0x?005, and per core the TX IQ/LO coefficients of IQLOCAL
	 * (table 0x000c at 0x60 + 4*core: {a, b} at +0/+1, LO leakage at +2).
	 *
	 * @iqlo_saved says whether block D has run, since before it the arrays
	 * hold zeroes. It is not b43_phy_ac_may_calibrate_tx(): above 5250 MHz
	 * a cold segment has neither the save nor the write-back, a hot one
	 * both with the calibration skipped (hot 09, ch52, writes radio
	 * 0x0002-0x0005 where cold05 writes nothing).
	 *
	 * Then each core's RX gain configuration across the RX IQ calibration
	 * (the 25 registers of b43_phy_ac_rxgain_cfg_regs[] plus 0x073e) and the
	 * three RFSEQ gain rows 0x0100/0x0103/0x0106 + core, saved by
	 * rxgain_save(), written back by rxgain_restore().
	 */
	u16 lo_dac[B43_PHY_AC_MAX_CORES][4];
	u16 txiqlo_coef[B43_PHY_AC_MAX_CORES][3];
	bool iqlo_saved;
	u16 rxgain_cfg_saved[B43_PHY_AC_MAX_CORES][26];
	u16 rfseq_gain_saved[B43_PHY_AC_MAX_CORES][3];
	/*
	 * Radio state saved across the calibrations: the chain range registers,
	 * saved by txcal_setup() and by the full cal_chain_restore() and
	 * restored by the next cal_chain_restore(); the loopback registers,
	 * saved by loopback_radio_setup() and restored by
	 * loopback_radio_restore().
	 */
	u16 chain_range_saved[B43_PHY_AC_MAX_CORES][7];
	u16 iqcal_radio_saved[B43_PHY_AC_MAX_CORES][6];
	/*
	 * The table gate and 0x040f as the calibration steps find them, saved
	 * by txcal_setup() and txiq_setup() and written back by the
	 * txcal_restore() after each; 0x040f alone saved by
	 * rxgain_save() and written back by cal_restore().
	 */
	u16 cal_gate_saved;
	u16 cal_040f_saved;
	/*
	 * The RF control overrides 0x0720-0x073e of each chain as
	 * cal_rfctrl_core() finds them (B2h, B2i), by offset from 0x0720,
	 * written back by the txcal_restore() after it (pmap #90).
	 */
	u16 rfctrl_saved[B43_PHY_AC_MAX_CORES][0x1f];
	/* RF_SEQ_MODE as rxgain_set() finds it, for rxgain_restore() (pmap #90) */
	u16 rfseq_mode_saved;
	/*
	 * The table gate as channel_switch_prep() finds it: set_reg_on_reset()
	 * puts its bit 0 back (pmap #90).
	 */
	u16 gate_prep_saved;
	/*
	 * The TX IQ/LO results kept, each chain's IQ pair and LO word.
	 * The tail of txiqlo_run() duplicates them per antenna.
	 */
	struct b43_phy_ac_txiqlo_res txiqlo_res[6];
	/*
	 * Snapshot of txiqlo_res at the end of b43_phy_ac_txiqlo_run():
	 * b43_phy_ac_txiq_run() rewrites the IQ pairs, applied for the RX IQ
	 * calibration only, and b43_phy_ac_cal_restore() puts these back, as
	 * the attach capture shows.
	 */
	struct b43_phy_ac_txiqlo_res txiqlo_res_cal[6];
	/*
	 * pa5ga/maxp5ga sub-band group (0..3) of the current channel, cached by
	 * txpwrctrl_setup for the later cal blocks.
	 */
	u8 pa5g_grp;
	/*
	 * Channel being programmed, cached by set_channel for the cal blocks
	 * that run after it: b43 updates dev->phy.channel only once
	 * ops->switch_channel has returned.
	 */
	u16 cal_channel;
	/*
	 * Centre frequency of the same configuration, for the data that is
	 * keyed on frequency rather than on the channel number.
	 */
	u16 cal_freq;
	/*
	 * CRS minimum-power state: per chain, the ladder index of the last four
	 * noise samples, and the sub-band they were taken in. The rings carry
	 * across channel changes within a sub-band, so they have to outlive a
	 * single set_channel. See b43_phy_ac_crs_note_noise().
	 */
	u8 crs_ring[B43_PHY_AC_MAX_CORES][4];
	u8 crs_ring_head;
	u8 crs_ring_len;
	/*
	 * Per chain, the ladder index the hardware carries from the last CRS
	 * write, common threshold plus bank. See b43_phy_ac_crs_moved().
	 */
	u8 crs_prog[B43_PHY_AC_MAX_CORES];
	/*
	 * Chanspec last written to B43_SHM_SH_CHAN, 0 when never. Its width
	 * field is the one the MAC was last told about.
	 */
	u16 chanspec;
	/* The TX core table as last written, by enum b43_phy_ac_txcore. */
	u16 txcore[B43_PHY_AC_TXCORE_NUM];
	/*
	 * Power offset field of each legacy rate, PHY TX control word 1, as
	 * last written into the rate blocks: OFDM by rate index, 6 to 54 Mbit/s,
	 * and the one CCK value.
	 */
	u16 rate_po_ofdm[8];
	u16 rate_po_cck;
	/* 0x?678 as read before bit 0 is cleared: txcal_setup (B2c) and cal_chain_restore (3h); pmap #90 */
	u16 r0678_txcal[3];
	u16 r0678_rxgain[3];
	/* The beacon goes out at a CCK rate, see op_beacon_rate_set(). */
	bool beacon_cck;
	/* The same field for VHT MCS 0-9, by width (20, 40, 80 MHz). */
	u16 rate_po_vht[B43_PPR_BW_NUM][B43_PPR_MCS_RATES];
	u8 crs_subband;
	/* Operating width of the same configuration. */
	enum nl80211_chan_width cal_width;

	/*
	 * TX power target, the output of b43_phy_ac_txpwr_recalc(): the
	 * per-rate table after SROM, regulatory ceiling and margin, its
	 * maximum per core, and the inputs it was computed from, so the
	 * periodic hook can tell a change from a repeat.
	 */
	struct b43_ppr txpwr_ppr;
	struct b43_ppr txpwr_spacing;	/* distances, never saturated */
	/* Each rate's distance under the top of txpwr_ppr and of txpwr_spacing */
	struct b43_ppr txpwr_dist;
	struct b43_ppr txpwr_spacing_dist;
	u8 txpwr_max[B43_PHY_AC_MAX_CORES];
	/* maxp5ga of the lowest core, 0 when the SROM declares no power. */
	u8 txpwr_maxp;
	/* The configuration the target was last computed for. */
	u16 txpwr_calc_chan;
	enum nl80211_chan_width txpwr_calc_width;
	u16 txpwr_calc_ceiling;
	/*
	 * The TX power adjust that follows the channel switch computes its
	 * pass under the 20-in-40/80 cap of the primary channel and the
	 * 20 MHz legacy limit; set around that pass only.
	 */
	bool txpwr_pass2;
	/*
	 * A channel switch leaves the hardware power control behind even when
	 * the target did not move: the stock driver runs the whole txpwrctrl
	 * setup again after the core's BSS configuration. Set by
	 * op_switch_channel(), consumed by adjust_txpower().
	 */
	bool txpwr_adjust_due;
	/*
	 * The radio is tuned to the current configuration (op_switch_channel()
	 * ran to completion); cleared by op_init(). b43 asks for the same
	 * channel twice on the way up, from b43_phy_init() and from
	 * b43_op_config(), and the stock driver tunes once.
	 */
	bool tuned;
	/*
	 * The last temperature reading of each chain, from
	 * b43_phy_ac_tempsense_chain(), as [core][step][sample]: the four
	 * {bit1, bit2} configurations of radio 0x?00e, (1,0), (0,0), (1,1),
	 * (0,1), and the eight reads of PHY 0x0013 each, turned into @temp by
	 * b43_phy_ac_temp_update().
	 */
	u16 tempsense_samples[B43_PHY_AC_MAX_CORES][4][8];
	/*
	 * TX on one chain for heat (b43_phy_ac_temp_throttle()); read by the
	 * TX path without the lock.
	 */
	bool thermal_throttled;
	/* Last reading and the last calibration's, deg C. */
	int temp;
	int temp_cal;
	bool temp_valid;
	bool temp_cal_valid;
	/*
	 * The attach part of the cold preamble has run (the AFE arm with the
	 * 0x02e4 field, the PMU request, three host flags). Once per probe, at
	 * the first switch_analog(dev, true) after op_allocate(), the attach
	 * reset.
	 */
	bool attach_preamble_done;
};

/*
 * Precondition check: `want` bits must be set, `forbid` bits clear (zero
 * means no requirement). On mismatch log an error, set FAULTED and return;
 * once FAULTED every later REQUIRE returns at once, so a broken invariant
 * does not cascade into the hardware. REQUIRE() is for void functions,
 * REQUIRE_RET() for the others.
 *
 * STATE_PHY_RUN mirrors BBCFG[15] for annotate_enables.py; no captured op
 * touches that bit and nothing sets it, so it must not appear in `want` or
 * `forbid`. STATE_MAC_EN is read at check time from the core's
 * dev->mac_suspended.
 */
#define b43_phy_ac_status(dev)						\
	((dev)->phy.ac->status_mask |					\
	 ((dev)->mac_suspended == 0 ? B43_PHY_AC_STATE_MAC_EN : 0))

bool b43_phy_ac_require_failed(struct b43_wldev *dev, u16 want, u16 forbid,
			       const char *func);

#define B43_PHY_AC_REQUIRE(dev, want, forbid) do {			\
	if (b43_phy_ac_require_failed((dev), (want), (forbid), __func__)) \
		return;							\
} while (0)

#define B43_PHY_AC_REQUIRE_RET(dev, want, forbid, ret) do {		\
	if (b43_phy_ac_require_failed((dev), (want), (forbid), __func__)) \
		return (ret);						\
} while (0)

/* The PHY held, and none of the @forbid bits set either */
#define B43_PHY_AC_REQUIRE_HELD(dev, forbid)				\
	B43_PHY_AC_REQUIRE(dev, B43_PHY_AC_STATE_HELD,			\
			   B43_PHY_AC_STATE_HELD_FORBID | (forbid))

extern const struct b43_phy_operations b43_phyops_ac;

/* The entries of the calibration statistics, see b43_phy_ac_cal_entries[] */
enum {
	AC_CAL_RCCAL_TIMEOUT,
	AC_CAL_RCCAL_EF,
	AC_CAL_RCCAL_LPF_CAP,
	AC_CAL_RCCAL_CODE,
	AC_CAL_RCCAL_DACBUF_CAP,
	AC_CAL_AFE_RADIO,
	AC_CAL_TXIQLO_RES,
	AC_CAL_TXIQLO_CAL,
	AC_CAL_IDLE_TSSI_PASS,
	AC_CAL_IDLE_TSSI_SUM,
	AC_CAL_IDLE_TSSI_IDX,
	AC_CAL_RPCAL,
	AC_CAL_TXIQLO_GAINCURVE,
	AC_CAL_TXIQLO_COEF,
	AC_CAL_RXIQ_COMP,
	AC_CAL_TEMP_SUMS,
	AC_CAL_TEMP,
	AC_CAL_TEMP_CAL,
	AC_CAL_TXPWR_TARGET,
	AC_CAL_TXPWR_CORE,
	AC_CAL_TXPWR_PPR,
	AC_CAL_TXPWR_RATE_PO,
	AC_CAL_TXPWR_REGS,
	AC_CAL_TXPWR_CORE_REGS,
	AC_CAL_TXPWR_BOARD,
	AC_CAL_TXPWR_PDOFF,
	AC_CAL_CRS_WRITTEN,
};

void b43_radio_2069_init(struct b43_wldev *dev);

/* b43_phy_read_log() for @len 16-bit cells of a PHY table */
#define B43_ACTAB_READ_LOG_MAX	16
#define b43_actab_read_log(dev, id, offset, len) do {			\
	u16 __id = (id), __off = (offset);				\
	u16 __buf[B43_ACTAB_READ_LOG_MAX];				\
	size_t __n = (len), __i;					\
									\
	if (B43_WARN_ON(__n > ARRAY_SIZE(__buf)))			\
		break;							\
	b43_actab_read_bulk((dev), __id, __off, 16, __n, __buf);	\
	for (__i = 0; B43_DEBUG && __i < __n; __i++)			\
		b43info((dev)->wl, "table rd 0x%02x:0x%04x = 0x%04x\n",	\
			__id, (u16)(__off + __i), __buf[__i]);		\
} while (0)

/*
 * One turn of the radar detector poll: mac_suspend, the levels of the two
 * pulse FIFOs (PHY 0x0251 and 0x0252), draining the non-empty ones,
 * mac_enable. The PHY's work calls it every 150 ms while an AP is on a channel
 * with the radar duty, the check and after it. Returns whether the pulses
 * matched a radar type while mac80211 asks for radar detection.
 */
bool b43_phy_ac_radar_poll(struct b43_wldev *dev);

/* Open-loop TX power; INDEX_DEFAULT is the captured fixed index. */
#define B43_PHY_AC_TXPWR_INDEX_DEFAULT	0x40
void b43_phy_ac_txpwr_by_index(struct b43_wldev *dev, u8 idx);

void b43_phy_ac_cal_restore(struct b43_wldev *dev, u16 gate);

/*
 * One watchdog turn, once a second from the bring-up to the radio going
 * down: sampling phase, statistics, the tempsense every temps_period
 * turns, the region dump every thirty. What the turn carries follows from
 * its own counters; the caller only ticks it.
 */
void b43_phy_ac_watchdog(struct b43_wldev *dev);

/*
 * Completion of the noise sample, called by the core from its interrupt
 * path; see the definition.
 */
void b43_phy_ac_noise_sample_done(struct b43_wldev *dev);

/*
 * Trace points of the userspace harnesses in test/, which define them.
 * B43_AC_BLOCK() also names the sections of the bring-up in the kernel log
 * of a B43_DEBUG build loaded with verbose=3, so a hang shows the last one
 * reached. Unlike b43dbg(), which is rate limited once the core has started,
 * it never drops a line: a dropped one would point at the wrong section.
 */
#ifndef B43_AC_FN
#define B43_AC_FN() do { } while (0)
#endif
#ifndef B43_DEBUG
#ifdef CONFIG_B43_NEXT_DEBUG
#define B43_DEBUG 1
#else
#define B43_DEBUG 0
#endif
#endif
#ifndef B43_AC_BLOCK
#if B43_DEBUG
#define B43_AC_BLOCK(dev, name) do {\
	if (b43_modparam_verbose >= B43_VERBOSITY_DEBUG)\
		wiphy_printk(KERN_DEBUG, (dev)->wl->hw->wiphy,\
			     "AC-PHY: %s: %s\n", __func__, name);\
} while (0)
#else
#define B43_AC_BLOCK(dev, name) do { } while (0)
#endif
#endif
#ifndef B43_AC_CORE_SITE
#define B43_AC_CORE_SITE(dev, site) do { } while (0)
#endif

#endif /* B43_PHY_AC_H_ */
