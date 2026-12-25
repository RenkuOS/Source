/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The receive side of the RTL8852B (generation AX): the RX descriptor of
 * each RXQ buffer, 802.11 frames paired with the PPDU status that carries
 * their signal strength, firmware messages (C2H) and the TX release reports
 * of RPQ. Ported from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89: core.c, core.h, txrx.h, pci.c,
 * pci.h, phy.c, phy.h, fw.c, fw.h, mac.c, mac.h and rtw8852b_common.c.
 * Those files are licensed GPL-2.0 OR BSD-3-Clause; they are used here
 * under BSD-3-Clause. The comments give the file and line each function
 * comes from. Every field read from a buffer is checked against what the
 * hardware wrote into it first; rtw89 trusts some of those lengths.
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


/* struct rtw89_pci_rxbd_info (pci.h:1536-1543) */
#define RTW89_PCI_RXBD_INFO_SIZE		4
#define RTW89_PCI_RXBD_FS				BIT(15)
#define RTW89_PCI_RXBD_LS				BIT(14)
#define RTW89_PCI_RXBD_WRITE_SIZE		GENMASK(13, 0)

/* struct rtw89_rxdesc_short and _long (txrx.h:333-428) */
#define RTW89_RXDESC_SHORT_SIZE			16
#define RTW89_RXDESC_LONG_SIZE			32
#define AX_RXD_RPKT_LEN_MASK			GENMASK(13, 0)
#define AX_RXD_MAC_INFO_VLD				BIT(23)
#define AX_RXD_RPKT_TYPE_MASK			GENMASK(27, 24)
#define AX_RXD_DRV_INFO_SIZE_MASK		GENMASK(30, 28)
#define AX_RXD_LONG_RXD					BIT(31)
#define AX_RXD_PPDU_CNT_MASK			GENMASK(6, 4)
#define AX_RXD_RX_DATARATE_MASK			GENMASK(24, 16)
#define AX_RXD_RX_GI_LTF_MASK			GENMASK(27, 25)
#define AX_RXD_BW_MASK					GENMASK(31, 30)
#define AX_RXD_A1_MATCH					BIT(0)
#define AX_RXD_SW_DEC					BIT(1)
#define AX_RXD_HW_DEC					BIT(2)
#define AX_RXD_CRC32_ERR				BIT(9)
#define AX_RXD_ICV_ERR					BIT(10)
#define AX_RXD_TYPE_MASK				GENMASK(1, 0)

/* enum rtw89_core_rx_type (core.h:225-237) */
#define RTW89_CORE_RX_TYPE_WIFI			0
#define RTW89_CORE_RX_TYPE_PPDU_STAT	1
#define RTW89_CORE_RX_TYPE_C2H			10

/* enum rtw89_rx_frame_type (core.h:4475-4480), phy.h:143-147 */
#define RTW89_RX_TYPE_MGNT				0
#define RTW89_RX_TYPE_DATA				2
#define PPDU_FILTER_BITMAP	(BIT(RTW89_RX_TYPE_MGNT) | BIT(RTW89_RX_TYPE_DATA))

#define RTW89_MAX_PPDU_CNT				8		// core.h:843
#define RTW89_HW_RATE_OFDM6				0x4		// core.h:349

/* PPDU status MAC info (core.h:4541-4543, txrx.h:430-458, rtw8852b.c:1021) */
#define RTW89_PPDU_MAC_INFO_SIZE		8
#define RTW89_PPDU_MAC_INFO_USR_SIZE	4
#define RTW89_PPDU_MAC_RX_CNT_SIZE		96
#define RTW8852B_PPDU_MAX_USR			4
#define RTW89_RXINFO_W0_USR_NUM			GENMASK(3, 0)
#define RTW89_RXINFO_W0_RX_CNT_VLD		BIT(29)
#define RTW89_RXINFO_W1_PLCP_LEN		GENMASK(23, 16)

/* PHY status (core.h:841, txrx.h:465-487, 601, 629-630, phy.h:157-158,
   236-237, 286) */
#define PHY_STS_HDR_LEN					8
#define RTW89_PHY_STS_HDR_W0_IE_MAP		GENMASK(4, 0)
#define RTW89_PHY_STS_HDR_W0_HDR_2_EN	BIT(5)
#define RTW89_PHY_STS_HDR_W0_VALID		BIT(7)
#define RTW89_PHY_STS_HDR_W0_LEN		GENMASK(15, 8)
#define RTW89_PHY_STS_HDR_W0_RSSI_AVG	GENMASK(31, 24)
#define RTW89_PHY_STS_HDR_W1_RSSI_A		GENMASK(7, 0)
#define RTW89_PHY_STS_HDR_W1_RSSI_B		GENMASK(15, 8)
#define RTW89_PHY_STS_IEHDR_TYPE		GENMASK(4, 0)
#define RTW89_PHY_STS_IEHDR_LEN			GENMASK(11, 5)
#define RTW89_PHY_STS_IE00_W0_RPL		GENMASK(15, 7)
#define RTW89_PHY_STS_IE01_W0_RSSI_AVG_FD	GENMASK(15, 8)
#define RTW89_PHY_STS_IE01_W0_CH_IDX	GENMASK(23, 16)
#define RTW89_PHY_STS_IE01_W1_FD_CFO	GENMASK(19, 8)	/* txrx.h:632 */
#define RTW89_PHYSTS_IE00_CMN_CCK		0
#define RTW89_PHYSTS_IE01_CMN_OFDM		1
#define RTW89_CCK_PKT					11
#define VAR_LEN							0xff
#define VAR_LEN_UNIT					8

