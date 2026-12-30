#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify that setmlme_assoc_sta() cancels and drains any active scan before
calling ieee80211_sta_join(), preventing an in-progress scan from hopping
off-channel during AUTH."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[5])

ioctl_src = (
    root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_ioctl.c'
).read_text()
start = ioctl_src.index('static int\nsetmlme_assoc_sta(')
assoc_fn = ioctl_src[start:ioctl_src.index('\n}\n', start) + 3]

scan_src = (
    root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_scan_sw.c'
).read_text()
cstart = scan_src.index('void\nieee80211_cancel_scan_wait(')
cancel_wait_fn = scan_src[cstart:scan_src.index('\n}\n', cstart) + 3]

fixture = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IEEE80211_ADDR_LEN 6
#define IEEE80211_NWID_LEN 32
#define IEEE80211_M_STA 1
#define IEEE80211_MLME_ASSOC 1
#define IEEE80211_F_SCAN 0x00000080
#define ISCAN_RUNNING 0x0020
#define KASSERT(cond, msg) assert(cond)

struct ieee80211_channel { int ic_freq; };
struct ieee80211_ies { int dummy; };
struct ieee80211_scan_entry {
	struct ieee80211_channel *se_chan;
	struct ieee80211_ies se_ies;
};
struct scanlookup {
	const uint8_t *mac;
	int esslen;
	const uint8_t *essid;
	struct ieee80211_scan_entry se;
	bool found;
};
struct task { int id; };
struct timeout_task { int id; };
struct ieee80211vap;
struct ieee80211_scan_state {
	struct ieee80211vap *ss_vap;
	int ss_flags;
};
struct scan_state {
	struct ieee80211_scan_state base;
	unsigned ss_iflags;
	struct task ss_scan_start;
	struct timeout_task ss_scan_curchan;
};
#define SCAN_PRIVATE(ss) ((struct scan_state *)(ss))
struct ieee80211com {
	struct ieee80211_scan_state *ic_scan;
	int ic_flags;
	int ic_tq;
	int locked;
};
struct ieee80211vap {
	int iv_opmode;
	struct ieee80211com *iv_ic;
};

#define IEEE80211_LOCK(ic) do { assert(!(ic)->locked); (ic)->locked = 1; } while (0)
#define IEEE80211_UNLOCK(ic) do { assert((ic)->locked); (ic)->locked = 0; } while (0)

static int g_lookup_found;
static int g_cancel_called;
static int g_drain_start_called;
static int g_drain_curchan_called;
static int g_join_called;
static int g_join_saw_scan_active;
static int g_ies_cleanup_called;

static void
mlmelookup(void *arg, const struct ieee80211_scan_entry *se)
{
	(void)arg;
	(void)se;
}

static void
ieee80211_scan_iterate(struct ieee80211vap *vap,
	void (*cb)(void *, const struct ieee80211_scan_entry *), void *arg)
{
	struct scanlookup *a = (struct scanlookup *)arg;
	(void)vap;
	(void)cb;
	a->found = g_lookup_found != 0;
}

static void
mlmedebug(struct ieee80211vap *vap, const uint8_t mac[6], int op, int reason)
{
	(void)vap; (void)mac; (void)op; (void)reason;
}

static void
cancel_scan(struct ieee80211vap *vap, int any, const char *func)
{
	(void)vap; (void)func;
	assert(any == 0);
	g_cancel_called++;
}

static void
ieee80211_draintask(struct ieee80211com *ic, struct task *t)
{
	assert(!ic->locked);
	(void)t;
	g_drain_start_called++;
}

static void
taskqueue_drain_timeout(int tq, struct timeout_task *t)
{
	(void)tq; (void)t;
	g_drain_curchan_called++;
}

static int
ieee80211_sta_join(struct ieee80211vap *vap, struct ieee80211_channel *chan,
	const struct ieee80211_scan_entry *se)
{
	(void)chan; (void)se;
	g_join_called++;
	g_join_saw_scan_active = (vap->iv_ic->ic_flags & IEEE80211_F_SCAN) != 0
		&& g_drain_curchan_called == 0;
	return 1;
}

