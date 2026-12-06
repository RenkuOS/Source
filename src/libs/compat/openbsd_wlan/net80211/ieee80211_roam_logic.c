/*
 * Copyright 2026, Michael Spanier.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * Roaming decisions, see ieee80211_roam_logic.h. No kernel headers here,
 * so that the tests in src/tests/libs/compat/openbsd_wlan run on the
 * build host.
 */

#include "ieee80211_roam_logic.h"

/*
 * The RSSI of a frame or of a node on one scale, where higher is better
 * and 0 is none. ni_rssi is unsigned, so negative values wrap there.
 * - mwx reports dBm and leaves max_rssi at 0. Its values are negative,
 *   and wrapped they are still in order: -60 dBm is 196. (wpi has no
 *   max_rssi either, but positive values; it never scans while
 *   associated, so no roaming decision is made from them.)
 * - iwm and iwx clip to max_rssi, but not below 0: what is above max_rssi
 *   is a wrapped negative value. That is an AP below the scale, or a frame
 *   without any energy measured; both count as the weakest signal.
 */
int
ieee80211_roam_level(int rssi, int max_rssi)
{
	int level = rssi & 0xff;

	if (max_rssi != 0 && level > max_rssi)
		return 1;
	return level;
}

static void
ieee80211_roam_ewma_add(struct ieee80211_roam_ewma *ewma, int rssi,
    long long now)
{
	int sample = rssi << IEEE80211_ROAM_AVG_SHIFT;

	/* Nothing for a while: start over, the old value tells nothing. */
	if (ewma->re_value == 0 ||
	    now - ewma->re_stamp >= IEEE80211_ROAM_BEACON_HOLD) {
		ewma->re_value = sample;
		ewma->re_stamp = now;
		return;
	}

	/*
	 * One sample per period, so that a burst of frames does not weigh
	 * more than a quiet second.
	 */
	if (now - ewma->re_stamp < IEEE80211_ROAM_AVG_PERIOD)
		return;

	ewma->re_value += (sample - ewma->re_value) / IEEE80211_ROAM_AVG_WEIGHT;
	if (ewma->re_value <= 0)
		ewma->re_value = 1;
	ewma->re_stamp = now;
}

static int
ieee80211_roam_beacons_missing(const struct ieee80211_roam_avg *avg,
    long long now)
{
	return avg->ra_beacons < IEEE80211_ROAM_BEACON_MIN ||
	    now - avg->ra_beacon.re_stamp >= IEEE80211_ROAM_BEACON_HOLD;
}

static int
ieee80211_roam_data_fresh(const struct ieee80211_roam_avg *avg, long long now)
{
	return avg->ra_data.re_value != 0 &&
	    now - avg->ra_data.re_stamp < IEEE80211_ROAM_BEACON_HOLD;
}

void
ieee80211_roam_avg_add_beacon(struct ieee80211_roam_avg *avg, int rssi,
    long long now)
{
	/* After a gap, count the beacons again, as after the join. */
	if (now - avg->ra_beacon.re_stamp >= IEEE80211_ROAM_BEACON_HOLD)
		avg->ra_beacons = 0;
	ieee80211_roam_ewma_add(&avg->ra_beacon, rssi, now);
	if (avg->ra_beacons < IEEE80211_ROAM_BEACON_MIN)
		avg->ra_beacons++;
	avg->ra_use_data = ieee80211_roam_beacons_missing(avg, now) &&
	    ieee80211_roam_data_fresh(avg, now);
}

void
ieee80211_roam_avg_add_data(struct ieee80211_roam_avg *avg, int rssi,
    long long now)
{
	ieee80211_roam_ewma_add(&avg->ra_data, rssi, now);
	if (ieee80211_roam_beacons_missing(avg, now))
		avg->ra_use_data = 1;
}

int
ieee80211_roam_avg_get(const struct ieee80211_roam_avg *avg)
{
	const struct ieee80211_roam_ewma *ewma = &avg->ra_beacon;

	if (avg->ra_use_data || ewma->re_value == 0)
		ewma = &avg->ra_data;
	if (ewma->re_value == 0)
		return 0;
	return (ewma->re_value + (1 << (IEEE80211_ROAM_AVG_SHIFT - 1))) >>
	    IEEE80211_ROAM_AVG_SHIFT;
}

static int
ieee80211_roam_lost(const struct ieee80211_roam_params *rp, int cur)
{
	return cur < rp->rp_lost_thres;
}

static int
ieee80211_roam_weak(const struct ieee80211_roam_params *rp, int cur)
{
	return cur < rp->rp_weak_thres;
}

