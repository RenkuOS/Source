/*
 * Copyright(c) 2019-2022  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Setting the channel of the RTL8852B: MAC, BB and RF (with the LO lock
 * check), the steps around it, and the parts of the dynamic mechanism
 * init that depend on the efuse (BB settings, RX path, power trim).
 * Ported from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89: core.c, phy.c, rtw8852b.c,
 * rtw8852b_common.c and rtw8852b_rfk.c. Those files are licensed GPL-2.0
 * OR BSD-3-Clause; they are used here under BSD-3-Clause. The comments
 * give the file and line each function comes from. 20, 40 and 80 MHz
 * channels are supported; 5, 10 and 160 MHz are not (the 8852B has no 160).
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


#define RF_A						BIT(0)		// enum rtw89_rf_path_bit
#define RF_B						BIT(1)
#define RF_AB						(RF_A | RF_B)
#define S8_MIN						(-128)
#define S8_MAX						127


static int32_t
rtwx_clamp(int32_t value, int32_t low, int32_t high)
{
	return value < low ? low : value > high ? high : value;
}


//	#pragma mark - MAC (rtw8852b_common.c:451-500)


/*!	rtw89_phy_get_txsc() (phy.c:805-860) for 20, 40 and 80 MHz: the TX
	subcarrier index of a \a dbw wide part of the channel holding the
	primary channel.
*/
static uint8_t
rtwx_get_txsc(const struct rtwx_chan* chan, uint8_t dbw)
{
	uint8_t primary = chan->primary_channel;
	uint8_t central = chan->channel;

	if (chan->band_width == dbw || chan->band_width == RTW89_CHANNEL_WIDTH_20)
		return 0;
	if (chan->band_width == RTW89_CHANNEL_WIDTH_40)
		return primary > central ? 1 : 2;
	// 80 MHz
	if (dbw == RTW89_CHANNEL_WIDTH_20) {
		return primary > central ? (primary - central) >> 1
			: ((central - primary) >> 1) + 1;
	}
	return primary > central ? 9 : 10;
}


/*!	__rtw8852bx_set_channel_mac() (rtw8852b_common.c:451-500): the RF
	mode and TX subcarrier of the bandwidth, and the band mode of the rate
	check.
*/
static void
rtwx_set_channel_mac(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	switch (chan->band_width) {
		case RTW89_CHANNEL_WIDTH_80:
			rtwx_write8_mask(sc, R_AX_WMAC_RFMOD, B_AX_WMAC_RFMOD_MASK, BIT(1));
			rtwx_write32(sc, R_AX_TX_SUB_CARRIER_VALUE,
				rtwx_get_txsc(chan, RTW89_CHANNEL_WIDTH_20)
				| rtwx_get_txsc(chan, RTW89_CHANNEL_WIDTH_40) << 4);
			break;
		case RTW89_CHANNEL_WIDTH_40:
			rtwx_write8_mask(sc, R_AX_WMAC_RFMOD, B_AX_WMAC_RFMOD_MASK, BIT(0));
			rtwx_write32(sc, R_AX_TX_SUB_CARRIER_VALUE,
				rtwx_get_txsc(chan, RTW89_CHANNEL_WIDTH_20));
			break;
		default:
			rtwx_write8_clr(sc, R_AX_WMAC_RFMOD, B_AX_WMAC_RFMOD_MASK);
			rtwx_write32(sc, R_AX_TX_SUB_CARRIER_VALUE, 0);
			break;
	}

	if (chan->channel > 14) {
		rtwx_write8_clr(sc, R_AX_TXRATE_CHK, B_AX_BAND_MODE);
		rtwx_write8_set(sc, R_AX_TXRATE_CHK,
			B_AX_CHECK_CCK_EN | B_AX_RTS_LIMIT_IN_OFDM6);
	} else {
		rtwx_write8_set(sc, R_AX_TXRATE_CHK, B_AX_BAND_MODE);
		rtwx_write8_clr(sc, R_AX_TXRATE_CHK,
			B_AX_CHECK_CCK_EN | B_AX_RTS_LIMIT_IN_OFDM6);
	}
}


//	#pragma mark - BB (rtw8852b_common.c:502-1203, phy.c:8555-8620)


static const uint32_t rtw8852bx_sco_barker_threshold[14] = {
	0x1cfea, 0x1d0e1, 0x1d1d7, 0x1d2cd, 0x1d3c3, 0x1d4b9, 0x1d5b0, 0x1d6a6,
	0x1d79c, 0x1d892, 0x1d988, 0x1da7f, 0x1db75, 0x1ddc4
};

static const uint32_t rtw8852bx_sco_cck_threshold[14] = {
	0x27de3, 0x27f35, 0x28088, 0x281da, 0x2832d, 0x2847f, 0x285d2, 0x28724,
	0x28877, 0x289c9, 0x28b1c, 0x28c6e, 0x28dc1, 0x290ed
};


/* rtw8852bx_ctrl_sco_cck() */
static void
rtwx_ctrl_sco_cck(struct rtwx_softc* sc, uint8_t primary)
{
	uint8_t element = primary - 1;

	rtwx_phy_write32_mask(sc, R_RXSCOBC, B_RXSCOBC_TH,
		rtw8852bx_sco_barker_threshold[element]);
	rtwx_phy_write32_mask(sc, R_RXSCOCCK, B_RXSCOCCK_TH,
		rtw8852bx_sco_cck_threshold[element]);
}


/* rtw8852bx_sco_mapping() */
static uint8_t
rtwx_sco_mapping(uint8_t central)
{
	if (central == 1)
		return 109;
	if (central >= 2 && central <= 6)
		return 108;
	if (central >= 7 && central <= 10)
		return 107;
	if (central >= 11 && central <= 14)
		return 106;
	if (central == 36 || central == 38)
		return 51;
	if (central >= 40 && central <= 58)
		return 50;
	if (central >= 60 && central <= 64)
		return 49;
	if (central == 100 || central == 102)
		return 48;
	if (central >= 104 && central <= 126)
		return 47;
	if (central >= 128 && central <= 151)
		return 46;
	if (central >= 153 && central <= 177)
		return 45;
	return 0;
}


/* struct rtw8852bx_bb_gain, bb_gain_lna and bb_gain_tia */
struct rtwx_bb_gain_reg {
	uint32_t	gain_g[2];
	uint32_t	gain_a[2];
	uint32_t	gain_mask;
};

