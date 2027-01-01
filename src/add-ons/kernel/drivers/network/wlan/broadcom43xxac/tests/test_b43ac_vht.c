/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for b43ac pure VHT/HT bitrate, MCS map, and band helpers.
 * Build & run with:
 *   cc -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      -I.. test_b43ac_vht.c -o /tmp/test_b43ac_vht && /tmp/test_b43ac_vht
 */
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "b43ac_bridge.h"

static void
test_vht_mcs_map_and_streams(void)
{
	/* 0 streams -> all 8 entries "not supported" (0x3) */
	assert(b43ac_vht_mcs_map(0) == 0xffffU);
	assert(b43ac_vht_streams_from_map(0xffffU) == 0);

	/* 1, 2, 3 streams -> MCS 0-9 (0x2) on active streams, 0x3 elsewhere */
	assert(b43ac_vht_mcs_map(1) == 0xfffeU);
	assert(b43ac_vht_streams_from_map(0xfffeU) == 1);

	assert(b43ac_vht_mcs_map(2) == 0xfffaU);
	assert(b43ac_vht_streams_from_map(0xfffaU) == 2);

	assert(b43ac_vht_mcs_map(3) == 0xffeaU);
	assert(b43ac_vht_streams_from_map(0xffeaU) == 3);

	/* 8 streams and overflow clamping (>8) */
	assert(b43ac_vht_mcs_map(8) == 0xaaaaU);
	assert(b43ac_vht_mcs_map(255) == 0xaaaaU);
	assert(b43ac_vht_streams_from_map(0xaaaaU) == 8);

	/* Mixed AP MCS map (e.g. NSS 1: 0-9, NSS 2: 0-7, NSS 3..8: unsupported) */
	assert(b43ac_vht_streams_from_map(0xfff2U) == 2);
}

static void
test_vht_bitrate_table(void)
{
	/* 80 MHz VHT 1x1, 2x2, 3x3 LGI & SGI (100 kbps units) */
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 0, 1, 80, false) == 293);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 9, 1, 80, false) == 3900);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 9, 1, 80, true) == 4333);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 8, 2, 80, true) == 7800);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 9, 2, 80, true) == 8667);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 9, 3, 80, false) == 11700);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 9, 3, 80, true) == 13000);

	/* 40 MHz VHT & HT */
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 9, 2, 40, true) == 4000);
	assert(b43ac_calc_mcs_bitrate_100kbps(false, 15, 0, 40, false) == 2700);
	assert(b43ac_calc_mcs_bitrate_100kbps(false, 15, 0, 40, true) == 3000);
	assert(b43ac_calc_mcs_bitrate_100kbps(false, 23, 0, 40, true) == 4500);

	/* 20 MHz VHT & HT */
	assert(b43ac_calc_mcs_bitrate_100kbps(false, 7, 0, 20, false) == 650);
	assert(b43ac_calc_mcs_bitrate_100kbps(false, 7, 0, 20, true) == 722);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 8, 1, 20, true) == 867);

	/* Boundary clamping on out-of-range MCS / NSS / unknown BW */
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 99, 0, 80, false) == 3900);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 0, 99, 20, false) == 65 * 8);
	assert(b43ac_calc_mcs_bitrate_100kbps(false, 255, 0, 20, false) == 650 * 4);
	assert(b43ac_calc_mcs_bitrate_100kbps(true, 0, 1, 160, false) == 65);
}

static void
test_band_noise_floor(void)
{
	assert(b43ac_band_noise_dbm(2412) == -87);
	assert(b43ac_band_noise_dbm(2472) == -87);
	assert(b43ac_band_noise_dbm(5180) == -95);
	assert(b43ac_band_noise_dbm(5825) == -95);
}

