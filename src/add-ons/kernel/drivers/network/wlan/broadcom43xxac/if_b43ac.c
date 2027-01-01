/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * FreeBSD net80211 PCI front-end bridging Haiku's freebsd_wlan stack
 * to the b43-next / bcma-next AC-PHY driver core (b43ac_core.a).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/module.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/errno.h>
#include <sys/bus.h>
#include <sys/rman.h>
#include <sys/socket.h>
#include <sys/mbuf.h>
#include <sys/sx.h>
#include <sys/taskqueue.h>
#include <sys/firmware.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <net/if.h>
#include <net/if_var.h>
#include <net/if_media.h>
#include <net/if_arp.h>
#include <net/ethernet.h>

#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_radiotap.h>
#include <net80211/ieee80211_ratectl.h>
#include <net80211/ieee80211_vht.h>

#include <dev/pci/pcivar.h>
#include <dev/pci/pcireg.h>

#include "b43ac_bridge.h"

#define B43AC_PCI_VENDOR_BROADCOM 0x14e4

struct b43ac_vap {
	struct ieee80211vap bv_vap;
	int (*bv_newstate)(struct ieee80211vap *, enum ieee80211_state, int);
	void (*bv_bmiss)(struct ieee80211vap *);
};
#define B43AC_VAP(vap) ((struct b43ac_vap *)(vap))

struct b43ac_diag_rl {
	unsigned long begin;
	int           printed;
	int           missed;
};

static inline bool
b43ac_diag_rl_allow(struct b43ac_diag_rl *rl, int interval_ticks, int burst,
	int *missed_out)
{
	int prev_missed = rl->missed;
	unsigned long prev_begin = rl->begin;
	if (!b43ac_ratelimit_check((unsigned long)ticks, interval_ticks, burst,
		    &rl->begin, &rl->printed, &rl->missed))
		return false;
	*missed_out = (rl->begin != prev_begin) ? prev_missed : 0;
	return true;
}

struct b43ac_tx_cookie {
	struct ieee80211_node *ni;
	struct mbuf *m;
	int pktlen;
	bool is_data;
};

struct b43ac_softc {
	device_t             sc_dev;
	struct ieee80211com  sc_ic;
	struct mtx           sc_mtx;
	struct sx            sc_state_sx;

	int                  sc_mem_rid;
	struct resource     *sc_mem_res;
	int                  sc_irq_rid;
	struct resource     *sc_irq_res;
	void                *sc_irq_handle;
	bool                 sc_msi;

	void                *sc_core;
	struct b43ac_hw_caps sc_caps;
	bool                 sc_caps_ready;
	bool                 sc_running;
	bool                 sc_detaching;
	bool                 sc_scanning;

	/* Deferred TX queue & A-MPDU hooks */
	struct mbufq         sc_txq;
	struct task          sc_tx_task;
	int                (*sc_ampdu_enable)(struct ieee80211_node *,
	                        struct ieee80211_tx_ampdu *);
	int                (*sc_addba_response)(struct ieee80211_node *,
	                        struct ieee80211_tx_ampdu *, int, int, int);
	void               (*sc_addba_stop)(struct ieee80211_node *,
	                        struct ieee80211_tx_ampdu *);
	unsigned long        sc_addba_cooldown_until[WME_NUM_TID];

	/* Rate-limited beacon-miss diagnostics */
	struct b43ac_diag_rl sc_bmiss_rl;
};

static void b43ac_tx_task_cb(void *arg, int pending);

static const struct b43ac_pci_dev_entry {
	uint16_t    vid;
	uint16_t    did;
	const char *desc;
} b43ac_pci_devices[] = {
	{ B43AC_PCI_VENDOR_BROADCOM, 0x43a0, "Broadcom BCM4360 802.11ac Wireless LAN" },
	{ B43AC_PCI_VENDOR_BROADCOM, 0x43b1, "Broadcom BCM4352 802.11ac Wireless LAN" },
	{ B43AC_PCI_VENDOR_BROADCOM, 0x43b3, "Broadcom BCM4352 802.11ac Wireless LAN" },
	{ B43AC_PCI_VENDOR_BROADCOM, 0x4360, "Broadcom BCM4360 802.11ac Wireless LAN" },
	/*
	 * Single-band / alternate-revision PCI IDs (0x43a1, 0x43a2, 0x43b2) are
	 * intentionally omitted until they can be verified on real hardware.
	 */
	{ 0, 0, NULL }
};

/* =========================================================================
 * Host Callbacks passed into b43ac_core.a
 * ========================================================================= */

static uint32_t
b43ac_cb_pci_read_config(void *fbsd_dev, int reg, int width)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)fbsd_dev;
	return pci_read_config(sc->sc_dev, reg, width);
}

static void
b43ac_cb_pci_write_config(void *fbsd_dev, int reg, int width, uint32_t val)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)fbsd_dev;
	pci_write_config(sc->sc_dev, reg, val, width);
}

static int
b43ac_cb_load_firmware(const char *name, const uint8_t **data, size_t *size, void **fw_handle)
{
	/* Strip any "b43/" prefix: Haiku firmware_get looks under data/firmware/broadcom43xxac/<name> */
	const char *slash = strrchr(name, '/');
	const char *base = slash ? (slash + 1) : name;

	const struct firmware *fw = firmware_get(base);
	if (fw == NULL)
		fw = firmware_get(name);
	if (fw == NULL)
		return ENOENT;

	*data = (const uint8_t *)fw->data;
	*size = fw->datasize;
	*fw_handle = (void *)(uintptr_t)fw;
	return 0;
}

static void
b43ac_cb_release_firmware(void *fw_handle)
{
	if (fw_handle != NULL)
		firmware_put((const struct firmware *)fw_handle, FIRMWARE_UNLOAD);
}

static void
b43ac_cb_hw_registered(void *fbsd_dev, const struct b43ac_hw_caps *caps)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)fbsd_dev;
	sc->sc_caps = *caps;
	sc->sc_caps_ready = true;
}

static void
b43ac_drain_txq_drop(struct b43ac_softc *sc)
{
	struct mbufq drop;
	struct mbuf *m;

	mbufq_init(&drop, B43AC_TXQ_MAXLEN);
	mtx_lock(&sc->sc_mtx);
	mbufq_concat(&drop, &sc->sc_txq);
	mtx_unlock(&sc->sc_mtx);

	while ((m = mbufq_dequeue(&drop)) != NULL) {
		struct ieee80211_node *ni =
			(struct ieee80211_node *)m->m_pkthdr.rcvif;
		m->m_pkthdr.rcvif = NULL;
		if (ni != NULL)
			ieee80211_free_node(ni);
		m_freem(m);
	}
}

static void
b43ac_kick_txq(struct b43ac_softc *sc)
{
	bool schedule;

	mtx_lock(&sc->sc_mtx);
	schedule = sc->sc_running && !sc->sc_detaching &&
		!mbufq_empty(&sc->sc_txq);
	mtx_unlock(&sc->sc_mtx);

	if (schedule)
		taskqueue_enqueue(taskqueue_thread, &sc->sc_tx_task);
}

