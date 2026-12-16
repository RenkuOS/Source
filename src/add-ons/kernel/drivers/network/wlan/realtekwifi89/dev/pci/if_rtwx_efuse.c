/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Efuse reading and parsing for the RTL8852B, ported from Linux v7.3.9
 * (commit d88db0afbbce) drivers/net/wireless/realtek/rtw89: efuse.c,
 * efuse.h, rtw8852b_common.c and rtw8852b_common.h. Those files are
 * licensed GPL-2.0 OR BSD-3-Clause; they are used here under BSD-3-Clause.
 * The comments give the file and line each function comes from.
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


#define RTWX_EFUSE_RETRIES			5		// efuse.c:217

/* Physical efuse addresses (efuse.c:14, efuse.h:14-17) */
#define EFUSE_EXTERNALPN_ADDR_AX	0x5EC
#define EF_FV_OFSET					0x5EA
#define EF_CV_MASK					GENMASK(7, 4)

/* Security bits (efuse.c:10-21) */
#define EFUSE_B1_MSSDEVTYPE_MASK	GENMASK(3, 0)
#define EFUSE_B1_EXTERNALPN_MASK	GENMASK(7, 0)
#define EFUSE_B2_CUSTOMER_MASK		GENMASK(3, 0)
#define EFUSE_B2_SERIALNUM_MASK		GENMASK(6, 4)

/*
 * Offsets in the 8852B logical map, from the layout of struct
 * rtw8852bx_efuse (rtw8852b_common.h:20-93); the PCIe MAC address is the
 * "e" member of its union. TSSI offsets are two struct
 * rtw8852bx_tssi_offset of 32 bytes (6 + 5 + 7 + 14, core.h:6928-6930).
 */
#define EFUSE_8852B_PATH_A_TSSI		0x210
#define EFUSE_8852B_PATH_B_TSSI		0x23a
#define EFUSE_8852B_TSSI_SIZE		32
#define EFUSE_8852B_XTAL_K			0x2b9
#define EFUSE_8852B_EEPROM_VERSION	0x2c4
#define EFUSE_8852B_RFE_TYPE		0x2ca
#define EFUSE_8852B_COUNTRY_CODE	0x2cb
#define EFUSE_8852B_PATH_A_THERM	0x2d0
#define EFUSE_8852B_PATH_B_THERM	0x2d1
#define EFUSE_8852B_RX_GAIN_2G_OFDM	0x2d4
#define EFUSE_8852B_RX_GAIN_2G_CCK	0x2d6
#define EFUSE_8852B_RX_GAIN_5G_LOW	0x2d8
#define EFUSE_8852B_RX_GAIN_5G_MID	0x2da
#define EFUSE_8852B_RX_GAIN_5G_HIGH	0x2dc
#define EFUSE_8852B_PCIE_MAC_ADDR	0x400

/* Physical addresses of the 8852B phycap fields (rtw8852b_common.c:271-432) */
#define PWR_K_CHK_OFFSET			0x5E9
#define PWR_K_CHK_VALUE				0xAA
#define TSSI_TRIM_CH_GROUP_NUM		8		// core.h:6925


//	#pragma mark - physical map (efuse.c:66-228)


/* rtw89_enable_otp_burst_mode() (efuse.c:66-72) */
static void
rtwx_enable_otp_burst_mode(struct rtwx_softc* sc, bool enable)
{
	if (enable)
		rtwx_write32_set(sc, R_AX_EFUSE_CTRL_1_V1, B_AX_EF_BURST);
	else
		rtwx_write32_clr(sc, R_AX_EFUSE_CTRL_1_V1, B_AX_EF_BURST);
}


/* rtw89_enable_efuse_pwr_cut_ddv() (efuse.c:74-91), 8852B */
static void
rtwx_enable_efuse_pwr_cut_ddv(struct rtwx_softc* sc)
{
	rtwx_write8_set(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);
	rtwx_write16_set(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B14);

	rtwx_delay(1000);

	rtwx_write16_set(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B15);
	rtwx_write16_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_ISO_EB2CORE);
	if (sc->sc_cv == CHIP_CAV)
		rtwx_enable_otp_burst_mode(sc, true);
}


