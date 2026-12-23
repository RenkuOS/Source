/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The transmit side of the RTL8852B (generation AX): the WD page (TXWD
 * body, info, WP info and address info) of each frame, the queue and rate
 * of management and data frames, and the release reports that free the
 * WD pages. Ported from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89: core.c, core.h, txrx.h, pci.c and
 * pci.h. Those files are licensed GPL-2.0 OR BSD-3-Clause; they are used
 * here under BSD-3-Clause. The comments give the file and line each
 * function comes from.
 *
 * Unlike rtw89, which maps the frame for DMA where it is, the frame is
 * copied into a fixed DMA buffer behind its WD page (a "slot"), so the
 * mbuf can be freed at once. A slot is reused only once the hardware has
 * passed its TX BD and its release report has come back, as rtw89 reuses
 * a WD page (rtw89_pci_release_txwd_skb(), pci.c:538-570).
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


/* struct rtw89_txwd_body and _info (core.h:1095-1133, txrx.h:69-149) */
#define RTW89_TXWD_BODY_SIZE			24
#define RTW89_TXWD_INFO_SIZE			24
#define RTW89_TXWD_BODY0_WD_INFO_EN		BIT(22)
#define RTW89_TXWD_BODY0_CHANNEL_DMA	GENMASK(19, 16)
#define RTW89_TXWD_BODY0_HDR_LLC_LEN	GENMASK(15, 11)
#define RTW89_TXWD_BODY0_WD_PAGE		BIT(7)
#define RTW89_TXWD_BODY0_HW_SSN_SEL		GENMASK(3, 2)
#define RTW89_TXWD_BODY0_HW_SSN_MODE	GENMASK(1, 0)
#define RTW89_TXWD_BODY2_MACID			GENMASK(30, 24)
#define RTW89_TXWD_BODY2_TID_INDICATE	BIT(23)
#define RTW89_TXWD_BODY2_QSEL			GENMASK(22, 17)
#define RTW89_TXWD_BODY2_TXPKT_SIZE		GENMASK(13, 0)
#define RTW89_TXWD_BODY3_BK				BIT(13)
#define RTW89_TXWD_BODY3_SW_SEQ			GENMASK(11, 0)
#define RTW89_TXWD_INFO0_USE_RATE		BIT(30)
#define RTW89_TXWD_INFO0_DATA_RATE		GENMASK(24, 16)
#define RTW89_TXWD_INFO0_DATA_STBC		BIT(12)
#define RTW89_TXWD_INFO0_DATA_LDPC		BIT(11)
#define RTW89_TXWD_INFO0_DISDATAFB		BIT(10)
#define RTW89_TXWD_INFO1_DATA_RTY_LOWEST_RATE	GENMASK(24, 16)
#define RTW89_TXWD_INFO2_SEC_TYPE		GENMASK(12, 9)
#define RTW89_TXWD_INFO2_SEC_HW_ENC		BIT(8)
#define RTW89_TXWD_INFO2_SEC_CAM_IDX	GENMASK(7, 0)
#define RTW89_SEC_KEY_TYPE_CCMP128		6		/* core.h:321 */
#define RTWX_CCMP_HDRLEN				8		/* IEEE80211_CCMP_HDRLEN */
#define RTW89_TXWD_INFO4_HW_RTS_EN		BIT(31)
#define RTW89_TXWD_INFO4_RTS_EN			BIT(27)

/* struct rtw89_pci_tx_wp_info and _addr_info_32 (pci.h:1474-1492) */
#define RTW89_PCI_TXWP_INFO_SIZE		8
#define RTW89_PCI_TXWP_VALID			BIT(15)
#define RTW89_PCI_TXADDR_INFO_SIZE		8
#define RTW89_PCI_ADDR_MSDU_LS			BIT(15)
#define RTW89_PCI_ADDR_NUM(x)			((x) & GENMASK(5, 0))

/* enum rtw89_tx_channel (txrx.h:769-787) */
#define RTW89_TXCH_ACH0					0
#define RTW89_TXCH_ACH1					1
#define RTW89_TXCH_ACH2					2
#define RTW89_TXCH_ACH3					3
#define RTW89_TXCH_CH8					8

/* enum rtw89_tx_qsel (txrx.h:798-820) */
#define RTW89_TX_QSEL_BE_0				0x00
#define RTW89_TX_QSEL_BK_0				0x01
#define RTW89_TX_QSEL_VI_0				0x02
#define RTW89_TX_QSEL_VO_0				0x03
#define RTW89_TX_QSEL_B0_MGMT			0x12

