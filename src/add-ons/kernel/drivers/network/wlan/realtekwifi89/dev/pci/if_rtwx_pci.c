/*
 * Copyright(c) 2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The PCIe host interface of the RTL8852B (generation AX): the pre-init
 * the MAC needs before a firmware download, the DMA rings, the firmware
 * command channel (CH12) and stopping the DMA again. Ported from Linux
 * v7.3.9 (commit d88db0afbbce) drivers/net/wireless/realtek/rtw89: pci.c,
 * pci.h, mac.h, core.c and rtw8852be.c. Those files are licensed GPL-2.0
 * OR BSD-3-Clause; they are used here under BSD-3-Clause. The comments
 * give the file and line each function comes from.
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


/* TX descriptor body of a firmware command (txrx.h:69-97) */
#define RTW89_TXWD_BODY0_FW_DL		BIT(20)
#define RTW89_TXWD_BODY0_CHANNEL_DMA	GENMASK(19, 16)
#define RTW89_TXWD_BODY2_TXPKT_SIZE	GENMASK(13, 0)
#define RTW89_DMA_H2C				12		// core.h:5019

#define RTWX_FWCMD_TIMEOUT			100000	// us, waiting for CH12 slots


/*!	The TX channels the 8852B uses, in rtw89's ring order: registers from
	rtw89_pci_ch_dma_addr_set (pci.c:1093-1114), BD RAM partition from
	rtw89_bd_ram_table_single (pci.c:1711-1719).
*/
static const struct {
	uint32_t	num;
	uint32_t	index;
	uint32_t	bdram;
	uint32_t	desaLow;
	uint8_t		start;
	uint8_t		max;
	uint8_t		min;
} kTxChannels[RTWX_TXCH_NUM] = {
	{ R_AX_ACH0_TXBD_NUM, R_AX_ACH0_TXBD_IDX, R_AX_ACH0_BDRAM_CTRL,
		R_AX_ACH0_TXBD_DESA_L, 0, 5, 2 },
	{ R_AX_ACH1_TXBD_NUM, R_AX_ACH1_TXBD_IDX, R_AX_ACH1_BDRAM_CTRL,
		R_AX_ACH1_TXBD_DESA_L, 5, 5, 2 },
	{ R_AX_ACH2_TXBD_NUM, R_AX_ACH2_TXBD_IDX, R_AX_ACH2_BDRAM_CTRL,
		R_AX_ACH2_TXBD_DESA_L, 10, 5, 2 },
	{ R_AX_ACH3_TXBD_NUM, R_AX_ACH3_TXBD_IDX, R_AX_ACH3_BDRAM_CTRL,
		R_AX_ACH3_TXBD_DESA_L, 15, 5, 2 },
	{ R_AX_CH8_TXBD_NUM, R_AX_CH8_TXBD_IDX, R_AX_CH8_BDRAM_CTRL,
		R_AX_CH8_TXBD_DESA_L, 20, 4, 1 },
	{ R_AX_CH9_TXBD_NUM, R_AX_CH9_TXBD_IDX, R_AX_CH9_BDRAM_CTRL,
		R_AX_CH9_TXBD_DESA_L, 24, 4, 1 },
	{ R_AX_CH12_TXBD_NUM, R_AX_CH12_TXBD_IDX, R_AX_CH12_BDRAM_CTRL,
		R_AX_CH12_TXBD_DESA_L, 28, 4, 1 },
};

static const struct {
	const char*	name;
	uint32_t	num;
	uint32_t	index;
	uint32_t	desaLow;
} kRxChannels[RTWX_RXCH_NUM] = {
	{ "RXQ", R_AX_RXQ_RXBD_NUM, R_AX_RXQ_RXBD_IDX, R_AX_RXQ_RXBD_DESA_L },
	{ "RPQ", R_AX_RPQ_RXBD_NUM, R_AX_RPQ_RXBD_IDX, R_AX_RPQ_RXBD_DESA_L },
};


static struct rtwx_pci_bd*
rtwx_tx_bd(struct rtwx_softc* sc, int channel, uint32_t index)
{
	return (struct rtwx_pci_bd*)sc->sc_txbd.vaddr
		+ channel * RTW89_PCI_TXBD_NUM_MAX + index;
}


//	#pragma mark - rings (pci.c:3512-3830)


