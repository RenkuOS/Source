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

#define RTWX_FIFO_SIZE				196608	// rtw8852b.c:948
#define RTWX_DLE_SCC_RSVD_SIZE		98304	// rtw8852b.c:950
#define RTWX_PLE_QUOTA_NUM			11		// quotas 0-10; 11 is 8852C only
#define INVALID_QT_WCPU				0xffff	// mac.c:2166


/*!	The parts of struct rtw89_dle_mem (core.h:5151-5228) the 8852B uses:
	page size, linked and unlinked page count of the WDE and the PLE, and
	the minimum and maximum quotas (WDE: hif, wcpu, pkt_in, cpu_io; PLE:
	cma0_tx, cma1_tx, c2h, h2c, wcpu, mpdu_proc, cma0_dma, cma1_dma, bb_rpt,
	wd_rel, cpu_io).
*/
struct rtwx_dle_mem {
	const char*	name;
	uint16_t	wde_size[3];
	uint16_t	ple_size[3];
	uint16_t	wde_min[4];
	uint16_t	wde_max[4];
	uint16_t	ple_min[RTWX_PLE_QUOTA_NUM];
	uint16_t	ple_max[RTWX_PLE_QUOTA_NUM];
};

#define WDE_QT_WCPU					1
#define PLE_QT_CMA0_DMA				6
#define PLE_QT_CMA1_DMA				7

/*
 * The 8852B PCIe quota table rtw8852b_dle_mem_pcie (rtw8852b.c:94-109) with
 * the sizes and quotas of rtw89_mac_size (mac.c:1742-1885):
 * DLFW: wde_size9, ple_size8, wde_qt4, wde_qt4, ple_qt13, ple_qt13;
 * SCC: wde_size7, ple_size6, wde_qt7, wde_qt7, ple_qt18, ple_qt58.
 */
static const struct rtwx_dle_mem kDleMemDlfw = {
	"DLFW",
	{ RTW89_WDE_PG_64, 0, 1024 },
	{ RTW89_PLE_PG_128, 64, 960 },
	{ 0, 0, 0, 0 },
	{ 0, 0, 0, 0 },
	{ 0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0 },
	{ 0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0 },
};

static const struct rtwx_dle_mem kDleMemScc = {
	"SCC",
	{ RTW89_WDE_PG_64, 510, 2 },
	{ RTW89_PLE_PG_128, 496, 16 },
	{ 446, 48, 0, 16 },
	{ 446, 48, 0, 16 },
	{ 147, 0, 16, 20, 17, 13, 89, 0, 32, 14, 8 },
	{ 147, 0, 16, 20, 157, 13, 229, 0, 172, 14, 24 },
};

/*
 * HCI flow control of the 8852B PCIe (rtw8852b_hfc_param_ini_pcie,
 * rtw8852b.c:21-49): the precost of rtw89_mac_size.hfc_preccfg_pcie
 * (mac.c:1717: ch011_prec, h2c_prec, wp_ch07_prec, wp_ch811_prec and the
 * four full conditions), the public page configuration and, for SCC, the
 * minimum and maximum pages of the channels ACH0-ACH7, B0MG, B0HI, B1MG,
 * B1HI. The channels of dma_ch_mask (ACH4-7, B1MG, B1HI, rtw8852b.c:1083)
 * are skipped.
 */
#define HFC_PCIE_CH011_PREC			2
#define HFC_PCIE_H2C_PREC			40
#define HFC_PCIE_WP_CH07_PREC		0
#define HFC_PCIE_WP_CH811_PREC		0
#define HFC_PCIE_CH011_FULL_COND	1
#define HFC_PCIE_H2C_FULL_COND		0
#define HFC_PCIE_WP_CH07_FULL_COND	0
#define HFC_PCIE_WP_CH811_FULL_COND	0
#define HFC_PUB_GRP0				446
#define HFC_PUB_GRP1				0
#define HFC_PUB_MAX					446
#define HFC_PUB_WP_THRD				0
#define RTW89_HCIFC_POH				0		// core.h:5887
#define RTWX_HFC_CH_NUM				12		// RTW89_DMA_ACH0 to RTW89_DMA_B1HI
#define RTWX_DMA_CH_MASK			0x0cf0	// rtw8852b.c:1083-1085

