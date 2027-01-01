/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * Bridge ABI between the FreeBSD/Haiku WLAN front-end (if_b43ac.c, glue.c)
 * and the isolated Linux-compat b43-next/bcma-next core (b43ac_core.a).
 *
 * Uses only standard C types to prevent any header conflicts.
 */
#ifndef B43AC_BRIDGE_H_
#define B43AC_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define B43AC_MAX_CHANS 64

#define B43AC_RX_FLAG_DECRYPTED (1U << 0)

#define B43AC_HW_KEY_NONE (-1)
#define B43AC_HW_KEY_PTK  4

#define B43AC_CHAN_FLAG_NO_IR (1U << 0)
#define B43AC_CHAN_FLAG_RADAR (1U << 1)

struct b43ac_channel_info {
	uint16_t freq_mhz;
	uint8_t  hw_value;
	uint8_t  band; /* 0 = 2GHz, 1 = 5GHz */
	uint8_t  max_power;
	uint8_t  flags;
};

struct b43ac_hw_caps {
	uint8_t  perm_addr[6];
	uint8_t  tx_streams;
	uint8_t  rx_streams;
	bool     has_2ghz;
	bool     has_5ghz;
	bool     has_ht;
	bool     has_vht;
	uint32_t n_channels;
	struct b43ac_channel_info channels[B43AC_MAX_CHANS];
};

struct b43ac_pci_info {
	void     *fbsd_dev;
	uint16_t  vendor;
	uint16_t  device;
	uint16_t  subvendor;
	uint16_t  subdevice;
	uint8_t   revision;
	uint8_t   bus;
	uint8_t   slot;
	uint8_t   func;
	void     *mmio_base;
	size_t    mmio_size;
	int       irq;

	/* Callbacks into Haiku/FreeBSD host layer */
	uint32_t (*pci_read_config)(void *fbsd_dev, int reg, int width);
	void     (*pci_write_config)(void *fbsd_dev, int reg, int width, uint32_t val);

	int      (*load_firmware)(const char *name, const uint8_t **data,
			size_t *size, void **fw_handle);
	void     (*release_firmware)(void *fw_handle);

	void     (*on_hw_registered)(void *fbsd_dev, const struct b43ac_hw_caps *caps);
	void     (*on_rx_frame)(void *fbsd_dev, const uint8_t *data, size_t len,
			int rssi_dbm, int noise_dbm, int freq_mhz, uint32_t flags);
	void     (*on_tx_done)(void *fbsd_dev, void *tx_cookie, bool acked,
			uint8_t retries);
	void     (*on_stop_queues)(void *fbsd_dev);
	void     (*on_wake_queues)(void *fbsd_dev);
};

/* Global module init/exit (bcma-next + b43-next driver registration) */
int  b43ac_core_module_init(void);
void b43ac_core_module_exit(void);

/* PCI device lifecycle */
void *b43ac_core_attach_pci(const struct b43ac_pci_info *info);
void  b43ac_core_detach_pci(void *handle);

/* Interrupt dispatch (hardirq from HAIKU_CHECK_DISABLE_INTERRUPTS, threadirq from intr thread) */
int  b43ac_core_hardirq(void *handle);
void b43ac_core_threadirq(void *handle);

/* Radio / MAC control */
int  b43ac_core_start(void *handle, const uint8_t mac[6]);
void b43ac_core_stop(void *handle);
int  b43ac_core_set_channel(void *handle, int freq_mhz, int bw_mhz, int center_freq1_mhz);
void b43ac_core_scan_start(void *handle, const uint8_t mac[6]);
void b43ac_core_scan_end(void *handle);
struct b43ac_assoc_params {
	bool     assoc;
	uint8_t  bssid[6];
	uint16_t aid;
	uint16_t beacon_int;
	bool     short_slot;
	bool     short_preamble;
	bool     qos;
	uint8_t  ampdu_factor;
	uint8_t  ampdu_density;
	bool     is_vht;
	uint32_t vht_cap_info;
	uint16_t vht_rx_mcs_map;
};

void b43ac_core_set_assoc(void *handle, const struct b43ac_assoc_params *assoc);
void b43ac_core_set_promisc(void *handle, bool promisc);
void b43ac_core_conf_tx(void *handle, uint16_t ac, uint8_t aifs,
		uint16_t cw_min, uint16_t cw_max, uint16_t txop);
