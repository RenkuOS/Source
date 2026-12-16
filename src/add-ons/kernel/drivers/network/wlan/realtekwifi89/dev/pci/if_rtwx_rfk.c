/*
 * Copyright(c) 2019-2022  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The RF calibrations the RTL8852B runs on the host at start and on a
 * channel: RC calibration (RCK), DAC and ADC DC calibration (DACK), RX DC
 * calibration (RX DCK) and IQ calibration with LO leakage calibration
 * (IQK, LOK), plus the DPD backoff set up at start. Ported from Linux
 * v7.3.9 (commit d88db0afbbce) drivers/net/wireless/realtek/rtw89:
 * rtw8852b_rfk.c, phy.c and mac.c. Those files are licensed GPL-2.0 OR
 * BSD-3-Clause; they are used here under BSD-3-Clause. The comments give
 * the file and line each function comes from. The DPK and TSSI
 * calibrations are not ported yet.
 */


/* The compat headers need this order; it is the one mediatekwifi uses. */
#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/endian.h>

#include <sys/refcnt.h>
#include <sys/task.h>
#include <machine/bus.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "if_rtwxvar.h"


#define RF_PATH_NUM_8852B			2
#define RTW8852B_RXDCK_VER			0x1
#define RTW8852B_IQK_VER			0x2a
#define RTW8852B_RXK_GROUP_NR		4
#define ADDC_T_AVG					100
#define MASKBYTE0					0xff

/* enum rtw8852b_iqk_type (rtw8852b_rfk.c:64-79) */
#define ID_FLOK_COARSE				0x1
#define ID_FLOK_FINE				0x2
#define ID_TXK						0x3
#define ID_RXAGC					0x4
#define ID_RXK						0x5
#define ID_NBTXK					0x6
#define ID_NBRXK					0x7
#define ID_FLOK_VBUFFER				0x8

/* RX and TX gain groups of the IQK (rtw8852b_rfk.c:93-108) */
static const uint32_t _a_idxrxgain[RTW8852B_RXK_GROUP_NR]
	= { 0x190, 0x198, 0x350, 0x352 };
static const uint32_t _a_idxattc2[RTW8852B_RXK_GROUP_NR]
	= { 0x0f, 0x0f, 0x3f, 0x7f };
static const uint32_t _a_idxattc1[RTW8852B_RXK_GROUP_NR]
	= { 0x3, 0x1, 0x0, 0x0 };
static const uint32_t _g_idxrxgain[RTW8852B_RXK_GROUP_NR]
	= { 0x212, 0x21c, 0x350, 0x360 };
static const uint32_t _g_idxattc2[RTW8852B_RXK_GROUP_NR]
	= { 0x00, 0x00, 0x28, 0x5f };
static const uint32_t _g_idxattc1[RTW8852B_RXK_GROUP_NR]
	= { 0x3, 0x3, 0x2, 0x1 };
static const uint32_t _a_power_range[RTW8852B_RXK_GROUP_NR]
	= { 0x0, 0x0, 0x0, 0x0 };
static const uint32_t _a_track_range[RTW8852B_RXK_GROUP_NR]
	= { 0x3, 0x3, 0x6, 0x6 };
static const uint32_t _a_gain_bb[RTW8852B_RXK_GROUP_NR]
	= { 0x08, 0x0e, 0x06, 0x0e };
static const uint32_t _a_itqt[RTW8852B_RXK_GROUP_NR]
	= { 0x12, 0x12, 0x12, 0x1b };
static const uint32_t _g_power_range[RTW8852B_RXK_GROUP_NR]
	= { 0x0, 0x0, 0x0, 0x0 };
static const uint32_t _g_track_range[RTW8852B_RXK_GROUP_NR]
	= { 0x4, 0x4, 0x6, 0x6 };
static const uint32_t _g_gain_bb[RTW8852B_RXK_GROUP_NR]
	= { 0x08, 0x0e, 0x06, 0x0e };
static const uint32_t _g_itqt[RTW8852B_RXK_GROUP_NR]
	= { 0x09, 0x12, 0x1b, 0x24 };

/* Registers saved around the IQK (rtw8852b_rfk.c:110-116) */
static const uint32_t rtw8852b_backup_bb_regs[] = { 0x2344, 0x5800, 0x7800 };
static const uint32_t rtw8852b_backup_rf_regs[] = {
	0xde, 0xdf, 0x8b, 0x90, 0x97, 0x85, 0x1e, 0x0, 0x2, 0x5, 0x10005
};
#define BACKUP_BB_REGS_NR			nitems(rtw8852b_backup_bb_regs)
#define BACKUP_RF_REGS_NR			nitems(rtw8852b_backup_rf_regs)

struct rtwx_reg3_def {
	uint32_t	addr;
	uint32_t	mask;
	uint32_t	data;
};

/* rtw8852b_set_nondbcc_path01 (rtw8852b_rfk.c:121-154) */
static const struct rtwx_reg3_def rtw8852b_set_nondbcc_path01[] = {
	{0x20fc, 0xffff0000, 0x0303},
	{0x5864, 0x18000000, 0x3},
	{0x7864, 0x18000000, 0x3},
	{0x12b8, 0x40000000, 0x1},
	{0x32b8, 0x40000000, 0x1},
	{0x030c, 0xff000000, 0x13},
	{0x032c, 0xffff0000, 0x0041},
	{0x12b8, 0x10000000, 0x1},
	{0x58c8, 0x01000000, 0x1},
	{0x78c8, 0x01000000, 0x1},
	{0x5864, 0xc0000000, 0x3},
	{0x7864, 0xc0000000, 0x3},
	{0x2008, 0x01ffffff, 0x1ffffff},
	{0x0c1c, 0x00000004, 0x1},
	{0x0700, 0x08000000, 0x1},
	{0x0c70, 0x000003ff, 0x3ff},
	{0x0c60, 0x00000003, 0x3},
	{0x0c6c, 0x00000001, 0x1},
	{0x58ac, 0x08000000, 0x1},
	{0x78ac, 0x08000000, 0x1},
	{0x0c3c, 0x00000200, 0x1},
	{0x2344, 0x80000000, 0x1},
	{0x4490, 0x80000000, 0x1},
	{0x12a0, 0x00007000, 0x7},
	{0x12a0, 0x00008000, 0x1},
	{0x12a0, 0x00070000, 0x3},
	{0x12a0, 0x00080000, 0x1},
	{0x32a0, 0x00070000, 0x3},
	{0x32a0, 0x00080000, 0x1},
	{0x0700, 0x01000000, 0x1},
	{0x0700, 0x06000000, 0x2},
	{0x20fc, 0xffff0000, 0x3333},
};

/* rtw8852b_restore_nondbcc_path01 (rtw8852b_rfk.c:156-175) */
static const struct rtwx_reg3_def rtw8852b_restore_nondbcc_path01[] = {
	{0x20fc, 0xffff0000, 0x0303},
	{0x12b8, 0x40000000, 0x0},
	{0x32b8, 0x40000000, 0x0},
	{0x5864, 0xc0000000, 0x0},
	{0x7864, 0xc0000000, 0x0},
	{0x2008, 0x01ffffff, 0x0000000},
	{0x0c1c, 0x00000004, 0x0},
	{0x0700, 0x08000000, 0x0},
	{0x0c70, 0x0000001f, 0x03},
	{0x0c70, 0x000003e0, 0x03},
	{0x12a0, 0x000ff000, 0x00},
	{0x32a0, 0x000ff000, 0x00},
	{0x0700, 0x07000000, 0x0},
	{0x20fc, 0xffff0000, 0x0000},
	{0x58c8, 0x01000000, 0x0},
	{0x78c8, 0x01000000, 0x0},
	{0x0c3c, 0x00000200, 0x0},
	{0x2344, 0x80000000, 0x0},
};