static void
b43ac_cb_rx_frame(void *fbsd_dev, const uint8_t *data, size_t len,
	int rssi_dbm, int noise_dbm, int freq_mhz, uint32_t flags)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)fbsd_dev;
	struct ieee80211com *ic = &sc->sc_ic;
	struct mbuf *m;
	struct ieee80211_node *ni;
	struct ieee80211_frame_min *wh;
	int rssi_rel;
	(void)freq_mhz;

	if (!__atomic_load_n(&sc->sc_running, __ATOMIC_ACQUIRE) ||
	    len < sizeof(struct ieee80211_frame_min))
		return;

	m = m_get2((int)len, M_NOWAIT, MT_DATA, M_PKTHDR);
	if (m == NULL)
		return;

	memcpy(mtod(m, void *), data, len);
	m->m_pkthdr.len = m->m_len = (int)len;

	/* FreeBSD net80211 rssi is in 0.5 dB steps above noise floor, clamped to int8_t */
	rssi_rel = b43ac_rssi_to_net80211(rssi_dbm, noise_dbm);

	wh = mtod(m, struct ieee80211_frame_min *);
	ni = ieee80211_find_rxnode(ic, wh);

	/*
	 * Guard against passing an un-decrypted protected data frame into
	 * net80211 when net80211 relies on hardware decryption for the key
	 * (IEEE80211_KEY_SWDECRYPT clear).
	 */
	if (len >= sizeof(struct ieee80211_frame)) {
		const struct ieee80211_frame *f =
			(const struct ieee80211_frame *)wh;
		bool is_prot_data =
			((f->i_fc[0] & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_DATA) &&
			((f->i_fc[1] & IEEE80211_FC1_PROTECTED) != 0);
		if (is_prot_data && (flags & B43AC_RX_FLAG_DECRYPTED) == 0) {
			bool key_defined = false;
			bool sw_decrypt = false;
			if (ni != NULL && ni->ni_vap != NULL) {
				int hdrlen = ieee80211_hdrsize(f);
				const struct ieee80211_key *k = NULL;
				if (IEEE80211_IS_MULTICAST(f->i_addr1) ||
				    IEEE80211_KEY_UNDEFINED(&ni->ni_ucastkey)) {
					if ((int)len >= hdrlen + IEEE80211_WEP_IVLEN + 1) {
						uint8_t keyid = data[hdrlen + IEEE80211_WEP_IVLEN];
						k = &ni->ni_vap->iv_nw_keys[keyid >> 6];
					}
				} else {
					k = &ni->ni_ucastkey;
				}
				if (k != NULL && !IEEE80211_KEY_UNDEFINED(k)) {
					uint32_t kflags = __atomic_load_n(&k->wk_flags,
						__ATOMIC_ACQUIRE);
					key_defined = true;
					sw_decrypt = (kflags & IEEE80211_KEY_SWDECRYPT) != 0;
				}
			}
			if (b43ac_rx_drop_undecrypted(true, false, key_defined, sw_decrypt)) {
				if (ni != NULL)
					ieee80211_free_node(ni);
				m_freem(m);
				return;
			}
		}
	}

	if (ni != NULL) {
		if ((ni->ni_flags & (IEEE80211_NODE_HT | IEEE80211_NODE_VHT)) != 0)
			m->m_flags |= M_AMPDU;
		(void)ieee80211_input(ni, m, rssi_rel, noise_dbm);
		ieee80211_free_node(ni);
	} else {
		(void)ieee80211_input_all(ic, m, rssi_rel, noise_dbm);
	}
}

static void
b43ac_cb_tx_done(void *fbsd_dev, void *cookie_ptr, bool acked, uint8_t retries)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)fbsd_dev;
	struct b43ac_tx_cookie *cookie = (struct b43ac_tx_cookie *)cookie_ptr;

	if (cookie == NULL)
		return;

	if (cookie->ni != NULL && cookie->is_data) {
		struct ieee80211_ratectl_tx_status txs;
		memset(&txs, 0, sizeof(txs));
		txs.flags = IEEE80211_RATECTL_STATUS_PKTLEN |
			IEEE80211_RATECTL_STATUS_LONG_RETRY;
		txs.pktlen = cookie->pktlen;
		txs.long_retries = retries;
		txs.status = acked ? IEEE80211_RATECTL_TX_SUCCESS :
			IEEE80211_RATECTL_TX_FAIL_LONG;
		ieee80211_ratectl_tx_complete(cookie->ni, &txs);
	}

	if (cookie->m != NULL) {
		if (cookie->ni != NULL)
			ieee80211_tx_complete(cookie->ni, cookie->m, acked ? 0 : 1);
		else
			m_freem(cookie->m);
	} else if (cookie->ni != NULL) {
		ieee80211_free_node(cookie->ni);
	}

	free(cookie, M_DEVBUF);

	if (sc != NULL && sc->sc_core != NULL && !b43ac_core_tx_busy(sc->sc_core))
		b43ac_kick_txq(sc);
}

static void
b43ac_cb_stop_queues(void *fbsd_dev)
{
	(void)fbsd_dev;
}

static void
b43ac_cb_wake_queues(void *fbsd_dev)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)fbsd_dev;
	if (sc != NULL)
		b43ac_kick_txq(sc);
}

/* =========================================================================
 * FreeBSD net80211 Rate Mapping & TX Path
 * ========================================================================= */

static uint8_t
b43ac_fbsd_rate_to_idx(uint8_t rate_half_mbps, bool is_5ghz)
{
	uint8_t r = rate_half_mbps & IEEE80211_RATE_VAL;
	if (is_5ghz) {
		/* b43 5GHz rate table: 6, 9, 12, 18, 24, 36, 48, 54 Mbps */
		switch (r) {
		case 12:  return 0;
		case 18:  return 1;
		case 24:  return 2;
		case 36:  return 3;
		case 48:  return 4;
		case 72:  return 5;
		case 96:  return 6;
		case 108: return 7;
		default:  return 0;
		}
	}
	/* b43 2.4GHz rate table: 1, 2, 5.5, 11, 6, 9, 12, 18, 24, 36, 48, 54 */
	switch (r) {
	case 2:   return 0;
	case 4:   return 1;
	case 11:  return 2;
	case 22:  return 3;
	case 12:  return 4;
	case 18:  return 5;
	case 24:  return 6;
	case 36:  return 7;
	case 48:  return 8;
	case 72:  return 9;
	case 96:  return 10;
	case 108: return 11;
	default:  return 0;
	}
}

static uint8_t
b43ac_wme_ac_to_linux(int ac)
{
	switch (ac) {
	case WME_AC_VO: return 0;
	case WME_AC_VI: return 1;
	case WME_AC_BE: return 2;
	case WME_AC_BK: return 3;
	default:        return 2;
	}
}

static void
b43ac_select_tx_rate(struct ieee80211com *ic, struct ieee80211_node *ni,
	const struct ieee80211_frame *wh, const struct ieee80211_bpf_params *params,
	uint32_t pktlen, bool is_ampdu_mpdu, struct b43ac_tx_params *txp)
{
	const struct ieee80211_txparam *tp;
	uint8_t max_streams = ic->ic_txstream > 0 ? ic->ic_txstream : 1;

	if (params != NULL && params->ibp_rate0 != 0) {
		txp->rate_idx = b43ac_fbsd_rate_to_idx(params->ibp_rate0, txp->is_5ghz);
		return;
	}
	if (txp->is_mgmt || IEEE80211_IS_MULTICAST(wh->i_addr1)) {
		txp->rate_idx = 0; /* 6 Mbps on 5G, 1 Mbps on 2.4G */
		return;
	}
	if (ni == NULL) {
		txp->rate_idx = 0;
		return;
	}

	tp = ni->ni_txparms;
	if (tp != NULL && tp->ucastrate != IEEE80211_FIXED_RATE_NONE) {
		if (tp->ucastrate & IEEE80211_RATE_MCS) {
			txp->is_ht = true;
			txp->rate_idx = tp->ucastrate & IEEE80211_RATE_VAL;
		} else {
			txp->rate_idx = b43ac_fbsd_rate_to_idx(tp->ucastrate, txp->is_5ghz);
		}
	} else {
		struct ieee80211_node_txrate txr;
		memset(&txr, 0, sizeof(txr));
		ieee80211_ratectl_rate(ni, NULL, pktlen);
		ieee80211_node_get_txrate(ni, &txr);
		if (txr.type == IEEE80211_NODE_TXRATE_VHT) {
			txp->is_vht = true;
			txp->rate_idx = txr.mcs;
			txp->nss = (txr.nss >= 1 && txr.nss <= max_streams)
				? txr.nss : 1;
		} else if (txr.type == IEEE80211_NODE_TXRATE_HT) {
			txp->is_ht = true;
			txp->rate_idx = txr.mcs;
		} else if (txr.dot11rate != 0) {
			txp->rate_idx = b43ac_fbsd_rate_to_idx(txr.dot11rate, txp->is_5ghz);
		} else {
			txp->rate_idx = txp->is_5ghz ? 7 : 11; /* 54 Mbps OFDM fallback */
		}
	}

	if (ic->ic_curchan == NULL)
		return;

	if (txp->is_vht) {
		if (ni != NULL && ieee80211_vht_check_tx_bw(ni, NET80211_STA_RX_BW_80)) {
			txp->bw_mhz = 80;
			txp->short_gi = (ni->ni_vhtcap & IEEE80211_VHTCAP_SHORT_GI_80) != 0;
		} else if (ni != NULL && ieee80211_vht_check_tx_bw(ni, NET80211_STA_RX_BW_40)) {
			txp->bw_mhz = 40;
			txp->short_gi = (ni->ni_htcap & IEEE80211_HTCAP_SHORTGI40) != 0;
		} else {
			txp->bw_mhz = 20;
			txp->short_gi = (ni != NULL &&
				(ni->ni_htcap & IEEE80211_HTCAP_SHORTGI20) != 0);
		}
		txp->use_ldpc = (ni != NULL &&
			(ni->ni_vhtcap & IEEE80211_VHTCAP_RXLDPC) != 0);
	} else if (txp->is_ht) {
		if (IEEE80211_IS_CHAN_HT40(ic->ic_curchan) &&
		    ni->ni_chw == NET80211_STA_RX_BW_40) {
			txp->bw_mhz = 40;
			txp->short_gi = (ni->ni_htcap & IEEE80211_HTCAP_SHORTGI40) != 0;
		} else {
			txp->bw_mhz = 20;
			txp->short_gi = (ni->ni_htcap & IEEE80211_HTCAP_SHORTGI20) != 0;
		}
		txp->use_ldpc = (ni->ni_htcap & IEEE80211_HTCAP_LDPC) != 0;
	}

	if ((txp->is_vht || txp->is_ht) && is_ampdu_mpdu &&
	    !txp->is_mgmt && !txp->no_ack)
		txp->is_ampdu = true;
}