int  b43ac_core_set_key(void *handle, bool set, bool pairwise, uint8_t key_idx,
		const uint8_t *key, size_t key_len, const uint8_t mac[6]);
int  b43ac_core_ampdu_tx(void *handle, bool start, uint8_t tid,
		uint16_t ssn, uint16_t buf_size);

struct b43ac_tx_params {
	uint8_t ac_queue;
	uint8_t rate_idx;   /* legacy rate index, HT MCS (0..23), or VHT MCS (0..9) */
	uint8_t nss;        /* VHT spatial streams (1..3) */
	uint8_t bw_mhz;     /* 20, 40, or 80 */
	int8_t  hw_key_idx; /* B43AC_HW_KEY_NONE, 0..3 (GTK), or B43AC_HW_KEY_PTK (4) */
	bool    is_5ghz;
	bool    is_ht;
	bool    is_vht;
	bool    short_gi;
	bool    use_ldpc;
	bool    short_preamble;
	bool    no_ack;
	bool    is_mgmt;
	bool    is_ampdu;
};

/* Pure VHT/band math helpers shared across bridge layers and host unit tests */
static inline uint16_t b43ac_vht_mcs_map(uint8_t nstreams)
{
	uint16_t map = 0;
	uint8_t s;
	if (nstreams > 8)
		nstreams = 8;
	for (s = 0; s < 8; s++) {
		/* IEEE 802.11ac: 2 = MCS 0-9 supported, 3 = not supported */
		uint16_t code = (s < nstreams) ? 2U : 3U;
		map |= (uint16_t)(code << (2U * s));
	}
	return map;
}

static inline uint8_t b43ac_vht_streams_from_map(uint16_t mcs_map)
{
	uint8_t nss = 0;
	uint8_t s;
	for (s = 0; s < 8; s++) {
		if (((mcs_map >> (2U * s)) & 3U) != 3U)
			nss = (uint8_t)(s + 1U);
	}
	return nss;
}

static inline uint32_t b43ac_calc_mcs_bitrate_100kbps(bool is_vht,
		uint8_t mcs_in, uint8_t nss_in, uint8_t bw_mhz, bool short_gi)
{
	/* IEEE 802.11n/ac 1-stream LGI (800 ns) bitrates in 100 kbps units */
	static const uint16_t vht_20[10] = {
		65, 130, 195, 260, 390, 520, 585, 650, 780, 867
	};
	static const uint16_t vht_40[10] = {
		135, 270, 405, 540, 810, 1080, 1215, 1350, 1620, 1800
	};
	static const uint16_t vht_80[10] = {
		293, 585, 878, 1170, 1755, 2340, 2633, 2925, 3510, 3900
	};
	uint8_t mcs;
	uint8_t nss;
	uint32_t base;

	if (is_vht) {
		mcs = (mcs_in <= 9U) ? mcs_in : 9U;
		nss = (nss_in >= 1U) ? ((nss_in <= 8U) ? nss_in : 8U) : 1U;
	} else {
		uint8_t ht_mcs = (mcs_in <= 31U) ? mcs_in : 31U;
		mcs = (uint8_t)(ht_mcs & 7U);
		nss = (uint8_t)((ht_mcs / 8U) + 1U);
	}

	if (bw_mhz == 80U)
		base = vht_80[mcs];
	else if (bw_mhz == 40U)
		base = vht_40[mcs];
	else
		base = vht_20[mcs];

	base *= nss;
	if (short_gi)
		base = (base * 10U + 4U) / 9U;
	return base;
}

static inline int b43ac_band_noise_dbm(int freq_mhz)
{
	return (freq_mhz >= 5000) ? -95 : -87;
}

static inline int b43ac_rssi_to_net80211(int rssi_dbm, int noise_dbm)
{
	/*
	 * FreeBSD net80211 stores RSSI in 0.5 dB steps above the noise floor in
	 * signed int8_t fields (se_rssi / isr_rssi, valid range [-127..127]).
	 * Clamp to [0, 127] so strong close-range 5 GHz signals (> -31 dBm
	 * over -95 dBm noise) never overflow int8_t to negative values.
	 */
	int rssi_rel = (rssi_dbm - noise_dbm) * 2;
	if (rssi_rel < 0)
		return 0;
	if (rssi_rel > 127)
		return 127;
	return rssi_rel;
}

#define B43AC_VHT_MAX_FALLBACKS 4