/* rtw89_disable_efuse_pwr_cut_ddv() (efuse.c:93-111), 8852B */
static void
rtwx_disable_efuse_pwr_cut_ddv(struct rtwx_softc* sc)
{
	if (sc->sc_cv == CHIP_CAV)
		rtwx_enable_otp_burst_mode(sc, false);

	rtwx_write16_set(sc, R_AX_SYS_ISO_CTRL, B_AX_ISO_EB2CORE);
	rtwx_write16_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B15);

	rtwx_delay(1000);

	rtwx_write16_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B14);
	rtwx_write8_clr(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);
}


/*!	rtw89_dump_physical_efuse_map_ddv() (efuse.c:113-138). As in rtw89, a
	timeout returns without leaving the power cut mode; the caller retries.
*/
static status_t
rtwx_dump_physical_efuse_map_ddv(struct rtwx_softc* sc, uint8_t* map,
	uint32_t dumpAddress, uint32_t dumpSize)
{
	rtwx_enable_efuse_pwr_cut_ddv(sc);

	for (uint32_t address = dumpAddress;
			address < dumpAddress + dumpSize; address++) {
		uint32_t control = FIELD_PREP(B_AX_EF_ADDR_MASK, address);
		rtwx_write32(sc, R_AX_EFUSE_CTRL, control & ~B_AX_EF_RDY);

		status_t status = rtwx_poll32(sc, R_AX_EFUSE_CTRL, B_AX_EF_RDY,
			true, 1, 1000000, &control);
		if (status != B_OK)
			return status;

		*map++ = (uint8_t)(control & 0xff);
	}

	rtwx_disable_efuse_pwr_cut_ddv(sc);
	return B_OK;
}


/* rtw89_dump_physical_efuse_map_dav() (efuse.c:145-186) */
static status_t
rtwx_dump_physical_efuse_map_dav(struct rtwx_softc* sc, uint8_t* map,
	uint32_t dumpAddress, uint32_t dumpSize)
{
	for (uint32_t address = dumpAddress;
			address < dumpAddress + dumpSize; address++) {
		status_t status = rtwx_write_xtal_si(sc, XTAL_SI_CTRL, 0x40,
			FULL_BIT_MASK);
		if (status == B_OK) {
			status = rtwx_write_xtal_si(sc, XTAL_SI_LOW_ADDR,
				address & 0xff, XTAL_SI_LOW_ADDR_MASK);
		}
		if (status == B_OK) {
			status = rtwx_write_xtal_si(sc, XTAL_SI_CTRL, address >> 8,
				XTAL_SI_HIGH_ADDR_MASK);
		}
		if (status == B_OK) {
			status = rtwx_write_xtal_si(sc, XTAL_SI_CTRL, 0,
				XTAL_SI_MODE_SEL_MASK);
		}
		if (status != B_OK)
			return status;

		uint8_t value = 0;
		bigtime_t waited = 0;
		for (;;) {
			status = rtwx_read_xtal_si(sc, XTAL_SI_CTRL, &value);
			if (status == B_OK && (value & XTAL_SI_RDY) != 0)
				break;
			if (sc->sc_gone)
				return B_DEV_NOT_READY;
			if (waited >= 10000) {
				RTWX_LOG("efuse: failed to read dav efuse");
				return B_TIMED_OUT;
			}
			rtwx_delay(1);
			waited++;
		}

		status = rtwx_read_xtal_si(sc, XTAL_SI_READ_VAL, &value);
		if (status != B_OK)
			return status;
		*map++ = value;
	}
	return B_OK;
}


/*!	rtw89_dump_physical_efuse_map() (efuse.c:188-228). Switching the efuse
	bank is only done on the 8852A (efuse.c:42-64).
*/
static status_t
rtwx_dump_physical_efuse_map(struct rtwx_softc* sc, uint8_t* map,
	uint32_t dumpAddress, uint32_t dumpSize, bool dav)
{
	status_t status = B_ERROR;

	for (int retry = 0; retry < RTWX_EFUSE_RETRIES; retry++) {
		status = dav
			? rtwx_dump_physical_efuse_map_dav(sc, map, dumpAddress, dumpSize)
			: rtwx_dump_physical_efuse_map_ddv(sc, map, dumpAddress, dumpSize);
		if (status == B_OK || sc->sc_gone)
			return status;
		RTWX_LOG("efuse: dump (dav=%d) failed, retrying (%d)", dav, retry);
	}
	return status;
}


//	#pragma mark - logical map (efuse.c:230-279)