static int
b43ac_send_mbuf(struct b43ac_softc *sc, struct ieee80211_node *ni,
	struct mbuf *m, const struct ieee80211_bpf_params *params, bool is_raw,
	bool allow_queue)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_frame *wh;
	uint8_t *lin = NULL;
	const uint8_t *tx_buf;
	struct b43ac_tx_params txp;
	struct b43ac_tx_cookie *cookie;
	int8_t hw_key_idx = B43AC_HW_KEY_NONE;
	bool is_ampdu_mpdu;
	bool is_data_frame;
	bool is_eapol;
	int err;

	/*
	 * Ownership contracts in FreeBSD/Haiku net80211:
	 * - ic_transmit (!is_raw): on non-zero return, ieee80211_parent_xmitpkt()
	 *   reads m->m_pkthdr.rcvif, frees ni and m, and bumps OERRORS. So early
	 *   rejects must leave m and m->m_pkthdr.rcvif intact; returning 0 after
	 *   queuing into sc_txq transfers ownership to sc_txq; once m is mutated
	 *   (e.g. crypto_encap), we own it and return 0 on failure.
	 * - ic_raw_xmit (is_raw): on non-zero return, ieee80211_raw_output()
	 *   frees ni (NOT m), so we free m only and return the error.
	 */
	if (!__atomic_load_n(&sc->sc_running, __ATOMIC_ACQUIRE) ||
	    sc->sc_core == NULL) {
		if (is_raw)
			m_freem(m);
		return ENETDOWN;
	}

	if (m->m_pkthdr.len <= 0 || m->m_pkthdr.len > 4096 ||
	    m->m_len < (int)sizeof(struct ieee80211_frame_min)) {
		if (is_raw)
			m_freem(m);
		return EMSGSIZE;
	}

	/*
	 * Apply TX backpressure BEFORE assigning BA sequence numbers or CCMP
	 * packet numbers, so queued/deferred frames never create sequence-space holes.
	 */
	wh = mtod(m, struct ieee80211_frame *);
	is_data_frame = ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_DATA);
	is_eapol = (m->m_flags & M_EAPOL) != 0;
	if (b43ac_should_defer_tx(
	        __atomic_load_n(&sc->sc_scanning, __ATOMIC_ACQUIRE) ||
	            b43ac_core_tx_paused(sc->sc_core),
	        is_raw, is_data_frame && !is_eapol) ||
	    (!is_raw && is_data_frame && !is_eapol &&
	        b43ac_core_tx_busy(sc->sc_core)) ||
	    b43ac_should_queue_tx_fifo(allow_queue, is_raw, is_eapol,
	        !mbufq_empty(&sc->sc_txq))) {
		bool kick_task;
		if (!allow_queue || is_raw)
			return ENOBUFS;
		mtx_lock(&sc->sc_mtx);
		if (!sc->sc_running || sc->sc_detaching) {
			mtx_unlock(&sc->sc_mtx);
			return ENETDOWN;
		}
		err = (mbufq_enqueue(&sc->sc_txq, m) == 0) ? 0 : ENOBUFS;
		kick_task = (err == 0 &&
		    !__atomic_load_n(&sc->sc_scanning, __ATOMIC_ACQUIRE));
		mtx_unlock(&sc->sc_mtx);
		if (kick_task)
			taskqueue_enqueue(taskqueue_thread, &sc->sc_tx_task);
		return err;
	}

	/* Point of no return for ic_transmit: we now own m and ni. */
	if (!is_raw)
		m->m_pkthdr.rcvif = NULL;

	is_ampdu_mpdu = (!is_raw && (m->m_flags & M_AMPDU_MPDU) != 0);

	/*
	 * FreeBSD net80211 intentionally leaves wh->i_seq zeroed on M_AMPDU_MPDU
	 * frames so the driver assigns the sequence number right before HW queueing.
	 */
	if (is_ampdu_mpdu && ni != NULL)
		ieee80211_output_seqno_assign(ni, -1, m);

	/*
	 * Encapsulate privacy header (IV). For HW-offloaded CCMP keys,
	 * IEEE80211_KEY_SWENCRYPT is clear so ccmp_encap inserts the 8-byte
	 * CCMP IV and skips software AES encryption; hardware encrypts + MICs.
	 */
	wh = mtod(m, struct ieee80211_frame *);
	if ((wh->i_fc[1] & IEEE80211_FC1_PROTECTED) != 0 && ni != NULL) {
		struct ieee80211_key *k = ieee80211_crypto_encap(ni, m);
		if (k == NULL) {
			err = EIO;
			goto fail_consumed;
		}
		if ((k->wk_flags & IEEE80211_KEY_SWENCRYPT) == 0 &&
		    k->wk_cipher != NULL &&
		    k->wk_cipher->ic_cipher == IEEE80211_CIPHER_AES_CCM)
			hw_key_idx = (int8_t)k->wk_keyix;
		wh = mtod(m, struct ieee80211_frame *);
	}

	if (m->m_pkthdr.len <= 0 || m->m_pkthdr.len > 4096) {
		err = EMSGSIZE;
		goto fail_consumed;
	}

	memset(&txp, 0, sizeof(txp));
	txp.hw_key_idx = B43AC_HW_KEY_NONE;
	is_data_frame = ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_DATA);
	txp.is_5ghz = (ic->ic_curchan != NULL && IEEE80211_IS_CHAN_5GHZ(ic->ic_curchan));
	txp.is_mgmt = is_raw || !is_data_frame || is_eapol;
	txp.no_ack = IEEE80211_IS_MULTICAST(wh->i_addr1) ||
		(params != NULL && (params->ibp_flags & IEEE80211_BPF_NOACK));
	txp.short_preamble = !txp.is_5ghz && (ic->ic_flags & IEEE80211_F_SHPREAMBLE) != 0;
	txp.ac_queue = txp.is_mgmt ? 0 : b43ac_wme_ac_to_linux(M_WME_GETAC(m));
	if (is_data_frame)
		txp.hw_key_idx = hw_key_idx;

	b43ac_select_tx_rate(ic, ni, wh, params, (uint32_t)m->m_pkthdr.len,
		is_ampdu_mpdu, &txp);

	if (m->m_next == NULL && m->m_len >= m->m_pkthdr.len) {
		tx_buf = mtod(m, const uint8_t *);
	} else {
		/* Multi-mbuf chains (including > 2048 B frames) must be copied cleanly. */
		lin = malloc((size_t)m->m_pkthdr.len, M_DEVBUF, M_NOWAIT);
		if (lin == NULL) {
			err = ENOBUFS;
			goto fail_consumed;
		}
		m_copydata(m, 0, m->m_pkthdr.len, (caddr_t)lin);
		tx_buf = lin;
	}

	cookie = malloc(sizeof(*cookie), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (cookie == NULL) {
		free(lin, M_DEVBUF);
		err = ENOMEM;
		goto fail_consumed;
	}
	cookie->ni = ni;
	cookie->m = m;
	cookie->pktlen = m->m_pkthdr.len;
	cookie->is_data = !txp.is_mgmt && !txp.no_ack;

	err = b43ac_core_tx(sc->sc_core, tx_buf,
		(size_t)m->m_pkthdr.len, &txp, cookie);
	free(lin, M_DEVBUF);
	if (err != 0) {
		free(cookie, M_DEVBUF);
		err = (err == B43AC_ERR_NOBUFS) ? ENOBUFS : EIO;
		goto fail_consumed;
	}

	return 0;

fail_consumed:
	m_freem(m);
	if (is_raw)
		return err;
	if (ni != NULL) {
		if (ni->ni_vap != NULL && ni->ni_vap->iv_ifp != NULL)
			if_inc_counter(ni->ni_vap->iv_ifp, IFCOUNTER_OERRORS, 1);
		ieee80211_free_node(ni);
	}
	return 0;
}

