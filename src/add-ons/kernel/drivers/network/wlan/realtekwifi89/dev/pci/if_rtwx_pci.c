/*
 * Copyright(c) 2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The PCIe host interface of the RTL8852B (generation AX): the pre-init
 * the MAC needs before a firmware download, the DMA rings, the firmware
 * command channel (CH12), the host interrupts, the RX rings and stopping
 * the DMA again. Ported from Linux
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


/*!	Allocates the descriptor rings, the RX buffers, the H2C buffers and the
	TX slots (WD page and frame, see if_rtwx_tx.c) and points every RX
	descriptor at its buffer, as rtw89_pci_alloc_tx_rings(),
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
	// one allocation per ring: 2.8 MiB each, contiguous below 4 GB
	for (int ring = 0; ring < RTWX_RXCH_NUM && status == B_OK; ring++) {
		status = rtwx_dma_alloc(sc, &sc->sc_rxbuf[ring],
			RTWX_RXBD_NUM * RTWX_RX_BUF_STRIDE, B_PAGE_SIZE, "rx buffers");
	}
	if (status == B_OK) {
		status = rtwx_dma_alloc(sc, &sc->sc_h2cbuf,
			RTW89_PCI_TXBD_NUM_MAX * RTWX_H2C_SLOT_SIZE, B_PAGE_SIZE,
			"h2c buffers");
	}
	if (status == B_OK) {
		status = rtwx_dma_alloc(sc, &sc->sc_txbuf,
			rtwx_tx_slots_total() * RTWX_TX_SLOT_SIZE, B_PAGE_SIZE,
			"tx slots");
	}
	if (status != B_OK) {
		rtwx_pci_free_rings(sc);
		return status;
	}

	struct rtwx_pci_bd* rx = (struct rtwx_pci_bd*)sc->sc_rxbd.vaddr;
	for (int ring = 0; ring < RTWX_RXCH_NUM; ring++) {
		for (int i = 0; i < RTWX_RXBD_NUM; i++) {
			struct rtwx_pci_bd* bd = &rx[ring * RTWX_RXBD_NUM + i];
			bd->length = htole16(RTW89_PCI_RX_BUF_SIZE);
			bd->option = 0;
			bd->address = htole32((uint32_t)sc->sc_rxbuf[ring].paddr
				+ i * RTWX_RX_BUF_STRIDE);
		}
		rtwx_dma_sync(sc, &sc->sc_rxbuf[ring], BUS_DMASYNC_PREREAD);
	}
	rtwx_dma_sync(sc, &sc->sc_rxbd, BUS_DMASYNC_PREWRITE);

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
		RTWX_NOTE("dma: DMA was not stopped, leaking %" B_PRIu64 " bytes of "
			"DMA memory rather than freeing it", (uint64_t)(sc->sc_txbd.size
				+ sc->sc_rxbd.size + sc->sc_rxbuf[0].size
				+ sc->sc_rxbuf[1].size + sc->sc_h2cbuf.size
				+ sc->sc_txbuf.size));
		return;
	}

	rtwx_dma_free(sc, &sc->sc_txbuf);
	rtwx_dma_free(sc, &sc->sc_h2cbuf);
	for (int ring = 0; ring < RTWX_RXCH_NUM; ring++)
		rtwx_dma_free(sc, &sc->sc_rxbuf[ring]);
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


//	#pragma mark - TX rings (pci.c:87-98, 1222-1370)


/*!	The hardware index of TX ring \a ring (ACH0-3, CH8): the BDs before it
	have been fetched (rtw89_pci_txbd_recalc(), pci.c:87-98).
*/
uint32_t
rtwx_pci_tx_hw_index(struct rtwx_softc* sc, int ring)
{
	return FIELD_GET(TXBD_HW_IDX_MASK,
		rtwx_read32(sc, kTxChannels[ring].index));
}