/* RTW89_RSSI_RAW_TO_DBM() (core.h:59-61) */
#define RTW89_RSSI_RAW_TO_DBM(rssi)		((int8_t)((rssi) >> 1) - 110)

/* C2H (fw.h:172-174, 3924-3974, mac.h:419-422, 475) */
#define RTW89_C2H_HEADER_LEN			8
#define RTW89_C2H_HDR_W0_CATEGORY		GENMASK(1, 0)
#define RTW89_C2H_HDR_W0_CLASS			GENMASK(7, 2)
#define RTW89_C2H_HDR_W0_FUNC			GENMASK(15, 8)
#define RTW89_C2H_HDR_W1_LEN			GENMASK(13, 0)
#define RTW89_C2H_CAT_MAC				1
#define RTW89_C2H_CAT_OUTSRC			2
#define RTW89_PHY_C2H_CLASS_RA			1
#define RTW89_PHY_C2H_FUNC_STS_RPT		0
/* struct rtw89_c2h_ra_rpt, AX format (fw.h:4016-4030) */
#define RTW89_C2H_RA_RPT_W2_MACID		GENMASK(15, 0)
#define RTW89_C2H_RA_RPT_W3_MCSNSS		GENMASK(6, 0)
#define RTW89_C2H_RA_RPT_W3_MD_SEL		GENMASK(9, 8)
#define RTW89_C2H_RA_RPT_W3_GILTF		GENMASK(12, 10)
#define RTW89_C2H_RA_RPT_W3_BW			GENMASK(14, 13)
#define RTW89_MAC_C2H_CLASS_INFO		0x0
#define RTW89_MAC_C2H_FUNC_REC_ACK		0
#define RTW89_MAC_C2H_FUNC_DONE_ACK		1
#define RTW89_MAC_C2H_FUNC_C2H_LOG		2
#define RTW89_C2H_ACK_W2_CAT			GENMASK(1, 0)
#define RTW89_C2H_ACK_W2_CLASS			GENMASK(7, 2)
#define RTW89_C2H_ACK_W2_FUNC			GENMASK(15, 8)
#define RTW89_C2H_DONE_ACK_W2_H2C_RETURN	GENMASK(23, 16)
#define RTW89_C2H_DONE_ACK_W2_H2C_SEQ	GENMASK(31, 24)
#define RTW89_C2H_REV_ACK_W2_H2C_SEQ	GENMASK(23, 16)

/* sizeof(struct rtw89_pci_rpp_fmt) (pci.h:1512-1514), rtw8852be.c:33 */
#define RTW89_PCI_RPP_FMT_SIZE			4

/* the CCMP MIC the hardware leaves behind a decrypted frame */
#define RTWX_CCMP_MIC_LEN				8

/* unhandled C2Hs logged at the default level before only counting */
#define RTWX_C2H_UNHANDLED_LOGGED		16

/* rtw89_phy_gen_ax.physt_ie_len (phy.c:9045-9047) */
static const uint8_t kPhyStatusIeLength[32] = {
	16, 32, 24, 24, 8, 8, 8, 8, VAR_LEN, 8, VAR_LEN, 176, VAR_LEN,
	VAR_LEN, VAR_LEN, VAR_LEN, VAR_LEN, VAR_LEN, 16, 24, VAR_LEN,
	VAR_LEN, VAR_LEN, 0, 24, 24, 24, 24, 32, 32, 32, 32
};


/*!	The fields of struct rtw89_rx_phy_ppdu (core.h) used for the signal. */
struct rtwx_rx_phy_ppdu {
	const uint8_t*	buf;
	uint32_t	len;
	bool		to_self;
	uint16_t	rate;
	uint8_t		ie;
	bool		hdr_2_en;
	uint8_t		rssi_avg;
	uint8_t		rssi[RTWX_RF_PATH_NUM];
	uint8_t		rpl_avg;
	uint8_t		chan_idx;
	bool		valid;
	bool		has_cfo;
	int16_t		cfo;		// FD CFO, 1/4 kHz
};


static inline uint32_t
rtwx_le32(const uint8_t* p)
{
	return le32dec(p);
}


/*!	rtw89_core_query_rxdesc() (core.c:4095-4149) on the descriptor behind
	the rxbd_info of a buffer of which \a length bytes were written. Like
	rtw89 for AX, the shift field is not used. Returns false if the
	descriptor does not fit; the payload may continue in later buffers.
*/
static bool
rtwx_rx_query_desc(const uint8_t* buffer, uint32_t length,
	struct rtwx_rx_desc_info* desc)
{
	const uint32_t descOffset = RTW89_PCI_RXBD_INFO_SIZE;
	if (length < descOffset + RTW89_RXDESC_SHORT_SIZE)
		return false;