/*!	FIELD_GET_SIGNED(): the field of \a mask in \a value, sign-extended. */
static int32_t
rtwx_field_get_signed(uint32_t mask, uint32_t value)
{
	uint32_t field = FIELD_GET(mask, value);
	uint32_t width = 32 - __builtin_clz(mask >> __builtin_ctz(mask));
	return (int32_t)(field << (32 - width)) >> (32 - width);
}


/*!	read_poll_timeout_atomic() on a BB register field: polls every
	\a interval us until the field of \a mask is non-zero, or equals
	\a value if \a equal. Returns false on a timeout.
*/
static bool
rtwx_rfk_poll_phy(struct rtwx_softc* sc, uint32_t addr, uint32_t mask,
	bool equal, uint32_t value, bigtime_t interval, bigtime_t timeout)
{
	for (bigtime_t waited = 0;; waited += interval) {
		uint32_t field = rtwx_phy_read32_mask(sc, addr, mask);
		if (equal ? field == value : field != 0)
			return true;
		if (waited >= timeout || sc->sc_gone)
			return false;
		rtwx_delay(interval);
	}
}


/* rtw89_rfk_parser() (phy.c:8410-8461) */
static void
rtwx_rfk_parser(struct rtwx_softc* sc, const struct rtwx_rfk_tbl* table)
{
	for (uint32_t i = 0; i < table->size; i++) {
		const struct rtwx_reg5_def* def = &table->defs[i];
		switch (def->flag) {
			case RTW89_RFK_F_WRF:
				rtwx_rf_write(sc, def->path, def->addr, def->mask, def->data);
				break;
			case RTW89_RFK_F_WM:
				rtwx_phy_write32_mask(sc, def->addr, def->mask, def->data);
				break;
			case RTW89_RFK_F_WS:
				rtwx_phy_write32_set(sc, def->addr, def->mask);
				break;
			case RTW89_RFK_F_WC:
				rtwx_phy_write32_clr(sc, def->addr, def->mask);
				break;
			case RTW89_RFK_F_DELAY:
				rtwx_delay(def->data);
				break;
		}
	}
}


//	#pragma mark - helpers (rtw8852b_rfk.c:177-293)


static void
_rfk_backup_bb_reg(struct rtwx_softc* sc, uint32_t backup[])
{
	for (size_t i = 0; i < BACKUP_BB_REGS_NR; i++) {
		backup[i] = rtwx_phy_read32_mask(sc, rtw8852b_backup_bb_regs[i],
			MASKDWORD);
	}
}


static void
_rfk_backup_rf_reg(struct rtwx_softc* sc, uint32_t backup[], uint8_t path)
{
	for (size_t i = 0; i < BACKUP_RF_REGS_NR; i++) {
		backup[i] = rtwx_rf_read(sc, path, rtw8852b_backup_rf_regs[i],
			RFREG_MASK);
	}
}


static void
_rfk_restore_bb_reg(struct rtwx_softc* sc, const uint32_t backup[])
{
	for (size_t i = 0; i < BACKUP_BB_REGS_NR; i++) {
		rtwx_phy_write32_mask(sc, rtw8852b_backup_bb_regs[i], MASKDWORD,
			backup[i]);
	}
}


static void
_rfk_restore_rf_reg(struct rtwx_softc* sc, const uint32_t backup[],
	uint8_t path)
{
	for (size_t i = 0; i < BACKUP_RF_REGS_NR; i++) {
		rtwx_rf_write(sc, path, rtw8852b_backup_rf_regs[i], RFREG_MASK,
			backup[i]);
	}
}


/*!	_iqk_check_cal(): waits up to 8.2 ms for the NCTL one-shot to report
	0x55, then reads the fail flag. Returns true if the step failed.
*/
static bool
_iqk_check_cal(struct rtwx_softc* sc, uint8_t path)
{
	bool fail = true;
	bool done = rtwx_rfk_poll_phy(sc, 0xbff8, MASKBYTE0, true, 0x55, 1, 8200);

	rtwx_delay(200);

	if (done)
		fail = rtwx_phy_read32_mask(sc, R_NCTL_RPT, B_NCTL_RPT_FLG) != 0;
	rtwx_phy_write32_mask(sc, R_NCTL_N1, MASKBYTE0, 0x0);
	return fail;
}


//	#pragma mark - RX DCK and RCK (rtw8852b_rfk.c:295-369)


/* _set_rx_dck() */
static void
_set_rx_dck(struct rtwx_softc* sc, uint8_t path)
{
	rtwx_rf_write(sc, path, RR_DCK1, RR_DCK1_CLR, 0x0);
	rtwx_rf_write(sc, path, RR_DCK, RR_DCK_LV, 0x0);
	rtwx_rf_write(sc, path, RR_DCK, RR_DCK_LV, 0x1);
	rtwx_delay(1000);
}


/*!	_rx_dck(): on both paths, with RF mode RX and the fine tune cleared,
	trigger the RX DC calibration, then restore. Not in TSSI mode, so the
	TSSI tracking is left alone.
*/
static void
_rx_dck(struct rtwx_softc* sc)
{
	for (uint8_t path = 0; path < RF_PATH_NUM_8852B; path++) {
		uint32_t rf_reg5 = rtwx_rf_read(sc, path, RR_RSV1, RFREG_MASK);
		uint32_t dck_tune = rtwx_rf_read(sc, path, RR_DCK, RR_DCK_FINE);

		rtwx_rf_write(sc, path, RR_RSV1, RR_RSV1_RST, 0x0);
		rtwx_rf_write(sc, path, RR_DCK, RR_DCK_FINE, 0x0);
		rtwx_rf_write(sc, path, RR_MOD, RR_MOD_MASK, RR_MOD_V_RX);
		_set_rx_dck(sc, path);
		rtwx_rf_write(sc, path, RR_DCK, RR_DCK_FINE, dck_tune);
		rtwx_rf_write(sc, path, RR_RSV1, RFREG_MASK, rf_reg5);
	}
}


/*!	_rck(): with RF mode RX, trigger the RC calibration, wait up to 30 us
	for it, and write the value found back. Returns the value; \a _done
	tells whether the calibration finished in time.
*/
static uint32_t
_rck(struct rtwx_softc* sc, uint8_t path, bool* _done)
{
	uint32_t rf_reg5 = rtwx_rf_read(sc, path, RR_RSV1, RFREG_MASK);

	rtwx_rf_write(sc, path, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwx_rf_write(sc, path, RR_MOD, RR_MOD_MASK, RR_MOD_V_RX);

	// RCK trigger
	rtwx_rf_write(sc, path, RR_RCKC, RFREG_MASK, 0x00240);

	bool done = false;
	for (bigtime_t waited = 0; waited <= 30; waited += 2) {
		if (rtwx_rf_read(sc, path, RR_RCKS, BIT(3)) != 0) {
			done = true;
			break;
		}
		rtwx_delay(2);
	}

	uint32_t rck_val = rtwx_rf_read(sc, path, RR_RCKC, RR_RCKC_CA);
	rtwx_rf_write(sc, path, RR_RCKC, RFREG_MASK, rck_val);
	rtwx_rf_write(sc, path, RR_RSV1, RFREG_MASK, rf_reg5);

	*_done = done;
	return rck_val;
}


//	#pragma mark - DACK (rtw8852b_rfk.c:371-790)


/* _afe_init() */
static void
_afe_init(struct rtwx_softc* sc)
{
	rtwx_write32(sc, R_AX_PHYREG_SET, 0xf);
	rtwx_rfk_parser(sc, &rtwx_8852b_afe_init_defs_tbl);
}


/* _drck(): the digital die RC calibration */
static bool
_drck(struct rtwx_softc* sc)
{
	rtwx_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_KICK, 0x1);
	bool done = rtwx_rfk_poll_phy(sc, R_DRCK_RS, B_DRCK_RS_DONE, false, 0, 1,
		10000);

	rtwx_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_KICK, 0x0);
	rtwx_phy_write32_mask(sc, R_DRCK_FH, B_DRCK_LAT, 0x1);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_DRCK_FH, B_DRCK_LAT, 0x0);
	uint32_t rck_d = rtwx_phy_read32_mask(sc, R_DRCK_RS, B_DRCK_RS_LPS);
	rtwx_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_SEL, 0x0);
	rtwx_phy_write32_mask(sc, R_DRCK_V1, B_DRCK_V1_CV, rck_d);
	return done;
}