/*!	rtw89_pci_get_avail_txbd_num() (pci.c:1222-1231): one BD is kept free
	to tell a full ring from an empty one.
*/
bool
rtwx_pci_tx_bd_available(struct rtwx_softc* sc, int ring)
{
	const struct rtwx_tx_ring* tx = &sc->sc_txq[ring];
	uint32_t used = (tx->wp + RTW89_PCI_TXBD_NUM_MAX - tx->rp)
		% RTW89_PCI_TXBD_NUM_MAX;
	return used < RTW89_PCI_TXBD_NUM_MAX - 1;
}


/*!	The end of rtw89_pci_txbd_submit() and __rtw89_pci_tx_kick_off()
	(pci.c:1590-1635, 1332-1345): BD \a index of \a ring points at the WD
	page, then the new host index \a wp is written.
*/
void
rtwx_pci_tx_submit(struct rtwx_softc* sc, int ring, uint32_t index,
	uint32_t wdAddress, uint32_t wdLength, uint32_t wp)
{
	struct rtwx_pci_bd* bd = rtwx_tx_bd(sc, ring, index);
	bd->length = htole16(wdLength);
	bd->option = htole16(RTW89_PCI_TXBD_OPT_LS);
	bd->address = htole32(wdAddress);
	rtwx_dma_sync(sc, &sc->sc_txbd, BUS_DMASYNC_PREWRITE);
	rtwx_write16(sc, kTxChannels[ring].index, wp);
}


//	#pragma mark - interrupts and RX rings (pci.c:146-157, 413-434, 697-1022)


/*!	rtw89_pci_config_intr_mask() (pci.c:3895-3921), not under recovery:
	halt C2H in HIMR0; TX DMA stuck, RXQ, RXP1, RPQ, RX DMA stuck, RX
	descriptor unavailable, RPQ BD full and the HS0 indication in
	PCIE_HIMR00; the HC10 indication in PCIE_HIMR10.
*/
void
rtwx_pci_config_intr_mask(struct rtwx_softc* sc)
{
	sc->sc_intrs[0] = B_AX_HALT_C2H_INT_EN;
	sc->sc_intrs[1] = B_AX_TXDMA_STUCK_INT_EN | B_AX_RXDMA_INT_EN
		| B_AX_RXP1DMA_INT_EN | B_AX_RPQDMA_INT_EN | B_AX_RXDMA_STUCK_INT_EN
		| B_AX_RDU_INT_EN | B_AX_RPQBD_FULL_INT_EN | B_AX_HS0ISR_IND_INT_EN;
	sc->sc_intrs[2] = B_AX_HC10ISR_IND_INT_EN;
}


/* rtw89_pci_enable_intr() (pci.c:853-859) */
void
rtwx_pci_enable_intr(struct rtwx_softc* sc)
{
	rtwx_write32(sc, R_AX_HIMR0, sc->sc_intrs[0]);
	rtwx_write32(sc, R_AX_PCIE_HIMR00, sc->sc_intrs[1]);
	rtwx_write32(sc, R_AX_PCIE_HIMR10, sc->sc_intrs[2]);
}


/*!	rtw89_pci_disable_intr() (pci.c:861-867). Also called from the
	interrupt check of glue.c, in interrupt context: register writes only.
*/
void
rtwx_pci_disable_intr(struct rtwx_softc* sc)
{
	rtwx_write32(sc, R_AX_HIMR0, 0);
	rtwx_write32(sc, R_AX_PCIE_HIMR00, 0);
	rtwx_write32(sc, R_AX_PCIE_HIMR10, 0);
}


/*!	rtw89_pci_recognize_intrs() (pci.c:774-786): the enabled status bits,
	written back to clear them.
*/
static void
rtwx_pci_recognize_intrs(struct rtwx_softc* sc, uint32_t isrs[3])
{
	isrs[0] = rtwx_read32_data(sc, R_AX_HISR0) & sc->sc_intrs[0];
	isrs[1] = rtwx_read32_data(sc, R_AX_PCIE_HISR00) & sc->sc_intrs[1];
	isrs[2] = rtwx_read32_data(sc, R_AX_PCIE_HISR10) & sc->sc_intrs[2];

	rtwx_write32(sc, R_AX_HISR0, isrs[0]);
	rtwx_write32(sc, R_AX_PCIE_HISR00, isrs[1]);
	rtwx_write32(sc, R_AX_PCIE_HISR10, isrs[2]);
}