/* enum rtw89_rate_section values (core.h:344-357) */
#define RTW89_HW_RATE_CCK1				0x0
#define RTW89_HW_RATE_OFDM6				0x4

/* core.h:1288-1290 */
#define RTW89_MGMT_HW_SSN_SEL			1
#define RTW89_MGMT_HW_SEQ_MODE			1

/* TX status of a release report (core.h:4676-4679) */
#define RTW89_TX_DONE					0x0
#define RTW89_TX_RETRY_LIMIT			0x1
#define RTW89_TX_LIFE_TIME				0x2
#define RTW89_TX_MACID_DROP				0x3

/* struct rtw89_pci_rpp_fmt (pci.h:1506-1514) */
#define RTW89_PCI_RPP_SEQ				GENMASK(30, 16)
#define RTW89_PCI_RPP_TX_STATUS			GENMASK(15, 13)
#define RTW89_PCI_RPP_QSEL				GENMASK(12, 8)

#define RTWX_TX_WD_LEN	(RTW89_TXWD_BODY_SIZE + RTW89_TXWD_INFO_SIZE \
	+ RTW89_PCI_TXWP_INFO_SIZE + RTW89_PCI_TXADDR_INFO_SIZE)

/* slot states */
#define RTWX_TX_SLOT_BUSY				0x1
#define RTWX_TX_SLOT_BD_DONE			0x2		// the hardware passed its BD
#define RTWX_TX_SLOT_RELEASED			0x4		// its release report came


/*!	What rtw89's struct rtw89_tx_desc_info holds for the fields the 8852B
	uses without hardware security and aggregation.
*/
struct rtwx_tx_desc {
	uint16_t	pkt_size;
	uint8_t		ch_dma;
	uint8_t		qsel;
	uint8_t		mac_id;
	bool		tid_indicate;
	uint16_t	seq;
	uint8_t		hdr_llc_len;	// in units of 2 bytes
	bool		is_bmc;
	bool		bk;
	uint8_t		hw_ssn_sel;
	uint8_t		hw_seq_mode;
	bool		use_rate;
	bool		dis_data_fb;
	uint16_t	data_rate;
	uint16_t	data_retry_lowest_rate;
	bool		stbc;
	bool		ldpc;
	bool		sec_en;
	uint8_t		sec_type;
	uint8_t		sec_cam_idx;
};


static const char* const kTxRingNames[RTWX_TX_RING_NUM] = {
	"BE", "BK", "VI", "VO", "MGMT"
};


//	#pragma mark - descriptor (core.c:1478-1655)


/*!	rtw89_core_fill_txdesc() (core.c:1637-1655) with rtw89_build_txwd_body0,
	_body2, _body3 and _info0-4: the TXWD body and info, wd_info always on
	as rtw89 sets it for management and data frames.
*/
static void
rtwx_tx_fill_txdesc(const struct rtwx_tx_desc* desc, uint8_t* wd)
{
	uint32_t* body = (uint32_t*)wd;
	uint32_t* info = (uint32_t*)(wd + RTW89_TXWD_BODY_SIZE);

	memset(wd, 0, RTW89_TXWD_BODY_SIZE + RTW89_TXWD_INFO_SIZE);
	body[0] = htole32(RTW89_TXWD_BODY0_WD_INFO_EN
		| FIELD_PREP(RTW89_TXWD_BODY0_CHANNEL_DMA, desc->ch_dma)
		| FIELD_PREP(RTW89_TXWD_BODY0_HDR_LLC_LEN, desc->hdr_llc_len)
		| RTW89_TXWD_BODY0_WD_PAGE
		| FIELD_PREP(RTW89_TXWD_BODY0_HW_SSN_SEL, desc->hw_ssn_sel)
		| FIELD_PREP(RTW89_TXWD_BODY0_HW_SSN_MODE, desc->hw_seq_mode));
	body[2] = htole32(
		(desc->tid_indicate ? RTW89_TXWD_BODY2_TID_INDICATE : 0)
		| FIELD_PREP(RTW89_TXWD_BODY2_QSEL, desc->qsel)
		| FIELD_PREP(RTW89_TXWD_BODY2_TXPKT_SIZE, desc->pkt_size)
		| FIELD_PREP(RTW89_TXWD_BODY2_MACID, desc->mac_id));
	body[3] = htole32(FIELD_PREP(RTW89_TXWD_BODY3_SW_SEQ, desc->seq)
		| (desc->bk ? RTW89_TXWD_BODY3_BK : 0));

	info[0] = htole32((desc->use_rate ? RTW89_TXWD_INFO0_USE_RATE : 0)
		| FIELD_PREP(RTW89_TXWD_INFO0_DATA_RATE, desc->data_rate)
		| (desc->stbc ? RTW89_TXWD_INFO0_DATA_STBC : 0)
		| (desc->ldpc ? RTW89_TXWD_INFO0_DATA_LDPC : 0)
		| (desc->dis_data_fb ? RTW89_TXWD_INFO0_DISDATAFB : 0));
	info[1] = htole32(FIELD_PREP(RTW89_TXWD_INFO1_DATA_RTY_LOWEST_RATE,
		desc->data_retry_lowest_rate));
	info[2] = htole32(FIELD_PREP(RTW89_TXWD_INFO2_SEC_TYPE, desc->sec_type)
		| (desc->sec_en ? RTW89_TXWD_INFO2_SEC_HW_ENC : 0)
		| FIELD_PREP(RTW89_TXWD_INFO2_SEC_CAM_IDX, desc->sec_cam_idx));
	info[4] = htole32((desc->is_bmc ? 0 : RTW89_TXWD_INFO4_RTS_EN)
		| RTW89_TXWD_INFO4_HW_RTS_EN);
}