static void
test_vht_fallback_chain(void)
{
	struct b43ac_vht_rate_step chain[B43AC_VHT_MAX_FALLBACKS];
	size_t n, i;

	/* IEEE 802.11ac forbidden MCS sanitization */
	assert(b43ac_vht_sanitize_mcs(9, 1, 20) == 8);
	assert(b43ac_vht_sanitize_mcs(9, 2, 20) == 8);
	assert(b43ac_vht_sanitize_mcs(9, 3, 20) == 9);
	assert(b43ac_vht_sanitize_mcs(6, 3, 80) == 5);
	assert(b43ac_vht_sanitize_mcs(6, 2, 80) == 6);
	assert(b43ac_vht_sanitize_mcs(99, 1, 80) == 9);

	/* 2x2 VHT80 MCS 9 SGI -> 4 strictly descending steps ending at VHT20 1x1 MCS 0 */
	n = b43ac_build_vht_fallback_chain(9, 2, 80, true, chain);
	assert(n == 4);
	assert(chain[0].mcs == 9 && chain[0].nss == 2 && chain[0].bw_mhz == 80 && chain[0].short_gi);
	assert(chain[1].mcs == 7 && chain[1].nss == 2 && chain[1].bw_mhz == 80 && !chain[1].short_gi);
	assert(chain[2].mcs == 4 && chain[2].nss == 1 && chain[2].bw_mhz == 80 && !chain[2].short_gi);
	assert(chain[3].mcs == 0 && chain[3].nss == 1 && chain[3].bw_mhz == 20 && !chain[3].short_gi);
	for (i = 1; i < n; i++) {
		uint32_t prev = b43ac_calc_mcs_bitrate_100kbps(true,
			chain[i - 1].mcs, chain[i - 1].nss, chain[i - 1].bw_mhz, chain[i - 1].short_gi);
		uint32_t cur = b43ac_calc_mcs_bitrate_100kbps(true,
			chain[i].mcs, chain[i].nss, chain[i].bw_mhz, chain[i].short_gi);
		assert(cur < prev);
	}

	/* 3x3 VHT80 MCS 8 -> step 1 must sanitize forbidden 3SS VHT80 MCS 6 to MCS 5 */
	n = b43ac_build_vht_fallback_chain(8, 3, 80, true, chain);
	assert(n == 4);
	assert(chain[0].mcs == 8 && chain[0].nss == 3 && chain[0].bw_mhz == 80);
	assert(chain[1].mcs == 5 && chain[1].nss == 3 && chain[1].bw_mhz == 80);
	assert(chain[2].mcs == 2 && chain[2].nss == 1 && chain[2].bw_mhz == 80);
	assert(chain[3].mcs == 0 && chain[3].nss == 1 && chain[3].bw_mhz == 20);

	/* Lowest VHT rate -> single entry, no duplicates */
	n = b43ac_build_vht_fallback_chain(0, 1, 20, false, chain);
	assert(n == 1);
	assert(chain[0].mcs == 0 && chain[0].nss == 1 && chain[0].bw_mhz == 20);

	/* 1x1 VHT80 MCS 2 -> 4 steps: 80MHz MCS2 -> 80MHz MCS0 -> 40MHz MCS0 -> 20MHz MCS0 */
	n = b43ac_build_vht_fallback_chain(2, 1, 80, true, chain);
	assert(n == 4);
	assert(chain[0].mcs == 2 && chain[0].nss == 1 && chain[0].bw_mhz == 80);
	assert(chain[1].mcs == 0 && chain[1].nss == 1 && chain[1].bw_mhz == 80);
	assert(chain[2].mcs == 0 && chain[2].nss == 1 && chain[2].bw_mhz == 40);
	assert(chain[3].mcs == 0 && chain[3].nss == 1 && chain[3].bw_mhz == 20);

	/* Exhaustive check across all 180 (mcs, nss, bw, sgi) combinations */
	{
		static const uint8_t bws[3] = { 20, 40, 80 };
		uint8_t mcs, nss, bi, sgi;
		for (bi = 0; bi < 3; bi++) {
			for (nss = 1; nss <= 3; nss++) {
				for (mcs = 0; mcs <= 9; mcs++) {
					for (sgi = 0; sgi <= 1; sgi++) {
						n = b43ac_build_vht_fallback_chain(mcs, nss, bws[bi],
							sgi != 0, chain);
						assert(n >= 1 && n <= B43AC_VHT_MAX_FALLBACKS);
						assert(chain[n - 1].mcs == 0 &&
						       chain[n - 1].nss == 1 &&
						       chain[n - 1].bw_mhz == 20);
						for (i = 0; i < n; i++) {
							/* No forbidden 802.11ac MCS in chain */
							assert(!(chain[i].bw_mhz == 20 &&
							         chain[i].nss <= 2 &&
							         chain[i].mcs == 9));
							assert(!(chain[i].bw_mhz == 80 &&
							         chain[i].nss == 3 &&
							         chain[i].mcs == 6));
							if (i > 0) {
								uint32_t prev = b43ac_calc_mcs_bitrate_100kbps(true,
									chain[i - 1].mcs, chain[i - 1].nss,
									chain[i - 1].bw_mhz, chain[i - 1].short_gi);
								uint32_t cur = b43ac_calc_mcs_bitrate_100kbps(true,
									chain[i].mcs, chain[i].nss,
									chain[i].bw_mhz, chain[i].short_gi);
								assert(cur < prev);
							}
						}
					}
				}
			}
		}
	}
}

