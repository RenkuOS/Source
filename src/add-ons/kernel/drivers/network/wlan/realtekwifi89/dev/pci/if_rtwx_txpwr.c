/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * TX power of the RTL8852B from the firmware elements: power by rate,
 * rate offsets, limits and RU limits for the world-wide regulation
 * (RTW89_WW), TX shape, and the reference the BB adds to. Ported from
 * Linux v7.3.9 (commit d88db0afbbce) drivers/net/wireless/realtek/rtw89:
 * phy.c, phy.h, fw.c, fw.h, core.h, mac.c and rtw8852b_common.c. Those
 * files are licensed GPL-2.0 OR BSD-3-Clause; they are used here under
 * BSD-3-Clause. The comments give the file and line each function comes
 * from. Without SAR, antenna gain (ACPI) or 6 GHz power constraints, as
 * rtw89 is without them. 20, 40 and 80 MHz channels are filled.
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


/* Element IDs of the TX power tables (fw.h:4380-4400) */
#define ELM_TXPWR_BYRATE			9
#define ELM_TXPWR_LMT_2GHZ			10
#define ELM_TXPWR_LMT_5GHZ			11
#define ELM_TXPWR_LMT_RU_2GHZ		13
#define ELM_TXPWR_LMT_RU_5GHZ		14
#define ELM_TX_SHAPE_LMT			16

/* Rate sections, sizes and regulations (core.h:677-800) */
#define RTW89_RS_CCK				0
#define RTW89_RS_OFDM				1
#define RTW89_RS_MCS				2
#define RTW89_RS_HEDCM				3
#define RTW89_RS_OFFSET				4
#define RTW89_RS_LMT_NUM			3
#define RTW89_RS_TX_SHAPE_NUM		2
#define RTW89_RATE_MCS_NUM_AX		12
#define RTW89_RATE_OFFSET_NUM_AX	5
#define RTW89_BF_NUM				2
#define RTW89_NTX_NUM				2
#define RTW89_REGD_NUM				16
#define RTW89_WW					0
#define RTW89_2G_CH_NUM				14
#define RTW89_5G_CH_NUM				53
#define RTW89_2G_BW_NUM				2
#define RTW89_5G_BW_NUM				4
#define RTW89_RU26					0
#define RTW89_RU52					1
#define RTW89_RU106					2
#define RTW89_RU_NUM				3
#define RTW89_REG_6GHZ_POWER_NUM	3

/*
 * The chip's TX power units (rtw8852b.c:1004-1006): txpwr_factor_rf 2,
 * txpwr_factor_mac 1; rtw89_phy_txpwr_rf_to_mac() shifts by the
 * difference. Without SAR the limit is RTW89_SAR_TXPWR_MAC_MAX (sar.h:10),
 * without a 6 GHz constraint rtw89_phy_txpwr_dbm_to_mac(S8_MAX), clamped
 * to 63 (phy.h:1118-1123).
 */
#define TXPWR_RF_TO_MAC_SHIFT		1
#define RTW89_SAR_TXPWR_MAC_MAX		63
#define TXPWR_NO_CONSTRAINT			63

/* struct rtw89_txpwr_limit_ax and _ru_ax (phy.h:504-543) */
#define RTW89_TXPWR_LMT_PAGE_SIZE_AX	40
#define RTW89_TXPWR_LMT_RU_PAGE_SIZE_AX	24
#define LMT_CCK_20M					0
#define LMT_CCK_40M					2
#define LMT_OFDM					4
#define LMT_MCS_20M					6		// [8][2]
#define LMT_MCS_40M					22		// [4][2]
#define LMT_MCS_80M					30		// [2][2]
#define LMT_MCS_40M_0P5				36
#define LMT_RU26					0		// [8]
#define LMT_RU52					8
#define LMT_RU106					16


/*!	rtw89_txpwr_entcpy() with __fw_txpwr_entry_acceptable() (core.h:5364,
	fw.c:12083-12099): copies entry \a index of \a conf into \a entry of
	\a size bytes, zero filled; an entry larger than the layout known is
	only taken if the rest is zero.
*/
static bool
rtwx_txpwr_entry(const struct rtwx_txpwr_conf* conf, uint32_t index,
	uint8_t* entry, uint8_t size)
{
	const uint8_t* cursor = conf->data + index * conf->ent_sz;

	memset(entry, 0, size);
	memcpy(entry, cursor, min_c(size, conf->ent_sz));
	for (uint8_t i = size; i < conf->ent_sz; i++) {
		if (cursor[i] != 0)
			return false;
	}
	return true;
}