/*!	rtw89_core_get_qsel() and rtw89_core_get_tid_indicate() (txrx.h:
	833-890), and rtw89_core_get_ch_dma() (core.c:820-855) for them.
*/
static uint8_t
rtwx_tx_qsel(uint8_t tid)
{
	switch (tid) {
		case 1:
		case 2:
			return RTW89_TX_QSEL_BK_0;
		case 4:
		case 5:
			return RTW89_TX_QSEL_VI_0;
		case 6:
		case 7:
			return RTW89_TX_QSEL_VO_0;
		default:
			return RTW89_TX_QSEL_BE_0;
	}
}


static bool
rtwx_tx_tid_indicate(uint8_t tid)
{
	return tid == 2 || tid == 3 || tid == 5 || tid == 7;
}


/*!	Our ring index of a TX DMA channel: ACH0-3, then CH8. */
static int
rtwx_tx_ring_of_ch(uint8_t ch)
{
	if (ch <= RTW89_TXCH_ACH3)
		return ch;
	if (ch == RTW89_TXCH_CH8)
		return RTWX_TX_RING_MGMT;
	return -1;
}


/*!	rtw89_core_get_ch_dma() (core.c:820-855) for the queues used here. */
static uint8_t
rtwx_tx_ch_of_qsel(uint8_t qsel)
{
	switch (qsel) {
		case RTW89_TX_QSEL_BK_0:
			return RTW89_TXCH_ACH1;
		case RTW89_TX_QSEL_VI_0:
			return RTW89_TXCH_ACH2;
		case RTW89_TX_QSEL_VO_0:
			return RTW89_TXCH_ACH3;
		case RTW89_TX_QSEL_B0_MGMT:
			return RTW89_TXCH_CH8;
		default:
			return RTW89_TXCH_ACH0;
	}
}


/*!	The lowest rate of rtw89_core_get_mgmt_rate() and
	rtw89_core_get_data_rate() (core.c:748-786, 1080-1116): CCK 1M on
	2 GHz, OFDM 6M on 5 GHz, raised to the lowest basic (management) or
	supported (data) rate of the BSS once associated; \a index is that
	rate's index in the band's rate list, or RTWX_TX_RATE_NONE.
*/
static uint16_t
rtwx_tx_rate(struct rtwx_softc* sc, uint8_t index)
{
	uint16_t lowest = sc->sc_chan.band_type == RTW89_BAND_2G
		? RTW89_HW_RATE_CCK1 : RTW89_HW_RATE_OFDM6;
	if (index == RTWX_TX_RATE_NONE)
		return lowest;
	return lowest + index;
}


//	#pragma mark - slots


/*! The slots of ring \a r (see RTWX_TX_SLOTS_MAX). */
static uint32_t
rtwx_tx_ring_slots(int r)
{
	return r == 0 ? RTWX_TX_SLOTS_BE : RTWX_TX_SLOTS_OTHER;
}