static void
_addck_backup(struct rtwx_softc* sc)
{
	struct rtwx_dack_info* dack = &sc->sc_dack;

	rtwx_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0, 0x0);
	dack->addck_d[0][0] = rtwx_phy_read32_mask(sc, R_ADDCKR0, B_ADDCKR0_A0);
	dack->addck_d[0][1] = rtwx_phy_read32_mask(sc, R_ADDCKR0, B_ADDCKR0_A1);

	rtwx_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1, 0x0);
	dack->addck_d[1][0] = rtwx_phy_read32_mask(sc, R_ADDCKR1, B_ADDCKR1_A0);
	dack->addck_d[1][1] = rtwx_phy_read32_mask(sc, R_ADDCKR1, B_ADDCKR1_A1);
}


static void
_addck_reload(struct rtwx_softc* sc)
{
	struct rtwx_dack_info* dack = &sc->sc_dack;

	// S0
	rtwx_phy_write32_mask(sc, R_ADDCK0D, B_ADDCK0D_VAL, dack->addck_d[0][0]);
	rtwx_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_VAL,
		dack->addck_d[0][1] >> 6);
	rtwx_phy_write32_mask(sc, R_ADDCK0D, B_ADDCK0D_VAL2,
		dack->addck_d[0][1] & 0x3f);
	rtwx_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_MAN, 0x3);

	// S1
	rtwx_phy_write32_mask(sc, R_ADDCK1D, B_ADDCK1D_VAL, dack->addck_d[1][0]);
	rtwx_phy_write32_mask(sc, R_ADDCK1, B_ADDCK0_VAL,
		dack->addck_d[1][1] >> 6);
	rtwx_phy_write32_mask(sc, R_ADDCK1D, B_ADDCK1D_VAL2,
		dack->addck_d[1][1] & 0x3f);
	rtwx_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1_MAN, 0x3);
}


static void
_dack_backup_s0(struct rtwx_softc* sc)
{
	struct rtwx_dack_info* dack = &sc->sc_dack;

	rtwx_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);

	for (uint8_t i = 0; i < RTW89_DACK_MSBK_NR; i++) {
		rtwx_phy_write32_mask(sc, R_DCOF0, B_DCOF0_V, i);
		dack->msbk_d[0][0][i]
			= rtwx_phy_read32_mask(sc, R_DACK_S0P2, B_DACK_S0M0);
		rtwx_phy_write32_mask(sc, R_DCOF8, B_DCOF8_V, i);
		dack->msbk_d[0][1][i]
			= rtwx_phy_read32_mask(sc, R_DACK_S0P3, B_DACK_S0M1);
	}

	dack->biask_d[0][0] = rtwx_phy_read32_mask(sc, R_DACK_BIAS00,
		B_DACK_BIAS00);
	dack->biask_d[0][1] = rtwx_phy_read32_mask(sc, R_DACK_BIAS01,
		B_DACK_BIAS01);
	dack->dadck_d[0][0] = rtwx_phy_read32_mask(sc, R_DACK_DADCK00,
		B_DACK_DADCK00);
	dack->dadck_d[0][1] = rtwx_phy_read32_mask(sc, R_DACK_DADCK01,
		B_DACK_DADCK01);
}


static void
_dack_backup_s1(struct rtwx_softc* sc)
{
	struct rtwx_dack_info* dack = &sc->sc_dack;

	rtwx_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);

	for (uint8_t i = 0; i < RTW89_DACK_MSBK_NR; i++) {
		rtwx_phy_write32_mask(sc, R_DACK10, B_DACK10, i);
		dack->msbk_d[1][0][i] = rtwx_phy_read32_mask(sc, R_DACK10S, B_DACK10S);
		rtwx_phy_write32_mask(sc, R_DACK11, B_DACK11, i);
		dack->msbk_d[1][1][i] = rtwx_phy_read32_mask(sc, R_DACK11S, B_DACK11S);
	}

	dack->biask_d[1][0] = rtwx_phy_read32_mask(sc, R_DACK_BIAS10,
		B_DACK_BIAS10);
	dack->biask_d[1][1] = rtwx_phy_read32_mask(sc, R_DACK_BIAS11,
		B_DACK_BIAS11);
	dack->dadck_d[1][0] = rtwx_phy_read32_mask(sc, R_DACK_DADCK10,
		B_DACK_DADCK10);
	dack->dadck_d[1][1] = rtwx_phy_read32_mask(sc, R_DACK_DADCK11,
		B_DACK_DADCK11);
}


/*!	_check_addc(): the ADC DC average over 100 samples, which rtw89 only
	prints at debug level; kept here for the log (\a _re, \a _im).
*/
static void
_check_addc(struct rtwx_softc* sc, uint8_t path, int32_t* _re, int32_t* _im)
{
	int32_t dc_re = 0;
	int32_t dc_im = 0;

	rtwx_rfk_parser(sc, path == RF_PATH_A ? &rtwx_8852b_check_addc_defs_a_tbl
		: &rtwx_8852b_check_addc_defs_b_tbl);

	for (int i = 0; i < ADDC_T_AVG; i++) {
		uint32_t value = rtwx_phy_read32_mask(sc, R_DBG32_D, MASKDWORD);
		dc_re += rtwx_field_get_signed(0xfff000, value);
		dc_im += rtwx_field_get_signed(0xfff, value);
	}

	*_re = dc_re / ADDC_T_AVG;
	*_im = dc_im / ADDC_T_AVG;
}


/*!	_addck(): ADC DC calibration of path S0, then S1. The DC is measured
	before and after (rtw89 prints both at debug level); the one after is
	kept for the log.
*/
static void
_addck(struct rtwx_softc* sc, int32_t dc[2][2])
{
	struct rtwx_dack_info* dack = &sc->sc_dack;
	int32_t re;
	int32_t im;

	// S0
	rtwx_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_MAN, 0x0);
	rtwx_phy_write32_mask(sc, R_PATH1_SAMPL_DLY_T_V1, 0x30, 0x0);
	rtwx_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x0);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x0);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xf);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x0);
	rtwx_phy_write32_mask(sc, R_PATH0_SAMPL_DLY_T_V1, BIT(1), 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0x3);

	_check_addc(sc, RF_PATH_A, &re, &im);

	rtwx_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_TRG, 0x1);
	rtwx_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0_TRG, 0x0);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ADDCK0, B_ADDCK0, 0x1);

	if (!rtwx_rfk_poll_phy(sc, R_ADDCKR0, BIT(0), false, 0, 1, 10000))
		dack->addck_timeout[0] = true;
	_check_addc(sc, RF_PATH_A, &dc[0][0], &dc[0][1]);

	rtwx_phy_write32_mask(sc, R_PATH0_SAMPL_DLY_T_V1, BIT(1), 0x0);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xc);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x1);
	rtwx_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x0);

	// S1
	rtwx_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x0);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x0);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_FLTRST, 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xf);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x0);
	rtwx_phy_write32_mask(sc, R_PATH1_SAMPL_DLY_T_V1, BIT(1), 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0x3);

	_check_addc(sc, RF_PATH_B, &re, &im);

	rtwx_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1_TRG, 0x1);
	rtwx_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1_TRG, 0x0);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ADDCK1, B_ADDCK1, 0x1);

	if (!rtwx_rfk_poll_phy(sc, R_ADDCKR1, BIT(0), false, 0, 1, 10000))
		dack->addck_timeout[1] = true;
	_check_addc(sc, RF_PATH_B, &dc[1][0], &dc[1][1]);

	rtwx_phy_write32_mask(sc, R_PATH1_SAMPL_DLY_T_V1, BIT(1), 0x0);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_EN, 0x1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15_H, 0xc);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_ADCCLK, 0x1);
	rtwx_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x0);
}


