/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The RF part of the RTL8852B: register access over software SI or the
 * direct window, the radio tables of the firmware elements with the copy
 * the firmware gets over H2C, and the thermal meter. Ported from Linux
 * v7.3.9 (commit d88db0afbbce) drivers/net/wireless/realtek/rtw89: phy.c,
 * phy.h, fw.h, rtw8852b.c and rtw8852b_common.c. Those files are licensed
 * GPL-2.0 OR BSD-3-Clause; they are used here under BSD-3-Clause. The
 * comments give the file and line each function comes from.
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


/* The RF register copy rtw89 sends to the firmware (fw.h:4663-4668) */
#define RTW89_H2C_RF_PAGE_SIZE		500
#define RTW89_H2C_RF_PAGE_NUM		3

#define RTWX_SWSI_TIMEOUT			30		// us, phy.c:950, 1147

/* rf_base_addr of the 8852B (rtw8852b.c:970) */
static const uint32_t kRfBaseAddress[RTWX_RF_PATH_NUM] = { 0xe000, 0xf000 };


//	#pragma mark - RF register access (phy.c:922-1210)


/*!	rtw89_phy_check_swsi_busy() (phy.c:922-926) polled every 1 us for up to
	30 us, as rtw89 does before a software SI access. BB reads do not check
	for a device that is gone; a timeout with all ones does, so that a
	radio table stops instead of timing out on every entry.
*/
static status_t
rtwx_rf_wait_swsi_idle(struct rtwx_softc* sc)
{
	for (bigtime_t waited = 0;; waited++) {
		uint32_t value = rtwx_phy_read32(sc, R_SWSI_V1);
		if ((value & (B_SWSI_W_BUSY_V1 | B_SWSI_R_BUSY_V1)) == 0)
			return B_OK;
		if (waited >= RTWX_SWSI_TIMEOUT) {
			rtwx_check_gone(sc, R_SWSI_V1 + RTW89_PHY_CR_BASE, value);
			return sc->sc_gone ? B_DEV_NOT_READY : B_TIMED_OUT;
		}
		rtwx_delay(1);
	}
}


/*!	rtw89_phy_read_rf() (phy.c:928-947): the direct window of the path,
	four bytes per RF register.
*/
static uint32_t
rtwx_rf_read_direct(struct rtwx_softc* sc, uint8_t path, uint32_t addr,
	uint32_t mask)
{
	uint32_t direct = kRfBaseAddress[path] + ((addr & 0xff) << 2);
	return rtwx_phy_read32_mask(sc, direct, mask & RFREG_MASK);
}


/* rtw89_phy_read_rf_a() (phy.c:949-982): software SI */
static uint32_t
rtwx_rf_read_si(struct rtwx_softc* sc, uint8_t path, uint32_t addr,
	uint32_t mask)
{
	if (rtwx_rf_wait_swsi_idle(sc) != B_OK) {
		RTWX_LOG("rf: read rf busy swsi");
		return INV_RF_DATA;
	}

	rtwx_phy_write32_mask(sc, R_SWSI_READ_ADDR_V1, B_SWSI_READ_ADDR_V1,
		FIELD_PREP(B_SWSI_READ_ADDR_PATH_V1, path)
			| FIELD_PREP(B_SWSI_READ_ADDR_ADDR_V1, addr));
	rtwx_delay(2);

	for (bigtime_t waited = 0;; waited++) {
		if (rtwx_phy_read32_mask(sc, R_SWSI_V1, B_SWSI_R_DATA_DONE_V1) != 0)
			break;
		if (waited >= RTWX_SWSI_TIMEOUT) {
			RTWX_LOG("rf: read swsi busy");
			return INV_RF_DATA;
		}
		rtwx_delay(1);
	}
	return rtwx_phy_read32_mask(sc, R_SWSI_V1, mask & RFREG_MASK);
}


/*!	rtw89_phy_read_rf_v1() (phy.c:984-999), the read_rf of the 8852B
	(rtw8852b.c:853): addresses with RTW89_RF_ADDR_ADSEL_MASK through the
	direct window, the others through software SI. Returns the field of
	\a mask, or INV_RF_DATA.
*/
uint32_t
rtwx_rf_read(struct rtwx_softc* sc, uint8_t path, uint32_t addr, uint32_t mask)
{
	if (path >= RTWX_RF_PATH_NUM)
		return INV_RF_DATA;
	if ((addr & RTW89_RF_ADDR_ADSEL_MASK) != 0)
		return rtwx_rf_read_direct(sc, path, addr, mask);
	return rtwx_rf_read_si(sc, path, addr, mask);
}


