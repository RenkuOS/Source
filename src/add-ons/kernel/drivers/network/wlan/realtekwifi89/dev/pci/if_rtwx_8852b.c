/*
 * Copyright(c) 2019-2022  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Register access helpers, XTAL SI access, chip version, the MAC power
 * switch and the BB/RF enable of the RTL8852B, ported from Linux v7.3.9
 * (commit d88db0afbbce) drivers/net/wireless/realtek/rtw89: core.h, core.c,
 * pci.c, mac.c, rtw8852b.c and rtw8852b_common.c. Those files are licensed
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


//	#pragma mark - register access (core.h:8131-8245, pci.c:1998-2054)


/*!	rtw89_pci_ops_read32(): registers of the CMAC block read back dead
	while its clocks are gated; rtw89 then enables them and reads again
	(pci.c:1998-2054).
*/
uint32_t
rtwx_mac_read32(struct rtwx_softc* sc, uint32_t reg)
{
	uint32_t value = rtwx_read32(sc, reg);
	if (reg < R_AX_CMAC_REG_START || reg > R_AX_CMAC_REG_END)
		return value;

	for (int count = 0; value == RTW89_R32_DEAD; count++) {
		if (count >= MAC_REG_POOL_COUNT) {
			RTWX_LOG("register 0x%04x stays 0x%08x", reg, value);
			return RTW89_R32_DEAD;
		}
		rtwx_write32(sc, R_AX_CK_EN, B_AX_CMAC_ALLCKEN);
		value = rtwx_read32(sc, reg);
	}
	return value;
}


uint32_t
rtwx_read32_mask(struct rtwx_softc* sc, uint32_t reg, uint32_t mask)
{
	return FIELD_GET(mask, rtwx_mac_read32(sc, reg));
}


void
rtwx_write32_set(struct rtwx_softc* sc, uint32_t reg, uint32_t bits)
{
	rtwx_write32(sc, reg, rtwx_mac_read32(sc, reg) | bits);
}


void
rtwx_write32_clr(struct rtwx_softc* sc, uint32_t reg, uint32_t bits)
{
	rtwx_write32(sc, reg, rtwx_mac_read32(sc, reg) & ~bits);
}


void
rtwx_write32_mask(struct rtwx_softc* sc, uint32_t reg, uint32_t mask,
	uint32_t data)
{
	uint32_t value = rtwx_mac_read32(sc, reg);
	rtwx_write32(sc, reg, (value & ~mask) | FIELD_PREP(mask, data));
}


void
rtwx_write16_set(struct rtwx_softc* sc, uint32_t reg, uint16_t bits)
{
	rtwx_write16(sc, reg, rtwx_read16(sc, reg) | bits);
}


void
rtwx_write16_clr(struct rtwx_softc* sc, uint32_t reg, uint16_t bits)
{
	rtwx_write16(sc, reg, rtwx_read16(sc, reg) & ~bits);
}


void
rtwx_write8_set(struct rtwx_softc* sc, uint32_t reg, uint8_t bits)
{
	rtwx_write8(sc, reg, rtwx_read8(sc, reg) | bits);
}


void
rtwx_write8_clr(struct rtwx_softc* sc, uint32_t reg, uint8_t bits)
{
	rtwx_write8(sc, reg, rtwx_read8(sc, reg) & ~bits);
}


/* rtw89_write16_mask() (core.h:8238-8249) */
void
rtwx_write16_mask(struct rtwx_softc* sc, uint32_t reg, uint16_t mask,
	uint16_t data)
{
	uint16_t value = rtwx_read16(sc, reg);
	rtwx_write16(sc, reg, (value & ~mask) | FIELD_PREP(mask, data));
}


/* rtw89_write8_mask() (core.h:8252-8263) */
void
rtwx_write8_mask(struct rtwx_softc* sc, uint32_t reg, uint8_t mask,
	uint8_t data)
{
	uint8_t value = rtwx_read8(sc, reg);
	rtwx_write8(sc, reg, (value & ~mask) | FIELD_PREP(mask, data));
}