/* _check_dadc() */
static void
_check_dadc(struct rtwx_softc* sc, uint8_t path)
{
	int32_t re;
	int32_t im;

	rtwx_rfk_parser(sc, path == RF_PATH_A
		? &rtwx_8852b_check_dadc_en_defs_a_tbl
		: &rtwx_8852b_check_dadc_en_defs_b_tbl);
	_check_addc(sc, path, &re, &im);
	rtwx_rfk_parser(sc, path == RF_PATH_A
		? &rtwx_8852b_check_dadc_dis_defs_a_tbl
		: &rtwx_8852b_check_dadc_dis_defs_b_tbl);
}


static bool
_dack_s0_check_done(struct rtwx_softc* sc, bool part1)
{
	if (part1) {
		return rtwx_phy_read32_mask(sc, R_DACK_S0P0, B_DACK_S0P0_OK) != 0
			&& rtwx_phy_read32_mask(sc, R_DACK_S0P1, B_DACK_S0P1_OK) != 0;
	}
	return rtwx_phy_read32_mask(sc, R_DACK_S0P2, B_DACK_S0P2_OK) != 0
		&& rtwx_phy_read32_mask(sc, R_DACK_S0P3, B_DACK_S0P3_OK) != 0;
}


/*!	_dack_s1_check_done(): unlike S0, rtw89 takes either half being done
	(&& in the "not done" test, rtw8852b_rfk.c:650-663).
*/
static bool
_dack_s1_check_done(struct rtwx_softc* sc, bool part1)
{
	if (part1) {
		return !(rtwx_phy_read32_mask(sc, R_DACK_S1P0, B_DACK_S1P0_OK) == 0
			&& rtwx_phy_read32_mask(sc, R_DACK_S1P1, B_DACK_S1P1_OK) == 0);
	}
	return !(rtwx_phy_read32_mask(sc, R_DACK10S, B_DACK_S1P2_OK) == 0
		&& rtwx_phy_read32_mask(sc, R_DACK11S, B_DACK_S1P3_OK) == 0);
}


/*!	Polls \a check every 1 us for up to 10 ms
	(read_poll_timeout_atomic(..., 1, 10000, ...)).
*/
static bool
_dack_wait(struct rtwx_softc* sc, bool (*check)(struct rtwx_softc*, bool),
	bool part1)
{
	for (bigtime_t waited = 0;; waited++) {
		if (check(sc, part1))
			return true;
		if (waited >= 10000 || sc->sc_gone)
			return false;
		rtwx_delay(1);
	}
}


static void
_dack_s0(struct rtwx_softc* sc)
{
	struct rtwx_dack_info* dack = &sc->sc_dack;

	rtwx_rfk_parser(sc, &rtwx_8852b_dack_s0_1_defs_tbl);
	if (!_dack_wait(sc, _dack_s0_check_done, true))
		dack->msbk_timeout[0] = true;

	rtwx_rfk_parser(sc, &rtwx_8852b_dack_s0_2_defs_tbl);
	if (!_dack_wait(sc, _dack_s0_check_done, false))
		dack->dadck_timeout[0] = true;

	rtwx_rfk_parser(sc, &rtwx_8852b_dack_s0_3_defs_tbl);

	_dack_backup_s0(sc);
	rtwx_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x0);
}


static void
_dack_s1(struct rtwx_softc* sc)
{
	struct rtwx_dack_info* dack = &sc->sc_dack;

	rtwx_rfk_parser(sc, &rtwx_8852b_dack_s1_1_defs_tbl);
	if (!_dack_wait(sc, _dack_s1_check_done, true))
		dack->msbk_timeout[1] = true;

	rtwx_rfk_parser(sc, &rtwx_8852b_dack_s1_2_defs_tbl);
	if (!_dack_wait(sc, _dack_s1_check_done, false))
		dack->dadck_timeout[1] = true;

	rtwx_rfk_parser(sc, &rtwx_8852b_dack_s1_3_defs_tbl);

	_check_dadc(sc, RF_PATH_B);
	_dack_backup_s1(sc);
	rtwx_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x0);
}


/*!	_dac_cal(): AFE init, digital RCK, ADC DC calibration (ADDCK) with its
	results reloaded, then the DAC calibration (DACK) of S0 and S1, with
	the RF mode of both paths saved and restored.
*/
static void
_dac_cal(struct rtwx_softc* sc, bool* _drckDone, int32_t dc[2][2])
{
	struct rtwx_dack_info* dack = &sc->sc_dack;

	dack->dack_done = false;

	uint32_t rf0_0 = rtwx_rf_read(sc, RF_PATH_A, RR_MOD, RFREG_MASK);
	uint32_t rf1_0 = rtwx_rf_read(sc, RF_PATH_B, RR_MOD, RFREG_MASK);
	_afe_init(sc);
	*_drckDone = _drck(sc);

	rtwx_rf_write(sc, RF_PATH_A, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwx_rf_write(sc, RF_PATH_B, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwx_rf_write(sc, RF_PATH_A, RR_MOD, RFREG_MASK, 0x337e1);
	rtwx_rf_write(sc, RF_PATH_B, RR_MOD, RFREG_MASK, 0x337e1);
	_addck(sc, dc);
	_addck_backup(sc);
	_addck_reload(sc);

	rtwx_rf_write(sc, RF_PATH_A, RR_MODOPT, RFREG_MASK, 0x0);
	rtwx_rf_write(sc, RF_PATH_B, RR_MODOPT, RFREG_MASK, 0x0);
	_dack_s0(sc);
	_dack_s1(sc);
	dack->dack_done = true;

	rtwx_rf_write(sc, RF_PATH_A, RR_MOD, RFREG_MASK, rf0_0);
	rtwx_rf_write(sc, RF_PATH_B, RR_MOD, RFREG_MASK, rf1_0);
	rtwx_rf_write(sc, RF_PATH_A, RR_RSV1, RR_RSV1_RST, 0x1);
	rtwx_rf_write(sc, RF_PATH_B, RR_RSV1, RR_RSV1_RST, 0x1);
	dack->dack_cnt++;
}


//	#pragma mark - IQK (rtw8852b_rfk.c:792-1647)


/* _iqk_rxk_setting() */
static void
_iqk_rxk_setting(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	uint32_t tmp;

	switch (iqk->iqk_band[path]) {
		case RTW89_BAND_2G:
			rtwx_rf_write(sc, path, RR_MOD, RR_MOD_MASK, 0xc);
			rtwx_rf_write(sc, path, RR_RXK, RR_RXK_SEL2G, 0x1);
			tmp = rtwx_rf_read(sc, path, RR_CFGCH, RFREG_MASK);
			rtwx_rf_write(sc, path, RR_RSV4, RFREG_MASK, tmp);
			break;
		case RTW89_BAND_5G:
			rtwx_rf_write(sc, path, RR_MOD, RR_MOD_MASK, 0xc);
			rtwx_rf_write(sc, path, RR_RXK, RR_RXK_SEL5G, 0x1);
			tmp = rtwx_rf_read(sc, path, RR_CFGCH, RFREG_MASK);
			rtwx_rf_write(sc, path, RR_RSV4, RFREG_MASK, tmp);
			break;
	}
}


/*!	_iqk_one_shot(): starts one NCTL calibration step of \a ktype on
	\a path and waits for it. Returns true if it failed.
*/
static bool
_iqk_one_shot(struct rtwx_softc* sc, uint8_t path, uint8_t ktype)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	uint32_t iqk_cmd;

	switch (ktype) {
		case ID_FLOK_COARSE:
			rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
			iqk_cmd = 0x108 | (1 << (4 + path));
			break;
		case ID_FLOK_FINE:
			rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
			iqk_cmd = 0x208 | (1 << (4 + path));
			break;
		case ID_FLOK_VBUFFER:
			rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
			iqk_cmd = 0x308 | (1 << (4 + path));
			break;
		case ID_TXK:
			rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);
			iqk_cmd = 0x008 | (1 << (path + 4))
				| (((0x8 + iqk->iqk_bw[path]) & 0xf) << 8);
			break;
		case ID_RXAGC:
			iqk_cmd = 0x508 | (1 << (4 + path)) | (path << 1);
			break;
		case ID_RXK:
			rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
			iqk_cmd = 0x008 | (1 << (path + 4))
				| (((0xb + iqk->iqk_bw[path]) & 0xf) << 8);
			break;
		case ID_NBTXK:
			rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);
			rtwx_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_TXT, 0x011);
			iqk_cmd = 0x408 | (1 << (4 + path));
			break;
		case ID_NBRXK:
			rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x1);
			rtwx_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_RXT, 0x011);
			iqk_cmd = 0x608 | (1 << (4 + path));
			break;
		default:
			return false;
	}

	rtwx_phy_write32_mask(sc, R_NCTL_CFG, MASKDWORD, iqk_cmd + 1);
	rtwx_delay(1);
	bool fail = _iqk_check_cal(sc, path);
	rtwx_phy_write32_mask(sc, R_P0_RFCTM, B_P0_RFCTM_EN, 0x0);
	return fail;
}