static void
ieee80211_ies_cleanup(struct ieee80211_ies *ies)
{
	(void)ies;
	g_ies_cleanup_called++;
}

void ieee80211_cancel_scan_wait(struct ieee80211vap *vap);
'''

checks = r'''
static void
reset_counters(void)
{
	g_cancel_called = 0;
	g_drain_start_called = 0;
	g_drain_curchan_called = 0;
	g_join_called = 0;
	g_join_saw_scan_active = 0;
	g_ies_cleanup_called = 0;
}

int
main(void)
{
	const uint8_t mac[6] = { 0x8c, 0x90, 0x2d, 0xd3, 0xf0, 0x05 };
	const uint8_t ssid[IEEE80211_NWID_LEN] = { 't', 'e', 's', 't' };
	struct scan_state st;
	struct ieee80211com ic;
	struct ieee80211vap vap;
	struct ieee80211vap other_vap;

	memset(&st, 0, sizeof(st));
	memset(&ic, 0, sizeof(ic));
	memset(&vap, 0, sizeof(vap));
	memset(&other_vap, 0, sizeof(other_vap));

	vap.iv_opmode = IEEE80211_M_STA;
	vap.iv_ic = &ic;
	other_vap.iv_opmode = IEEE80211_M_STA;
	other_vap.iv_ic = &ic;
	ic.ic_scan = &st.base;
	st.base.ss_vap = &vap;

	/* 1. Active scan must be cancelled and drained BEFORE ieee80211_sta_join() */
	reset_counters();
	g_lookup_found = 1;
	ic.ic_flags = IEEE80211_F_SCAN;
	st.ss_iflags = ISCAN_RUNNING;
	assert(setmlme_assoc_sta(&vap, mac, 4, ssid) == 0);
	assert(g_cancel_called == 1);
	assert(g_drain_start_called == 1);
	assert(g_drain_curchan_called == 1);
	assert(g_join_called == 1);
	assert(g_join_saw_scan_active == 0);
	assert(g_ies_cleanup_called == 1);
	assert(!ic.locked);

	/* 2. Lookup miss returns ENOENT without cancelling scan or joining */
	reset_counters();
	g_lookup_found = 0;
	ic.ic_flags = IEEE80211_F_SCAN;
	st.ss_iflags = ISCAN_RUNNING;
	assert(setmlme_assoc_sta(&vap, mac, 4, ssid) == ENOENT);
	assert(g_cancel_called == 0);
	assert(g_drain_start_called == 0);
	assert(g_join_called == 0);

	/* 3. No active scan: cancel_scan_wait does not drain tasks unnecessarily */
	reset_counters();
	g_lookup_found = 1;
	ic.ic_flags = 0;
	st.ss_iflags = 0;
	assert(setmlme_assoc_sta(&vap, mac, 4, ssid) == 0);
	assert(g_drain_start_called == 0);
	assert(g_drain_curchan_called == 0);
	assert(g_join_called == 1);

	/* 4. NULL ic_scan or another vap's scan does not crash or drain */
	reset_counters();
	st.base.ss_vap = &other_vap;
	ic.ic_flags = IEEE80211_F_SCAN;
	st.ss_iflags = ISCAN_RUNNING;
	ieee80211_cancel_scan_wait(&vap);
	assert(g_drain_start_called == 0);
	assert(g_drain_curchan_called == 0);

	reset_counters();
	ic.ic_scan = NULL;
	ieee80211_cancel_scan_wait(&vap);
	assert(g_drain_start_called == 0);

	puts("PASS setmlme_assoc_sta cancels and drains active scan before join");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'mlme_assoc_cancel_scan.c'
    c.write_text(fixture + cancel_wait_fn + '\n' + assoc_fn + '\n' + checks)
    exe = c.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
        '-Wno-unused-function', '-fsanitize=address,undefined', str(c), '-o',
        str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