/*!	read_poll_timeout() on a 32-bit register: polls until the bits in
	\a mask are all set (\a set) or all clear. On a timeout the last value
	is logged.
*/
status_t
rtwx_poll32(struct rtwx_softc* sc, uint32_t reg, uint32_t mask, bool set,
	bigtime_t interval, bigtime_t timeout, uint32_t* _value)
{
	bigtime_t waited = 0;
	uint32_t value;

	for (;;) {
		value = rtwx_read32(sc, reg);
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (set ? (value & mask) == mask : (value & mask) == 0)
			break;
		if (waited >= timeout) {
			RTWX_LOG("timeout: register 0x%04x is 0x%08x, waited for bits "
				"0x%08x to be %s", reg, value, mask, set ? "set" : "clear");
			return B_TIMED_OUT;
		}
		rtwx_delay(interval);
		waited += interval;
	}
	if (_value != NULL)
		*_value = value;
	return B_OK;
}


//	#pragma mark - XTAL SI (mac.c:7195-7255)


status_t
rtwx_write_xtal_si(struct rtwx_softc* sc, uint8_t offset, uint8_t value,
	uint8_t mask)
{
	uint32_t command = FIELD_PREP(B_AX_WL_XTAL_SI_ADDR_MASK, offset)
		| FIELD_PREP(B_AX_WL_XTAL_SI_DATA_MASK, value)
		| FIELD_PREP(B_AX_WL_XTAL_SI_BITMASK_MASK, mask)
		| FIELD_PREP(B_AX_WL_XTAL_SI_MODE_MASK, XTAL_SI_NORMAL_WRITE)
		| B_AX_WL_XTAL_SI_CMD_POLL;
	rtwx_write32(sc, R_AX_WLAN_XTAL_SI_CTRL, command);

	uint32_t result;
	status_t status = rtwx_poll32(sc, R_AX_WLAN_XTAL_SI_CTRL,
		B_AX_WL_XTAL_SI_CMD_POLL, false, 50, 50000, &result);
	if (status != B_OK) {
		RTWX_LOG("xtal si not ready (write): offset 0x%x value 0x%x mask 0x%x",
			offset, value, mask);
		return status;
	}

	if (FIELD_GET(B_AX_WL_XTAL_SI_ADDR_MASK, result) != offset
		|| FIELD_GET(B_AX_WL_XTAL_SI_DATA_MASK, result) != value) {
		RTWX_LOG("xtal si write: offset 0x%x value 0x%x, poll 0x%08x", offset,
			value, result);
	}
	return B_OK;
}


status_t
rtwx_read_xtal_si(struct rtwx_softc* sc, uint8_t offset, uint8_t* _value)
{
	uint32_t command = FIELD_PREP(B_AX_WL_XTAL_SI_ADDR_MASK, offset)
		| FIELD_PREP(B_AX_WL_XTAL_SI_MODE_MASK, XTAL_SI_NORMAL_READ)
		| B_AX_WL_XTAL_SI_CMD_POLL;
	rtwx_write32(sc, R_AX_WLAN_XTAL_SI_CTRL, command);

	uint32_t result;
	status_t status = rtwx_poll32(sc, R_AX_WLAN_XTAL_SI_CTRL,
		B_AX_WL_XTAL_SI_CMD_POLL, false, 50, 50000, &result);
	if (status != B_OK) {
		RTWX_LOG("xtal si not ready (read): offset 0x%x", offset);
		return status;
	}

	if (FIELD_GET(B_AX_WL_XTAL_SI_ADDR_MASK, result) != offset)
		RTWX_LOG("xtal si read: offset 0x%x, poll 0x%08x", offset, result);
	*_value = FIELD_GET(B_AX_WL_XTAL_SI_DATA_MASK, result);
	return B_OK;
}


//	#pragma mark - chip version (core.c:7112-7140)


/*!	rtw89_read_chip_ver() for the 8852B: the cut version from SYS_CFG1 and,
	since the 8852B is an "885xb", that of the analog die through XTAL SI.
*/
status_t
rtwx_read_chip_ver(struct rtwx_softc* sc)
{
	sc->sc_cv = rtwx_read32_mask(sc, R_AX_SYS_CFG1, B_AX_CHIP_VER_MASK);

	uint8_t value;
	status_t status = rtwx_read_xtal_si(sc, XTAL_SI_CV, &value);
	if (status != B_OK)
		return status;
	sc->sc_acv = FIELD_GET(XTAL_SI_ACV_MASK, value);
	return B_OK;
}


//	#pragma mark - power on and off (rtw8852b.c:356-588)