/* Sets the RX gain of RXK group \a gp (part of _rxk_group_sel()) */
static void
_iqk_set_rx_gain(struct rtwx_softc* sc, uint8_t path, uint8_t gp)
{
	switch (sc->sc_iqk.iqk_band[path]) {
		case RTW89_BAND_2G:
			rtwx_rf_write(sc, path, RR_MOD, RR_MOD_RGM, _g_idxrxgain[gp]);
			rtwx_rf_write(sc, path, RR_RXBB, RR_RXBB_C2G, _g_idxattc2[gp]);
			rtwx_rf_write(sc, path, RR_RXBB, RR_RXBB_C1G, _g_idxattc1[gp]);
			break;
		case RTW89_BAND_5G:
			rtwx_rf_write(sc, path, RR_MOD, RR_MOD_RGM, _a_idxrxgain[gp]);
			rtwx_rf_write(sc, path, RR_RXA2, RR_RXA2_HATT, _a_idxattc2[gp]);
			rtwx_rf_write(sc, path, RR_RXA2, RR_RXA2_CC2, _a_idxattc1[gp]);
			break;
	}
}


/*!	_rxk_group_sel(): wide band RX IQK over the four gain groups; returns
	true if any failed.
*/
static bool
_rxk_group_sel(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	bool kfail = false;

	for (uint8_t gp = 0; gp < RTW8852B_RXK_GROUP_NR; gp++) {
		_iqk_set_rx_gain(sc, path, gp);

		rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SEL,
			0x1);
		rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SET,
			0x0);
		rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_GP_V1,
			gp);
		bool fail = _iqk_one_shot(sc, path, ID_RXK);
		rtwx_phy_write32_mask(sc, R_IQKINF, BIT(16 + gp + path * 4), fail);
		kfail |= fail;
	}
	rtwx_rf_write(sc, path, RR_RXK, RR_RXK_SEL5G, 0x0);

	if (kfail) {
		iqk->nb_rxcfir[path] = 0x40000002;
		rtwx_phy_write32_mask(sc, R_IQK_RES + (path << 8), B_IQK_RES_RXCFIR,
			0x0);
		iqk->is_wb_rxiqk[path] = false;
	} else {
		iqk->nb_rxcfir[path] = 0x40000000;
		rtwx_phy_write32_mask(sc, R_IQK_RES + (path << 8), B_IQK_RES_RXCFIR,
			0x5);
		iqk->is_wb_rxiqk[path] = true;
	}
	return kfail;
}


/* _iqk_nbrxk(): narrow band RX IQK in group 3 */
static bool
_iqk_nbrxk(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	const uint8_t gp = 0x3;

	_iqk_set_rx_gain(sc, path, gp);

	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SEL, 0x1);
	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SET, 0x0);
	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_GP_V1, gp);
	rtwx_rf_write(sc, path, RR_RXKPLL, RFREG_MASK, 0x80013);
	rtwx_delay(1);

	bool kfail = _iqk_one_shot(sc, path, ID_NBRXK);
	rtwx_phy_write32_mask(sc, R_IQKINF, BIT(16 + gp + path * 4), kfail);
	rtwx_rf_write(sc, path, RR_RXK, RR_RXK_SEL5G, 0x0);

	if (!kfail) {
		iqk->nb_rxcfir[path] = rtwx_phy_read32_mask(sc,
			R_RXIQC + (path << 8), MASKDWORD) | 0x2;
	} else
		iqk->nb_rxcfir[path] = 0x40000002;
	return kfail;
}


/* _iqk_rxclk_setting() */
static void
_iqk_rxclk_setting(struct rtwx_softc* sc, uint8_t path)
{
	bool bw80 = sc->sc_iqk.iqk_bw[path] == RTW89_CHANNEL_WIDTH_80;

	rtwx_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);
	rtwx_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x0f);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x03);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0xa001);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0xa041);
	rtwx_phy_write32_mask(sc, R_P0_RXCK, B_P0_RXCK_VAL, bw80 ? 0x2 : 0x1);
	rtwx_phy_write32_mask(sc, R_P0_RXCK, B_P0_RXCK_ON, 0x1);
	rtwx_phy_write32_mask(sc, R_P1_RXCK, B_P1_RXCK_VAL, bw80 ? 0x2 : 0x1);
	rtwx_phy_write32_mask(sc, R_P1_RXCK, B_P1_RXCK_ON, 0x1);
	rtwx_phy_write32_mask(sc, R_UPD_CLK_ADC, B_UPD_CLK_ADC_ON, 0x1);
	rtwx_phy_write32_mask(sc, R_UPD_CLK_ADC, B_UPD_CLK_ADC_VAL,
		bw80 ? 0x1 : 0x0);
}


/* Sets the TX gain of TXK group \a gp (part of _txk_group_sel()) */
static void
_iqk_set_tx_gain(struct rtwx_softc* sc, uint8_t path, uint8_t gp)
{
	switch (sc->sc_iqk.iqk_band[path]) {
		case RTW89_BAND_2G:
			rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_GR0, _g_power_range[gp]);
			rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_GR1, _g_track_range[gp]);
			rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_TG, _g_gain_bb[gp]);
			rtwx_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD,
				_g_itqt[gp]);
			break;
		case RTW89_BAND_5G:
			rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_GR0, _a_power_range[gp]);
			rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_GR1, _a_track_range[gp]);
			rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_TG, _a_gain_bb[gp]);
			rtwx_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD,
				_a_itqt[gp]);
			break;
	}
}


/* _txk_group_sel(): wide band TX IQK over the four gain groups */
static bool
_txk_group_sel(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	bool kfail = false;

	for (uint8_t gp = 0; gp < RTW8852B_RXK_GROUP_NR; gp++) {
		_iqk_set_tx_gain(sc, path, gp);

		rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SEL,
			0x1);
		rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SET,
			0x1);
		rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_G2,
			0x0);
		rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_GP,
			gp);
		rtwx_phy_write32_mask(sc, R_NCTL_N1, B_NCTL_N1_CIP, 0x00);
		bool fail = _iqk_one_shot(sc, path, ID_TXK);
		rtwx_phy_write32_mask(sc, R_IQKINF, BIT(8 + gp + path * 4), fail);
		kfail |= fail;
	}

	if (kfail) {
		iqk->nb_txcfir[path] = 0x40000002;
		rtwx_phy_write32_mask(sc, R_IQK_RES + (path << 8), B_IQK_RES_TXCFIR,
			0x0);
		iqk->is_wb_txiqk[path] = false;
	} else {
		iqk->nb_txcfir[path] = 0x40000000;
		rtwx_phy_write32_mask(sc, R_IQK_RES + (path << 8), B_IQK_RES_TXCFIR,
			0x5);
		iqk->is_wb_txiqk[path] = true;
	}
	return kfail;
}