int
ieee80211_roam_should_switch(const struct ieee80211_roam_params *rp,
    struct ieee80211_roam_state *rs, int cur, int cand, unsigned id,
    long long now)
{
	int fast;

	/* No other AP in this scan: nothing to confirm next time. */
	if (cand <= 0 || id == 0) {
		rs->rs_cand = 0;
		return 0;
	}

	/*
	 * The current AP is practically gone: take at once one that is
	 * not, and a bit stronger. Not one as weak, that would only start
	 * a hectic hopping between weak APs.
	 */
	if (ieee80211_roam_lost(rp, cur)) {
		rs->rs_cand = 0;
		return !ieee80211_roam_lost(rp, cand) &&
		    cand >= cur + rp->rp_hysteresis / 2;
	}

	if (cand < cur + rp->rp_hysteresis) {
		rs->rs_cand = 0;
		return 0;
	}

	/*
	 * The current AP is weak and the candidate far stronger: one scan
	 * is enough, also within the dwell time. For a good current AP a
	 * single outlier beacon must not cause a switch.
	 */
	fast = ieee80211_roam_weak(rp, cur) &&
	    cand >= cur + rp->rp_hyst_fast;
	if (fast) {
		rs->rs_cand = 0;
		return 1;
	}
	if (now - rs->rs_last_join < rp->rp_dwell) {
		rs->rs_cand = 0;
		return 0;
	}
	/* Far more than an outlier beacon gives: no need to confirm. */
	if (rs->rs_cand == id || cand >= cur + 2 * rp->rp_hyst_fast) {
		rs->rs_cand = 0;
		return 1;
	}

	/* Better in this scan; confirm with the next one, soon. */
	rs->rs_cand = id;
	rs->rs_scan_gap = 0;
	return 0;
}

void
ieee80211_roam_joined(const struct ieee80211_roam_params *rp,
    struct ieee80211_roam_state *rs, long long now)
{
	rs->rs_last_join = now;
	rs->rs_cand = 0;
	rs->rs_retry = 0;
	rs->rs_unanswered = 0;
	/* The join saw the APs around: count the gap from here. */
	rs->rs_last_scan = now;
	/*
	 * Do not start over with frequent scans: a switch between APs
	 * of similar strength would then soon be followed by the next.
	 */
	rs->rs_scan_gap /= 2;
}

int
ieee80211_roam_should_scan(const struct ieee80211_roam_params *rp,
    struct ieee80211_roam_state *rs, int cur, long long now)
{
	int gap;

	if (cur == 0)
		return 0;

	if (cur >= rp->rp_scan_thres) {
		/*
		 * Good enough. Forget the backoff only when clearly above
		 * the threshold, so that a signal right at it does not
		 * bring back frequent scans.
		 */
		if (cur >= rp->rp_scan_thres + rp->rp_hysteresis / 2)
			rs->rs_scan_gap = 0;
		rs->rs_retry = 0;
		return 0;
	}

	if (rs->rs_retry != 0) {
		/* The last request did not start a scan: try again soon. */
		if (now < rs->rs_retry)
			return 0;
		gap = 0;
	} else if (ieee80211_roam_weak(rp, cur)) {
		/*
		 * Weak or lost: look around often, even right after a
		 * switch. While the signal stays put (standing in a room
		 * where all APs are weak), at most every rp_scan_still:
		 * every scan costs throughput.
		 */
		gap = ieee80211_roam_lost(rp, cur) ? rp->rp_scan_lost :
		    rp->rp_scan_weak;
		if (cur > rs->rs_scan_rssi - rp->rp_hysteresis / 2 &&
		    rs->rs_scan_gap > gap)
			gap = rs->rs_scan_gap < rp->rp_scan_still ?
			    rs->rs_scan_gap : rp->rp_scan_still;
	} else {
		if (now - rs->rs_last_join < rp->rp_dwell)
			return 0;
		/* The signal is falling: we are moving, look again soon. */
		if (cur <= rs->rs_scan_rssi - rp->rp_hysteresis / 2)
			rs->rs_scan_gap = 0;
		gap = rs->rs_scan_gap;
		if (gap < rp->rp_scan_min)
			gap = rp->rp_scan_min;
	}

	if (rs->rs_last_scan != 0 && now - rs->rs_last_scan < gap)
		return 0;

	rs->rs_retry = 0;
	rs->rs_last_scan = now;
	rs->rs_scan_rssi = cur;
	return 1;
}

void
ieee80211_roam_scan_done(const struct ieee80211_roam_params *rp,
    struct ieee80211_roam_state *rs)
{
	/* Nothing better found: wait longer next time. */
	if (rs->rs_scan_gap < rp->rp_scan_min)
		rs->rs_scan_gap = rp->rp_scan_min;
	else if (rs->rs_scan_gap < rp->rp_scan_max / 2)
		rs->rs_scan_gap *= 2;
	else
		rs->rs_scan_gap = rp->rp_scan_max;
}

void
ieee80211_roam_scan_refused(struct ieee80211_roam_state *rs, long long now)
{
	rs->rs_retry = now + IEEE80211_ROAM_RETRY;
}

/* unanswered: the AP did not answer a probe when the scan began. */
void
ieee80211_roam_scan_begun(struct ieee80211_roam_state *rs, int unanswered)
{
	rs->rs_unanswered = unanswered;
}

/*
 * A scan takes seconds (about 11 s on the iwm): count the gap from its
 * end, or the next one would follow at once.
 */
void
ieee80211_roam_scan_ended(struct ieee80211_roam_state *rs, long long now)
{
	rs->rs_last_scan = now;
}

/*
 * The current AP is missing from a scan. Its beacons are easily missed
 * when it is weak: stay if frames came since the join, unless it did not
 * answer when the scan began.
 */
int
ieee80211_roam_keep_unseen(const struct ieee80211_roam_state *rs, int cur)
{
	return cur != 0 && !rs->rs_unanswered;
}