/*!	Allocates the descriptor rings, the RX buffers and the H2C buffers and
	points every RX descriptor at its buffer, as rtw89_pci_alloc_tx_rings(),
	rtw89_pci_alloc_rx_rings() and rtw89_pci_init_rx_bd() do.
*/
status_t
rtwx_pci_alloc_rings(struct rtwx_softc* sc)
{
	status_t status = rtwx_dma_init(sc);
	if (status != B_OK)
		return status;

	status = rtwx_dma_alloc(sc, &sc->sc_txbd,
		RTWX_TXCH_NUM * RTW89_PCI_TXBD_NUM_MAX * RTWX_DMA_DESC_SIZE,
		B_PAGE_SIZE, "tx descriptors");
	if (status == B_OK) {
		status = rtwx_dma_alloc(sc, &sc->sc_rxbd,
			RTWX_RXCH_NUM * RTWX_RXBD_NUM * RTWX_DMA_DESC_SIZE, B_PAGE_SIZE,
			"rx descriptors");
	}
	if (status == B_OK) {
		status = rtwx_dma_alloc(sc, &sc->sc_rxbuf,
			RTWX_RXCH_NUM * RTWX_RXBD_NUM * RTWX_RX_BUF_STRIDE, B_PAGE_SIZE,
			"rx buffers");
	}
	if (status == B_OK) {
		status = rtwx_dma_alloc(sc, &sc->sc_h2cbuf,
			RTW89_PCI_TXBD_NUM_MAX * RTWX_H2C_SLOT_SIZE, B_PAGE_SIZE,
			"h2c buffers");
	}
	if (status != B_OK) {
		rtwx_pci_free_rings(sc);
		return status;
	}

	struct rtwx_pci_bd* rx = (struct rtwx_pci_bd*)sc->sc_rxbd.vaddr;
	for (int i = 0; i < RTWX_RXCH_NUM * RTWX_RXBD_NUM; i++) {
		rx[i].length = htole16(RTW89_PCI_RX_BUF_SIZE);
		rx[i].option = 0;
		rx[i].address = htole32((uint32_t)sc->sc_rxbuf.paddr
			+ i * RTWX_RX_BUF_STRIDE);
	}
	rtwx_dma_sync(sc, &sc->sc_rxbd, BUS_DMASYNC_PREWRITE);
	rtwx_dma_sync(sc, &sc->sc_rxbuf, BUS_DMASYNC_PREREAD);

	sc->sc_h2c_wp = 0;
	sc->sc_rx_rp[0] = sc->sc_rx_rp[1] = 0;
	return B_OK;
}


/*!	Frees the DMA memory, unless the device may still access it: then it
	is leaked on purpose.
*/
void
rtwx_pci_free_rings(struct rtwx_softc* sc)
{
	if (sc->sc_dma_running) {
		RTWX_LOG("dma: DMA was not stopped, leaking %" B_PRIu64 " bytes of "
			"DMA memory rather than freeing it", (uint64_t)(sc->sc_txbd.size
				+ sc->sc_rxbd.size + sc->sc_rxbuf.size + sc->sc_h2cbuf.size));
		return;
	}

	rtwx_dma_free(sc, &sc->sc_h2cbuf);
	rtwx_dma_free(sc, &sc->sc_rxbuf);
	rtwx_dma_free(sc, &sc->sc_rxbd);
	rtwx_dma_free(sc, &sc->sc_txbd);
	rtwx_dma_fini(sc);
}


/*!	rtw89_pci_reset_trx_rings() (pci.c:1776-1855) for the 8852B: no grouped
	BD addresses, RX index not preset (rx_ring_eq_is_full is false), no
	WP selection register (rtw8852be.c:30-48).
*/
static void
rtwx_pci_reset_trx_rings(struct rtwx_softc* sc)
{
	for (int i = 0; i < RTWX_TXCH_NUM; i++) {
		uint32_t address = (uint32_t)sc->sc_txbd.paddr
			+ i * RTW89_PCI_TXBD_NUM_MAX * RTWX_DMA_DESC_SIZE;

		rtwx_write16(sc, kTxChannels[i].num, RTW89_PCI_TXBD_NUM_MAX);
		rtwx_write32(sc, kTxChannels[i].bdram,
			FIELD_PREP(BDRAM_SIDX_MASK, kTxChannels[i].start)
				| FIELD_PREP(BDRAM_MAX_MASK, kTxChannels[i].max)
				| FIELD_PREP(BDRAM_MIN_MASK, kTxChannels[i].min));
		rtwx_write32(sc, kTxChannels[i].desaLow, address);
		rtwx_write32(sc, kTxChannels[i].desaLow + 4, 0);
	}
	sc->sc_h2c_wp = 0;

	for (int i = 0; i < RTWX_RXCH_NUM; i++) {
		uint32_t address = (uint32_t)sc->sc_rxbd.paddr
			+ i * RTWX_RXBD_NUM * RTWX_DMA_DESC_SIZE;

		rtwx_write16(sc, kRxChannels[i].num, RTWX_RXBD_NUM);
		rtwx_write32(sc, kRxChannels[i].desaLow, address);
		rtwx_write32(sc, kRxChannels[i].desaLow + 4, 0);
		sc->sc_rx_rp[i] = 0;
	}
}