/* _iqk_nbtxk(): narrow band TX IQK in group 2 */
static bool
_iqk_nbtxk(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	const uint8_t gp = 0x2;

	_iqk_set_tx_gain(sc, path, gp);

	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SEL, 0x1);
	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_SET, 0x1);
	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_G2, 0x0);
	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_GP, gp);
	rtwx_phy_write32_mask(sc, R_NCTL_N1, B_NCTL_N1_CIP, 0x00);
	bool kfail = _iqk_one_shot(sc, path, ID_NBTXK);

	if (!kfail) {
		iqk->nb_txcfir[path] = rtwx_phy_read32_mask(sc,
			R_TXIQC + (path << 8), MASKDWORD) | 0x2;
	} else
		iqk->nb_txcfir[path] = 0x40000002;
	return kfail;
}


/* _lok_res_table() */
static void
_lok_res_table(struct rtwx_softc* sc, uint8_t path, uint8_t ibias)
{
	rtwx_rf_write(sc, path, RR_LUTWE, RFREG_MASK, 0x2);
	if (sc->sc_iqk.iqk_band[path] == RTW89_BAND_2G)
		rtwx_rf_write(sc, path, RR_LUTWA, RFREG_MASK, 0x0);
	else
		rtwx_rf_write(sc, path, RR_LUTWA, RFREG_MASK, 0x1);
	rtwx_rf_write(sc, path, RR_LUTWD0, RFREG_MASK, ibias);
	rtwx_rf_write(sc, path, RR_LUTWE, RFREG_MASK, 0x0);
	rtwx_rf_write(sc, path, RR_TXVBUF, RR_TXVBUF_DACEN, 0x1);
}


/*!	_lok_finetune_check(): the LO leakage core and buffer codes must be
	inside their ranges. Returns true if not.
*/
static bool
_lok_finetune_check(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;

	uint32_t tmp = rtwx_rf_read(sc, path, RR_TXMO, RFREG_MASK);
	uint32_t core_i = FIELD_GET(RR_TXMO_COI, tmp);
	uint32_t core_q = FIELD_GET(RR_TXMO_COQ, tmp);
	bool fail1 = core_i < 0x2 || core_i > 0x1d || core_q < 0x2
		|| core_q > 0x1d;
	iqk->lok_idac[path] = tmp;

	tmp = rtwx_rf_read(sc, path, RR_LOKVB, RFREG_MASK);
	uint32_t vbuff_i = FIELD_GET(RR_LOKVB_COI, tmp);
	uint32_t vbuff_q = FIELD_GET(RR_LOKVB_COQ, tmp);
	bool fail2 = vbuff_i < 0x2 || vbuff_i > 0x3d || vbuff_q < 0x2
		|| vbuff_q > 0x3d;
	iqk->lok_vbuf[path] = tmp;

	return fail1 || fail2;
}


/*!	_iqk_lok(): coarse LOK, vbuffer, fine LOK, vbuffer; the TX gain index
	of the 2 GHz and 5 GHz cases is the same in rtw89, so the band only
	selects the track range.
*/
static bool
_iqk_lok(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	uint8_t band = iqk->iqk_band[path];

	rtwx_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_TXT, 0x021);

	if (band == RTW89_BAND_2G || band == RTW89_BAND_5G) {
		rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_GR0, 0x0);
		rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_GR1,
			band == RTW89_BAND_2G ? 0x6 : 0x4);
		rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_TG, 0x0);
	}

	rtwx_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x9);
	iqk->lok_cor_fail[path] = _iqk_one_shot(sc, path, ID_FLOK_COARSE);

	if (band == RTW89_BAND_2G || band == RTW89_BAND_5G)
		rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_TG, 0x12);

	rtwx_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x24);
	_iqk_one_shot(sc, path, ID_FLOK_VBUFFER);

	if (band == RTW89_BAND_2G || band == RTW89_BAND_5G)
		rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_TG, 0x0);

	rtwx_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x9);
	rtwx_phy_write32_mask(sc, R_IQK_DIF4, B_IQK_DIF4_TXT, 0x021);
	iqk->lok_fin_fail[path] = _iqk_one_shot(sc, path, ID_FLOK_FINE);

	if (band == RTW89_BAND_2G || band == RTW89_BAND_5G)
		rtwx_rf_write(sc, path, RR_TXIG, RR_TXIG_TG, 0x12);

	rtwx_phy_write32_mask(sc, R_KIP_IQP + (path << 8), MASKDWORD, 0x24);
	_iqk_one_shot(sc, path, ID_FLOK_VBUFFER);

	return _lok_finetune_check(sc, path);
}


/* _iqk_txk_setting() */
static void
_iqk_txk_setting(struct rtwx_softc* sc, uint8_t path)
{
	switch (sc->sc_iqk.iqk_band[path]) {
		case RTW89_BAND_2G:
			rtwx_rf_write(sc, path, RR_XALNA2, RR_XALNA2_SW2, 0x00);
			rtwx_rf_write(sc, path, RR_TXG1, RR_TXG1_ATT2, 0x0);
			rtwx_rf_write(sc, path, RR_TXG1, RR_TXG1_ATT1, 0x0);
			rtwx_rf_write(sc, path, RR_TXG2, RR_TXG2_ATT0, 0x1);
			rtwx_rf_write(sc, path, RR_TXGA, RR_TXGA_LOK_EXT, 0x0);
			rtwx_rf_write(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x1);
			rtwx_rf_write(sc, path, RR_LUTWA, RR_LUTWA_M1, 0x00);
			rtwx_rf_write(sc, path, RR_MOD, RR_MOD_IQK, 0x403e);
			rtwx_delay(1);
			break;
		case RTW89_BAND_5G:
			rtwx_rf_write(sc, path, RR_XGLNA2, RR_XGLNA2_SW, 0x00);
			rtwx_rf_write(sc, path, RR_BIASA, RR_BIASA_A, 0x1);
			rtwx_rf_write(sc, path, RR_TXGA, RR_TXGA_LOK_EXT, 0x0);
			rtwx_rf_write(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x1);
			rtwx_rf_write(sc, path, RR_LUTWA, RR_LUTWA_M1, 0x80);
			rtwx_rf_write(sc, path, RR_MOD, RR_MOD_IQK, 0x403e);
			rtwx_delay(1);
			break;
	}
}


/* _iqk_txclk_setting() */
static void
_iqk_txclk_setting(struct rtwx_softc* sc, uint8_t path)
{
	rtwx_phy_write32_mask(sc, R_P0_NRBW, B_P0_NRBW_DBG, 0x1);
	rtwx_phy_write32_mask(sc, R_P1_DBGMOD, B_P1_DBGMOD_ON, 0x1);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x1f);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ANAPAR_PW15, B_ANAPAR_PW15, 0x13);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0x0001);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_ANAPAR, B_ANAPAR_15, 0x0041);
}


/* _iqk_info_iqk(): the result flags and counters, in the BB IQK info */
static void
_iqk_info_iqk(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;

	rtwx_phy_write32_mask(sc, R_IQKINF, B_IQKINF_FCOR << (path * 4),
		iqk->lok_cor_fail[path]);
	rtwx_phy_write32_mask(sc, R_IQKINF, B_IQKINF_FFIN << (path * 4),
		iqk->lok_fin_fail[path]);
	rtwx_phy_write32_mask(sc, R_IQKINF, B_IQKINF_FTX << (path * 4),
		iqk->iqk_tx_fail[path]);
	rtwx_phy_write32_mask(sc, R_IQKINF, B_IQKINF_F_RX << (path * 4),
		iqk->iqk_rx_fail[path]);

	iqk->bp_iqkenable[path] = rtwx_phy_read32_mask(sc,
		R_IQK_RES + (path << 8), MASKDWORD);
	iqk->bp_txkresult[path] = rtwx_phy_read32_mask(sc,
		R_TXIQC + (path << 8), MASKDWORD);
	iqk->bp_rxkresult[path] = rtwx_phy_read32_mask(sc,
		R_RXIQC + (path << 8), MASKDWORD);

	rtwx_phy_write32_mask(sc, R_IQKINF2, B_IQKINF2_KCNT, iqk->iqk_times);

	if (rtwx_phy_read32_mask(sc, R_IQKINF, B_IQKINF_FAIL << (path * 4)) != 0)
		iqk->iqk_fail_cnt++;
	rtwx_phy_write32_mask(sc, R_IQKINF2, B_IQKINF2_FCNT << (path * 4),
		iqk->iqk_fail_cnt);
}