//	#pragma mark - by rate (fw.c:12102-12172, phy.c:2405-2507)


/* struct rtw89_fw_txpwr_byrate_entry (fw.h:5832-5841) */
#define BYR_BAND					0
#define BYR_NSS						1
#define BYR_RS						2
#define BYR_SHF						3
#define BYR_LEN						4
#define BYR_DATA					5		// le32
#define BYR_BW						9
#define BYR_OFDMA					10
#define BYR_ENTRY_SIZE				11


/*!	rtw89_phy_raw_byr_seek() (phy.c:2422-2444) on the 20 MHz table of a
	band; NULL for an unknown rate section.
*/
static int8_t*
rtwx_byr_seek(struct rtwx_txpwr_byrate* byr, uint8_t rs, uint8_t ofdma,
	uint8_t nss, uint8_t idx)
{
	switch (rs) {
		case RTW89_RS_CCK:
			return &byr->cck[idx];
		case RTW89_RS_OFDM:
			return &byr->ofdm[idx];
		case RTW89_RS_MCS:
			return &byr->mcs[ofdma][nss][idx];
		case RTW89_RS_HEDCM:
			return &byr->hedcm[ofdma][nss][idx];
		case RTW89_RS_OFFSET:
			return &byr->offset[idx];
		default:
			return NULL;
	}
}


/*!	rtw89_fw_load_txpwr_byrate() with fw_txpwr_byrate_entry_valid()
	(fw.c:12102-12172): the power by rate element into the tables per band.
	rtw89 keeps one per bandwidth but reads only the first (bw 0,
	rtw89_phy_read_txpwr_byrate() callers); entries for other bandwidths
	are counted, not kept.
*/
static uint32_t
rtwx_load_txpwr_byrate(struct rtwx_softc* sc, uint32_t* _skipped)
{
	const struct rtwx_txpwr_conf* conf = &sc->sc_txpwr[ELM_TXPWR_BYRATE];
	uint8_t e[BYR_ENTRY_SIZE];
	uint32_t loaded = 0;

	memset(sc->sc_byr, 0, sizeof(sc->sc_byr));
	*_skipped = 0;
	for (uint32_t i = 0; conf->data != NULL && i < conf->num_ents; i++) {
		if (!rtwx_txpwr_entry(conf, i, e, sizeof(e)))
			continue;

		uint8_t limit;
		bool valid = e[BYR_BAND] < 2;
		switch (e[BYR_RS]) {
			case RTW89_RS_CCK:
				limit = 4;
				break;
			case RTW89_RS_OFDM:
				limit = 8;
				break;
			case RTW89_RS_MCS:
				limit = 16;
				valid &= e[BYR_NSS] < 4 && e[BYR_OFDMA] < 2;
				break;
			case RTW89_RS_HEDCM:
				limit = 4;
				valid &= e[BYR_NSS] < 2 && e[BYR_OFDMA] < 2;
				break;
			case RTW89_RS_OFFSET:
				limit = 8;
				break;
			default:
				valid = false;
				limit = 0;
				break;
		}
		if (!valid || e[BYR_SHF] + e[BYR_LEN] > limit)
			continue;
		if (e[BYR_BW] != 0) {
			(*_skipped)++;
			continue;
		}

		uint32_t data = e[BYR_DATA] | (e[BYR_DATA + 1] << 8)
			| (e[BYR_DATA + 2] << 16) | ((uint32_t)e[BYR_DATA + 3] << 24);
		for (uint8_t j = 0; j < e[BYR_LEN]; j++, data >>= 8) {
			int8_t* byr = rtwx_byr_seek(&sc->sc_byr[e[BYR_BAND]], e[BYR_RS],
				e[BYR_OFDMA], e[BYR_NSS], e[BYR_SHF] + j);
			*byr = (int8_t)(data & 0xff);
		}
		loaded++;
	}
	sc->sc_byr_loaded = true;
	return loaded;
}


/*!	rtw89_phy_read_txpwr_byrate() (phy.c:2495-2507): CCK always from the
	2 GHz table, in MAC units.
*/
static int8_t
rtwx_read_txpwr_byrate(struct rtwx_softc* sc, uint8_t band, uint8_t rs,
	uint8_t nss, uint8_t idx)
{
	if (rs == RTW89_RS_CCK)
		band = RTW89_BAND_2G;
	return *rtwx_byr_seek(&sc->sc_byr[band], rs, 0, nss, idx)
		>> TXPWR_RF_TO_MAC_SHIFT;
}


