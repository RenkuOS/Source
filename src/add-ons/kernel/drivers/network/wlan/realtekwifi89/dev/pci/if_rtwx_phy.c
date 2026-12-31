/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The baseband of the RTL8852B: register access, the table parser with its
 * headline and condition evaluation, and the BB, BB gain and NCTL tables
 * of the firmware elements, the BB reset. Ported from Linux v7.3.9 (commit
 * d88db0afbbce) drivers/net/wireless/realtek/rtw89: phy.c, phy.h, core.h,
 * rtw8852b.c and rtw8852b_common.c. Those files are licensed GPL-2.0 OR
 * BSD-3-Clause; they are used here under BSD-3-Clause. The comments give
 * the file and line each function comes from.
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


static uint32_t
rtwx_table_le32(const uint8_t* data)
{
	return data[0] | (data[1] << 8) | (data[2] << 16)
		| ((uint32_t)data[3] << 24);
}


//	#pragma mark - BB register access (phy.h:696-790)


/*!	rtw89_phy_read32(). BB registers may hold all ones, so the read does
	not take that as the device being gone; the callers check a MAC
	register after a table instead.
*/
uint32_t
rtwx_phy_read32(struct rtwx_softc* sc, uint32_t addr)
{
	return rtwx_read32_data(sc, addr + RTW89_PHY_CR_BASE);
}


uint32_t
rtwx_phy_read32_mask(struct rtwx_softc* sc, uint32_t addr, uint32_t mask)
{
	return FIELD_GET(mask, rtwx_phy_read32(sc, addr));
}


/* rtw89_phy_write32(), through rtw89_raw_phy_write32() */
void
rtwx_phy_write32(struct rtwx_softc* sc, uint32_t addr, uint32_t data)
{
	rtwx_write32(sc, addr + RTW89_PHY_CR_BASE, data);
}


/* rtw89_phy_write32_mask(): a read-modify-write, as rtw89_write32_mask() */
void
rtwx_phy_write32_mask(struct rtwx_softc* sc, uint32_t addr, uint32_t mask,
	uint32_t data)
{
	uint32_t value = rtwx_phy_read32(sc, addr);
	rtwx_phy_write32(sc, addr, (value & ~mask) | FIELD_PREP(mask, data));
}


void
rtwx_phy_write32_set(struct rtwx_softc* sc, uint32_t addr, uint32_t bits)
{
	rtwx_phy_write32(sc, addr, rtwx_phy_read32(sc, addr) | bits);
}


void
rtwx_phy_write32_clr(struct rtwx_softc* sc, uint32_t addr, uint32_t bits)
{
	rtwx_phy_write32(sc, addr, rtwx_phy_read32(sc, addr) & ~bits);
}


//	#pragma mark - channel (chan.c:19-160)


/*!	rtw89_chan_create() (chan.c:131-160) for 2 GHz and 5 GHz: the center
	frequency (ieee80211_channel_to_frequency()), the subband
	(rtw89_get_subband_type(), chan.c:19-50) and the index of the primary
	20 MHz channel (rtw89_get_primary_chan_idx(), chan.c:85-116).
*/
void
rtwx_chan_create(struct rtwx_chan* chan, uint8_t center, uint8_t primary,
	uint8_t band, uint8_t width)
{
	memset(chan, 0, sizeof(*chan));
	chan->channel = center;
	chan->primary_channel = primary;
	chan->band_type = band;
	chan->band_width = width;

	uint32_t centerFreq;
	uint32_t primaryFreq;
	if (band == RTW89_BAND_2G) {
		centerFreq = center == 14 ? 2484 : 2407 + center * 5;
		primaryFreq = primary == 14 ? 2484 : 2407 + primary * 5;
		chan->subband_type = RTW89_CH_2G;
	} else {
		centerFreq = 5000 + center * 5;
		primaryFreq = 5000 + primary * 5;
		if (center >= 149)
			chan->subband_type = RTW89_CH_5G_BAND_4;
		else if (center >= 100)
			chan->subband_type = RTW89_CH_5G_BAND_3;
		else
			chan->subband_type = RTW89_CH_5G_BAND_1;
	}
	chan->freq = centerFreq;

	// RTW89_SC_DONT_CARE 0, _20_UPPER 1, _20_LOWER 2 (core.h:1011-1013)
	switch (width) {
		case RTW89_CHANNEL_WIDTH_40:
			chan->pri_ch_idx = primaryFreq > centerFreq ? 1 : 2;
			break;
		case RTW89_CHANNEL_WIDTH_80:
			if (primaryFreq > centerFreq)
				chan->pri_ch_idx = 1 + (primaryFreq - centerFreq - 10) / 20 * 2;
			else
				chan->pri_ch_idx = 2 + (centerFreq - primaryFreq - 10) / 20 * 2;
			break;
		default:
			chan->pri_ch_idx = 0;
			break;
	}
}