static int
b43ac_transmit(struct ieee80211com *ic, struct mbuf *m)
{
	struct b43ac_softc *sc = ic->ic_softc;
	struct ieee80211_node *ni = (struct ieee80211_node *)m->m_pkthdr.rcvif;
	return b43ac_send_mbuf(sc, ni, m, NULL, false, true);
}

static int
b43ac_raw_xmit(struct ieee80211_node *ni, struct mbuf *m,
	const struct ieee80211_bpf_params *params)
{
	struct b43ac_softc *sc = ni->ni_ic->ic_softc;
	return b43ac_send_mbuf(sc, ni, m, params, true, false);
}

static void
b43ac_tx_task_cb(void *arg, int pending)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)arg;
	struct ieee80211com *ic = &sc->sc_ic;
	(void)pending;

	for (;;) {
		struct mbuf *m;
		struct ieee80211_node *ni;
		bool running;
		int err;

		IEEE80211_TX_LOCK(ic);
		mtx_lock(&sc->sc_mtx);
		running = sc->sc_running && !sc->sc_detaching &&
			sc->sc_core != NULL;
		m = mbufq_dequeue(&sc->sc_txq);
		if (m == NULL) {
			mtx_unlock(&sc->sc_mtx);
			IEEE80211_TX_UNLOCK(ic);
			break;
		}
		mtx_unlock(&sc->sc_mtx);

		ni = (struct ieee80211_node *)m->m_pkthdr.rcvif;
		if (!running) {
			IEEE80211_TX_UNLOCK(ic);
			m->m_pkthdr.rcvif = NULL;
			if (ni != NULL)
				ieee80211_free_node(ni);
			m_freem(m);
			continue;
		}

		err = b43ac_send_mbuf(sc, ni, m, NULL, false, false);
		if (err == ENOBUFS) {
			mtx_lock(&sc->sc_mtx);
			if (sc->sc_running && !sc->sc_detaching) {
				mbufq_prepend(&sc->sc_txq, m);
				mtx_unlock(&sc->sc_mtx);
				IEEE80211_TX_UNLOCK(ic);
				break;
			}
			mtx_unlock(&sc->sc_mtx);
			IEEE80211_TX_UNLOCK(ic);
			m->m_pkthdr.rcvif = NULL;
			if (ni != NULL)
				ieee80211_free_node(ni);
			m_freem(m);
			break;
		}
		IEEE80211_TX_UNLOCK(ic);
		if (err != 0) {
			m->m_pkthdr.rcvif = NULL;
			if (ni != NULL) {
				if (ni->ni_vap != NULL && ni->ni_vap->iv_ifp != NULL)
					if_inc_counter(ni->ni_vap->iv_ifp, IFCOUNTER_OERRORS, 1);
				ieee80211_free_node(ni);
			}
			m_freem(m);
		}
	}
}

/* =========================================================================
 * FreeBSD net80211 Control & State Callbacks
 * ========================================================================= */

static void
b43ac_getradiocaps(struct ieee80211com *ic, int maxchans, int *nchans,
	struct ieee80211_channel chans[])
{
	struct b43ac_softc *sc = ic->ic_softc;
	uint8_t bands[IEEE80211_MODE_BYTES];
	uint8_t ch2g[14];
	uint8_t ch5g[48];
	int n2 = 0, n5 = 0;
	uint32_t i;
	int k;

	for (i = 0; i < sc->sc_caps.n_channels; i++) {
		const struct b43ac_channel_info *ci = &sc->sc_caps.channels[i];
		if (ci->band == 0 && ci->hw_value >= 1 && ci->hw_value <= 13 && n2 < 14) {
			ch2g[n2++] = ci->hw_value;
		} else if (ci->band == 1 && ci->hw_value >= 36 && ci->hw_value <= 165 && n5 < 48) {
			ch5g[n5++] = ci->hw_value;
		}
	}

	*nchans = 0;
	if (n5 > 0) {
		int cbw5 = NET80211_CBW_FLAG_HT40;
		memset(bands, 0, sizeof(bands));
		setbit(bands, IEEE80211_MODE_11A);
		setbit(bands, IEEE80211_MODE_11NA);
		if (sc->sc_caps.has_vht) {
			setbit(bands, IEEE80211_MODE_VHT_5GHZ);
			cbw5 |= NET80211_CBW_FLAG_VHT80;
		}
		ieee80211_add_channel_list_5ghz(chans, maxchans, nchans,
			ch5g, n5, bands, cbw5);
	}
	if (n2 > 0) {
		memset(bands, 0, sizeof(bands));
		/* 11G/11NG already include 11b CCK rates; omit pure 11B channels
		 * so scan_sta never latches an 11n AP onto a non-HT 11b channel. */
		setbit(bands, IEEE80211_MODE_11G);
		setbit(bands, IEEE80211_MODE_11NG);
		ieee80211_add_channel_list_2ghz(chans, maxchans, nchans,
			ch2g, n2, bands, NET80211_CBW_FLAG_HT40);
	}

	/* Preserve passive-scan (NO_IR) and DFS regulatory flags. Since the
	 * Linux compat layer has no regulatory DB, also apply conservative
	 * PASSIVE / DFS defaults for 2.4 GHz ch12-13 and 5 GHz UNII-2 (52-144). */
	for (k = 0; k < *nchans; k++) {
		uint32_t rflags = b43ac_chan_default_reg_flags(chans[k].ic_ieee);
		for (i = 0; i < sc->sc_caps.n_channels; i++) {
			const struct b43ac_channel_info *ci = &sc->sc_caps.channels[i];
			if (ci->hw_value == chans[k].ic_ieee) {
				rflags |= ci->flags;
				break;
			}
		}
		if ((rflags & B43AC_CHAN_FLAG_NO_IR) != 0)
			chans[k].ic_flags |= IEEE80211_CHAN_PASSIVE;
		if ((rflags & B43AC_CHAN_FLAG_RADAR) != 0)
			chans[k].ic_flags |= IEEE80211_CHAN_DFS | IEEE80211_CHAN_PASSIVE;
	}
}