/*!	_iqk_by_path(): LOK (up to three bias values), TXK and RXK, wide band
	(is_nbiqk is false after _iqk_init()).
*/
static void
_iqk_by_path(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	bool lok_is_fail = false;
	uint8_t ibias = 0x1;

	_iqk_txclk_setting(sc, path);

	iqk->lok_tries[path] = 0;
	for (int i = 0; i < 3; i++) {
		_lok_res_table(sc, path, ibias++);
		_iqk_txk_setting(sc, path);
		lok_is_fail = _iqk_lok(sc, path);
		iqk->lok_tries[path]++;
		if (!lok_is_fail)
			break;
	}

	if (iqk->is_nbiqk)
		iqk->iqk_tx_fail[path] = _iqk_nbtxk(sc, path);
	else
		iqk->iqk_tx_fail[path] = _txk_group_sel(sc, path);

	_iqk_rxclk_setting(sc, path);
	_iqk_rxk_setting(sc, path);
	if (iqk->is_nbiqk)
		iqk->iqk_rx_fail[path] = _iqk_nbrxk(sc, path);
	else
		iqk->iqk_rx_fail[path] = _rxk_group_sel(sc, path);

	_iqk_info_iqk(sc, path);
}


/* _iqk_get_ch_info(): the channel of the calibration, into the BB */
static void
_iqk_get_ch_info(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	const struct rtwx_chan* chan = &sc->sc_chan;

	uint32_t reg_35c = rtwx_phy_read32_mask(sc, R_CIRST, B_CIRST_SYN);

	iqk->iqk_band[path] = chan->band_type;
	iqk->iqk_bw[path] = chan->band_width;
	iqk->iqk_ch[path] = chan->channel;
	iqk->syn1to2 = reg_35c == 0x01 ? 0x1 : 0x0;

	rtwx_phy_write32_mask(sc, R_IQKINF, B_IQKINF_VER, RTW8852B_IQK_VER);
	rtwx_phy_write32_mask(sc, R_IQKCH, B_IQKCH_BAND << (path * 16),
		iqk->iqk_band[path]);
	rtwx_phy_write32_mask(sc, R_IQKCH, B_IQKCH_BW << (path * 16),
		iqk->iqk_bw[path]);
	rtwx_phy_write32_mask(sc, R_IQKCH, B_IQKCH_CH << (path * 16),
		iqk->iqk_ch[path]);
}


/* _iqk_restore() */
static void
_iqk_restore(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;

	rtwx_phy_write32_mask(sc, R_TXIQC + (path << 8), MASKDWORD,
		iqk->nb_txcfir[path]);
	rtwx_phy_write32_mask(sc, R_RXIQC + (path << 8), MASKDWORD,
		iqk->nb_rxcfir[path]);
	rtwx_phy_write32_mask(sc, R_NCTL_CFG, MASKDWORD,
		0x00000e19 + (path << 4));
	_iqk_check_cal(sc, path);

	rtwx_phy_write32_mask(sc, R_NCTL_N1, B_NCTL_N1_CIP, 0x00);
	rtwx_phy_write32_mask(sc, R_NCTL_RPT, MASKDWORD, 0x00000000);
	rtwx_phy_write32_mask(sc, R_KIP_SYSCFG, MASKDWORD, 0x80000000);
	rtwx_phy_write32_mask(sc, R_CFIR_SYS, B_IQK_RES_K, 0x0);
	rtwx_phy_write32_mask(sc, R_IQRSN, B_IQRSN_K1, 0x0);
	rtwx_phy_write32_mask(sc, R_IQRSN, B_IQRSN_K2, 0x0);
	rtwx_rf_write(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x0);
	rtwx_rf_write(sc, path, RR_LUTWE, RR_LUTWE_LOK, 0x0);
	rtwx_rf_write(sc, path, RR_MOD, RR_MOD_MASK, 0x3);
	rtwx_rf_write(sc, path, RR_RSV1, RR_RSV1_RST, 0x1);
	rtwx_rf_write(sc, path, RR_BBDC, RR_BBDC_SEL, 0x1);
}


/* The non-DBCC tables of _iqk_macbb_setting() and _iqk_afebb_restore() */
static void
rtwx_rfk_write_reg3(struct rtwx_softc* sc, const struct rtwx_reg3_def* defs,
	size_t count)
{
	for (size_t i = 0; i < count; i++)
		rtwx_phy_write32_mask(sc, defs[i].addr, defs[i].mask, defs[i].data);
}


/* _iqk_preset() */
static void
_iqk_preset(struct rtwx_softc* sc, uint8_t path)
{
	const uint8_t idx = 0;

	rtwx_phy_write32_mask(sc, R_COEF_SEL + (path << 8), B_COEF_SEL_IQC, idx);
	rtwx_phy_write32_mask(sc, R_CFIR_LUT + (path << 8), B_CFIR_LUT_G3, idx);

	rtwx_rf_write(sc, path, RR_RSV1, RR_RSV1_RST, 0x0);
	rtwx_rf_write(sc, path, RR_BBDC, RR_BBDC_SEL, 0x0);
	rtwx_phy_write32_mask(sc, R_NCTL_RPT, MASKDWORD, 0x00000080);
	rtwx_phy_write32_mask(sc, R_KIP_SYSCFG, MASKDWORD, 0x81ff010a);
}


/* _iqk_init() */
static void
_iqk_init(struct rtwx_softc* sc)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;

	rtwx_phy_write32_mask(sc, R_IQKINF, MASKDWORD, 0x0);
	if (iqk->is_iqk_init)
		return;

	memset(iqk, 0, sizeof(*iqk));
	iqk->is_iqk_init = true;
	iqk->is_nbiqk = false;
}


/*!	_wait_rx_mode(): waits up to 5 ms per path for the RF to leave TX mode
	(mode 2).
*/
static void
_wait_rx_mode(struct rtwx_softc* sc)
{
	for (uint8_t path = 0; path < RF_PATH_NUM_8852B; path++) {
		for (bigtime_t waited = 0; waited <= 5000; waited += 2) {
			if (rtwx_rf_read(sc, path, RR_MOD, RR_MOD_MASK) != 2)
				break;
			rtwx_delay(2);
		}
	}
}


/*!	_doiqk(): one path, with the BB and RF registers saved and restored
	around it.
*/
static void
_doiqk(struct rtwx_softc* sc, uint8_t path)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	uint32_t backup_bb_val[BACKUP_BB_REGS_NR];
	uint32_t backup_rf_val[BACKUP_RF_REGS_NR];

	iqk->iqk_times++;
	_iqk_get_ch_info(sc, path);

	_rfk_backup_bb_reg(sc, backup_bb_val);
	_rfk_backup_rf_reg(sc, backup_rf_val, path);
	rtwx_rfk_write_reg3(sc, rtw8852b_set_nondbcc_path01,
		nitems(rtw8852b_set_nondbcc_path01));
	_iqk_preset(sc, path);
	_iqk_by_path(sc, path);
	_iqk_restore(sc, path);
	rtwx_rfk_write_reg3(sc, rtw8852b_restore_nondbcc_path01,
		nitems(rtw8852b_restore_nondbcc_path01));
	_rfk_restore_bb_reg(sc, backup_bb_val);
	_rfk_restore_rf_reg(sc, backup_rf_val, path);
}


//	#pragma mark - entry points (rtw8852b_rfk.c:2692-2718, 3739-3810)