	const uint8_t* rxd = buffer + descOffset;
	uint32_t dword0 = rtwx_le32(rxd);
	uint32_t dword1 = rtwx_le32(rxd + 4);
	uint32_t dword3 = rtwx_le32(rxd + 12);

	memset(desc, 0, sizeof(*desc));
	desc->pkt_size = FIELD_GET(AX_RXD_RPKT_LEN_MASK, dword0);
	desc->drv_info_size = FIELD_GET(AX_RXD_DRV_INFO_SIZE_MASK, dword0);
	desc->long_rxdesc = (dword0 & AX_RXD_LONG_RXD) != 0;
	desc->pkt_type = FIELD_GET(AX_RXD_RPKT_TYPE_MASK, dword0);
	desc->mac_info_valid = (dword0 & AX_RXD_MAC_INFO_VLD) != 0;
	desc->bw = FIELD_GET(AX_RXD_BW_MASK, dword1);
	desc->data_rate = FIELD_GET(AX_RXD_RX_DATARATE_MASK, dword1);
	desc->gi_ltf = FIELD_GET(AX_RXD_RX_GI_LTF_MASK, dword1);
	desc->ppdu_cnt = FIELD_GET(AX_RXD_PPDU_CNT_MASK, dword1);
	desc->icv_err = (dword3 & AX_RXD_ICV_ERR) != 0;
	desc->crc32_err = (dword3 & AX_RXD_CRC32_ERR) != 0;
	desc->addr1_match = (dword3 & AX_RXD_A1_MATCH) != 0;
	desc->hw_dec = (dword3 & AX_RXD_HW_DEC) != 0;
	desc->sw_dec = (dword3 & AX_RXD_SW_DEC) != 0;

	uint32_t rxdLength = desc->long_rxdesc
		? RTW89_RXDESC_LONG_SIZE : RTW89_RXDESC_SHORT_SIZE;
	if (length < descOffset + rxdLength)
		return false;
	if (desc->long_rxdesc)
		desc->frame_type = FIELD_GET(AX_RXD_TYPE_MASK, rtwx_le32(rxd + 16));

	// desc_info->offset + desc_info->rxd_len, as rtw89_pci_rxbd_deliver_skbs()
	// takes it (pci.c:383)
	desc->offset = descOffset + desc->drv_info_size * 8 + rxdLength;
	return desc->offset <= length;
}


//	#pragma mark - PPDU status (core.c:1939-2010, 2083-2360, 4024-4093)


/*!	rtw89_core_rx_process_mac_ppdu() (core.c:1939-2010) for AX: skips the
	MAC information (users, RX counters, PLCP) to the PHY status.
*/
static bool
rtwx_rx_process_mac_ppdu(struct rtwx_rx_phy_ppdu* phy)
{
	if (phy->len < RTW89_PPDU_MAC_INFO_SIZE)
		return false;

	uint32_t w0 = rtwx_le32(phy->buf);
	uint32_t w1 = rtwx_le32(phy->buf + 4);
	bool rxCountValid = (w0 & RTW89_RXINFO_W0_RX_CNT_VLD) != 0;
	uint32_t plcpSize = FIELD_GET(RTW89_RXINFO_W1_PLCP_LEN, w1) << 3;
	uint32_t users = FIELD_GET(RTW89_RXINFO_W0_USR_NUM, w0);
	if (users > RTW8852B_PPDU_MAX_USR) {
		RTWX_DPRINTF(3, "rx: invalid user number (%u) in mac info", users);
		return false;
	}

	uint32_t offset = RTW89_PPDU_MAC_INFO_SIZE
		+ users * RTW89_PPDU_MAC_INFO_USR_SIZE;
	if ((users & 1) != 0)
		offset += RTW89_PPDU_MAC_INFO_USR_SIZE;	// 8-byte alignment
	if (rxCountValid)
		offset += RTW89_PPDU_MAC_RX_CNT_SIZE;
	offset += plcpSize;
	if (offset > phy->len)
		return false;

	phy->buf += offset;
	phy->len -= offset;
	return true;
}