static void
b43ac_extract_chan_params(const struct ieee80211_channel *c,
	int *freq_out, int *bw_out, int *cf1_out)
{
	int bw = 20;
	int cf1 = c->ic_freq;

	if (IEEE80211_IS_CHAN_VHT80(c)) {
		bw = 80;
		cf1 = (int)ieee80211_get_channel_center_freq1(c);
	} else if (IEEE80211_IS_CHAN_HT40U(c) || IEEE80211_IS_CHAN_VHT40U(c)) {
		bw = 40;
		cf1 = c->ic_freq + 10;
	} else if (IEEE80211_IS_CHAN_HT40D(c) || IEEE80211_IS_CHAN_VHT40D(c)) {
		bw = 40;
		cf1 = c->ic_freq - 10;
	}

	*freq_out = c->ic_freq;
	*bw_out = bw;
	*cf1_out = cf1;
}

static void
b43ac_set_channel(struct ieee80211com *ic)
{
	struct b43ac_softc *sc = ic->ic_softc;
	struct ieee80211_channel *c = ic->ic_curchan;
	int freq, bw, cf1;

	if (sc->sc_core == NULL || c == NULL)
		return;

	b43ac_extract_chan_params(c, &freq, &bw, &cf1);
	b43ac_core_set_channel(sc->sc_core, freq, bw, cf1);
}

static void
b43ac_scan_start(struct ieee80211com *ic)
{
	struct b43ac_softc *sc = ic->ic_softc;
	__atomic_store_n(&sc->sc_scanning, true, __ATOMIC_RELEASE);
	if (sc->sc_core != NULL)
		b43ac_core_scan_start(sc->sc_core, ic->ic_macaddr);
}

static void
b43ac_scan_end(struct ieee80211com *ic)
{
	struct b43ac_softc *sc = ic->ic_softc;
	if (sc->sc_core != NULL)
		b43ac_core_scan_end(sc->sc_core);
	__atomic_store_n(&sc->sc_scanning, false, __ATOMIC_RELEASE);
	b43ac_kick_txq(sc);
}

static void
b43ac_update_promisc(struct ieee80211com *ic)
{
	struct b43ac_softc *sc = ic->ic_softc;
	if (sc->sc_core != NULL)
		b43ac_core_set_promisc(sc->sc_core, ic->ic_promisc > 0);
}

static int
b43ac_wme_update(struct ieee80211com *ic)
{
	struct b43ac_softc *sc = ic->ic_softc;
	int ac;

	if (sc->sc_core == NULL || !sc->sc_running)
		return 0;

	for (ac = 0; ac < WME_NUM_AC; ac++) {
		const struct wmeParams *wmep =
			&ic->ic_wme.wme_chanParams.cap_wmeParams[ac];
		uint16_t cwmin = (uint16_t)((1U << wmep->wmep_logcwmin) - 1);
		uint16_t cwmax = (uint16_t)((1U << wmep->wmep_logcwmax) - 1);
		b43ac_core_conf_tx(sc->sc_core, b43ac_wme_ac_to_linux(ac),
			wmep->wmep_aifsn, cwmin, cwmax, wmep->wmep_txopLimit);
	}
	return 0;
}

static void
b43ac_updateslot(struct ieee80211com *ic)
{
	(void)ic;
}

static int
b43ac_key_alloc(struct ieee80211vap *vap, struct ieee80211_key *k,
	ieee80211_keyix *keyix, ieee80211_keyix *rxkeyix)
{
	/* Note: k->wk_keylen is not populated yet during iv_key_alloc;
	 * IEEE80211_CIPHER_AES_CCM is always 128-bit (16 bytes). */
	if (k->wk_cipher == NULL ||
	    k->wk_cipher->ic_cipher != IEEE80211_CIPHER_AES_CCM) {
		k->wk_flags |= IEEE80211_KEY_SWCRYPT;
		*keyix = *rxkeyix = 0;
		return 1;
	}

	if (ieee80211_is_key_global(vap, k))
		*keyix = *rxkeyix = ieee80211_crypto_get_key_wepidx(vap, k);
	else
		*keyix = *rxkeyix = B43AC_HW_KEY_PTK;

	return 1;
}

static int
b43ac_key_set(struct ieee80211vap *vap, const struct ieee80211_key *k)
{
	struct b43ac_softc *sc = vap->iv_ic->ic_softc;
	bool pairwise;
	uint8_t idx;
	int err;

	if ((k->wk_flags & IEEE80211_KEY_SWCRYPT) != 0 ||
	    k->wk_cipher == NULL ||
	    k->wk_cipher->ic_cipher != IEEE80211_CIPHER_AES_CCM)
		return 1;

	if (!__atomic_load_n(&sc->sc_running, __ATOMIC_ACQUIRE) ||
	    sc->sc_core == NULL) {
		struct ieee80211_key *wk = __DECONST(struct ieee80211_key *, k);
		wk->wk_flags |= IEEE80211_KEY_SWCRYPT;
		return 1;
	}

	pairwise = !ieee80211_is_key_global(vap, k);
	idx = pairwise ? 0 : (uint8_t)k->wk_keyix;

	err = b43ac_core_set_key(sc->sc_core, true, pairwise, idx,
		k->wk_key, k->wk_keylen, k->wk_macaddr);
	if (err != 0) {
		struct ieee80211_key *wk = __DECONST(struct ieee80211_key *, k);
		wk->wk_flags |= IEEE80211_KEY_SWCRYPT;
		return 1;
	}

	return 1;
}

static int
b43ac_key_delete(struct ieee80211vap *vap, const struct ieee80211_key *k)
{
	struct b43ac_softc *sc = vap->iv_ic->ic_softc;
	bool pairwise;
	uint8_t idx;

	if ((k->wk_flags & IEEE80211_KEY_SWCRYPT) != 0 ||
	    k->wk_cipher == NULL ||
	    k->wk_cipher->ic_cipher != IEEE80211_CIPHER_AES_CCM)
		return 1;

	pairwise = !ieee80211_is_key_global(vap, k);
	idx = pairwise ? 0 : (uint8_t)k->wk_keyix;

	if (sc->sc_core != NULL)
		b43ac_core_set_key(sc->sc_core, false, pairwise, idx,
			NULL, 0, k->wk_macaddr);

	return 1;
}

static int
b43ac_ampdu_enable(struct ieee80211_node *ni, struct ieee80211_tx_ampdu *tap)
{
	struct b43ac_softc *sc = ni->ni_ic->ic_softc;
	uint8_t tid = tap->txa_tid;

	if (tid < WME_NUM_TID) {
		unsigned long until = __atomic_load_n(
			&sc->sc_addba_cooldown_until[tid], __ATOMIC_ACQUIRE);
		if (b43ac_ampdu_cooldown_active((unsigned long)ticks, until))
			return 0;
	}
	return sc->sc_ampdu_enable(ni, tap);
}

static int
b43ac_addba_response(struct ieee80211_node *ni, struct ieee80211_tx_ampdu *tap,
	int status, int baparamset, int batimeout)
{
	struct b43ac_softc *sc = ni->ni_ic->ic_softc;
	int ret;

	ret = sc->sc_addba_response(ni, tap, status, baparamset, batimeout);
	if (status == IEEE80211_STATUS_SUCCESS &&
	    (tap->txa_flags & IEEE80211_AGGR_RUNNING) != 0 &&
	    sc->sc_running && sc->sc_core != NULL) {
		int err = b43ac_core_ampdu_tx(sc->sc_core, true,
			tap->txa_tid, tap->txa_start, tap->txa_wnd);
		if (err != 0)
			sc->sc_addba_stop(ni, tap);
	}
	return ret;
}