static void
test_ratelimit(void)
{
	unsigned long begin = 0;
	int printed = 0, missed = 0;

	/* Disabled interval (<=0) allows all; burst<=0 blocks all */
	assert(b43ac_ratelimit_check(100, 0, 1, &begin, &printed, &missed) == 1);
	assert(b43ac_ratelimit_check(100, -1, 1, &begin, &printed, &missed) == 1);
	assert(b43ac_ratelimit_check(100, 1000, 0, &begin, &printed, &missed) == 0);

	/* Burst=2 over interval=60000 ticks */
	assert(b43ac_ratelimit_check(1000, 60000, 2, &begin, &printed, &missed) == 1);
	assert(b43ac_ratelimit_check(1001, 60000, 2, &begin, &printed, &missed) == 1);
	assert(b43ac_ratelimit_check(1002, 60000, 2, &begin, &printed, &missed) == 0);
	assert(missed == 1);
	/* Still within interval at exact boundary (begin + interval) */
	assert(b43ac_ratelimit_check(61000, 60000, 2, &begin, &printed, &missed) == 0);
	assert(missed == 2);
	/* Past interval -> window resets */
	assert(b43ac_ratelimit_check(61001, 60000, 2, &begin, &printed, &missed) == 1);
	assert(printed == 1 && missed == 0 && begin == 61001UL);

	/* Wrap-around across ULONG_MAX -> 0 */
	begin = 0;
	printed = 0;
	missed = 0;
	assert(b43ac_ratelimit_check(ULONG_MAX - 10UL, 100, 1, &begin, &printed, &missed) == 1);
	assert(b43ac_ratelimit_check(5UL, 100, 1, &begin, &printed, &missed) == 0);
	assert(b43ac_ratelimit_check(100UL, 100, 1, &begin, &printed, &missed) == 1);

	/* Sentinel now == 0 normalizes begin to 1UL so next call doesn't re-init */
	begin = 0;
	printed = 0;
	missed = 0;
	assert(b43ac_ratelimit_check(0UL, 100, 1, &begin, &printed, &missed) == 1);
	assert(begin == 1UL);
	assert(b43ac_ratelimit_check(50UL, 100, 1, &begin, &printed, &missed) == 0);
}

