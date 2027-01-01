/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * Linux mac80211 compatibility runtime & b43ac_bridge.h implementation.
 */

#include "b43ac_internal.h"
#include "haiku_os_shim.h"

#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/etherdevice.h>
#include <linux/workqueue.h>
#include <net/mac80211.h>

extern int __b43ac_init_b43_init(void);
extern void __b43ac_exit_b43_exit(void);
extern void b43ac_set_active_pci_ctx(struct b43ac_pci_ctx *ctx);

static bool g_module_inited = false;

/* =========================================================================
 * mac80211 Hardware Lifecycle
 * ========================================================================= */

struct ieee80211_hw *ieee80211_alloc_hw(size_t priv_data_len, const struct ieee80211_ops *ops)
{
	struct ieee80211_hw *hw = kzalloc(sizeof(*hw) + priv_data_len + 16, GFP_KERNEL);
	if (!hw)
		return NULL;
	hw->wiphy = kzalloc(sizeof(*hw->wiphy), GFP_KERNEL);
	if (!hw->wiphy) {
		kfree(hw);
		return NULL;
	}
	hw->wiphy->priv = hw;
	hw->priv = (void *)ALIGN((unsigned long)(hw + 1), 8);
	hw->ops = ops;
	hw->queues = 4;
	hw->max_rates = 4;
	hw->conf.long_frame_max_tx_count = 4;
	hw->conf.short_frame_max_tx_count = 7;
	hw->conf.power_level = 20;
	hw->conf.listen_interval = 1;
	return hw;
}

int ieee80211_register_hw(struct ieee80211_hw *hw)
{
	struct b43ac_pci_ctx *ctx = b43ac_find_pci_ctx_by_dev(hw->wiphy->dev);
	if (!ctx)
		return -ENODEV;

	ctx->hw = hw;
	hw->haiku_hw_ctx = ctx;

	/* Pick an initial default channel in hw->conf.chandef */
	struct ieee80211_supported_band *sband = hw->wiphy->bands[NL80211_BAND_2GHZ];
	if (!sband || sband->n_channels == 0)
		sband = hw->wiphy->bands[NL80211_BAND_5GHZ];
	if (sband && sband->n_channels > 0) {
		hw->conf.chandef.chan = &sband->channels[0];
		hw->conf.chandef.width = NL80211_CHAN_WIDTH_20_NOHT;
		hw->conf.chandef.center_freq1 = sband->channels[0].center_freq;
		hw->conf.chandef.center_freq2 = 0;
	}

	/* Populate capabilities for Haiku FreeBSD net80211 layer */
	struct b43ac_hw_caps caps;
	memset(&caps, 0, sizeof(caps));
	ether_addr_copy(caps.perm_addr, hw->wiphy->perm_addr);

	int b;
	for (b = 0; b < 2; b++) {
		struct ieee80211_supported_band *sb = hw->wiphy->bands[b];
		if (!sb || !sb->channels || sb->n_channels <= 0)
			continue;
		if (b == NL80211_BAND_2GHZ)
			caps.has_2ghz = true;
		else
			caps.has_5ghz = true;
		if (sb->ht_cap.ht_supported) {
			uint8_t ht_rx = 0;
			int s;
			caps.has_ht = true;
			for (s = 0; s < 4; s++) {
				if (sb->ht_cap.mcs.rx_mask[s] != 0)
					ht_rx = (uint8_t)(s + 1);
			}
			if (ht_rx > caps.rx_streams)
				caps.rx_streams = ht_rx;
			if (caps.tx_streams == 0)
				caps.tx_streams = ht_rx;
		}
		if (sb->vht_cap.vht_supported) {
			uint8_t vht_rx = b43ac_vht_streams_from_map(
				le16_to_cpu(sb->vht_cap.vht_mcs.rx_mcs_map));
			uint8_t vht_tx = b43ac_vht_streams_from_map(
				le16_to_cpu(sb->vht_cap.vht_mcs.tx_mcs_map));
			caps.has_vht = true;
			if (vht_rx > caps.rx_streams)
				caps.rx_streams = vht_rx;
			if (vht_tx > caps.tx_streams)
				caps.tx_streams = vht_tx;
		}

		int i;
		for (i = 0; i < sb->n_channels && caps.n_channels < B43AC_MAX_CHANS; i++) {
			struct ieee80211_channel *ch = &sb->channels[i];
			if (ch->flags & IEEE80211_CHAN_DISABLED)
				continue;
			/* Skip 4.9GHz public safety channels on 5GHz table */
			if (b == NL80211_BAND_5GHZ && ch->center_freq < 5150)
				continue;
			struct b43ac_channel_info *dst = &caps.channels[caps.n_channels++];
			dst->freq_mhz = (uint16_t)ch->center_freq;
			dst->hw_value = (uint8_t)ch->hw_value;
			dst->band = (uint8_t)b;
			dst->max_power = (uint8_t)(ch->max_power > 0 ? ch->max_power : 20);
			dst->flags = 0;
			if ((ch->flags & IEEE80211_CHAN_NO_IR) != 0)
				dst->flags |= B43AC_CHAN_FLAG_NO_IR;
			if ((ch->flags & IEEE80211_CHAN_RADAR) != 0)
				dst->flags |= B43AC_CHAN_FLAG_RADAR | B43AC_CHAN_FLAG_NO_IR;
		}
	}

	ctx->hw_registered = true;
	if (ctx->info.on_hw_registered)
		ctx->info.on_hw_registered(ctx->info.fbsd_dev, &caps);

	return 0;
}

void ieee80211_unregister_hw(struct ieee80211_hw *hw)
{
	if (!hw)
		return;
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)hw->haiku_hw_ctx;
	if (ctx) {
		ctx->hw_registered = false;
		ctx->hw = NULL;
	}
}

void ieee80211_free_hw(struct ieee80211_hw *hw)
{
	if (!hw)
		return;
	kfree(hw->wiphy);
	kfree(hw);
}

/* =========================================================================
 * RX & TX Status Delivery
 * ========================================================================= */

void ieee80211_rx_list(struct ieee80211_hw *hw, struct ieee80211_sta *sta,
	struct sk_buff *skb, struct list_head *list)
{
	(void)sta; (void)list;
	if (!skb)
		return;
	struct b43ac_pci_ctx *ctx = hw ? (struct b43ac_pci_ctx *)hw->haiku_hw_ctx : NULL;
	if (ctx && ctx->info.on_rx_frame && skb->len > 0) {
		struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);
		size_t len = skb->len;
		/* Strip trailing 4-byte FCS for FreeBSD net80211 */
		if (ieee80211_hw_check(hw, RX_INCLUDES_FCS) && len >= FCS_LEN)
			len -= FCS_LEN;
		bool is_bcn = b43ac_frame_is_beacon(skb->data, len);
		bool is_bss_bcn = is_bcn && ctx->vif && ctx->vif->cfg.assoc
			&& b43ac_frame_bssid_eq(skb->data, len, ctx->vif->cfg.ap_addr);
		if (status->flag & (RX_FLAG_FAILED_FCS_CRC | RX_FLAG_FAILED_PLCP_CRC)) {
			if (is_bcn) {
				if (status->flag & RX_FLAG_FAILED_FCS_CRC)
					__atomic_add_fetch(&ctx->rx_bcn_fcs_drop, 1, __ATOMIC_RELAXED);
				if (status->flag & RX_FLAG_FAILED_PLCP_CRC)
					__atomic_add_fetch(&ctx->rx_bcn_plcp_drop, 1, __ATOMIC_RELAXED);
			} else {
				__atomic_add_fetch(&ctx->rx_other_err_drop, 1, __ATOMIC_RELAXED);
			}
		} else if (len >= 10) {
			int rssi = (status->flag & RX_FLAG_NO_SIGNAL_VAL) ? -65 : (int)status->signal;
			int freq = status->freq ? (int)status->freq :
				(hw->conf.chandef.chan ? (int)hw->conf.chandef.chan->center_freq : 2412);
			int noise = b43ac_band_noise_dbm(freq);
			uint32_t rx_flags = (status->flag & RX_FLAG_DECRYPTED) ?
				B43AC_RX_FLAG_DECRYPTED : 0;
			int64_t now_us = haiku_system_time_us();
			__atomic_add_fetch(&ctx->rx_total, 1, __ATOMIC_RELAXED);
			__atomic_store_n(&ctx->last_rx_us, now_us, __ATOMIC_RELAXED);
			__atomic_store_n(&ctx->last_rx_rssi, rssi, __ATOMIC_RELAXED);
			if (is_bcn) {
				__atomic_add_fetch(&ctx->rx_bcn_all, 1, __ATOMIC_RELAXED);
				if (is_bss_bcn) {
					__atomic_add_fetch(&ctx->rx_bcn_bss, 1, __ATOMIC_RELAXED);
					__atomic_store_n(&ctx->last_bcn_us, now_us, __ATOMIC_RELAXED);
					__atomic_store_n(&ctx->last_bcn_rssi, rssi, __ATOMIC_RELAXED);
				} else if (ctx->vif && ctx->vif->cfg.assoc
					&& b43ac_frame_is_sibling_bssid(skb->data, len,
						ctx->vif->cfg.ap_addr)) {
					__atomic_add_fetch(&ctx->rx_bcn_sib, 1, __ATOMIC_RELAXED);
				}
			}
			ctx->info.on_rx_frame(ctx->info.fbsd_dev, skb->data, len,
				rssi, noise, freq, rx_flags);
		}
	}
	kfree_skb(skb);
}

void ieee80211_rx_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	ieee80211_rx_list(hw, NULL, skb, NULL);
}