/*!	rtw89_core_rx_process_phy_ppdu() and rtw89_core_update_phy_ppdu()
	(core.c:2251-2308): the PHY status header.
*/
static bool
rtwx_rx_process_phy_ppdu(struct rtwx_rx_phy_ppdu* phy)
{
	if (phy->len < PHY_STS_HDR_LEN)
		return false;

	uint32_t w0 = rtwx_le32(phy->buf);
	uint32_t w1 = rtwx_le32(phy->buf + 4);
	if ((w0 & RTW89_PHY_STS_HDR_W0_VALID) == 0)
		return false;
	if ((FIELD_GET(RTW89_PHY_STS_HDR_W0_LEN, w0) << 3) != phy->len) {
		RTWX_DPRINTF(3, "rx: phy ppdu len mismatch");
		return false;
	}

	phy->ie = FIELD_GET(RTW89_PHY_STS_HDR_W0_IE_MAP, w0);
	phy->rssi_avg = FIELD_GET(RTW89_PHY_STS_HDR_W0_RSSI_AVG, w0);
	phy->rssi[RF_PATH_A] = FIELD_GET(RTW89_PHY_STS_HDR_W1_RSSI_A, w1);
	phy->rssi[RF_PATH_B] = FIELD_GET(RTW89_PHY_STS_HDR_W1_RSSI_B, w1);
	phy->hdr_2_en = (w0 & RTW89_PHY_STS_HDR_W0_HDR_2_EN) != 0;
	return true;
}


/*!	rtw89_core_process_phy_status_ie() with the parsers of IE00 and IE01
	(core.c:2116-2175, 2221-2249) for AX: the RPL average of CCK, and of
	OFDM frames to this station, and the channel index.
*/
static void
rtwx_rx_process_phy_status_ie(struct rtwx_rx_phy_ppdu* phy,
	const uint8_t* ieHeader, uint8_t ie)
{
	if (!phy->to_self && ie != RTW89_PHYSTS_IE01_CMN_OFDM)
		return;

	uint32_t w0 = rtwx_le32(ieHeader);
	switch (ie) {
		case RTW89_PHYSTS_IE00_CMN_CCK:
			phy->rpl_avg = FIELD_GET(RTW89_PHY_STS_IE00_W0_RPL, w0) >> 1;
			break;
		case RTW89_PHYSTS_IE01_CMN_OFDM:
			phy->chan_idx = FIELD_GET(RTW89_PHY_STS_IE01_W0_CH_IDX, w0);
			if (phy->rate < RTW89_HW_RATE_OFDM6 || !phy->to_self)
				break;
			phy->rpl_avg = FIELD_GET(RTW89_PHY_STS_IE01_W0_RSSI_AVG_FD, w0);
			// the FD CFO, S(12,2), as the 8852B has cfo_src_fd
			// (rtw8852b.c:1068, core.c:2146-2155)
			phy->cfo = (int16_t)(FIELD_GET(RTW89_PHY_STS_IE01_W1_FD_CFO,
				rtwx_le32(ieHeader + 4)) << 4) >> 4;
			phy->has_cfo = true;
			break;
	}
}


/*!	rtw89_core_rx_parse_phy_sts() (core.c:2310-2357) and
	__rtw8852bx_convert_rpl_to_rssi() (rtw8852b_common.c:1985-1996): walks
	the information elements, each within the status, then moves the
	per-path RSSI by the RPL average.
*/
static bool
rtwx_rx_parse_phy_sts(struct rtwx_rx_phy_ppdu* phy)
{
	if (phy->ie < RTW89_CCK_PKT)
		return false;

	uint32_t pos = PHY_STS_HDR_LEN;
	if (phy->hdr_2_en)
		pos += PHY_STS_HDR_LEN;
	while (pos < phy->len) {
		if (phy->len - pos < 4)
			return false;

		const uint8_t* ieHeader = phy->buf + pos;
		uint32_t w0 = rtwx_le32(ieHeader);
		uint8_t ie = FIELD_GET(RTW89_PHY_STS_IEHDR_TYPE, w0);
		uint32_t ieLength = kPhyStatusIeLength[ie];
		if (ieLength == VAR_LEN)
			ieLength = FIELD_GET(RTW89_PHY_STS_IEHDR_LEN, w0) * VAR_LEN_UNIT;
		if (ieLength == 0 || ieLength > phy->len - pos) {
			RTWX_DPRINTF(3, "rx: phy status parse failed");
			return false;
		}

		rtwx_rx_process_phy_status_ie(phy, ieHeader, ie);
		pos += ieLength;
	}

	uint8_t delta = phy->rpl_avg - phy->rssi_avg;
	for (int i = 0; i < RTWX_RF_PATH_NUM; i++)
		phy->rssi[i] += delta;
	phy->rssi_avg = phy->rpl_avg;
	return true;
}


/*!	__rtw8852bx_query_ppdu() (rtw8852b_common.c:1967-1983): the stronger
	path.
*/
static int
rtwx_rx_ppdu_signal(const struct rtwx_rx_phy_ppdu* phy)
{
	uint8_t raw = phy->rssi[RF_PATH_A] > phy->rssi[RF_PATH_B]
		? phy->rssi[RF_PATH_A] : phy->rssi[RF_PATH_B];
	return RTW89_RSSI_RAW_TO_DBM(raw);
}