/*! The index of ring \a r's first slot in the slot memory. */
static uint32_t
rtwx_tx_ring_first_slot(int r)
{
	uint32_t first = 0;
	for (int i = 0; i < r; i++)
		first += rtwx_tx_ring_slots(i);
	return first;
}


/*! The slots of all rings, for the slot memory. */
uint32_t
rtwx_tx_slots_total(void)
{
	return rtwx_tx_ring_first_slot(RTWX_TX_RING_NUM);
}


/*!	Resets the TX rings' software state; the DMA is stopped (or not set
	up yet), so every slot is free again.
*/
void
rtwx_tx_reset(struct rtwx_softc* sc)
{
	for (int r = 0; r < RTWX_TX_RING_NUM; r++) {
		struct rtwx_tx_ring* ring = &sc->sc_txq[r];
		ring->wp = ring->rp = 0;
		uint32_t slots = rtwx_tx_ring_slots(r);
		ring->free_count = slots;
		ring->watch_released = ring->released;
		ring->watch_ticks = 0;
		for (uint32_t i = 0; i < slots; i++) {
			ring->free[i] = slots - 1 - i;
			ring->slot_state[i] = 0;
		}
	}
}


static void
rtwx_tx_put_slot(struct rtwx_tx_ring* ring, uint8_t slot)
{
	ring->slot_state[slot] = 0;
	ring->free[ring->free_count++] = slot;
}


/*!	rtw89_pci_reclaim_txbd() (pci.c:501-520): marks the BDs the hardware
	has passed since the last call, and frees their slots whose release
	report has already come.
*/
static void
rtwx_tx_reclaim(struct rtwx_softc* sc, int r)
{
	struct rtwx_tx_ring* ring = &sc->sc_txq[r];
	uint32_t hw = rtwx_pci_tx_hw_index(sc, r);
	if (hw >= RTW89_PCI_TXBD_NUM_MAX)
		return;

	while (ring->rp != hw) {
		uint8_t slot = ring->bd_slot[ring->rp];
		ring->rp = (ring->rp + 1) % RTW89_PCI_TXBD_NUM_MAX;
		if (slot >= rtwx_tx_ring_slots(r)
			|| (ring->slot_state[slot] & RTWX_TX_SLOT_BUSY) == 0)
			continue;
		ring->slot_state[slot] |= RTWX_TX_SLOT_BD_DONE;
		if ((ring->slot_state[slot] & RTWX_TX_SLOT_RELEASED) != 0)
			rtwx_tx_put_slot(ring, slot);
	}
}


/*!	Whether ring \a r can take a frame: a free slot and a free BD, after
	reclaiming as __rtw89_pci_check_and_reclaim_tx_resource() does
	(pci.c:1266-1318).
*/
bool
rtwx_tx_ring_available(struct rtwx_softc* sc, int r)
{
	struct rtwx_tx_ring* ring = &sc->sc_txq[r];
	if (ring->free_count == 0)
		rtwx_tx_reclaim(sc, r);
	return ring->free_count != 0;
}


/*!	One release report of RPQ (rtw89_pci_release_rpp() and
	rtw89_pci_release_txwd_skb(), pci.c:538-625): the WD page with this
	sequence number on the ring of this queue is done. A report naming a
	ring or slot that is not in flight is counted and ignored.
*/
void
rtwx_tx_release(struct rtwx_softc* sc, uint32_t rpp)
{
	uint8_t qsel = FIELD_GET(RTW89_PCI_RPP_QSEL, rpp);
	uint16_t seq = FIELD_GET(RTW89_PCI_RPP_SEQ, rpp);
	uint8_t status = FIELD_GET(RTW89_PCI_RPP_TX_STATUS, rpp);
	int r = rtwx_tx_ring_of_ch(rtwx_tx_ch_of_qsel(qsel));

	if (r < 0 || seq >= rtwx_tx_ring_slots(r)
		|| (sc->sc_txq[r].slot_state[seq] & RTWX_TX_SLOT_BUSY) == 0
		|| (sc->sc_txq[r].slot_state[seq] & RTWX_TX_SLOT_RELEASED) != 0) {
		sc->sc_stats.tx_bad_reports++;
		RTWX_DPRINTF(3, "tx: release report qsel %u seq %u not in flight",
			qsel, seq);
		return;
	}

	struct rtwx_tx_ring* ring = &sc->sc_txq[r];
	ring->released++;
	switch (status) {
		case RTW89_TX_DONE:
			break;
		case RTW89_TX_RETRY_LIMIT:
			ring->retry_limit++;
			break;
		case RTW89_TX_LIFE_TIME:
			ring->lifetime++;
			break;
		default:
			ring->dropped++;
			break;
	}
	RTWX_DPRINTF(3, "tx %s: slot %u released, status %u", kTxRingNames[r],
		seq, status);

	ring->slot_state[seq] |= RTWX_TX_SLOT_RELEASED;
	if ((ring->slot_state[seq] & RTWX_TX_SLOT_BD_DONE) == 0)
		rtwx_tx_reclaim(sc, r);
	if ((ring->slot_state[seq] & RTWX_TX_SLOT_BD_DONE) != 0)
		rtwx_tx_put_slot(ring, (uint8_t)seq);
}