static inline void b43ac_tx_inflight_dec(struct b43ac_pci_ctx *ctx)
{
	int32_t cur = __atomic_load_n(&ctx->tx_inflight, __ATOMIC_RELAXED);
	while (cur > 0 && !__atomic_compare_exchange_n(&ctx->tx_inflight, &cur,
			cur - 1, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
	}
}

void ieee80211_tx_status_skb(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	if (!skb)
		return;
	struct b43ac_pci_ctx *ctx = hw ? (struct b43ac_pci_ctx *)hw->haiku_hw_ctx : NULL;
	if (ctx && skb->haiku_cookie) {
		void *cookie = skb->haiku_cookie;
		skb->haiku_cookie = NULL;
		b43ac_tx_inflight_dec(ctx);
		if (ctx->info.on_tx_done) {
			struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
			bool acked = b43ac_tx_status_succeeded(info->flags,
				IEEE80211_TX_STAT_ACK, IEEE80211_TX_CTL_NO_ACK);
			u8 retries;
			if (info->flags & IEEE80211_TX_CTL_AMPDU) {
				/*
				 * b43_fill_txstatus_rates_ac() sets rates[0].count to
				 * DIV_ROUND_UP(rate_tries[0], mpdus) on every MPDU in an
				 * aggregate, so a single retried MPDU inflates count to 2
				 * across the entire burst and fools AMRR into dropping to
				 * MCS 3. Use each MPDU's actual RETRY bit and rate-fallback
				 * status instead.
				 */
				bool resent = (skb->len >= 2) &&
					ieee80211_has_retry(((const struct ieee80211_hdr *)skb->data)->frame_control);
				bool fallback = (info->status.rates[1].idx >= 0 && info->status.rates[1].count > 0);
				if (!acked)
					retries = 2;
				else
					retries = (resent ? 1 : 0) + (fallback ? 1 : 0);
			} else {
				retries = info->status.rates[0].count > 0 ?
					(info->status.rates[0].count - 1) : 0;
			}

			ctx->info.on_tx_done(ctx->info.fbsd_dev, cookie, acked, retries);
		}
	}
	kfree_skb(skb);
}

void ieee80211_tx_status_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	ieee80211_tx_status_skb(hw, skb);
}

static void b43ac_drain_tx_drop_queue(struct b43ac_pci_ctx *ctx)
{
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&ctx->tx_drop_queue)) != NULL) {
		void *cookie = skb->haiku_cookie;
		skb->haiku_cookie = NULL;
		if (cookie && ctx->info.on_tx_done)
			ctx->info.on_tx_done(ctx->info.fbsd_dev, cookie, false, 0);
		kfree_skb(skb);
	}
}

static void b43ac_tx_drop_work_fn(struct work_struct *work)
{
	struct b43ac_pci_ctx *ctx = container_of(work, struct b43ac_pci_ctx, tx_drop_work);
	b43ac_drain_tx_drop_queue(ctx);
}

void ieee80211_free_txskb(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	if (!skb)
		return;
	struct b43ac_pci_ctx *ctx = hw ? (struct b43ac_pci_ctx *)hw->haiku_hw_ctx : NULL;
	if (ctx && skb->haiku_cookie) {
		/*
		 * Defer on_tx_done() off wl->mutex and IEEE80211_TX_LOCK(ic) so
		 * net80211 completion callbacks (M_TXCB / node unref) can never
		 * invert locks against b43ac_newstate or recursive TX paths.
		 */
		b43ac_tx_inflight_dec(ctx);
		skb_queue_tail(&ctx->tx_drop_queue, skb);
		schedule_work(&ctx->tx_drop_work);
		return;
	}
	kfree_skb(skb);
}

void ieee80211_tx_info_clear_status(struct ieee80211_tx_info *info)
{
	int i;
	for (i = 0; i < IEEE80211_TX_MAX_RATES; i++)
		info->status.rates[i].count = 0;
	info->status.ack_signal = 0;
	info->status.ampdu_ack_len = 0;
	info->status.ampdu_len = 0;
	info->status.is_valid_ack_signal = false;
}

void ieee80211_purge_tx_queue(struct ieee80211_hw *hw, struct sk_buff_head *skbs)
{
	struct sk_buff *skb;
	while ((skb = skb_dequeue(skbs)) != NULL)
		ieee80211_free_txskb(hw, skb);
}

void ieee80211_wake_queue(struct ieee80211_hw *hw, int queue)
{
	(void)queue;
	struct b43ac_pci_ctx *ctx = hw ? (struct b43ac_pci_ctx *)hw->haiku_hw_ctx : NULL;
	if (ctx && ctx->info.on_wake_queues)
		ctx->info.on_wake_queues(ctx->info.fbsd_dev);
}

void ieee80211_stop_queue(struct ieee80211_hw *hw, int queue)
{
	(void)queue;
	struct b43ac_pci_ctx *ctx = hw ? (struct b43ac_pci_ctx *)hw->haiku_hw_ctx : NULL;
	if (ctx && ctx->info.on_stop_queues)
		ctx->info.on_stop_queues(ctx->info.fbsd_dev);
}

void ieee80211_wake_queues(struct ieee80211_hw *hw) { ieee80211_wake_queue(hw, 0); }
void ieee80211_stop_queues(struct ieee80211_hw *hw) { ieee80211_stop_queue(hw, 0); }

void ieee80211_queue_work(struct ieee80211_hw *hw, struct work_struct *work)
{
	(void)hw;
	schedule_work(work);
}

void ieee80211_queue_delayed_work(struct ieee80211_hw *hw, struct delayed_work *dwork,
	unsigned long delay)
{
	(void)hw;
	schedule_delayed_work(dwork, delay);
}

/* =========================================================================
 * Channel / Rate / Duration / RTS-CTS / IE Helpers
 * ========================================================================= */

int ieee80211_channel_to_frequency(int chan, enum nl80211_band band)
{
	if (chan <= 0)
		return 0;
	if (band == NL80211_BAND_2GHZ) {
		if (chan == 14)
			return 2484;
		if (chan < 14)
			return 2407 + chan * 5;
		return 0;
	}
	if (band == NL80211_BAND_5GHZ) {
		if (chan >= 182 && chan <= 196)
			return 4000 + chan * 5;
		return 5000 + chan * 5;
	}
	return 0;
}

int ieee80211_frequency_to_channel(int freq)
{
	if (freq == 2484)
		return 14;
	if (freq < 2484 && freq >= 2412)
		return (freq - 2407) / 5;
	if (freq >= 4910 && freq <= 4980)
		return (freq - 4000) / 5;
	if (freq >= 5000 && freq < 5950)
		return (freq - 5000) / 5;
	return 0;
}

struct ieee80211_channel *ieee80211_get_channel(struct wiphy *wiphy, int freq)
{
	int b, i;
	if (!wiphy)
		return NULL;
	for (b = 0; b < NUM_NL80211_BANDS; b++) {
		struct ieee80211_supported_band *sband = wiphy->bands[b];
		if (!sband)
			continue;
		for (i = 0; i < sband->n_channels; i++) {
			if ((int)sband->channels[i].center_freq == freq)
				return &sband->channels[i];
		}
	}
	return NULL;
}

struct ieee80211_rate *ieee80211_get_tx_rate(const struct ieee80211_hw *hw,
	const struct ieee80211_tx_info *c)
{
	if (!hw || !c || c->control.rates[0].idx < 0)
		return NULL;
	struct ieee80211_supported_band *sband = hw->wiphy->bands[c->band];
	if (!sband || c->control.rates[0].idx >= sband->n_bitrates)
		return NULL;
	return &sband->bitrates[c->control.rates[0].idx];
}

struct ieee80211_rate *ieee80211_get_rts_cts_rate(const struct ieee80211_hw *hw,
	const struct ieee80211_tx_info *c)
{
	if (!hw || !c)
		return NULL;
	struct ieee80211_supported_band *sband = hw->wiphy->bands[c->band];
	if (!sband || sband->n_bitrates == 0)
		return NULL;
	int idx = c->control.rts_cts_rate_idx;
	if (idx < 0 || idx >= sband->n_bitrates)
		idx = 0;
	return &sband->bitrates[idx];
}

struct ieee80211_rate *ieee80211_get_response_rate(struct ieee80211_supported_band *sband,
	u32 basic_rates, int bitrate)
{
	if (!sband || sband->n_bitrates == 0)
		return NULL;
	struct ieee80211_rate *best = &sband->bitrates[0];
	int i;
	for (i = 0; i < sband->n_bitrates; i++) {
		if (sband->bitrates[i].bitrate > bitrate)
			continue;
		if (basic_rates & BIT(i))
			best = &sband->bitrates[i];
	}
	return best;
}

void ieee80211_get_tx_rates(struct ieee80211_vif *vif, struct ieee80211_sta *sta,
	struct sk_buff *skb, struct ieee80211_tx_rate *dest, int max_rates)
{
	(void)vif; (void)sta;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	int i;
	for (i = 0; i < max_rates && i < IEEE80211_TX_MAX_RATES; i++)
		dest[i] = info->control.rates[i];
}

static int calc_frame_dur_us(enum nl80211_band band, int len, int rate_100kbps, bool short_pre)
{
	if (rate_100kbps <= 0)
		rate_100kbps = (band == NL80211_BAND_5GHZ) ? 60 : 10;

	/* CCK rates on 2.4GHz: 1, 2, 5.5, 11 Mbps */
	if (band == NL80211_BAND_2GHZ &&
	    (rate_100kbps == 10 || rate_100kbps == 20 ||
	     rate_100kbps == 55 || rate_100kbps == 110)) {
		int pre = (short_pre && rate_100kbps != 10) ? 96 : 192;
		return pre + DIV_ROUND_UP(8 * len * 10, rate_100kbps);
	}
	/* OFDM (6..54 Mbps): 20 us preamble + 4 us per symbol */
	int dbps = (rate_100kbps * 4) / 10; /* data bits per OFDM symbol */
	if (dbps < 24)
		dbps = 24;
	int syms = DIV_ROUND_UP(16 + 8 * len + 6, dbps);
	int dur = 20 + syms * 4;
	if (band == NL80211_BAND_2GHZ)
		dur += 6; /* signal extension */
	return dur;
}