/* rtw89_phy_write_rf() (phy.c:1102-1124): direct window, then 1 us */
static bool
rtwx_rf_write_direct(struct rtwx_softc* sc, uint8_t path, uint32_t addr,
	uint32_t mask, uint32_t data)
{
	uint32_t direct = kRfBaseAddress[path] + ((addr & 0xff) << 2);
	rtwx_phy_write32_mask(sc, direct, mask & RFREG_MASK, data);
	rtwx_delay(1);
	return true;
}


/*!	rtw89_phy_write_rf_a() (phy.c:1126-1163): software SI; a partial mask
	goes to the bit mask register.
*/
static bool
rtwx_rf_write_si(struct rtwx_softc* sc, uint8_t path, uint32_t addr,
	uint32_t mask, uint32_t data)
{
	if (rtwx_rf_wait_swsi_idle(sc) != B_OK)
		return false;

	data &= RFREG_MASK;
	mask &= RFREG_MASK;

	bool maskEnable = false;
	if (mask != RFREG_MASK) {
		maskEnable = true;
		rtwx_phy_write32_mask(sc, R_SWSI_BIT_MASK_V1, RFREG_MASK, mask);
		data = (data << __builtin_ctz(mask)) & RFREG_MASK;
	}

	rtwx_phy_write32_mask(sc, R_SWSI_DATA_V1, MASKDWORD,
		(maskEnable ? B_SWSI_DATA_BIT_MASK_EN_V1 : 0)
			| FIELD_PREP(B_SWSI_DATA_PATH_V1, path)
			| FIELD_PREP(B_SWSI_DATA_ADDR_V1, addr)
			| FIELD_PREP(B_SWSI_DATA_VAL_V1, data));
	return true;
}


/* rtw89_phy_write_rf_v1() (phy.c:1190-1205), the write_rf of the 8852B */
bool
rtwx_rf_write(struct rtwx_softc* sc, uint8_t path, uint32_t addr,
	uint32_t mask, uint32_t data)
{
	if (path >= RTWX_RF_PATH_NUM)
		return false;
	if ((addr & RTW89_RF_ADDR_ADSEL_MASK) != 0)
		return rtwx_rf_write_direct(sc, path, addr, mask, data);
	return rtwx_rf_write_si(sc, path, addr, mask, data);
}


//	#pragma mark - radio tables (phy.c:1624-1731, 2005-2039)


/*!	struct rtw89_fw_h2c_rf_reg_info (fw.h:4665-4669): the RF registers from
	0x100 up that the radio table writes, kept for the firmware.
*/
struct rtwx_rf_reg_info {
	uint32_t	data[RTW89_H2C_RF_PAGE_NUM * RTW89_H2C_RF_PAGE_SIZE];
	uint32_t	count;
	uint32_t	dropped;
};


/*!	rtw89_phy_config_rf_reg_v1() (phy.c:1713-1731) with
	rtw89_phy_cofig_rf_reg_store() (phy.c:1624-1640): 0xfe is a 50 ms delay
	(the other flow addresses are not special in v1); every other entry is
	written with the full mask, and from address 0x100 up kept for the
	firmware as (address << 20) | data. The last value written to the
	channel register is kept for the readback.
*/
static void
rtwx_rf_config_rf_reg_v1(struct rtwx_softc* sc, uint32_t addr, uint32_t data,
	uint8_t path, void* context, struct rtwx_table_stats* stats)
{
	struct rtwx_rf_reg_info* info = (struct rtwx_rf_reg_info*)context;

	if (addr == 0xfe) {
		rtwx_delay(50000);
		stats->delays++;
		stats->delay_us += 50000;
		return;
	}

	if (!rtwx_rf_write(sc, path, addr, RFREG_MASK, data)) {
		if (stats->errors++ == 0)
			RTWX_LOG("rf: write rf busy swsi (path %u, 0x%x)", path, addr);
	}
	if ((addr & 0xff) == RR_CFGCH) {
		sc->sc_rf_cfgch[path] = data & RFREG_MASK;
		sc->sc_rf_cfgch_set[path] = true;
	}

	if (addr < 0x100)
		return;
	if (info->count >= RTW89_H2C_RF_PAGE_NUM * RTW89_H2C_RF_PAGE_SIZE) {
		info->dropped++;
		return;
	}
	info->data[info->count++] = htole32((addr << 20) | data);
}