static const struct rtwx_bb_gain_reg bb_gain_lna[RTWX_LNA_GAIN_NUM] = {
	{ {0x4678, 0x475C}, {0x45DC, 0x4740}, 0x00ff0000 },
	{ {0x4678, 0x475C}, {0x45DC, 0x4740}, 0xff000000 },
	{ {0x467C, 0x4760}, {0x4660, 0x4744}, 0x000000ff },
	{ {0x467C, 0x4760}, {0x4660, 0x4744}, 0x0000ff00 },
	{ {0x467C, 0x4760}, {0x4660, 0x4744}, 0x00ff0000 },
	{ {0x467C, 0x4760}, {0x4660, 0x4744}, 0xff000000 },
	{ {0x4680, 0x4764}, {0x4664, 0x4748}, 0x000000ff },
};

static const struct rtwx_bb_gain_reg bb_gain_tia[RTWX_TIA_GAIN_NUM] = {
	{ {0x4680, 0x4764}, {0x4664, 0x4748}, 0x00ff0000 },
	{ {0x4680, 0x4764}, {0x4664, 0x4748}, 0xff000000 },
};


/*!	rtw89_subband_to_bb_gain_band() (phy.h:833-858) for 2 and 5 GHz: the
	BB gain bands are 2G, 5G_L, 5G_M, 5G_H, the subbands 2G, 5G_BAND_1, 3,
	4.
*/
static uint8_t
rtwx_subband_to_bb_gain_band(uint8_t subband)
{
	switch (subband) {
		case RTW89_CH_5G_BAND_1:
			return 1;
		case RTW89_CH_5G_BAND_3:
			return 2;
		case RTW89_CH_5G_BAND_4:
			return 3;
		default:
			return 0;
	}
}


/*!	rtw89_subband_to_gain_offset_band_of_ofdm() (phy.h:801-830):
	2G_OFDM 1, 5G_LOW 2, 5G_MID 3, 5G_HIGH 4.
*/
static uint8_t
rtwx_subband_to_gain_offset_band(uint8_t subband)
{
	switch (subband) {
		case RTW89_CH_5G_BAND_1:
			return 2;
		case RTW89_CH_5G_BAND_3:
			return 3;
		case RTW89_CH_5G_BAND_4:
			return 4;
		default:
			return 1;
	}
}


/* rtw8852bx_set_gain_error() */
static void
rtwx_set_gain_error(struct rtwx_softc* sc, uint8_t subband, uint8_t path)
{
	const struct rtwx_bb_gain* gain = &sc->sc_bb_gain;
	uint8_t band = rtwx_subband_to_bb_gain_band(subband);

	for (int i = 0; i < RTWX_LNA_GAIN_NUM; i++) {
		uint32_t reg = subband == RTW89_CH_2G ? bb_gain_lna[i].gain_g[path]
			: bb_gain_lna[i].gain_a[path];
		rtwx_phy_write32_mask(sc, reg, bb_gain_lna[i].gain_mask,
			(uint32_t)(int32_t)gain->lna_gain[band][path][i]);
	}
	for (int i = 0; i < RTWX_TIA_GAIN_NUM; i++) {
		uint32_t reg = subband == RTW89_CH_2G ? bb_gain_tia[i].gain_g[path]
			: bb_gain_tia[i].gain_a[path];
		rtwx_phy_write32_mask(sc, reg, bb_gain_tia[i].gain_mask,
			(uint32_t)(int32_t)gain->tia_gain[band][path][i]);
	}
}


/*!	rtw8852bx_set_gain_offset() for the 8852B (the extended loss average
	is for the 8852BT): the efuse gain compensation and the RX gain
	offsets, with the bases read after the BB table (bb_sethw).
*/
static void
rtwx_set_gain_offset(struct rtwx_softc* sc, uint8_t subband)
{
	static const uint32_t gain_err_addr[2] = { R_P0_AGC_RSVD, R_P1_AGC_RSVD };
	static const uint32_t rssi_ofst_addr[2] = {
		R_PATH0_G_TIA1_LNA6_OP1DB_V1, R_PATH1_G_TIA1_LNA6_OP1DB_V1
	};
	const struct rtwx_efuse_gain* gain = &sc->sc_efuse_gain;
	int32_t tmp;

	if (gain->comp_valid) {
		for (int path = 0; path < 2; path++) {
			tmp = rtwx_clamp(gain->comp[path][subband] * 4, S8_MIN, S8_MAX);
			rtwx_phy_write32_mask(sc, gain_err_addr[path], 0xff, tmp);
		}
	}

	if (!gain->offset_valid)
		return;

	uint8_t ofdm_band = rtwx_subband_to_gain_offset_band(subband);
	int32_t offset_a = -gain->offset[RF_PATH_A][ofdm_band];
	int32_t offset_b = -gain->offset[RF_PATH_B][ofdm_band];

	tmp = -((offset_a * 4) + (gain->offset_base >> 2));
	tmp = rtwx_clamp(tmp, S8_MIN, S8_MAX);
	rtwx_phy_write32_mask(sc, rssi_ofst_addr[RF_PATH_A], B_PATH0_R_G_OFST_MASK,
		tmp);

	tmp = -((offset_b * 4) + (gain->offset_base >> 2));
	tmp = rtwx_clamp(tmp, S8_MIN, S8_MAX);
	rtwx_phy_write32_mask(sc, rssi_ofst_addr[RF_PATH_B], B_PATH0_R_G_OFST_MASK,
		tmp);

	int32_t offset_ofdm;
	int32_t offset_cck;
	if (sc->sc_antenna_rx == RF_B) {
		offset_ofdm = -gain->offset[RF_PATH_B][ofdm_band];
		offset_cck = -gain->offset[RF_PATH_B][0];
	} else {
		offset_ofdm = -gain->offset[RF_PATH_A][ofdm_band];
		offset_cck = -gain->offset[RF_PATH_A][0];
	}

	tmp = (offset_ofdm * 16) + gain->offset_base;
	tmp = rtwx_clamp(tmp, S8_MIN, S8_MAX);
	rtwx_phy_write32_mask(sc, R_P0_RPL1, B_P0_RPL1_BIAS_MASK, tmp);

	tmp = (offset_ofdm * 16) + gain->rssi_base;
	tmp = rtwx_clamp(tmp, S8_MIN, S8_MAX);
	rtwx_phy_write32_mask(sc, R_P1_RPL1, B_P0_RPL1_BIAS_MASK, tmp);

	if (subband == RTW89_CH_2G) {
		tmp = (offset_cck * 8) + (gain->offset_base >> 1);
		tmp = rtwx_clamp(tmp, S8_MIN >> 1, S8_MAX >> 1);
		rtwx_phy_write32_mask(sc, R_RX_RPL_OFST, B_RX_RPL_OFST_CCK_MASK, tmp);
	}
}