__le16 ieee80211_generic_frame_duration(struct ieee80211_hw *hw,
	struct ieee80211_vif *vif, enum nl80211_band band,
	size_t frame_len, struct ieee80211_rate *rate)
{
	(void)hw;
	bool short_pre = vif ? vif->bss_conf.use_short_preamble : false;
	int sifs = (band == NL80211_BAND_5GHZ) ? 16 : 10;
	int r = rate ? rate->bitrate : (band == NL80211_BAND_5GHZ ? 60 : 10);
	int dur = sifs + calc_frame_dur_us(band, (int)frame_len, r, short_pre);
	return cpu_to_le16((u16)dur);
}

__le16 ieee80211_rts_duration(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
	size_t frame_len, const struct ieee80211_tx_info *frame_txctl)
{
	struct ieee80211_rate *rate = ieee80211_get_tx_rate(hw, frame_txctl);
	struct ieee80211_rate *cts_rate = ieee80211_get_rts_cts_rate(hw, frame_txctl);
	enum nl80211_band band = (enum nl80211_band)frame_txctl->band;
	int sifs = (band == NL80211_BAND_5GHZ) ? 16 : 10;
	bool sp = vif ? vif->bss_conf.use_short_preamble : false;

	int dur = sifs + calc_frame_dur_us(band, 14, cts_rate ? cts_rate->bitrate : 60, sp);
	dur += sifs + calc_frame_dur_us(band, (int)frame_len, rate ? rate->bitrate : 60, sp);
	if (!(frame_txctl->flags & IEEE80211_TX_CTL_NO_ACK))
		dur += sifs + calc_frame_dur_us(band, 14, cts_rate ? cts_rate->bitrate : 60, sp);
	return cpu_to_le16((u16)dur);
}

__le16 ieee80211_ctstoself_duration(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
	size_t frame_len, const struct ieee80211_tx_info *frame_txctl)
{
	struct ieee80211_rate *rate = ieee80211_get_tx_rate(hw, frame_txctl);
	struct ieee80211_rate *cts_rate = ieee80211_get_rts_cts_rate(hw, frame_txctl);
	enum nl80211_band band = (enum nl80211_band)frame_txctl->band;
	int sifs = (band == NL80211_BAND_5GHZ) ? 16 : 10;
	bool sp = vif ? vif->bss_conf.use_short_preamble : false;

	int dur = sifs + calc_frame_dur_us(band, (int)frame_len, rate ? rate->bitrate : 60, sp);
	if (!(frame_txctl->flags & IEEE80211_TX_CTL_NO_ACK))
		dur += sifs + calc_frame_dur_us(band, 14, cts_rate ? cts_rate->bitrate : 60, sp);
	return cpu_to_le16((u16)dur);
}

void ieee80211_rts_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
	const void *frame, size_t frame_len,
	const struct ieee80211_tx_info *frame_txctl, struct ieee80211_rts *rts)
{
	const struct ieee80211_hdr *hdr = (const struct ieee80211_hdr *)frame;
	rts->frame_control = cpu_to_le16(IEEE80211_FTYPE_CTL | IEEE80211_STYPE_RTS);
	rts->duration = ieee80211_rts_duration(hw, vif, frame_len, frame_txctl);
	ether_addr_copy(rts->ra, hdr->addr1);
	ether_addr_copy(rts->ta, hdr->addr2);
}

void ieee80211_ctstoself_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
	const void *frame, size_t frame_len,
	const struct ieee80211_tx_info *frame_txctl, struct ieee80211_cts *cts)
{
	const struct ieee80211_hdr *hdr = (const struct ieee80211_hdr *)frame;
	cts->frame_control = cpu_to_le16(IEEE80211_FTYPE_CTL | IEEE80211_STYPE_CTS);
	cts->duration = ieee80211_ctstoself_duration(hw, vif, frame_len, frame_txctl);
	ether_addr_copy(cts->ra, hdr->addr2);
}

u32 cfg80211_calculate_bitrate(struct rate_info *rate)
{
	uint8_t bw_mhz = 20;

	if (!rate)
		return 0;
	if (rate->legacy)
		return rate->legacy;

	if (rate->bw == RATE_INFO_BW_80)
		bw_mhz = 80;
	else if (rate->bw == RATE_INFO_BW_40)
		bw_mhz = 40;

	return b43ac_calc_mcs_bitrate_100kbps(
		(rate->flags & RATE_INFO_FLAGS_VHT_MCS) != 0,
		rate->mcs, rate->nss, bw_mhz,
		(rate->flags & RATE_INFO_FLAGS_SHORT_GI) != 0);
}

const struct element *cfg80211_find_elem(u8 eid, const u8 *ies, int len)
{
	int pos = 0;
	while (pos + 2 <= len) {
		const struct element *el = (const struct element *)(ies + pos);
		if (pos + 2 + el->datalen > len)
			break;
		if (el->id == eid)
			return el;
		pos += 2 + el->datalen;
	}
	return NULL;
}

const u8 *cfg80211_find_ie(u8 eid, const u8 *ies, int len)
{
	return (const u8 *)cfg80211_find_elem(eid, ies, len);
}

/* =========================================================================
 * Station / TXQ / Beacon / PS / AMPDU / TKIP / Chanctx Stubs
 * ========================================================================= */

struct ieee80211_sta *ieee80211_find_sta(struct ieee80211_vif *vif, const u8 *addr)
{
	struct b43ac_pci_ctx *ctx = b43ac_get_active_pci_ctx();
	(void)vif;
	if (ctx && ctx->ap_sta && ctx->ap_sta_added && addr &&
	    ether_addr_equal(ctx->ap_sta->addr, addr)) {
		return ctx->ap_sta;
	}
	return NULL;
}

struct ieee80211_sta *ieee80211_find_sta_by_ifaddr(struct ieee80211_hw *hw,
	const u8 *addr, const u8 *localaddr)
{
	(void)hw; (void)localaddr;
	return ieee80211_find_sta(NULL, addr);
}

void ieee80211_iterate_stations_atomic(struct ieee80211_hw *hw,
	void (*iterator)(void *data, struct ieee80211_sta *sta), void *data)
{
	struct b43ac_pci_ctx *ctx = hw ? (struct b43ac_pci_ctx *)hw->haiku_hw_ctx : NULL;
	if (ctx && ctx->ap_sta && ctx->ap_sta_added && iterator)
		iterator(data, ctx->ap_sta);
}

void ieee80211_txq_schedule_start(struct ieee80211_hw *hw, u8 ac) { (void)hw; (void)ac; }
void ieee80211_txq_schedule_end(struct ieee80211_hw *hw, u8 ac) { (void)hw; (void)ac; }
struct ieee80211_txq *ieee80211_next_txq(struct ieee80211_hw *hw, u8 ac) { (void)hw; (void)ac; return NULL; }
void ieee80211_return_txq(struct ieee80211_hw *hw, struct ieee80211_txq *txq, bool force) { (void)hw; (void)txq; (void)force; }
void ieee80211_schedule_txq(struct ieee80211_hw *hw, struct ieee80211_txq *txq) { (void)hw; (void)txq; }
struct sk_buff *ieee80211_tx_dequeue(struct ieee80211_hw *hw, struct ieee80211_txq *txq)
{
	(void)hw;
	return txq ? skb_dequeue(&txq->queue) : NULL;
}
void ieee80211_txq_get_depth(struct ieee80211_txq *txq, unsigned long *frame_cnt, unsigned long *byte_cnt)
{
	if (frame_cnt) *frame_cnt = txq ? skb_queue_len(&txq->queue) : 0;
	if (byte_cnt) *byte_cnt = 0;
}
void ieee80211_handle_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *txq) { (void)hw; (void)txq; }
struct sk_buff *ieee80211_tx_prepare_skb(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
	struct sk_buff *skb, int band, struct ieee80211_sta **sta)
{
	(void)hw; (void)vif; (void)band;
	if (sta) *sta = NULL;
	return skb;
}

struct sk_buff *ieee80211_beacon_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif, unsigned int link_id)
{
	(void)hw; (void)vif; (void)link_id;
	return NULL;
}
struct sk_buff *ieee80211_pspoll_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	(void)hw; (void)vif;
	return NULL;
}
struct sk_buff *ieee80211_nullfunc_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
	int link_id, bool qos_ok)
{
	(void)hw; (void)link_id;
	if (!vif || !vif->cfg.assoc)
		return NULL;

	unsigned int len = qos_ok ? 26 : 24;
	struct sk_buff *skb = alloc_skb(len + 64, GFP_ATOMIC);
	if (!skb)
		return NULL;
	skb_reserve(skb, 32);
	u8 *buf = skb_put_zero(skb, len);
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)buf;
	u16 fc = IEEE80211_FTYPE_DATA | IEEE80211_FCTL_TODS |
		(qos_ok ? IEEE80211_STYPE_QOS_NULLFUNC : IEEE80211_STYPE_NULLFUNC);
	hdr->frame_control = cpu_to_le16(fc);
	ether_addr_copy(hdr->addr1, vif->cfg.ap_addr);
	ether_addr_copy(hdr->addr2, vif->addr);
	ether_addr_copy(hdr->addr3, vif->cfg.ap_addr);
	return skb;
}
bool ieee80211_beacon_cntdwn_is_complete(struct ieee80211_vif *vif, unsigned int link_id)
{
	(void)vif; (void)link_id;
	return false;
}
void ieee80211_csa_finish(struct ieee80211_vif *vif, unsigned int link_id) { (void)vif; (void)link_id; }
bool ieee80211_check_tim(const struct ieee80211_tim_ie *tim, u8 tim_len, u16 aid, bool check_mcast)
{
	(void)tim; (void)tim_len; (void)aid; (void)check_mcast;
	return false;
}