/*!	One path of rtw89_phy_init_rf_reg(rtwdev, false) (phy.c:2005-2039): the
	radio table with rtw89_phy_config_rf_reg_v1() (fw.c:1191-1196), then
	rtw89_phy_config_rf_reg_fw() (phy.c:1642-1670), which sends what was
	kept in pages of 500 registers, unless it is more than three pages;
	then rtw89 warns ("rf path %d reg h2c config failed") and sends none.
*/
status_t
rtwx_phy_init_rf_reg(struct rtwx_softc* sc, uint8_t path)
{
	static const char* const kNames[RTWX_RF_PATH_NUM]
		= { "RADIO_A", "RADIO_B" };

	struct rtwx_rf_reg_info* info = (struct rtwx_rf_reg_info*)malloc(
		sizeof(*info), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (info == NULL)
		return B_NO_MEMORY;

	struct rtwx_table_stats stats;
	bigtime_t start = system_time();
	const struct rtwx_phy_table* table = &sc->sc_rf_table[path];
	status_t status = rtwx_phy_init_reg(sc, table, kNames[path],
		rtwx_rf_config_rf_reg_v1, info, &stats);
	rtwx_phy_log_table(kNames[path], &stats, start);
	if (status == B_OK && stats.errors != 0)
		status = B_IO_ERROR;

	uint32_t pages = 0;
	if (status == B_OK && info->dropped != 0) {
		RTWX_LOG("rf: RF parameters exceed size: path %u, %u + %u registers; "
			"rf path %u reg h2c config failed (as in rtw89, none sent)",
			table->rf_path, info->count, info->dropped, table->rf_path);
	} else if (status == B_OK) {
		for (uint32_t done = 0; done < info->count;
				done += RTW89_H2C_RF_PAGE_SIZE) {
			uint32_t count = min_c(info->count - done, RTW89_H2C_RF_PAGE_SIZE);
			status = rtwx_fw_h2c_rf_reg(sc, table->rf_path, pages,
				info->data + done, count);
			if (status != B_OK)
				break;
			pages++;
		}
	}
	RTWX_LOG("rf: %s: %u registers kept for the firmware, sent in %u H2C "
		"pages", kNames[path], info->count, pages);

	free(info, M_DEVBUF, sizeof(*info));
	return status;
}


//	#pragma mark - checks


/*!	Reads back, on each path, the channel register over software SI and
	through the direct window, and compares it to the last value the radio
	table wrote there (for RFE type 1, cut B: 0x01001, through the direct
	window); and the mode register. A path fails the check if the software
	SI read times out or neither read matches.
*/
status_t
rtwx_rf_readback(struct rtwx_softc* sc)
{
	status_t status = B_OK;

	for (uint8_t path = 0; path < RTWX_RF_PATH_NUM; path++) {
		uint32_t si = rtwx_rf_read(sc, path, RR_CFGCH, RFREG_MASK);
		uint32_t direct = rtwx_rf_read(sc, path,
			RR_CFGCH | RTW89_RF_ADDR_ADSEL_MASK, RFREG_MASK);
		uint32_t mode = rtwx_rf_read(sc, path, RR_MOD, RFREG_MASK);
		bool match = sc->sc_rf_cfgch_set[path]
			&& (si == sc->sc_rf_cfgch[path] || direct == sc->sc_rf_cfgch[path]);

		RTWX_LOG("rf: path %c: RR_CFGCH 0x%05x over SI, 0x%05x direct, table "
			"wrote 0x%05x%s -> %s; RR_MOD 0x%05x (mode %u)", 'A' + path, si,
			direct, sc->sc_rf_cfgch[path],
			sc->sc_rf_cfgch_set[path] ? "" : " (never)",
			match ? "match" : "MISMATCH", mode,
			mode == INV_RF_DATA ? 0 : FIELD_GET(RR_MOD_MASK, mode));
		if (si == INV_RF_DATA || !match)
			status = B_IO_ERROR;
	}
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	return status;
}


/*!	__rtw8852bx_get_thermal() (rtw8852b_common.c:1769-1784) without TSSI
	mode: trigger the thermal meter, wait 200 us, read the 6-bit value.
	rtw89 has no conversion to degrees; the efuse holds the value
	calibrated at the factory, so the difference is logged as well.
*/
status_t
rtwx_rf_read_thermal(struct rtwx_softc* sc)
{
	uint32_t values[RTWX_RF_PATH_NUM];

	for (uint8_t path = 0; path < RTWX_RF_PATH_NUM; path++) {
		rtwx_rf_write(sc, path, RR_TM, RR_TM_TRI, 0x1);
		rtwx_rf_write(sc, path, RR_TM, RR_TM_TRI, 0x0);
		rtwx_rf_write(sc, path, RR_TM, RR_TM_TRI, 0x1);
		rtwx_delay(200);
		values[path] = rtwx_rf_read(sc, path, RR_TM, RR_TM_VAL);
	}

	RTWX_LOG("thermal: path A %u (efuse 0x%02x, delta %d), path B %u (efuse "
		"0x%02x, delta %d)", values[0], sc->sc_efuse.thermal[0],
		(int)values[0] - (int)sc->sc_efuse.thermal[0], values[1],
		sc->sc_efuse.thermal[1],
		(int)values[1] - (int)sc->sc_efuse.thermal[1]);
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	if (values[0] == INV_RF_DATA || values[1] == INV_RF_DATA)
		return B_IO_ERROR;
	return B_OK;
}