//	#pragma mark - transmit (core.c:886-1400, pci.c:1494-1680)


static bool
rtwx_tx_is_bmc(const struct ieee80211_frame* wh)
{
	return IEEE80211_IS_MULTICAST(wh->i_addr1);
}


/*!	Sends the 802.11 frame \a m (already encrypted if it is protected) and
	frees it: rtw89_core_tx_update_desc_info() with the management or
	data info, rtw89_pci_txwd_submit() and rtw89_pci_txbd_submit(), and
	the kick off. Management and null frames go to the management queue
	(CH8) at a fixed rate with hardware sequence numbers; data frames to
	the AC queue of their TID (non-QoS frames, which OpenBSD's net80211
	sends without a block ack agreement, to BE), with the rate chosen by
	the firmware. \a eapol marks an EAPOL frame (rtw89's PACKET_EAPOL:
	no aggregation, "bk"); it also goes to VO at the lowest rate, as
	mac80211 gives control port frames priority 7. With \a sec, a
	protected data frame is encrypted by the hardware: the CCMP header
	(the IV mac80211 generates for the 8852B, which has no hardware
	security header, cam.c:497-498) is put behind the 802.11 header and
	the WD names the key's security CAM entry
	(rtw89_core_tx_update_sec_key(), core.c:686-746); the hardware
	appends the MIC. Returns ENOBUFS if the ring is full, EINVAL for a
	frame that does not fit a slot.
*/
int
rtwx_tx_frame(struct rtwx_softc* sc, struct mbuf* m, bool eapol,
	const struct rtwx_tx_sec* sec)
{
	struct rtwx_tx_desc desc;
	const struct ieee80211_frame* wh;
	uint32_t length = m->m_pkthdr.len;
	uint32_t extra = sec != NULL ? RTWX_CCMP_HDRLEN : 0;

	if (length < sizeof(struct ieee80211_frame_min)
		|| length + extra > RTWX_TX_SLOT_SIZE - RTWX_TX_WD_AREA) {
		m_freem(m);
		return EINVAL;
	}
	if (m->m_len < (int)sizeof(struct ieee80211_frame_min)) {
		m = m_pullup(m, sizeof(struct ieee80211_frame_min));
		if (m == NULL)
			return ENOBUFS;
	}
	wh = mtod(m, const struct ieee80211_frame*);

	memset(&desc, 0, sizeof(desc));
	desc.pkt_size = length + extra;
	desc.mac_id = 0;
	desc.seq = le16toh(*(const uint16_t*)wh->i_seq)
		>> IEEE80211_SEQ_SEQ_SHIFT;
	desc.is_bmc = rtwx_tx_is_bmc(wh);

	uint8_t fc0 = wh->i_fc[0];
	uint8_t fc1 = wh->i_fc[1];
	uint8_t type = wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK;
	uint8_t subtype = wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_MASK;
	bool null = type == IEEE80211_FC0_TYPE_DATA
		&& (subtype == IEEE80211_FC0_SUBTYPE_NODATA
			|| subtype == (IEEE80211_FC0_SUBTYPE_QOS
				| IEEE80211_FC0_SUBTYPE_NODATA));

	if ((type != IEEE80211_FC0_TYPE_DATA || null) && sec != NULL) {
		// protected management frames are encrypted in software, as
		// rtw89 does without hw_mgmt_tx_encrypt (cam.c:497-498)
		m_freem(m);
		return EINVAL;
	}
	if (type != IEEE80211_FC0_TYPE_DATA || null) {
		// rtw89_core_tx_update_mgmt_info() (core.c:906-940)
		desc.qsel = RTW89_TX_QSEL_B0_MGMT;
		desc.hw_ssn_sel = RTW89_MGMT_HW_SSN_SEL;
		desc.hw_seq_mode = RTW89_MGMT_HW_SEQ_MODE;
		desc.use_rate = true;
		desc.dis_data_fb = true;
		desc.data_rate = rtwx_tx_rate(sc, sc->sc_tx_basic_index);
	} else {
		// rtw89_core_tx_update_data_info() (core.c:1118-1155)
		uint8_t tid = 0;
		if ((subtype & IEEE80211_FC0_SUBTYPE_QOS) != 0
			&& m->m_len >= (int)sizeof(struct ieee80211_qosframe)) {
			tid = ((const struct ieee80211_qosframe*)wh)->i_qos[0]
				& IEEE80211_QOS_TID;
		}
		if (eapol) {
			tid = 7;
			desc.bk = true;
			desc.use_rate = true;
			desc.dis_data_fb = true;
			desc.data_rate = rtwx_tx_rate(sc, sc->sc_tx_basic_index);
		}
		desc.qsel = rtwx_tx_qsel(tid);
		desc.tid_indicate = rtwx_tx_tid_indicate(tid);
		desc.stbc = sc->sc_ra_stbc;
		desc.ldpc = sc->sc_ra_ldpc;
		desc.data_retry_lowest_rate = rtwx_tx_rate(sc, sc->sc_tx_supp_index);
		desc.hdr_llc_len = ieee80211_get_hdrlen(wh) >> 1;
		if (sec != NULL) {
			desc.sec_en = true;
			desc.sec_type = RTW89_SEC_KEY_TYPE_CCMP128;
			desc.sec_cam_idx = sec->cam_index;
		}
	}
	desc.ch_dma = rtwx_tx_ch_of_qsel(desc.qsel);

	int r = rtwx_tx_ring_of_ch(desc.ch_dma);
	if (r < 0 || !rtwx_tx_ring_available(sc, r)
		|| !rtwx_pci_tx_bd_available(sc, r)) {
		if (r >= 0)
			sc->sc_txq[r].full++;
		m_freem(m);
		return ENOBUFS;
	}

	// rtw89_pci_txwd_submit() (pci.c:1494-1549) into a slot: the WD
	// page, then the frame behind it
	struct rtwx_tx_ring* ring = &sc->sc_txq[r];
	uint8_t slot = ring->free[--ring->free_count];
	ring->slot_state[slot] = RTWX_TX_SLOT_BUSY;

	uint32_t offset = (rtwx_tx_ring_first_slot(r) + slot) * RTWX_TX_SLOT_SIZE;
	uint8_t* wd = (uint8_t*)sc->sc_txbuf.vaddr + offset;
	uint32_t paddr = (uint32_t)sc->sc_txbuf.paddr + offset;

	uint8_t* frame = wd + RTWX_TX_WD_AREA;
	if (sec != NULL) {
		int header = ieee80211_get_hdrlen(wh);
		m_copydata(m, 0, header, (caddr_t)frame);
		memcpy(frame + header, sec->iv, RTWX_CCMP_HDRLEN);
		m_copydata(m, header, length - header,
			(caddr_t)(frame + header + RTWX_CCMP_HDRLEN));
	} else
		m_copydata(m, 0, length, (caddr_t)frame);
	m_freem(m);
	wh = NULL;

	rtwx_tx_fill_txdesc(&desc, wd);
	uint16_t* wp = (uint16_t*)(wd + RTW89_TXWD_BODY_SIZE
		+ RTW89_TXWD_INFO_SIZE);
	wp[0] = htole16(slot | RTW89_PCI_TXWP_VALID);
	wp[1] = wp[2] = wp[3] = 0;
	uint8_t* addr = (uint8_t*)(wp + 4);
	*(uint16_t*)addr = htole16(length + extra);
	*(uint16_t*)(addr + 2) = htole16(RTW89_PCI_ADDR_MSDU_LS
		| RTW89_PCI_ADDR_NUM(1));
	*(uint32_t*)(addr + 4) = htole32(paddr + RTWX_TX_WD_AREA);

	rtwx_dma_sync(sc, &sc->sc_txbuf, BUS_DMASYNC_PREWRITE);
	ring->bd_slot[ring->wp] = slot;
	ring->wp = (ring->wp + 1) % RTW89_PCI_TXBD_NUM_MAX;
	rtwx_pci_tx_submit(sc, r, ring->wp == 0 ? RTW89_PCI_TXBD_NUM_MAX - 1
		: ring->wp - 1, paddr, RTWX_TX_WD_LEN, ring->wp);
	ring->queued++;
	if (r == 0 && rtwx_tx_ring_slots(r) - ring->free_count
			> sc->sc_tx_be_max_in_flight)
		sc->sc_tx_be_max_in_flight = rtwx_tx_ring_slots(r) - ring->free_count;

	RTWX_DPRINTF(3, "tx %s: slot %u, fc 0x%02x%02x len %u seq %u%s rate 0x%x%s",
		kTxRingNames[r], slot, fc0, fc1, length + extra, desc.seq,
		sec != NULL ? " hw-ccmp" : "",
		desc.use_rate ? desc.data_rate : desc.data_retry_lowest_rate,
		desc.use_rate ? "" : " (RA)");
	return 0;
}