struct b43ac_vht_rate_step {
	uint8_t mcs;
	uint8_t nss;
	uint8_t bw_mhz;
	bool    short_gi;
	uint8_t count;
};

static inline uint8_t b43ac_vht_sanitize_mcs(uint8_t mcs, uint8_t nss, uint8_t bw_mhz)
{
	if (mcs > 9U)
		mcs = 9U;
	/* IEEE 802.11ac forbidden combinations for 1..3 spatial streams */
	if (bw_mhz == 20U && nss <= 2U && mcs == 9U)
		mcs = 8U;
	else if (bw_mhz == 80U && nss == 3U && mcs == 6U)
		mcs = 5U;
	return mcs;
}

static inline size_t b43ac_build_vht_fallback_chain(uint8_t mcs_in, uint8_t nss_in,
		uint8_t bw_mhz, bool short_gi,
		struct b43ac_vht_rate_step out[B43AC_VHT_MAX_FALLBACKS])
{
	uint8_t bw = (bw_mhz == 80U || bw_mhz == 40U) ? bw_mhz : 20U;
	uint8_t nss = (nss_in >= 1U && nss_in <= 3U) ? nss_in : 1U;
	uint8_t mcs = b43ac_vht_sanitize_mcs(mcs_in, nss, bw);
	size_t n = 0;

	/* Primary rate */
	out[n].mcs = mcs;
	out[n].nss = nss;
	out[n].bw_mhz = bw;
	out[n].short_gi = short_gi;
	out[n].count = 4U;
	n++;

	/* Step 1: moderate drop at same BW (LGI) */
	if (mcs >= 2U) {
		uint8_t m1 = b43ac_vht_sanitize_mcs((uint8_t)(mcs - 2U), nss, bw);
		out[n].mcs = m1;
		out[n].nss = nss;
		out[n].bw_mhz = bw;
		out[n].short_gi = false;
		out[n].count = 4U;
		n++;
	} else if (nss > 1U) {
		uint8_t m1 = b43ac_vht_sanitize_mcs(mcs, (uint8_t)(nss - 1U), bw);
		out[n].mcs = m1;
		out[n].nss = (uint8_t)(nss - 1U);
		out[n].bw_mhz = bw;
		out[n].short_gi = false;
		out[n].count = 4U;
		n++;
	}

	/* Step 2: drop to 1 stream / lower MCS before emergency 20 MHz MCS 0 */
	{
		uint8_t prev_m = out[n - 1U].mcs;
		uint8_t prev_s = out[n - 1U].nss;
		uint8_t m2 = (prev_m >= 3U) ? (uint8_t)(prev_m - 3U) : 0U;
		uint8_t s2 = 1U;
		uint8_t bw2 = (prev_s > 1U) ? bw : ((bw == 80U) ? 40U : 20U);
		m2 = b43ac_vht_sanitize_mcs(m2, s2, bw2);
		if ((m2 != prev_m || s2 != prev_s || bw2 != out[n - 1U].bw_mhz) &&
		    !(m2 == 0U && s2 == 1U && bw2 == 20U)) {
			out[n].mcs = m2;
			out[n].nss = s2;
			out[n].bw_mhz = bw2;
			out[n].short_gi = false;
			out[n].count = 4U;
			n++;
		}
	}

	/* Step 3 (safety net): VHT20 NSS 1 MCS 0 LGI (always valid in VHT-only chain) */
	if (n < B43AC_VHT_MAX_FALLBACKS &&
	    !(out[n - 1U].mcs == 0U && out[n - 1U].nss == 1U &&
	      out[n - 1U].bw_mhz == 20U)) {
		out[n].mcs = 0U;
		out[n].nss = 1U;
		out[n].bw_mhz = 20U;
		out[n].short_gi = false;
		out[n].count = 4U;
		n++;
	}

	return n;
}

static inline int b43ac_ratelimit_check(unsigned long now, int interval, int burst,
		unsigned long *begin, int *printed, int *missed)
{
	if (!begin || !printed || !missed || interval <= 0)
		return 1;
	if (burst <= 0)
		return 0;

	/* Wrap-safe unsigned time_after(now, *begin + interval) */
	if (*begin == 0UL || (long)((*begin + (unsigned long)interval) - now) < 0) {
		*begin = now ? now : 1UL;
		*printed = 0;
		*missed = 0;
	}
	if (*printed < burst) {
		(*printed)++;
		return 1;
	}
	(*missed)++;
	return 0;
}