/*!	rtw89_phy_set_txpwr_byrate_ax() (phy.c:3069-3118): per stream the CCK,
	OFDM, MCS and HE DCM rates, four per register from R_AX_PWR_BY_RATE.
	Returns the number of registers written.
*/
static uint32_t
rtwx_set_txpwr_byrate(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	static const uint8_t kRs[4] = {
		RTW89_RS_CCK, RTW89_RS_OFDM, RTW89_RS_MCS, RTW89_RS_HEDCM
	};
	static const uint8_t kIdxNum[4] = { 4, 8, RTW89_RATE_MCS_NUM_AX, 4 };
	static const uint8_t kNssNum[4] = { 1, 1, 4, 2 };
	uint32_t addr = R_AX_PWR_BY_RATE;
	int8_t v[4] = {};

	for (uint8_t nss = 0; nss < RTWX_RF_PATH_NUM; nss++) {
		for (int i = 0; i < 4; i++) {
			if (nss >= kNssNum[i])
				continue;
			for (uint8_t idx = 0; idx < kIdxNum[i]; idx++) {
				v[idx % 4] = rtwx_read_txpwr_byrate(sc, chan->band_type,
					kRs[i], nss, idx);
				if ((idx + 1) % 4)
					continue;
				rtwx_write32(sc, addr, FIELD_PREP(GENMASK(7, 0), (uint8_t)v[0])
					| FIELD_PREP(GENMASK(15, 8), (uint8_t)v[1])
					| FIELD_PREP(GENMASK(23, 16), (uint8_t)v[2])
					| FIELD_PREP(GENMASK(31, 24), (uint8_t)v[3]));
				addr += 4;
			}
		}
	}
	return (addr - R_AX_PWR_BY_RATE) / 4;
}


/*!	rtw89_phy_set_txpwr_offset_ax() (phy.c:3120-3152): the HE, VHT, HT,
	OFDM and CCK offsets, four bits each.
*/
static uint32_t
rtwx_set_txpwr_offset(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	int8_t v[RTW89_RATE_OFFSET_NUM_AX];

	for (uint8_t idx = 0; idx < RTW89_RATE_OFFSET_NUM_AX; idx++) {
		v[idx] = rtwx_read_txpwr_byrate(sc, chan->band_type, RTW89_RS_OFFSET,
			0, idx);
	}
	uint32_t value = FIELD_PREP(GENMASK(3, 0), (uint8_t)v[0])
		| FIELD_PREP(GENMASK(7, 4), (uint8_t)v[1])
		| FIELD_PREP(GENMASK(11, 8), (uint8_t)v[2])
		| FIELD_PREP(GENMASK(15, 12), (uint8_t)v[3])
		| FIELD_PREP(GENMASK(19, 16), (uint8_t)v[4]);
	rtwx_write32_mask(sc, R_AX_PWR_RATE_OFST_CTRL, GENMASK(19, 0), value);
	return value;
}


//	#pragma mark - limits (fw.c:12174-12330, phy.c:2526-3067)


/*!	rtw89_channel_to_idx() (phy.c:2526-2543) for 2 and 5 GHz. */
static uint8_t
rtwx_channel_to_idx(uint8_t band, uint8_t channel)
{
	if (band == RTW89_BAND_2G)
		return channel >= 1 && channel <= 14 ? channel - 1 : 0;
	if (channel >= 36 && channel <= 64)
		return (channel - 36) / 2;
	if (channel >= 100 && channel <= 144)
		return (channel - 100) / 2 + 15;
	if (channel >= 149 && channel <= 177)
		return (channel - 149) / 2 + 38;
	return 0;
}