/*!	rtw89_dump_logical_efuse_map(). The physical map is a list of blocks,
	each a two-byte header (block index, word enable) followed by the
	enabled words; it ends at the first header byte that is 0xff. rtw89
	bounds both the main and the DAV map by the size of the main one; here
	each is bounded by its own size. Returns the number of physical bytes
	used in \a _used.
*/
static status_t
rtwx_dump_logical_efuse_map(const uint8_t* physicalMap, uint32_t physicalSize,
	uint8_t* logicalMap, uint32_t logicalSize, uint32_t* _used)
{
	uint32_t physical = RTWX_EFUSE_SEC_CTRL_SIZE;

	while (physical < physicalSize - RTWX_EFUSE_SEC_CTRL_SIZE) {
		uint8_t header1 = physicalMap[physical];
		uint8_t header2 = physicalMap[physical + 1];
		if (header1 == 0xff || header2 == 0xff)
			break;

		uint8_t block = ((header2 & 0xf0) >> 4) | ((header1 & 0x0f) << 4);
		uint8_t wordEnable = header2 & 0xf;
		physical += 2;

		for (int i = 0; i < 4; i++) {
			if ((wordEnable & BIT(i)) != 0)
				continue;

			uint32_t logical = (block << 3) + (i << 1);
			if (physical + 1 > physicalSize - RTWX_EFUSE_SEC_CTRL_SIZE - 1
				|| logical + 1 > logicalSize) {
				RTWX_LOG("efuse: block 0x%02x word %d does not fit (physical "
					"0x%x, logical 0x%x)", block, i, physical, logical);
				return B_BAD_DATA;
			}

			logicalMap[logical] = physicalMap[physical];
			logicalMap[logical + 1] = physicalMap[physical + 1];
			physical += 2;
		}
	}

	*_used = physical;
	return B_OK;
}


//	#pragma mark - 8852B logical map (rtw8852b_common.c:175-269)


static bool
rtwx_any_programmed(const uint8_t* data, size_t size)
{
	for (size_t i = 0; i < size; i++) {
		if (data[i] != 0xff)
			return true;
	}
	return false;
}


/*!	__rtw8852bx_read_efuse(): the PCIe MAC address, RFE type, crystal
	calibration and the presence of the TSSI and RX gain offsets.
*/
static void
rtwx_8852b_read_efuse(struct rtwx_softc* sc, const uint8_t* map)
{
	struct rtwx_efuse* efuse = &sc->sc_efuse;

	memcpy(efuse->addr, map + EFUSE_8852B_PCIE_MAC_ADDR, sizeof(efuse->addr));
	efuse->rfe_type = map[EFUSE_8852B_RFE_TYPE];
	efuse->xtal_cap = map[EFUSE_8852B_XTAL_K];
	efuse->thermal[0] = map[EFUSE_8852B_PATH_A_THERM];
	efuse->thermal[1] = map[EFUSE_8852B_PATH_B_THERM];

	// rtw8852bx_efuse_parsing_gain_offset() with _decode_efuse_gain()
	// (rtw8852b_common.c:206-239): per gain offset band, path A in the
	// high, path B in the low signed nibble; valid unless 0xff
	static const uint16_t kGainOffsets[RTWX_GAIN_OFFSET_NR] = {
		EFUSE_8852B_RX_GAIN_2G_CCK, EFUSE_8852B_RX_GAIN_2G_OFDM,
		EFUSE_8852B_RX_GAIN_5G_LOW, EFUSE_8852B_RX_GAIN_5G_MID,
		EFUSE_8852B_RX_GAIN_5G_HIGH,
	};
	struct rtwx_efuse_gain* gain = &sc->sc_efuse_gain;
	bool gainValid = false;
	for (size_t i = 0; i < nitems(kGainOffsets); i++) {
		uint8_t data = map[kGainOffsets[i]];
		gain->offset[0][i] = (int8_t)(data & 0xf0) >> 4;
		gain->offset[1][i] = (int8_t)(data << 4) >> 4;
		gainValid |= data != 0xff;
	}
	gain->offset_valid = gainValid;

	RTWX_LOG("efuse: MAC address %02x:%02x:%02x:%02x:%02x:%02x",
		efuse->addr[0], efuse->addr[1], efuse->addr[2], efuse->addr[3],
		efuse->addr[4], efuse->addr[5]);
	RTWX_LOG("efuse: RFE type %u, xtal cap 0x%02x, country code %c%c "
		"(0x%02x 0x%02x), eeprom version 0x%02x", efuse->rfe_type,
		efuse->xtal_cap, map[EFUSE_8852B_COUNTRY_CODE] >= 0x20
				&& map[EFUSE_8852B_COUNTRY_CODE] < 0x7f
			? map[EFUSE_8852B_COUNTRY_CODE] : '?',
		map[EFUSE_8852B_COUNTRY_CODE + 1] >= 0x20
				&& map[EFUSE_8852B_COUNTRY_CODE + 1] < 0x7f
			? map[EFUSE_8852B_COUNTRY_CODE + 1] : '?',
		map[EFUSE_8852B_COUNTRY_CODE], map[EFUSE_8852B_COUNTRY_CODE + 1],
		map[EFUSE_8852B_EEPROM_VERSION]);
	RTWX_LOG("efuse: thermal path A 0x%02x, path B 0x%02x; TSSI offsets "
		"path A %s, path B %s; RX gain offsets %s",
		map[EFUSE_8852B_PATH_A_THERM], map[EFUSE_8852B_PATH_B_THERM],
		rtwx_any_programmed(map + EFUSE_8852B_PATH_A_TSSI,
			EFUSE_8852B_TSSI_SIZE) ? "present" : "absent",
		rtwx_any_programmed(map + EFUSE_8852B_PATH_B_TSSI,
			EFUSE_8852B_TSSI_SIZE) ? "present" : "absent",
		gainValid ? "valid" : "absent");
}