/* rtw8852bx_set_rxsc_rpl_comp() */
static void
rtwx_set_rxsc_rpl_comp(struct rtwx_softc* sc, uint8_t subband)
{
	const struct rtwx_bb_gain* gain = &sc->sc_bb_gain;
	uint8_t band = rtwx_subband_to_bb_gain_band(subband);
	uint32_t val;

#define AVG(field) ((uint32_t)(((int32_t)gain->field[band][RF_PATH_A] \
	+ gain->field[band][RF_PATH_B]) >> 1))
#define AVGI(field, i) ((uint32_t)(((int32_t)gain->field[band][RF_PATH_A][i] \
	+ gain->field[band][RF_PATH_B][i]) >> 1))

	val = FIELD_PREP(B_P0_RPL1_20_MASK, AVG(rpl_ofst_20))
		| FIELD_PREP(B_P0_RPL1_40_MASK, AVGI(rpl_ofst_40, 0))
		| FIELD_PREP(B_P0_RPL1_41_MASK, AVGI(rpl_ofst_40, 1));
	val >>= B_P0_RPL1_SHIFT;
	rtwx_phy_write32_mask(sc, R_P0_RPL1, B_P0_RPL1_MASK, val);
	rtwx_phy_write32_mask(sc, R_P1_RPL1, B_P0_RPL1_MASK, val);

	val = FIELD_PREP(B_P0_RTL2_42_MASK, AVGI(rpl_ofst_40, 2))
		| FIELD_PREP(B_P0_RTL2_80_MASK, AVGI(rpl_ofst_80, 0))
		| FIELD_PREP(B_P0_RTL2_81_MASK, AVGI(rpl_ofst_80, 1))
		| FIELD_PREP(B_P0_RTL2_8A_MASK, AVGI(rpl_ofst_80, 10));
	rtwx_phy_write32(sc, R_P0_RPL2, val);
	rtwx_phy_write32(sc, R_P1_RPL2, val);

	val = FIELD_PREP(B_P0_RTL3_82_MASK, AVGI(rpl_ofst_80, 2))
		| FIELD_PREP(B_P0_RTL3_83_MASK, AVGI(rpl_ofst_80, 3))
		| FIELD_PREP(B_P0_RTL3_84_MASK, AVGI(rpl_ofst_80, 4))
		| FIELD_PREP(B_P0_RTL3_89_MASK, AVGI(rpl_ofst_80, 9));
	rtwx_phy_write32(sc, R_P0_RPL3, val);
	rtwx_phy_write32(sc, R_P1_RPL3, val);

#undef AVG
#undef AVGI
}


/*!	rtw8852bx_ctrl_ch(): band select of both paths, the SCO compensation,
	the CCK TX filter, the gain error and offset and the RPL compensation.
*/
static void
rtwx_ctrl_ch(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	uint8_t central = chan->channel;
	bool is2g = central <= 14;

	rtwx_phy_write32_mask(sc, R_PATH0_BAND_SEL_V1, B_PATH0_BAND_SEL_MSK_V1,
		is2g ? 1 : 0);
	rtwx_phy_write32_mask(sc, R_PATH1_BAND_SEL_V1, B_PATH1_BAND_SEL_MSK_V1,
		is2g ? 1 : 0);

	rtwx_phy_write32_mask(sc, R_FC0_BW_V1, B_FC0_BW_INV,
		rtwx_sco_mapping(central));

	if (central == 14) {
		rtwx_phy_write32_mask(sc, R_TXFIR0, B_TXFIR_C01, 0x3b13ff);
		rtwx_phy_write32_mask(sc, R_TXFIR2, B_TXFIR_C23, 0x1c42de);
		rtwx_phy_write32_mask(sc, R_TXFIR4, B_TXFIR_C45, 0xfdb0ad);
		rtwx_phy_write32_mask(sc, R_TXFIR6, B_TXFIR_C67, 0xf60f6e);
		rtwx_phy_write32_mask(sc, R_TXFIR8, B_TXFIR_C89, 0xfd8f92);
		rtwx_phy_write32_mask(sc, R_TXFIRA, B_TXFIR_CAB, 0x2d011);
		rtwx_phy_write32_mask(sc, R_TXFIRC, B_TXFIR_CCD, 0x1c02c);
		rtwx_phy_write32_mask(sc, R_TXFIRE, B_TXFIR_CEF, 0xfff00a);
	} else {
		rtwx_phy_write32_mask(sc, R_TXFIR0, B_TXFIR_C01, 0x3d23ff);
		rtwx_phy_write32_mask(sc, R_TXFIR2, B_TXFIR_C23, 0x29b354);
		rtwx_phy_write32_mask(sc, R_TXFIR4, B_TXFIR_C45, 0xfc1c8);
		rtwx_phy_write32_mask(sc, R_TXFIR6, B_TXFIR_C67, 0xfdb053);
		rtwx_phy_write32_mask(sc, R_TXFIR8, B_TXFIR_C89, 0xf86f9a);
		rtwx_phy_write32_mask(sc, R_TXFIRA, B_TXFIR_CAB, 0xfaef92);
		rtwx_phy_write32_mask(sc, R_TXFIRC, B_TXFIR_CCD, 0xfe5fcc);
		rtwx_phy_write32_mask(sc, R_TXFIRE, B_TXFIR_CEF, 0xffdff5);
	}

	rtwx_set_gain_error(sc, chan->subband_type, RF_PATH_A);
	rtwx_set_gain_error(sc, chan->subband_type, RF_PATH_B);
	rtwx_set_gain_offset(sc, chan->subband_type);
	rtwx_set_rxsc_rpl_comp(sc, chan->subband_type);
}


