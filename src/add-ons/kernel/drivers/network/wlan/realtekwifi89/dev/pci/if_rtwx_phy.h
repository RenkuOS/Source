/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Data layouts of the RTL8852B PHY tables, taken from Linux v7.3.9 (commit
 * d88db0afbbce) drivers/net/wireless/realtek/rtw89: core.h, fw.h, fw.c and
 * rtw8852b.c. Those files are licensed GPL-2.0 OR BSD-3-Clause; they are
 * used here under BSD-3-Clause. The comments give the file and line each
 * layout comes from.
 */
#ifndef _IF_RTWX_PHY_H_
#define _IF_RTWX_PHY_H_


#define RTWX_RF_PATH_NUM			2		// rtw8852b.c:1011
#define RTWX_FW_ELEMENT_ID_NUM		30		// enum rtw89_fw_element_id, fw.h

/*!	A register table of a firmware element: \a count {le32 addr, le32 data}
	pairs (struct rtw89_phy_table built by rtw89_build_phy_tbl_from_elm(),
	fw.c:1130-1203). The data stays in the firmware file.
*/
struct rtwx_phy_table {
	const uint8_t*		regs;
	uint32_t			count;
	uint8_t				rf_path;
};

/*!	The TX power table of a firmware element taken for this card
	(struct rtw89_txpwr_conf, rtw89_fw_recognize_txpwr_from_elm(),
	fw.c:1206-1250); applied in a later stage.
*/
struct rtwx_txpwr_conf {
	const uint8_t*		data;
	uint32_t			num_ents;
	uint8_t				ent_sz;
	uint8_t				rfe_type;
};

/*!	struct rtw89_phy_bb_gain_info (core.h:7258-7272) for the two paths of
	the 8852B, filled from the BB gain table.
*/
#define RTWX_BB_GAIN_BAND_NR		8
#define RTWX_LNA_GAIN_NUM			7
#define RTWX_TIA_GAIN_NUM			2
struct rtwx_bb_gain {
	int8_t	lna_gain[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM][RTWX_LNA_GAIN_NUM];
	int8_t	tia_gain[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM][RTWX_TIA_GAIN_NUM];
	int8_t	lna_gain_bypass[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM]
				[RTWX_LNA_GAIN_NUM];
	int8_t	lna_op1db[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM]
				[RTWX_LNA_GAIN_NUM];
	int8_t	tia_lna_op1db[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM]
				[RTWX_LNA_GAIN_NUM + 1];
	int8_t	rpl_ofst_20[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM];
	int8_t	rpl_ofst_40[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM][9];
	int8_t	rpl_ofst_80[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM][13];
	int8_t	rpl_ofst_160[RTWX_BB_GAIN_BAND_NR][RTWX_RF_PATH_NUM][15];
};


#endif	/* _IF_RTWX_PHY_H_ */
