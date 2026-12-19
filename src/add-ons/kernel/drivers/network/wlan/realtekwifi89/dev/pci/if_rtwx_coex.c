/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The Wi-Fi only coexistence set up of the RTL8852B: the PTA init and the
 * TRX masks of __rtw8852bx_btc_init_cfg(), then the RF control path and
 * the grants given to Wi-Fi as rtw89's coexistence does for
 * BTC_ANT_WONLY, without the coexistence state machine and without
 * coexistence H2Cs. Ported from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89: mac.c, coex.c, rtw8852b.c and
 * rtw8852b_common.c. Those files are licensed GPL-2.0 OR BSD-3-Clause;
 * they are used here under BSD-3-Clause. The comments give the file and
 * line each function comes from.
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


/*!	rtw89_mac_write_lte() and rtw89_mac_read_lte() (mac.c): the LTE
	coexistence registers, behind an indirect access; rtw89 logs a busy
	interface and goes on, so do these.
*/
static status_t
rtwx_lte_wait(struct rtwx_softc* sc)
{
	for (bigtime_t waited = 0;; waited += 50) {
		if ((rtwx_read8(sc, R_AX_LTE_CTRL + 3) & BIT(5)) != 0)
			return B_OK;
		if (waited >= 50000 || sc->sc_gone) {
			RTWX_LOG("coex: lte not ready");
			return B_TIMED_OUT;
		}
		rtwx_delay(50);
	}
}


static status_t
rtwx_write_lte(struct rtwx_softc* sc, uint32_t offset, uint32_t value)
{
	status_t status = rtwx_lte_wait(sc);
	rtwx_write32(sc, R_AX_LTE_WDATA, value);
	rtwx_write32(sc, R_AX_LTE_CTRL, 0xC00F0000 | offset);
	return status;
}


static status_t
rtwx_read_lte(struct rtwx_softc* sc, uint32_t offset, uint32_t* _value)
{
	status_t status = rtwx_lte_wait(sc);
	rtwx_write32(sc, R_AX_LTE_CTRL, 0x800F0000 | offset);
	*_value = rtwx_read32_data(sc, R_AX_LTE_RDATA);
	return status;
}


