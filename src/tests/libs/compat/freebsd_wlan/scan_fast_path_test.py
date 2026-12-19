#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify freebsd_wlan fast-scan ordering, preferred/hint channel promotion,
active-vs-passive default maxdwell, fresh NOJOIN cache matching, and which
scans a scan-only request may reuse."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[5])

sta_source = (root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_scan_sta.c').read_text()
sta_order = sta_source[
    sta_source.index('#ifdef __HAIKU__\nstatic int\nscanlist_is_5ghz('):
    sta_source.index('/*\n * Start a station-mode scan')
]
match_start = sta_source.index('static int\nsta_has_fresh_match(')
sta_match = sta_source[match_start:sta_source.index('\n}\n', match_start) + 3]

sw_source = (root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_scan_sw.c').read_text()
assert 'ISCAN_DEFAULT_MAXDWELL' in sw_source
assert 'ISCAN_CACHE_REUSED' in sw_source
assert 'ic->ic_lastscan != 0' in sw_source
reuse_start = sw_source.index('static int\nscan_only_reuse(')
note_start = sw_source.index('static void\nscan_note_result(', reuse_start)
sw_reuse = sw_source[reuse_start:sw_source.index('\n}\n', note_start) + 3]
dwell_snippet = sw_source[
    sw_source.index('\tmaxdwell = ss->ss_maxdwell;'):
    sw_source.index('\t/*\n\t * Watch for truncation')
]

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define __HAIKU__ 1
#define IEEE80211_SCAN_MAX 256
#define IEEE80211_NWID_LEN 32
#define IEEE80211_SCAN_MAX_SSID 1
#define STA_PURGE_SCANS 2
#define IEEE80211_CHAN_ANYC ((struct ieee80211_channel *)0xffff)
#define IEEE80211_CHAN_5GHZ 0x00000100
#define IEEE80211_CHAN_PASSIVE 0x00000200
#define IEEE80211_CHAN_DFS 0x00010000
#define IEEE80211_IS_CHAN_5GHZ(c) (((c)->ic_flags & IEEE80211_CHAN_5GHZ) != 0)
#define IEEE80211_SCAN_ACTIVE 0x0002
#define IEEE80211_SCAN_NOBCAST 0x0020
#define IEEE80211_SCAN_NOJOIN 0x0040
#define IEEE80211_SCAN_CHKCACHE 0x0400
#define IEEE80211_SCAN_GOTPICK 0x1000
#define IEEE80211_SCAN_HINT_ACTIVE 0x0001
#define IEEE80211_CAPINFO_ESS 0x0001
#define ISCAN_INTERRUPT 0x0004
#define ISCAN_CANCEL 0x0008
#define ISCAN_PAUSE (ISCAN_INTERRUPT | ISCAN_CANCEL)
#define ISCAN_DEFAULT_MAXDWELL 0x0040
#define ISCAN_CACHE_REUSED 0x0080
#define ISCAN_FULL 0x0100
#define ISCAN_PARTIAL 0x0200
typedef unsigned int u_int;
static int hz = 1000;
static int ticks = 0;

enum ieee80211_phymode {
	IEEE80211_MODE_AUTO = 0, IEEE80211_MODE_11A, IEEE80211_MODE_11B,
	IEEE80211_MODE_11G, IEEE80211_MODE_TURBO_A, IEEE80211_MODE_TURBO_G,
	IEEE80211_MODE_STURBO_A, IEEE80211_MODE_11NA, IEEE80211_MODE_11NG,
	IEEE80211_MODE_VHT_5GHZ, IEEE80211_MODE_VHT_2GHZ,
};

struct ieee80211_channel { uint16_t ic_freq; uint32_t ic_flags; };
struct scanlist { uint16_t mode; uint16_t count; const uint16_t *list; };
struct ieee80211_scan_ssid { int len; uint8_t ssid[IEEE80211_NWID_LEN]; };
struct ieee80211_scan_entry {
	uint8_t se_ssid[2 + IEEE80211_NWID_LEN];
	uint16_t se_capinfo;
};
struct sta_entry { struct ieee80211_scan_entry base; uint8_t se_notseen; struct sta_entry *next; };
struct sta_table { struct sta_entry *head; int locked; };

struct ieee80211_scan_state {
	struct sta_table *ss_priv;
	struct ieee80211vap *ss_vap;
	struct ieee80211_channel *ss_chans[IEEE80211_SCAN_MAX];
	int ss_next, ss_last, ss_flags, ss_nssid;
	struct ieee80211_scan_ssid ss_ssid[IEEE80211_SCAN_MAX_SSID];
	unsigned long ss_mindwell, ss_maxdwell;
};
struct scan_state { struct ieee80211_scan_state base; unsigned ss_iflags; int ss_resulttime; };
struct ieee80211com {
	struct ieee80211_channel ic_channels[64];
	int ic_nchans;
	struct ieee80211_channel *ic_bsschan, *ic_curchan;
};
struct ieee80211vap {
	struct ieee80211com *iv_ic;
	enum ieee80211_phymode iv_des_mode;
	int iv_flags;
	uint16_t iv_scan_hint_freq;
	uint16_t iv_scan_hint_flags;
	uint8_t iv_scan_hint_ssid_len;
	uint8_t iv_scan_hint_ssid[IEEE80211_NWID_LEN];
};

#define IEEE80211_SCAN_TABLE_LOCK(st) do { assert(!(st)->locked); (st)->locked = 1; } while (0)
#define IEEE80211_SCAN_TABLE_UNLOCK(st) do { assert((st)->locked); (st)->locked = 0; } while (0)
#define TAILQ_FOREACH(var, headptr, field) for ((var) = *(headptr); (var) != NULL; (var) = (var)->next)
#define st_entry head

static unsigned long msecs_to_ticks(unsigned long ms) { return ms; }

static int match_id(const uint8_t *ie, const uint8_t *val, int len)
{
	return (ie[1] == len && memcmp(ie + 2, val, len) == 0);
}

static int match_ssid(const uint8_t *ie, int nssid, const struct ieee80211_scan_ssid ssids[])
{
	for (int i = 0; i < nssid; i++)
		if (ie[1] == ssids[i].len && memcmp(ie + 2, ssids[i].ssid, ssids[i].len) == 0)
			return 1;
	return 0;
}

static void add_channels(struct ieee80211vap *vap, struct ieee80211_scan_state *ss,
	enum ieee80211_phymode mode, const uint16_t freq[], int nfreq)
{
	struct ieee80211com *ic = vap->iv_ic;
	(void)mode;
	for (int i = 0; i < nfreq && ss->ss_last < IEEE80211_SCAN_MAX; i++)
		for (int j = 0; j < ic->ic_nchans; j++)
			if (ic->ic_channels[j].ic_freq == freq[i]) {
				ss->ss_chans[ss->ss_last++] = &ic->ic_channels[j];
				break;
			}
}

static int checktable(const struct scanlist *scan, const struct ieee80211_channel *c)
{
	for (; scan->list != NULL; scan++)
		for (int i = 0; i < scan->count; i++)
			if (scan->list[i] == c->ic_freq)
				return 1;
	return 0;
}

static void sweepchannels(struct ieee80211_scan_state *ss, struct ieee80211vap *vap,
	const struct scanlist table[])
{
	struct ieee80211com *ic = vap->iv_ic;
	for (int i = 0; i < ic->ic_nchans && ss->ss_last < IEEE80211_SCAN_MAX; i++)
		if (!checktable(table, &ic->ic_channels[i]))
			ss->ss_chans[ss->ss_last++] = &ic->ic_channels[i];
}
'''

checks = f'''
static unsigned long compute_dwell(unsigned iflags, int ss_flags, uint32_t chan_flags,
	unsigned long mindwell, unsigned long ss_maxdwell)
{{
	struct scan_state st;
	struct ieee80211_scan_state *ss = &st.base;
	struct scan_state *ss_priv = &st;
	struct ieee80211_channel c = {{ 5200, chan_flags }}, *chan = &c;
	unsigned long maxdwell;
	memset(&st, 0, sizeof(st));
	st.ss_iflags = iflags;
	ss->ss_flags = ss_flags;
	ss->ss_mindwell = mindwell;
	ss->ss_maxdwell = ss_maxdwell;
{dwell_snippet}
	return maxdwell;
}}

static int count_band_switches(const struct ieee80211_scan_state *ss)
{{
	int n = 0;
	for (int i = 1; i < ss->ss_last; i++)
		if (IEEE80211_IS_CHAN_5GHZ(ss->ss_chans[i]) != IEEE80211_IS_CHAN_5GHZ(ss->ss_chans[i - 1]))
			n++;
	return n;
}}

static void assert_unique_all(const struct ieee80211_scan_state *ss, int expected)
{{
	assert(ss->ss_last == expected);
	for (int i = 0; i < ss->ss_last; i++)
		for (int j = i + 1; j < ss->ss_last; j++)
			assert(ss->ss_chans[i]->ic_freq != ss->ss_chans[j]->ic_freq);
}}

static void set_ie_ssid(uint8_t ie[2 + IEEE80211_NWID_LEN], const char *name)
{{
	size_t len = strlen(name);
	ie[0] = 0; ie[1] = (uint8_t)len; memcpy(ie + 2, name, len);
}}

int main(void)
{{
	static const uint16_t f2[] = {{ 2412,2417,2422,2427,2432,2437,2442,2447,2452,2457,2462,2467,2472 }};
	static const uint16_t f5[] = {{ 5180,5200,5220,5240,5260,5280,5300,5320,5500,5520,5540,5560,5580,5600,5620,5640,5660,5680,5700,5720,5745,5765,5785,5805,5825 }};
	struct ieee80211com ic;
	struct ieee80211vap vap;
	struct ieee80211_scan_state ss;
	struct ieee80211_channel ch40 = {{ 5200, IEEE80211_CHAN_5GHZ }}, ch6 = {{ 2437, 0 }}, ch149 = {{ 5745, IEEE80211_CHAN_5GHZ }};

	memset(&ic, 0, sizeof(ic));
	memset(&vap, 0, sizeof(vap));
	for (size_t i = 0; i < sizeof(f2)/sizeof(f2[0]); i++) ic.ic_channels[ic.ic_nchans++] = (struct ieee80211_channel){{ f2[i], 0 }};
	for (size_t i = 0; i < sizeof(f5)/sizeof(f5[0]); i++) ic.ic_channels[ic.ic_nchans++] = (struct ieee80211_channel){{ f5[i], IEEE80211_CHAN_5GHZ }};
	vap.iv_ic = &ic;
	vap.iv_des_mode = IEEE80211_MODE_AUTO;

	/* 1. Preferred 5 GHz BSS channel first, non-DFS before DFS, 1 band switch */
	ic.ic_bsschan = ic.ic_curchan = &ch40;
	makescanlist(&ss, &vap, staScanTable);
	assert_unique_all(&ss, ic.ic_nchans);
	assert(ss.ss_chans[0]->ic_freq == 5200 && ss.ss_chans[1]->ic_freq == 5180);
	assert(ss.ss_chans[4]->ic_freq == 5745 && count_band_switches(&ss) == 1);

	/* 2. Preferred 2.4 GHz BSS channel first, 1 band switch */
	ic.ic_bsschan = ic.ic_curchan = &ch6;
	makescanlist(&ss, &vap, staScanTable);
	assert_unique_all(&ss, ic.ic_nchans);
	assert(ss.ss_chans[0]->ic_freq == 2437 && count_band_switches(&ss) == 1);

	/* 3. Fallback to ic_curchan and boot hint override */
	ic.ic_bsschan = IEEE80211_CHAN_ANYC; ic.ic_curchan = &ch149;
	makescanlist(&ss, &vap, staScanTable);
	assert(ss.ss_chans[0]->ic_freq == 5745 && count_band_switches(&ss) == 1);
	ic.ic_curchan = &ch6; vap.iv_scan_hint_freq = 5200;
	makescanlist(&ss, &vap, staScanTable);
	assert(ss.ss_chans[0]->ic_freq == 5200 && count_band_switches(&ss) == 1);
	ic.ic_curchan = IEEE80211_CHAN_ANYC; vap.iv_scan_hint_freq = 0;
	makescanlist(&ss, &vap, staScanTable);
	assert(ss.ss_chans[0]->ic_freq == 2412 && count_band_switches(&ss) == 1);

	/* 4. Active vs passive/DFS/custom maxdwell */
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE, IEEE80211_CHAN_5GHZ, 20, 200) == 60);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE, IEEE80211_CHAN_5GHZ | IEEE80211_CHAN_PASSIVE, 20, 200) == 200);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE, IEEE80211_CHAN_5GHZ | IEEE80211_CHAN_DFS, 20, 200) == 200);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, 0, IEEE80211_CHAN_5GHZ, 20, 200) == 200);
	assert(compute_dwell(0, IEEE80211_SCAN_ACTIVE, IEEE80211_CHAN_5GHZ, 20, 200) == 200);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE, IEEE80211_CHAN_5GHZ, 90, 200) == 90);

	/* 5. Fresh NOJOIN cache match & hinted-SSID match (without ss_ssid) */
	struct sta_table st = {{ NULL, 0 }};
	struct sta_entry e1, e2;
	memset(&ss, 0, sizeof(ss)); memset(&vap, 0, sizeof(vap));
	memset(&e1, 0, sizeof(e1)); memset(&e2, 0, sizeof(e2));
	ss.ss_priv = &st;
	ss.ss_vap = &vap;
	e1.base.se_capinfo = IEEE80211_CAPINFO_ESS;
	e2.base.se_capinfo = IEEE80211_CAPINFO_ESS;
	assert(sta_has_fresh_match(&ss) == 0 && !st.locked);
	set_ie_ssid(e1.base.se_ssid, "HomeWiFi"); e1.se_notseen = STA_PURGE_SCANS; st.head = &e1;
	assert(sta_has_fresh_match(&ss) == 0 && !st.locked);
	/* one scan old is not a result of the last scan */
	e1.se_notseen = 1;
	assert(sta_has_fresh_match(&ss) == 0 && !st.locked);
	e1.se_notseen = 0;
	assert(sta_has_fresh_match(&ss) == 1 && !st.locked);
	/* Active hint checks iv_scan_hint_ssid even when ss_nssid == 0 */
	vap.iv_scan_hint_flags = IEEE80211_SCAN_HINT_ACTIVE;
	vap.iv_scan_hint_ssid_len = 8;
	memcpy(vap.iv_scan_hint_ssid, "MyRouter", 8);
	assert(sta_has_fresh_match(&ss) == 0 && !st.locked);
	/* CHKCACHE ignores hint and honors ss_nssid / ss_ssid */
	ss.ss_flags = IEEE80211_SCAN_CHKCACHE;
	assert(sta_has_fresh_match(&ss) == 1 && !st.locked);
	ss.ss_flags = 0;
	ss.ss_nssid = 1; ss.ss_ssid[0].len = 8; memcpy(ss.ss_ssid[0].ssid, "HomeWiFi", 8);
	assert(sta_has_fresh_match(&ss) == 0 && !st.locked);
	vap.iv_scan_hint_flags = 0;
	assert(sta_has_fresh_match(&ss) == 1 && !st.locked);
	ss.ss_ssid[0].len = 10; memcpy(ss.ss_ssid[0].ssid, "HiddenCorp", 10);
	assert(sta_has_fresh_match(&ss) == 0 && !st.locked);
	set_ie_ssid(e2.base.se_ssid, "HiddenCorp"); e1.next = &e2;
	assert(sta_has_fresh_match(&ss) == 1 && !st.locked);

	/* 6. Only a full, uncancelled scan or one that stopped on its SSID is
	 *    reused by a scan-only request, once and for 5 s at most */
	struct scan_state priv;
	int lastscan;
	u_int valid;
	memset(&priv, 0, sizeof(priv));
	ticks = 7000;
	priv.base.ss_last = 10;

	/* stopped on its pick after 2 of 10 channels: partial, not full */
	priv.base.ss_next = 2;
	priv.base.ss_flags = IEEE80211_SCAN_NOJOIN | IEEE80211_SCAN_GOTPICK;
	scan_note_result(&priv.base, &priv);
	assert(priv.ss_iflags == ISCAN_PARTIAL && priv.ss_resulttime == 7000);
	lastscan = -1; valid = 60000;
	/* Wildcard scan (nssid == 0) must not reuse a partial scan; SSID scan may */
	assert(scan_only_reuse(priv.ss_iflags, 0, priv.ss_resulttime, &lastscan, &valid) == 0);
	assert(scan_only_reuse(priv.ss_iflags, 1, priv.ss_resulttime, &lastscan, &valid) == 1);
	assert(lastscan == 7000 && valid == 5000);
	valid = 3000;
	assert(scan_only_reuse(priv.ss_iflags, 1, priv.ss_resulttime, &lastscan, &valid) == 1 && valid == 3000);
	assert(scan_only_reuse(priv.ss_iflags | ISCAN_CACHE_REUSED, 1, 7000, &lastscan, &valid) == 0);

	/* a join scan that stopped on its pick is nothing to reuse */
	priv.base.ss_flags = IEEE80211_SCAN_GOTPICK;
	scan_note_result(&priv.base, &priv);
	assert(priv.ss_iflags == 0);
	assert(scan_only_reuse(priv.ss_iflags, 1, priv.ss_resulttime, &lastscan, &valid) == 0);

	/* cancelled or interrupted, even on the last channel */
	priv.base.ss_next = 10; priv.base.ss_flags = IEEE80211_SCAN_NOJOIN;
	priv.ss_iflags = ISCAN_CANCEL | ISCAN_FULL | ISCAN_CACHE_REUSED;
	scan_note_result(&priv.base, &priv);
	assert(priv.ss_iflags == ISCAN_CANCEL);
	priv.ss_iflags = ISCAN_INTERRUPT;
	scan_note_result(&priv.base, &priv);
	assert(priv.ss_iflags == ISCAN_INTERRUPT);
	assert(scan_only_reuse(priv.ss_iflags, 1, priv.ss_resulttime, &lastscan, &valid) == 0);

	/* truncated by its duration */
	priv.ss_iflags = 0; priv.base.ss_next = 9;
	scan_note_result(&priv.base, &priv);
	assert(priv.ss_iflags == 0);

	/* every channel: full, and a new result may be reused again */
	priv.ss_iflags = ISCAN_CACHE_REUSED; priv.base.ss_next = 10; ticks = 9000;
	scan_note_result(&priv.base, &priv);
	assert(priv.ss_iflags == ISCAN_FULL && priv.ss_resulttime == 9000);
	assert(scan_only_reuse(priv.ss_iflags, 0, priv.ss_resulttime, &lastscan, &valid) == 1 && lastscan == 9000);

	/* every channel, but with directed probes only */
	priv.base.ss_flags = IEEE80211_SCAN_NOJOIN | IEEE80211_SCAN_NOBCAST;
	scan_note_result(&priv.base, &priv);
	assert(priv.ss_iflags == 0);

	puts("PASS fast scan order, active dwell, fresh cache and scan reuse");
	return 0;
}}
'''

with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'scan_fast_path.c'
    c.write_text(fixture + sta_order + sta_match + sw_reuse + checks)
    exe = c.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
        '-Wno-unused-function', '-fsanitize=address,undefined', str(c), '-o',
        str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    # Verify scan_end_policy extracted from ieee80211_scan_sw.c preserves
    # NOJOIN when iv_des_nssid == 0 and restores desired join policy when > 0.
    policy_start = sw_source.index('static int\nscan_end_policy(')
    policy_src = sw_source[policy_start:sw_source.index('\n}\n', policy_start) + 3]
    c_policy = Path(directory) / 'scan_end_policy.c'
    c_policy.write_text(r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>

#define IEEE80211_NWID_LEN 32
#define IEEE80211_SCAN_NOJOIN 0x0040
#define IEEE80211_SCAN_ONCE 0x0080
#define IEEE80211_SCAN_PICK1ST 0x0008
#define IEEE80211_SCAN_HINT_ACTIVE 0x0001
#define IEEE80211_SCAN_HINT_NOJOIN 0x0002
#define IEEE80211_SCAN_HINT_ONCE 0x0004

struct ieee80211_scan_ssid { int len; uint8_t ssid[IEEE80211_NWID_LEN]; };
struct ieee80211vap;
struct ieee80211_scan_state;
struct ieee80211_scan_ops {
	int (*scan_end)(struct ieee80211_scan_state *, struct ieee80211vap *);
};
struct ieee80211_scan_state {
	const struct ieee80211_scan_ops *ss_ops;
	int ss_flags;
	int ss_nssid;
	struct ieee80211_scan_ssid ss_ssid[1];
};
struct ieee80211vap {
	uint16_t iv_scan_hint_flags;
	uint16_t iv_scan_hint_freq;
	uint8_t iv_scan_hint_ssid_len;
	int iv_des_nssid;
	struct ieee80211_scan_ssid iv_des_ssid[1];
};

static void ieee80211_scan_copy_ssid(struct ieee80211vap *vap,
	struct ieee80211_scan_state *ss, int nssid,
	const struct ieee80211_scan_ssid ssids[])
{
	(void)vap;
	ss->ss_nssid = nssid;
	if (nssid > 0)
		ss->ss_ssid[0] = ssids[0];
}

static int mock_calls = 0;
static int mock_scan_end(struct ieee80211_scan_state *ss,
	struct ieee80211vap *vap)
{
	(void)ss;
	(void)vap;
	mock_calls++;
	return mock_calls >= 2 ? 1 : 0;
}
''' + policy_src + r'''
int main(void)
{
	struct ieee80211_scan_ops ops = { mock_scan_end };
	struct ieee80211_scan_state ss;
	struct ieee80211vap vap;

	/* No desired SSID: NOJOIN must remain set even if HINT_NOJOIN was set */
	memset(&ss, 0, sizeof(ss));
	memset(&vap, 0, sizeof(vap));
	ss.ss_ops = &ops;
	ss.ss_flags = IEEE80211_SCAN_PICK1ST | IEEE80211_SCAN_NOJOIN | IEEE80211_SCAN_ONCE;
	vap.iv_scan_hint_flags = IEEE80211_SCAN_HINT_ACTIVE | IEEE80211_SCAN_HINT_NOJOIN | IEEE80211_SCAN_HINT_ONCE;
	vap.iv_scan_hint_freq = 5200;
	vap.iv_scan_hint_ssid_len = 6;
	mock_calls = 0;
	assert(scan_end_policy(&ss, &vap) == 1 && mock_calls == 2);
	assert((ss.ss_flags & IEEE80211_SCAN_NOJOIN) != 0);
	assert((ss.ss_flags & (IEEE80211_SCAN_PICK1ST | IEEE80211_SCAN_ONCE)) == 0);
	assert(ss.ss_nssid == 0 && vap.iv_scan_hint_flags == 0
		&& vap.iv_scan_hint_freq == 0 && vap.iv_scan_hint_ssid_len == 0);

	/* Desired SSID configured: NOJOIN cleared and iv_des_ssid restored on fallback */
	memset(&ss, 0, sizeof(ss));
	memset(&vap, 0, sizeof(vap));
	ss.ss_ops = &ops;
	ss.ss_flags = IEEE80211_SCAN_PICK1ST | IEEE80211_SCAN_NOJOIN;
	ss.ss_nssid = 0;
	vap.iv_scan_hint_flags = IEEE80211_SCAN_HINT_ACTIVE | IEEE80211_SCAN_HINT_NOJOIN;
	vap.iv_des_nssid = 1;
	vap.iv_des_ssid[0].len = 6;
	memcpy(vap.iv_des_ssid[0].ssid, "MyHome", 6);
	mock_calls = 0;
	assert(scan_end_policy(&ss, &vap) == 1 && mock_calls == 2);
	assert((ss.ss_flags & IEEE80211_SCAN_NOJOIN) == 0);
	assert(ss.ss_nssid == 1 && memcmp(ss.ss_ssid[0].ssid, "MyHome", 6) == 0);
	return 0;
}
''')
    exe_policy = c_policy.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
        '-Wno-unused-function', '-fsanitize=address,undefined', str(c_policy),
        '-o', str(exe_policy)], check=True)
    subprocess.run([str(exe_policy)], check=True)

    # Guardrail assertions for scan state resets, privacy, NOPICK, and fallback
    assert 'ISCAN_FULL | ISCAN_PARTIAL' in sw_source
    assert 'IEEE80211_FEXT_SCANREQ' in sw_source[
        sw_source.index('static void\nscan_done('):sw_source.index('\n}\n',
        sw_source.index('static void\nscan_done('))]
    assert 'IEEE80211_SCAN_HINT_ACTIVE' in sta_source[
        sta_source.index('sta_pick_bss('):sta_source.index('\n}\n',
        sta_source.index('sta_pick_bss('))]
    assert 'STA_HINT_RSSI_MIN' in sta_source
    ioctl_src = (root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_ioctl.c').read_text()
    hint_block = ioctl_src[ioctl_src.rindex('IEEE80211_IOC_HAIKU_SCAN_HINT'):
        ioctl_src.rindex('IEEE80211_IOC_HAIKU_SCAN_HINT') + 2600]
    assert 'IEEE80211_SCAN_NOPICK' in hint_block
    assert 'IEEE80211_FEXT_SCANREQ) == 0' in hint_block
    assert 'iv_scanreq_nssid = 0' in hint_block
    assert 'ss_nssid = 1' not in hint_block
    net_src = (root / 'src/servers/net/NetServer.cpp').read_text()
    assert 'Scan(false, true)' in net_src
    assert 'wifi_scan_pending' in net_src
    print("PASS scan_end_policy, ISCAN_PARTIAL clear, NOPICK exclusion, and hint privacy")