/*!	rtw8852bx_ctrl_bw() (rtw8852b_common.c:900-1009) for 20, 40 and
	80 MHz, with rtw8852b_bw_setting() for both paths (the ADC and wide
	band ADC selection are the same for the three), then the RF mode of a
	path not used for RX. \a primary is the primary channel index; on
	40 MHz it also picks the CCK primary channel.
*/
static void
rtwx_ctrl_bw(struct rtwx_softc* sc, uint8_t primary, uint8_t bw)
{
	static const uint32_t adc_sel[2] = { 0xC0EC, 0xC1EC };
	static const uint32_t wbadc_sel[2] = { 0xC0E4, 0xC1E4 };

	uint32_t rx_path_0 = rtwx_phy_read32_mask(sc, R_CHBW_MOD_V1,
		B_ANT_RX_SEG0);

	rtwx_phy_write32_mask(sc, R_FC0_BW_V1, B_FC0_BW_SET,
		bw == RTW89_CHANNEL_WIDTH_80 ? 0x2 : bw == RTW89_CHANNEL_WIDTH_40
			? 0x1 : 0x0);
	rtwx_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_SBW, 0x0);
	rtwx_phy_write32_mask(sc, R_CHBW_MOD_V1, B_CHBW_MOD_PRICH,
		bw == RTW89_CHANNEL_WIDTH_20 ? 0x0 : primary);
	rtwx_phy_write32_mask(sc, R_P0_RFMODE_ORI_RX, B_P0_RFMODE_ORI_RX_ALL,
		0x333);
	rtwx_phy_write32_mask(sc, R_P1_RFMODE_ORI_RX, B_P1_RFMODE_ORI_RX_ALL,
		0x333);
	if (bw == RTW89_CHANNEL_WIDTH_40) {
		rtwx_phy_write32_mask(sc, R_RXSC, B_RXSC_EN,
			primary == RTW89_SC_20_UPPER ? 1 : 0);
	}

	for (int path = 0; path < 2; path++) {
		rtwx_phy_write32_mask(sc, adc_sel[path], 0x6000, 0x0);
		rtwx_phy_write32_mask(sc, wbadc_sel[path], 0x30, 0x2);
	}

	if (rx_path_0 == 0x1) {
		rtwx_phy_write32_mask(sc, R_P1_RFMODE_ORI_RX, B_P1_RFMODE_ORI_RX_ALL,
			0x111);
	} else if (rx_path_0 == 0x2) {
		rtwx_phy_write32_mask(sc, R_P0_RFMODE_ORI_RX, B_P0_RFMODE_ORI_RX_ALL,
			0x111);
	}
}


/* rtw8852bx_ctrl_cck_en() */
static void
rtwx_ctrl_cck_en(struct rtwx_softc* sc, bool enable)
{
	rtwx_phy_write32_mask(sc, R_UPD_CLK_ADC, B_ENABLE_CCK, enable ? 1 : 0);
	rtwx_phy_write32_mask(sc, R_RXCCA, B_RXCCA_DIS, enable ? 0 : 1);
}


/*!	rtw8852bx_5m_mask() (rtw8852b_common.c:1022-1074): on 40 MHz, and on
	80 MHz with the primary channel at an edge, the 5 MHz next to the
	primary channel's outer edge is masked; off otherwise.
*/
static void
rtwx_5m_mask(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	uint8_t primary = chan->pri_ch_idx;
	bool enable = false;
	bool low = false;

	if (chan->band_width == RTW89_CHANNEL_WIDTH_40) {
		enable = true;
		low = primary == RTW89_SC_20_LOWER;
	} else if (chan->band_width == RTW89_CHANNEL_WIDTH_80) {
		enable = primary == RTW89_SC_20_UPMOST
			|| primary == RTW89_SC_20_LOWEST;
		low = primary == RTW89_SC_20_LOWEST;
	}

	if (!enable) {
		rtwx_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_EN, 0x0);
		rtwx_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_EN, 0x0);
		rtwx_phy_write32_mask(sc, R_ASSIGN_SBD_OPT_V1, B_ASSIGN_SBD_OPT_EN_V1,
			0x0);
		return;
	}

	rtwx_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_TH, 0x4);
	rtwx_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_EN, 0x1);
	rtwx_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_SB2,
		low ? 0x0 : 0x1);
	rtwx_phy_write32_mask(sc, R_PATH0_5MDET_V1, B_PATH0_5MDET_SB0,
		low ? 0x1 : 0x0);
	rtwx_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_TH, 0x4);
	rtwx_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_EN, 0x1);
	rtwx_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_SB2,
		low ? 0x0 : 0x1);
	rtwx_phy_write32_mask(sc, R_PATH1_5MDET_V1, B_PATH1_5MDET_SB0,
		low ? 0x1 : 0x0);
	rtwx_phy_write32_mask(sc, R_ASSIGN_SBD_OPT_V1, B_ASSIGN_SBD_OPT_EN_V1,
		0x1);
}


/*!	rtw89_encode_chan_idx() (phy.c:8573-8619) for 2 and 5 GHz: base index
	and offset of the channel (rtw89_ch_base_table, phy.c:8569).
*/
static uint8_t
rtwx_encode_chan_idx(uint8_t central, uint8_t band)
{
	static const uint8_t kBase[16] = {
		1, 0xff, 36, 100, 132, 149, 0xff, 1, 33, 65, 97, 129, 161, 193, 225,
		0xff
	};

	if (band == RTW89_BAND_2G)
		return FIELD_PREP(GENMASK(7, 4), 0) | FIELD_PREP(GENMASK(3, 0), central);

	int idx;
	for (idx = 5; idx >= 2; idx--) {
		if (central >= kBase[idx])
			break;
	}
	if (idx < 2)
		return 0;
	return FIELD_PREP(GENMASK(7, 4), idx)
		| FIELD_PREP(GENMASK(3, 0), (central - kBase[idx]) >> 1);
}


/* __rtw8852bx_bb_reset_all() for PHY 0 */
static void
rtwx_bb_reset_all(struct rtwx_softc* sc)
{
	rtwx_phy_write32_mask(sc, R_S0_HW_SI_DIS, B_S0_HW_SI_DIS_W_R_TRIG, 0x7);
	rtwx_phy_write32_mask(sc, R_S1_HW_SI_DIS, B_S1_HW_SI_DIS_W_R_TRIG, 0x7);
	rtwx_delay(1);
	rtwx_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 1);
	rtwx_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 0);
	rtwx_phy_write32_mask(sc, R_S0_HW_SI_DIS, B_S0_HW_SI_DIS_W_R_TRIG, 0x0);
	rtwx_phy_write32_mask(sc, R_S1_HW_SI_DIS, B_S1_HW_SI_DIS_W_R_TRIG, 0x0);
	rtwx_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 1);
}