void ieee80211_sta_eosp(struct ieee80211_sta *sta) { (void)sta; }
void ieee80211_sta_set_buffered(struct ieee80211_sta *sta, u8 tid, bool buffered) { (void)sta; (void)tid; (void)buffered; }
void ieee80211_send_bar(struct ieee80211_vif *vif, u8 *ra, u16 tid, u16 ssn)
{
	struct b43ac_pci_ctx *ctx = b43ac_get_active_pci_ctx();
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->hw->ops->tx ||
	    !ctx->started || !vif || !ra)
		return;

	struct sk_buff *skb = alloc_skb(20 + 64, GFP_ATOMIC);
	if (!skb)
		return;

	skb_reserve(skb, 32);
	u8 *buf = skb_put_zero(skb, 20);
	/* 802.11 Compressed BlockAckReq (20 bytes): FC(2) + Dur(2) + RA(6) + TA(6) + Ctl(2) + SSC(2) */
	*(__le16 *)(buf + 0) = cpu_to_le16(IEEE80211_FTYPE_CTL | IEEE80211_STYPE_BACK_REQ);
	*(__le16 *)(buf + 2) = 0;
	ether_addr_copy(buf + 4, ra);
	ether_addr_copy(buf + 10, vif->addr);
	/* Normal Ack policy (bit 0 = 0), Compressed Bitmap (bit 2 = 1), TID_INFO (bits 15..12) */
	*(__le16 *)(buf + 16) = cpu_to_le16(0x0004 | ((tid & 0x0f) << 12));
	*(__le16 *)(buf + 18) = cpu_to_le16(ssn);

	skb_set_queue_mapping(skb, IEEE80211_AC_VO);
	skb->haiku_cookie = NULL;

	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	memset(info, 0, sizeof(*info));
	struct ieee80211_channel *ch = ctx->hw->conf.chandef.chan;
	info->band = (ch && ch->band == NL80211_BAND_5GHZ) ?
		NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	info->hw_queue = IEEE80211_AC_VO;
	info->control.vif = vif;
	info->control.rts_cts_rate_idx = 0;
	info->flags = IEEE80211_TX_CTL_USE_MINRATE;
	info->control.rates[0].idx = 0;
	info->control.rates[0].count = 4;
	info->control.rates[1].idx = -1;

	struct ieee80211_tx_control control = { .sta = ctx->ap_sta_added ? ctx->ap_sta : NULL };
	ctx->hw->ops->tx(ctx->hw, &control, skb);
}
void ieee80211_stop_tx_ba_cb_irqsafe(struct ieee80211_vif *vif, const u8 *ra, u16 tid) { (void)vif; (void)ra; (void)tid; }
void ieee80211_get_tkip_p1k(struct ieee80211_key_conf *keyconf, struct sk_buff *skb, u16 *p1k) { (void)keyconf; (void)skb; memset(p1k, 0, 10); }
void ieee80211_get_tkip_rx_p1k(struct ieee80211_key_conf *keyconf, const u8 *ta, u32 iv32, u16 *p1k) { (void)keyconf; (void)ta; (void)iv32; memset(p1k, 0, 10); }
void ieee80211_get_tkip_p2k(struct ieee80211_key_conf *keyconf, struct sk_buff *skb, u8 *p2k) { (void)keyconf; (void)skb; memset(p2k, 0, 16); }
void ieee80211_radar_detected(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *chanctx_conf) { (void)hw; (void)chanctx_conf; }
void ieee80211_recalc_radar_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *chanctx_conf) { (void)hw; (void)chanctx_conf; }
void ieee80211_tx_rate_update(struct ieee80211_hw *hw, struct ieee80211_sta *sta, struct ieee80211_tx_info *info) { (void)hw; (void)sta; (void)info; }

int ieee80211_emulate_add_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx) { (void)hw; (void)ctx; return 0; }
void ieee80211_emulate_remove_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx) { (void)hw; (void)ctx; }
void ieee80211_emulate_change_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx, u32 changed) { (void)hw; (void)ctx; (void)changed; }
int ieee80211_emulate_switch_vif_chanctx(struct ieee80211_hw *hw, void *vifs, int n_vifs, int mode) { (void)hw; (void)vifs; (void)n_vifs; (void)mode; return 0; }

/* =========================================================================
 * Bridge Entrypoints (b43ac_bridge.h)
 * ========================================================================= */

int b43ac_core_module_init(void)
{
	if (g_module_inited)
		return 0;

	int err = b43ac_wq_init();
	if (err)
		return err;

	b43ac_dma_pool_init();

	err = __b43ac_init_b43_init();
	if (err) {
		b43ac_dma_pool_exit();
		b43ac_wq_exit();
		return err;
	}

	g_module_inited = true;
	return 0;
}

void b43ac_core_module_exit(void)
{
	if (!g_module_inited)
		return;
	__b43ac_exit_b43_exit();
	b43ac_wq_exit();
	b43ac_dma_pool_exit();
	g_module_inited = false;
}

static volatile int32_t g_attached_devices = 0;

void *b43ac_core_attach_pci(const struct b43ac_pci_info *info)
{
	int32_t expected = 0;
	if (!__atomic_compare_exchange_n(&g_attached_devices, &expected, 1,
			false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		pr_warn("b43ac: rejecting second device (single-device compat glue)\n");
		return NULL;
	}

	if (!g_module_inited) {
		if (b43ac_core_module_init() != 0) {
			__atomic_store_n(&g_attached_devices, 0, __ATOMIC_RELEASE);
			return NULL;
		}
	}
	if (!g_b43ac_pci_driver || !g_b43ac_pci_driver->probe) {
		pr_err("bcma-next PCI bridge driver not registered!\n");
		b43ac_core_module_exit();
		__atomic_store_n(&g_attached_devices, 0, __ATOMIC_RELEASE);
		return NULL;
	}

	struct b43ac_pci_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		b43ac_core_module_exit();
		__atomic_store_n(&g_attached_devices, 0, __ATOMIC_RELEASE);
		return NULL;
	}

	ctx->info = *info;
	spin_lock_init(&ctx->key_lock);
	skb_queue_head_init(&ctx->tx_drop_queue);
	INIT_WORK(&ctx->tx_drop_work, b43ac_tx_drop_work_fn);

	struct pci_dev *pdev = &ctx->pdev;
	device_initialize(&pdev->dev);
	dev_set_name(&pdev->dev, "%02x:%02x.%u", info->bus, info->slot, info->func);
	pdev->dev.haiku_ctx = ctx;
	pdev->haiku_pci_ctx = ctx;
	pdev->bus = &pdev->bus_storage;
	pdev->bus->number = info->bus;
	pdev->devfn = ((unsigned int)info->slot << 3) | (info->func & 7);
	pdev->vendor = info->vendor;
	pdev->device = info->device;
	pdev->subsystem_vendor = info->subvendor;
	pdev->subsystem_device = info->subdevice;
	pdev->revision = info->revision;
	pdev->irq = info->irq;
	pdev->mmio_base = info->mmio_base;
	pdev->mmio_size = info->mmio_size;
	pdev->pcie_cap = pci_find_capability(pdev, PCI_CAP_ID_EXP);
	pdev->is_pcie = (pdev->pcie_cap != 0) || true;

	b43ac_set_active_pci_ctx(ctx);

	struct pci_device_id id = {
		.vendor = info->vendor,
		.device = info->device,
		.subvendor = info->subvendor,
		.subdevice = info->subdevice,
	};

	int err = g_b43ac_pci_driver->probe(pdev, &id);
	if (err) {
		pr_err("bcma-next PCI probe failed: %d\n", err);
		b43ac_devres_release_all(&pdev->dev);
		if (b43ac_get_active_pci_ctx() == ctx)
			b43ac_set_active_pci_ctx(NULL);
		kfree(ctx);
		b43ac_core_module_exit();
		__atomic_store_n(&g_attached_devices, 0, __ATOMIC_RELEASE);
		return NULL;
	}

	/* Wait for b43_request_firmware work item to finish loading firmware & registering hw */
	flush_scheduled_work();

	if (!ctx->hw_registered || !ctx->hw) {
		pr_err("b43ac firmware load or hw registration did not complete (check /boot/system/data/firmware/b43ac/)\n");
		/* Keep device attached or clean up? Clean up so Haiku doesn't register a broken net device */
		if (g_b43ac_pci_driver && g_b43ac_pci_driver->remove)
			g_b43ac_pci_driver->remove(pdev);
		cancel_work_sync(&ctx->tx_drop_work);
		b43ac_drain_tx_drop_queue(ctx);
		b43ac_devres_release_all(&pdev->dev);
		if (b43ac_get_active_pci_ctx() == ctx)
			b43ac_set_active_pci_ctx(NULL);
		kfree(ctx);
		b43ac_core_module_exit();
		__atomic_store_n(&g_attached_devices, 0, __ATOMIC_RELEASE);
		return NULL;
	}

	return ctx;
}

void b43ac_core_detach_pci(void *handle)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx)
		return;

	b43ac_core_stop(handle);

	if (g_b43ac_pci_driver && g_b43ac_pci_driver->remove)
		g_b43ac_pci_driver->remove(&ctx->pdev);

	cancel_work_sync(&ctx->tx_drop_work);
	b43ac_drain_tx_drop_queue(ctx);

	b43ac_devres_release_all(&ctx->pdev.dev);
	kfree(ctx->ap_sta);
	kfree(ctx->vif);
	if (b43ac_get_active_pci_ctx() == ctx)
		b43ac_set_active_pci_ctx(NULL);
	kfree(ctx);

	/* Stop workqueue thread & free DMA pool cleanly for devfs driver unload/reload */
	b43ac_core_module_exit();
	__atomic_store_n(&g_attached_devices, 0, __ATOMIC_RELEASE);
}

int b43ac_core_hardirq(void *handle)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx)
		return 0;
	__atomic_add_fetch(&ctx->irq_active, 1, __ATOMIC_ACQ_REL);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	irqreturn_t ret = IRQ_NONE;
	if (!__atomic_load_n(&ctx->irq_stopping, __ATOMIC_ACQUIRE)) {
		irq_handler_t handler = __atomic_load_n(&ctx->irq_handler, __ATOMIC_ACQUIRE);
		void *dev_id = __atomic_load_n(&ctx->irq_dev_id, __ATOMIC_ACQUIRE);
		if (handler != NULL)
			ret = handler(ctx->pdev.irq, dev_id);
	}
	__atomic_sub_fetch(&ctx->irq_active, 1, __ATOMIC_RELEASE);
	return (ret == IRQ_WAKE_THREAD) ? 1 : 0;
}