/*!	The value rtw89_fw_load_txpwr_lmt_2ghz() and _5ghz() (fw.c:12174-12245)
	would have stored for the key: the last valid entry with it, or 0.
	Entries are {bw, nt, rs, bf, regd, ch_idx, v} (fw.h:5844-5863).
*/
static int8_t
rtwx_find_txpwr_lmt(struct rtwx_softc* sc, uint8_t band, uint8_t bw,
	uint8_t ntx, uint8_t rs, uint8_t bf, uint8_t regd, uint8_t ch_idx)
{
	const struct rtwx_txpwr_conf* conf = &sc->sc_txpwr[
		band == RTW89_BAND_2G ? ELM_TXPWR_LMT_2GHZ : ELM_TXPWR_LMT_5GHZ];
	uint8_t bwNum = band == RTW89_BAND_2G ? RTW89_2G_BW_NUM : RTW89_5G_BW_NUM;
	uint8_t chNum = band == RTW89_BAND_2G ? RTW89_2G_CH_NUM : RTW89_5G_CH_NUM;
	uint8_t e[7];
	int8_t value = 0;

	for (uint32_t i = 0; conf->data != NULL && i < conf->num_ents; i++) {
		if (!rtwx_txpwr_entry(conf, i, e, sizeof(e)))
			continue;
		if (e[0] >= bwNum || e[1] >= RTW89_NTX_NUM || e[2] >= RTW89_RS_LMT_NUM
			|| e[3] >= RTW89_BF_NUM || e[4] >= RTW89_REGD_NUM
			|| e[5] >= chNum)
			continue;
		if (e[0] == bw && e[1] == ntx && e[2] == rs && e[3] == bf
			&& e[4] == regd && e[5] == ch_idx)
			value = (int8_t)e[6];
	}
	return value;
}


static int8_t
rtwx_min3(int8_t a, int8_t b, int8_t c)
{
	int8_t m = a < b ? a : b;
	return m < c ? m : c;
}


/*!	rtw89_phy_read_txpwr_limit() (phy.c:2570-2645) for 2 and 5 GHz with
	the RTW89_WW regulation (regd and fallback are the same), no antenna
	gain, no SAR, no constraint.
*/
static int8_t
rtwx_read_txpwr_limit(struct rtwx_softc* sc, uint8_t band, uint8_t bw,
	uint8_t ntx, uint8_t rs, uint8_t bf, uint8_t ch)
{
	uint8_t ch_idx = rtwx_channel_to_idx(band, ch);
	int8_t lmt = rtwx_find_txpwr_lmt(sc, band, bw, ntx, rs, bf, RTW89_WW,
		ch_idx);

	lmt >>= TXPWR_RF_TO_MAC_SHIFT;
	return rtwx_min3(lmt, RTW89_SAR_TXPWR_MAC_MAX, TXPWR_NO_CONSTRAINT);
}


/* __fill_txpwr_limit_nonbf_bf() (phy.c:2649-2658) */
static void
rtwx_fill_limit(struct rtwx_softc* sc, int8_t* lmt, uint32_t offset,
	uint8_t band, uint8_t bw, uint8_t ntx, uint8_t rs, uint8_t ch)
{
	for (uint8_t bf = 0; bf < RTW89_BF_NUM; bf++)
		lmt[offset + bf] = rtwx_read_txpwr_limit(sc, band, bw, ntx, rs, bf, ch);
}


