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


/* enum rtw89_band, rtw89_bandwidth and rtw89_subband (core.h:108-126,
   338-341, 948-953) */
#define RTW89_BAND_2G				0
#define RTW89_BAND_5G				1
#define RTW89_CHANNEL_WIDTH_20		0
#define RTW89_CHANNEL_WIDTH_40		1
#define RTW89_CHANNEL_WIDTH_80		2

/* enum rtw89_sc_offset (core.h:1010-1022): the primary channel index */
#define RTW89_SC_DONT_CARE			0
#define RTW89_SC_20_UPPER			1
#define RTW89_SC_20_LOWER			2
#define RTW89_SC_20_UPMOST			3
#define RTW89_SC_20_LOWEST			4
#define RTW89_CH_2G					0
#define RTW89_CH_5G_BAND_1			1
#define RTW89_CH_5G_BAND_3			3
#define RTW89_CH_5G_BAND_4			4

/*!	The parts of struct rtw89_chan (core.h:1040-1055) the 8852B code uses:
	center and primary channel, band, bandwidth, and what rtw89_chan_create()
	derives from them (chan.c).
*/
struct rtwx_chan {
	uint8_t		channel;
	uint8_t		primary_channel;
	uint8_t		band_type;
	uint8_t		band_width;
	uint32_t	freq;
	uint8_t		subband_type;
	uint8_t		pri_ch_idx;
};


/*!	The parts of struct rtw89_phy_efuse_gain (core.h:7295-7305) the 8852B
	uses: RX gain offsets per path and gain offset band (2G CCK, 2G OFDM,
	5G low, mid, high), the gain compensation per path and subband, and
	the bases read after the BB table.
*/
#define RTWX_GAIN_OFFSET_NR			5
#define RTWX_SUBBAND_2GHZ_5GHZ_NR	5
struct rtwx_efuse_gain {
	bool		offset_valid;
	bool		comp_valid;
	int8_t		offset[RTWX_RF_PATH_NUM][RTWX_GAIN_OFFSET_NR];
	int8_t		offset_base;
	int8_t		rssi_base;
	int8_t		comp[RTWX_RF_PATH_NUM][RTWX_SUBBAND_2GHZ_5GHZ_NR];
};

/* The parts of struct rtw89_power_trim_info (core.h:6955-6963) */
struct rtwx_power_trim {
	bool		pg_thermal_trim;
	bool		pg_pa_bias_trim;
	uint8_t		thermal_trim[RTWX_RF_PATH_NUM];
	uint8_t		pa_bias_trim[RTWX_RF_PATH_NUM];
};


/*!	struct rtw89_txpwr_byrate (core.h:825-832) for one band and the first
	bandwidth: CCK, OFDM, MCS and HE DCM rates per OFDMA and stream count,
	and the rate offsets.
*/
struct rtwx_txpwr_byrate {
	int8_t		cck[4];
	int8_t		ofdm[8];
	int8_t		mcs[2][4][16];
	int8_t		hedcm[2][2][4];
	int8_t		offset[8];
};


#endif	/* _IF_RTWX_PHY_H_ */