static inline bool b43ac_tx_status_succeeded(uint32_t tx_info_flags,
		uint32_t stat_ack_flag, uint32_t ctl_no_ack_flag)
{
	/*
	 * Broadcast, multicast, and probe frames carry IEEE80211_TX_CTL_NO_ACK
	 * and never receive an 802.11 ACK (so IEEE80211_TX_STAT_ACK stays clear).
	 * Treat completed NO_ACK frames as successful transmissions rather than
	 * counting every probe/ARP/DHCP/multicast frame as an OERROR.
	 */
	return (tx_info_flags & (stat_ack_flag | ctl_no_ack_flag)) != 0U;
}

static inline bool b43ac_should_defer_tx(bool is_scanning, bool is_raw,
		bool is_data_frame)
{
	/*
	 * While off-channel scanning, allow raw/management frames (probe requests
	 * and PS-null frames sent via ic_raw_xmit), but reject normal data frames
	 * before sequence-number assignment so 5 GHz VHT/HT data never leaks onto
	 * 2.4 GHz scan channels or creates Block-Ack sequence-space holes.
	 */
	return is_scanning && !is_raw && is_data_frame;
}

static inline bool b43ac_should_queue_tx_fifo(bool allow_queue, bool is_raw,
		bool is_eapol, bool queue_non_empty)
{
	/*
	 * Enqueue non-raw normal frames behind pending sc_txq entries so data
	 * frames cannot overtake earlier queued packets and reorder CCMP PNs or
	 * TX sequence numbers. Exempt EAPOL handshake frames so pairwise rekeys
	 * never stall behind queued data or off-channel scans.
	 */
	return allow_queue && !is_raw && !is_eapol && queue_non_empty;
}

static inline bool b43ac_should_update_oper_chandef(bool offchannel)
{
	/* Never clobber the BSS operating chandef while tuned off-channel. */
	return !offchannel;
}

static inline bool b43ac_scan_needs_bss_restore(bool associated,
		bool offchannel_ending)
{
	/*
	 * After an off-channel scan while associated (which may have switched
	 * bands and re-initialized PHY/slot/basic-rate state), restore BSS
	 * parameters once tuned back to the operating channel.
	 */
	return associated && offchannel_ending;
}

static inline bool b43ac_core_tx_allowed(bool started, bool chan_switching,
		bool offchannel, bool is_mgmt)
{
	/*
	 * Reject all TX while stopped or mid channel/bandwidth switch (so no
	 * frame can slip into DMA while flushing and retuning the PHY), and
	 * reject non-management data frames while off-channel scanning.
	 */
	if (!started || chan_switching)
		return false;
	if (offchannel && !is_mgmt)
		return false;
	return true;
}

static inline bool b43ac_chandef_changed(int old_freq, int old_bw, int old_cf1,
		int new_freq, int new_bw, int new_cf1)
{
	return old_freq != new_freq || old_bw != new_bw || old_cf1 != new_cf1;
}

static inline uint8_t b43ac_clamp_tx_bw_mhz(uint8_t requested_bw_mhz,
		uint8_t chan_bw_mhz)
{
	uint8_t req = (requested_bw_mhz == 80U || requested_bw_mhz == 40U)
		? requested_bw_mhz : 20U;
	uint8_t chan = (chan_bw_mhz == 80U || chan_bw_mhz == 40U)
		? chan_bw_mhz : 20U;
	return (req <= chan) ? req : chan;
}

static inline bool b43ac_tx_hw_key_allowed(int8_t hw_key_idx, bool ptk_valid,
		uint8_t gtk_valid_mask)
{
	/*
	 * Frames that net80211 marked for hardware CCMP offload (hw_key_idx >= 0)
	 * must never be transmitted without a valid hardware key slot (e.g. during
	 * a rekey or after key teardown), or they would leave unencrypted.
	 */
	if (hw_key_idx < 0)
		return true;
	if (hw_key_idx == B43AC_HW_KEY_PTK)
		return ptk_valid;
	if (hw_key_idx < 4)
		return (gtk_valid_mask & (uint8_t)(1U << (unsigned int)hw_key_idx)) != 0U;
	return false;
}

static inline bool b43ac_newstate_needs_teardown(bool from_run,
		bool to_init_or_scan, bool to_run)
{
	/*
	 * Tear down hardware STA/key state on INIT/SCAN and whenever leaving RUN
	 * for AUTH/ASSOC (roaming), so the new AP gets a fresh ap_sta and PTK.
	 */
	return to_init_or_scan || (from_run && !to_run);
}