/*!	Hands every waiting frame to net80211, with the signal of \a phy for
	those that rtw89_core_rx_ppdu_match() (core.c:2437-2474) pairs with
	the PPDU status \a desc, and without for the others; with \a phy NULL
	(rtw89_core_flush_ppdu_rx_queue(), core.c:4465-4478), without for all.
	rtw89 compares the converted rate, GI and bandwidth; comparing the raw
	descriptor fields is the same, except that it does not pair VHT or HE
	frames whose NSS differs.
*/
static void
rtwx_rx_deliver_pending(struct rtwx_softc* sc,
	const struct rtwx_rx_desc_info* desc, const struct rtwx_rx_phy_ppdu* phy)
{
	for (uint32_t i = 0; i < sc->sc_pending_count; i++) {
		struct rtwx_rx_pending* pending = &sc->sc_pending[i];
		int rssi = RTWX_RSSI_UNKNOWN;

		if (phy != NULL && sc->sc_curr_ppdu_cnt == desc->ppdu_cnt
			&& pending->data_rate == desc->data_rate
			&& pending->gi_ltf == desc->gi_ltf && pending->bw == desc->bw) {
			rssi = rtwx_rx_ppdu_signal(phy);
			sc->sc_stats.ppdu_matched++;
		} else
			sc->sc_stats.no_signal++;

		rtwx_rx_deliver(sc, pending->m, rssi, pending->channel,
			pending->hw_decrypted);
		pending->m = NULL;
	}
	sc->sc_pending_count = 0;
}


/*!	rtw89_core_rx_process_ppdu_sts() and rtw89_core_rx_pending_skb()
	(core.c:4024-4073).
*/
static void
rtwx_rx_ppdu_status(struct rtwx_softc* sc, const struct rtwx_rx_desc_info* desc,
	const uint8_t* data, uint32_t length)
{
	struct rtwx_rx_phy_ppdu phy;
	memset(&phy, 0, sizeof(phy));
	phy.buf = data;
	phy.len = length;
	phy.to_self = desc->addr1_match;
	phy.rate = desc->data_rate;

	sc->sc_stats.ppdu_status++;
	if ((!desc->mac_info_valid || rtwx_rx_process_mac_ppdu(&phy))
		&& rtwx_rx_process_phy_ppdu(&phy)) {
		phy.valid = rtwx_rx_parse_phy_sts(&phy);
		if (phy.valid && phy.has_cfo)
			rtwx_cfo_sample(sc, phy.cfo);
		RTWX_DPRINTF(3, "rx: ppdu %u rate 0x%03x: rssi %u/%u avg %u, ie map "
			"%u, chan idx %u%s", desc->ppdu_cnt, desc->data_rate,
			phy.rssi[RF_PATH_A], phy.rssi[RF_PATH_B], phy.rssi_avg, phy.ie,
			phy.chan_idx, phy.valid ? "" : " (not parsed)");
	}

	if (sc->sc_curr_ppdu_cnt > RTW89_MAX_PPDU_CNT)
		return;
	rtwx_rx_deliver_pending(sc, desc, &phy);
}


/*!	Delivers or frees the frames still waiting for a PPDU status; freeing
	also drops a frame being joined from several buffers.
*/
void
rtwx_rx_flush_pending(struct rtwx_softc* sc, bool deliver)
{
	if (deliver) {
		rtwx_rx_deliver_pending(sc, NULL, NULL);
		return;
	}

	for (uint32_t i = 0; i < sc->sc_pending_count; i++) {
		m_freem(sc->sc_pending[i].m);
		sc->sc_pending[i].m = NULL;
	}
	sc->sc_pending_count = 0;
	sc->sc_curr_ppdu_cnt = 0xff;
	sc->sc_rx_joining = false;
}


//	#pragma mark - 802.11 frames (core.c:4351-4545)