static const struct {
	uint16_t	min;
	uint16_t	max;
} kHfcChannels[RTWX_HFC_CH_NUM] = {
	{ 5, 341 }, { 5, 341 }, { 4, 342 }, { 4, 342 },
	{ 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
	{ 4, 342 }, { 4, 342 }, { 0, 0 }, { 0, 0 },
};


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


/* rtw89_mac_check_mac_en_ax() for CMAC 0 (mac.c:62-84) */
static status_t
rtwx_mac_check_cmac_en(struct rtwx_softc* sc)
{
	uint32_t value = rtwx_mac_read32(sc, R_AX_CMAC_FUNC_EN);
	if (value == RTW89_R32_EA || value == RTW89_R32_DEAD
		|| (value & B_AX_CMAC_EN) == 0) {
		RTWX_LOG("mac: CMAC 0 not enabled (0x%08x)", value);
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


/*!	rtw89_mac_dle_init() (mac.c:2274-2343) with get_dle_mem_cfg(),
	dle_used_size(), dle_expected_used_size(), dle_clk_en_ax(),
	dle_mix_cfg_ax(), dle_quota_cfg(), wde_quota_cfg_ax(), ple_quota_cfg_ax()
	and chk_dle_rdy_ax() (mac.c:1906-2264). \a extWcpu is the WCPU minimum
	of the WDE taken from the mode the chip runs in later (for DLFW, from
	SCC), or INVALID_QT_WCPU.
*/
static status_t
rtwx_mac_dle_init(struct rtwx_softc* sc, const struct rtwx_dle_mem* cfg,
	uint16_t extWcpu)
{
	status_t status = rtwx_mac_check_dmac_en(sc);
	if (status != B_OK)
		return status;

	uint32_t used = cfg->wde_size[0] * (cfg->wde_size[1] + cfg->wde_size[2])
		+ cfg->ple_size[0] * (cfg->ple_size[1] + cfg->ple_size[2]);
	uint32_t expected = cfg == &kDleMemScc
		? RTWX_FIFO_SIZE - RTWX_DLE_SCC_RSVD_SIZE : RTWX_FIFO_SIZE;
	if (used != expected) {
		RTWX_LOG("mac: wd/dle mem cfg %s: %u bytes, expected %u", cfg->name,
			used, expected);
		rtwx_dle_func_en(sc, false);
		return B_BAD_VALUE;
	}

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
		| FIELD_PREP(B_AX_WDE_FREE_PAGE_NUM_MASK, cfg->wde_size[1]);
	rtwx_write32(sc, R_AX_WDE_PKTBUF_CFG, value);

	uint32_t bound = (cfg->wde_size[1] + cfg->wde_size[2]) * cfg->wde_size[0]
		/ DLE_BOUND_UNIT;
	value = rtwx_read32(sc, R_AX_PLE_PKTBUF_CFG);
	value = (value & ~B_AX_PLE_PAGE_SEL_MASK)
		| FIELD_PREP(B_AX_PLE_PAGE_SEL_MASK, S_AX_PLE_PAGE_SEL_128);
	value = (value & ~B_AX_PLE_START_BOUND_MASK)
		| FIELD_PREP(B_AX_PLE_START_BOUND_MASK, bound);
	value = (value & ~B_AX_PLE_FREE_PAGE_NUM_MASK)
		| FIELD_PREP(B_AX_PLE_FREE_PAGE_NUM_MASK, cfg->ple_size[1]);
	rtwx_write32(sc, R_AX_PLE_PKTBUF_CFG, value);

	// wde_quota_cfg_ax(): QTA0 hif, QTA1 wcpu, QTA3 pkt_in, QTA4 cpu_io
	static const uint32_t kWdeQuota[4] = {
		R_AX_WDE_QTA0_CFG, R_AX_WDE_QTA1_CFG, R_AX_WDE_QTA3_CFG,
		R_AX_WDE_QTA4_CFG
	};
	for (int i = 0; i < 4; i++) {
		uint16_t min = cfg->wde_min[i];
		if (i == WDE_QT_WCPU && extWcpu != INVALID_QT_WCPU)
			min = extWcpu;
		rtwx_write32(sc, kWdeQuota[i],
			FIELD_PREP(B_AX_WDE_MIN_SIZE_MASK, min)
				| FIELD_PREP(B_AX_WDE_MAX_SIZE_MASK, cfg->wde_max[i]));
	}

	// ple_quota_cfg_ax(): QTA0-10
	for (int i = 0; i < RTWX_PLE_QUOTA_NUM; i++) {
		rtwx_write32(sc, RTWX_PLE_QTA_CFG(i),
			FIELD_PREP(B_AX_PLE_MIN_SIZE_MASK, cfg->ple_min[i])
				| FIELD_PREP(B_AX_PLE_MAX_SIZE_MASK, cfg->ple_max[i]));
	}

	rtwx_dle_func_en(sc, true);

	status = rtwx_poll32(sc, R_AX_WDE_INI_STATUS, WDE_MGN_INI_RDY, true, 1,
		2000, NULL);
	if (status != B_OK) {
		RTWX_LOG("mac: WDE cfg ready failed (%s)", cfg->name);
		return status;
	}
	status = rtwx_poll32(sc, R_AX_PLE_INI_STATUS, PLE_MGN_INI_RDY, true, 1,
		2000, NULL);
	if (status != B_OK)
		RTWX_LOG("mac: PLE cfg ready failed (%s)", cfg->name);
	return status;
}


/* hfc_func_en_ax() (mac.c:1176-1191) */
static void
rtwx_hfc_func_en(struct rtwx_softc* sc, bool enable, bool h2cEnable)
{
	uint32_t value = rtwx_read32(sc, R_AX_HCI_FC_CTRL);
	value = enable ? value | B_AX_HCI_FC_EN : value & ~B_AX_HCI_FC_EN;
	value = h2cEnable ? value | B_AX_HCI_FC_CH12_EN
		: value & ~B_AX_HCI_FC_CH12_EN;
	rtwx_write32(sc, R_AX_HCI_FC_CTRL, value);
}


/*!	rtw89_mac_hfc_init() (mac.c:1194-1246) for the 8852B PCIe, after
	hfc_reset_param() (mac.c:895-924). With \a enable false and
	\a h2cEnable true (the DLFW case), only the H2C channel is set up by
	hfc_h2c_cfg_ax(); otherwise the channels with hfc_ch_ctrl(), the
	public pages with hfc_pub_ctrl(), hfc_mix_cfg_ax(), and the result is
	read back with hfc_upd_ch_info() and hfc_upd_mix_info()
	(mac.c:926-1174).
*/
static status_t
rtwx_mac_hfc_init(struct rtwx_softc* sc, bool enable, bool h2cEnable)
{
	status_t status = rtwx_mac_check_dmac_en(sc);
	if (status != B_OK)
		return status;

	rtwx_hfc_func_en(sc, false, false);

	if (!enable && h2cEnable) {
		// hfc_h2c_cfg_ax()
		rtwx_write32(sc, R_AX_CH_PAGE_CTRL,
			FIELD_PREP(B_AX_PREC_PAGE_CH12_MASK, HFC_PCIE_H2C_PREC));
		rtwx_write32_mask(sc, R_AX_HCI_FC_CTRL,
			B_AX_HCI_FC_CH12_FULL_COND_MASK, HFC_PCIE_H2C_FULL_COND);
		rtwx_hfc_func_en(sc, enable, h2cEnable);
		return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
	}

	// hfc_ch_ctrl() with hfc_ch_cfg_chk()
	for (int ch = 0; ch < RTWX_HFC_CH_NUM; ch++) {
		if ((RTWX_DMA_CH_MASK & BIT(ch)) != 0)
			continue;
		if ((kHfcChannels[ch].min != 0
				&& kHfcChannels[ch].min < HFC_PCIE_CH011_PREC)
			|| kHfcChannels[ch].max > HFC_PUB_MAX)
			return B_BAD_VALUE;
		rtwx_write32(sc, R_AX_ACH0_PAGE_CTRL + ch * 4,
			FIELD_PREP(B_AX_MIN_PG_MASK, kHfcChannels[ch].min)
				| FIELD_PREP(B_AX_MAX_PG_MASK, kHfcChannels[ch].max));
	}

	// hfc_pub_ctrl() with hfc_pub_cfg_chk()
	if (HFC_PUB_GRP0 + HFC_PUB_GRP1 != HFC_PUB_MAX)
		return B_BAD_VALUE;
	rtwx_write32(sc, R_AX_PUB_PAGE_CTRL1,
		FIELD_PREP(B_AX_PUBPG_G0_MASK, HFC_PUB_GRP0)
			| FIELD_PREP(B_AX_PUBPG_G1_MASK, HFC_PUB_GRP1));
	rtwx_write32(sc, R_AX_WP_PAGE_CTRL2,
		FIELD_PREP(B_AX_WP_THRD_MASK, HFC_PUB_WP_THRD));

	// hfc_mix_cfg_ax()
	rtwx_write32(sc, R_AX_CH_PAGE_CTRL,
		FIELD_PREP(B_AX_PREC_PAGE_CH011_MASK, HFC_PCIE_CH011_PREC)
			| FIELD_PREP(B_AX_PREC_PAGE_CH12_MASK, HFC_PCIE_H2C_PREC));
	rtwx_write32(sc, R_AX_PUB_PAGE_CTRL2,
		FIELD_PREP(B_AX_PUBPG_ALL_MASK, HFC_PUB_MAX));
	rtwx_write32(sc, R_AX_WP_PAGE_CTRL1,
		FIELD_PREP(B_AX_PREC_PAGE_WP_CH07_MASK, HFC_PCIE_WP_CH07_PREC)
			| FIELD_PREP(B_AX_PREC_PAGE_WP_CH811_MASK,
				HFC_PCIE_WP_CH811_PREC));
	uint32_t value = rtwx_read32(sc, R_AX_HCI_FC_CTRL);
	value = (value & ~B_AX_HCI_FC_MODE_MASK)
		| FIELD_PREP(B_AX_HCI_FC_MODE_MASK, RTW89_HCIFC_POH);
	value = (value & ~B_AX_HCI_FC_WD_FULL_COND_MASK)
		| FIELD_PREP(B_AX_HCI_FC_WD_FULL_COND_MASK, HFC_PCIE_CH011_FULL_COND);
	value = (value & ~B_AX_HCI_FC_CH12_FULL_COND_MASK)
		| FIELD_PREP(B_AX_HCI_FC_CH12_FULL_COND_MASK, HFC_PCIE_H2C_FULL_COND);
	value = (value & ~B_AX_HCI_FC_WP_CH07_FULL_COND_MASK)
		| FIELD_PREP(B_AX_HCI_FC_WP_CH07_FULL_COND_MASK,
			HFC_PCIE_WP_CH07_FULL_COND);
	value = (value & ~B_AX_HCI_FC_WP_CH811_FULL_COND_MASK)
		| FIELD_PREP(B_AX_HCI_FC_WP_CH811_FULL_COND_MASK,
			HFC_PCIE_WP_CH811_FULL_COND);
	rtwx_write32(sc, R_AX_HCI_FC_CTRL, value);

	if (enable || h2cEnable) {
		rtwx_hfc_func_en(sc, enable, h2cEnable);
		rtwx_delay(10);
	}

	// hfc_upd_ch_info(): logged for ACH0 (all used channels are alike)
	uint32_t ach0 = rtwx_read32(sc, R_AX_ACH0_PAGE_INFO);
	uint32_t b0mg = rtwx_read32(sc, R_AX_ACH0_PAGE_INFO + 8 * 4);

	// hfc_upd_mix_info() with hfc_get_mix_info_ax() and hfc_pub_info_chk()
	uint32_t info1 = rtwx_read32(sc, R_AX_PUB_PAGE_INFO1);
	uint32_t g0Used = FIELD_GET(B_AX_G0_USE_PG_MASK, info1);
	uint32_t g1Used = FIELD_GET(B_AX_G1_USE_PG_MASK, info1);
	uint32_t pubAvailable = FIELD_GET(B_AX_PUB_AVAL_PG_MASK,
		rtwx_read32(sc, R_AX_PUB_PAGE_INFO2));
	uint32_t wpAvailable = FIELD_GET(B_AX_WP_AVAL_PG_MASK,
		rtwx_read32(sc, R_AX_WP_PAGE_INFO1));
	uint32_t control = rtwx_read32(sc, R_AX_HCI_FC_CTRL);
	RTWX_LOG("mac: hfc: HCI_FC_CTRL 0x%08x, CH_PAGE_CTRL 0x%08x; ACH0 "
		"available %u used %u, B0MG available %u used %u; public g0 used %u, "
		"g1 used %u, available %u (max %u), WP available %u", control,
		rtwx_read32(sc, R_AX_CH_PAGE_CTRL), FIELD_GET(B_AX_AVAL_PG_MASK, ach0),
		FIELD_GET(B_AX_USE_PG_MASK, ach0), FIELD_GET(B_AX_AVAL_PG_MASK, b0mg),
		FIELD_GET(B_AX_USE_PG_MASK, b0mg), g0Used, g1Used, pubAvailable,
		HFC_PUB_MAX, wpAvailable);
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	if ((control & B_AX_HCI_FC_EN) != 0
		&& g0Used + g1Used + pubAvailable != HFC_PUB_MAX) {
		RTWX_LOG("mac: hfc public page info check failed");
		return B_ERROR;
	}
	return B_OK;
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

	status_t status = rtwx_mac_dle_init(sc, &kDleMemDlfw,
		kDleMemScc.wde_min[WDE_QT_WCPU]);
	if (status != B_OK) {
		RTWX_LOG("mac: DLE pre init failed");
		return status;
	}

	status = rtwx_mac_hfc_init(sc, false, true);
	if (status != B_OK)
		RTWX_LOG("mac: HCI FC pre init failed");
	return status;
}


//	#pragma mark - system init (mac.c:1610-1714)


/*!	sys_init_ax() (mac.c:1701-1714) for the 8852B: dmac_func_en_ax(),
	cmac_func_en_ax(rtwdev, 0, true) and chip_func_en_ax() (mac.c:1610-1699).
*/
status_t
rtwx_mac_sys_init(struct rtwx_softc* sc)
{
	rtwx_write32(sc, R_AX_DMAC_FUNC_EN, B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN
		| B_AX_MAC_SEC_EN | B_AX_DISPATCHER_EN | B_AX_DLE_CPUIO_EN
		| B_AX_PKT_IN_EN | B_AX_DMAC_TBL_EN | B_AX_PKT_BUF_EN
		| B_AX_STA_SCH_EN | B_AX_TXPKT_CTRL_EN | B_AX_WD_RLS_EN
		| B_AX_MPDU_PROC_EN | B_AX_DMAC_CRPRT);
	rtwx_write32(sc, R_AX_DMAC_CLK_EN, B_AX_MAC_SEC_CLK_EN
		| B_AX_DISPATCHER_CLK_EN | B_AX_DLE_CPUIO_CLK_EN | B_AX_PKT_IN_CLK_EN
		| B_AX_STA_SCH_CLK_EN | B_AX_TXPKT_CTRL_CLK_EN | B_AX_WD_RLS_CLK_EN
		| B_AX_BBRPT_CLK_EN);

	rtwx_write32_set(sc, R_AX_CK_EN, B_AX_CMAC_CKEN | B_AX_PHYINTF_CKEN
		| B_AX_CMAC_DMA_CKEN | B_AX_PTCLTOP_CKEN | B_AX_SCHEDULER_CKEN
		| B_AX_TMAC_CKEN | B_AX_RMAC_CKEN);
	rtwx_write32_set(sc, R_AX_CMAC_FUNC_EN, B_AX_CMAC_EN | B_AX_CMAC_TXEN
		| B_AX_CMAC_RXEN | B_AX_PHYINTF_EN | B_AX_CMAC_DMA_EN
		| B_AX_PTCLTOP_EN | B_AX_SCHEDULER_EN | B_AX_TMAC_EN | B_AX_RMAC_EN
		| B_AX_CMAC_CRPRT);

	rtwx_write32_set(sc, R_AX_SPS_DIG_ON_CTRL0, B_AX_OCP_L1_MASK);

	RTWX_LOG("mac: sys: DMAC_FUNC_EN 0x%08x DMAC_CLK_EN 0x%08x CMAC_FUNC_EN "
		"0x%08x CK_EN 0x%08x SPS_DIG_ON_CTRL0 0x%08x",
		rtwx_read32(sc, R_AX_DMAC_FUNC_EN), rtwx_read32(sc, R_AX_DMAC_CLK_EN),
		rtwx_mac_read32(sc, R_AX_CMAC_FUNC_EN),
		rtwx_mac_read32(sc, R_AX_CK_EN),
		rtwx_read32(sc, R_AX_SPS_DIG_ON_CTRL0));
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


//	#pragma mark - DMAC init (mac.c:2274-2562)


/*!	The first step of dmac_init_ax() (mac.c:2521-2562):
	rtw89_mac_dle_init(rtwdev, RTW89_QTA_SCC, RTW89_QTA_INVALID). The
	preload init that follows does nothing on an "885xb" (mac.c:2375-2386).
*/
status_t
rtwx_mac_dle_init_scc(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_dle_init(sc, &kDleMemScc, INVALID_QT_WCPU);
	RTWX_LOG("mac: dle: WDE_PKTBUF_CFG 0x%08x PLE_PKTBUF_CFG 0x%08x "
		"WDE_QTA1 0x%08x PLE_QTA4 0x%08x PLE_QTA6 0x%08x INI 0x%08x/0x%08x",
		rtwx_read32(sc, R_AX_WDE_PKTBUF_CFG),
		rtwx_read32(sc, R_AX_PLE_PKTBUF_CFG),
		rtwx_read32(sc, R_AX_WDE_QTA1_CFG), rtwx_read32(sc, RTWX_PLE_QTA_CFG(4)),
		rtwx_read32(sc, RTWX_PLE_QTA_CFG(6)),
		rtwx_read32(sc, R_AX_WDE_INI_STATUS),
		rtwx_read32(sc, R_AX_PLE_INI_STATUS));
	return status;
}


/* rtw89_mac_hfc_init(rtwdev, true, true, true) in dmac_init_ax() */
status_t
rtwx_mac_hfc_init_scc(struct rtwx_softc* sc)
{
	return rtwx_mac_hfc_init(sc, true, true);
}


/*!	The rest of dmac_init_ax(): sta_sch_init_ax(), mpdu_proc_init_ax() and
	sec_eng_init_ax() (mac.c:2425-2519); _patch_ss2f_path() does nothing on
	an "885xb".
*/
status_t
rtwx_mac_dmac_init(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_check_dmac_en(sc);
	if (status != B_OK)
		return status;

	// sta_sch_init_ax()
	rtwx_write8(sc, R_AX_SS_CTRL, rtwx_read8(sc, R_AX_SS_CTRL) | B_AX_SS_EN);
	status = rtwx_poll32(sc, R_AX_SS_CTRL, B_AX_SS_INIT_DONE_1, true, 1,
		TRXCFG_WAIT_CNT, NULL);
	if (status != B_OK) {
		RTWX_LOG("mac: STA scheduler init failed");
		return status;
	}
	rtwx_write32_set(sc, R_AX_SS_CTRL, B_AX_SS_WARM_INIT_FLG);
	rtwx_write32_clr(sc, R_AX_SS_CTRL, B_AX_SS_NONEMPTY_SS2FINFO_EN);

	// mpdu_proc_init_ax()
	rtwx_write32(sc, R_AX_ACTION_FWD0, TRXCFG_MPDU_PROC_ACT_FRWD);
	rtwx_write32(sc, R_AX_TF_FWD, TRXCFG_MPDU_PROC_TF_FRWD);
	rtwx_write32_set(sc, R_AX_MPDU_PROC, B_AX_APPEND_FCS | B_AX_A_ICV_ERR);
	rtwx_write32(sc, R_AX_CUT_AMSDU_CTRL, TRXCFG_MPDU_PROC_CUT_CTRL);

	// sec_eng_init_ax(): the 8852B clears the TX partial mode
	uint32_t value = rtwx_read32(sc, R_AX_SEC_ENG_CTRL);
	value |= B_AX_CLK_EN_CGCMP | B_AX_CLK_EN_WAPI | B_AX_CLK_EN_WEP_TKIP;
	value |= B_AX_SEC_TX_ENC | B_AX_SEC_RX_DEC;
	value |= B_AX_MC_DEC | B_AX_BC_DEC;
	value &= ~B_AX_TX_PARTIAL_MODE;
	rtwx_write32(sc, R_AX_SEC_ENG_CTRL, value);
	rtwx_write32(sc, R_AX_SEC_MPDU_PROC, rtwx_read32(sc, R_AX_SEC_MPDU_PROC)
		| B_AX_APPEND_ICV | B_AX_APPEND_MIC);

	RTWX_LOG("mac: dmac: SS_CTRL 0x%08x MPDU_PROC 0x%08x SEC_ENG_CTRL 0x%08x "
		"SEC_MPDU_PROC 0x%08x", rtwx_read32(sc, R_AX_SS_CTRL),
		rtwx_read32(sc, R_AX_MPDU_PROC), rtwx_read32(sc, R_AX_SEC_ENG_CTRL),
		rtwx_read32(sc, R_AX_SEC_MPDU_PROC));
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


//	#pragma mark - CMAC init (mac.c:2564-3166)


/*!	cmac_init_ax(rtwdev, 0) (mac.c:3093-3166) with scheduler_init_ax(),
	addr_cam_init_ax(), rx_fltr_init_ax(), cca_ctrl_init_ax() with
	_patch_dis_resp_chk(), nav_ctrl_init_ax(), spatial_reuse_init_ax(),
	tmac_init_ax(), trxptcl_init_ax(), rmac_init_ax() with rst_bacam(),
	cmac_com_init_ax(), ptcl_init_ax() and cmac_dma_init_ax()
	(mac.c:2564-3091), the 8852B PCIe branches. rtw89_mac_reg_by_idx() is
	the identity for band 0, the only band used.
*/
status_t
rtwx_mac_cmac_init(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_check_cmac_en(sc);
	if (status != B_OK)
		return status;

	// scheduler_init_ax()
	rtwx_write32_mask(sc, R_AX_PREBKF_CFG_1, B_AX_SIFS_MACTXEN_T1_MASK,
		SIFS_MACTXEN_T1);
	rtwx_write32_set(sc, R_AX_SCH_EXT_CTRL, B_AX_PORT_RST_TSF_ADV);
	rtwx_write32_clr(sc, R_AX_CCA_CFG_0, B_AX_BTCCA_EN);
	rtwx_write32_mask(sc, R_AX_PREBKF_CFG_0, B_AX_PREBKF_TIME_MASK,
		SCH_PREBKF_24US);

	// addr_cam_init_ax()
	uint32_t value = rtwx_mac_read32(sc, R_AX_ADDR_CAM_CTRL);
	value |= FIELD_PREP(B_AX_ADDR_CAM_RANGE_MASK, 0x7f) | B_AX_ADDR_CAM_CLR
		| B_AX_ADDR_CAM_EN;
	rtwx_write32(sc, R_AX_ADDR_CAM_CTRL, value);
	bigtime_t waited = 0;
	while ((rtwx_read16(sc, R_AX_ADDR_CAM_CTRL) & B_AX_ADDR_CAM_CLR) != 0) {
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (waited >= TRXCFG_WAIT_CNT) {
			RTWX_LOG("mac: ADDR_CAM reset failed");
			return B_TIMED_OUT;
		}
		rtwx_delay(1);
		waited++;
	}

	// rx_fltr_init_ax(): every frame type to the host, the default RX
	// filter (core.c:7008), the PLCP header checks
	rtwx_write32(sc, R_AX_MGNT_FLTR, RX_FLTR_FRAME_TO_HOST);
	rtwx_write32(sc, R_AX_CTRL_FLTR, RX_FLTR_FRAME_TO_HOST);
	rtwx_write32(sc, R_AX_DATA_FLTR, RX_FLTR_FRAME_TO_HOST);
	rtwx_write32(sc, R_AX_RX_FLTR_OPT, DEFAULT_AX_RX_FLTR);
	rtwx_write16(sc, R_AX_PLCP_HDR_FLTR, B_AX_CCK_CRC_CHK | B_AX_CCK_SIG_CHK
		| B_AX_LSIG_PARITY_CHK_EN | B_AX_SIGA_CRC_CHK
		| B_AX_VHT_SU_SIGB_CRC_CHK | B_AX_VHT_MU_SIGB_CRC_CHK
		| B_AX_HE_SIGB_CRC_CHK);

	// cca_ctrl_init_ax()
	value = rtwx_mac_read32(sc, R_AX_CCA_CONTROL);
	value |= B_AX_TB_CHK_BASIC_NAV | B_AX_TB_CHK_BTCCA | B_AX_TB_CHK_EDCCA
		| B_AX_TB_CHK_CCA_P20 | B_AX_SIFS_CHK_BTCCA | B_AX_SIFS_CHK_CCA_P20
		| B_AX_CTN_CHK_INTRA_NAV | B_AX_CTN_CHK_BASIC_NAV
		| B_AX_CTN_CHK_BTCCA | B_AX_CTN_CHK_EDCCA | B_AX_CTN_CHK_CCA_S80
		| B_AX_CTN_CHK_CCA_S40 | B_AX_CTN_CHK_CCA_S20 | B_AX_CTN_CHK_CCA_P20;
	value &= ~(B_AX_TB_CHK_TX_NAV | B_AX_TB_CHK_CCA_S80 | B_AX_TB_CHK_CCA_S40
		| B_AX_TB_CHK_CCA_S20 | B_AX_SIFS_CHK_CCA_S80 | B_AX_SIFS_CHK_CCA_S40
		| B_AX_SIFS_CHK_CCA_S20 | B_AX_CTN_CHK_TXNAV | B_AX_SIFS_CHK_EDCCA);
	rtwx_write32(sc, R_AX_CCA_CONTROL, value);

	// _patch_dis_resp_chk(), RTL8852B branch
	rtwx_write32(sc, R_AX_RSP_CHK_SIG, rtwx_mac_read32(sc, R_AX_RSP_CHK_SIG)
		& ~(B_AX_RSP_CHK_TXNAV | B_AX_RSP_CHK_INTRA_NAV
			| B_AX_RSP_CHK_BASIC_NAV));
	rtwx_write32(sc, R_AX_TRXPTCL_RESP_0,
		rtwx_mac_read32(sc, R_AX_TRXPTCL_RESP_0)
			& ~(B_AX_RSP_CHK_SEC_CCA_80 | B_AX_RSP_CHK_SEC_CCA_40
				| B_AX_RSP_CHK_SEC_CCA_20 | B_AX_RSP_CHK_BTCCA
				| B_AX_RSP_CHK_EDCCA | B_AX_RSP_CHK_CCA));

	// nav_ctrl_init_ax()
	rtwx_write32_set(sc, R_AX_WMAC_NAV_CTL, B_AX_WMAC_PLCP_UP_NAV_EN
		| B_AX_WMAC_TF_UP_NAV_EN | B_AX_WMAC_NAV_UPPER_EN);
	rtwx_write32_mask(sc, R_AX_WMAC_NAV_CTL, B_AX_WMAC_NAV_UPPER_MASK,
		NAV_25MS);

	// spatial_reuse_init_ax()
	rtwx_write8_clr(sc, R_AX_RX_SR_CTRL, B_AX_SR_EN);
	rtwx_write8_set(sc, R_AX_BSSID_SRC_CTRL, B_AX_PLCP_SRC_EN);

	// tmac_init_ax()
	rtwx_write32_clr(sc, R_AX_MAC_LOOPBACK, B_AX_MACLBK_EN);
	rtwx_write32_mask(sc, R_AX_TCR0, B_AX_TCR_UDF_THSD_MASK, TCR_UDF_THSD);
	rtwx_write32_mask(sc, R_AX_TXD_FIFO_CTRL, B_AX_TXDFIFO_HIGH_MCS_THRE_MASK,
		TXDFIFO_HIGH_MCS_THRE);
	rtwx_write32_mask(sc, R_AX_TXD_FIFO_CTRL, B_AX_TXDFIFO_LOW_MCS_THRE_MASK,
		TXDFIFO_LOW_MCS_THRE);

	// trxptcl_init_ax(), with the rrsr_cfgs of the 8852B (rtw8852b.c:203-206)
	value = rtwx_mac_read32(sc, R_AX_TRXPTCL_RESP_0);
	value = (value & ~B_AX_WMAC_SPEC_SIFS_CCK_MASK)
		| FIELD_PREP(B_AX_WMAC_SPEC_SIFS_CCK_MASK, WMAC_SPEC_SIFS_CCK);
	value = (value & ~B_AX_WMAC_SPEC_SIFS_OFDM_MASK)
		| FIELD_PREP(B_AX_WMAC_SPEC_SIFS_OFDM_MASK, WMAC_SPEC_SIFS_OFDM_52B);
	rtwx_write32(sc, R_AX_TRXPTCL_RESP_0, value);
	rtwx_write32_set(sc, R_AX_RXTRIG_TEST_USER_2, B_AX_RXTRIG_FCSCHK_EN);
	rtwx_write32_mask(sc, R_AX_TRXPTCL_RRSR_CTL_0, B_AX_WMAC_RESP_REF_RATE_SEL,
		0);
	rtwx_write32_mask(sc, R_AX_TRXPTCL_RRSR_CTL_0, B_AX_WMAC_RESP_RSC_MASK, 2);

	// rmac_init_ax() with rst_bacam(); rtw89 only warns if the BA CAM
	// reset does not finish
	rtwx_write32_mask(sc, R_AX_RESPBA_CAM_CTRL, B_AX_BACAM_RST_MASK,
		S_AX_BACAM_RST_ALL);
	waited = 0;
	while (rtwx_read32_mask(sc, R_AX_RESPBA_CAM_CTRL, B_AX_BACAM_RST_MASK)
			!= 0) {
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (waited >= 1000) {
			RTWX_LOG("mac: failed to reset BA CAM");
			break;
		}
		rtwx_delay(1);
		waited++;
	}
	rtwx_write8_set(sc, R_AX_RESPBA_CAM_CTRL, B_AX_SSN_SEL);

	uint16_t value16 = rtwx_read16(sc, R_AX_DLK_PROTECT_CTL);
	value16 = (value16 & ~B_AX_RX_DLK_DATA_TIME_MASK)
		| FIELD_PREP(B_AX_RX_DLK_DATA_TIME_MASK, 15);
	value16 = (value16 & ~B_AX_RX_DLK_CCA_TIME_MASK)
		| FIELD_PREP(B_AX_RX_DLK_CCA_TIME_MASK, 32);
	rtwx_write16(sc, R_AX_DLK_PROTECT_CTL, value16);

	rtwx_write8_mask(sc, R_AX_RCR, B_AX_CH_EN_MASK, 0x1);

	// RX MPDU length: the CMAC 0 RX quota (cma0_dma of ple_qt18, at most
	// 127 pages) of 128-byte pages, at most 11454 + 512, in 512-byte units
	uint32_t rxQuota = min_c(kDleMemScc.ple_min[PLE_QT_CMA0_DMA], 127);
	uint32_t rxMaxLength = min_c(rxQuota * RTW89_PLE_PG_128, 11454 + 512)
		/ 512;
	rtwx_write32_mask(sc, R_AX_RX_FLTR_OPT, B_AX_RX_MPDU_MAX_LEN_MASK,
		rxMaxLength);
	rtwx_write8_clr(sc, R_AX_PLCP_HDR_FLTR, B_AX_VHT_SU_SIGB_CRC_CHK);

	// cmac_com_init_ax()
	value = rtwx_mac_read32(sc, R_AX_TX_SUB_CARRIER_VALUE);
	value &= ~(B_AX_TXSC_20M_MASK | B_AX_TXSC_40M_MASK | B_AX_TXSC_80M_MASK);
	rtwx_write32(sc, R_AX_TX_SUB_CARRIER_VALUE, value);
	rtwx_write32_mask(sc, R_AX_PTCL_RRSR1, B_AX_RRSR_RATE_EN_MASK,
		RRSR_OFDM_CCK_EN);

	// ptcl_init_ax(), PCIe and band 0
	value = rtwx_mac_read32(sc, R_AX_SIFS_SETTING);
	value = (value & ~B_AX_HW_CTS2SELF_PKT_LEN_TH_MASK)
		| FIELD_PREP(B_AX_HW_CTS2SELF_PKT_LEN_TH_MASK, S_AX_CTS2S_TH_1K);
	value = (value & ~B_AX_HW_CTS2SELF_PKT_LEN_TH_TWW_MASK)
		| FIELD_PREP(B_AX_HW_CTS2SELF_PKT_LEN_TH_TWW_MASK,
			S_AX_CTS2S_TH_SEC_256B);
	value |= B_AX_HW_CTS2SELF_EN;
	rtwx_write32(sc, R_AX_SIFS_SETTING, value);
	value = rtwx_mac_read32(sc, R_AX_PTCL_FSM_MON);
	value = (value & ~B_AX_PTCL_TX_ARB_TO_THR_MASK)
		| FIELD_PREP(B_AX_PTCL_TX_ARB_TO_THR_MASK, S_AX_PTCL_TO_2MS);
	value &= ~B_AX_PTCL_TX_ARB_TO_MODE;
	rtwx_write32(sc, R_AX_PTCL_FSM_MON, value);
	rtwx_write8_set(sc, R_AX_PTCL_COMMON_SETTING_0,
		B_AX_CMAC_TX_MODE_0 | B_AX_CMAC_TX_MODE_1);
	rtwx_write8_clr(sc, R_AX_PTCL_COMMON_SETTING_0, B_AX_PTCL_TRIGGER_SS_EN_0
		| B_AX_PTCL_TRIGGER_SS_EN_1 | B_AX_PTCL_TRIGGER_SS_EN_UL);
	rtwx_write8_mask(sc, R_AX_PTCLRPT_FULL_HDL, B_AX_SPE_RPT_PATH_MASK,
		FWD_TO_WLCPU);
	rtwx_write32_mask(sc, R_AX_AGG_LEN_VHT_0, B_AX_AMPDU_MAX_LEN_VHT_MASK,
		0x3FF80);

	// cmac_dma_init_ax()
	rtwx_write8_clr(sc, R_AX_RXDMA_CTRL_0, RX_FULL_MODE);

	RTWX_LOG("mac: cmac: RX_FLTR_OPT 0x%08x RCR 0x%04x PLCP_HDR_FLTR 0x%04x "
		"ADDR_CAM_CTRL 0x%08x CCA_CONTROL 0x%08x TRXPTCL_RESP_0 0x%08x "
		"SIFS_SETTING 0x%08x", rtwx_mac_read32(sc, R_AX_RX_FLTR_OPT),
		rtwx_read16(sc, R_AX_RCR), rtwx_read16(sc, R_AX_PLCP_HDR_FLTR),
		rtwx_mac_read32(sc, R_AX_ADDR_CAM_CTRL),
		rtwx_mac_read32(sc, R_AX_CCA_CONTROL),
		rtwx_mac_read32(sc, R_AX_TRXPTCL_RESP_0),
		rtwx_mac_read32(sc, R_AX_SIFS_SETTING));
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


//	#pragma mark - error interrupt masks (mac.c:3739-4027)


static void
rtwx_imr_clr_set(struct rtwx_softc* sc, uint32_t reg, uint32_t clear,
	uint32_t set)
{
	rtwx_write32_clr(sc, reg, clear);
	rtwx_write32_set(sc, reg, set);
}


/*!	enable_imr_ax() for the DMAC and for CMAC 0, then err_imr_ctrl_ax(true)
	(mac.c:3739-3983), with rtw8852b_imr_info (rtw8852b.c:157-201). These
	are the error masks inside the MAC, which feed the error status the
	firmware handles (R_AX_DMAC_ERR_ISR, R_AX_CMAC_ERR_ISR); none of them
	is a host interrupt mask (HIMR0, PCIE_HIMR00, PCIE_HIMR10).
*/
status_t
rtwx_mac_enable_imr(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_check_dmac_en(sc);
	if (status != B_OK)
		return status;

	// DMAC: wdrls, wsec, mpdu_trx, sta_sch, txpktctl, wde, ple, pktin,
	// dispatcher, cpuio, bbrpt
	rtwx_imr_clr_set(sc, R_AX_WDRLS_ERR_IMR, B_AX_WDRLS_IMR_EN_CLR,
		B_AX_WDRLS_IMR_SET);
	rtwx_write32_set(sc, R_AX_SEC_DEBUG, B_AX_IMR_ERROR);
	rtwx_imr_clr_set(sc, R_AX_MPDU_TX_ERR_IMR, B_AX_TX_GET_ERRPKTID_INT_EN
		| B_AX_TX_NXT_ERRPKTID_INT_EN | B_AX_TX_MPDU_SIZE_ZERO_INT_EN
		| B_AX_TX_OFFSET_ERR_INT_EN | B_AX_TX_HDR3_SIZE_ERR_INT_EN, 0);
	rtwx_imr_clr_set(sc, R_AX_MPDU_RX_ERR_IMR, B_AX_GETPKTID_ERR_INT_EN
		| B_AX_MHDRLEN_ERR_INT_EN | B_AX_RPT_ERR_INT_EN, 0);
	rtwx_imr_clr_set(sc, R_AX_STA_SCHEDULER_ERR_IMR,
		B_AX_SEARCH_HANG_TIMEOUT_INT_EN | B_AX_RPT_HANG_TIMEOUT_INT_EN
			| B_AX_PLE_B_PKTID_ERR_INT_EN, B_AX_STA_SCHEDULER_IMR_SET);
	rtwx_imr_clr_set(sc, R_AX_TXPKTCTL_ERR_IMR_ISR, B_AX_TXPKTCTL_IMR_B0_CLR,
		B_AX_TXPKTCTL_IMR_B0_SET);
	rtwx_imr_clr_set(sc, R_AX_TXPKTCTL_ERR_IMR_ISR_B1,
		B_AX_TXPKTCTL_IMR_B1_CLR, B_AX_TXPKTCTL_IMR_B1_SET);
	rtwx_imr_clr_set(sc, R_AX_WDE_ERR_IMR, B_AX_WDE_IMR_CLR,
		B_AX_WDE_IMR_SET);
	rtwx_imr_clr_set(sc, R_AX_PLE_ERR_IMR, B_AX_PLE_IMR_CLR,
		B_AX_PLE_IMR_SET);
	rtwx_write32_set(sc, R_AX_PKTIN_ERR_IMR, B_AX_PKTIN_GETPKTID_ERR_INT_EN);
	rtwx_imr_clr_set(sc, R_AX_HOST_DISPATCHER_ERR_IMR, B_AX_HOST_DISP_IMR_CLR,
		B_AX_HOST_DISP_IMR_SET);
	rtwx_imr_clr_set(sc, R_AX_CPU_DISPATCHER_ERR_IMR, B_AX_CPU_DISP_IMR_CLR,
		B_AX_CPU_DISP_IMR_SET);
	rtwx_imr_clr_set(sc, R_AX_OTHER_DISPATCHER_ERR_IMR,
		B_AX_OTHER_DISP_IMR_CLR, 0);
	rtwx_imr_clr_set(sc, R_AX_CPUIO_ERR_IMR, B_AX_CPUIO_IMR_CLR,
		B_AX_CPUIO_IMR_SET);
	rtwx_write32_set(sc, R_AX_BBRPT_COM_ERR_IMR_ISR,
		B_AX_BBRPT_COM_NULL_PLPKTID_ERR_INT_EN);
	rtwx_imr_clr_set(sc, R_AX_BBRPT_CHINFO_ERR_IMR_ISR,
		B_AX_BBRPT_CHINFO_IMR_CLR, 0);
	rtwx_write32_set(sc, R_AX_BBRPT_DFS_ERR_IMR_ISR,
		B_AX_BBRPT_DFS_TO_ERR_INT_EN);
	rtwx_write32_set(sc, R_AX_LA_ERRFLAG, B_AX_LA_IMR_DATA_LOSS_ERR);

	status = rtwx_mac_check_cmac_en(sc);
	if (status != B_OK)
		return status;

	// CMAC 0: scheduler, ptcl, cdma, phy_intf, rmac, tmac
	rtwx_imr_clr_set(sc, R_AX_SCHEDULE_ERR_IMR, B_AX_SORT_NON_IDLE_ERR_INT_EN
		| B_AX_FSM_TIMEOUT_ERR_INT_EN, B_AX_FSM_TIMEOUT_ERR_INT_EN);
	rtwx_imr_clr_set(sc, R_AX_PTCL_IMR0, B_AX_PTCL_IMR_CLR_ALL,
		B_AX_PTCL_IMR_SET);
	rtwx_imr_clr_set(sc, R_AX_DLE_CTRL, B_AX_DLE_IMR_CLR, B_AX_DLE_IMR_SET);
	rtwx_imr_clr_set(sc, R_AX_PHYINFO_ERR_IMR, 0, 0);
	rtwx_imr_clr_set(sc, R_AX_RMAC_ERR_ISR, B_AX_RMAC_IMR_CLR,
		B_AX_RMAC_IMR_SET);
	rtwx_imr_clr_set(sc, R_AX_TMAC_ERR_IMR_ISR, B_AX_TMAC_IMR_CLR,
		B_AX_TMAC_IMR_SET);

	// err_imr_ctrl_ax(true); the CMAC 1 mask is not written on an "885xb"
	rtwx_write32(sc, R_AX_DMAC_ERR_IMR, DMAC_ERR_IMR_EN);
	rtwx_write32(sc, R_AX_CMAC_ERR_IMR, CMAC0_ERR_IMR_EN);

	RTWX_LOG("mac: imr: DMAC_ERR_IMR 0x%08x ISR 0x%08x, CMAC_ERR_IMR 0x%08x "
		"ISR 0x%08x, WDE 0x%08x PLE 0x%08x PTCL 0x%08x",
		rtwx_read32(sc, R_AX_DMAC_ERR_IMR), rtwx_read32(sc, R_AX_DMAC_ERR_ISR),
		rtwx_mac_read32(sc, R_AX_CMAC_ERR_IMR),
		rtwx_mac_read32(sc, R_AX_CMAC_ERR_ISR),
		rtwx_read32(sc, R_AX_WDE_ERR_IMR), rtwx_read32(sc, R_AX_PLE_ERR_IMR),
		rtwx_mac_read32(sc, R_AX_PTCL_IMR0));
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/* set_host_rpr_ax() (mac.c:4009-4027), PCIe: release reports to the host */
status_t
rtwx_mac_set_host_rpr(struct rtwx_softc* sc)
{
	rtwx_write32_mask(sc, R_AX_WDRLS_CFG, B_AX_WDRLS_MODE_MASK,
		RTW89_RPR_MODE_POH);
	rtwx_write32_set(sc, R_AX_RLSRPT0_CFG0, B_AX_RLSRPT0_FLTR_MAP_MASK);
	rtwx_write32_mask(sc, R_AX_RLSRPT0_CFG1, B_AX_RLSRPT0_AGGNUM_MASK, 30);
	rtwx_write32_mask(sc, R_AX_RLSRPT0_CFG1, B_AX_RLSRPT0_TO_MASK, 255);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


//	#pragma mark - after the PHY init (mac.c:6290-6343)


/*!	rtw89_mac_cfg_ppdu_status_ax(rtwdev, 0, true) (mac.c:6290-6311): PPDU
	status reports with MAC info, PLCP header and CRC32, forwarded to the
	host. On the AX generation cfg_phy_rpt and set_edcca_mode are NULL
	(mac.c:7498-7500), so rtw89_mac_set_edcca_mode_bands() and
	rtw89_mac_cfg_phy_rpt_bands() do nothing.
*/
status_t
rtwx_mac_cfg_ppdu_status(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_check_cmac_en(sc);
	if (status != B_OK)
		return status;

	rtwx_write32(sc, R_AX_PPDU_STAT, B_AX_PPDU_STAT_RPT_EN
		| B_AX_APP_MAC_INFO_RPT | B_AX_APP_PLCP_HDR_RPT
		| B_AX_PPDU_STAT_RPT_CRC32);
	rtwx_write32_mask(sc, R_AX_HW_RPT_FWD, B_AX_FWD_PPDU_STAT_MASK,
		RTW89_PRPT_DEST_HOST);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/*!	__rtw89_mac_update_rts_threshold() (mac.c:6313-6343) for band 0 with
	mac80211's default threshold (none): 88 >> 5 and 4080 >> 4.
*/
void
rtwx_mac_update_rts_threshold(struct rtwx_softc* sc)
{
	rtwx_write16_mask(sc, R_AX_AGG_LEN_HT_0, B_AX_RTS_TXTIME_TH_MASK,
		min_c(88 >> 5, 255));
	rtwx_write16_mask(sc, R_AX_AGG_LEN_HT_0, B_AX_RTS_LEN_TH_MASK,
		min_c(4080 >> 4, 255));
}


/*!	rtw89_mac_set_rx_fltr() (mac.c:2678-2690) for MAC 0: the filter bits,
	keeping the maximum MPDU length the CMAC init set.
*/
void
rtwx_mac_set_rx_fltr(struct rtwx_softc* sc, uint32_t rxFilter)
{
	uint32_t value = rtwx_read32(sc, R_AX_RX_FLTR_OPT);
	value = (value & ~B_AX_RX_FLTR_CFG_MASK) | (rxFilter & B_AX_RX_FLTR_CFG_MASK);
	rtwx_write32(sc, R_AX_RX_FLTR_OPT, value);
}


//	#pragma mark - scheduler TX (mac.c:3336-3494)


/*!	rtw89_mac_stop_sch_tx(rtwdev, 0, &tx_en, RTW89_SCH_TX_SEL_ALL)
	(mac.c:3420-3456) with rtw89_set_hw_sch_tx_en() (mac.c:3363-3383): the
	TX enable bits of band 0 are saved in \a _txEnable and cleared; with
	the firmware running that goes through it (rtwx_fw_sch_tx_en()).
*/
status_t
rtwx_mac_stop_sch_tx(struct rtwx_softc* sc, uint16_t* _txEnable)
{
	*_txEnable = rtwx_read16(sc, R_AX_CTN_TXEN);

	status_t status = rtwx_mac_check_cmac_en(sc);
	if (status != B_OK)
		return status;
	return rtwx_fw_sch_tx_en(sc, 0, B_AX_CTN_TXEN_ALL_MASK);
}


/* rtw89_mac_resume_sch_tx() (mac.c:3485-3494) */
status_t
rtwx_mac_resume_sch_tx(struct rtwx_softc* sc, uint16_t txEnable)
{
	status_t status = rtwx_mac_check_cmac_en(sc);
	if (status != B_OK)
		return status;
	return rtwx_fw_sch_tx_en(sc, txEnable, B_AX_CTN_TXEN_ALL_MASK);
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