/* rtw89_pci_isr_rxd_unavail() (pci.c:747-772), at debug level 3 */
static void
rtwx_pci_isr_rxd_unavail(struct rtwx_softc* sc)
{
	for (int ring = 0; ring < RTWX_RXCH_NUM; ring++) {
		uint32_t index = rtwx_read32(sc, kRxChannels[ring].index);
		uint32_t hw = FIELD_GET(TXBD_HW_IDX_MASK, index);
		uint32_t host = FIELD_GET(TXBD_HOST_IDX_MASK, index);

		RTWX_DPRINTF(3, "rx %s: descriptors unavailable%s, index 0x%08x",
			kRxChannels[ring].name,
			(hw + 1) % RTWX_RXBD_NUM == host ? " (ring full)" : "", index);
	}
}


/*!	rtw89_pci_rxbd_recalc() and the loops of rtw89_pci_rxbd_deliver() and
	rtw89_pci_release_tx(): hands on the buffers the hardware filled since
	the last call, at most \a budget, then gives them back by writing the
	host index. The 8852B neither presets the RX index nor checks RX tags
	(rtw8852be.c:29-31). Returns how many buffers were handled.
*/
static uint32_t
rtwx_pci_poll_rx_ring(struct rtwx_softc* sc, int ring, uint32_t budget)
{
	uint32_t index = rtwx_read32(sc, kRxChannels[ring].index);
	if (sc->sc_gone)
		return 0;

	uint32_t hw = FIELD_GET(TXBD_HW_IDX_MASK, index);
	if (hw >= RTWX_RXBD_NUM) {
		RTWX_NOTE("rx %s: hardware index %u is out of range, index 0x%08x",
			kRxChannels[ring].name, hw, index);
		return 0;
	}

	uint32_t rp = sc->sc_rx_rp[ring];
	uint32_t count = hw >= rp ? hw - rp : RTWX_RXBD_NUM - (rp - hw);
	if (count > budget)
		count = budget;
	if (count == 0)
		return 0;

	struct rtwx_dma_mem* buffers = &sc->sc_rxbuf[ring];
	rtwx_dma_sync(sc, buffers, BUS_DMASYNC_POSTREAD);
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t* buffer = (const uint8_t*)buffers->vaddr
			+ rp * RTWX_RX_BUF_STRIDE;
		if (ring == RTWX_RXCH_RXQ) {
			sc->sc_stats.rxq_buffers++;
			rtwx_rx_buffer(sc, buffer);
		} else {
			sc->sc_stats.rpq_buffers++;
			rtwx_rx_release_report(sc, buffer);
		}
		rp = (rp + 1) % RTWX_RXBD_NUM;
	}
	rtwx_dma_sync(sc, buffers, BUS_DMASYNC_PREREAD);

	sc->sc_rx_rp[ring] = rp;
	rtwx_write16(sc, kRxChannels[ring].index, rp);
	return count;
}


/* the error report of a halted firmware (mac.h:755-906) */
#define RTWX_ERR_SCENARIO(err)			((err) >> 28)
#define RTW89_RXI300_ERROR				1
#define RTW89_WCPU_CPU_EXCEPTION		2
#define RTW89_WCPU_ASSERTION			3
#define MAC_AX_ERR_L0_PROMOTE_TO_L1		0x0010
#define MAC_AX_ERR_L1_PREERR_DMAC		0x0999
#define MAC_AX_ERR_L1_ERR_DMAC			0x1000
#define MAC_AX_ERR_L1_PROMOTE_TO_L2		0x1010
#define MAC_AX_ERR_L2_ERR_AH_DMA		0x2000
#define MAC_AX_ERR_CPU_EXCEPTION		0x3000
#define MAC_AX_ERR_ASSERTION			0x4000
#define MAC_AX_ERR_RXI300				0x5000
#define MAC_AX_GET_ERR_MAX				0x5001
#define RTWX_HALT_C2H_POLL_MS			100


