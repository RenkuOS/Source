/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The register sequences of the RTL8852B DAC calibration, imported
 * mechanically from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89/rtw8852b_rfk_table.c, lines 7-167
 * (the tables the DPK and TSSI calibrations use are not imported). That
 * file is licensed GPL-2.0 OR BSD-3-Clause; it is used here under
 * BSD-3-Clause. Only the names are changed: rtw89_reg5_def to
 * rtwx_reg5_def, RTW89_DECL_RFK_ to RTWX_RFK_, RTW89_DECLARE_RFK_TBL to
 * RTWX_DECLARE_RFK_TBL and the rtw8852b_ prefix to rtwx_8852b_.
 */


#include <sys/param.h>
#include <sys/systm.h>

#include "rtwx_bits.h"
#include "if_rtwx_rfk.h"


static const struct rtwx_reg5_def rtwx_8852b_afe_init_defs[] = {
	RTWX_RFK_WM(0xC0D4, 0xffffffff, 0x4486888c),
	RTWX_RFK_WM(0xC0D8, 0xffffffff, 0xc6ba10e0),
	RTWX_RFK_WM(0xc0dc, 0xffffffff, 0x30c52868),
	RTWX_RFK_WM(0xc0e0, 0xffffffff, 0x05008128),
	RTWX_RFK_WM(0xc0e4, 0xffffffff, 0x0000272b),
	RTWX_RFK_WM(0xC1D4, 0xffffffff, 0x4486888c),
	RTWX_RFK_WM(0xC1D8, 0xffffffff, 0xc6ba10e0),
	RTWX_RFK_WM(0xc1dc, 0xffffffff, 0x30c52868),
	RTWX_RFK_WM(0xc1e0, 0xffffffff, 0x05008128),
	RTWX_RFK_WM(0xc1e4, 0xffffffff, 0x0000272b),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_afe_init_defs);

static const struct rtwx_reg5_def rtwx_8852b_check_addc_defs_a[] = {
	RTWX_RFK_WM(0x20f4, BIT(24), 0x0),
	RTWX_RFK_WM(0x20f8, 0x80000000, 0x1),
	RTWX_RFK_WM(0x20f0, 0xff0000, 0x1),
	RTWX_RFK_WM(0x20f0, 0xf00, 0x2),
	RTWX_RFK_WM(0x20f0, 0xf, 0x0),
	RTWX_RFK_WM(0x20f0, 0xc0, 0x2),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_check_addc_defs_a);

static const struct rtwx_reg5_def rtwx_8852b_check_addc_defs_b[] = {
	RTWX_RFK_WM(0x20f4, BIT(24), 0x0),
	RTWX_RFK_WM(0x20f8, 0x80000000, 0x1),
	RTWX_RFK_WM(0x20f0, 0xff0000, 0x1),
	RTWX_RFK_WM(0x20f0, 0xf00, 0x2),
	RTWX_RFK_WM(0x20f0, 0xf, 0x0),
	RTWX_RFK_WM(0x20f0, 0xc0, 0x3),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_check_addc_defs_b);