/*!	__rtw8852bx_set_channel_bb() (rtw8852b_common.c:1167-1203) for the
	8852B; the POP setting is for monitor mode only.
*/
static void
rtwx_set_channel_bb(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	bool cck = chan->channel <= 14;

	if (cck)
		rtwx_ctrl_sco_cck(sc, chan->primary_channel);

	rtwx_ctrl_ch(sc, chan);
	rtwx_ctrl_bw(sc, chan->pri_ch_idx, chan->band_width);
	rtwx_ctrl_cck_en(sc, cck);
	if (chan->band_type == RTW89_BAND_5G) {
		rtwx_phy_write32_mask(sc, R_PATH0_BT_SHARE_V1, B_PATH0_BT_SHARE_V1,
			0x0);
		rtwx_phy_write32_mask(sc, R_PATH0_BTG_PATH_V1, B_PATH0_BTG_PATH_V1,
			0x0);
		rtwx_phy_write32_mask(sc, R_PATH1_BT_SHARE_V1, B_PATH1_BT_SHARE_V1,
			0x0);
		rtwx_phy_write32_mask(sc, R_PATH1_BTG_PATH_V1, B_PATH1_BTG_PATH_V1,
			0x0);
		rtwx_phy_write32_mask(sc, R_CHBW_MOD_V1, B_BT_SHARE, 0x0);
		rtwx_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_BT_SEG0, 0x0);
		rtwx_phy_write32_mask(sc, R_BT_DYN_DC_EST_EN_V1,
			B_BT_DYN_DC_EST_EN_MSK, 0x0);
		rtwx_phy_write32_mask(sc, R_GNT_BT_WGT_EN, B_GNT_BT_WGT_EN, 0x0);
	}
	rtwx_phy_write32_mask(sc, R_MAC_PIN_SEL, B_CH_IDX_SEG0,
		rtwx_encode_chan_idx(chan->primary_channel, chan->band_type));
	rtwx_5m_mask(sc, chan);
	rtwx_bb_reset_all(sc);
}


//	#pragma mark - RF (rtw8852b_rfk.c:3947-4170)


/*!	_bw_setting() (rtw8852b_rfk.c:3947-3987): the bandwidth field of RF
	register 0x18 of the analog (\a dav) or digital die.
*/
static void
rtwx_rf_bw_setting(struct rtwx_softc* sc, uint8_t path, uint8_t bw, bool dav)
{
	uint32_t addr = dav ? RR_CFGCH : RR_CFGCH_V1;
	uint32_t value = rtwx_rf_read(sc, path, addr, RFREG_MASK);
	if (value == INV_RF_DATA)
		return;

	value &= ~RR_CFGCH_BW;
	value |= FIELD_PREP(RR_CFGCH_BW, bw == RTW89_CHANNEL_WIDTH_80
		? CFGCH_BW_80M : bw == RTW89_CHANNEL_WIDTH_40 ? CFGCH_BW_40M
			: CFGCH_BW_20M);
	value &= ~(RR_CFGCH_POW_LCK | RR_CFGCH_TRX_AH | RR_CFGCH_BCN
		| RR_CFGCH_BW2) & RFREG_MASK;
	value |= RR_CFGCH_BW2;
	rtwx_rf_write(sc, path, addr, RFREG_MASK, value);
}


/*!	_set_s0_arfc18(): writes RF 0x18 of path A with the LDO selected and
	waits up to 1 ms for the synthesizer. Returns true on a timeout.
*/
static bool
rtwx_set_s0_arfc18(struct rtwx_softc* sc, uint32_t value)
{
	uint32_t backup = rtwx_rf_read(sc, RF_PATH_A, RR_LDO, RFREG_MASK);
	rtwx_rf_write(sc, RF_PATH_A, RR_LDO, RR_LDO_SEL, 0x1);
	rtwx_rf_write(sc, RF_PATH_A, RR_CFGCH, RFREG_MASK, value);

	bool timeout = true;
	for (bigtime_t waited = 0; waited <= 1000; waited++) {
		if (rtwx_rf_read(sc, RF_PATH_A, RR_LPF, RR_LPF_BUSY) == 0) {
			timeout = false;
			break;
		}
		rtwx_delay(1);
	}

	rtwx_rf_write(sc, RF_PATH_A, RR_LDO, RFREG_MASK, backup);
	return timeout;
}


/*!	_lck_check(): if the synthesizer is not locked, an MMD reset, then
	RF 0x18 again, then the synthesizer off and on. Returns which of the
	three steps were needed, as bits 0-2.
*/
static uint32_t
rtwx_lck_check(struct rtwx_softc* sc)
{
	uint32_t steps = 0;
	uint32_t tmp;

	if (rtwx_rf_read(sc, RF_PATH_A, RR_SYNFB, RR_SYNFB_LK) == 0) {
		steps |= BIT(0);
		rtwx_rf_write(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_EN, 0x1);
		rtwx_rf_write(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_SYN, 0x0);
		rtwx_rf_write(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_SYN, 0x1);
		rtwx_rf_write(sc, RF_PATH_A, RR_MMD, RR_MMD_RST_EN, 0x0);
	}

	rtwx_delay(10);

	if (rtwx_rf_read(sc, RF_PATH_A, RR_SYNFB, RR_SYNFB_LK) == 0) {
		steps |= BIT(1);
		rtwx_rf_write(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL, 0x1);
		tmp = rtwx_rf_read(sc, RF_PATH_A, RR_CFGCH, RFREG_MASK);
		rtwx_set_s0_arfc18(sc, tmp);
		rtwx_rf_write(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL, 0x0);
	}

	if (rtwx_rf_read(sc, RF_PATH_A, RR_SYNFB, RR_SYNFB_LK) == 0) {
		steps |= BIT(2);
		tmp = rtwx_rf_read(sc, RF_PATH_A, RR_POW, RFREG_MASK);
		rtwx_rf_write(sc, RF_PATH_A, RR_POW, RFREG_MASK, tmp);
		tmp = rtwx_rf_read(sc, RF_PATH_A, RR_SX, RFREG_MASK);
		rtwx_rf_write(sc, RF_PATH_A, RR_SX, RFREG_MASK, tmp);

		rtwx_rf_write(sc, RF_PATH_A, RR_SYNLUT, RR_SYNLUT_MOD, 0x1);
		rtwx_rf_write(sc, RF_PATH_A, RR_POW, RR_POW_SYN, 0x0);
		rtwx_rf_write(sc, RF_PATH_A, RR_POW, RR_POW_SYN, 0x3);
		rtwx_rf_write(sc, RF_PATH_A, RR_SYNLUT, RR_SYNLUT_MOD, 0x0);

		rtwx_rf_write(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL, 0x1);
		tmp = rtwx_rf_read(sc, RF_PATH_A, RR_CFGCH, RFREG_MASK);
		rtwx_set_s0_arfc18(sc, tmp);
		rtwx_rf_write(sc, RF_PATH_A, RR_LCK_TRG, RR_LCK_TRGSEL, 0x0);
	}
	return steps;
}


