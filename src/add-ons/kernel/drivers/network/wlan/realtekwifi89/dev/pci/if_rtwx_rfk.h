/*
 * Copyright(c) 2019-2022  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The RF calibration of the RTL8852B: the register sequence table format
 * and the calibration state, taken from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89: phy.h, core.h and
 * rtw8852b_rfk_table.h. Those files are licensed GPL-2.0 OR BSD-3-Clause;
 * they are used here under BSD-3-Clause. The comments give the file and
 * line each definition comes from.
 */
#ifndef _IF_RTWX_RFK_H_
#define _IF_RTWX_RFK_H_


#define RF_PATH_A					0
#define RF_PATH_B					1

/* enum rtw89_rfk_flag, struct rtw89_reg5_def (phy.h:905-950, core.h:5248) */
#define RTW89_RFK_F_WRF				0	// RF register, masked
#define RTW89_RFK_F_WM				1	// BB register, masked
#define RTW89_RFK_F_WS				2	// BB register, bits set
#define RTW89_RFK_F_WC				3	// BB register, bits cleared
#define RTW89_RFK_F_DELAY			4	// delay in us

struct rtwx_reg5_def {
	uint8_t		flag;
	uint8_t		path;
	uint32_t	addr;
	uint32_t	mask;
	uint32_t	data;
};

struct rtwx_rfk_tbl {
	const struct rtwx_reg5_def*	defs;
	uint32_t					size;
};

#define RTWX_DECLARE_RFK_TBL(name) \
	const struct rtwx_rfk_tbl name ## _tbl = { name, nitems(name) }
#define RTWX_RFK_WRF(_path, _addr, _mask, _data) \
	{ RTW89_RFK_F_WRF, _path, _addr, _mask, _data }
#define RTWX_RFK_WM(_addr, _mask, _data) \
	{ RTW89_RFK_F_WM, 0, _addr, _mask, _data }
#define RTWX_RFK_WS(_addr, _mask) \
	{ RTW89_RFK_F_WS, 0, _addr, _mask, 0 }
#define RTWX_RFK_WC(_addr, _mask) \
	{ RTW89_RFK_F_WC, 0, _addr, _mask, 0 }
#define RTWX_RFK_DELAY(_data) \
	{ RTW89_RFK_F_DELAY, 0, 0, 0, _data }

/* The tables the DAC calibration uses (rtw8852b_rfk_table.h) */
extern const struct rtwx_rfk_tbl rtwx_8852b_afe_init_defs_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_check_addc_defs_a_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_check_addc_defs_b_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_check_dadc_en_defs_a_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_check_dadc_en_defs_b_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_check_dadc_dis_defs_a_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_check_dadc_dis_defs_b_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_dack_s0_1_defs_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_dack_s0_2_defs_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_dack_s0_3_defs_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_dack_s1_1_defs_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_dack_s1_2_defs_tbl;
extern const struct rtwx_rfk_tbl rtwx_8852b_dack_s1_3_defs_tbl;

/* struct rtw89_dack_info (core.h:6617-6630) */
#define RTW89_DACK_PATH_NR			2
#define RTW89_DACK_IDX_NR			2
#define RTW89_DACK_MSBK_NR			16

struct rtwx_dack_info {
	bool		dack_done;
	uint8_t		msbk_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR]
					[RTW89_DACK_MSBK_NR];
	uint8_t		dadck_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR];
	uint16_t	addck_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR];
	uint16_t	biask_d[RTW89_DACK_PATH_NR][RTW89_DACK_IDX_NR];
	uint32_t	dack_cnt;
	bool		addck_timeout[RTW89_DACK_PATH_NR];
	bool		dadck_timeout[RTW89_DACK_PATH_NR];
	bool		msbk_timeout[RTW89_DACK_PATH_NR];
};

/*!	The parts of struct rtw89_iqk_info (core.h) the 8852B IQK uses, for
	one channel table entry (rtw89 keeps RTW89_IQK_CHS_NR; with a single
	channel context the entry is always 0, rtw8852b_mcc_get_ch_info()).
*/
#define RTW8852B_IQK_SS				2

struct rtwx_iqk_info {
	bool		is_iqk_init;
	bool		is_nbiqk;
	uint32_t	iqk_times;
	uint32_t	iqk_fail_cnt;
	uint8_t		iqk_band[RTW8852B_IQK_SS];
	uint8_t		iqk_bw[RTW8852B_IQK_SS];
	uint8_t		iqk_ch[RTW8852B_IQK_SS];
	bool		lok_cor_fail[RTW8852B_IQK_SS];
	bool		lok_fin_fail[RTW8852B_IQK_SS];
	bool		iqk_tx_fail[RTW8852B_IQK_SS];
	bool		iqk_rx_fail[RTW8852B_IQK_SS];
	bool		is_wb_txiqk[RTW8852B_IQK_SS];
	bool		is_wb_rxiqk[RTW8852B_IQK_SS];
	uint32_t	nb_txcfir[RTW8852B_IQK_SS];
	uint32_t	nb_rxcfir[RTW8852B_IQK_SS];
	uint32_t	bp_iqkenable[RTW8852B_IQK_SS];
	uint32_t	bp_txkresult[RTW8852B_IQK_SS];
	uint32_t	bp_rxkresult[RTW8852B_IQK_SS];
	uint32_t	lok_idac[RTW8852B_IQK_SS];
	uint32_t	lok_vbuf[RTW8852B_IQK_SS];
	uint8_t		syn1to2;
	uint32_t	lok_tries[RTW8852B_IQK_SS];	// ours, for the log
};


#endif	/* _IF_RTWX_RFK_H_ */