/* rtw8852b_pwr_sps_ana() */
static void
rtwx_8852b_pwr_sps_ana(struct rtwx_softc* sc)
{
	if (sc->sc_efuse.rfe_type == 0x5)
		rtwx_write16(sc, R_AX_SPS_ANA_ON_CTRL2, RTL8852B_RFE_05_SPS_ANA);
}


/* rtw8852b_pwr_sps_dig_off() */
static void
rtwx_8852b_pwr_sps_dig_off(struct rtwx_softc* sc)
{
	if (sc->sc_efuse.rfe_type == 0x5) {
		rtwx_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0, B_AX_C1_L1_MASK, 0x1);
		rtwx_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0, B_AX_C2_L1_MASK, 0x1);
		rtwx_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0, B_AX_C3_L1_MASK, 0x2);
		rtwx_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0, B_AX_R1_L1_MASK, 0x1);
	} else {
		rtwx_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0, B_AX_C1_L1_MASK, 0x1);
		rtwx_write32_mask(sc, R_AX_SPS_DIG_OFF_CTRL0, B_AX_C3_L1_MASK, 0x3);
	}
}


#define CHECK(expression) \
	do { \
		status_t _status = (expression); \
		if (_status != B_OK) \
			return _status; \
		if (sc->sc_gone) \
			return B_DEV_NOT_READY; \
	} while (false)


/*!	rtw8852b_pwr_on_func() (rtw8852b.c:385-512). The voltage trim between
	the isolation release and the function enable (rtw8852b.c:482-492)
	needs a parsed efuse with power_k_valid unset; at probe the efuse is
	not parsed yet ("!rtwdev->efuse.valid"), so rtw89 always skips it there
	and so does this probe.
*/
static status_t
rtwx_8852b_pwr_on_func(struct rtwx_softc* sc)
{
	rtwx_8852b_pwr_sps_ana(sc);

	rtwx_write32_clr(sc, R_AX_SYS_PW_CTRL,
		B_AX_AFSM_WLSUS_EN | B_AX_AFSM_PCIE_SUS_EN);
	rtwx_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_DIS_WLBT_PDNSUSEN_SOPC);
	rtwx_write32_set(sc, R_AX_WLLPS_CTRL, B_AX_DIS_WLBT_LPSEN_LOPC);
	rtwx_write32_clr(sc, R_AX_SYS_PW_CTRL, B_AX_APDM_HPDN);
	rtwx_write32_clr(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_SWLPS);

	CHECK(rtwx_poll32(sc, R_AX_SYS_PW_CTRL, B_AX_RDY_SYSPWR, true, 1000,
		20000, NULL));

	rtwx_write32_set(sc, R_AX_AFE_LDO_CTRL, B_AX_AON_OFF_PC_EN);
	CHECK(rtwx_poll32(sc, R_AX_AFE_LDO_CTRL, B_AX_AON_OFF_PC_EN, true, 1000,
		20000, NULL));

	rtwx_8852b_pwr_sps_dig_off(sc);
	rtwx_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_EN_WLON);
	rtwx_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_APFN_ONMAC);

	CHECK(rtwx_poll32(sc, R_AX_SYS_PW_CTRL, B_AX_APFN_ONMAC, false, 1000,
		20000, NULL));

	rtwx_write8_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwx_write8_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwx_write8_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwx_write8_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);

	rtwx_write8_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwx_write32_clr(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_CALIB_EN_V1);

	rtwx_write32_set(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
		B_AX_SYM_PADPDN_WL_PTA_1P3);

	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_GND_SHDN_WL,
		XTAL_SI_GND_SHDN_WL));

	rtwx_write32_set(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
		B_AX_SYM_PADPDN_WL_RFC_1P3);

	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_SHDN_WL,
		XTAL_SI_SHDN_WL));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_OFF_WEI,
		XTAL_SI_OFF_WEI));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_OFF_EI,
		XTAL_SI_OFF_EI));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_RFC2RF));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_PON_WEI,
		XTAL_SI_PON_WEI));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_PON_EI,
		XTAL_SI_PON_EI));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_SRAM2RFC));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_SRAM_CTRL, 0, XTAL_SI_SRAM_DIS));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_XTAL_XMD_2, 0, XTAL_SI_LDO_LPS));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_XTAL_XMD_4, 0, XTAL_SI_LPS_CAP));

	rtwx_write32_set(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);
	rtwx_write32_set(sc, R_AX_SYS_ISO_CTRL, B_AX_ISO_EB2CORE);
	rtwx_write32_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B15);

	rtwx_delay(1000);

	rtwx_write32_clr(sc, R_AX_SYS_ISO_CTRL, B_AX_PWC_EV2EF_B14);
	rtwx_write32_clr(sc, R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);

	rtwx_write32_set(sc, R_AX_DMAC_FUNC_EN,
		B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN | B_AX_MPDU_PROC_EN
			| B_AX_WD_RLS_EN | B_AX_DLE_WDE_EN | B_AX_TXPKT_CTRL_EN
			| B_AX_STA_SCH_EN | B_AX_DLE_PLE_EN | B_AX_PKT_BUF_EN
			| B_AX_DMAC_TBL_EN | B_AX_PKT_IN_EN | B_AX_DLE_CPUIO_EN
			| B_AX_DISPATCHER_EN | B_AX_BBRPT_EN | B_AX_MAC_SEC_EN
			| B_AX_DMACREG_GCKEN);
	rtwx_write32_set(sc, R_AX_CMAC_FUNC_EN,
		B_AX_CMAC_EN | B_AX_CMAC_TXEN | B_AX_CMAC_RXEN
			| B_AX_FORCE_CMACREG_GCKEN | B_AX_PHYINTF_EN | B_AX_CMAC_DMA_EN
			| B_AX_PTCLTOP_EN | B_AX_SCHEDULER_EN | B_AX_TMAC_EN
			| B_AX_RMAC_EN);

	rtwx_write32_mask(sc, R_AX_EECS_EESK_FUNC_SEL,
		B_AX_PINMUX_EESK_FUNC_SEL_MASK, PINMUX_EESK_FUNC_SEL_BT_LOG);

	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/*!	rtw8852b_pwr_off_func() (rtw8852b.c:514-588), PCIe branches. */