/*!	_ch_setting(): channel and band of RF 0x18 of the analog (\a dav) or
	digital die; path A of the analog die goes through _set_ch() with the
	lock check. \a _lck reports that (bit 3: timeout, bits 0-2: steps).
*/
static void
rtwx_rf_ch_setting(struct rtwx_softc* sc, uint8_t path, uint8_t central,
	bool dav, uint32_t* _lck)
{
	uint32_t addr = dav ? RR_CFGCH : RR_CFGCH_V1;
	uint32_t value = rtwx_rf_read(sc, path, addr, RFREG_MASK);

	value &= ~(RR_CFGCH_BAND1 | RR_CFGCH_POW_LCK | RR_CFGCH_TRX_AH
		| RR_CFGCH_BCN | RR_CFGCH_BAND0 | RR_CFGCH_CH);
	value |= FIELD_PREP(RR_CFGCH_CH, central);
	if (central > 14) {
		value |= FIELD_PREP(RR_CFGCH_BAND1, CFGCH_BAND1_5G)
			| FIELD_PREP(RR_CFGCH_BAND0, CFGCH_BAND0_5G);
	}
	value &= ~(RR_CFGCH_POW_LCK | RR_CFGCH_TRX_AH | RR_CFGCH_BCN
		| RR_CFGCH_BW2) & RFREG_MASK;
	value |= RR_CFGCH_BW2;

	if (path == RF_PATH_A && dav) {
		// _set_ch()
		bool timeout = rtwx_set_s0_arfc18(sc, value);
		*_lck = timeout ? BIT(3) : rtwx_lck_check(sc);
	} else
		rtwx_rf_write(sc, path, addr, RFREG_MASK, value);

	rtwx_rf_write(sc, path, RR_LCKST, RR_LCKST_BIN, 0);
	rtwx_rf_write(sc, path, RR_LCKST, RR_LCKST_BIN, 1);
}


/*!	rtw8852b_set_channel_rf() (rtw8852b_rfk.c:4111-4170): _ctrl_ch(),
	_ctrl_bw() and _rxbb_bw() (the RX baseband filter of the bandwidth)
	for both paths.
*/
static uint32_t
rtwx_set_channel_rf(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	uint32_t lck = 0;

	rtwx_rf_ch_setting(sc, RF_PATH_A, chan->channel, true, &lck);
	rtwx_rf_ch_setting(sc, RF_PATH_B, chan->channel, true, &lck);
	rtwx_rf_ch_setting(sc, RF_PATH_A, chan->channel, false, &lck);
	rtwx_rf_ch_setting(sc, RF_PATH_B, chan->channel, false, &lck);

	rtwx_rf_bw_setting(sc, RF_PATH_A, chan->band_width, true);
	rtwx_rf_bw_setting(sc, RF_PATH_B, chan->band_width, true);
	rtwx_rf_bw_setting(sc, RF_PATH_A, chan->band_width, false);
	rtwx_rf_bw_setting(sc, RF_PATH_B, chan->band_width, false);

	uint8_t rxbb = chan->band_width == RTW89_CHANNEL_WIDTH_80 ? 0xb
		: chan->band_width == RTW89_CHANNEL_WIDTH_40 ? 0x13 : 0x1b;
	for (uint8_t path = 0; path < 2; path++) {
		rtwx_rf_write(sc, path, RR_LUTWE2, RR_LUTWE2_RTXBW, 0x1);
		rtwx_rf_write(sc, path, RR_LUTWA, RR_LUTWA_M2, 0x12);
		rtwx_rf_write(sc, path, RR_LUTWD0, RR_LUTWD0_LB, rxbb);
		rtwx_rf_write(sc, path, RR_LUTWE2, RR_LUTWE2_RTXBW, 0x0);
	}
	return lck;
}


//	#pragma mark - channel switch (rtw8852b.c:590-695, core.c:568-598)


/* rtw8852b_bb_reset_en() */
static void
rtwx_bb_reset_en(struct rtwx_softc* sc, uint8_t band, bool enable)
{
	if (enable) {
		rtwx_phy_write32_mask(sc, R_S0_HW_SI_DIS, B_S0_HW_SI_DIS_W_R_TRIG,
			0x0);
		rtwx_phy_write32_mask(sc, R_S1_HW_SI_DIS, B_S1_HW_SI_DIS_W_R_TRIG,
			0x0);
		rtwx_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 1);
		if (band == RTW89_BAND_2G)
			rtwx_phy_write32_mask(sc, R_RXCCA, B_RXCCA_DIS, 0x0);
		rtwx_phy_write32_mask(sc, R_PD_CTRL, B_PD_HIT_DIS, 0x0);
	} else {
		rtwx_phy_write32_mask(sc, R_RXCCA, B_RXCCA_DIS, 0x1);
		rtwx_phy_write32_mask(sc, R_PD_CTRL, B_PD_HIT_DIS, 0x1);
		rtwx_phy_write32_mask(sc, R_S0_HW_SI_DIS, B_S0_HW_SI_DIS_W_R_TRIG,
			0x7);
		rtwx_phy_write32_mask(sc, R_S1_HW_SI_DIS, B_S1_HW_SI_DIS_W_R_TRIG,
			0x7);
		rtwx_delay(1);
		rtwx_phy_write32_mask(sc, R_RSTB_ASYNC, B_RSTB_ASYNC_ALL, 0);
	}
}


/*!	rtw8852b_tssi_cont_en() on both paths (no DBCC): off holds the TX
	power reset and TSSI tracking.
*/
static void
rtwx_tssi_cont_en(struct rtwx_softc* sc, bool enable)
{
	static const uint32_t tssi_trk[2] = { R_P0_TSSI_TRK, R_P1_TSSI_TRK };
	static const uint32_t ctrl_bbrst[2] = { R_P0_TXPW_RSTB, R_P1_TXPW_RSTB };

	for (int path = 0; path < 2; path++) {
		rtwx_phy_write32_mask(sc, ctrl_bbrst[path], B_P0_TXPW_RSTB_MANON,
			enable ? 0x0 : 0x1);
		rtwx_phy_write32_mask(sc, tssi_trk[path], B_P0_TSSI_TRK_EN,
			enable ? 0x0 : 0x1);
	}
}