//	#pragma mark - DMA control (pci.c:2091-2118, 2867-2950, 47-58, 249-275)


/* rtw89_mac_ctrl_hci_dma_trx() (mac.h:1642-1653) */
void
rtwx_mac_ctrl_hci_dma_trx(struct rtwx_softc* sc, bool enable)
{
	if (enable) {
		rtwx_write32_set(sc, R_AX_HCI_FUNC_EN,
			B_AX_HCI_TXDMA_EN | B_AX_HCI_RXDMA_EN);
	} else {
		rtwx_write32_clr(sc, R_AX_HCI_FUNC_EN,
			B_AX_HCI_TXDMA_EN | B_AX_HCI_RXDMA_EN);
	}
}


/* rtw89_pci_ctrl_dma_all(): rtw89_pci_ctrl_dma_io() and _trx() */
static void
rtwx_pci_ctrl_dma_all(struct rtwx_softc* sc, bool enable)
{
	if (enable) {
		rtwx_write32_clr(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_PCIEIO);
		rtwx_write32_set(sc, R_AX_PCIE_INIT_CFG1,
			B_AX_RXHCI_EN | B_AX_TXHCI_EN);
	} else {
		rtwx_write32_set(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_PCIEIO);
		rtwx_write32_clr(sc, R_AX_PCIE_INIT_CFG1,
			B_AX_RXHCI_EN | B_AX_TXHCI_EN);
	}
}


/*!	rtw89_pci_poll_dma_all_idle(): the TX channels of DMA_BUSY1, then RXQ
	and RPQ, which the 8852B also reports in DMA_BUSY1 (rtw8852be.c:40-43).
	rtw89 polls every 10 us for 100 us.
*/
static status_t
rtwx_pci_poll_dma_all_idle(struct rtwx_softc* sc, bigtime_t timeout)
{
	status_t status = rtwx_poll32(sc, R_AX_PCIE_DMA_BUSY1, DMA_BUSY1_CHECK_V1,
		false, 10, timeout, NULL);
	if (status != B_OK) {
		RTWX_LOG("pci: txdma ch busy");
		return status;
	}
	status = rtwx_poll32(sc, R_AX_PCIE_DMA_BUSY1,
		B_AX_RXQ_BUSY | B_AX_RPQ_BUSY, false, 10, timeout, NULL);
	if (status != B_OK)
		RTWX_LOG("pci: rxdma ch busy");
	return status;
}


/* rtw89_pci_clr_idx_all_ax() for the 8852B */
static void
rtwx_pci_clr_idx_all(struct rtwx_softc* sc)
{
	rtwx_write32_set(sc, R_AX_TXBD_RWPTR_CLR1, B_AX_CLR_ACH0_IDX
		| B_AX_CLR_ACH1_IDX | B_AX_CLR_ACH2_IDX | B_AX_CLR_ACH3_IDX
		| B_AX_CLR_CH8_IDX | B_AX_CLR_CH9_IDX | B_AX_CLR_CH12_IDX);
	rtwx_write32_set(sc, R_AX_RXBD_RWPTR_CLR,
		B_AX_CLR_RXQ_IDX | B_AX_CLR_RPQ_IDX);
}


/*!	rtw89_pci_mode_op() (pci.c:2953-3033) with the 8852B settings:
	truncated TX and RX BDs (only the 8852A CBV writes the trunc bits),
	packet RXBD mode, 2048-byte TX and 128-byte RX bursts, multi-tag mode
	with 8 tags, 256 ns WD DMA intervals.
*/
static void
rtwx_pci_mode_op(struct rtwx_softc* sc)
{
	rtwx_write32_clr(sc, R_AX_PCIE_INIT_CFG1, B_AX_RXBD_MODE);

	rtwx_write32_mask(sc, R_AX_PCIE_INIT_CFG1, B_AX_PCIE_MAX_TXDMA_MASK,
		MAC_AX_TX_BURST_2048B);
	rtwx_write32_mask(sc, R_AX_PCIE_INIT_CFG1, B_AX_PCIE_MAX_RXDMA_MASK,
		MAC_AX_RX_BURST_128B);

	rtwx_write32(sc, R_AX_PCIE_INIT_CFG1,
		rtwx_read32(sc, R_AX_PCIE_INIT_CFG1) | B_AX_LATENCY_CONTROL);

	rtwx_write32_mask(sc, R_AX_PCIE_EXP_CTRL, B_AX_MAX_TAG_NUM,
		MAC_AX_TAG_NUM_8);

	rtwx_write32_mask(sc, R_AX_PCIE_INIT_CFG2, B_AX_WD_ITVL_IDLE,
		MAC_AX_WD_DMA_INTVL_256NS);
	rtwx_write32_mask(sc, R_AX_PCIE_INIT_CFG2, B_AX_WD_ITVL_ACT,
		MAC_AX_WD_DMA_INTVL_256NS);

	rtwx_write32_set(sc, R_AX_TX_ADDRESS_INFO_MODE_SETTING,
		B_AX_HOST_ADDR_INFO_8B_SEL);
	rtwx_write32_clr(sc, R_AX_PKTIN_SETTING, B_AX_WD_ADDR_INFO_LENGTH);
}