/*!	Halt C2H: rtw89_mac_get_err_status() (mac.c:814-855) waits up to 100 ms
	for the firmware to post its report in HALT_C2H_CTRL, reads the code
	from HALT_C2H, clears HALT_C2H_CTRL (the 8852B firmware has no
	SER_POST_RECOVER_DMAC, fw.c:966-980) and maps CPU exceptions,
	assertions and RXI300 errors to their codes; rtw89_ser_notify()
	(ser.c) then recovers from the L1 and L2 codes and ignores the others,
	a poll timeout included ("SER cannot recognize error"). rtw89 recovers
	L1 in place; here those codes restart the chip as a down and up would.
	The L0 codes and the replies of an L1 handshake the driver did not start
	are logged only.
*/
static void
rtwx_pci_halt_c2h(struct rtwx_softc* sc)
{
	sc->sc_stats.halt_c2h++;

	uint32_t ctrl = 0;
	for (int i = 0; i <= RTWX_HALT_C2H_POLL_MS; i++) {
		ctrl = rtwx_read32_data(sc, R_AX_HALT_C2H_CTRL);
		if (ctrl != 0 || sc->sc_gone)
			break;
		snooze(1000);
	}
	if (ctrl == 0) {
		RTWX_NOTE("interrupt: halt C2H without an error report (HALT_C2H_CTRL "
			"0 for %d ms); ignored, as rtw89 does", RTWX_HALT_C2H_POLL_MS);
		return;
	}

	uint32_t err = rtwx_read32_data(sc, R_AX_HALT_C2H);
	rtwx_write32(sc, R_AX_HALT_C2H_CTRL, 0);
	switch (RTWX_ERR_SCENARIO(err)) {
		case RTW89_WCPU_CPU_EXCEPTION:
			err = MAC_AX_ERR_CPU_EXCEPTION;
			break;
		case RTW89_WCPU_ASSERTION:
			err = MAC_AX_ERR_ASSERTION;
			break;
		case RTW89_RXI300_ERROR:
			err = MAC_AX_ERR_RXI300;
			break;
	}

	bool recover = err == MAC_AX_ERR_L1_PREERR_DMAC
		|| err == MAC_AX_ERR_L1_ERR_DMAC || err == MAC_AX_ERR_L0_PROMOTE_TO_L1
		|| err == MAC_AX_ERR_L1_PROMOTE_TO_L2
		|| (err >= MAC_AX_ERR_L2_ERR_AH_DMA && err <= MAC_AX_GET_ERR_MAX);
	RTWX_NOTE("interrupt: halt C2H, firmware error 0x%04" B_PRIx32 "%s", err,
		recover ? "" : "; not one rtw89 recovers from, ignored");
	if (recover)
		rtwx_restart_request(sc, "firmware error");
}


/*!	Clears the status of the interrupts the driver enables, before they are
	unmasked: a status left from the firmware download or an earlier start
	(HISR0's halt C2H bit, seen with HALT_C2H_CTRL 0) would otherwise be
	taken for a new event. rtw89 does not clear them; its halt handling
	tolerates the stale bit (rtwx_pci_halt_c2h()).
*/
void
rtwx_pci_clear_intr(struct rtwx_softc* sc)
{
	rtwx_write32(sc, R_AX_HISR0,
		rtwx_read32_data(sc, R_AX_HISR0) & sc->sc_intrs[0]);
	rtwx_write32(sc, R_AX_PCIE_HISR00,
		rtwx_read32_data(sc, R_AX_PCIE_HISR00) & sc->sc_intrs[1]);
	rtwx_write32(sc, R_AX_PCIE_HISR10,
		rtwx_read32_data(sc, R_AX_PCIE_HISR10) & sc->sc_intrs[2]);
}