static const struct rtwx_reg5_def rtwx_8852b_check_dadc_en_defs_a[] = {
	RTWX_RFK_WM(0x032C, BIT(30), 0x0),
	RTWX_RFK_WM(0x030C, 0x0f000000, 0xf),
	RTWX_RFK_WM(0x030C, 0x0f000000, 0x3),
	RTWX_RFK_WM(0x032C, BIT(16), 0x0),
	RTWX_RFK_WM(0x12dc, BIT(0), 0x1),
	RTWX_RFK_WM(0x12e8, BIT(2), 0x1),
	RTWX_RFK_WRF(RF_PATH_A, 0x8f, BIT(13), 0x1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_check_dadc_en_defs_a);

static const struct rtwx_reg5_def rtwx_8852b_check_dadc_en_defs_b[] = {
	RTWX_RFK_WM(0x032C, BIT(30), 0x0),
	RTWX_RFK_WM(0x030C, 0x0f000000, 0xf),
	RTWX_RFK_WM(0x030C, 0x0f000000, 0x3),
	RTWX_RFK_WM(0x032C, BIT(16), 0x0),
	RTWX_RFK_WM(0x32dc, BIT(0), 0x1),
	RTWX_RFK_WM(0x32e8, BIT(2), 0x1),
	RTWX_RFK_WRF(RF_PATH_B, 0x8f, BIT(13), 0x1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_check_dadc_en_defs_b);

static const struct rtwx_reg5_def rtwx_8852b_check_dadc_dis_defs_a[] = {
	RTWX_RFK_WM(0x12dc, BIT(0), 0x0),
	RTWX_RFK_WM(0x12e8, BIT(2), 0x0),
	RTWX_RFK_WRF(RF_PATH_A, 0x8f, BIT(13), 0x0),
	RTWX_RFK_WM(0x032C, BIT(16), 0x1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_check_dadc_dis_defs_a);

static const struct rtwx_reg5_def rtwx_8852b_check_dadc_dis_defs_b[] = {
	RTWX_RFK_WM(0x32dc, BIT(0), 0x0),
	RTWX_RFK_WM(0x32e8, BIT(2), 0x0),
	RTWX_RFK_WRF(RF_PATH_B, 0x8f, BIT(13), 0x0),
	RTWX_RFK_WM(0x032C, BIT(16), 0x1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_check_dadc_dis_defs_b);

static const struct rtwx_reg5_def rtwx_8852b_dack_s0_1_defs[] = {
	RTWX_RFK_WM(0x12A0, BIT(15), 0x1),
	RTWX_RFK_WM(0x12A0, 0x00007000, 0x3),
	RTWX_RFK_WM(0x12B8, BIT(30), 0x1),
	RTWX_RFK_WM(0x030C, BIT(28), 0x1),
	RTWX_RFK_WM(0x032C, 0x80000000, 0x0),
	RTWX_RFK_WM(0xC0D8, BIT(16), 0x1),
	RTWX_RFK_WM(0xc0dc, 0x0c000000, 0x3),
	RTWX_RFK_WM(0xC004, BIT(30), 0x0),
	RTWX_RFK_WM(0xc024, BIT(30), 0x0),
	RTWX_RFK_WM(0xC004, 0x3ff00000, 0x30),
	RTWX_RFK_WM(0xC004, 0xc0000000, 0x0),
	RTWX_RFK_WM(0xC004, BIT(17), 0x1),
	RTWX_RFK_WM(0xc024, BIT(17), 0x1),
	RTWX_RFK_WM(0xc00c, BIT(2), 0x0),
	RTWX_RFK_WM(0xc02c, BIT(2), 0x0),
	RTWX_RFK_WM(0xC004, BIT(0), 0x1),
	RTWX_RFK_WM(0xc024, BIT(0), 0x1),
	RTWX_RFK_DELAY(1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_dack_s0_1_defs);

static const struct rtwx_reg5_def rtwx_8852b_dack_s0_2_defs[] = {
	RTWX_RFK_WM(0xc0dc, 0x0c000000, 0x0),
	RTWX_RFK_WM(0xc00c, BIT(2), 0x1),
	RTWX_RFK_WM(0xc02c, BIT(2), 0x1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_dack_s0_2_defs);

static const struct rtwx_reg5_def rtwx_8852b_dack_s0_3_defs[] = {
	RTWX_RFK_WM(0xC004, BIT(0), 0x0),
	RTWX_RFK_WM(0xc024, BIT(0), 0x0),
	RTWX_RFK_WM(0xC0D8, BIT(16), 0x0),
	RTWX_RFK_WM(0x12A0, BIT(15), 0x0),
	RTWX_RFK_WM(0x12A0, 0x00007000, 0x7),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_dack_s0_3_defs);

static const struct rtwx_reg5_def rtwx_8852b_dack_s1_1_defs[] = {
	RTWX_RFK_WM(0x32a0, BIT(15), 0x1),
	RTWX_RFK_WM(0x32a0, 0x7000, 0x3),
	RTWX_RFK_WM(0x32B8, BIT(30), 0x1),
	RTWX_RFK_WM(0x030C, BIT(28), 0x1),
	RTWX_RFK_WM(0x032C, 0x80000000, 0x0),
	RTWX_RFK_WM(0xC1D8, BIT(16), 0x1),
	RTWX_RFK_WM(0xc1dc, 0x0c000000, 0x3),
	RTWX_RFK_WM(0xc104, BIT(30), 0x0),
	RTWX_RFK_WM(0xc124, BIT(30), 0x0),
	RTWX_RFK_WM(0xc104, 0x3ff00000, 0x30),
	RTWX_RFK_WM(0xc104, 0xc0000000, 0x0),
	RTWX_RFK_WM(0xc104, BIT(17), 0x1),
	RTWX_RFK_WM(0xc124, BIT(17), 0x1),
	RTWX_RFK_WM(0xc10c, BIT(2), 0x0),
	RTWX_RFK_WM(0xc12c, BIT(2), 0x0),
	RTWX_RFK_WM(0xc104, BIT(0), 0x1),
	RTWX_RFK_WM(0xc124, BIT(0), 0x1),
	RTWX_RFK_DELAY(1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_dack_s1_1_defs);

static const struct rtwx_reg5_def rtwx_8852b_dack_s1_2_defs[] = {
	RTWX_RFK_WM(0xc1dc, 0x0c000000, 0x0),
	RTWX_RFK_WM(0xc10c, BIT(2), 0x1),
	RTWX_RFK_WM(0xc12c, BIT(2), 0x1),
	RTWX_RFK_DELAY(1),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_dack_s1_2_defs);

static const struct rtwx_reg5_def rtwx_8852b_dack_s1_3_defs[] = {
	RTWX_RFK_WM(0xc104, BIT(0), 0x0),
	RTWX_RFK_WM(0xc124, BIT(0), 0x0),
	RTWX_RFK_WM(0xC1D8, BIT(16), 0x0),
	RTWX_RFK_WM(0x32a0, BIT(15), 0x0),
	RTWX_RFK_WM(0x32a0, 0x7000, 0x7),
};

RTWX_DECLARE_RFK_TBL(rtwx_8852b_dack_s1_3_defs);