void b43ac_core_threadirq(void *handle)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx)
		return;
	__atomic_add_fetch(&ctx->irq_active, 1, __ATOMIC_ACQ_REL);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&ctx->irq_stopping, __ATOMIC_ACQUIRE)) {
		irq_handler_t thread_fn =
			__atomic_load_n(&ctx->irq_thread_fn, __ATOMIC_ACQUIRE);
		void *dev_id = __atomic_load_n(&ctx->irq_dev_id, __ATOMIC_ACQUIRE);
		if (thread_fn != NULL)
			thread_fn(ctx->pdev.irq, dev_id);
	}
	__atomic_sub_fetch(&ctx->irq_active, 1, __ATOMIC_RELEASE);
}

int b43ac_core_start(void *handle, const uint8_t mac[6])
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops)
		return -ENODEV;
	if (ctx->started)
		return 0;

	struct ieee80211_hw *hw = ctx->hw;
	int err = hw->ops->start(hw);
	if (err) {
		pr_err("b43_op_start failed: %d\n", err);
		return err;
	}

	if (!ctx->vif) {
		ctx->vif = kzalloc(sizeof(*ctx->vif) + (size_t)hw->vif_data_size + 16, GFP_KERNEL);
		if (!ctx->vif) {
			hw->ops->stop(hw, false);
			return -ENOMEM;
		}
	}
	memset(ctx->vif, 0, sizeof(*ctx->vif) + (size_t)hw->vif_data_size);
	ctx->vif->type = NL80211_IFTYPE_STATION;
	ctx->vif->wdev.wiphy = hw->wiphy;
	ctx->vif->wdev.iftype = NL80211_IFTYPE_STATION;
	ether_addr_copy(ctx->vif->addr, mac ? mac : hw->wiphy->perm_addr);
	ether_addr_copy(ctx->vif->bss_conf.addr, ctx->vif->addr);
	ctx->vif->bss_conf.bssid = ctx->vif->cfg.ap_addr;
	ctx->vif->bss_conf.beacon_int = 100;
	ctx->vif->bss_conf.dtim_period = 1;
	ctx->vif->bss_conf.basic_rates = 0x0f;

	err = hw->ops->add_interface(hw, ctx->vif);
	if (err) {
		pr_err("b43_op_add_interface failed: %d\n", err);
		hw->ops->stop(hw, false);
		return err;
	}

	/* Configure default EDCA QoS queues (VO, VI, BE, BK) */
	if (hw->ops->conf_tx) {
		static const struct ieee80211_tx_queue_params edca[4] = {
			{ .txop = 47, .cw_min = 3,  .cw_max = 7,    .aifs = 2 }, /* VO */
			{ .txop = 94, .cw_min = 7,  .cw_max = 15,   .aifs = 2 }, /* VI */
			{ .txop = 0,  .cw_min = 15, .cw_max = 1023, .aifs = 3 }, /* BE */
			{ .txop = 0,  .cw_min = 15, .cw_max = 1023, .aifs = 7 }, /* BK */
		};
		u16 ac;
		for (ac = 0; ac < 4; ac++)
			hw->ops->conf_tx(hw, ctx->vif, 0, ac, &edca[ac]);
	}

	ctx->rx_filter = FIF_BCN_PRBRESP_PROMISC | FIF_ALLMULTI;
	unsigned int total = ctx->rx_filter;
	if (hw->ops->configure_filter)
		hw->ops->configure_filter(hw, total, &total, 0);

	__atomic_store_n(&ctx->started, true, __ATOMIC_RELEASE);
	return 0;
}

static void b43ac_stop_all_ampdu(struct b43ac_pci_ctx *ctx)
{
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->hw->ops->ampdu_action ||
	    !ctx->vif || !ctx->ap_sta || !ctx->ap_sta_added) {
		if (ctx)
			ctx->ampdu_tx_mask = 0;
		return;
	}

	uint16_t mask = ctx->ampdu_tx_mask;
	ctx->ampdu_tx_mask = 0;
	for (uint8_t tid = 0; tid < 16; tid++) {
		if (!(mask & (1U << tid)))
			continue;
		struct ieee80211_ampdu_params p;
		memset(&p, 0, sizeof(p));
		p.action = IEEE80211_AMPDU_TX_STOP_FLUSH;
		p.sta = ctx->ap_sta;
		p.tid = tid;
		ctx->hw->ops->ampdu_action(ctx->hw, ctx->vif, &p);
	}
}

static void b43ac_wait_tx_submitters(struct b43ac_pci_ctx *ctx)
{
	int waited_us = 0;
	while (__atomic_load_n(&ctx->tx_submitting, __ATOMIC_ACQUIRE) > 0) {
		usleep_range(50, 100);
		waited_us += 100;
		if (waited_us >= 500000) {
			haiku_dprintf("b43ac: waiting for %d in-flight TX submitter(s)\n",
				(int)__atomic_load_n(&ctx->tx_submitting, __ATOMIC_RELAXED));
			waited_us = 0;
		}
	}
}

static void b43ac_clear_all_keys(struct b43ac_pci_ctx *ctx)
{
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->hw->ops->set_key || !ctx->vif)
		return;

	unsigned long kflags;
	bool ptk_was_valid;
	bool gtk_was_valid[4];

	spin_lock_irqsave(&ctx->key_lock, kflags);
	ptk_was_valid = ctx->ptk_slot.valid;
	ctx->ptk_slot.valid = false;
	for (int i = 0; i < 4; i++) {
		gtk_was_valid[i] = ctx->gtk_slots[i].valid;
		ctx->gtk_slots[i].valid = false;
	}
	spin_unlock_irqrestore(&ctx->key_lock, kflags);

	b43ac_wait_tx_submitters(ctx);

	struct ieee80211_hw *hw = ctx->hw;
	if (ctx->started && hw->ops->flush)
		hw->ops->flush(hw, ctx->vif, ~0U, false);

	if (ptk_was_valid && ctx->started) {
		hw->ops->set_key(hw, DISABLE_KEY, ctx->vif,
			ctx->ap_sta_added ? ctx->ap_sta : NULL, &ctx->ptk_slot.u.conf);
	}
	for (int i = 0; i < 4; i++) {
		if (gtk_was_valid[i] && ctx->started) {
			hw->ops->set_key(hw, DISABLE_KEY, ctx->vif, NULL,
				&ctx->gtk_slots[i].u.conf);
		}
	}
}

void b43ac_core_stop(void *handle)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->started)
		return;

	struct ieee80211_hw *hw = ctx->hw;
	b43ac_stop_all_ampdu(ctx);
	b43ac_clear_all_keys(ctx);
	if (ctx->ap_sta_added && ctx->ap_sta && hw->ops->sta_state) {
		hw->ops->sta_state(hw, ctx->vif, ctx->ap_sta,
			IEEE80211_STA_AUTHORIZED, IEEE80211_STA_ASSOC);
		hw->ops->sta_state(hw, ctx->vif, ctx->ap_sta,
			IEEE80211_STA_ASSOC, IEEE80211_STA_NONE);
		hw->ops->sta_state(hw, ctx->vif, ctx->ap_sta,
			IEEE80211_STA_NONE, IEEE80211_STA_NOTEXIST);
		ctx->ap_sta_added = false;
	}
	/* Reject new TX submissions before tearing down rings/queues */
	__atomic_store_n(&ctx->started, false, __ATOMIC_SEQ_CST);
	__atomic_store_n(&ctx->offchannel, false, __ATOMIC_RELEASE);
	__atomic_store_n(&ctx->chan_switching, false, __ATOMIC_RELEASE);
	b43ac_wait_tx_submitters(ctx);
	ctx->need_bss_restore = false;
	if (ctx->vif && hw->ops->remove_interface)
		hw->ops->remove_interface(hw, ctx->vif);
	if (hw->ops->stop)
		hw->ops->stop(hw, false);
	cancel_work_sync(&ctx->tx_drop_work);
	b43ac_drain_tx_drop_queue(ctx);
	__atomic_store_n(&ctx->tx_inflight, 0, __ATOMIC_RELEASE);
}

static int b43ac_chandef_bw_mhz(enum nl80211_chan_width width)
{
	switch (width) {
	case NL80211_CHAN_WIDTH_80:
		return 80;
	case NL80211_CHAN_WIDTH_40:
		return 40;
	default:
		return 20;
	}
}