/* rtw8852b_adc_en() */
static void
rtwx_adc_en(struct rtwx_softc* sc, bool enable)
{
	rtwx_phy_write32_mask(sc, R_ADC_FIFO, B_ADC_FIFO_RST, enable ? 0x0 : 0xf);
}


/* rtw89_mac_cfg_ppdu_status_ax(rtwdev, 0, false) (mac.c:6290-6311) */
static void
rtwx_ppdu_status_off(struct rtwx_softc* sc)
{
	rtwx_write32_clr(sc, R_AX_PPDU_STAT, B_AX_PPDU_STAT_RPT_EN);
}


/*!	__rtw89_set_channel() (core.c:568-598) for PHY 0 and a 20, 40 or 80 MHz
	channel:
	rtw8852b_set_channel_help() (enter: scheduler TX stopped, PPDU status
	off, TSSI held, ADC off, BB held in reset), the MAC, BB and RF settings
	of rtw8852b_set_channel(), the TX power (rtw8852bx_set_txpwr()), and
	the help again (exit). The band change notifications (coexistence and
	the TSSI scan of rtw8852b_rfk_band_changed()) are not done: no BT, no
	TSSI yet. Fills \a _lck (see rtwx_rf_ch_setting()).
*/
status_t
rtwx_set_channel(struct rtwx_softc* sc, const struct rtwx_chan* chan,
	uint32_t* _lck)
{
	if (chan->band_width != RTW89_CHANNEL_WIDTH_20
		&& chan->band_width != RTW89_CHANNEL_WIDTH_40
		&& chan->band_width != RTW89_CHANNEL_WIDTH_80)
		return B_NOT_SUPPORTED;

	uint16_t txEnable;
	status_t status = rtwx_mac_stop_sch_tx(sc, &txEnable);
	if (status != B_OK)
		return status;
	rtwx_ppdu_status_off(sc);
	rtwx_tssi_cont_en(sc, false);
	rtwx_adc_en(sc, false);
	rtwx_delay(40);
	rtwx_bb_reset_en(sc, chan->band_type, false);

	rtwx_set_channel_mac(sc, chan);
	rtwx_set_channel_bb(sc, chan);
	*_lck = rtwx_set_channel_rf(sc, chan);
	sc->sc_chan = *chan;

	status_t txpwrStatus = rtwx_set_txpwr(sc, chan);

	status = rtwx_mac_cfg_ppdu_status(sc);
	rtwx_adc_en(sc, true);
	rtwx_tssi_cont_en(sc, true);
	rtwx_bb_reset_en(sc, chan->band_type, true);
	status_t resumeStatus = rtwx_mac_resume_sch_tx(sc, txEnable);

	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	if (status == B_OK)
		status = resumeStatus;
	if (status == B_OK)
		status = txpwrStatus;
	return status;
}


//	#pragma mark - dynamic mechanism init (rtw8852b_common.c, phy.c:8235)


/*!	__rtw8852bx_bb_sethw() (rtw8852b_common.c:1099-1113): sounding without
	NDP off, the MAC ID TX power limit table cleared, and the RPL and RSSI
	bases the gain offset adds to, read after the BB table.
*/
void
rtwx_bb_sethw(struct rtwx_softc* sc)
{
	rtwx_phy_write32_clr(sc, R_P0_EN_SOUND_WO_NDP, B_P0_EN_SOUND_WO_NDP);
	rtwx_phy_write32_clr(sc, R_P1_EN_SOUND_WO_NDP, B_P1_EN_SOUND_WO_NDP);

	// rtw8852bx_bb_macid_ctrl_init()
	for (uint32_t addr = R_AX_PWR_MACID_LMT_TABLE0;
			addr <= R_AX_PWR_MACID_LMT_TABLE127; addr += 4)
		rtwx_write32(sc, addr, 0);

	// the 8-bit fields go into s8 members, as in rtw89
	sc->sc_efuse_gain.offset_base = (int8_t)rtwx_phy_read32_mask(sc,
		R_P0_RPL1, B_P0_RPL1_BIAS_MASK);
	sc->sc_efuse_gain.rssi_base = (int8_t)rtwx_phy_read32_mask(sc,
		R_P1_RPL1, B_P0_RPL1_BIAS_MASK);
	RTWX_LOG("chan: bb sethw: RPL bias base %d, RSSI base %d",
		sc->sc_efuse_gain.offset_base, sc->sc_efuse_gain.rssi_base);
}


/* __rtw8852bx_ctrl_btg_bt_rx() (rtw8852b_common.c:1608-1651) */
static void
rtwx_ctrl_btg_bt_rx(struct rtwx_softc* sc, bool enable)
{
	rtwx_phy_write32_mask(sc, R_PATH0_BT_SHARE_V1, B_PATH0_BT_SHARE_V1,
		enable ? 0x1 : 0x0);
	rtwx_phy_write32_mask(sc, R_PATH0_BTG_PATH_V1, B_PATH0_BTG_PATH_V1, 0x0);
	rtwx_phy_write32_mask(sc, R_PATH1_G_LNA6_OP1DB_V1, B_PATH1_G_LNA6_OP1DB_V1,
		enable ? 0x20 : 0x1a);
	rtwx_phy_write32_mask(sc, R_PATH1_G_TIA0_LNA6_OP1DB_V1,
		B_PATH1_G_TIA0_LNA6_OP1DB_V1, enable ? 0x30 : 0x2a);
	rtwx_phy_write32_mask(sc, R_PATH1_BT_SHARE_V1, B_PATH1_BT_SHARE_V1,
		enable ? 0x1 : 0x0);
	rtwx_phy_write32_mask(sc, R_PATH1_BTG_PATH_V1, B_PATH1_BTG_PATH_V1,
		enable ? 0x1 : 0x0);
	rtwx_phy_write32_mask(sc, R_PMAC_GNT, B_PMAC_GNT_P1, enable ? 0x0 : 0xc);
	rtwx_phy_write32_mask(sc, R_CHBW_MOD_V1, B_BT_SHARE, enable ? 0x1 : 0x0);
	rtwx_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_BT_SEG0,
		enable ? 0x2 : 0x0);
	rtwx_phy_write32_mask(sc, R_BT_DYN_DC_EST_EN_V1, B_BT_DYN_DC_EST_EN_MSK,
		0x1);
	rtwx_phy_write32_mask(sc, R_GNT_BT_WGT_EN, B_GNT_BT_WGT_EN,
		enable ? 0x1 : 0x0);
}