/*!	rtw89_core_rx() (core.c:4515-4545) for an 802.11 frame: frames with a
	CRC32 or ICV error are dropped (rtw89 flags them RX_FLAG_FAILED_FCS_CRC
	and mac80211 drops them); the FCS the hardware leaves at the end
	(RX_INCLUDES_FCS, core.c:7485) is cut off for net80211. Management
	and data frames with a long descriptor wait for their PPDU status;
	the others are delivered without a signal. rtw89's queue has no bound;
	this one delivers the oldest frame when it is full.
*/
static void
rtwx_rx_wifi(struct rtwx_softc* sc, const struct rtwx_rx_desc_info* desc,
	const uint8_t* data, uint32_t length)
{
	if (desc->crc32_err) {
		sc->sc_stats.crc_errors++;
		return;
	}
	if (desc->icv_err) {
		sc->sc_stats.icv_errors++;
		return;
	}
	if (length < sizeof(struct ieee80211_frame_min) + IEEE80211_CRC_LEN) {
		// ACK and CTS (the AP's ACK of each of our frames): the control
		// filter passes them (R_AX_CTRL_FLTR, as rtw89), net80211 has no
		// use for them and mac80211 drops them too
		if (length >= 2 && (data[0] & IEEE80211_FC0_TYPE_MASK)
				== IEEE80211_FC0_TYPE_CTL)
			sc->sc_stats.ctl_short++;
		else
			sc->sc_stats.dropped++;
		return;
	}

	if (sc->sc_curr_ppdu_cnt != desc->ppdu_cnt) {
		rtwx_rx_flush_pending(sc, true);
		sc->sc_curr_ppdu_cnt = desc->ppdu_cnt;
	}

	// rtw89_core_update_rx_status() (core.c:4351-4440): hardware decrypted
	// unless the descriptor also asks for software decryption. The 8852B
	// leaves the CCMP header and the MIC in the frame; net80211 checks the
	// PN and strips the header (ieee80211_input_hwdecrypt()), and expects
	// the driver to strip the MIC, as mac80211 does for rtw89.
	bool hwDecrypted = desc->hw_dec && !desc->sw_dec;
	uint32_t frameLength = length - IEEE80211_CRC_LEN;
	if (hwDecrypted) {
		const struct ieee80211_frame* wh = (const struct ieee80211_frame*)data;
		if ((wh->i_fc[1] & IEEE80211_FC1_PROTECTED) != 0) {
			if (frameLength < sizeof(struct ieee80211_frame_min)
					+ RTWX_CCMP_MIC_LEN) {
				sc->sc_stats.dropped++;
				return;
			}
			frameLength -= RTWX_CCMP_MIC_LEN;
		}
	}
	struct mbuf* m = MCLGETL(NULL, M_DONTWAIT, frameLength);
	if (m == NULL) {
		sc->sc_stats.rx_nombuf++;
		sc->sc_stats.dropped++;
		return;
	}
	memcpy(mtod(m, void*), data, frameLength);
	m->m_len = m->m_pkthdr.len = frameLength;

	if (!desc->long_rxdesc
		|| (BIT(desc->frame_type) & PPDU_FILTER_BITMAP) == 0) {
		sc->sc_stats.no_signal++;
		rtwx_rx_deliver(sc, m, RTWX_RSSI_UNKNOWN, sc->sc_chan.channel,
			hwDecrypted);
		return;
	}

	if (sc->sc_pending_count == RTWX_RX_PENDING_MAX) {
		sc->sc_stats.no_signal++;
		rtwx_rx_deliver(sc, sc->sc_pending[0].m, RTWX_RSSI_UNKNOWN,
			sc->sc_pending[0].channel, sc->sc_pending[0].hw_decrypted);
		memmove(&sc->sc_pending[0], &sc->sc_pending[1],
			(RTWX_RX_PENDING_MAX - 1) * sizeof(sc->sc_pending[0]));
		sc->sc_pending_count--;
	}

	struct rtwx_rx_pending* pending = &sc->sc_pending[sc->sc_pending_count++];
	pending->m = m;
	pending->data_rate = desc->data_rate;
	pending->bw = desc->bw;
	pending->gi_ltf = desc->gi_ltf;
	pending->channel = sc->sc_chan.channel;
	pending->hw_decrypted = hwDecrypted;
}


//	#pragma mark - firmware messages (fw.c:9075-9152, mac.c:5459-5562)


/*!	The firmware log text, printable characters only (the firmware may
	also send its binary log format, which rtw89 decodes with a
	dictionary that is not ported).
*/
static void
rtwx_rx_c2h_log(const uint8_t* text, uint32_t length)
{
	char line[128];
	uint32_t count = 0;
	for (uint32_t i = 0; i < length && count < sizeof(line) - 1; i++) {
		if (text[i] == '\0')
			break;
		line[count++] = text[i] >= 0x20 && text[i] < 0x7f ? text[i] : '.';
	}
	line[count] = '\0';
	RTWX_DPRINTF(2, "fw log: %s", line);
}


/*!	Counts an unhandled C2H by its category, class and function. */
static void
rtwx_rx_c2h_count(struct rtwx_softc* sc, uint16_t type)
{
	struct rtwx_stats* stats = &sc->sc_stats;
	for (uint32_t i = 0; i < stats->c2h_types; i++) {
		if (stats->c2h_type[i] == type) {
			stats->c2h_type_count[i]++;
			return;
		}
	}
	if (stats->c2h_types == RTWX_C2H_TYPES) {
		stats->c2h_type_other++;
		return;
	}
	stats->c2h_type[stats->c2h_types] = type;
	stats->c2h_type_count[stats->c2h_types++] = 1;
}