static void
test_tx_status_succeeded(void)
{
	const uint32_t kStatAck = (1U << 9);
	const uint32_t kCtlNoAck = (1U << 2);

	/* Unicast ACKed frame succeeds */
	assert(b43ac_tx_status_succeeded(kStatAck, kStatAck, kCtlNoAck));

	/* Broadcast/multicast/probe frame with NO_ACK succeeds without STAT_ACK */
	assert(b43ac_tx_status_succeeded(kCtlNoAck, kStatAck, kCtlNoAck));

	/* Frame with both bits set succeeds */
	assert(b43ac_tx_status_succeeded(kStatAck | kCtlNoAck, kStatAck, kCtlNoAck));

	/* Unicast frame without ACK fails (must count as TX error) */
	assert(!b43ac_tx_status_succeeded(0U, kStatAck, kCtlNoAck));
	assert(!b43ac_tx_status_succeeded((1U << 0) | (1U << 5), kStatAck, kCtlNoAck));
}

static void
test_rssi_to_net80211(void)
{
	/* Below or at noise floor clamps to 0 */
	assert(b43ac_rssi_to_net80211(-110, -95) == 0);
	assert(b43ac_rssi_to_net80211(-95, -95) == 0);

	/* Normal 5 GHz and 2.4 GHz signals scale in 0.5 dB steps */
	assert(b43ac_rssi_to_net80211(-65, -95) == 60);
	assert(b43ac_rssi_to_net80211(-28, -87) == 118);

	/* Strong close-range 5 GHz must clamp at 127 so int8_t se_rssi never wraps */
	assert(b43ac_rssi_to_net80211(-32, -95) == 126);
	assert(b43ac_rssi_to_net80211(-31, -95) == 127);
	assert(b43ac_rssi_to_net80211(-25, -95) == 127);
	assert(b43ac_rssi_to_net80211(10, -95) == 127);
}

static void
test_offchannel_scan_guards(void)
{
	/* Normal operation (not scanning): never defer */
	assert(!b43ac_should_defer_tx(false, false, true));
	assert(!b43ac_should_defer_tx(false, true, true));
	assert(!b43ac_should_defer_tx(false, false, false));

	/* Scanning: defer non-raw data frames, allow raw/PS-null, mgmt/probes, and EAPOL */
	assert(b43ac_should_defer_tx(true, false, true));
	assert(!b43ac_should_defer_tx(true, true, true));
	assert(!b43ac_should_defer_tx(true, false, false));
	assert(!b43ac_should_defer_tx(true, true, false));

	/* Non-empty sc_txq FIFO ordering: queue normal data, exempt M_EAPOL handshakes */
	assert(b43ac_should_queue_tx_fifo(true, false, false, true));
	assert(!b43ac_should_queue_tx_fifo(true, false, true, true));
	assert(!b43ac_should_queue_tx_fifo(false, false, false, true));
	assert(!b43ac_should_queue_tx_fifo(true, true, false, true));
	assert(!b43ac_should_queue_tx_fifo(true, false, false, false));

	/* Channel passive/DFS flag masks remain distinct */
	assert(B43AC_CHAN_FLAG_NO_IR != 0U);
	assert(B43AC_CHAN_FLAG_RADAR != 0U);
	assert((B43AC_CHAN_FLAG_NO_IR & B43AC_CHAN_FLAG_RADAR) == 0U);

	/* Do not overwrite operating chandef while off-channel scanning */
	assert(b43ac_should_update_oper_chandef(false));
	assert(!b43ac_should_update_oper_chandef(true));

	/* Restore BSS info after scan only when associated and leaving offchannel */
	assert(b43ac_scan_needs_bss_restore(true, true));
	assert(!b43ac_scan_needs_bss_restore(false, true));
	assert(!b43ac_scan_needs_bss_restore(true, false));
	assert(!b43ac_scan_needs_bss_restore(false, false));

	/* Core TX gate: block everything while stopped or during channel switch,
	 * block data while off-channel, allow probes/mgmt while off-channel. */
	assert(!b43ac_core_tx_allowed(false, false, false, false));
	assert(!b43ac_core_tx_allowed(false, false, false, true));
	assert(!b43ac_core_tx_allowed(true, true, false, false));
	assert(!b43ac_core_tx_allowed(true, true, false, true));
	assert(!b43ac_core_tx_allowed(true, true, true, true));
	assert(!b43ac_core_tx_allowed(true, false, true, false));
	assert(b43ac_core_tx_allowed(true, false, true, true));
	assert(b43ac_core_tx_allowed(true, false, false, false));
	assert(b43ac_core_tx_allowed(true, false, false, true));

	/* Channel change detection must catch width changes on the same primary freq
	 * (e.g. ch40 80 MHz -> ch40 20 MHz scan channel) so TX is always flushed. */
	assert(!b43ac_chandef_changed(5200, 80, 5210, 5200, 80, 5210));
	assert(b43ac_chandef_changed(5200, 80, 5210, 5200, 20, 5200));
	assert(b43ac_chandef_changed(5200, 20, 5200, 5200, 80, 5210));
	assert(b43ac_chandef_changed(5200, 20, 5200, 5220, 20, 5220));
	assert(b43ac_chandef_changed(2437, 40, 2447, 2437, 40, 2427));
}