int b43ac_core_set_channel(void *handle, int freq_mhz, int bw_mhz, int center_freq1_mhz)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops)
		return -ENODEV;

	struct ieee80211_hw *hw = ctx->hw;
	struct ieee80211_channel *ch = ieee80211_get_channel(hw->wiphy, freq_mhz);
	if (!ch) {
		pr_warn("b43ac_core_set_channel: unknown freq %d MHz\n", freq_mhz);
		return -EINVAL;
	}

	enum nl80211_chan_width width = NL80211_CHAN_WIDTH_20_NOHT;
	if (bw_mhz == 80)
		width = NL80211_CHAN_WIDTH_80;
	else if (bw_mhz == 40)
		width = NL80211_CHAN_WIDTH_40;
	else if (bw_mhz == 20)
		width = NL80211_CHAN_WIDTH_20;

	int new_cf1 = center_freq1_mhz ? center_freq1_mhz : freq_mhz;
	int old_freq = hw->conf.chandef.chan ? (int)hw->conf.chandef.chan->center_freq : 0;
	int old_bw = hw->conf.chandef.chan ? b43ac_chandef_bw_mhz(hw->conf.chandef.width) : 0;
	int old_cf1 = hw->conf.chandef.chan ? (int)hw->conf.chandef.center_freq1 : 0;
	bool ch_changed = b43ac_chandef_changed(old_freq, old_bw, old_cf1,
		freq_mhz, b43ac_chandef_bw_mhz(width), new_cf1);
	bool offchannel = (hw->conf.flags & IEEE80211_CONF_OFFCHANNEL) != 0;
	bool paused_for_switch = false;

	if (ctx->started && ch_changed) {
		/*
		 * Pause new TX submissions, wait for any in-progress b43ac_core_tx()
		 * call to finish queueing, and flush all queued/DMA TX frames before
		 * mutating chandef or switching PHY frequency/bandwidth. Otherwise
		 * an 80 MHz VHT descriptor can hit a 20 MHz scan PHY and trigger a
		 * ucode PHY TX fault storm.
		 */
		__atomic_store_n(&ctx->chan_switching, true, __ATOMIC_SEQ_CST);
		paused_for_switch = true;
		b43ac_wait_tx_submitters(ctx);
		if (hw->ops->flush)
			hw->ops->flush(hw, ctx->vif, ~0U, false);
	}

	hw->conf.chandef.chan = ch;
	hw->conf.chandef.width = width;
	hw->conf.chandef.center_freq1 = (u32)new_cf1;
	hw->conf.chandef.center_freq2 = 0;

	if (ctx->vif && b43ac_should_update_oper_chandef(offchannel))
		ctx->vif->bss_conf.chanreq.oper = hw->conf.chandef;

	if (!ctx->started)
		return 0;

	int err = hw->ops->config(hw, -1, IEEE80211_CONF_CHANGE_CHANNEL);
	if (err == 0 && !offchannel) {
		if (ctx->need_bss_restore) {
			ctx->need_bss_restore = false;
			if (ctx->vif && ctx->vif->cfg.assoc && hw->ops->bss_info_changed) {
				u64 changed = BSS_CHANGED_BSSID | BSS_CHANGED_ERP_SLOT |
					BSS_CHANGED_BASIC_RATES;
				hw->ops->bss_info_changed(hw, ctx->vif, &ctx->vif->bss_conf,
					changed);
			}
		}
		__atomic_store_n(&ctx->offchannel, false, __ATOMIC_RELEASE);
	}
	if (paused_for_switch)
		__atomic_store_n(&ctx->chan_switching, false, __ATOMIC_RELEASE);
	return err;
}

void b43ac_core_scan_start(void *handle, const uint8_t mac[6])
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->started || !ctx->vif)
		return;
	__atomic_store_n(&ctx->offchannel, true, __ATOMIC_SEQ_CST);
	b43ac_wait_tx_submitters(ctx);
	if (ctx->hw->ops->flush)
		ctx->hw->ops->flush(ctx->hw, ctx->vif, ~0U, false);
	ctx->hw->conf.flags |= IEEE80211_CONF_OFFCHANNEL;
	if (ctx->hw->ops->sw_scan_start)
		ctx->hw->ops->sw_scan_start(ctx->hw, ctx->vif, mac ? mac : ctx->vif->addr);
	unsigned int total = ctx->rx_filter | FIF_BCN_PRBRESP_PROMISC | FIF_OTHER_BSS;
	if (ctx->hw->ops->configure_filter)
		ctx->hw->ops->configure_filter(ctx->hw, FIF_BCN_PRBRESP_PROMISC | FIF_OTHER_BSS, &total, 0);
}

void b43ac_core_scan_end(void *handle)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->started || !ctx->vif)
		return;
	bool was_offchannel = (ctx->hw->conf.flags & IEEE80211_CONF_OFFCHANNEL) != 0;
	ctx->hw->conf.flags &= ~IEEE80211_CONF_OFFCHANNEL;
	bool need_restore = b43ac_scan_needs_bss_restore(ctx->vif->cfg.assoc, was_offchannel);
	if (ctx->hw->ops->sw_scan_complete)
		ctx->hw->ops->sw_scan_complete(ctx->hw, ctx->vif);
	unsigned int total = ctx->rx_filter;
	if (ctx->hw->ops->configure_filter)
		ctx->hw->ops->configure_filter(ctx->hw, FIF_OTHER_BSS, &total, 0);

	if (need_restore &&
	    !cfg80211_chandef_identical(&ctx->hw->conf.chandef,
		    &ctx->vif->bss_conf.chanreq.oper)) {
		/*
		 * net80211 calls ic_scan_end() before returning to ic_bsschan;
		 * keep offchannel data-TX gating active until set_channel()
		 * finishes tuning back to the operating channel and width.
		 */
		ctx->need_bss_restore = true;
	} else {
		if (need_restore && ctx->hw->ops->bss_info_changed) {
			u64 changed = BSS_CHANGED_BSSID | BSS_CHANGED_ERP_SLOT |
				BSS_CHANGED_BASIC_RATES;
			ctx->hw->ops->bss_info_changed(ctx->hw, ctx->vif,
				&ctx->vif->bss_conf, changed);
		}
		ctx->need_bss_restore = false;
		__atomic_store_n(&ctx->offchannel, false, __ATOMIC_RELEASE);
	}
}

void b43ac_core_set_promisc(void *handle, bool promisc)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->started)
		return;
	if (promisc)
		ctx->rx_filter |= FIF_ALLMULTI | FIF_OTHER_BSS | FIF_BCN_PRBRESP_PROMISC;
	else
		ctx->rx_filter = FIF_BCN_PRBRESP_PROMISC | FIF_ALLMULTI;
	unsigned int total = ctx->rx_filter;
	if (ctx->hw->ops->configure_filter)
		ctx->hw->ops->configure_filter(ctx->hw, ~0U, &total, 0);
}

void b43ac_core_conf_tx(void *handle, uint16_t ac, uint8_t aifs,
	uint16_t cw_min, uint16_t cw_max, uint16_t txop)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->started || !ctx->vif)
		return;
	if (ac >= 4 || !ctx->hw->ops->conf_tx)
		return;
	struct ieee80211_tx_queue_params p;
	memset(&p, 0, sizeof(p));
	p.aifs = aifs;
	p.cw_min = cw_min;
	p.cw_max = cw_max;
	p.txop = txop;
	ctx->hw->ops->conf_tx(ctx->hw, ctx->vif, 0, ac, &p);
}

int b43ac_core_set_key(void *handle, bool set, bool pairwise, uint8_t key_idx,
	const uint8_t *key, size_t key_len, const uint8_t mac[6])
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	(void)mac;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->hw->ops->set_key ||
	    !ctx->started || !ctx->vif)
		return -ENODEV;

	if (!pairwise && key_idx >= 4)
		return -EINVAL;

	struct ieee80211_hw *hw = ctx->hw;
	struct b43ac_hw_key_slot *slot = pairwise ? &ctx->ptk_slot : &ctx->gtk_slots[key_idx];
	struct ieee80211_sta *sta = pairwise ? (ctx->ap_sta_added ? ctx->ap_sta : NULL) : NULL;
	unsigned long kflags;

	if (!set) {
		bool was_valid;
		spin_lock_irqsave(&ctx->key_lock, kflags);
		was_valid = slot->valid;
		slot->valid = false;
		spin_unlock_irqrestore(&ctx->key_lock, kflags);
		if (!was_valid)
			return 0;
		b43ac_wait_tx_submitters(ctx);
		if (hw->ops->flush)
			hw->ops->flush(hw, ctx->vif, ~0U, false);
		return hw->ops->set_key(hw, DISABLE_KEY, ctx->vif, sta, &slot->u.conf);
	}

	if (!key || key_len != 16)
		return -EINVAL;
	if (pairwise && !sta)
		return -ENODEV;

	/* Clear any previous key in this slot first (e.g. GTK/PTK rekey) */
	bool had_prev;
	spin_lock_irqsave(&ctx->key_lock, kflags);
	had_prev = slot->valid;
	slot->valid = false;
	spin_unlock_irqrestore(&ctx->key_lock, kflags);
	if (had_prev) {
		b43ac_wait_tx_submitters(ctx);
		if (hw->ops->flush)
			hw->ops->flush(hw, ctx->vif, ~0U, false);
		hw->ops->set_key(hw, DISABLE_KEY, ctx->vif, sta, &slot->u.conf);
	}

	memset(&slot->u, 0, sizeof(slot->u));
	slot->u.conf.cipher = WLAN_CIPHER_SUITE_CCMP;
	slot->u.conf.icv_len = 8;
	slot->u.conf.iv_len = 8;
	slot->u.conf.keyidx = pairwise ? 0 : (s8)key_idx;
	slot->u.conf.keylen = (u8)key_len;
	slot->u.conf.flags = pairwise ? IEEE80211_KEY_FLAG_PAIRWISE : 0;
	memcpy(slot->u.conf.key, key, key_len);

	int err = hw->ops->set_key(hw, SET_KEY, ctx->vif, sta, &slot->u.conf);
	if (err == 0) {
		spin_lock_irqsave(&ctx->key_lock, kflags);
		slot->pairwise = pairwise;
		slot->valid = true;
		spin_unlock_irqrestore(&ctx->key_lock, kflags);
		pr_info("b43ac: HW CCMP %s key installed (idx=%u hw_idx=%u)\n",
			pairwise ? "PTK" : "GTK", (unsigned int)slot->u.conf.keyidx,
			(unsigned int)slot->u.conf.hw_key_idx);
	} else {
		pr_warn("b43ac: HW CCMP %s key install failed: %d\n",
			pairwise ? "PTK" : "GTK", err);
	}
	return err;
}