static status_t
rtwx_8852b_pwr_off_func(struct rtwx_softc* sc)
{
	rtwx_8852b_pwr_sps_ana(sc);

	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_RFC2RF,
		XTAL_SI_RFC2RF));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_OFF_EI));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_OFF_WEI));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_WL_RFC_S0, 0, XTAL_SI_RF00));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_WL_RFC_S1, 0, XTAL_SI_RF10));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, XTAL_SI_SRAM2RFC,
		XTAL_SI_SRAM2RFC));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_PON_EI));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_PON_WEI));

	rtwx_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_EN_WLON);
	rtwx_write32_clr(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwx_write8_clr(sc, R_AX_SYS_FUNC_EN,
		B_AX_FEN_BB_GLB_RSTN | B_AX_FEN_BBRSTB);
	rtwx_write32_clr(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
		B_AX_SYM_PADPDN_WL_RFC_1P3);

	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_SHDN_WL));

	rtwx_write32_clr(sc, R_AX_SYS_ADIE_PAD_PWR_CTRL,
		B_AX_SYM_PADPDN_WL_PTA_1P3);

	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_ANAPAR_WL, 0, XTAL_SI_GND_SHDN_WL));

	rtwx_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_OFFMAC);
	CHECK(rtwx_poll32(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_OFFMAC, false, 1000,
		20000, NULL));

	rtwx_write32(sc, R_AX_WLLPS_CTRL, SW_LPS_OPTION);
	rtwx_write32_set(sc, R_AX_SYS_SWR_CTRL1, B_AX_SYM_CTRL_SPS_PWMFREQ);
	rtwx_write32_mask(sc, R_AX_SPS_DIG_ON_CTRL0, B_AX_REG_ZCDC_H_MASK, 0x3);
	rtwx_write32_set(sc, R_AX_SYS_PW_CTRL, B_AX_APFM_SWLPS);

	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/*!	rtw89_mac_reset_pwr_state_ax() (mac.c:4104-4122), PCIe: a MAC that is
	already on cannot be powered on again.
*/
static status_t
rtwx_reset_pwr_state(struct rtwx_softc* sc)
{
	uint32_t state = rtwx_read32_mask(sc, R_AX_IC_PWR_STATE,
		B_AX_WLMAC_PWR_STE_MASK);
	if (state == MAC_AX_MAC_ON) {
		RTWX_LOG("power: MAC has already powered on");
		return B_BUSY;
	}
	return B_OK;
}