/* rtw89_pci_rst_bdram_ax() (pci.c:47-58) */
static status_t
rtwx_pci_rst_bdram(struct rtwx_softc* sc)
{
	rtwx_write32_set(sc, R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM);
	return rtwx_poll32(sc, R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM, false, 1,
		RTW89_PCI_POLL_BDRAM_RST_CNT, NULL);
}


/*!	rtw89_pci_ctrl_txdma_ch_ax() and rtw89_pci_ctrl_txdma_fw_ch_ax()
	(pci.c:249-275); the 8852B has no DMA_STOP2.
*/
static void
rtwx_pci_ctrl_txdma_ch(struct rtwx_softc* sc, bool enable)
{
	if (enable)
		rtwx_write32_clr(sc, R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1);
	else
		rtwx_write32_set(sc, R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1);
}


static void
rtwx_pci_ctrl_txdma_fw_ch(struct rtwx_softc* sc, bool enable)
{
	if (enable)
		rtwx_write32_clr(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_CH12);
	else
		rtwx_write32_set(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_CH12);
}


//	#pragma mark - PCIe PHY and configuration (pci.c:2120-2310)


/* rtw89_pci_check_mdio() */
static status_t
rtwx_pci_check_mdio(struct rtwx_softc* sc, uint8_t address, uint8_t speed,
	uint16_t rwBit)
{
	rtwx_write8(sc, R_AX_MDIO_CFG, address & 0x1F);

	uint16_t value = rtwx_read16(sc, R_AX_MDIO_CFG);
	uint16_t page;
	if (speed == PCIE_PHY_GEN1)
		page = address < 0x20 ? MDIO_PG0_G1 : MDIO_PG1_G1;
	else if (speed == PCIE_PHY_GEN2)
		page = address < 0x20 ? MDIO_PG0_G2 : MDIO_PG1_G2;
	else {
		RTWX_LOG("pci: mdio: bad speed %u", speed);
		return B_BAD_VALUE;
	}
	value = (value & ~B_AX_MDIO_PHY_ADDR_MASK)
		| FIELD_PREP(B_AX_MDIO_PHY_ADDR_MASK, page);
	rtwx_write16(sc, R_AX_MDIO_CFG, value);
	rtwx_write16_set(sc, R_AX_MDIO_CFG, rwBit);

	bigtime_t waited = 0;
	while ((rtwx_read16(sc, R_AX_MDIO_CFG) & rwBit) != 0) {
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (waited >= 2000) {
			RTWX_LOG("pci: mdio 0x%x timeout", address);
			return B_TIMED_OUT;
		}
		rtwx_delay(10);
		waited += 10;
	}
	return B_OK;
}


static status_t
rtwx_pci_read16_mdio(struct rtwx_softc* sc, uint8_t address, uint8_t speed,
	uint16_t* _value)
{
	status_t status = rtwx_pci_check_mdio(sc, address, speed,
		B_AX_MDIO_RFLAG);
	if (status != B_OK)
		return status;
	*_value = rtwx_read16(sc, R_AX_MDIO_RDATA);
	return B_OK;
}


static status_t
rtwx_pci_write16_mdio(struct rtwx_softc* sc, uint8_t address, uint16_t data,
	uint8_t speed)
{
	rtwx_write16(sc, R_AX_MDIO_WDATA, data);
	return rtwx_pci_check_mdio(sc, address, speed, B_AX_MDIO_WFLAG);
}


/* rtw89_write16_mdio_mask() */
static status_t
rtwx_pci_write16_mdio_mask(struct rtwx_softc* sc, uint8_t address,
	uint16_t mask, uint16_t data, uint8_t speed)
{
	uint16_t value;
	status_t status = rtwx_pci_read16_mdio(sc, address, speed, &value);
	if (status != B_OK)
		return status;
	value = (value & ~mask) | ((data << __builtin_ctz(mask)) & mask);
	return rtwx_pci_write16_mdio(sc, address, value, speed);
}