/*!	rtw89_fw_c2h_cmd_handle() (fw.c:9119-9152) as far as this stage sends
	H2Cs that are answered: the receive and done acknowledgements and the
	firmware log of the MAC info class. The firmware gets no
	acknowledgement of a C2H back; rtw89 sends none either. Others are
	counted, and the first RTWX_C2H_UNHANDLED_LOGGED of them are logged.
*/
static void
rtwx_rx_c2h(struct rtwx_softc* sc, const uint8_t* data, uint32_t length)
{
	sc->sc_stats.c2h++;
	if (length < RTW89_C2H_HEADER_LEN) {
		sc->sc_stats.dropped++;
		return;
	}

	uint32_t w0 = rtwx_le32(data);
	uint8_t category = FIELD_GET(RTW89_C2H_HDR_W0_CATEGORY, w0);
	uint8_t class_ = FIELD_GET(RTW89_C2H_HDR_W0_CLASS, w0);
	uint8_t function = FIELD_GET(RTW89_C2H_HDR_W0_FUNC, w0);
	uint32_t c2hLength = FIELD_GET(RTW89_C2H_HDR_W1_LEN,
		rtwx_le32(data + 4));
	if (c2hLength < RTW89_C2H_HEADER_LEN || c2hLength > length)
		c2hLength = length;

	// the firmware's rate report (rtw89_phy_c2h_ra_rpt(), phy.c:3300-3384):
	// kept for the statistics; rtw89 hands it to mac80211's rate info
	if (category == RTW89_C2H_CAT_OUTSRC && class_ == RTW89_PHY_C2H_CLASS_RA
		&& function == RTW89_PHY_C2H_FUNC_STS_RPT
		&& c2hLength >= RTW89_C2H_HEADER_LEN + 8) {
		uint32_t w2 = rtwx_le32(data + RTW89_C2H_HEADER_LEN);
		uint32_t w3 = rtwx_le32(data + RTW89_C2H_HEADER_LEN + 4);
		if (FIELD_GET(RTW89_C2H_RA_RPT_W2_MACID, w2) == 0) {
			sc->sc_ra_reports++;
			sc->sc_ra_mode = FIELD_GET(RTW89_C2H_RA_RPT_W3_MD_SEL, w3);
			sc->sc_ra_rate = FIELD_GET(RTW89_C2H_RA_RPT_W3_MCSNSS, w3);
			sc->sc_ra_bw = FIELD_GET(RTW89_C2H_RA_RPT_W3_BW, w3);
			sc->sc_ra_giltf = FIELD_GET(RTW89_C2H_RA_RPT_W3_GILTF, w3);
		}
		return;
	}

	if (category == RTW89_C2H_CAT_MAC && class_ == RTW89_MAC_C2H_CLASS_INFO) {
		switch (function) {
			case RTW89_MAC_C2H_FUNC_REC_ACK:
			case RTW89_MAC_C2H_FUNC_DONE_ACK:
			{
				if (c2hLength < RTW89_C2H_HEADER_LEN + 4)
					break;
				uint32_t w2 = rtwx_le32(data + 8);
				bool done = function == RTW89_MAC_C2H_FUNC_DONE_ACK;
				uint8_t result = done
					? FIELD_GET(RTW89_C2H_DONE_ACK_W2_H2C_RETURN, w2) : 0;
				uint8_t sequence = done
					? FIELD_GET(RTW89_C2H_DONE_ACK_W2_H2C_SEQ, w2)
					: FIELD_GET(RTW89_C2H_REV_ACK_W2_H2C_SEQ, w2);
				if (result != 0) {
					RTWX_NOTE("C2H done ack: H2C cat %u class %u func %u seq "
						"%u returned %u", FIELD_GET(RTW89_C2H_ACK_W2_CAT, w2),
						FIELD_GET(RTW89_C2H_ACK_W2_CLASS, w2),
						FIELD_GET(RTW89_C2H_ACK_W2_FUNC, w2), sequence, result);
				} else {
					RTWX_DPRINTF(3, "C2H %s ack: H2C cat %u class %u func %u "
						"seq %u", done ? "done" : "receive",
						FIELD_GET(RTW89_C2H_ACK_W2_CAT, w2),
						FIELD_GET(RTW89_C2H_ACK_W2_CLASS, w2),
						FIELD_GET(RTW89_C2H_ACK_W2_FUNC, w2), sequence);
				}
				return;
			}
			case RTW89_MAC_C2H_FUNC_C2H_LOG:
				rtwx_rx_c2h_log(data + RTW89_C2H_HEADER_LEN,
					c2hLength - RTW89_C2H_HEADER_LEN);
				return;
		}
	}

	sc->sc_stats.c2h_unhandled++;
	rtwx_rx_c2h_count(sc, (uint16_t)(category << 14 | class_ << 8 | function));
	if (sc->sc_stats.c2h_unhandled <= RTWX_C2H_UNHANDLED_LOGGED) {
		RTWX_NOTE("C2H cat %u class %u func %u len %u not handled", category,
			class_, function, c2hLength);
	} else {
		RTWX_DPRINTF(3, "C2H cat %u class %u func %u len %u not handled",
			category, class_, function, c2hLength);
	}
}


//	#pragma mark - buffers (pci.c:183-198, 321-411, 572-695)


static void
rtwx_rx_dispatch(struct rtwx_softc* sc, const struct rtwx_rx_desc_info* desc,
	const uint8_t* data, uint32_t length)
{
	switch (desc->pkt_type) {
		case RTW89_CORE_RX_TYPE_WIFI:
			rtwx_rx_wifi(sc, desc, data, length);
			break;
		case RTW89_CORE_RX_TYPE_PPDU_STAT:
			rtwx_rx_ppdu_status(sc, desc, data, length);
			break;
		case RTW89_CORE_RX_TYPE_C2H:
			rtwx_rx_c2h(sc, data, length);
			break;
		default:
			RTWX_DPRINTF(3, "rx: unhandled pkt_type=%u", desc->pkt_type);
			break;
	}
}


