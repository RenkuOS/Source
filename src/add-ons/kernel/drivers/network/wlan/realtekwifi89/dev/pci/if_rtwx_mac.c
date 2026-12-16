/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The MAC side of the RTL8852B firmware download: the DMAC pre-init with
 * the data link engine and HCI flow control set up for the download, the
 * WCPU enable and disable, and the download state checks. Ported from
 * Linux v7.3.9 (commit d88db0afbbce) drivers/net/wireless/realtek/rtw89:
 * mac.c, mac.h, fw.c and rtw8852b.c. Those files are licensed GPL-2.0 OR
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


/* Download states of B_AX_WCPU_FWDL_STS_MASK (fw.h:10-19) */
#define RTW89_FWDL_INITIAL_STATE	0
#define RTW89_FWDL_CHECKSUM_FAIL	2
#define RTW89_FWDL_SECURITY_FAIL	3
#define RTW89_FWDL_CV_NOT_MATCH		4
#define RTW89_FWDL_WCPU_FW_INIT_RDY	7

#define FWDL_WAIT_CNT				400000	// fw.h:5358, in us

/*
 * The 8852B PCIe quotas for the download (RTW89_QTA_DLFW,
 * rtw8852b.c:103-106, mac.c:1742-1839): WDE wde_size9, PLE ple_size8,
 * WDE quota wde_qt4, PLE quota ple_qt13. The WCPU minimum of the WDE comes
 * from the SCC mode the chip runs in later (wde_qt7, mac.c:1804;
 * rtw89_mac_dle_init(), mac.c:2293-2301; core.c:7011).
 */
#define DLFW_WDE_LNK_PGE_NUM		0
#define DLFW_WDE_UNLNK_PGE_NUM		1024
#define DLFW_PLE_LNK_PGE_NUM		64
#define DLFW_PLE_UNLNK_PGE_NUM		960
#define SCC_WDE_MIN_QT_WCPU			48
static const uint16_t kDlfwPleQuota[11]
	= { 0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0 };

/* rtw89_mac_size.hfc_preccfg_pcie (mac.c:1717): h2c_prec, h2c_full_cond */
#define HFC_PCIE_H2C_PREC			40
#define HFC_PCIE_H2C_FULL_COND		0


//	#pragma mark - DMAC pre-init (mac.c:2069-2345, 4208-4278)


/* rtw89_mac_check_mac_en_ax() for the DMAC (mac.c:62-84) */
static status_t
rtwx_mac_check_dmac_en(struct rtwx_softc* sc)
{
	uint32_t value = rtwx_read32(sc, R_AX_DMAC_FUNC_EN);
	uint32_t mask = B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN;
	if (value == RTW89_R32_EA || value == RTW89_R32_DEAD
		|| (value & mask) != mask) {
		RTWX_LOG("mac: DMAC not enabled (0x%08x)", value);
		return B_ERROR;
	}
	return B_OK;
}


/* dle_func_en_ax() (mac.c:2069-2077) */
static void
rtwx_dle_func_en(struct rtwx_softc* sc, bool enable)
{
	if (enable) {
		rtwx_write32_set(sc, R_AX_DMAC_FUNC_EN,
			B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);
	} else {
		rtwx_write32_clr(sc, R_AX_DMAC_FUNC_EN,
			B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);
	}
}