static void
rtwx_hex_dump(const char* label, const uint8_t* data, size_t size)
{
	for (size_t offset = 0; offset < size; offset += 16) {
		char line[16 * 3 + 1];
		size_t length = 0;
		for (size_t i = offset; i < offset + 16 && i < size; i++)
			length += snprintf(line + length, sizeof(line) - length, " %02x",
				data[i]);
		RTWX_LOG("%s %04zx:%s", label, offset, line);
	}
}


/*!	rtw89_parse_efuse_map_ax() (efuse.c:281-348) with the 8852B sizes. */
status_t
rtwx_parse_efuse_map(struct rtwx_softc* sc)
{
	const uint32_t fullLogicalSize
		= RTWX_EFUSE_LOGICAL_SIZE + RTWX_EFUSE_DAV_LOGICAL_SIZE;
	status_t status = B_NO_MEMORY;
	uint32_t used = 0;
	uint32_t davUsed = 0;

	sc->sc_efuse.valid
		= (rtwx_read16(sc, R_AX_SYS_WL_EFUSE_CTRL) & B_AX_AUTOLOAD_SUS) != 0;
	if (!sc->sc_efuse.valid)
		RTWX_LOG("efuse: failed to check efuse autoload");

	uint8_t* physicalMap = (uint8_t*)malloc(RTWX_EFUSE_PHYSICAL_SIZE,
		M_DEVBUF, M_NOWAIT);
	uint8_t* logicalMap = (uint8_t*)malloc(fullLogicalSize, M_DEVBUF,
		M_NOWAIT);
	uint8_t* davPhysicalMap = (uint8_t*)malloc(RTWX_EFUSE_DAV_PHYSICAL_SIZE,
		M_DEVBUF, M_NOWAIT);
	uint8_t* davLogicalMap = logicalMap + RTWX_EFUSE_LOGICAL_SIZE;
	if (physicalMap == NULL || logicalMap == NULL || davPhysicalMap == NULL)
		goto out;

	status = rtwx_dump_physical_efuse_map(sc, physicalMap, 0,
		RTWX_EFUSE_PHYSICAL_SIZE, false);
	if (status != B_OK) {
		RTWX_LOG("efuse: failed to dump efuse physical map");
		goto out;
	}
	status = rtwx_dump_physical_efuse_map(sc, davPhysicalMap, 0,
		RTWX_EFUSE_DAV_PHYSICAL_SIZE, true);
	if (status != B_OK) {
		RTWX_LOG("efuse: failed to dump efuse dav physical map");
		goto out;
	}

	memset(logicalMap, 0xff, fullLogicalSize);
	status = rtwx_dump_logical_efuse_map(physicalMap,
		RTWX_EFUSE_PHYSICAL_SIZE, logicalMap, RTWX_EFUSE_LOGICAL_SIZE, &used);
	if (status != B_OK) {
		RTWX_LOG("efuse: failed to dump efuse logical map");
		goto out;
	}
	status = rtwx_dump_logical_efuse_map(davPhysicalMap,
		RTWX_EFUSE_DAV_PHYSICAL_SIZE, davLogicalMap,
		RTWX_EFUSE_DAV_LOGICAL_SIZE, &davUsed);
	if (status != B_OK) {
		RTWX_LOG("efuse: failed to dump efuse dav logical map");
		goto out;
	}

	RTWX_LOG("efuse: autoload %s; physical map %u of %u bytes used, dav "
		"%u of %u; logical map %u + %u bytes",
		sc->sc_efuse.valid ? "done" : "NOT done", used,
		RTWX_EFUSE_PHYSICAL_SIZE, davUsed, RTWX_EFUSE_DAV_PHYSICAL_SIZE,
		RTWX_EFUSE_LOGICAL_SIZE, RTWX_EFUSE_DAV_LOGICAL_SIZE);
	rtwx_hex_dump("efuse", logicalMap, fullLogicalSize);

	if (!rtwx_any_programmed(logicalMap, RTWX_EFUSE_LOGICAL_SIZE)) {
		RTWX_LOG("efuse: the logical map is blank (all 0xff)");
		status = B_BAD_DATA;
		goto out;
	}

	rtwx_8852b_read_efuse(sc, logicalMap);

out:
	free(davPhysicalMap, M_DEVBUF, RTWX_EFUSE_DAV_PHYSICAL_SIZE);
	free(logicalMap, M_DEVBUF, fullLogicalSize);
	free(physicalMap, M_DEVBUF, RTWX_EFUSE_PHYSICAL_SIZE);
	return status;
}