/*!	rtw89_mac_update_scoreboard() (mac.c:1506-1519); the 8852B has one
	scoreboard, R_AX_SCOREBOARD (rtw8852b.c:1082).
*/
static void
rtwx_update_scoreboard(struct rtwx_softc* sc, uint8_t value)
{
	rtwx_write8(sc, R_AX_SCOREBOARD + 3, value);
}


/*!	rtw89_mac_power_switch() (mac.c:1521-1586) as it runs at probe on a
	PCIe 8852B: the USB boot mode, leaving power save (firmware not ready)
	and clr_aon_intr (NULL for AX, mac.c:7487) do nothing; of the efuse
	reads done before PROBE_DONE only efuse_read_fw_secure is set for AX
	(mac.c:7524-7527).
*/
static status_t
rtwx_power_switch(struct rtwx_softc* sc, bool on)
{
	status_t status;

	if (on) {
		status = rtwx_reset_pwr_state(sc);
		if (status != B_OK)
			return status;
		status = rtwx_8852b_pwr_on_func(sc);
	} else
		status = rtwx_8852b_pwr_off_func(sc);
	if (status != B_OK)
		return status;

	if (on) {
		status = rtwx_efuse_read_fw_secure(sc);
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		// rtw89 ignores the result here as well (mac.c:1560)
		rtwx_update_scoreboard(sc, MAC_AX_NOTIFY_TP_MAJOR);
	} else
		rtwx_update_scoreboard(sc, MAC_AX_NOTIFY_PWR_MAJOR);

	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/*!	rtw89_mac_pwr_on() (mac.c:1588-1601): if the MAC is already on, power
	it off and on again.
*/
status_t
rtwx_mac_pwr_on(struct rtwx_softc* sc)
{
	status_t status = rtwx_power_switch(sc, true);
	if (status != B_OK && !sc->sc_gone) {
		RTWX_LOG("power: power on failed (%s), power cycling",
			strerror(status));
		rtwx_power_switch(sc, false);
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		status = rtwx_power_switch(sc, true);
	}
	return status;
}


/*!	__rtw8852bx_mac_enable_bb_rf() (rtw8852b_common.c:1998-2031), the
	enable_bb_rf chip op of the 8852B (rtw8852b.c:847): BB out of reset,
	the AFE digital part toggled on, both RF paths enabled over XTAL SI.
*/
status_t
rtwx_8852b_mac_enable_bb_rf(struct rtwx_softc* sc)
{
	rtwx_write8_set(sc, R_AX_SYS_FUNC_EN,
		B_AX_FEN_BBRSTB | B_AX_FEN_BB_GLB_RSTN);
	rtwx_write32_mask(sc, R_AX_SPS_DIG_ON_CTRL0, B_AX_REG_ZCDC_H_MASK, 0x1);
	rtwx_write32_set(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwx_write32_clr(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwx_write32_set(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);

	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_WL_RFC_S0, 0xC7, FULL_BIT_MASK));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_WL_RFC_S1, 0xC7, FULL_BIT_MASK));

	rtwx_write8(sc, R_AX_PHYREG_SET, PHYREG_SET_XYN_CYCLE);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/* __rtw8852bx_mac_disable_bb_rf() (rtw8852b_common.c:2033-2059) */
status_t
rtwx_8852b_mac_disable_bb_rf(struct rtwx_softc* sc)
{
	rtwx_write32_clr(sc, R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
	rtwx_write8_clr(sc, R_AX_SYS_FUNC_EN,
		B_AX_FEN_BBRSTB | B_AX_FEN_BB_GLB_RSTN);

	uint8_t value;
	CHECK(rtwx_read_xtal_si(sc, XTAL_SI_WL_RFC_S0, &value));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_WL_RFC_S0, value & ~XTAL_SI_RF00S_EN,
		FULL_BIT_MASK));
	CHECK(rtwx_read_xtal_si(sc, XTAL_SI_WL_RFC_S1, &value));
	CHECK(rtwx_write_xtal_si(sc, XTAL_SI_WL_RFC_S1, value & ~XTAL_SI_RF10S_EN,
		FULL_BIT_MASK));
	return B_OK;
}


/*!	rtw89_mac_pwr_off() (mac.c:1603-1608). rtw89_mac_set_vcore_reset()
	does nothing until thermal protection has changed the core voltage
	(mac.h:1478-1487), which cannot have happened at probe.
*/
status_t
rtwx_mac_pwr_off(struct rtwx_softc* sc)
{
	return rtwx_power_switch(sc, false);
}