/*!	rtw89_pci_interrupt_threadfn() (pci.c:951-998) and rtw89_pci_napi_poll()
	(pci.c:4517-4543), run by the interrupt thread with the interrupts
	masked by rtwx_pci_disable_intr(): recognizes and clears the sources,
	logs the error ones, releases RPQ and delivers RXQ, then unmasks.
	NAPI polls 64 buffers and reschedules itself while there are more; this
	polls up to RTWX_RX_POLL_ROUNDS times 64 buffers, so that one interrupt
	does bounded work, then unmasks: buffers still filled raise the
	interrupt again. Halt C2H means the firmware reports an error
	(rtwx_pci_halt_c2h()).
*/
#define RTWX_RX_POLL_BUDGET			64		// NAPI_POLL_WEIGHT
#define RTWX_RX_POLL_ROUNDS			8

void
rtwx_pci_interrupt(struct rtwx_softc* sc)
{
	uint32_t isrs[3];
	rtwx_pci_recognize_intrs(sc, isrs);
	sc->sc_stats.interrupts++;

	if ((isrs[1] & B_AX_RDU_INT) != 0) {
		sc->sc_stats.rdu++;
		rtwx_pci_isr_rxd_unavail(sc);
	}
	if ((isrs[0] & B_AX_HALT_C2H_INT_EN) != 0)
		rtwx_pci_halt_c2h(sc);

	rtwx_write32(sc, R_AX_PCIE_HISR00, B_AX_RPQDMA_INT | B_AX_RPQBD_FULL_INT);
	if (rtwx_pci_poll_rx_ring(sc, RTWX_RXCH_RPQ, RTWX_RXBD_NUM) != 0)
		rtwx_tx_resume(sc);

	rtwx_write32(sc, R_AX_PCIE_HISR00,
		B_AX_RXP1DMA_INT | B_AX_RXDMA_INT | B_AX_RDU_INT);
	int round;
	for (round = 0; round < RTWX_RX_POLL_ROUNDS; round++) {
		if (rtwx_pci_poll_rx_ring(sc, RTWX_RXCH_RXQ, RTWX_RX_POLL_BUDGET)
				< RTWX_RX_POLL_BUDGET)
			break;
	}
	if (round == RTWX_RX_POLL_ROUNDS)
		sc->sc_stats.rxq_poll_cap++;

	if (sc->sc_running && !sc->sc_gone)
		rtwx_pci_enable_intr(sc);
}


/*!	Logs the host and hardware indexes of the RX rings and the TX rings
	next to the driver's, for the stall snapshot.
*/
void
rtwx_pci_log_rings(struct rtwx_softc* sc, const char* prefix)
{
	char line[256];
	int length = 0;
	for (int ring = 0; ring < RTWX_RXCH_NUM; ring++) {
		uint32_t index = rtwx_read32(sc, kRxChannels[ring].index);
		length += snprintf(line + length, sizeof(line) - length,
			"%s%s host %u hw %u driver %" B_PRIu32, ring == 0 ? "" : ", ",
			kRxChannels[ring].name, (unsigned)FIELD_GET(TXBD_HOST_IDX_MASK,
				index), (unsigned)FIELD_GET(TXBD_HW_IDX_MASK, index),
			sc->sc_rx_rp[ring]);
		if (length >= (int)sizeof(line))
			break;
	}
	RTWX_NOTE("%srx rings: %s", prefix, line);

	length = 0;
	for (int ring = 0; ring < RTWX_TX_RING_NUM; ring++) {
		uint32_t index = rtwx_read32(sc, kTxChannels[ring].index);
		length += snprintf(line + length, sizeof(line) - length,
			"%s%d host %u hw %u driver %" B_PRIu32 "/%" B_PRIu32,
			ring == 0 ? "" : ", ", ring,
			(unsigned)FIELD_GET(TXBD_HOST_IDX_MASK, index),
			(unsigned)FIELD_GET(TXBD_HW_IDX_MASK, index), sc->sc_txq[ring].wp,
			sc->sc_txq[ring].rp);
		if (length >= (int)sizeof(line))
			break;
	}
	RTWX_NOTE("%stx rings (BE, BK, VI, VO, MGMT; driver wp/rp): %s", prefix,
		line);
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