/*!	Drops a frame being joined, as rtw89's err_free_resource path does. */
static void
rtwx_rx_join_drop(struct rtwx_softc* sc)
{
	if (!sc->sc_rx_joining)
		return;
	sc->sc_rx_joining = false;
	sc->sc_stats.dropped++;
}


/*!	One RXQ buffer, as rtw89_pci_rxbd_deliver_skbs() (pci.c:321-411) and
	rtw89_core_rx() take it. A frame in one buffer (FS and LS) is handed
	on in place. A frame over several buffers is joined: the first (FS)
	carries the descriptor, the following ones only data behind the
	rxbd_info, the last has LS; the parts are copied into sc_rx_join, at
	most the descriptor's packet size (rtw89_skb_put_rx_data(), pci.c:
	277-304, drops a frame that would overflow), and the frame is handed
	on with the last part. A first part while a frame is being joined, or
	a following part without one, drops it, as rtw89 does.
*/
void
rtwx_rx_buffer(struct rtwx_softc* sc, const uint8_t* buffer)
{
	uint32_t info = rtwx_le32(buffer);
	uint32_t length = FIELD_GET(RTW89_PCI_RXBD_WRITE_SIZE, info);
	bool first = (info & RTW89_PCI_RXBD_FS) != 0;
	bool last = (info & RTW89_PCI_RXBD_LS) != 0;

	if (length > RTW89_PCI_RX_BUF_SIZE || length < RTW89_PCI_RXBD_INFO_SIZE) {
		rtwx_rx_join_drop(sc);
		sc->sc_stats.dropped++;
		return;
	}

	if (first) {
		struct rtwx_rx_desc_info desc;
		if (sc->sc_rx_joining || !rtwx_rx_query_desc(buffer, length, &desc)) {
			rtwx_rx_join_drop(sc);
			sc->sc_stats.dropped++;
			RTWX_DPRINTF(3, "rx: bad first buffer, info 0x%08x, dropped", info);
			return;
		}
		uint32_t available = length - desc.offset;
		if (last) {
			if (desc.pkt_size > available) {
				sc->sc_stats.dropped++;
				return;
			}
			rtwx_rx_dispatch(sc, &desc, buffer + desc.offset, desc.pkt_size);
			return;
		}

		// rtw89_alloc_skb_for_rx(desc_info->pkt_size), then the first part
		if (desc.pkt_size > RTWX_RX_JOIN_MAX || available > desc.pkt_size) {
			sc->sc_stats.dropped++;
			return;
		}
		sc->sc_rx_join_desc = desc;
		memcpy(sc->sc_rx_join, buffer + desc.offset, available);
		sc->sc_rx_join_len = available;
		sc->sc_rx_joining = true;
		sc->sc_stats.split++;
		return;
	}

	if (!sc->sc_rx_joining) {
		sc->sc_stats.dropped++;
		RTWX_DPRINTF(3, "rx: no frame to continue, info 0x%08x", info);
		return;
	}
	uint32_t part = length - RTW89_PCI_RXBD_INFO_SIZE;
	if (part > sc->sc_rx_join_desc.pkt_size - sc->sc_rx_join_len) {
		rtwx_rx_join_drop(sc);
		RTWX_DPRINTF(3, "rx: joined frame longer than its packet size");
		return;
	}
	memcpy(sc->sc_rx_join + sc->sc_rx_join_len,
		buffer + RTW89_PCI_RXBD_INFO_SIZE, part);
	sc->sc_rx_join_len += part;
	if (!last)
		return;

	sc->sc_rx_joining = false;
	rtwx_rx_dispatch(sc, &sc->sc_rx_join_desc, sc->sc_rx_join,
		sc->sc_rx_join_len);
}


/*!	One RPQ buffer: rtw89_pci_release_tx_skbs() (pci.c:644-695) walks the
	release reports (struct rtw89_pci_rpp_fmt) behind the descriptor; each
	frees the TX slot it names (rtwx_tx_release()).
*/
void
rtwx_rx_release_report(struct rtwx_softc* sc, const uint8_t* buffer)
{
	uint32_t info = rtwx_le32(buffer);
	uint32_t length = FIELD_GET(RTW89_PCI_RXBD_WRITE_SIZE, info);

	if ((info & RTW89_PCI_RXBD_FS) == 0 || (info & RTW89_PCI_RXBD_LS) == 0) {
		RTWX_DPRINTF(3, "rx RPQ: cannot process RP frame not set FS/LS");
		return;
	}

	struct rtwx_rx_desc_info desc;
	if (length > RTW89_PCI_RX_BUF_SIZE
		|| !rtwx_rx_query_desc(buffer, length, &desc)) {
		sc->sc_stats.dropped++;
		return;
	}

	for (uint32_t offset = desc.offset;
			offset + RTW89_PCI_RPP_FMT_SIZE <= length;
			offset += RTW89_PCI_RPP_FMT_SIZE) {
		sc->sc_stats.rpq_reports++;
		rtwx_tx_release(sc, rtwx_le32(buffer + offset));
	}
}