/*!	After the DMA has stopped: every slot is free again; logs the ring
	counters. rtw89 frees the pending pages the same way
	(rtw89_pci_release_pending_txwd_skb(), pci.c:627-642).
*/
void
rtwx_tx_stop(struct rtwx_softc* sc)
{
	for (int r = 0; r < RTWX_TX_RING_NUM; r++) {
		struct rtwx_tx_ring* ring = &sc->sc_txq[r];
		if (ring->queued == 0)
			continue;
		RTWX_NOTE("tx %s: %" B_PRIu32 " queued, %" B_PRIu32 " released (%"
			B_PRIu32 " retry limit, %" B_PRIu32 " lifetime, %" B_PRIu32
			" dropped), %" B_PRIu32 " still in flight", kTxRingNames[r],
			ring->queued, ring->released, ring->retry_limit, ring->lifetime,
			ring->dropped, (rtwx_tx_ring_slots(r) - ring->free_count));
	}
	rtwx_tx_reset(sc);
}


/*!	The TX part of the health check (not in rtw89, which relies on its
	SER and the mac80211 queue timeouts): a ring holding frames whose
	release reports have not advanced for RTWX_TX_STUCK_TICKS checks is
	stuck. Returns that ring, or -1.
*/
int
rtwx_tx_check_stuck(struct rtwx_softc* sc)
{
	for (int r = 0; r < RTWX_TX_RING_NUM; r++) {
		struct rtwx_tx_ring* ring = &sc->sc_txq[r];
		rtwx_tx_reclaim(sc, r);
		if (ring->free_count == rtwx_tx_ring_slots(r)
			|| ring->released != ring->watch_released) {
			ring->watch_released = ring->released;
			ring->watch_ticks = 0;
			continue;
		}
		if (++ring->watch_ticks >= RTWX_TX_STUCK_TICKS) {
			RTWX_NOTE("tx %s: stuck, %" B_PRIu32 " frames in flight without "
				"a release report for %u s", kTxRingNames[r],
				(rtwx_tx_ring_slots(r) - ring->free_count),
				RTWX_TX_STUCK_TICKS * RTWX_TRACK_PERIOD_MS / 1000);
			return r;
		}
	}
	return -1;
}


/*!	Logs the counters of the rings that were used, in one line. */
void
rtwx_tx_log_rings(struct rtwx_softc* sc, const char* prefix)
{
	char line[384];
	int length = 0;
	line[0] = '\0';
	for (int r = 0; r < RTWX_TX_RING_NUM; r++) {
		const struct rtwx_tx_ring* ring = &sc->sc_txq[r];
		if (ring->queued == 0 && ring->full == 0)
			continue;
		length += snprintf(line + length, sizeof(line) - length,
			"%s%s %" B_PRIu32 "/%" B_PRIu32 " in flight %" B_PRIu32 " full %"
			B_PRIu32 " retry %" B_PRIu32 " life %" B_PRIu32 " drop %" B_PRIu32,
			length == 0 ? "" : "; ", kTxRingNames[r], ring->queued,
			ring->released, (rtwx_tx_ring_slots(r) - ring->free_count),
			ring->full, ring->retry_limit, ring->lifetime, ring->dropped);
		if (length >= (int)sizeof(line))
			break;
	}
	RTWX_NOTE("%stx (queued/released): %s", prefix,
		line[0] != '\0' ? line : "nothing sent");
}