/*!	rtw89_pci_auto_refclk_cal(rtwdev, false) (pci.c:2400-2549), the part
	that runs without autook: with L1 BD disabled meanwhile, clear the
	calibration enable of the PHY.
*/
static status_t
rtwx_pci_auto_refclk_cal(struct rtwx_softc* sc)
{
	device_t dev = sc->sc_dev;
	uint8_t rate = pci_read_config(dev, RTW89_PCIE_PHY_RATE, 1);
	uint8_t speed;

	if (FIELD_GET(RTW89_PCIE_PHY_RATE_MASK, rate) == 0x1)
		speed = PCIE_PHY_GEN1;
	else if (FIELD_GET(RTW89_PCIE_PHY_RATE_MASK, rate) == 0x2)
		speed = PCIE_PHY_GEN2;
	else {
		RTWX_LOG("pci: PCIe PHY rate 0x%x not supported", rate);
		return B_NOT_SUPPORTED;
	}

	uint8_t l1Control = pci_read_config(dev, RTW89_PCIE_L1_CTRL, 1);
	bool l1 = (l1Control & RTW89_PCIE_BIT_L1) != 0;
	if (l1) {
		pci_write_config(dev, RTW89_PCIE_L1_CTRL,
			l1Control & ~RTW89_PCIE_BIT_L1, 1);
	}

	uint16_t value;
	status_t status = rtwx_pci_read16_mdio(sc, RAC_CTRL_PPR_V1, speed, &value);
	if (status == B_OK && (value & B_AX_CALIB_EN) != 0) {
		status = rtwx_pci_write16_mdio(sc, RAC_CTRL_PPR_V1,
			value & ~B_AX_CALIB_EN, speed);
	}

	if (l1)
		pci_write_config(dev, RTW89_PCIE_L1_CTRL, l1Control, 1);
	return status;
}


/* rtw89_pci_power_wake_ax() (pci.c:2733-2739) */
void
rtwx_pci_power_wake(struct rtwx_softc* sc, bool up)
{
	if (up)
		rtwx_write32_set(sc, R_AX_HCI_OPT_CTRL, BIT_WAKE_CTRL);
	else
		rtwx_write32_clr(sc, R_AX_HCI_OPT_CTRL, BIT_WAKE_CTRL);
}


/* rtw89_pci_set_lbc() (pci.c:2795-2812): lbc_en and a 2 ms timer */
static void
rtwx_pci_set_lbc(struct rtwx_softc* sc)
{
	uint32_t lbc = rtwx_read32(sc, R_AX_LBC_WATCHDOG);
	lbc = (lbc & ~B_AX_LBC_TIMER)
		| FIELD_PREP(B_AX_LBC_TIMER, MAC_AX_LBC_TMR_2MS);
	lbc |= B_AX_LBC_FLAG | B_AX_LBC_EN;
	rtwx_write32(sc, R_AX_LBC_WATCHDOG, lbc);
	rtwx_write32_set(sc, R_AX_LBC_WATCHDOG, lbc);
}