//	#pragma mark - phycap (efuse.c:350-381, rtw8852b_common.c:271-442)


/*!	rtw89_parse_phycap_map_ax() and __rtw8852bx_read_phycap(): the power
	calibration flag, thermal, PA bias and TSSI trims and the gain
	compensation, read from the physical map at 0x580.
*/
status_t
rtwx_parse_phycap_map(struct rtwx_softc* sc)
{
	uint8_t map[RTWX_EFUSE_PHYCAP_SIZE];
	const uint32_t base = RTWX_EFUSE_PHYCAP_ADDR;

	status_t status = rtwx_dump_physical_efuse_map(sc, map, base,
		RTWX_EFUSE_PHYCAP_SIZE, false);
	if (status != B_OK) {
		RTWX_LOG("efuse: failed to dump phycap map");
		return status;
	}

	// rtw8852bx_phycap_parsing_power_cal()
	sc->sc_efuse.power_k_valid = map[PWR_K_CHK_OFFSET - base] == PWR_K_CHK_VALUE;

	// rtw8852bx_phycap_parsing_tssi(): addresses run downwards
	static const uint32_t kTssiTrim[2] = { 0x5D6, 0x5AB };
	bool tssiTrim = false;
	for (int path = 0; path < 2; path++) {
		for (int j = 0; j < TSSI_TRIM_CH_GROUP_NUM; j++)
			tssiTrim |= map[kTssiTrim[path] - base - j] != 0xff;
	}

	// rtw8852bx_phycap_parsing_thermal_trim(), _pa_bias_trim()
	static const uint32_t kThermalTrim[2] = { 0x5DF, 0x5DC };
	static const uint32_t kPaBiasTrim[2] = { 0x5DE, 0x5DB };
	struct rtwx_power_trim* trim = &sc->sc_pwr_trim;
	for (int path = 0; path < 2; path++) {
		trim->thermal_trim[path] = map[kThermalTrim[path] - base];
		trim->pa_bias_trim[path] = map[kPaBiasTrim[path] - base];
		trim->pg_thermal_trim |= trim->thermal_trim[path] != 0xff;
		trim->pg_pa_bias_trim |= trim->pa_bias_trim[path] != 0xff;
	}

	// rtw8852bx_phycap_parsing_gain_comp() (rtw8852b_common.c:409-432):
	// per path and subband (2G, 5G band 1, unused, 3, 4), the low signed
	// nibble
	static const uint32_t kGainComp[2][RTWX_SUBBAND_2GHZ_5GHZ_NR] = {
		{ 0x5BB, 0x5BA, 0, 0x5B9, 0x5B8 },
		{ 0x590, 0x58F, 0, 0x58E, 0x58D },
	};
	struct rtwx_efuse_gain* gain = &sc->sc_efuse_gain;
	bool gainComp = false;
	for (int path = 0; path < 2; path++) {
		for (int i = 0; i < RTWX_SUBBAND_2GHZ_5GHZ_NR; i++) {
			if (kGainComp[path][i] == 0)
				continue;
			uint8_t data = map[kGainComp[path][i] - base];
			gain->comp[path][i] = (int8_t)(data << 4) >> 4;
			gainComp |= data != 0xff;
		}
	}
	gain->comp_valid = gainComp;

	RTWX_LOG("efuse: power calibration %s (0x%02x at 0x%x), efuse cv 0x%x "
		"(0x%02x at 0x%x)", sc->sc_efuse.power_k_valid ? "valid" : "absent",
		map[PWR_K_CHK_OFFSET - base], PWR_K_CHK_OFFSET,
		FIELD_GET(EF_CV_MASK, map[EF_FV_OFSET - base]),
		map[EF_FV_OFSET - base], EF_FV_OFSET);
	RTWX_LOG("efuse: thermal trim path A 0x%02x, path B 0x%02x; PA bias trim "
		"path A 0x%02x, path B 0x%02x (0xff: not programmed)",
		map[kThermalTrim[0] - base], map[kThermalTrim[1] - base],
		map[kPaBiasTrim[0] - base], map[kPaBiasTrim[1] - base]);
	RTWX_LOG("efuse: TSSI trim %s, gain compensation %s",
		tssiTrim ? "programmed" : "not programmed",
		gainComp ? "programmed" : "not programmed");
	return B_OK;
}