static void
test_tx_key_and_roam_guards(void)
{
	/* Unencrypted / SW-encrypted frames (hw_key_idx < 0) always allowed */
	assert(b43ac_tx_hw_key_allowed(B43AC_HW_KEY_NONE, false, 0));
	assert(b43ac_tx_hw_key_allowed(B43AC_HW_KEY_NONE, true, 0x0f));

	/* PTK frame requires valid PTK slot (must drop during rekey / clear) */
	assert(!b43ac_tx_hw_key_allowed(B43AC_HW_KEY_PTK, false, 0x0f));
	assert(b43ac_tx_hw_key_allowed(B43AC_HW_KEY_PTK, true, 0));

	/* GTK frame requires matching valid GTK slot (0..3) */
	assert(!b43ac_tx_hw_key_allowed(0, true, 0x0e));
	assert(b43ac_tx_hw_key_allowed(0, false, 0x01));
	assert(b43ac_tx_hw_key_allowed(3, false, 0x08));
	assert(!b43ac_tx_hw_key_allowed(3, true, 0x07));

	/* Out-of-range hw_key_idx must be rejected */
	assert(!b43ac_tx_hw_key_allowed(5, true, 0x0f));
	assert(!b43ac_tx_hw_key_allowed(120, true, 0x0f));

	/* Roaming teardown: INIT/SCAN always tear down; leaving RUN for AUTH/ASSOC
	 * must also tear down old ap_sta and keys before re-associating. */
	assert(b43ac_newstate_needs_teardown(false, true, false));
	assert(b43ac_newstate_needs_teardown(true, true, false));
	assert(b43ac_newstate_needs_teardown(true, false, false));  /* RUN -> AUTH/ASSOC */
	assert(!b43ac_newstate_needs_teardown(false, false, false)); /* AUTH -> ASSOC */
	assert(!b43ac_newstate_needs_teardown(false, false, true));  /* ASSOC -> RUN */
	assert(!b43ac_newstate_needs_teardown(true, false, true));   /* RUN -> RUN */
}