/*!	rtw89_pci_ops_mac_pre_init_ax() (pci.c:3070-3144) for the 8852B. Of the
	PHY and power helpers it calls, these apply to the 8852B ("885xb"):
	l1off_pwroff, aphy_pwrcut, hci_ldo, dphy_delay, autok_x,
	auto_refclk_cal, power_wake, set_sic, set_lbc, set_dbg, set_keep_reg.
	The others (ber, rxdma_prefth, deglitch, l2_rxen_lat, autoload_hang,
	l12_vmain, gen2_force_ib, l1_ent_lat, wd_exit_l1, set_io_rcy) are
	for the 8852A, the 8852C, or quirks the 8852BE does not have
	(pci.c:2551-2864).
*/
status_t
rtwx_pci_mac_pre_init(struct rtwx_softc* sc)
{
	// rtw89_pci_l1off_pwroff(), _aphy_pwrcut(), _hci_ldo()
	rtwx_write32_clr(sc, R_AX_PCIE_PS_CTRL, B_AX_L1OFF_PWR_OFF_EN);
	rtwx_write32_clr(sc, R_AX_SYS_PW_CTRL, B_AX_PSUS_OFF_CAPC_EN);
	rtwx_write32_set(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_L2_CTRL_LDO_HCI);
	rtwx_write32_clr(sc, R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_WLSUS_AFT_PDN);

	// rtw89_pci_dphy_delay(): rtw89 ignores its result
	rtwx_pci_write16_mdio_mask(sc, RAC_REG_REV2, BAC_CMU_EN_DLY_MASK,
		PCIE_DPHY_DLY_25US, PCIE_PHY_GEN1);

	// rtw89_pci_autok_x()
	status_t status = rtwx_pci_write16_mdio_mask(sc, RAC_REG_FLD_0,
		BAC_AUTOK_N_MASK, PCIE_AUTOK_4, PCIE_PHY_GEN1);
	if (status != B_OK) {
		RTWX_LOG("pci: pcie autok_x failed");
		return status;
	}

	status = rtwx_pci_auto_refclk_cal(sc);
	if (status != B_OK) {
		RTWX_LOG("pci: pcie autok failed");
		return status;
	}

	rtwx_pci_power_wake(sc, true);

	// rtw89_pci_set_sic(), _set_lbc(), _set_dbg(), _set_keep_reg()
	rtwx_write32_clr(sc, R_AX_PCIE_EXP_CTRL, B_AX_SIC_EN_FORCE_CLKREQ);
	rtwx_pci_set_lbc(sc);
	rtwx_write32_set(sc, R_AX_PCIE_DBG_CTRL,
		B_AX_ASFF_FULL_NO_STK | B_AX_EN_STUCK_DBG);
	rtwx_write32_mask(sc, R_AX_PCIE_EXP_CTRL,
		B_AX_EN_STUCK_DBG | B_AX_ASFF_FULL_NO_STK, B_AX_EN_STUCK_DBG);
	rtwx_write32_set(sc, R_AX_PCIE_INIT_CFG1,
		B_AX_PCIE_TXRST_KEEP_REG | B_AX_PCIE_RXRST_KEEP_REG);

	rtwx_write32_set(sc, R_AX_PCIE_DMA_STOP1, B_AX_STOP_WPDMA);

	// stop DMA activities
	rtwx_pci_ctrl_dma_all(sc, false);
	status = rtwx_pci_poll_dma_all_idle(sc, 100);
	if (status != B_OK) {
		RTWX_LOG("pci: poll pcie dma all idle failed");
		return status;
	}

	rtwx_pci_clr_idx_all(sc);
	rtwx_pci_mode_op(sc);

	// fill TRX BD indexes (rtw89_pci_ops_reset())
	rtwx_pci_reset_trx_rings(sc);

	status = rtwx_pci_rst_bdram(sc);
	if (status != B_OK) {
		RTWX_LOG("pci: reset bdram busy");
		return status;
	}

	// disable all channels except the FW CMD channel to download firmware
	rtwx_pci_ctrl_txdma_ch(sc, false);
	rtwx_pci_ctrl_txdma_fw_ch(sc, true);

	// start DMA activities
	rtwx_pci_ctrl_dma_all(sc, true);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/* rtw89_pci_ltr_is_err_reg_val() (pci.h:1731-1734) */
static bool
rtwx_pci_ltr_is_err_reg_val(uint32_t value)
{
	return value == 0xffffffff || value == RTW89_R32_EA;
}


/*!	rtw89_pci_ltr_set(rtwdev, true) (pci.c:3153-3185), the ltr_set of the
	8852BE (rtw8852be.c:61): programs the LTR latencies when the host
	enabled LTR in the device control 2 register
	(rtw89_pci_dev_ltr_enabled(), pci.c:3042-3051).
*/
static status_t
rtwx_pci_ltr_set(struct rtwx_softc* sc)
{
	int cap;
	if (pci_find_cap(sc->sc_dev, PCI_CAP_PCIEXPRESS, &cap) != 0)
		return B_OK;
	uint16_t control2 = pci_read_config(sc->sc_dev, cap + PCI_PCIE_DCSR2, 2);
	if ((control2 & PCI_PCIE_DCSR2_LTREN) == 0) {
		RTWX_LOG("pci: LTR not enabled by the host, not set");
		return B_OK;
	}

	static const uint32_t kRegisters[] = {
		R_AX_LTR_CTRL_0, R_AX_LTR_CTRL_1, R_AX_LTR_IDLE_LATENCY,
		R_AX_LTR_ACTIVE_LATENCY
	};
	for (size_t i = 0; i < nitems(kRegisters); i++) {
		uint32_t value = rtwx_read32_data(sc, kRegisters[i]);
		if (rtwx_pci_ltr_is_err_reg_val(value)) {
			RTWX_LOG("pci: LTR register 0x%04x reads 0x%08x", kRegisters[i],
				value);
			return B_BAD_VALUE;
		}
	}

	rtwx_write32_set(sc, R_AX_LTR_CTRL_0,
		B_AX_LTR_HW_EN | B_AX_LTR_EN | B_AX_LTR_WD_NOEMP_CHK);
	rtwx_write32_mask(sc, R_AX_LTR_CTRL_0, B_AX_LTR_SPACE_IDX_MASK,
		PCI_LTR_SPC_500US);
	rtwx_write32_mask(sc, R_AX_LTR_CTRL_0, B_AX_LTR_IDLE_TIMER_IDX_MASK,
		PCI_LTR_IDLE_TIMER_3_2MS);
	rtwx_write32_mask(sc, R_AX_LTR_CTRL_1, B_AX_LTR_RX0_TH_MASK, 0x28);
	rtwx_write32_mask(sc, R_AX_LTR_CTRL_1, B_AX_LTR_RX1_TH_MASK, 0x28);
	rtwx_write32(sc, R_AX_LTR_IDLE_LATENCY, 0x90039003);
	rtwx_write32(sc, R_AX_LTR_ACTIVE_LATENCY, 0x880b880b);
	return B_OK;
}


/*!	rtw89_pci_ops_mac_post_init_ax() (pci.c:3238-3268) for the 8852B: LTR,
	8-byte address info, TX DMA of all channels on, and the PCIe IO and
	WPDMA stops released. The RX rings stay as rtwx_pci_mac_pre_init() set
	them up.
*/
status_t
rtwx_pci_mac_post_init(struct rtwx_softc* sc)
{
	status_t status = rtwx_pci_ltr_set(sc);
	if (status != B_OK) {
		RTWX_LOG("pci: pci ltr set fail");
		return status;
	}

	rtwx_write32_set(sc, R_AX_TX_ADDRESS_INFO_MODE_SETTING,
		B_AX_HOST_ADDR_INFO_8B_SEL);
	rtwx_write32_clr(sc, R_AX_PKTIN_SETTING, B_AX_WD_ADDR_INFO_LENGTH);

	rtwx_pci_ctrl_txdma_ch(sc, true);
	rtwx_write32_clr(sc, R_AX_PCIE_DMA_STOP1,
		B_AX_STOP_WPDMA | B_AX_STOP_PCIEIO);

	RTWX_LOG("pci: post init: LTR_CTRL_0 0x%08x LTR_CTRL_1 0x%08x, "
		"PCIE_INIT_CFG1 0x%08x, DMA_STOP1 0x%08x",
		rtwx_read32(sc, R_AX_LTR_CTRL_0), rtwx_read32(sc, R_AX_LTR_CTRL_1),
		rtwx_read32(sc, R_AX_PCIE_INIT_CFG1),
		rtwx_read32(sc, R_AX_PCIE_DMA_STOP1));
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


//	#pragma mark - firmware command channel (pci.c:1332-1680, core.c)


static uint32_t
rtwx_pci_fwcmd_hw_index(struct rtwx_softc* sc)
{
	return FIELD_GET(TXBD_HW_IDX_MASK,
		rtwx_read32(sc, kTxChannels[RTWX_TXCH_CH12].index));
}


/*!	rtw89_h2c_tx() (core.c) through rtw89_pci_tx_write(),
	rtw89_pci_fwcmd_submit() and __rtw89_pci_tx_kick_off(): a 24-byte TX
	descriptor body (channel 12, "fw_dl" for download packets, packet size)
	in front of \a data, one TX BD with the LS bit, then the new host index.
	Each BD has its own H2C buffer. rtw89 keeps a buffer for
	RTW89_PCI_MULTITAG more BDs after the hardware has passed it
	(rtw89_pci_release_fwcmd(), pci.c:100-130); so does this, by waiting
	for that many free BDs before reusing one.
*/
status_t
rtwx_pci_fwcmd_tx(struct rtwx_softc* sc, const void* data, uint32_t length,
	bool download)
{
	if (RTWX_H2C_DESC_SIZE + length > RTWX_H2C_SLOT_SIZE)
		return B_BAD_VALUE;

	uint32_t wp = sc->sc_h2c_wp;
	bigtime_t waited = 0;
	for (;;) {
		uint32_t hw = rtwx_pci_fwcmd_hw_index(sc);
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		uint32_t free = (hw + RTW89_PCI_TXBD_NUM_MAX - wp - 1)
			% RTW89_PCI_TXBD_NUM_MAX;
		if (free > RTW89_PCI_MULTITAG)
			break;
		if (waited >= RTWX_FWCMD_TIMEOUT) {
			RTWX_LOG("pci: no tx fwcmd resource (host %u, hw %u)", wp, hw);
			return B_TIMED_OUT;
		}
		rtwx_delay(10);
		waited += 10;
	}

	uint8_t* slot = (uint8_t*)sc->sc_h2cbuf.vaddr + wp * RTWX_H2C_SLOT_SIZE;
	uint32_t* body = (uint32_t*)slot;
	memset(slot, 0, RTWX_H2C_DESC_SIZE);
	body[0] = htole32(FIELD_PREP(RTW89_TXWD_BODY0_CHANNEL_DMA, RTW89_DMA_H2C)
		| (download ? RTW89_TXWD_BODY0_FW_DL : 0));
	body[2] = htole32(FIELD_PREP(RTW89_TXWD_BODY2_TXPKT_SIZE, length));
	memcpy(slot + RTWX_H2C_DESC_SIZE, data, length);

	struct rtwx_pci_bd* bd = rtwx_tx_bd(sc, RTWX_TXCH_CH12, wp);
	bd->length = htole16(RTWX_H2C_DESC_SIZE + length);
	bd->option = htole16(RTW89_PCI_TXBD_OPT_LS);
	bd->address = htole32((uint32_t)sc->sc_h2cbuf.paddr
		+ wp * RTWX_H2C_SLOT_SIZE);

	rtwx_dma_sync(sc, &sc->sc_h2cbuf, BUS_DMASYNC_PREWRITE);
	rtwx_dma_sync(sc, &sc->sc_txbd, BUS_DMASYNC_PREWRITE);

	sc->sc_h2c_wp = (wp + 1) % RTW89_PCI_TXBD_NUM_MAX;
	rtwx_write16(sc, kTxChannels[RTWX_TXCH_CH12].index, sc->sc_h2c_wp);
	sc->sc_h2c_count++;
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/*!	Waits until the hardware has fetched every CH12 BD and the channel is
	no longer busy.
*/
status_t
rtwx_pci_wait_fwcmd_idle(struct rtwx_softc* sc)
{
	bigtime_t waited = 0;
	for (;;) {
		uint32_t hw = rtwx_pci_fwcmd_hw_index(sc);
		uint32_t busy = rtwx_read32(sc, R_AX_PCIE_DMA_BUSY1) & B_AX_CH12_BUSY;
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (hw == sc->sc_h2c_wp && busy == 0)
			return B_OK;
		if (waited >= RTWX_FWCMD_TIMEOUT) {
			RTWX_LOG("pci: fwcmd channel not idle (host %u, hw %u, busy %u)",
				sc->sc_h2c_wp, hw, busy != 0);
			return B_TIMED_OUT;
		}
		rtwx_delay(10);
		waited += 10;
	}
}


/*!	Logs what arrived on RXQ and RPQ: the hardware index (the TX index
	layout, as rtw89_pci_rxbd_recalc() reads it, pci.c:62-80, 146-157) and
	the first bytes of each new buffer. Nothing is handed back to the
	hardware.
*/
void
rtwx_pci_rx_peek(struct rtwx_softc* sc)
{
	rtwx_dma_sync(sc, &sc->sc_rxbuf, BUS_DMASYNC_POSTREAD);

	for (int ring = 0; ring < RTWX_RXCH_NUM; ring++) {
		uint32_t hw = FIELD_GET(TXBD_HW_IDX_MASK,
			rtwx_read32(sc, kRxChannels[ring].index));
		uint32_t count = (hw + RTWX_RXBD_NUM - sc->sc_rx_rp[ring])
			% RTWX_RXBD_NUM;
		RTWX_LOG("rx %s: hardware index %u, %u new buffers",
			kRxChannels[ring].name, hw, count);

		for (uint32_t i = 0; i < count && i < 8; i++) {
			uint32_t index = (sc->sc_rx_rp[ring] + i) % RTWX_RXBD_NUM;
			const uint8_t* b = (const uint8_t*)sc->sc_rxbuf.vaddr
				+ (ring * RTWX_RXBD_NUM + index) * RTWX_RX_BUF_STRIDE;
			RTWX_LOG("rx %s[%u]: %02x %02x %02x %02x %02x %02x %02x %02x "
				"%02x %02x %02x %02x %02x %02x %02x %02x",
				kRxChannels[ring].name, index, b[0], b[1], b[2], b[3], b[4],
				b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13],
				b[14], b[15]);
		}
		sc->sc_rx_rp[ring] = hw;
	}
}


//	#pragma mark - stop (pci.c:3053-3066)


/*!	rtw89_pci_ops_deinit(): no power wake, DMA stopped, indexes cleared;
	with all TX channels stopped first and the DMA verified idle before the
	indexes are cleared. rtw89 polls for 100 us (pci.c:2889-2932); a busy
	channel gets up to 100 ms here before the memory is given up for lost.
	ltr_set(false) does nothing (pci.c:3153-3158).
*/
status_t
rtwx_pci_deinit(struct rtwx_softc* sc)
{
	rtwx_pci_power_wake(sc, false);
	rtwx_pci_ctrl_txdma_ch(sc, false);
	rtwx_pci_ctrl_txdma_fw_ch(sc, false);
	rtwx_pci_ctrl_dma_all(sc, false);

	status_t status = rtwx_pci_poll_dma_all_idle(sc, 100000);
	if (status != B_OK)
		return status;

	rtwx_pci_clr_idx_all(sc);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}