int b43ac_core_ampdu_tx(void *handle, bool start, uint8_t tid,
	uint16_t ssn, uint16_t buf_size)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->hw->ops->ampdu_action ||
	    !ctx->started || !ctx->vif || !ctx->ap_sta_added || !ctx->ap_sta)
		return -ENODEV;
	if (tid >= 16)
		return -EINVAL;

	struct ieee80211_hw *hw = ctx->hw;
	struct ieee80211_ampdu_params p;
	memset(&p, 0, sizeof(p));
	p.sta = ctx->ap_sta;
	p.tid = tid;
	p.ssn = ssn;
	p.buf_size = (buf_size > 0 && buf_size <= 64) ? buf_size : 64;

	if (start) {
		p.action = IEEE80211_AMPDU_TX_START;
		int err = hw->ops->ampdu_action(hw, ctx->vif, &p);
		if (err < 0) {
			pr_warn("b43ac: TX A-MPDU START failed on TID %u: %d\n",
				(unsigned int)tid, err);
			return err;
		}
		p.action = IEEE80211_AMPDU_TX_OPERATIONAL;
		err = hw->ops->ampdu_action(hw, ctx->vif, &p);
		if (err < 0) {
			pr_warn("b43ac: TX A-MPDU OPERATIONAL failed on TID %u: %d\n",
				(unsigned int)tid, err);
			p.action = IEEE80211_AMPDU_TX_STOP_FLUSH;
			hw->ops->ampdu_action(hw, ctx->vif, &p);
			return err;
		}
		ctx->ampdu_tx_mask |= (uint16_t)(1U << tid);
		pr_info("b43ac: TX A-MPDU active on TID %u (win=%u ssn=%u)\n",
			(unsigned int)tid, (unsigned int)p.buf_size, (unsigned int)ssn);
		return 0;
	}

	if (!(ctx->ampdu_tx_mask & (1U << tid)))
		return 0;
	ctx->ampdu_tx_mask &= (uint16_t)~(1U << tid);
	p.action = IEEE80211_AMPDU_TX_STOP_FLUSH;
	int err = hw->ops->ampdu_action(hw, ctx->vif, &p);
	pr_info("b43ac: TX A-MPDU stopped on TID %u\n", (unsigned int)tid);
	return err;
}

void b43ac_core_set_assoc(void *handle, const struct b43ac_assoc_params *ap)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->started || !ctx->vif)
		return;

	struct ieee80211_hw *hw = ctx->hw;
	struct ieee80211_vif *vif = ctx->vif;

	if (ap && ap->assoc) {
		/* If roaming directly to a new BSSID/AID while still associated,
		 * tear down the previous STA, keys, and A-MPDU sessions first. */
		if (ctx->ap_sta_added && ctx->ap_sta &&
		    (memcmp(ctx->ap_sta->addr, ap->bssid, ETH_ALEN) != 0 ||
		     ctx->ap_sta->aid != ap->aid)) {
			b43ac_stop_all_ampdu(ctx);
			b43ac_clear_all_keys(ctx);
			if (hw->ops->sta_state) {
				hw->ops->sta_state(hw, vif, ctx->ap_sta,
					IEEE80211_STA_AUTHORIZED, IEEE80211_STA_ASSOC);
				hw->ops->sta_state(hw, vif, ctx->ap_sta,
					IEEE80211_STA_ASSOC, IEEE80211_STA_NONE);
				hw->ops->sta_state(hw, vif, ctx->ap_sta,
					IEEE80211_STA_NONE, IEEE80211_STA_NOTEXIST);
			}
			ctx->ap_sta_added = false;
		}

		ether_addr_copy(vif->cfg.ap_addr, ap->bssid);
		vif->bss_conf.bssid = vif->cfg.ap_addr;
		vif->cfg.assoc = true;
		vif->cfg.aid = ap->aid;
		vif->bss_conf.beacon_int = ap->beacon_int ? ap->beacon_int : 100;
		vif->bss_conf.use_short_slot = ap->short_slot;
		vif->bss_conf.use_short_preamble = ap->short_preamble;
		vif->bss_conf.qos = ap->qos;

		__atomic_store_n(&ctx->rx_total, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->rx_bcn_all, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->rx_bcn_bss, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->rx_bcn_sib, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->rx_bcn_fcs_drop, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->rx_bcn_plcp_drop, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->rx_other_err_drop, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->last_bcn_us, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->last_rx_us, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->last_bcn_rssi, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&ctx->last_rx_rssi, 0, __ATOMIC_RELAXED);

		if (!ctx->ap_sta)
			ctx->ap_sta = kzalloc(sizeof(*ctx->ap_sta) + (size_t)hw->sta_data_size + 16, GFP_KERNEL);
		if (ctx->ap_sta && !ctx->ap_sta_added) {
			memset(ctx->ap_sta, 0, sizeof(*ctx->ap_sta) + (size_t)hw->sta_data_size);
			ether_addr_copy(ctx->ap_sta->addr, ap->bssid);
			ether_addr_copy(ctx->ap_sta->deflink.addr, ap->bssid);
			ctx->ap_sta->aid = ap->aid;
			ctx->ap_sta->wme = ap->qos;
			ctx->ap_sta->deflink.ht_cap.ht_supported = true;
			ctx->ap_sta->deflink.ht_cap.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
				IEEE80211_HT_CAP_SGI_20 | IEEE80211_HT_CAP_SGI_40;
			ctx->ap_sta->deflink.ht_cap.ampdu_factor =
				(ap->ampdu_factor <= IEEE80211_HT_MAX_AMPDU_64K) ?
				ap->ampdu_factor : IEEE80211_HT_MAX_AMPDU_64K;
			ctx->ap_sta->deflink.ht_cap.ampdu_density =
				(ap->ampdu_density <= 7) ? ap->ampdu_density : IEEE80211_HT_MPDU_DENSITY_4;
			ctx->ap_sta->deflink.ht_cap.mcs.rx_mask[0] = 0xff;
			ctx->ap_sta->deflink.ht_cap.mcs.rx_mask[1] = 0xff;
			ctx->ap_sta->deflink.ht_cap.mcs.rx_mask[2] = 0xff;
			ctx->ap_sta->deflink.rx_nss = 3;
			if (ap->is_vht) {
				u16 vht_map = ap->vht_rx_mcs_map
					? ap->vht_rx_mcs_map : b43ac_vht_mcs_map(3);
				u8 peer_nss = b43ac_vht_streams_from_map(vht_map);
				ctx->ap_sta->deflink.vht_cap.vht_supported = true;
				ctx->ap_sta->deflink.vht_cap.cap = ap->vht_cap_info;
				ctx->ap_sta->deflink.vht_cap.vht_mcs.rx_mcs_map = cpu_to_le16(vht_map);
				ctx->ap_sta->deflink.vht_cap.vht_mcs.tx_mcs_map = cpu_to_le16(vht_map);
				if (peer_nss > 0)
					ctx->ap_sta->deflink.rx_nss = peer_nss;
			}
			if (hw->ops->sta_state) {
				hw->ops->sta_state(hw, vif, ctx->ap_sta,
					IEEE80211_STA_NOTEXIST, IEEE80211_STA_NONE);
				hw->ops->sta_state(hw, vif, ctx->ap_sta,
					IEEE80211_STA_NONE, IEEE80211_STA_ASSOC);
				hw->ops->sta_state(hw, vif, ctx->ap_sta,
					IEEE80211_STA_ASSOC, IEEE80211_STA_AUTHORIZED);
			}
			ctx->ap_sta_added = true;
		}
	} else {
		b43ac_stop_all_ampdu(ctx);
		b43ac_clear_all_keys(ctx);
		if (ctx->ap_sta_added && ctx->ap_sta && hw->ops->sta_state) {
			hw->ops->sta_state(hw, vif, ctx->ap_sta,
				IEEE80211_STA_AUTHORIZED, IEEE80211_STA_ASSOC);
			hw->ops->sta_state(hw, vif, ctx->ap_sta,
				IEEE80211_STA_ASSOC, IEEE80211_STA_NONE);
			hw->ops->sta_state(hw, vif, ctx->ap_sta,
				IEEE80211_STA_NONE, IEEE80211_STA_NOTEXIST);
			ctx->ap_sta_added = false;
		}
		eth_zero_addr(vif->cfg.ap_addr);
		vif->bss_conf.bssid = vif->cfg.ap_addr;
		vif->cfg.assoc = false;
		vif->cfg.aid = 0;
		ctx->need_bss_restore = false;
		__atomic_store_n(&ctx->offchannel, false, __ATOMIC_RELEASE);
	}

	u64 changed = BSS_CHANGED_ASSOC | BSS_CHANGED_BSSID |
		BSS_CHANGED_ERP_SLOT | BSS_CHANGED_BEACON_INT | BSS_CHANGED_BASIC_RATES;
	if (hw->ops->bss_info_changed)
		hw->ops->bss_info_changed(hw, vif, &vif->bss_conf, changed);
}

void b43ac_core_get_rx_diag(void *handle, struct b43ac_rx_diag *out)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	out->last_bcn_age_ms = UINT32_MAX;
	out->last_rx_age_ms = UINT32_MAX;
	if (!ctx)
		return;

	int64_t now_us = haiku_system_time_us();
	out->rx_total = __atomic_load_n(&ctx->rx_total, __ATOMIC_RELAXED);
	out->rx_bcn_all = __atomic_load_n(&ctx->rx_bcn_all, __ATOMIC_RELAXED);
	out->rx_bcn_bss = __atomic_load_n(&ctx->rx_bcn_bss, __ATOMIC_RELAXED);
	out->rx_bcn_sib = __atomic_load_n(&ctx->rx_bcn_sib, __ATOMIC_RELAXED);
	out->rx_bcn_fcs_drop = __atomic_load_n(&ctx->rx_bcn_fcs_drop, __ATOMIC_RELAXED);
	out->rx_bcn_plcp_drop = __atomic_load_n(&ctx->rx_bcn_plcp_drop, __ATOMIC_RELAXED);
	out->rx_other_err_drop = __atomic_load_n(&ctx->rx_other_err_drop, __ATOMIC_RELAXED);
	if (ctx->hw) {
		b43_get_rx_hw_diag(ctx->hw, &out->hw_rx_badfcs,
			&out->rx_drop_ftype, &out->rx_drop_dec,
			&out->rx_drop_amsdu, &out->rx_drop_underrun,
			&out->rx_drop_rate, &out->hw_crs_low);
	}
	out->last_bcn_rssi = __atomic_load_n(&ctx->last_bcn_rssi, __ATOMIC_RELAXED);
	out->last_rx_rssi = __atomic_load_n(&ctx->last_rx_rssi, __ATOMIC_RELAXED);
	out->last_bcn_age_ms = b43ac_rx_age_ms(now_us,
		__atomic_load_n(&ctx->last_bcn_us, __ATOMIC_RELAXED));
	out->last_rx_age_ms = b43ac_rx_age_ms(now_us,
		__atomic_load_n(&ctx->last_rx_us, __ATOMIC_RELAXED));
	out->filter_flags = ctx->rx_filter;
	out->offchannel = __atomic_load_n(&ctx->offchannel, __ATOMIC_ACQUIRE);
	if (ctx->hw && ctx->hw->conf.chandef.chan) {
		out->cur_freq = ctx->hw->conf.chandef.chan->center_freq;
		out->cur_bw = (uint16_t)b43ac_chandef_bw_mhz(ctx->hw->conf.chandef.width);
	}
}