/*!	__rtw8852bx_bb_cfg_txrx_path() (rtw8852b_common.c:1741-1767) with
	rtw8852bx_bb_ctrl_rx_path() and rtw8852bx_bb_ctrl_rf_mode_rx_path(),
	for RX on both paths (the firmware reports two RX antennas), on the
	current channel.
*/
void
rtwx_bb_cfg_txrx_path(struct rtwx_softc* sc)
{
	const struct rtwx_chan* chan = &sc->sc_chan;
	uint8_t rx_path = sc->sc_antenna_rx != 0 ? sc->sc_antenna_rx : RF_AB;
	uint8_t rx_nss = rx_path != RF_AB ? 1 : sc->sc_rx_nss;
	uint32_t seg = rx_path == RF_A ? 1 : rx_path == RF_B ? 2 : 3;

	// rtw8852bx_bb_ctrl_rx_path()
	rtwx_phy_write32_mask(sc, R_CHBW_MOD_V1, B_ANT_RX_SEG0, seg);
	rtwx_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG0, seg);
	rtwx_phy_write32_mask(sc, R_FC0_BW_V1, B_ANT_RX_1RCCA_SEG1, seg);
	rtwx_phy_write32_mask(sc, R_RXHT_MCS_LIMIT, B_RXHT_MCS_LIMIT,
		rx_path == RF_AB ? 1 : 0);
	rtwx_phy_write32_mask(sc, R_RXVHT_MCS_LIMIT, B_RXVHT_MCS_LIMIT,
		rx_path == RF_AB ? 1 : 0);
	rtwx_phy_write32_mask(sc, R_RXHE, B_RXHE_USER_MAX, 4);
	rtwx_phy_write32_mask(sc, R_RXHE, B_RXHE_MAX_NSS,
		rx_path == RF_AB ? 1 : 0);
	rtwx_phy_write32_mask(sc, R_RXHE, B_RXHETB_MAX_NSS,
		rx_path == RF_AB ? 1 : 0);

	rtwx_set_gain_offset(sc, chan->subband_type);

	rtwx_ctrl_btg_bt_rx(sc, chan->band_type == RTW89_BAND_2G
		&& (rx_path == RF_B || rx_path == RF_AB));

	if (rx_path == RF_A) {
		rtwx_phy_write32_mask(sc, R_P0_TXPW_RSTB,
			B_P0_TXPW_RSTB_MANON | B_P0_TXPW_RSTB_TSSI, 1);
		rtwx_phy_write32_mask(sc, R_P0_TXPW_RSTB,
			B_P0_TXPW_RSTB_MANON | B_P0_TXPW_RSTB_TSSI, 3);
	} else {
		rtwx_phy_write32_mask(sc, R_P1_TXPW_RSTB,
			B_P1_TXPW_RSTB_MANON | B_P1_TXPW_RSTB_TSSI, 1);
		rtwx_phy_write32_mask(sc, R_P1_TXPW_RSTB,
			B_P1_TXPW_RSTB_MANON | B_P1_TXPW_RSTB_TSSI, 3);
	}

	// rtw8852bx_bb_ctrl_rf_mode_rx_path()
	uint32_t p0 = rx_path & RF_A ? 0x1233312 : 0x1111111;
	uint32_t p1 = rx_path & RF_B ? 0x1233312 : 0x1111111;
	rtwx_phy_write32_mask(sc, R_P0_RFMODE, B_P0_RFMODE_ORI_TXRX_FTM_TX, p0);
	rtwx_phy_write32_mask(sc, R_P0_RFMODE_FTM_RX, B_P0_RFMODE_FTM_RX,
		rx_path & RF_A ? 0x333 : 0x111);
	rtwx_phy_write32_mask(sc, R_P1_RFMODE, B_P1_RFMODE_ORI_TXRX_FTM_TX, p1);
	rtwx_phy_write32_mask(sc, R_P1_RFMODE_FTM_RX, B_P1_RFMODE_FTM_RX,
		rx_path & RF_B ? 0x333 : 0x111);

	rtwx_phy_write32_mask(sc, R_RXHT_MCS_LIMIT, B_RXHT_MCS_LIMIT,
		rx_nss == 1 ? 0 : 1);
	rtwx_phy_write32_mask(sc, R_RXVHT_MCS_LIMIT, B_RXVHT_MCS_LIMIT,
		rx_nss == 1 ? 0 : 1);
	rtwx_phy_write32_mask(sc, R_RXHE, B_RXHE_MAX_NSS, rx_nss == 1 ? 0 : 1);
	rtwx_phy_write32_mask(sc, R_RXHE, B_RXHETB_MAX_NSS, rx_nss == 1 ? 0 : 1);

	rtwx_phy_write32_mask(sc, R_MAC_SEL, B_MAC_SEL_MOD, 0x0);

	RTWX_LOG("chan: txrx path: RX %s, %u streams; CHBW_MOD 0x%08x",
		rx_path == RF_AB ? "A+B" : rx_path == RF_A ? "A" : "B", rx_nss,
		rtwx_phy_read32(sc, R_CHBW_MOD_V1));
}


/*!	__rtw8852bx_power_trim() (rtw8852b_common.c:335-407): the thermal and
	PA bias trims from the efuse, if programmed.
*/
void
rtwx_power_trim(struct rtwx_softc* sc)
{
	const struct rtwx_power_trim* trim = &sc->sc_pwr_trim;

	if (trim->pg_thermal_trim) {
		for (uint8_t path = 0; path < 2; path++) {
			uint8_t raw = trim->thermal_trim[path];
			uint8_t value = ((raw & 0x1) << 3) | ((raw & 0x1f) >> 1);
			rtwx_rf_write(sc, path, RR_TM2, RR_TM2_OFF, value);
		}
	}
	if (trim->pg_pa_bias_trim) {
		for (uint8_t path = 0; path < 2; path++) {
			rtwx_rf_write(sc, path, RR_BIASA, RR_BIASA_TXG,
				FIELD_GET(GENMASK(3, 0), trim->pa_bias_trim[path]));
			rtwx_rf_write(sc, path, RR_BIASA, RR_BIASA_TXA,
				FIELD_GET(GENMASK(7, 4), trim->pa_bias_trim[path]));
		}
	}
	RTWX_LOG("chan: power trim: thermal %s (0x%02x 0x%02x), PA bias %s "
		"(0x%02x 0x%02x)", trim->pg_thermal_trim ? "applied" : "not programmed",
		trim->thermal_trim[0], trim->thermal_trim[1],
		trim->pg_pa_bias_trim ? "applied" : "not programmed",
		trim->pa_bias_trim[0], trim->pa_bias_trim[1]);
}