/*!	rtw89_mac_coex_init() (mac.c) for the 8852B with the Realtek PTA mode
	and the inner direction (__rtw8852bx_btc_init_cfg()).
*/
static status_t
rtwx_mac_coex_init(struct rtwx_softc* sc)
{
	rtwx_write8_set(sc, R_AX_GPIO_MUXCFG, B_AX_ENBT);
	rtwx_write8_set(sc, R_AX_BTC_FUNC_EN, B_AX_PTA_WL_TX_EN);
	rtwx_write8_set(sc, R_AX_BT_COEX_CFG_2 + 1, B_AX_GNT_BT_POLARITY >> 8);
	rtwx_write8_set(sc, R_AX_CSR_MODE, B_AX_STATIS_BT_EN | B_AX_WL_ACT_MSK);
	rtwx_write8_set(sc, R_AX_CSR_MODE + 2, B_AX_BT_CNT_RST >> 16);
	rtwx_write8_clr(sc, R_AX_TRXPTCL_RESP_0 + 3, B_AX_RSP_CHK_BTCCA >> 24);

	uint16_t value16 = rtwx_read16(sc, R_AX_CCA_CFG_0);
	value16 = (value16 | B_AX_BTCCA_EN) & ~B_AX_BTCCA_BRK_TXOP_EN;
	rtwx_write16(sc, R_AX_CCA_CFG_0, value16);

	uint32_t value;
	status_t status = rtwx_read_lte(sc, R_AX_LTE_SW_CFG_2, &value);
	if (status != B_OK) {
		RTWX_LOG("coex: read R_AX_LTE_SW_CFG_2 fail");
		return status;
	}
	status = rtwx_write_lte(sc, R_AX_LTE_SW_CFG_2, value & B_AX_WL_RX_CTRL);
	if (status != B_OK) {
		RTWX_LOG("coex: write R_AX_LTE_SW_CFG_2 fail");
		return status;
	}

	// RTW89_MAC_AX_COEX_RTK_MODE
	uint8_t value8 = rtwx_read8(sc, R_AX_GPIO_MUXCFG);
	value8 = (value8 & ~B_AX_BTMODE_MASK)
		| FIELD_PREP(B_AX_BTMODE_MASK, MAC_AX_BT_MODE_0_3);
	rtwx_write8(sc, R_AX_GPIO_MUXCFG, value8);
	rtwx_write8(sc, R_AX_TDMA_MODE,
		rtwx_read8(sc, R_AX_TDMA_MODE) | B_AX_RTK_BT_ENABLE);
	value8 = rtwx_read8(sc, R_AX_BT_COEX_CFG_5);
	value8 = (value8 & ~B_AX_BT_RPT_SAMPLE_RATE_MASK)
		| FIELD_PREP(B_AX_BT_RPT_SAMPLE_RATE_MASK, MAC_AX_RTK_RATE);
	rtwx_write8(sc, R_AX_BT_COEX_CFG_5, value8);

	// RTW89_MAC_AX_COEX_INNER
	value8 = rtwx_read8(sc, R_AX_GPIO_MUXCFG + 1);
	value8 = (value8 & ~BIT(2)) | BIT(1);
	rtwx_write8(sc, R_AX_GPIO_MUXCFG + 1, value8);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/* rtw8852bx_set_trx_mask() (rtw8852b_common.c:1787-1793) */
static void
rtwx_set_trx_mask(struct rtwx_softc* sc, uint8_t path, uint8_t group,
	uint32_t value)
{
	rtwx_rf_write(sc, path, RR_LUTWE, RFREG_MASK, 0x20000);
	rtwx_rf_write(sc, path, RR_LUTWA, RFREG_MASK, group);
	rtwx_rf_write(sc, path, RR_LUTWD0, RFREG_MASK, value);
	rtwx_rf_write(sc, path, RR_LUTWE, RFREG_MASK, 0x0);
}


/*!	The Wi-Fi only coexistence of the 8852B:
	 - __rtw8852bx_btc_init_cfg() (rtw8852b_common.c:1795-1840): PTA init,
	   Wi-Fi TX responses and beacons at high priority
	   (__rtw8852bx_btc_set_wl_pri()), the RF grant debug off, the TRX masks
	   of a shared antenna (RFE type 1: two antennas, rtw8852b_btc_set_rfe(),
	   rtw8852b.c), the PTA break table and the BT counters;
	 - rtw89_mac_cfg_ctrl_path(rtwdev, true) (mac.c:6637-6645): Wi-Fi owns
	   the RF control path;
	 - rtw89_mac_cfg_gnt() (mac.c:6490-6527) with the grants coex.c's
	   _set_gnt() sets for BTC_ANT_WONLY (coex.c:5658-5662): Wi-Fi granted,
	   BT not, both by software, on both bands. The WL_ACT setting of that
	   case is for the BT side and is not done.
	No scoreboard and no coexistence H2C: there is no BT driver.
*/
status_t
rtwx_coex_init_wl_only(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_coex_init(sc);
	if (status != B_OK)
		return status;

	rtwx_write32_set(sc, R_BTC_BT_COEX_MSK_TABLE, B_BTC_PRI_MASK_TX_RESP_V1);
	rtwx_write32_set(sc, R_AX_WL_PRI_MSK, B_AX_PTA_WL_PRI_MASK_BCNQ);

	rtwx_rf_write(sc, RF_PATH_A, RR_WLSEL, RFREG_MASK, 0x0);
	rtwx_rf_write(sc, RF_PATH_B, RR_WLSEL, RFREG_MASK, 0x0);

	bool shared = sc->sc_efuse.rfe_type == 0 || sc->sc_efuse.rfe_type % 2 != 0;
	if (shared) {
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_SS_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_SS_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_TX_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_TX_GROUP, 0x55f);
	} else {
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_SS_GROUP, 0x5df);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_SS_GROUP, 0x5df);
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_TX_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_TX_GROUP, 0x5ff);
	}

	rtwx_write32(sc, R_BTC_BREAK_TABLE, BTC_BREAK_PARAM);
	rtwx_write32_set(sc, R_AX_CSR_MODE, B_AX_BT_CNT_RST | B_AX_STATIS_BT_EN);

	// rtw89_mac_cfg_ctrl_path(rtwdev, true)
	rtwx_write8(sc, R_AX_SYS_SDIO_CTRL + 3,
		rtwx_read8(sc, R_AX_SYS_SDIO_CTRL + 3) | BIT(2));

	// rtw89_mac_cfg_gnt(): GNT_WL software high, GNT_BT software low
	uint32_t gnt = B_AX_GNT_BT_RFC_S0_SW_CTRL | B_AX_GNT_BT_BB_S0_SW_CTRL
		| B_AX_GNT_WL_RFC_S0_SW_VAL | B_AX_GNT_WL_BB_S0_SW_VAL
		| B_AX_GNT_WL_RFC_S0_SW_CTRL | B_AX_GNT_WL_BB_S0_SW_CTRL
		| B_AX_GNT_BT_RFC_S1_SW_CTRL | B_AX_GNT_BT_BB_S1_SW_CTRL
		| B_AX_GNT_WL_RFC_S1_SW_VAL | B_AX_GNT_WL_BB_S1_SW_VAL
		| B_AX_GNT_WL_RFC_S1_SW_CTRL | B_AX_GNT_WL_BB_S1_SW_CTRL;
	status = rtwx_write_lte(sc, R_AX_LTE_SW_CFG_1, gnt);

	uint32_t readback = 0;
	rtwx_read_lte(sc, R_AX_LTE_SW_CFG_1, &readback);
	RTWX_LOG("coex: Wi-Fi only, %s antenna; GPIO_MUXCFG 0x%08x, ctrl path "
		"%s, LTE_SW_CFG_1 0x%08x (wrote 0x%08x)",
		shared ? "shared" : "dedicated", rtwx_read32(sc, R_AX_GPIO_MUXCFG),
		(rtwx_read8(sc, R_AX_SYS_SDIO_CTRL + 3) & BIT(2)) != 0 ? "WL" : "BT",
		readback, gnt);
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	return status;
}