/*!	rtw89_phy_set_txpwr_limit_ax() (phy.c:3154-3187) with
	rtw89_phy_fill_txpwr_limit_20m_ax(), _40m_ax() and _80m_ax() (phy.c:
	2660-2752): per TX count a 40-byte page from R_AX_PWR_LMT with the CCK,
	OFDM and per-section MCS limits of the bandwidth, BF and non-BF.
	\a page0 gets the 1 TX page for the log.
*/
static void
rtwx_set_txpwr_limit(struct rtwx_softc* sc, const struct rtwx_chan* chan,
	int8_t page0[RTW89_TXPWR_LMT_PAGE_SIZE_AX])
{
	uint8_t band = chan->band_type;
	uint8_t ch = chan->channel;
	uint8_t pri = chan->primary_channel;
	uint32_t addr = R_AX_PWR_LMT;

	for (uint8_t ntx = 0; ntx < RTWX_RF_PATH_NUM; ntx++) {
		int8_t lmt[RTW89_TXPWR_LMT_PAGE_SIZE_AX];
		memset(lmt, 0, sizeof(lmt));

		switch (chan->band_width) {
			case RTW89_CHANNEL_WIDTH_80:
			{
				rtwx_fill_limit(sc, lmt, LMT_OFDM, band, RTW89_CHANNEL_WIDTH_20,
					ntx, RTW89_RS_OFDM, pri);
				for (int i = 0; i < 4; i++) {
					rtwx_fill_limit(sc, lmt, LMT_MCS_20M + i * 2, band,
						RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch - 6 + i * 4);
				}
				rtwx_fill_limit(sc, lmt, LMT_MCS_40M, band,
					RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch - 4);
				rtwx_fill_limit(sc, lmt, LMT_MCS_40M + 2, band,
					RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch + 4);
				rtwx_fill_limit(sc, lmt, LMT_MCS_80M, band,
					RTW89_CHANNEL_WIDTH_80, ntx, RTW89_RS_MCS, ch);
				for (int bf = 0; bf < RTW89_BF_NUM; bf++) {
					int8_t low = lmt[LMT_MCS_40M + bf];
					int8_t high = lmt[LMT_MCS_40M + 2 + bf];
					lmt[LMT_MCS_40M_0P5 + bf] = low < high ? low : high;
				}
				break;
			}
			case RTW89_CHANNEL_WIDTH_40:
				rtwx_fill_limit(sc, lmt, LMT_CCK_20M, band,
					RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_CCK, ch - 2);
				rtwx_fill_limit(sc, lmt, LMT_CCK_40M, band,
					RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_CCK, ch);
				rtwx_fill_limit(sc, lmt, LMT_OFDM, band, RTW89_CHANNEL_WIDTH_20,
					ntx, RTW89_RS_OFDM, pri);
				rtwx_fill_limit(sc, lmt, LMT_MCS_20M, band,
					RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch - 2);
				rtwx_fill_limit(sc, lmt, LMT_MCS_20M + 2, band,
					RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch + 2);
				rtwx_fill_limit(sc, lmt, LMT_MCS_40M, band,
					RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_MCS, ch);
				break;
			default:
				rtwx_fill_limit(sc, lmt, LMT_CCK_20M, band,
					RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_CCK, ch);
				rtwx_fill_limit(sc, lmt, LMT_CCK_40M, band,
					RTW89_CHANNEL_WIDTH_40, ntx, RTW89_RS_CCK, ch);
				rtwx_fill_limit(sc, lmt, LMT_OFDM, band, RTW89_CHANNEL_WIDTH_20,
					ntx, RTW89_RS_OFDM, ch);
				rtwx_fill_limit(sc, lmt, LMT_MCS_20M, band,
					RTW89_CHANNEL_WIDTH_20, ntx, RTW89_RS_MCS, ch);
				break;
		}
		if (ntx == 0)
			memcpy(page0, lmt, sizeof(lmt));

		for (int j = 0; j < RTW89_TXPWR_LMT_PAGE_SIZE_AX; j += 4, addr += 4) {
			rtwx_write32(sc, addr, FIELD_PREP(GENMASK(7, 0), (uint8_t)lmt[j])
				| FIELD_PREP(GENMASK(15, 8), (uint8_t)lmt[j + 1])
				| FIELD_PREP(GENMASK(23, 16), (uint8_t)lmt[j + 2])
				| FIELD_PREP(GENMASK(31, 24), (uint8_t)lmt[j + 3]));
		}
	}
}


/*!	The value rtw89_fw_load_txpwr_lmt_ru_2ghz() and _5ghz() would have
	stored: entries {ru, nt, regd, ch_idx, v} (fw.h:5878-5893).
*/
static int8_t
rtwx_find_txpwr_lmt_ru(struct rtwx_softc* sc, uint8_t band, uint8_t ru,
	uint8_t ntx, uint8_t regd, uint8_t ch_idx)
{
	const struct rtwx_txpwr_conf* conf = &sc->sc_txpwr[
		band == RTW89_BAND_2G ? ELM_TXPWR_LMT_RU_2GHZ : ELM_TXPWR_LMT_RU_5GHZ];
	uint8_t chNum = band == RTW89_BAND_2G ? RTW89_2G_CH_NUM : RTW89_5G_CH_NUM;
	uint8_t e[5];
	int8_t value = 0;

	for (uint32_t i = 0; conf->data != NULL && i < conf->num_ents; i++) {
		if (!rtwx_txpwr_entry(conf, i, e, sizeof(e)))
			continue;
		if (e[0] >= RTW89_RU_NUM || e[1] >= RTW89_NTX_NUM
			|| e[2] >= RTW89_REGD_NUM || e[3] >= chNum)
			continue;
		if (e[0] == ru && e[1] == ntx && e[2] == regd && e[3] == ch_idx)
			value = (int8_t)e[4];
	}
	return value;
}