static void
b43ac_addba_stop(struct ieee80211_node *ni, struct ieee80211_tx_ampdu *tap)
{
	struct b43ac_softc *sc = ni->ni_ic->ic_softc;

	if (tap->txa_tid < WME_NUM_TID) {
		unsigned long until = (unsigned long)ticks +
			(unsigned long)(hz / 2 > 0 ? hz / 2 : 1);
		if (until == 0UL)
			until = 1UL;
		__atomic_store_n(&sc->sc_addba_cooldown_until[tap->txa_tid],
			until, __ATOMIC_RELEASE);
	}
	if (sc->sc_core != NULL)
		b43ac_core_ampdu_tx(sc->sc_core, false, tap->txa_tid, 0, 0);
	sc->sc_addba_stop(ni, tap);
}

static void
b43ac_parent(struct ieee80211com *ic)
{
	struct b43ac_softc *sc = ic->ic_softc;
	bool startall = false;
	bool stop_core = false;

	sx_xlock(&sc->sc_state_sx);
	if (ic->ic_nrunning > 0) {
		if (!sc->sc_detaching && !sc->sc_running) {
			if (b43ac_core_start(sc->sc_core, ic->ic_macaddr) == 0) {
				mtx_lock(&sc->sc_mtx);
				__atomic_store_n(&sc->sc_running, true, __ATOMIC_RELEASE);
				mtx_unlock(&sc->sc_mtx);
				b43ac_set_channel(ic);
				startall = true;
			}
		} else if (sc->sc_running) {
			b43ac_update_promisc(ic);
		}
	} else {
		mtx_lock(&sc->sc_mtx);
		if (sc->sc_running) {
			__atomic_store_n(&sc->sc_running, false, __ATOMIC_RELEASE);
			stop_core = true;
		}
		mtx_unlock(&sc->sc_mtx);
		if (stop_core) {
			__atomic_store_n(&sc->sc_scanning, false, __ATOMIC_RELEASE);
			b43ac_drain_txq_drop(sc);
			b43ac_core_stop(sc->sc_core);
		}
	}
	sx_xunlock(&sc->sc_state_sx);

	if (startall)
		ieee80211_start_all(ic);
}

static int
b43ac_newstate(struct ieee80211vap *vap, enum ieee80211_state nstate, int arg)
{
	struct b43ac_vap *bvp = B43AC_VAP(vap);
	struct ieee80211com *ic = vap->iv_ic;
	struct b43ac_softc *sc = ic->ic_softc;
	enum ieee80211_state ostate = vap->iv_state;
	struct b43ac_assoc_params ap;
	bool do_assoc = false;
	bool do_teardown = false;
	int err;

	IEEE80211_LOCK_ASSERT(ic);

	err = bvp->bv_newstate(vap, nstate, arg);
	if (err != 0)
		return err;

	if (sc->sc_core == NULL ||
	    !__atomic_load_n(&sc->sc_running, __ATOMIC_ACQUIRE))
		return 0;

	if (nstate == IEEE80211_S_RUN) {
		struct ieee80211_node *ni = vap->iv_bss;
		if (ni != NULL) {
			memset(&ap, 0, sizeof(ap));
			ap.assoc = true;
			IEEE80211_ADDR_COPY(ap.bssid, ni->ni_bssid);
			ap.aid = IEEE80211_NODE_AID(ni);
			ap.beacon_int = ni->ni_intval;
			ap.short_slot = (ic->ic_flags & IEEE80211_F_SHSLOT) != 0;
			ap.short_preamble = (ic->ic_flags & IEEE80211_F_SHPREAMBLE) != 0;
			ap.qos = (ni->ni_flags & IEEE80211_NODE_QOS) != 0;
			ap.ampdu_factor = ni->ni_htparam & IEEE80211_HTCAP_MAXRXAMPDU;
			ap.ampdu_density = (ni->ni_htparam & IEEE80211_HTCAP_MPDUDENSITY) >>
				IEEE80211_HTCAP_MPDUDENSITY_S;
			ap.is_vht = (ni->ni_flags & IEEE80211_NODE_VHT) != 0;
			ap.vht_cap_info = ni->ni_vhtcap;
			ap.vht_rx_mcs_map = ni->ni_vht_mcsinfo.rx_mcs_map;
			do_assoc = true;
		}
	} else if (b43ac_newstate_needs_teardown(ostate == IEEE80211_S_RUN,
		    nstate == IEEE80211_S_INIT || nstate == IEEE80211_S_SCAN,
		    nstate == IEEE80211_S_RUN)) {
		do_teardown = true;
	}

	if (do_assoc || do_teardown) {
		void *core = sc->sc_core;
		bool have_chan = do_assoc && (ic->ic_curchan != NULL);
		int freq = 0, bw = 20, cf1 = 0;
		unsigned int tid;

		for (tid = 0; tid < WME_NUM_TID; tid++)
			__atomic_store_n(&sc->sc_addba_cooldown_until[tid],
				0UL, __ATOMIC_RELEASE);

		if (have_chan)
			b43ac_extract_chan_params(ic->ic_curchan, &freq, &bw, &cf1);

		/* Drop IEEE80211_LOCK around blocking HW flush / wl->mutex calls
		 * so the RX/TX-completion path never deadlocks against newstate. */
		IEEE80211_UNLOCK(ic);
		if (do_assoc) {
			if (have_chan)
				b43ac_core_set_channel(core, freq, bw, cf1);
			b43ac_core_set_assoc(core, &ap);
		} else {
			b43ac_drain_txq_drop(sc);
			b43ac_core_set_assoc(core, NULL);
		}
		IEEE80211_LOCK(ic);
	}

	return 0;
}

static int
b43ac_media_change(struct ifnet *ifp)
{
	struct ieee80211vap *vap = ifp->if_softc;
	int err = ieee80211_media_change(ifp);
	/*
	 * Haiku's SIOCGIFMEDIA reports ifm_active (e.g. 11G from initial ch1)
	 * rather than ifm_current (AUTO); wpa_supplicant writes that value
	 * back via SIOCSIFMEDIA, accidentally locking iv_des_mode to 11G/11B
	 * and disabling all 5 GHz scanning. Keep AUTO mode on 11B/11G lock-in.
	 */
	if (err == 0 &&
	    (vap->iv_des_mode == IEEE80211_MODE_11B ||
	     vap->iv_des_mode == IEEE80211_MODE_11G ||
	     vap->iv_des_mode == IEEE80211_MODE_11NG))
		vap->iv_des_mode = IEEE80211_MODE_AUTO;
	return err;
}

static void
b43ac_bmiss(struct ieee80211vap *vap)
{
	struct b43ac_vap *bvp = B43AC_VAP(vap);
	struct b43ac_softc *sc = vap->iv_ic->ic_softc;
	int missed = 0;

	if (sc->sc_core != NULL &&
	    b43ac_diag_rl_allow(&sc->sc_bmiss_rl, (int)(5 * hz), 5, &missed)) {
		struct b43ac_rx_diag d;
		b43ac_core_get_rx_diag(sc->sc_core, &d);
		device_printf(sc->sc_dev,
			"bmiss (cnt=%d/%d scan=%d offch=%d freq=%u bw=%u filt=0x%x "
			"missed=%d): rx=%llu bcn_bss=%llu bcn_sib=%llu bcn_all=%llu "
			"hw_badfcs=%llu crs=0x%02x drop(ft=%llu dec=%llu amsdu=%llu "
			"und=%llu rate=%llu) bcn_age=%ums bcn_rssi=%d "
			"rx_age=%ums rx_rssi=%d | n80211: rx_bcn=%u bad_bcn=%u "
			"wrongbss=%u\n",
			vap->iv_bmiss_count + 1, vap->iv_bmiss_max,
			__atomic_load_n(&sc->sc_scanning, __ATOMIC_ACQUIRE) ? 1 : 0,
			d.offchannel ? 1 : 0,
			(unsigned int)d.cur_freq, (unsigned int)d.cur_bw,
			(unsigned int)d.filter_flags, missed,
			(unsigned long long)d.rx_total,
			(unsigned long long)d.rx_bcn_bss,
			(unsigned long long)d.rx_bcn_sib,
			(unsigned long long)d.rx_bcn_all,
			(unsigned long long)d.hw_rx_badfcs,
			(unsigned int)d.hw_crs_low,
			(unsigned long long)d.rx_drop_ftype,
			(unsigned long long)d.rx_drop_dec,
			(unsigned long long)d.rx_drop_amsdu,
			(unsigned long long)d.rx_drop_underrun,
			(unsigned long long)d.rx_drop_rate,
			(unsigned int)d.last_bcn_age_ms, (int)d.last_bcn_rssi,
			(unsigned int)d.last_rx_age_ms, (int)d.last_rx_rssi,
			(unsigned int)vap->iv_stats.is_rx_beacon,
			(unsigned int)vap->iv_stats.is_beacon_bad,
			(unsigned int)vap->iv_stats.is_rx_wrongbss);
	}

	bvp->bv_bmiss(vap);
}