//	#pragma mark - secure boot (efuse.c:400-521)


/*!	rtw89_efuse_recognize_mss_info_v1(): whether the device type is one
	that rtw89 knows.
*/
static bool
rtwx_efuse_mss_v1(uint8_t b1, uint8_t b2)
{
	if (b1 == 0xFF && b2 == 0x6E)
		return true;	// 8852B special case, "nonlin inbox non-cob"

	switch (FIELD_GET(EFUSE_B1_MSSDEVTYPE_MASK, b1)) {
		case 0xF:	// MSS_DEV_TYPE_FWSEC_DEF
		case 0xC:	// MSS_DEV_TYPE_FWSEC_WINLIN_INBOX
		case 0xA:	// MSS_DEV_TYPE_FWSEC_NONLIN_INBOX_NON_COB
		case 0x9:	// MSS_DEV_TYPE_FWSEC_NONLIN_INBOX_COB
		case 0x6:	// MSS_DEV_TYPE_FWSEC_NONWIN_INBOX
			return true;
		default:
			return false;
	}
}


/*!	rtw89_efuse_recognize_mss_index_v0(): externalPN, customer and serial
	number must match one of the two OTP key infos {0,0,0}, {0,1,1}.
*/
static bool
rtwx_efuse_mss_v0(uint8_t b1, uint8_t b2)
{
	uint8_t externalPN = 0xFF - FIELD_GET(EFUSE_B1_EXTERNALPN_MASK, b1);
	uint8_t customer = 0xF - FIELD_GET(EFUSE_B2_CUSTOMER_MASK, b2);
	uint8_t serialNum = 0x7 - FIELD_GET(EFUSE_B2_SERIALNUM_MASK, b2);

	return externalPN == 0 && customer == serialNum && customer <= 1;
}


/*!	rtw89_efuse_read_fw_secure_ax(): whether the firmware download must use
	secure boot (risk R12 in the design), which stage 1c does not support.
*/
status_t
rtwx_efuse_read_fw_secure(struct rtwx_softc* sc)
{
	uint8_t map[2];
	status_t status = rtwx_dump_physical_efuse_map(sc, map,
		EFUSE_EXTERNALPN_ADDR_AX, sizeof(map), false);
	if (status != B_OK) {
		RTWX_LOG("efuse: failed to dump secsel map");
		return status;
	}

	bool v0 = false;
	bool v1 = false;
	if (map[0] != 0xFF || map[1] != 0xFF) {
		v0 = rtwx_efuse_mss_v0(map[0], map[1]);
		v1 = rtwx_efuse_mss_v1(map[0], map[1]);
	}
	sc->sc_efuse.secure_boot = v0 || v1;
	RTWX_LOG("efuse: security bytes 0x%02x 0x%02x at 0x%x: secure boot %s "
		"(v0 %d, v1 %d)", map[0], map[1], EFUSE_EXTERNALPN_ADDR_AX,
		v0 || v1 ? "YES" : "no", v0, v1);
	return B_OK;
}