/*!	rtw89_mac_dle_init(rtwdev, RTW89_QTA_DLFW, RTW89_QTA_SCC) (mac.c:2274-2343)
	with dle_clk_en_ax(), dle_mix_cfg_ax(), dle_quota_cfg(),
	wde_quota_cfg_ax(), ple_quota_cfg_ax() and chk_dle_rdy_ax()
	(mac.c:2079-2264). The DLFW sizes fill the 196608-byte FIFO of the 8852B
	(rtw8852b.c:948): 64 * 1024 + 128 * (64 + 960).
*/
static status_t
rtwx_mac_dle_init(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_check_dmac_en(sc);
	if (status != B_OK)
		return status;

	rtwx_dle_func_en(sc, false);
	rtwx_write32_set(sc, R_AX_DMAC_CLK_EN,
		B_AX_DLE_WDE_CLK_EN | B_AX_DLE_PLE_CLK_EN);

	// dle_mix_cfg_ax(): WDE 64-byte pages, PLE 128-byte pages after them
	uint32_t value = rtwx_read32(sc, R_AX_WDE_PKTBUF_CFG);
	value = (value & ~B_AX_WDE_PAGE_SEL_MASK)
		| FIELD_PREP(B_AX_WDE_PAGE_SEL_MASK, S_AX_WDE_PAGE_SEL_64);
	value = (value & ~B_AX_WDE_START_BOUND_MASK)
		| FIELD_PREP(B_AX_WDE_START_BOUND_MASK, 0);
	value = (value & ~B_AX_WDE_FREE_PAGE_NUM_MASK)
		| FIELD_PREP(B_AX_WDE_FREE_PAGE_NUM_MASK, DLFW_WDE_LNK_PGE_NUM);
	rtwx_write32(sc, R_AX_WDE_PKTBUF_CFG, value);

	uint32_t bound = (DLFW_WDE_LNK_PGE_NUM + DLFW_WDE_UNLNK_PGE_NUM)
		* RTW89_WDE_PG_64 / DLE_BOUND_UNIT;
	value = rtwx_read32(sc, R_AX_PLE_PKTBUF_CFG);
	value = (value & ~B_AX_PLE_PAGE_SEL_MASK)
		| FIELD_PREP(B_AX_PLE_PAGE_SEL_MASK, S_AX_PLE_PAGE_SEL_128);
	value = (value & ~B_AX_PLE_START_BOUND_MASK)
		| FIELD_PREP(B_AX_PLE_START_BOUND_MASK, bound);
	value = (value & ~B_AX_PLE_FREE_PAGE_NUM_MASK)
		| FIELD_PREP(B_AX_PLE_FREE_PAGE_NUM_MASK, DLFW_PLE_LNK_PGE_NUM);
	rtwx_write32(sc, R_AX_PLE_PKTBUF_CFG, value);

	// wde_quota_cfg_ax(): hif, wcpu, pkt_in, cpu_io; min and max of wde_qt4
	// are 0 except the WCPU minimum taken from SCC
	rtwx_write32(sc, R_AX_WDE_QTA0_CFG, 0);
	rtwx_write32(sc, R_AX_WDE_QTA1_CFG,
		FIELD_PREP(B_AX_WDE_MIN_SIZE_MASK, SCC_WDE_MIN_QT_WCPU)
			| FIELD_PREP(B_AX_WDE_MAX_SIZE_MASK, 0));
	rtwx_write32(sc, R_AX_WDE_QTA3_CFG, 0);
	rtwx_write32(sc, R_AX_WDE_QTA4_CFG, 0);

	// ple_quota_cfg_ax(): QTA0-10, minimum and maximum both from ple_qt13
	for (int i = 0; i < (int)nitems(kDlfwPleQuota); i++) {
		rtwx_write32(sc, RTWX_PLE_QTA_CFG(i),
			FIELD_PREP(B_AX_PLE_MIN_SIZE_MASK, kDlfwPleQuota[i])
				| FIELD_PREP(B_AX_PLE_MAX_SIZE_MASK, kDlfwPleQuota[i]));
	}

	rtwx_dle_func_en(sc, true);

	status = rtwx_poll32(sc, R_AX_WDE_INI_STATUS, WDE_MGN_INI_RDY, true, 1,
		2000, NULL);
	if (status == B_OK) {
		status = rtwx_poll32(sc, R_AX_PLE_INI_STATUS, PLE_MGN_INI_RDY, true,
			1, 2000, NULL);
	}
	if (status != B_OK) {
		rtwx_dle_func_en(sc, false);
		RTWX_LOG("mac: dle init failed, WDE 0x%08x, PLE 0x%08x",
			rtwx_read32(sc, R_AX_WDE_INI_STATUS),
			rtwx_read32(sc, R_AX_PLE_INI_STATUS));
	}
	return status;
}