static struct ieee80211vap *
b43ac_vap_create(struct ieee80211com *ic, const char name[IFNAMSIZ], int unit,
	enum ieee80211_opmode opmode, int flags,
	const uint8_t bssid[IEEE80211_ADDR_LEN],
	const uint8_t mac[IEEE80211_ADDR_LEN])
{
	struct b43ac_vap *bvp;
	struct ieee80211vap *vap;

	if (!TAILQ_EMPTY(&ic->ic_vaps))
		return NULL;

	bvp = malloc(sizeof(*bvp), M_80211_VAP, M_WAITOK | M_ZERO);
	vap = &bvp->bv_vap;
	ieee80211_vap_setup(ic, vap, name, unit, opmode,
		flags | IEEE80211_CLONE_NOBEACONS, bssid);

	bvp->bv_newstate = vap->iv_newstate;
	vap->iv_newstate = b43ac_newstate;
	bvp->bv_bmiss = vap->iv_bmiss;
	vap->iv_bmiss = b43ac_bmiss;
	vap->iv_key_alloc = b43ac_key_alloc;
	vap->iv_key_set = b43ac_key_set;
	vap->iv_key_delete = b43ac_key_delete;

	ieee80211_ratectl_init(vap);
	ieee80211_vap_attach(vap, b43ac_media_change,
		ieee80211_media_status, mac);
	vap->iv_ampdu_rxmax = IEEE80211_HTCAP_MAXRXAMPDU_64K;
	ic->ic_opmode = opmode;
	return vap;
}

static void
b43ac_vap_delete(struct ieee80211vap *vap)
{
	struct b43ac_vap *bvp = B43AC_VAP(vap);
	ieee80211_ratectl_deinit(vap);
	ieee80211_vap_detach(vap);
	free(bvp, M_80211_VAP);
}

/* =========================================================================
 * Interrupt & PCI Driver Methods
 * ========================================================================= */

int b43ac_check_disable_interrupts(device_t dev);

int
b43ac_check_disable_interrupts(device_t dev)
{
	struct b43ac_softc *sc = device_get_softc(dev);
	if (sc == NULL || sc->sc_core == NULL)
		return 0;
	return b43ac_core_hardirq(sc->sc_core);
}

static void
b43ac_intr(void *arg)
{
	struct b43ac_softc *sc = (struct b43ac_softc *)arg;
	if (sc == NULL || sc->sc_core == NULL)
		return;
	b43ac_core_threadirq(sc->sc_core);
}

static int
b43ac_pci_probe(device_t dev)
{
	uint16_t vid = pci_get_vendor(dev);
	uint16_t did = pci_get_device(dev);
	const struct b43ac_pci_dev_entry *e;

	for (e = b43ac_pci_devices; e->desc != NULL; e++) {
		if (e->vid == vid && e->did == did) {
			device_set_desc(dev, e->desc);
			return BUS_PROBE_DEFAULT;
		}
	}
	return ENXIO;
}

static int
b43ac_pci_attach(device_t dev)
{
	struct b43ac_softc *sc = device_get_softc(dev);
	struct ieee80211com *ic = &sc->sc_ic;
	struct b43ac_pci_info pinfo;
	int count;

	sc->sc_dev = dev;
	mtx_init(&sc->sc_mtx, device_get_nameunit(dev), MTX_NETWORK_LOCK, MTX_DEF);
	sx_init(&sc->sc_state_sx, "b43ac_state");
	mbufq_init(&sc->sc_txq, B43AC_TXQ_MAXLEN);
	TASK_INIT(&sc->sc_tx_task, 0, b43ac_tx_task_cb, sc);

	pci_enable_busmaster(dev);

	/* Map BAR0 MMIO */
	sc->sc_mem_rid = PCIR_BAR(0);
	sc->sc_mem_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
		&sc->sc_mem_rid, RF_ACTIVE);
	if (sc->sc_mem_res == NULL) {
		device_printf(dev, "cannot allocate BAR0 MMIO\n");
		goto fail_mtx;
	}

	/* Allocate MSI if supported, otherwise legacy INTx */
	count = pci_msi_count(dev);
	if (count >= 1) {
		count = 1;
		if (pci_alloc_msi(dev, &count) == 0) {
			sc->sc_msi = true;
			sc->sc_irq_rid = 1;
		}
	}
	if (!sc->sc_msi)
		sc->sc_irq_rid = 0;

	sc->sc_irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ,
		&sc->sc_irq_rid, RF_ACTIVE | (sc->sc_msi ? 0 : RF_SHAREABLE));
	if (sc->sc_irq_res == NULL) {
		device_printf(dev, "cannot allocate IRQ\n");
		goto fail_mem;
	}

	if (bus_setup_intr(dev, sc->sc_irq_res, INTR_TYPE_NET | INTR_MPSAFE,
		NULL, b43ac_intr, sc, &sc->sc_irq_handle) != 0) {
		device_printf(dev, "cannot setup interrupt handler\n");
		goto fail_irq;
	}

	/* Initialize bcma-next + b43-next core and attach PCI card */
	memset(&pinfo, 0, sizeof(pinfo));
	pinfo.fbsd_dev = sc;
	pinfo.vendor = pci_get_vendor(dev);
	pinfo.device = pci_get_device(dev);
	pinfo.subvendor = pci_get_subvendor(dev);
	pinfo.subdevice = pci_get_subdevice(dev);
	pinfo.revision = pci_get_revid(dev);
	pinfo.bus = pci_get_bus(dev);
	pinfo.slot = pci_get_slot(dev);
	pinfo.func = pci_get_function(dev);
	pinfo.mmio_base = (void *)(uintptr_t)rman_get_bushandle(sc->sc_mem_res);
	pinfo.mmio_size = (size_t)rman_get_size(sc->sc_mem_res);
	pinfo.irq = sc->sc_irq_rid;
	pinfo.pci_read_config = b43ac_cb_pci_read_config;
	pinfo.pci_write_config = b43ac_cb_pci_write_config;
	pinfo.load_firmware = b43ac_cb_load_firmware;
	pinfo.release_firmware = b43ac_cb_release_firmware;
	pinfo.on_hw_registered = b43ac_cb_hw_registered;
	pinfo.on_rx_frame = b43ac_cb_rx_frame;
	pinfo.on_tx_done = b43ac_cb_tx_done;
	pinfo.on_stop_queues = b43ac_cb_stop_queues;
	pinfo.on_wake_queues = b43ac_cb_wake_queues;

	sc->sc_core = b43ac_core_attach_pci(&pinfo);
	if (sc->sc_core == NULL) {
		device_printf(dev, "b43ac core attach failed\n");
		goto fail_intr;
	}
	if (!sc->sc_caps_ready) {
		device_printf(dev, "b43ac core capabilities unavailable\n");
		goto fail_core;
	}

	/* Attach to FreeBSD net80211 stack */
	ic->ic_softc = sc;
	ic->ic_name = device_get_nameunit(dev);
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_phytype = IEEE80211_T_OFDM;
	IEEE80211_ADDR_COPY(ic->ic_macaddr, sc->sc_caps.perm_addr);

	ic->ic_caps =
		IEEE80211_C_STA |
		IEEE80211_C_SHSLOT |
		IEEE80211_C_SHPREAMBLE |
		IEEE80211_C_WPA |
		IEEE80211_C_WME;

	/* Hardware WPA2-CCMP offload (WEP/TKIP stay in software) */
	ic->ic_cryptocaps = IEEE80211_CRYPTO_AES_CCM;

	/* 802.11n HT20/HT40 + hardware TX/RX A-MPDU aggregation */
	ic->ic_htcaps =
		IEEE80211_HTC_HT |
		IEEE80211_HTC_AMPDU |
		IEEE80211_HTC_TXLDPC |
		IEEE80211_HTCAP_LDPC |
		IEEE80211_HTCAP_CHWIDTH40 |
		IEEE80211_HTCAP_SHORTGI20 |
		IEEE80211_HTCAP_SHORTGI40 |
		IEEE80211_HTCAP_MAXAMSDU_3839 |
		IEEE80211_HTCAP_SMPS_OFF;
	ic->ic_txstream = (sc->sc_caps.tx_streams >= 1 && sc->sc_caps.tx_streams <= 3)
		? sc->sc_caps.tx_streams : 1;
	ic->ic_rxstream = (sc->sc_caps.rx_streams >= 1 && sc->sc_caps.rx_streams <= 3)
		? sc->sc_caps.rx_streams : 1;

	/* 802.11ac VHT20/40/80 (MCS 0-9 on wired chains, SGI80, RX LDPC, 1 MiB A-MPDU) */
	if (sc->sc_caps.has_vht) {
		ic->ic_flags_ext |= IEEE80211_FEXT_VHT;
		ic->ic_vht_cap.vht_cap_info =
			IEEE80211_VHTCAP_MAX_MPDU_LENGTH_3895 |
			IEEE80211_VHTCAP_RXLDPC |
			IEEE80211_VHTCAP_SHORT_GI_80 |
			IEEE80211_VHTCAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK;
		ic->ic_vht_cap.supp_mcs.rx_mcs_map = b43ac_vht_mcs_map(ic->ic_rxstream);
		ic->ic_vht_cap.supp_mcs.rx_highest = 0;
		ic->ic_vht_cap.supp_mcs.tx_mcs_map = b43ac_vht_mcs_map(ic->ic_txstream);
		ic->ic_vht_cap.supp_mcs.tx_highest = 0;
	}

	b43ac_getradiocaps(ic, IEEE80211_CHAN_MAX, &ic->ic_nchans, ic->ic_channels);
	if (ic->ic_nchans == 0) {
		device_printf(dev, "no usable radio channels reported\n");
		goto fail_core;
	}

	ieee80211_ifattach(ic);

	ic->ic_vap_create = b43ac_vap_create;
	ic->ic_vap_delete = b43ac_vap_delete;
	ic->ic_raw_xmit = b43ac_raw_xmit;
	ic->ic_transmit = b43ac_transmit;
	ic->ic_parent = b43ac_parent;
	ic->ic_scan_start = b43ac_scan_start;
	ic->ic_scan_end = b43ac_scan_end;
	ic->ic_getradiocaps = b43ac_getradiocaps;
	ic->ic_set_channel = b43ac_set_channel;
	ic->ic_update_promisc = b43ac_update_promisc;
	ic->ic_updateslot = b43ac_updateslot;
	ic->ic_wme.wme_update = b43ac_wme_update;
	sc->sc_ampdu_enable = ic->ic_ampdu_enable;
	sc->sc_addba_response = ic->ic_addba_response;
	sc->sc_addba_stop = ic->ic_addba_stop;
	ic->ic_ampdu_enable = b43ac_ampdu_enable;
	ic->ic_addba_response = b43ac_addba_response;
	ic->ic_addba_stop = b43ac_addba_stop;

	device_printf(dev, "attached BCM4360/AC (%u channels, MAC %02x:%02x:%02x:%02x:%02x:%02x)\n",
		(unsigned int)ic->ic_nchans,
		ic->ic_macaddr[0], ic->ic_macaddr[1], ic->ic_macaddr[2],
		ic->ic_macaddr[3], ic->ic_macaddr[4], ic->ic_macaddr[5]);

	return 0;