//	#pragma mark - table parser (phy.c:1733-1883)


/*!	rtw89_phy_sel_headline() (phy.c:1733-1813): the headlines at the start
	of a table are the configurations it has; the one for this card is the
	first with the same RFE type and cut version, else the same RFE type
	and any cut, else the same RFE type and the highest cut, else any RFE
	type and the highest cut.
*/
static status_t
rtwx_phy_sel_headline(const struct rtwx_phy_table* table, uint8_t rfe,
	uint8_t cv, struct rtwx_table_stats* stats)
{
	uint32_t i;
	for (i = 0; i < table->count; i++) {
		uint32_t addr = rtwx_table_le32(table->regs + 8 * i);
		if (FIELD_GET(PHY_HEADLINE_MASK, addr) != PHY_HEADLINE_VALID)
			break;
	}
	stats->headlines = i;
	if (stats->headlines == 0)
		return B_OK;

	// case 1: RFE match, CV match; case 2: RFE match, CV don't care
	uint32_t compares[2] = {
		FIELD_PREP(PHY_COND_RFE_MASK, rfe) | FIELD_PREP(PHY_COND_CV_MASK, cv),
		FIELD_PREP(PHY_COND_RFE_MASK, rfe)
			| FIELD_PREP(PHY_COND_CV_MASK, PHY_COND_DONT_CARE),
	};
	for (int c = 0; c < 2; c++) {
		for (i = 0; i < stats->headlines; i++) {
			uint32_t addr = rtwx_table_le32(table->regs + 8 * i);
			if (FIELD_GET(PHY_TARGET_MASK, addr) == compares[c]) {
				stats->headline_index = i;
				stats->headline_case = c + 1;
				return B_OK;
			}
		}
	}

	// case 3: RFE match, CV max in table; case 4: RFE don't care, CV max
	uint8_t rfes[2] = { rfe, PHY_COND_DONT_CARE };
	for (int c = 0; c < 2; c++) {
		uint8_t cvMax = 0;
		bool matched = false;
		for (i = 0; i < stats->headlines; i++) {
			uint32_t addr = rtwx_table_le32(table->regs + 8 * i);
			if (FIELD_GET(PHY_COND_RFE_MASK, addr) != rfes[c])
				continue;
			uint8_t cvParameter = FIELD_GET(PHY_COND_CV_MASK, addr);
			if (cvParameter >= cvMax) {
				cvMax = cvParameter;
				stats->headline_index = i;
				matched = true;
			}
		}
		if (matched) {
			stats->headline_case = c + 3;
			return B_OK;
		}
	}

	return B_BAD_DATA;
}


/*!	rtw89_phy_init_reg() (phy.c:1815-1883) with the cut version of the
	chip (by_acv is only for the 8922D) and the card's RFE type. After the
	headlines, the IF and ELIF lines name a configuration, a CHECK line
	enables the entries that follow if it is the selected one (and no
	earlier branch of the same block was taken), ELSE disables them, END
	closes the block; the other entries go to \a config when enabled. An
	ELSE without a branch taken makes rtw89 stop the table with "failed to
	load CR"; this returns B_BAD_DATA then.
*/
status_t
rtwx_phy_init_reg(struct rtwx_softc* sc, const struct rtwx_phy_table* table,
	const char* name, rtwx_phy_config_func config, void* context,
	struct rtwx_table_stats* stats)
{
	uint8_t cv = sc->sc_cv;
	uint8_t rfe = sc->sc_efuse.rfe_type;

	memset(stats, 0, sizeof(*stats));
	if (table->regs == NULL || table->count == 0) {
		RTWX_LOG("phy: no %s table in the firmware", name);
		return B_ENTRY_NOT_FOUND;
	}

	if (rtwx_phy_sel_headline(table, rfe, cv, stats) != B_OK) {
		RTWX_LOG("phy: %s: invalid PHY package: %u/%u", name, rfe, cv);
		return B_BAD_DATA;
	}

	uint32_t cfgTarget = FIELD_GET(PHY_TARGET_MASK,
		rtwx_table_le32(table->regs + 8 * stats->headline_index));
	stats->target = cfgTarget;