/*!	rtw89_phy_set_txpwr_limit_ru_ax() (phy.c:3189-3220) with
	rtw89_phy_read_txpwr_limit_ru() and the 20, 40 and 80 MHz fills
	(phy.c:2847-3030): RU26, RU52 and RU106 of each 20 MHz section, per TX
	count.
*/
static void
rtwx_set_txpwr_limit_ru(struct rtwx_softc* sc, const struct rtwx_chan* chan,
	int8_t page0[RTW89_TXPWR_LMT_RU_PAGE_SIZE_AX])
{
	static const uint8_t kRu[3] = { RTW89_RU26, RTW89_RU52, RTW89_RU106 };
	static const uint8_t kOffset[3] = { LMT_RU26, LMT_RU52, LMT_RU106 };
	uint32_t addr = R_AX_PWR_RU_LMT;
	int sections = chan->band_width == RTW89_CHANNEL_WIDTH_80 ? 4
		: chan->band_width == RTW89_CHANNEL_WIDTH_40 ? 2 : 1;
	// the 20 MHz sections from the lowest: ch, ch -/+ 2, ch - 6 .. + 6
	int first = chan->channel - (sections - 1) * 2;

	for (uint8_t ntx = 0; ntx < RTWX_RF_PATH_NUM; ntx++) {
		int8_t lmt[RTW89_TXPWR_LMT_RU_PAGE_SIZE_AX];
		memset(lmt, 0, sizeof(lmt));

		for (int i = 0; i < 3; i++) {
			for (int section = 0; section < sections; section++) {
				uint8_t ch_idx = rtwx_channel_to_idx(chan->band_type,
					first + section * 4);
				int8_t value = rtwx_find_txpwr_lmt_ru(sc, chan->band_type,
					kRu[i], ntx, RTW89_WW, ch_idx) >> TXPWR_RF_TO_MAC_SHIFT;
				lmt[kOffset[i] + section] = rtwx_min3(value,
					RTW89_SAR_TXPWR_MAC_MAX, TXPWR_NO_CONSTRAINT);
			}
		}
		if (ntx == 0)
			memcpy(page0, lmt, sizeof(lmt));

		for (int j = 0; j < RTW89_TXPWR_LMT_RU_PAGE_SIZE_AX;
				j += 4, addr += 4) {
			rtwx_write32(sc, addr, FIELD_PREP(GENMASK(7, 0), (uint8_t)lmt[j])
				| FIELD_PREP(GENMASK(15, 8), (uint8_t)lmt[j + 1])
				| FIELD_PREP(GENMASK(23, 16), (uint8_t)lmt[j + 2])
				| FIELD_PREP(GENMASK(31, 24), (uint8_t)lmt[j + 3]));
		}
	}
}


//	#pragma mark - TX shape (core.h:8935-8955, rtw8852b_common.c:1269-1333)


/*!	rtw89_get_tx_shape_idx() with the element loaded by
	rtw89_fw_load_tx_shape_lmt() (fw.c:12406-12441): entries {band, rs,
	regd, v, reg6_pwr}; for 2 and 5 GHz the 6 GHz power type is the
	default, 0.
*/
static uint8_t
rtwx_get_tx_shape_idx(struct rtwx_softc* sc, uint8_t band, uint8_t rs)
{
	const struct rtwx_txpwr_conf* conf = &sc->sc_txpwr[ELM_TX_SHAPE_LMT];
	uint8_t e[5];
	uint8_t value = 0;

	for (uint32_t i = 0; conf->data != NULL && i < conf->num_ents; i++) {
		if (!rtwx_txpwr_entry(conf, i, e, sizeof(e)))
			continue;
		if (e[0] >= 3 || e[1] >= RTW89_RS_TX_SHAPE_NUM
			|| e[2] >= RTW89_REGD_NUM || e[4] >= RTW89_REG_6GHZ_POWER_NUM)
			continue;
		if (e[0] == band && e[1] == rs && e[2] == RTW89_WW && e[4] == 0)
			value = e[3];
	}
	return value;
}