static inline bool b43ac_rx_drop_undecrypted(bool is_protected_data,
		bool hw_decrypted, bool key_defined, bool sw_decrypt)
{
	/*
	 * Drop protected data frames not marked decrypted by hardware unless
	 * net80211 explicitly owns software decryption for the matching key.
	 */
	if (!is_protected_data || hw_decrypted)
		return false;
	return !key_defined || !sw_decrypt;
}

static inline uint32_t b43ac_chan_default_reg_flags(uint8_t ieee_chan)
{
	if (ieee_chan == 12U || ieee_chan == 13U)
		return B43AC_CHAN_FLAG_NO_IR;
	if (ieee_chan >= 52U && ieee_chan <= 144U)
		return B43AC_CHAN_FLAG_NO_IR | B43AC_CHAN_FLAG_RADAR;
	return 0U;
}

static inline bool b43ac_frame_is_beacon(const uint8_t *frame, size_t len)
{
	if (!frame || len < 24U)
		return false;
	/* FC0: type MGMT (0x00) and subtype BEACON (0x80) */
	return (frame[0] & 0xfcU) == 0x80U;
}

static inline bool b43ac_frame_bssid_eq(const uint8_t *frame, size_t len,
		const uint8_t bssid[6])
{
	if (!frame || !bssid || len < 22U)
		return false;
	return frame[16] == bssid[0] && frame[17] == bssid[1]
		&& frame[18] == bssid[2] && frame[19] == bssid[3]
		&& frame[20] == bssid[4] && frame[21] == bssid[5];
}

static inline bool b43ac_frame_is_sibling_bssid(const uint8_t *frame, size_t len,
		const uint8_t bssid[6])
{
	if (!frame || !bssid || len < 22U)
		return false;
	if (b43ac_frame_bssid_eq(frame, len, bssid))
		return false;
	return frame[19] == bssid[3] && frame[20] == bssid[4]
		&& frame[21] == bssid[5];
}

static inline uint16_t b43ac_u16_counter_delta(uint16_t cur, uint16_t prev)
{
	return (uint16_t)(cur - prev);
}

static inline uint32_t b43ac_rx_age_ms(int64_t now_us, int64_t last_us)
{
	if (last_us <= 0 || now_us < last_us)
		return UINT32_MAX;
	uint64_t delta_ms = (uint64_t)(now_us - last_us) / 1000ULL;
	return (delta_ms > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)delta_ms;
}

struct b43ac_rx_diag {
	uint64_t rx_total;
	uint64_t rx_bcn_all;
	uint64_t rx_bcn_bss;
	uint64_t rx_bcn_sib;
	uint64_t rx_bcn_fcs_drop;
	uint64_t rx_bcn_plcp_drop;
	uint64_t rx_other_err_drop;
	uint64_t hw_rx_badfcs;
	uint64_t rx_drop_ftype;
	uint64_t rx_drop_dec;
	uint64_t rx_drop_amsdu;
	uint64_t rx_drop_underrun;
	uint64_t rx_drop_rate;
	int32_t  last_bcn_rssi;
	int32_t  last_rx_rssi;
	uint32_t last_bcn_age_ms;
	uint32_t last_rx_age_ms;
	uint32_t filter_flags;
	uint16_t cur_freq;
	uint16_t cur_bw;
	uint8_t  hw_crs_low;
	bool     offchannel;
};

void b43ac_core_get_rx_diag(void *handle, struct b43ac_rx_diag *out);

/* Frame transmission */
#define B43AC_ERR_NOBUFS (-105)
/* Keep in-flight HW frames within the 64-frame 802.11 Block Ack window;
 * absorb burst traffic in sc_txq before sequence-number assignment. */
#define B43AC_MAX_TX_INFLIGHT 64
#define B43AC_TXQ_MAXLEN      512

static inline bool b43ac_ampdu_cooldown_active(unsigned long now,
		unsigned long until)
{
	if (until == 0UL)
		return false;
	return (long)(until - now) > 0;
}

bool b43ac_core_tx_paused(void *handle);
bool b43ac_core_tx_busy(void *handle);
int  b43ac_core_tx(void *handle, const uint8_t *frame, size_t len,
		const struct b43ac_tx_params *txp, void *tx_cookie);

#ifdef __cplusplus
}
#endif

#endif /* B43AC_BRIDGE_H_ */