fail_core:
	bus_teardown_intr(dev, sc->sc_irq_res, sc->sc_irq_handle);
	sc->sc_irq_handle = NULL;
	b43ac_core_detach_pci(sc->sc_core);
	sc->sc_core = NULL;
	goto fail_irq;
fail_intr:
	bus_teardown_intr(dev, sc->sc_irq_res, sc->sc_irq_handle);
	sc->sc_irq_handle = NULL;
fail_irq:
	bus_release_resource(dev, SYS_RES_IRQ, sc->sc_irq_rid, sc->sc_irq_res);
	if (sc->sc_msi)
		pci_release_msi(dev);
fail_mem:
	bus_release_resource(dev, SYS_RES_MEMORY, sc->sc_mem_rid, sc->sc_mem_res);
fail_mtx:
	b43ac_drain_txq_drop(sc);
	sx_destroy(&sc->sc_state_sx);
	mtx_destroy(&sc->sc_mtx);
	return ENXIO;
}

static int
b43ac_pci_detach(device_t dev)
{
	struct b43ac_softc *sc = device_get_softc(dev);
	struct ieee80211com *ic = &sc->sc_ic;
	bool stop_core = false;

	sx_xlock(&sc->sc_state_sx);
	mtx_lock(&sc->sc_mtx);
	sc->sc_detaching = true;
	if (sc->sc_running) {
		__atomic_store_n(&sc->sc_running, false, __ATOMIC_RELEASE);
		stop_core = true;
	}
	mtx_unlock(&sc->sc_mtx);
	if (stop_core)
		b43ac_core_stop(sc->sc_core);
	sx_xunlock(&sc->sc_state_sx);

	b43ac_drain_txq_drop(sc);
	taskqueue_drain(taskqueue_thread, &sc->sc_tx_task);

	ieee80211_ifdetach(ic);

	if (sc->sc_irq_handle != NULL) {
		bus_teardown_intr(dev, sc->sc_irq_res, sc->sc_irq_handle);
		sc->sc_irq_handle = NULL;
	}

	if (sc->sc_core != NULL) {
		b43ac_core_detach_pci(sc->sc_core);
		sc->sc_core = NULL;
	}

	bus_release_resource(dev, SYS_RES_IRQ, sc->sc_irq_rid, sc->sc_irq_res);
	if (sc->sc_msi)
		pci_release_msi(dev);
	bus_release_resource(dev, SYS_RES_MEMORY, sc->sc_mem_rid, sc->sc_mem_res);
	sx_destroy(&sc->sc_state_sx);
	mtx_destroy(&sc->sc_mtx);

	return 0;
}

static int
b43ac_pci_shutdown(device_t dev)
{
	struct b43ac_softc *sc = device_get_softc(dev);
	bool stop_core = false;

	sx_xlock(&sc->sc_state_sx);
	mtx_lock(&sc->sc_mtx);
	sc->sc_detaching = true;
	if (sc->sc_running) {
		__atomic_store_n(&sc->sc_running, false, __ATOMIC_RELEASE);
		stop_core = true;
	}
	mtx_unlock(&sc->sc_mtx);
	if (stop_core)
		b43ac_core_stop(sc->sc_core);
	sx_xunlock(&sc->sc_state_sx);
	b43ac_drain_txq_drop(sc);
	return 0;
}

static device_method_t b43ac_pci_methods[] = {
	DEVMETHOD(device_probe,    b43ac_pci_probe),
	DEVMETHOD(device_attach,   b43ac_pci_attach),
	DEVMETHOD(device_detach,   b43ac_pci_detach),
	DEVMETHOD(device_shutdown, b43ac_pci_shutdown),
	DEVMETHOD_END
};

static driver_t b43ac_driver = {
	"b43ac",
	b43ac_pci_methods,
	sizeof(struct b43ac_softc)
};

DRIVER_MODULE(b43ac, pci, b43ac_driver, 0, 0);