/*!	rtw8852bx_set_tx_shape() with rtw8852bx_bb_set_tx_shape_dfir(): the CCK
	TX filter on 2 GHz (flat, sharp, or the channel 14 one) and the OFDM
	shape.
*/
static void
rtwx_set_tx_shape(struct rtwx_softc* sc, const struct rtwx_chan* chan,
	uint8_t* _cck, uint8_t* _ofdm)
{
	static const uint32_t kFlat[8] = {
		0x023D23FF, 0x0029B354, 0x000FC1C8, 0x00FDB053,
		0x00F86F9A, 0x06FAEF92, 0x00FE5FCC, 0x00FFDFF5
	};
	static const uint32_t kSharp[8] = {
		0x023D83FF, 0x002C636A, 0x0013F204, 0x00008090,
		0x00F87FB0, 0x06F99F83, 0x00FDBFBA, 0x00003FF5
	};
	static const uint32_t kSharp14[8] = {
		0x023B13FF, 0x001C42DE, 0x00FDB0AD, 0x00F60F6E,
		0x00FD8F92, 0x0602D011, 0x0001C02C, 0x00FFF00A
	};
	uint8_t cck = rtwx_get_tx_shape_idx(sc, chan->band_type, RTW89_RS_CCK);
	uint8_t ofdm = rtwx_get_tx_shape_idx(sc, chan->band_type, RTW89_RS_OFDM);

	if (chan->band_type == RTW89_BAND_2G && chan->channel <= 14) {
		const uint32_t* param = chan->channel == 14 ? kSharp14
			: cck == 0 ? kFlat : kSharp;
		for (int i = 0; i < 8; i++)
			rtwx_phy_write32_mask(sc, R_TXFIR0 + (i << 2), MASKDWORD, param[i]);
	}
	rtwx_phy_write32_mask(sc, R_DCFO_OPT, B_TXSHAPE_TRIANGULAR_CFG, ofdm);

	*_cck = cck;
	*_ofdm = ofdm;
}


//	#pragma mark - reference (rtw8852b_common.c:1205-1430)


/* rtw8852bx_bb_cal_txpwr_ref() */
static uint32_t
rtwx_bb_cal_txpwr_ref(int16_t ref, uint16_t pwr_ofst_decrease)
{
	const uint16_t tssi_16dbm_cw = 0x12c;
	const uint8_t base_cw_0db = 0x27;

	int16_t pwr_s10_3 = (ref << 1) + (int16_t)(base_cw_0db << 3)
		- pwr_ofst_decrease;
	uint16_t bb_pwr_cw = FIELD_GET(GENMASK(2, 0), (uint16_t)pwr_s10_3);
	int16_t rf_pwr_cw = FIELD_GET(GENMASK(8, 3), (uint16_t)pwr_s10_3);
	rf_pwr_cw = rf_pwr_cw < 15 ? 15 : rf_pwr_cw > 63 ? 63 : rf_pwr_cw;
	uint32_t pwr_cw = (rf_pwr_cw << 3) | bb_pwr_cw;

	uint32_t tssi_ofst_cw = (uint32_t)((int16_t)tssi_16dbm_cw + (ref << 1)
		- (16 << 3)) - pwr_ofst_decrease;

	return FIELD_PREP(B_DPD_TSSI_CW, tssi_ofst_cw)
		| FIELD_PREP(B_DPD_PWR_CW, pwr_cw) | FIELD_PREP(B_DPD_REF, ref);
}


/*!	rtw8852bx_set_txpwr_ref(): the MAC reference to 0 and the BB OFDM and
	CCK references of both paths, for a power difference between the paths
	of \a pwr_ofst (1/8 dBm). Returns the OFDM value of path A.
*/
static uint32_t
rtwx_set_txpwr_ref(struct rtwx_softc* sc, int16_t pwr_ofst)
{
	static const uint32_t addr[2] = { 0x5800, 0x7800 };
	const uint32_t mask = B_DPD_TSSI_CW | B_DPD_PWR_CW | B_DPD_REF;
	uint16_t ofst_dec[2];
	uint32_t first = 0;

	rtwx_write32_mask(sc, R_AX_PWR_RATE_CTRL, B_AX_PWR_REF, 0x0);

	ofst_dec[RF_PATH_A] = pwr_ofst > 0 ? 0 : -pwr_ofst;
	ofst_dec[RF_PATH_B] = pwr_ofst > 0 ? pwr_ofst : 0;

	for (int i = 0; i < 2; i++) {
		uint32_t value = rtwx_bb_cal_txpwr_ref(0, ofst_dec[i]);
		rtwx_phy_write32_mask(sc, addr[i] + 0x4, mask, value);
		if (i == 0)
			first = value;
	}
	for (int i = 0; i < 2; i++) {
		rtwx_phy_write32_mask(sc, addr[i] + 0x8, mask,
			rtwx_bb_cal_txpwr_ref(0, ofst_dec[i]));
	}
	return first;
}