/*!	_set_dpd_backoff() through rtw8852b_dpk_init(): if the OFDM backoff and
	TX scale add up to 44 or more, the DPD backoff goes to the BB and is
	set to 0 dB.
*/
void
rtwx_rfk_dpk_init(struct rtwx_softc* sc)
{
	uint8_t ofdm_bkof = rtwx_phy_read32_mask(sc, R_DPD_BF, B_DPD_BF_OFDM);
	uint8_t tx_scale = rtwx_phy_read32_mask(sc, R_DPD_BF, B_DPD_BF_SCA);
	bool moved = ofdm_bkof + tx_scale >= 44;

	if (moved) {
		for (uint8_t path = 0; path < RF_PATH_NUM_8852B; path++) {
			rtwx_phy_write32_mask(sc, R_DPD_CH0A + (path << 8), B_DPD_CFG,
				0x7f7f7f);
		}
	}
	sc->sc_dpk_gs = moved ? 0x7f : 0x5b;
	RTWX_LOG("rfk: dpd backoff: ofdm %u + scale %u -> %s, gs 0x%02x",
		ofdm_bkof, tx_scale, moved ? "0 dB on the DPD, rest on the BB"
			: "kept", sc->sc_dpk_gs);
}


/* rtw8852b_rck() */
status_t
rtwx_rfk_rck(struct rtwx_softc* sc)
{
	bool done[RF_PATH_NUM_8852B];
	uint32_t value[RF_PATH_NUM_8852B];

	for (uint8_t path = 0; path < RF_PATH_NUM_8852B; path++)
		value[path] = _rck(sc, path, &done[path]);

	RTWX_LOG("rfk: rck: S0 0x%02x (%s), S1 0x%02x (%s)", value[0],
		done[0] ? "done" : "TIMEOUT", value[1],
		done[1] ? "done" : "TIMEOUT");
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	return done[0] && done[1] ? B_OK : B_TIMED_OUT;
}


/*!	rtw8852b_dack(): the DAC calibration; the coexistence notifications
	around it (rtw89_btc_ntfy_wl_rfk()) are not sent (no BT).
*/
status_t
rtwx_rfk_dack(struct rtwx_softc* sc)
{
	struct rtwx_dack_info* dack = &sc->sc_dack;
	int32_t dc[2][2];
	bool drckDone;

	memset(dack->addck_timeout, 0, sizeof(dack->addck_timeout));
	memset(dack->dadck_timeout, 0, sizeof(dack->dadck_timeout));
	memset(dack->msbk_timeout, 0, sizeof(dack->msbk_timeout));
	_dac_cal(sc, &drckDone, dc);

	RTWX_LOG("rfk: dack: drck %s; S0 addck ic 0x%x qc 0x%x (dc %d/%d), dadck "
		"0x%x/0x%x, biask 0x%x/0x%x, msbk[0] 0x%x/0x%x; timeouts addck %d "
		"msbk %d dadck %d", drckDone ? "done" : "TIMEOUT",
		dack->addck_d[0][0], dack->addck_d[0][1], dc[0][0], dc[0][1],
		dack->dadck_d[0][0], dack->dadck_d[0][1], dack->biask_d[0][0],
		dack->biask_d[0][1], dack->msbk_d[0][0][0], dack->msbk_d[0][1][0],
		dack->addck_timeout[0], dack->msbk_timeout[0], dack->dadck_timeout[0]);
	RTWX_LOG("rfk: dack: S1 addck ic 0x%x qc 0x%x (dc %d/%d), dadck "
		"0x%x/0x%x, biask 0x%x/0x%x, msbk[0] 0x%x/0x%x; timeouts addck %d "
		"msbk %d dadck %d", dack->addck_d[1][0], dack->addck_d[1][1],
		dc[1][0], dc[1][1], dack->dadck_d[1][0], dack->dadck_d[1][1],
		dack->biask_d[1][0], dack->biask_d[1][1], dack->msbk_d[1][0][0],
		dack->msbk_d[1][1][0], dack->addck_timeout[1], dack->msbk_timeout[1],
		dack->dadck_timeout[1]);

	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	for (int path = 0; path < 2; path++) {
		if (dack->addck_timeout[path] || dack->msbk_timeout[path]
			|| dack->dadck_timeout[path])
			return B_TIMED_OUT;
	}
	return drckDone ? B_OK : B_TIMED_OUT;
}


/*!	rtw8852b_rx_dck(): with the scheduler's TX stopped and both paths out
	of TX mode, the RX DC calibration. The value logged is RR_DCK after it.
*/
status_t
rtwx_rfk_rx_dck(struct rtwx_softc* sc)
{
	uint16_t txEnable;
	status_t status = rtwx_mac_stop_sch_tx(sc, &txEnable);
	if (status != B_OK)
		return status;
	_wait_rx_mode(sc);

	_rx_dck(sc);

	status = rtwx_mac_resume_sch_tx(sc, txEnable);
	RTWX_LOG("rfk: rx dck: RR_DCK S0 0x%05x S1 0x%05x, RR_MOD S0 0x%05x S1 "
		"0x%05x", rtwx_rf_read(sc, RF_PATH_A, RR_DCK, RFREG_MASK),
		rtwx_rf_read(sc, RF_PATH_B, RR_DCK, RFREG_MASK),
		rtwx_rf_read(sc, RF_PATH_A, RR_MOD, RFREG_MASK),
		rtwx_rf_read(sc, RF_PATH_B, RR_MOD, RFREG_MASK));
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	return status;
}


/*!	rtw8852b_iqk(): with the scheduler's TX stopped and both paths out of
	TX mode, the IQK of path A, then path B, on the current channel.
	Returns B_ERROR if a part failed; the results are logged per path.
*/
status_t
rtwx_rfk_iqk(struct rtwx_softc* sc)
{
	struct rtwx_iqk_info* iqk = &sc->sc_iqk;
	uint16_t txEnable;

	status_t status = rtwx_mac_stop_sch_tx(sc, &txEnable);
	if (status != B_OK)
		return status;
	_wait_rx_mode(sc);

	_iqk_init(sc);
	_doiqk(sc, RF_PATH_A);
	_doiqk(sc, RF_PATH_B);

	status = rtwx_mac_resume_sch_tx(sc, txEnable);

	// IQK_RES, TXIQC and RXIQC as _iqk_info_iqk() read them during the
	// calibration (rtw89's bp_* values), then TXIQC and RXIQC as
	// _iqk_restore() left them: with the wide band calibration
	// (IQK_RES 0x505, the CFIR tables) that is nb_txcfir and nb_rxcfir,
	// 0x40000000 if the part passed.
	bool failed = false;
	for (uint8_t path = 0; path < RF_PATH_NUM_8852B; path++) {
		RTWX_LOG("rfk: iqk S%u ch %u: lok tries %u fail coarse %d fine %d "
			"(idac 0x%05x vbuf 0x%05x), txk %s, rxk %s; IQK_RES 0x%08x TXIQC "
			"0x%08x RXIQC 0x%08x, after restore TXIQC 0x%08x RXIQC 0x%08x",
			path, iqk->iqk_ch[path],
			iqk->lok_tries[path], iqk->lok_cor_fail[path],
			iqk->lok_fin_fail[path], iqk->lok_idac[path], iqk->lok_vbuf[path],
			iqk->iqk_tx_fail[path] ? "FAIL" : "ok",
			iqk->iqk_rx_fail[path] ? "FAIL" : "ok", iqk->bp_iqkenable[path],
			iqk->bp_txkresult[path], iqk->bp_rxkresult[path],
			rtwx_phy_read32(sc, R_TXIQC + (path << 8)),
			rtwx_phy_read32(sc, R_RXIQC + (path << 8)));
		failed |= iqk->iqk_tx_fail[path] || iqk->iqk_rx_fail[path];
	}
	RTWX_LOG("rfk: iqk: IQKINF 0x%08x, times %u, fail count %u",
		rtwx_phy_read32(sc, R_IQKINF), iqk->iqk_times, iqk->iqk_fail_cnt);

	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	if (status != B_OK)
		return status;
	return failed ? B_ERROR : B_OK;
}