	uint32_t target = 0;
	bool matched = true;
	bool targetFound = false;
	for (uint32_t i = stats->headlines; i < table->count; i++) {
		uint32_t addr = rtwx_table_le32(table->regs + 8 * i);
		uint32_t data = rtwx_table_le32(table->regs + 8 * i + 4);

		switch (FIELD_GET(PHY_COND_MASK, addr)) {
			case PHY_COND_BRANCH_IF:
			case PHY_COND_BRANCH_ELIF:
				target = FIELD_GET(PHY_TARGET_MASK, addr);
				stats->branches++;
				break;
			case PHY_COND_BRANCH_ELSE:
				matched = false;
				if (!targetFound) {
					RTWX_LOG("phy: %s: failed to load CR %x/%x (entry %u)",
						name, addr, data, i);
					return B_BAD_DATA;
				}
				break;
			case PHY_COND_BRANCH_END:
				matched = true;
				targetFound = false;
				break;
			case PHY_COND_CHECK:
				if (targetFound) {
					matched = false;
					break;
				}
				if (target == cfgTarget) {
					matched = true;
					targetFound = true;
					stats->checks_taken++;
				} else {
					matched = false;
					targetFound = false;
				}
				break;
			default:
				if (!matched) {
					stats->skipped++;
					break;
				}
				if (stats->applied == 0)
					stats->first_addr = addr;
				stats->last_addr = addr;
				stats->applied++;
				config(sc, addr, data, table->rf_path, context, stats);
				break;
		}

		if (sc->sc_gone)
			return B_DEV_NOT_READY;
	}