static void
test_rx_crypto_and_reg_defaults(void)
{
	/* Hardware-decrypted or unprotected frames pass through */
	assert(!b43ac_rx_drop_undecrypted(false, false, false, false));
	assert(!b43ac_rx_drop_undecrypted(true, true, true, false));

	/* Un-decrypted protected data drops unless SW decrypt is active on key */
	assert(b43ac_rx_drop_undecrypted(true, false, true, false));
	assert(b43ac_rx_drop_undecrypted(true, false, false, false));
	assert(b43ac_rx_drop_undecrypted(true, false, false, true));
	assert(!b43ac_rx_drop_undecrypted(true, false, true, true));

	/* Default conservative regulatory flags for 2G ch12-13 & 5G ch52-144 */
	assert(b43ac_chan_default_reg_flags(1) == 0U);
	assert(b43ac_chan_default_reg_flags(11) == 0U);
	assert(b43ac_chan_default_reg_flags(12) == B43AC_CHAN_FLAG_NO_IR);
	assert(b43ac_chan_default_reg_flags(13) == B43AC_CHAN_FLAG_NO_IR);
	assert(b43ac_chan_default_reg_flags(36) == 0U);
	assert(b43ac_chan_default_reg_flags(48) == 0U);
	assert(b43ac_chan_default_reg_flags(52) ==
		(B43AC_CHAN_FLAG_NO_IR | B43AC_CHAN_FLAG_RADAR));
	assert(b43ac_chan_default_reg_flags(100) ==
		(B43AC_CHAN_FLAG_NO_IR | B43AC_CHAN_FLAG_RADAR));
	assert(b43ac_chan_default_reg_flags(144) ==
		(B43AC_CHAN_FLAG_NO_IR | B43AC_CHAN_FLAG_RADAR));
	assert(b43ac_chan_default_reg_flags(149) == 0U);
}

static void
test_tx_bw_clamping(void)
{
	/* Requested BW must never exceed currently tuned channel BW */
	assert(b43ac_clamp_tx_bw_mhz(80, 80) == 80);
	assert(b43ac_clamp_tx_bw_mhz(40, 80) == 40);
	assert(b43ac_clamp_tx_bw_mhz(20, 80) == 20);

	assert(b43ac_clamp_tx_bw_mhz(80, 40) == 40);
	assert(b43ac_clamp_tx_bw_mhz(40, 40) == 40);
	assert(b43ac_clamp_tx_bw_mhz(20, 40) == 20);

	/* 20 MHz scan channel must clamp 40/80 MHz requests down to 20 MHz */
	assert(b43ac_clamp_tx_bw_mhz(80, 20) == 20);
	assert(b43ac_clamp_tx_bw_mhz(40, 20) == 20);
	assert(b43ac_clamp_tx_bw_mhz(20, 20) == 20);

	/* Invalid/zero values fall back safely to 20 MHz */
	assert(b43ac_clamp_tx_bw_mhz(0, 80) == 20);
	assert(b43ac_clamp_tx_bw_mhz(80, 0) == 20);
	assert(b43ac_clamp_tx_bw_mhz(160, 80) == 20);
}