/*!	rtw89_mac_hfc_init(rtwdev, true, false, true) (mac.c:1194-1246): only the
	H2C channel, with the DLFW parameters (rtw8852b.c:44-49,
	hfc_reset_param(), mac.c:895-924), hfc_func_en_ax() and hfc_h2c_cfg_ax()
	(mac.c:1127-1191).
*/
static status_t
rtwx_mac_hfc_init(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_check_dmac_en(sc);
	if (status != B_OK)
		return status;

	rtwx_write32_clr(sc, R_AX_HCI_FC_CTRL,
		B_AX_HCI_FC_EN | B_AX_HCI_FC_CH12_EN);

	rtwx_write32(sc, R_AX_CH_PAGE_CTRL,
		FIELD_PREP(B_AX_PREC_PAGE_CH12_MASK, HFC_PCIE_H2C_PREC));
	rtwx_write32_mask(sc, R_AX_HCI_FC_CTRL, B_AX_HCI_FC_CH12_FULL_COND_MASK,
		HFC_PCIE_H2C_FULL_COND);

	uint32_t value = rtwx_read32(sc, R_AX_HCI_FC_CTRL);
	value = (value & ~B_AX_HCI_FC_EN) | B_AX_HCI_FC_CH12_EN;
	rtwx_write32(sc, R_AX_HCI_FC_CTRL, value);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/*!	rtw89_mac_dmac_pre_init() (mac.c:4258-4278) with
	rtw89_mac_hci_func_en_ax() and rtw89_mac_dmac_func_pre_en_ax()
	(mac.c:4208-4256) for the 8852B.
*/
status_t
rtwx_mac_dmac_pre_init(struct rtwx_softc* sc)
{
	rtwx_write32(sc, R_AX_DMAC_FUNC_EN, B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN
		| B_AX_DISPATCHER_EN | B_AX_PKT_BUF_EN);
	rtwx_write32(sc, R_AX_DMAC_CLK_EN, B_AX_DISPATCHER_CLK_EN);

	status_t status = rtwx_mac_dle_init(sc);
	if (status != B_OK) {
		RTWX_LOG("mac: DLE pre init failed");
		return status;
	}

	status = rtwx_mac_hfc_init(sc);
	if (status != B_OK)
		RTWX_LOG("mac: HCI FC pre init failed");
	return status;
}


//	#pragma mark - WCPU (mac.c:4127-4206)


/*!	rtw89_mac_disable_cpu_ax() with rtw89_disable_fw_watchdog() for the
	"885xb" (mac.c:4127-4159).
*/
void
rtwx_mac_disable_cpu(struct rtwx_softc* sc)
{
	rtwx_write32_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_WCPU_EN);
	rtwx_write32_clr(sc, R_AX_WCPU_FW_CTRL, B_AX_WCPU_FWDL_EN
		| B_AX_H2C_PATH_RDY | B_AX_FWDL_PATH_RDY);
	rtwx_write32_clr(sc, R_AX_SYS_CLK_CTRL, B_AX_CPU_CLK_EN);

	rtwx_write32_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_APB_WRAP_EN);
	rtwx_write32_set(sc, R_AX_PLATFORM_ENABLE, B_AX_APB_WRAP_EN);

	rtwx_write32_clr(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
	rtwx_write32_set(sc, R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
}


/* rtw89_mac_enable_cpu_ax() (mac.c:4161-4206) */
status_t
rtwx_mac_enable_cpu(struct rtwx_softc* sc, uint8_t bootReason, bool download)
{
	if ((rtwx_read32(sc, R_AX_PLATFORM_ENABLE) & B_AX_WCPU_EN) != 0)
		return B_BUSY;

	rtwx_write32(sc, R_AX_UDM1, 0);
	rtwx_write32(sc, R_AX_UDM2, 0);
	rtwx_write32(sc, R_AX_HALT_H2C_CTRL, 0);
	rtwx_write32(sc, R_AX_HALT_C2H_CTRL, 0);
	rtwx_write32(sc, R_AX_HALT_H2C, 0);
	rtwx_write32(sc, R_AX_HALT_C2H, 0);

	rtwx_write32_set(sc, R_AX_SYS_CLK_CTRL, B_AX_CPU_CLK_EN);

	uint32_t value = rtwx_read32(sc, R_AX_WCPU_FW_CTRL);
	value &= ~(B_AX_WCPU_FWDL_EN | B_AX_H2C_PATH_RDY | B_AX_FWDL_PATH_RDY);
	value = (value & ~B_AX_WCPU_FWDL_STS_MASK)
		| FIELD_PREP(B_AX_WCPU_FWDL_STS_MASK, RTW89_FWDL_INITIAL_STATE);
	if (download)
		value |= B_AX_WCPU_FWDL_EN;
	rtwx_write32(sc, R_AX_WCPU_FW_CTRL, value);

	rtwx_write32_mask(sc, R_AX_SEC_CTRL, B_AX_SEC_IDMEM_SIZE_CONFIG_MASK, 0x2);

	uint16_t reason = rtwx_read16(sc, R_AX_BOOT_REASON);
	reason = (reason & ~B_AX_BOOT_REASON_MASK)
		| FIELD_PREP(B_AX_BOOT_REASON_MASK, bootReason);
	rtwx_write16(sc, R_AX_BOOT_REASON, reason);
	rtwx_write32_set(sc, R_AX_PLATFORM_ENABLE, B_AX_WCPU_EN);

	// without a download, rtw89 waits 5 ms and checks for ready; the
	// probe always downloads
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


//	#pragma mark - download state (mac.c:7411-7435, fw.c:106-137, 1950-1987)


/*!	rtw89_fwdl_check_path_ready_ax(): H2C path (before the header) or
	download path (after it) ready, polled every 1 us up to FWDL_WAIT_CNT.
*/
status_t
rtwx_fwdl_check_path_ready(struct rtwx_softc* sc, bool h2c)
{
	uint8_t check = h2c ? B_AX_H2C_PATH_RDY : B_AX_FWDL_PATH_RDY;
	bigtime_t waited = 0;

	while ((rtwx_read8(sc, R_AX_WCPU_FW_CTRL) & check) == 0) {
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (waited >= FWDL_WAIT_CNT) {
			RTWX_LOG("fw: %s path not ready", h2c ? "H2C" : "FWDL");
			return B_TIMED_OUT;
		}
		rtwx_delay(1);
		waited++;
	}
	return B_OK;
}


/*!	rtw89_fw_check_rdy() with rtw89_fw_get_rdy_ax(): wait for "WCPU firmware
	init ready".
*/
status_t
rtwx_fw_check_rdy(struct rtwx_softc* sc)
{
	uint8_t state = 0;
	bigtime_t waited = 0;

	for (;;) {
		state = FIELD_GET(B_AX_WCPU_FWDL_STS_MASK,
			(uint32_t)rtwx_read8(sc, R_AX_WCPU_FW_CTRL));
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (state == RTW89_FWDL_WCPU_FW_INIT_RDY)
			return B_OK;
		if (waited >= FWDL_WAIT_CNT)
			break;
		rtwx_delay(1);
		waited++;
	}

	switch (state) {
		case RTW89_FWDL_CHECKSUM_FAIL:
			RTWX_LOG("fw: checksum fail");
			return B_BAD_DATA;
		case RTW89_FWDL_SECURITY_FAIL:
			RTWX_LOG("fw: security fail");
			return B_BAD_DATA;
		case RTW89_FWDL_CV_NOT_MATCH:
			RTWX_LOG("fw: cv not match");
			return B_BAD_DATA;
		default:
			RTWX_LOG("fw: unexpected status %u", state);
			return B_BUSY;
	}
}


/*!	rtw89_fw_dl_fail_dump() and rtw89_fw_prog_cnt_dump() (fw.c:1950-1987),
	with the registers rtw89_fw_st_dbg_dump() adds (fw.c:9318-9345).
*/
void
rtwx_fw_dl_fail_dump(struct rtwx_softc* sc)
{
	uint32_t control = rtwx_read32(sc, R_AX_WCPU_FW_CTRL);
	RTWX_LOG("fw: fwdl 0x1E0 = 0x%08x (status %u), BOOT_DBG 0x%08x, boot "
		"reason %u", control, FIELD_GET(B_AX_WCPU_FWDL_STS_MASK, control),
		rtwx_read32(sc, R_AX_BOOT_DBG),
		FIELD_GET(B_AX_BOOT_REASON_MASK,
			(uint32_t)rtwx_read16(sc, R_AX_BOOT_REASON)));
	RTWX_LOG("fw: UDM0 0x%08x UDM1 0x%08x UDM2 0x%08x UDM3 0x%08x",
		rtwx_read32_data(sc, R_AX_UDM0), rtwx_read32_data(sc, R_AX_UDM1),
		rtwx_read32_data(sc, R_AX_UDM2), rtwx_read32_data(sc, R_AX_UDM3));
	RTWX_LOG("fw: HALT_C2H 0x%08x HALT_C2H_CTRL 0x%08x HALT_H2C 0x%08x "
		"HALT_H2C_CTRL 0x%08x", rtwx_read32(sc, R_AX_HALT_C2H),
		rtwx_read32(sc, R_AX_HALT_C2H_CTRL), rtwx_read32(sc, R_AX_HALT_H2C),
		rtwx_read32(sc, R_AX_HALT_H2C_CTRL));

	rtwx_write32(sc, R_AX_DBG_CTRL,
		FIELD_PREP(B_AX_DBG_SEL0, FW_PROG_CNTR_DBG_SEL)
			| FIELD_PREP(B_AX_DBG_SEL1, FW_PROG_CNTR_DBG_SEL));
	rtwx_write32_mask(sc, R_AX_SYS_STATUS1, B_AX_SEL_0XC0_MASK, MAC_DBG_SEL);
	for (int i = 0; i < 15; i++) {
		RTWX_LOG("fw: PC = 0x%08x", rtwx_read32_data(sc, R_AX_DBG_PORT_SEL));
		rtwx_delay(10);
	}
}