bool b43ac_core_tx_paused(void *handle)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx)
		return true;
	return __atomic_load_n(&ctx->chan_switching, __ATOMIC_ACQUIRE) ||
		__atomic_load_n(&ctx->offchannel, __ATOMIC_ACQUIRE);
}

bool b43ac_core_tx_busy(void *handle)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !__atomic_load_n(&ctx->started, __ATOMIC_ACQUIRE))
		return true;
	return __atomic_load_n(&ctx->tx_inflight, __ATOMIC_ACQUIRE) >= B43AC_MAX_TX_INFLIGHT;
}

int b43ac_core_tx(void *handle, const uint8_t *frame, size_t len,
	const struct b43ac_tx_params *txp, void *tx_cookie)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)handle;
	if (!ctx || !ctx->hw || !ctx->hw->ops || !ctx->vif || !txp)
		return -ENETDOWN;

	__atomic_add_fetch(&ctx->tx_submitting, 1, __ATOMIC_ACQ_REL);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	bool started = __atomic_load_n(&ctx->started, __ATOMIC_ACQUIRE);
	bool chan_switching = __atomic_load_n(&ctx->chan_switching, __ATOMIC_ACQUIRE);
	bool offchannel = __atomic_load_n(&ctx->offchannel, __ATOMIC_ACQUIRE);
	if (!b43ac_core_tx_allowed(started, chan_switching, offchannel, txp->is_mgmt)) {
		__atomic_sub_fetch(&ctx->tx_submitting, 1, __ATOMIC_RELEASE);
		return started ? B43AC_ERR_NOBUFS : -ENETDOWN;
	}
	if (!txp->is_mgmt && b43ac_core_tx_busy(handle)) {
		__atomic_sub_fetch(&ctx->tx_submitting, 1, __ATOMIC_RELEASE);
		return B43AC_ERR_NOBUFS;
	}

	/* Snapshot requested hardware CCMP key under key_lock; drop frame rather
	 * than transmitting unencrypted if the key slot is invalid (e.g. rekey). */
	bool has_hw_key = false;
	u8 hw_key_snapshot[sizeof(ctx->ptk_slot.u.raw)];
	if (txp->hw_key_idx >= 0) {
		unsigned long kflags;
		uint8_t gtk_mask = 0;
		bool ptk_valid;
		spin_lock_irqsave(&ctx->key_lock, kflags);
		ptk_valid = ctx->ptk_slot.valid;
		for (int ki = 0; ki < 4; ki++) {
			if (ctx->gtk_slots[ki].valid)
				gtk_mask |= (uint8_t)(1U << (unsigned int)ki);
		}
		if (b43ac_tx_hw_key_allowed(txp->hw_key_idx, ptk_valid, gtk_mask)) {
			const struct b43ac_hw_key_slot *slot =
				(txp->hw_key_idx == B43AC_HW_KEY_PTK)
				? &ctx->ptk_slot : &ctx->gtk_slots[txp->hw_key_idx];
			memcpy(hw_key_snapshot, slot->u.raw, sizeof(hw_key_snapshot));
			has_hw_key = true;
		}
		spin_unlock_irqrestore(&ctx->key_lock, kflags);
		if (!has_hw_key) {
			__atomic_sub_fetch(&ctx->tx_submitting, 1, __ATOMIC_RELEASE);
			return -EACCES;
		}
	}

	struct sk_buff *skb = alloc_skb((unsigned int)len + 64, GFP_ATOMIC);
	if (!skb) {
		__atomic_sub_fetch(&ctx->tx_submitting, 1, __ATOMIC_RELEASE);
		return -ENOMEM;
	}

	skb_reserve(skb, 32);
	skb_put_data(skb, frame, (unsigned int)len);
	skb_set_queue_mapping(skb, txp->ac_queue < 4 ? txp->ac_queue : IEEE80211_AC_BE);
	skb->haiku_cookie = tx_cookie;

	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	memset(info, 0, sizeof(*info));
	info->band = txp->is_5ghz ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	info->hw_queue = skb->queue_mapping;
	info->control.vif = ctx->vif;
	info->control.rts_cts_rate_idx = 0;
	info->flags = IEEE80211_TX_CTL_REQ_TX_STATUS | IEEE80211_TX_CTL_FIRST_FRAGMENT;
	if (txp->no_ack)
		info->flags |= IEEE80211_TX_CTL_NO_ACK;
	if (txp->is_mgmt)
		info->flags |= IEEE80211_TX_CTL_USE_MINRATE;

	/* Point hw_key at the skb's immutable snapshot so concurrent rekeys
	 * cannot mutate key state under a queued frame. */
	if (has_hw_key) {
		BUILD_BUG_ON(sizeof(hw_key_snapshot) > sizeof(skb->hw_key_buf));
		memcpy(skb->hw_key_buf, hw_key_snapshot, sizeof(hw_key_snapshot));
		info->control.hw_key = (struct ieee80211_key_conf *)skb->hw_key_buf;
	}

	uint8_t cur_bw = ctx->hw->conf.chandef.chan
		? (uint8_t)b43ac_chandef_bw_mhz(ctx->hw->conf.chandef.width) : 20U;
	uint8_t tx_bw = b43ac_clamp_tx_bw_mhz(txp->bw_mhz, cur_bw);
	bool tx_sgi = txp->short_gi && (tx_bw == txp->bw_mhz);

	if (txp->is_vht && !txp->is_mgmt) {
		struct b43ac_vht_rate_step chain[B43AC_VHT_MAX_FALLBACKS];
		size_t nsteps = b43ac_build_vht_fallback_chain(
			txp->rate_idx, txp->nss, tx_bw, tx_sgi, chain);
		size_t i;

		if (txp->is_ampdu && !txp->no_ack)
			info->flags |= IEEE80211_TX_CTL_AMPDU;
		if (txp->use_ldpc)
			info->flags |= IEEE80211_TX_CTL_LDPC;

		for (i = 0; i < nsteps && i < IEEE80211_TX_MAX_RATES; i++) {
			u16 rflags = IEEE80211_TX_RC_VHT_MCS;
			if (chain[i].bw_mhz == 80U)
				rflags |= IEEE80211_TX_RC_80_MHZ_WIDTH;
			else if (chain[i].bw_mhz == 40U)
				rflags |= IEEE80211_TX_RC_40_MHZ_WIDTH;
			if (chain[i].short_gi)
				rflags |= IEEE80211_TX_RC_SHORT_GI;
			ieee80211_rate_set_vht(&info->control.rates[i],
				chain[i].mcs, chain[i].nss);
			info->control.rates[i].count = chain[i].count;
			info->control.rates[i].flags = rflags;
		}
		for (; i < IEEE80211_TX_MAX_RATES; i++)
			info->control.rates[i].idx = -1;
	} else if (txp->is_ht && !txp->is_mgmt) {
		if (txp->is_ampdu && !txp->no_ack)
			info->flags |= IEEE80211_TX_CTL_AMPDU;
		if (txp->use_ldpc)
			info->flags |= IEEE80211_TX_CTL_LDPC;
		info->control.rates[0].idx = (s8)(txp->rate_idx <= 23 ? txp->rate_idx : 7);
		info->control.rates[0].count = 4;
		info->control.rates[0].flags = IEEE80211_TX_RC_MCS;
		if (tx_bw == 40U)
			info->control.rates[0].flags |= IEEE80211_TX_RC_40_MHZ_WIDTH;
		if (tx_sgi)
			info->control.rates[0].flags |= IEEE80211_TX_RC_SHORT_GI;
		/* Fallback to MCS 0 (keep all A-MPDU fallback rates HT MCS) */
		info->control.rates[1].idx = 0;
		info->control.rates[1].count = 4;
		info->control.rates[1].flags = IEEE80211_TX_RC_MCS;
		if (txp->is_ampdu) {
			info->control.rates[2].idx = -1;
		} else {
			info->control.rates[2].idx = 0;
			info->control.rates[2].count = 4;
			info->control.rates[3].idx = -1;
		}
	} else {
		struct ieee80211_supported_band *sband = ctx->hw->wiphy->bands[info->band];
		int max_idx = (sband && sband->n_bitrates > 0) ? (sband->n_bitrates - 1) : 0;
		s8 ridx = (s8)(txp->rate_idx <= max_idx ? txp->rate_idx : 0);

		info->control.rates[0].idx = ridx;
		info->control.rates[0].count = 4;
		if (txp->short_preamble && !txp->is_5ghz)
			info->control.rates[0].flags |= IEEE80211_TX_RC_USE_SHORT_PREAMBLE;
		info->control.rates[1].idx = 0; /* fallback to lowest rate (1M or 6M) */
		info->control.rates[1].count = 4;
		info->control.rates[2].idx = -1;
	}

	struct ieee80211_tx_control control = {
		.sta = (ctx->ap_sta_added && !txp->is_mgmt) ? ctx->ap_sta : NULL,
	};

	if (tx_cookie)
		__atomic_add_fetch(&ctx->tx_inflight, 1, __ATOMIC_ACQ_REL);
	ctx->hw->ops->tx(ctx->hw, &control, skb);
	__atomic_sub_fetch(&ctx->tx_submitting, 1, __ATOMIC_RELEASE);
	return 0;
}