static void
test_beacon_diag_helpers(void)
{
	uint8_t frame[32];
	const uint8_t bssid[6] = { 0x8c, 0x90, 0x2d, 0xd3, 0xf0, 0x05 };
	const uint8_t other[6] = { 0x8c, 0x90, 0x2d, 0xd3, 0xf0, 0x04 };

	memset(frame, 0, sizeof(frame));
	assert(!b43ac_frame_is_beacon(NULL, 32));
	assert(!b43ac_frame_is_beacon(frame, 23));

	frame[0] = 0x80;
	assert(b43ac_frame_is_beacon(frame, 24));
	assert(b43ac_frame_is_beacon(frame, sizeof(frame)));

	frame[0] = 0x50;
	assert(!b43ac_frame_is_beacon(frame, sizeof(frame)));
	frame[0] = 0x88;
	assert(!b43ac_frame_is_beacon(frame, sizeof(frame)));
	frame[0] = 0xd4;
	assert(!b43ac_frame_is_beacon(frame, sizeof(frame)));

	frame[0] = 0x80;
	memcpy(frame + 16, bssid, 6);
	assert(!b43ac_frame_bssid_eq(NULL, sizeof(frame), bssid));
	assert(!b43ac_frame_bssid_eq(frame, 21, bssid));
	assert(!b43ac_frame_bssid_eq(frame, sizeof(frame), NULL));
	assert(b43ac_frame_bssid_eq(frame, 24, bssid));
	assert(!b43ac_frame_bssid_eq(frame, 24, other));

	/* Sibling virtual SSIDs on the same AP share last 3 bytes (d3:f0:05) */
	const uint8_t sib_guest[6] = { 0x96, 0x90, 0x2d, 0xd3, 0xf0, 0x05 };
	const uint8_t sib_mlo[6] = { 0x9e, 0x90, 0x2d, 0xd3, 0xf0, 0x05 };
	assert(!b43ac_frame_is_sibling_bssid(NULL, sizeof(frame), bssid));
	assert(!b43ac_frame_is_sibling_bssid(frame, 21, bssid));
	assert(!b43ac_frame_is_sibling_bssid(frame, sizeof(frame), NULL));
	/* Exact same BSSID is not a sibling */
	assert(!b43ac_frame_is_sibling_bssid(frame, 24, bssid));
	/* Different AP radio (f0:04 vs f0:05) is not a sibling */
	memcpy(frame + 16, other, 6);
	assert(!b43ac_frame_is_sibling_bssid(frame, 24, bssid));
	/* Virtual SSIDs on same radio (Guest / MLO) are siblings */
	memcpy(frame + 16, sib_guest, 6);
	assert(b43ac_frame_is_sibling_bssid(frame, 24, bssid));
	memcpy(frame + 16, sib_mlo, 6);
	assert(b43ac_frame_is_sibling_bssid(frame, 24, bssid));

	/* 16-bit HW counter wraparound delta */
	assert(b43ac_u16_counter_delta(100, 100) == 0U);
	assert(b43ac_u16_counter_delta(125, 100) == 25U);
	assert(b43ac_u16_counter_delta(5, 65530) == 11U);
	assert(b43ac_u16_counter_delta(0, 65535) == 1U);

	assert(b43ac_rx_age_ms(1000000, 0) == UINT32_MAX);
	assert(b43ac_rx_age_ms(500, 1000) == UINT32_MAX);
	assert(b43ac_rx_age_ms(1500000, 1000000) == 500U);
	assert(b43ac_rx_age_ms(1000000, 1000000) == 0U);
}

static void
test_ampdu_cooldown_and_tx_limits(void)
{
	/* Never exceed the 64-frame 802.11 Block Ack window in hardware TX */
	assert(B43AC_MAX_TX_INFLIGHT > 0 && B43AC_MAX_TX_INFLIGHT <= 64);
	/* Deferred pre-seqno queue must absorb download TCP ACK bursts */
	assert(B43AC_TXQ_MAXLEN >= 256);

	/* Cooldown inactive when unset (0) */
	assert(!b43ac_ampdu_cooldown_active(1000UL, 0UL));
	/* Active before deadline */
	assert(b43ac_ampdu_cooldown_active(1000UL, 1500UL));
	/* Inactive at or after deadline */
	assert(!b43ac_ampdu_cooldown_active(1500UL, 1500UL));
	assert(!b43ac_ampdu_cooldown_active(1501UL, 1500UL));
	/* Unsigned tick wraparound */
	assert(b43ac_ampdu_cooldown_active(ULONG_MAX - 10UL, 5UL));
	assert(!b43ac_ampdu_cooldown_active(5UL, 5UL));
	assert(!b43ac_ampdu_cooldown_active(6UL, 5UL));
}

int
main(void)
{
	test_vht_mcs_map_and_streams();
	test_vht_bitrate_table();
	test_band_noise_floor();
	test_vht_fallback_chain();
	test_ratelimit();
	test_tx_status_succeeded();
	test_rssi_to_net80211();
	test_offchannel_scan_guards();
	test_tx_key_and_roam_guards();
	test_rx_crypto_and_reg_defaults();
	test_tx_bw_clamping();
	test_beacon_diag_helpers();
	test_ampdu_cooldown_and_tx_limits();
	printf("test_b43ac_vht: all tests passed\n");
	return 0;
}