/*!	__rtw8852bx_set_txpwr_ctrl() (rtw8852b_common.c:1379-1384), in
	rtw89_phy_dm_init(): the reference without a path difference.
*/
void
rtwx_set_txpwr_ctrl(struct rtwx_softc* sc)
{
	uint32_t value = rtwx_set_txpwr_ref(sc, 0);
	RTWX_LOG("txpwr: reference: OFDM path A 0x%08x", value);
}


/*!	__rtw8852bx_init_txpwr_unit() (rtw8852b_common.c:1407-1428), in
	rtw89_phy_init_bb_reg() after the BB table, with
	__rtw8852bx_set_txpwr_ul_tb_offset(rtwdev, 0, 0) (rtw8852b_common.c:
	1386-1405). rtw89_mac_txpwr_write32() is a plain write for band 0
	(rtw89_mac_get_txpwr_cr_ax(), mac.c:6258-6287).
*/
void
rtwx_init_txpwr_unit(struct rtwx_softc* sc)
{
	rtwx_write32(sc, R_AX_PWR_UL_CTRL2, 0x07763333);
	rtwx_write32(sc, R_AX_PWR_COEXT_CTRL, 0x01ebf000);
	rtwx_write32(sc, R_AX_PWR_UL_CTRL0, 0x0002f8ff);

	rtwx_write32_set(sc, R_AX_PWR_UL_TB_CTRL, B_AX_PWR_UL_TB_CTRL_EN);
	rtwx_write32_mask(sc, R_AX_PWR_UL_TB_1T, B_AX_PWR_UL_TB_1T_MASK, 0);
	rtwx_write32_mask(sc, R_AX_PWR_UL_TB_2T, B_AX_PWR_UL_TB_2T_MASK,
		(uint32_t)-3);
}


/*!	__rtw8852bx_set_txpwr() (rtw8852b_common.c:1367-1377): by rate,
	offsets, TX shape, limits, RU limits, and the reference with the path
	difference, which is 0 without antenna gain and SAR
	(rtw8852bx_set_txpwr_diff()).
*/
status_t
rtwx_set_txpwr(struct rtwx_softc* sc, const struct rtwx_chan* chan)
{
	uint32_t skipped = 0;
	if (!sc->sc_byr_loaded) {
		uint32_t loaded = rtwx_load_txpwr_byrate(sc, &skipped);
		RTWX_LOG("txpwr: by rate: %u entries loaded, %u for other "
			"bandwidths skipped", loaded, skipped);
	}

	uint32_t words = rtwx_set_txpwr_byrate(sc, chan);
	uint32_t offset = rtwx_set_txpwr_offset(sc, chan);
	uint8_t cck;
	uint8_t ofdm;
	rtwx_set_tx_shape(sc, chan, &cck, &ofdm);
	int8_t lmt[RTW89_TXPWR_LMT_PAGE_SIZE_AX];
	rtwx_set_txpwr_limit(sc, chan, lmt);
	int8_t lmtRu[RTW89_TXPWR_LMT_RU_PAGE_SIZE_AX];
	rtwx_set_txpwr_limit_ru(sc, chan, lmtRu);
	rtwx_set_txpwr_ref(sc, 0);

	RTWX_LOG("txpwr ch %u: by rate %u registers (CCK 1M %d, OFDM 6M %d, MCS0 "
		"%d), offsets 0x%05x, shape CCK %u OFDM %u; 1T limits CCK %d OFDM %d "
		"MCS %d, RU26 %d RU106 %d (0.5 dB units, world-wide)",
		chan->channel, words,
		rtwx_read_txpwr_byrate(sc, chan->band_type, RTW89_RS_CCK, 0, 0),
		rtwx_read_txpwr_byrate(sc, chan->band_type, RTW89_RS_OFDM, 0, 0),
		rtwx_read_txpwr_byrate(sc, chan->band_type, RTW89_RS_MCS, 0, 0),
		offset, cck, ofdm, lmt[LMT_CCK_20M], lmt[LMT_OFDM], lmt[LMT_MCS_20M],
		lmtRu[LMT_RU26], lmtRu[LMT_RU106]);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}