	// a MAC register, read with the device-gone check
	rtwx_read32(sc, R_AX_SYS_CFG1);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/*!	Logs what applying a table did: its size, the configuration selected
	and how (headline case), the branches, and the entries applied.
*/
void
rtwx_phy_log_table(const char* name, const struct rtwx_table_stats* stats,
	bigtime_t start)
{
	RTWX_LOG("phy: %s: %u headlines, case %u, index %u, target 0x%07x; %u "
		"branches, %u taken; %u entries applied (0x%05x..0x%05x), %u skipped; "
		"%u delays (%u us); %u errors; %" B_PRId64 " ms", name,
		stats->headlines, stats->headline_case, stats->headline_index,
		stats->target, stats->branches, stats->checks_taken, stats->applied,
		stats->first_addr, stats->last_addr, stats->skipped, stats->delays,
		stats->delay_us, stats->errors, (system_time() - start + 500) / 1000);
}


//	#pragma mark - BB table (phy.c:1347-1376, 1885-1911)


/*!	rtw89_phy_config_bb_reg() (phy.c:1347-1376): addresses 0xf9-0xfe are
	delays, BYPASS_CR_DATA entries are skipped, the others are written to
	the BB register.
*/
static void
rtwx_phy_config_bb_reg(struct rtwx_softc* sc, uint32_t addr, uint32_t data,
	uint8_t path, void* context, struct rtwx_table_stats* stats)
{
	static const bigtime_t kDelays[] = { 1, 5, 50, 1000, 5000, 50000 };

	if (addr >= 0xf9 && addr <= 0xfe) {
		bigtime_t delay = kDelays[addr - 0xf9];
		rtwx_delay(delay);
		stats->delays++;
		stats->delay_us += delay;
		return;
	}
	if (data == BYPASS_CR_DATA)
		return;
	if (addr + RTW89_PHY_CR_BASE + 4 > RTWX_MMIO_WINDOW) {
		if (stats->errors++ == 0)
			RTWX_LOG("phy: BB register 0x%x is outside the window", addr);
		return;
	}
	rtwx_phy_write32(sc, addr, data);
}


/*!	The BB table of rtw89_phy_init_bb_reg() (phy.c:1885-1911). The TX power
	unit init that follows in rtw89 (rtw89_chip_init_txpwr_unit()) is left
	to the TX power stage.
*/
status_t
rtwx_phy_init_bb_reg(struct rtwx_softc* sc)
{
	struct rtwx_table_stats stats;
	bigtime_t start = system_time();
	status_t status = rtwx_phy_init_reg(sc, &sc->sc_bb_table, "BB_REG",
		rtwx_phy_config_bb_reg, NULL, &stats);
	rtwx_phy_log_table("BB_REG", &stats, start);
	if (status == B_OK && stats.errors != 0)
		status = B_BAD_DATA;
	return status;
}


//	#pragma mark - BB gain table (phy.c:1378-1622)


/*!	union rtw89_phy_bb_gain_arg (phy.c:1378-1391): the address of a BB gain
	entry is not a register; its bytes are the type (or, for RPL offsets,
	the RX subchannel start in bits 0-3 and the bandwidth in bits 4-7), the
	path, the gain band and the configuration type.
*/
#define BB_GAIN_TYPE(addr)			((addr) & 0xff)
#define BB_GAIN_RXSC_START(addr)	((addr) & 0xf)
#define BB_GAIN_BW(addr)			(((addr) >> 4) & 0xf)
#define BB_GAIN_PATH(addr)			(((addr) >> 8) & 0xff)
#define BB_GAIN_BAND(addr)			(((addr) >> 16) & 0xff)
#define BB_GAIN_CFG_TYPE(addr)		(((addr) >> 24) & 0xff)

/* enum rtw89_bandwidth (core.h:948-953), rtw89_phy_bb_rxsc_start_idx */
#define RTW89_CHANNEL_WIDTH_160		3
#define RTW89_BB_RXSC_START_IDX_FULL	0
#define RTW89_BB_RXSC_START_IDX_20		1
#define RTW89_BB_RXSC_START_IDX_20_1	5
#define RTW89_BB_RXSC_START_IDX_40		9
#define RTW89_BB_RXSC_START_IDX_80		13

struct rtwx_bb_gain_counts {
	uint32_t	types[5];		// cfg_type 0-4
	uint32_t	ignored;		// band, path or flow control
	uint32_t	unknown;
};


/*!	Stores the bytes of \a data, lowest first, as \a count signed values. */
static void
rtwx_bb_gain_bytes(int8_t* values, int count, uint32_t data)
{
	for (int i = 0; i < count; i++, data >>= 8)
		values[i] = (int8_t)(data & 0xff);
}


/* rtw89_phy_cfg_bb_gain_error() (phy.c:1393-1423) */
static bool
rtwx_phy_cfg_bb_gain_error(struct rtwx_bb_gain* gain, uint32_t addr,
	uint32_t data)
{
	uint8_t band = BB_GAIN_BAND(addr);
	uint8_t path = BB_GAIN_PATH(addr);

	switch (BB_GAIN_TYPE(addr)) {
		case 0:
			rtwx_bb_gain_bytes(&gain->lna_gain[band][path][0], 4, data);
			return true;
		case 1:
			rtwx_bb_gain_bytes(&gain->lna_gain[band][path][4], 3, data);
			return true;
		case 2:
			rtwx_bb_gain_bytes(&gain->tia_gain[band][path][0], 2, data);
			return true;
		default:
			return false;
	}
}


/* rtw89_phy_cfg_bb_rpl_ofst() (phy.c:1433-1512) */
static bool
rtwx_phy_cfg_bb_rpl_ofst(struct rtwx_bb_gain* gain, uint32_t addr,
	uint32_t data)
{
	uint8_t start = BB_GAIN_RXSC_START(addr);
	uint8_t band = BB_GAIN_BAND(addr);
	uint8_t path = BB_GAIN_PATH(addr);

	switch (BB_GAIN_BW(addr)) {
		case RTW89_CHANNEL_WIDTH_20:
			gain->rpl_ofst_20[band][path] = (int8_t)data;
			return true;
		case RTW89_CHANNEL_WIDTH_40:
			if (start == RTW89_BB_RXSC_START_IDX_FULL)
				gain->rpl_ofst_40[band][path][0] = (int8_t)data;
			else if (start == RTW89_BB_RXSC_START_IDX_20) {
				rtwx_bb_gain_bytes(
					&gain->rpl_ofst_40[band][path][RTW89_BB_RXSC_START_IDX_20],
					2, data);
			}
			return true;
		case RTW89_CHANNEL_WIDTH_80:
			if (start == RTW89_BB_RXSC_START_IDX_FULL)
				gain->rpl_ofst_80[band][path][0] = (int8_t)data;
			else if (start == RTW89_BB_RXSC_START_IDX_20) {
				rtwx_bb_gain_bytes(
					&gain->rpl_ofst_80[band][path][RTW89_BB_RXSC_START_IDX_20],
					4, data);
			} else if (start == RTW89_BB_RXSC_START_IDX_40) {
				rtwx_bb_gain_bytes(
					&gain->rpl_ofst_80[band][path][RTW89_BB_RXSC_START_IDX_40],
					2, data);
			}
			return true;
		case RTW89_CHANNEL_WIDTH_160:
		{
			int8_t* values = gain->rpl_ofst_160[band][path];
			if (start == RTW89_BB_RXSC_START_IDX_FULL)
				values[0] = (int8_t)data;
			else if (start == RTW89_BB_RXSC_START_IDX_20
				|| start == RTW89_BB_RXSC_START_IDX_20_1
				|| start == RTW89_BB_RXSC_START_IDX_40)
				rtwx_bb_gain_bytes(&values[start], 4, data);
			else if (start == RTW89_BB_RXSC_START_IDX_80)
				rtwx_bb_gain_bytes(&values[start], 2, data);
			return true;
		}
		default:
			return false;
	}
}


/* rtw89_phy_cfg_bb_gain_bypass() (phy.c:1514-1538) */
static bool
rtwx_phy_cfg_bb_gain_bypass(struct rtwx_bb_gain* gain, uint32_t addr,
	uint32_t data)
{
	uint8_t band = BB_GAIN_BAND(addr);
	uint8_t path = BB_GAIN_PATH(addr);

	switch (BB_GAIN_TYPE(addr)) {
		case 0:
			rtwx_bb_gain_bytes(&gain->lna_gain_bypass[band][path][0], 4, data);
			return true;
		case 1:
			rtwx_bb_gain_bytes(&gain->lna_gain_bypass[band][path][4], 3, data);
			return true;
		default:
			return false;
	}
}


/* rtw89_phy_cfg_bb_gain_op1db() (phy.c:1540-1575) */
static bool
rtwx_phy_cfg_bb_gain_op1db(struct rtwx_bb_gain* gain, uint32_t addr,
	uint32_t data)
{
	uint8_t band = BB_GAIN_BAND(addr);
	uint8_t path = BB_GAIN_PATH(addr);

	switch (BB_GAIN_TYPE(addr)) {
		case 0:
			rtwx_bb_gain_bytes(&gain->lna_op1db[band][path][0], 4, data);
			return true;
		case 1:
			rtwx_bb_gain_bytes(&gain->lna_op1db[band][path][4], 3, data);
			return true;
		case 2:
			rtwx_bb_gain_bytes(&gain->tia_lna_op1db[band][path][0], 4, data);
			return true;
		case 3:
			rtwx_bb_gain_bytes(&gain->tia_lna_op1db[band][path][4], 4, data);
			return true;
		default:
			return false;
	}
}


/*!	rtw89_phy_config_bb_gain_ax() (phy.c:1577-1622): the BB gain table
	writes no register, it fills the gain information used when a channel
	is set. Type 4 entries are only for RFE types from 50 (eFEM).
*/
static void
rtwx_phy_config_bb_gain(struct rtwx_softc* sc, uint32_t addr, uint32_t data,
	uint8_t path, void* context, struct rtwx_table_stats* stats)
{
	struct rtwx_bb_gain_counts* counts = (struct rtwx_bb_gain_counts*)context;
	struct rtwx_bb_gain* gain = &sc->sc_bb_gain;
	uint8_t type = BB_GAIN_CFG_TYPE(addr);
	bool known;

	if (BB_GAIN_BAND(addr) >= RTWX_BB_GAIN_BAND_NR
		|| BB_GAIN_PATH(addr) >= RTWX_RF_PATH_NUM
		|| (addr >= 0xf9 && addr <= 0xfe)) {
		counts->ignored++;
		return;
	}

	switch (type) {
		case 0:
			known = rtwx_phy_cfg_bb_gain_error(gain, addr, data);
			break;
		case 1:
			known = rtwx_phy_cfg_bb_rpl_ofst(gain, addr, data);
			break;
		case 2:
			known = rtwx_phy_cfg_bb_gain_bypass(gain, addr, data);
			break;
		case 3:
			known = rtwx_phy_cfg_bb_gain_op1db(gain, addr, data);
			break;
		case 4:
			known = sc->sc_efuse.rfe_type < 50;
			break;
		default:
			known = false;
			break;
	}

	if (!known) {
		if (counts->unknown++ == 0) {
			RTWX_LOG("phy: bb gain {0x%x:0x%x} with unknown type", addr,
				data);
		}
		return;
	}
	counts->types[type]++;
}


/* The BB gain table of rtw89_phy_init_bb_reg() (phy.c:1902-1906) */
status_t
rtwx_phy_init_bb_gain(struct rtwx_softc* sc)
{
	struct rtwx_bb_gain_counts counts;
	struct rtwx_table_stats stats;
	bigtime_t start = system_time();

	memset(&counts, 0, sizeof(counts));
	memset(&sc->sc_bb_gain, 0, sizeof(sc->sc_bb_gain));
	status_t status = rtwx_phy_init_reg(sc, &sc->sc_bb_gain_table, "BB_GAIN",
		rtwx_phy_config_bb_gain, &counts, &stats);
	rtwx_phy_log_table("BB_GAIN", &stats, start);

	const struct rtwx_bb_gain* gain = &sc->sc_bb_gain;
	RTWX_LOG("phy: BB_GAIN: gain error %u, RPL offset %u, bypass %u, op1db %u,"
		" eFEM (unused) %u, ignored %u, unknown %u; 2 GHz path A LNA gain "
		"%d %d %d %d %d %d %d, TIA %d %d, RPL offset 20 MHz A %d B %d",
		counts.types[0], counts.types[1], counts.types[2], counts.types[3],
		counts.types[4], counts.ignored, counts.unknown,
		gain->lna_gain[0][0][0], gain->lna_gain[0][0][1],
		gain->lna_gain[0][0][2], gain->lna_gain[0][0][3],
		gain->lna_gain[0][0][4], gain->lna_gain[0][0][5],
		gain->lna_gain[0][0][6], gain->tia_gain[0][0][0],
		gain->tia_gain[0][0][1], gain->rpl_ofst_20[0][0],
		gain->rpl_ofst_20[0][1]);
	return status;
}


//	#pragma mark - BB reset (rtw8852b.c:625-636, rtw8852b_common.c:1077-1087)


/* __rtw8852bx_bb_reset_all() for PHY 0 */
static void
rtwx_8852b_bb_reset_all(struct rtwx_softc* sc)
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


/*!	rtw89_phy_bb_reset() (phy.c:1332-1345) with rtw8852b_bb_reset(): the
	BB reset at the end of rtw89_phy_init_bb_reg(), with TX power reset and
	TSSI tracking held meanwhile.
*/
void
rtwx_phy_bb_reset(struct rtwx_softc* sc)
{
	rtwx_phy_write32_set(sc, R_P0_TXPW_RSTB, B_P0_TXPW_RSTB_MANON);
	rtwx_phy_write32_set(sc, R_P0_TSSI_TRK, B_P0_TSSI_TRK_EN);
	rtwx_phy_write32_set(sc, R_P1_TXPW_RSTB, B_P1_TXPW_RSTB_MANON);
	rtwx_phy_write32_set(sc, R_P1_TSSI_TRK, B_P1_TSSI_TRK_EN);
	rtwx_8852b_bb_reset_all(sc);
	rtwx_phy_write32_clr(sc, R_P0_TXPW_RSTB, B_P0_TXPW_RSTB_MANON);
	rtwx_phy_write32_clr(sc, R_P0_TSSI_TRK, B_P0_TSSI_TRK_EN);
	rtwx_phy_write32_clr(sc, R_P1_TXPW_RSTB, B_P1_TXPW_RSTB_MANON);
	rtwx_phy_write32_clr(sc, R_P1_TSSI_TRK, B_P1_TSSI_TRK_EN);

	RTWX_LOG("phy: bb reset: RSTB_ASYNC 0x%08x, S0_HW_SI_DIS 0x%08x, "
		"S1_HW_SI_DIS 0x%08x", rtwx_phy_read32(sc, R_RSTB_ASYNC),
		rtwx_phy_read32(sc, R_S0_HW_SI_DIS), rtwx_phy_read32(sc, R_S1_HW_SI_DIS));
}


//	#pragma mark - NCTL (phy.c:1998-2076)


/* rtw89_phy_nctl_poll() (phy.c:1998-2003) */
static uint32_t
rtwx_phy_nctl_poll(struct rtwx_softc* sc)
{
	rtwx_phy_write32(sc, R_NCTL_POLL, 0x4);
	rtwx_delay(1);
	return rtwx_phy_read32(sc, R_NCTL_POLL);
}


/*!	rtw89_phy_init_rf_nctl() (phy.c:2065-2076) with
	rtw89_phy_preinit_rf_nctl_ax() (phy.c:2041-2063), from
	rtw89_phy_dm_init() (phy.c:8256): IQK/DPK clock and reset, the NCTL
	block ready check (rtw89 only logs a failure and goes on, so does
	this), then the NCTL table; the 8852B has no post table.
*/
status_t
rtwx_phy_init_rf_nctl(struct rtwx_softc* sc)
{
	bigtime_t start = system_time();

	rtwx_phy_write32_set(sc, R_IOQ_IQK_DPK, 0x3);
	rtwx_phy_write32_set(sc, R_GNT_BT_WGT_EN, 0x1);
	rtwx_phy_write32_set(sc, R_P0_PATH_RST, 0x8000000);
	rtwx_phy_write32_set(sc, R_P1_PATH_RST, 0x8000000);
	rtwx_phy_write32_set(sc, R_IOQ_IQK_DPK, 0x2);

	rtwx_phy_write32(sc, R_NCTL_CFG, 0x8);

	uint32_t value = 0;
	bigtime_t waited = 0;
	for (;;) {
		value = rtwx_phy_nctl_poll(sc);
		if (value == 0x4 || waited >= 1000)
			break;
		rtwx_delay(10);
		waited += 10;
	}
	if (value != 0x4)
		RTWX_LOG("phy: failed to poll nctl block (0x%08x)", value);

	struct rtwx_table_stats stats;
	status_t status = rtwx_phy_init_reg(sc, &sc->sc_nctl_table, "RF_NCTL",
		rtwx_phy_config_bb_reg, NULL, &stats);
	rtwx_phy_log_table("RF_NCTL", &stats, start);
	RTWX_LOG("phy: RF_NCTL: block ready %s (0x8080 = 0x%x after %" B_PRId64
		" us)", value == 0x4 ? "yes" : "NO", value, waited);
	if (status == B_OK && stats.errors != 0)
		status = B_BAD_DATA;
	return status;
}


//	#pragma mark - CFO (phy.c:4974-5440)


/* phy.h:79-87 */
#define CFO_TRK_ENABLE_TH		(2 << 2)
#define CFO_TRK_STOP_TH_4		(30 << 2)
#define CFO_TRK_STOP_TH_3		(20 << 2)
#define CFO_TRK_STOP_TH_2		(10 << 2)
#define CFO_TRK_STOP_TH_1		(03 << 2)
#define CFO_TRK_STOP_TH			(2 << 2)
#define CFO_SW_COMP_FINE_TUNE	(2 << 2)
#define CFO_PERIOD_CNT			15
#define CFO_BOUND				64
#define RTWX_DCFO_COMP_SFT		10		// dcfo_comp_sft, rtw8852b.c:1071


/*!	rtw89_phy_cfo_set_crystal_cap() (phy.c:4974-5003) for the 8852B: both
	crystal load capacitors through the XTAL SI, then the XI value read
	back.
*/
static void
rtwx_cfo_set_crystal_cap(struct rtwx_softc* sc, uint8_t cap, bool force)
{
	if (!force && sc->sc_cfo.cap == cap)
		return;
	rtwx_write_xtal_si(sc, XTAL_SI_XTAL_SC_XO, cap, 0xff);
	rtwx_write_xtal_si(sc, XTAL_SI_XTAL_SC_XI, cap, 0xff);
	uint8_t xi = cap;
	if (rtwx_read_xtal_si(sc, XTAL_SI_XTAL_SC_XI, &xi) != B_OK)
		xi = cap;
	sc->sc_cfo.cap = xi;
}


/*!	rtw89_phy_cfo_init() (phy.c:5073-5099) with rtw89_dcfo_comp_init()
	(phy.c:5052-5071): the crystal cap from the efuse, the DCFO
	compensation enabled with weight 8, and, as the 8852B has cfo_hw_comp
	(rtw8852b.c:1069), the uplink CFO field of PWR_UL_CTRL2 at 6. rtw89 does
	this in rtw89_phy_dm_init(), after the TX power unit wrote that
	register.
*/
void
rtwx_cfo_init(struct rtwx_softc* sc)
{
	memset(&sc->sc_cfo, 0, sizeof(sc->sc_cfo));
	if (!rtwx_settings.cfo) {
		RTWX_LOG("cfo: off (settings); crystal cap left at its power-on "
			"value");
		return;
	}

	uint8_t before = 0;
	rtwx_read_xtal_si(sc, XTAL_SI_XTAL_SC_XI, &before);
	sc->sc_cfo.enabled = true;
	sc->sc_cfo.def_cap = sc->sc_efuse.xtal_cap & B_AX_XTAL_SC_MASK;
	sc->sc_cfo.cap_ub = min_c(sc->sc_cfo.def_cap + CFO_BOUND, 0x7f);
	sc->sc_cfo.cap_lb = max_c(sc->sc_cfo.def_cap - CFO_BOUND, 0x1);
	rtwx_cfo_set_crystal_cap(sc, sc->sc_cfo.def_cap, true);

	rtwx_phy_write32_mask(sc, R_DCFO_OPT, B_DCFO_OPT_EN, 1);
	rtwx_phy_write32_mask(sc, R_DCFO_WEIGHT, B_DCFO_WEIGHT_MSK, 8);
	rtwx_write32_mask(sc, R_AX_PWR_UL_CTRL2, B_AX_PWR_UL_CFO_MASK, 0x6);
	RTWX_LOG("cfo: crystal cap 0x%02x from the efuse (was 0x%02x, reads "
		"back 0x%02x), DCFO compensation on", sc->sc_cfo.def_cap, before,
		sc->sc_cfo.cap);
}


/*!	rtw89_phy_cfo_parse() (phy.c:5429-5441): one CFO sample (1/4 kHz) of
	an OFDM PPDU to this station.
*/
void
rtwx_cfo_sample(struct rtwx_softc* sc, int16_t cfo)
{
	if (!sc->sc_cfo.enabled || !rtwx_settings.cfo_track)
		return;
	sc->sc_cfo.tail += cfo;
	sc->sc_cfo.count++;
	sc->sc_cfo.samples++;
}


/* rtw89_phy_cfo_reset() (phy.c:5006-5021): a step back to the default */
static void
rtwx_cfo_reset(struct rtwx_softc* sc)
{
	sc->sc_cfo.adjust = false;
	if (sc->sc_cfo.cap == sc->sc_cfo.def_cap)
		return;
	uint8_t cap = sc->sc_cfo.cap;
	cap += cap > sc->sc_cfo.def_cap ? -1 : 1;
	rtwx_cfo_set_crystal_cap(sc, cap, false);
}


/* rtw89_phy_cfo_crystal_cap_adjust() (phy.c:5101-5141) */
static void
rtwx_cfo_crystal_cap_adjust(struct rtwx_softc* sc, int32_t cfo)
{
	if (cfo == 0)
		return;
	int32_t magnitude = cfo < 0 ? -cfo : cfo;
	if (!sc->sc_cfo.adjust) {
		if (magnitude > CFO_TRK_ENABLE_TH)
			sc->sc_cfo.adjust = true;
	} else if (magnitude <= CFO_TRK_STOP_TH)
		sc->sc_cfo.adjust = false;
	if (!sc->sc_cfo.adjust)
		return;

	int sign = cfo > 0 ? 1 : -1;
	int cap = sc->sc_cfo.cap;
	if (magnitude > CFO_TRK_STOP_TH_4)
		cap += 3 * sign;
	else if (magnitude > CFO_TRK_STOP_TH_3)
		cap += 3 * sign;
	else if (magnitude > CFO_TRK_STOP_TH_2)
		cap += 1 * sign;
	else if (magnitude > CFO_TRK_STOP_TH_1)
		cap += 1 * sign;
	else
		return;
	cap = max_c(0, min_c(cap, 127));
	rtwx_cfo_set_crystal_cap(sc, (uint8_t)cap, false);
}


/*!	rtw89_dcfo_comp() (phy.c:5023-5050) with the 8852B's dcfo_comp
	register (rtw8852b.c:153-155): the residual CFO into the DCFO
	compensation.
*/
static void
rtwx_dcfo_comp(struct rtwx_softc* sc, int32_t cfo)
{
	if (cfo == 0)
		return;
	int32_t step = (int32_t)rtwx_phy_read32_mask(sc, R_DCFO, B_DCFO);
	int sign = cfo > 0 ? 1 : -1;
	int32_t value = cfo / 625 + sign * step;
	rtwx_phy_write32_mask(sc, R_DCFO_COMP_S0, B_DCFO_COMP_S0_MSK,
		(uint32_t)value & B_DCFO_COMP_S0_MSK);
	sc->sc_cfo.last_dcfo = value;
}


/*!	rtw89_phy_cfo_dm() (phy.c:5284-5344) for one associated AP (the
	average of rtw89_phy_average_cfo_calc(), phy.c:5143-5172), once per
	health check, as rtw89's track work runs it below the throughput of its
	250 ms mode (rtw89_phy_cfo_track(), phy.c:5370-5427).
*/
void
rtwx_cfo_track(struct rtwx_softc* sc, bool linked)
{
	if (!sc->sc_cfo.enabled || !rtwx_settings.cfo_track)
		return;
	if (!linked) {
		rtwx_cfo_reset(sc);
		return;
	}
	if (sc->sc_cfo.count == 0)
		return;

	int32_t average = sc->sc_cfo.tail / (int32_t)sc->sc_cfo.count;
	int32_t dcfo = (int32_t)(((int64_t)sc->sc_cfo.tail << RTWX_DCFO_COMP_SFT)
		/ (int64_t)sc->sc_cfo.count);
	sc->sc_cfo.last_avg = average;
	sc->sc_cfo.last_count = sc->sc_cfo.count;

	if (sc->sc_cfo.lock) {
		if (++sc->sc_cfo.lock_count > CFO_PERIOD_CNT) {
			sc->sc_cfo.lock = false;
			sc->sc_cfo.lock_count = 0;
		} else
			rtwx_cfo_reset(sc);
		return;
	}
	if (sc->sc_cfo.cap >= sc->sc_cfo.cap_ub
		|| sc->sc_cfo.cap <= sc->sc_cfo.cap_lb) {
		sc->sc_cfo.lock = true;
		rtwx_cfo_reset(sc);
		return;
	}

	uint8_t before = sc->sc_cfo.cap;
	rtwx_cfo_crystal_cap_adjust(sc, average);
	if (sc->sc_cfo.cap != before) {
		sc->sc_cfo.adjustments++;
		if (dcfo > 0)
			dcfo -= CFO_SW_COMP_FINE_TUNE << RTWX_DCFO_COMP_SFT;
		else
			dcfo += CFO_SW_COMP_FINE_TUNE << RTWX_DCFO_COMP_SFT;
	}
	rtwx_dcfo_comp(sc, dcfo);
	sc->sc_cfo.tail = 0;
	sc->sc_cfo.count = 0;
}


void
rtwx_cfo_log(struct rtwx_softc* sc, const char* prefix)
{
	if (!sc->sc_cfo.enabled) {
		RTWX_NOTE("%scfo: off (settings)", prefix);
		return;
	}
	RTWX_NOTE("%scfo: crystal cap 0x%02x (efuse 0x%02x)%s, last average %"
		B_PRId32 " Hz over %" B_PRIu32 " frames, %" B_PRIu32 " cap changes, "
		"DCFO %" B_PRId32 ", %" B_PRIu32 " samples%s", prefix, sc->sc_cfo.cap,
		sc->sc_cfo.def_cap, sc->sc_cfo.lock ? " (locked: out of bounds)" : "",
		sc->sc_cfo.last_avg * 250, sc->sc_cfo.last_count,
		sc->sc_cfo.adjustments, sc->sc_cfo.last_dcfo, sc->sc_cfo.samples,
		rtwx_settings.cfo_track ? "" : ", tracking off (settings)");
}
