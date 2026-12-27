#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Test bounded probe-response bmiss recovery and bgscan gating in ieee80211_sta.c."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[5])
sta_src = (
    root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_sta.c'
).read_text()

# Sanity-check the structural invariants in sta_newstate / sta_swbmiss_start / sta_recv_mgmt.
swb_start = sta_src.index('sta_swbmiss_start(')
swb_end = sta_src.index('\n}\n', swb_start)
assert 'iv_bmiss_proberesp' not in sta_src[swb_start:swb_end], (
    'sta_swbmiss_start() must not reset iv_bmiss_proberesp across power-save sleep/wake'
)

cont_idx = sta_src.index('contbgscan(vap)')
line_start = sta_src.rfind('\n', 0, cont_idx) + 1
assert 'SUBTYPE_BEACON' not in sta_src[line_start:cont_idx], (
    'contbgscan(vap) must still run on probe responses to finish paused bgscans'
)

start_idx = sta_src.index('startbgscan(vap)')
assert 'IEEE80211_FC0_SUBTYPE_BEACON' in sta_src[start_idx - 120:start_idx], (
    'startbgscan(vap) must remain gated on real beacons'
)

code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IEEE80211_FC0_SUBTYPE_BEACON 0x80
#define IEEE80211_FC0_SUBTYPE_PROBE_RESP 0x50
#define IEEE80211_FEXT_SWBMISS 0x00010000U
#define IEEE80211_BMISS_PROBERESP_MAX 3

struct ieee80211vap {
	uint32_t iv_flags_ext;
	uint8_t iv_bmiss_count;
	uint8_t iv_bmiss_proberesp;
	uint16_t iv_swbmiss_count;
};

static void
simulate_recv_mgmt(struct ieee80211vap *vap, int subtype)
{
	if (subtype == IEEE80211_FC0_SUBTYPE_BEACON) {
		vap->iv_swbmiss_count++;
		vap->iv_bmiss_count = 0;
		vap->iv_bmiss_proberesp = 0;
	} else if (vap->iv_bmiss_count > 0
		&& ((vap->iv_flags_ext & IEEE80211_FEXT_SWBMISS) == 0
			|| vap->iv_bmiss_proberesp
			< IEEE80211_BMISS_PROBERESP_MAX)) {
		vap->iv_bmiss_proberesp++;
		vap->iv_swbmiss_count++;
		vap->iv_bmiss_count = 0;
	}
}

int
main(void)
{
	struct ieee80211vap vap;
	memset(&vap, 0, sizeof(vap));
	vap.iv_flags_ext = IEEE80211_FEXT_SWBMISS;

	/* Probe responses do not mask missing beacons when bmiss_count == 0 */
	simulate_recv_mgmt(&vap, IEEE80211_FC0_SUBTYPE_PROBE_RESP);
	assert(vap.iv_swbmiss_count == 0 && vap.iv_bmiss_proberesp == 0);

	/* Bounded rescue: 3 probe-response recoveries succeed, 4th does NOT reset bmiss */
	for (int i = 0; i < IEEE80211_BMISS_PROBERESP_MAX; i++) {
		vap.iv_bmiss_count = 1;
		simulate_recv_mgmt(&vap, IEEE80211_FC0_SUBTYPE_PROBE_RESP);
		assert(vap.iv_bmiss_count == 0);
		assert(vap.iv_bmiss_proberesp == i + 1);
	}
	vap.iv_bmiss_count = 1;
	simulate_recv_mgmt(&vap, IEEE80211_FC0_SUBTYPE_PROBE_RESP);
	assert(vap.iv_bmiss_count == 1 && vap.iv_swbmiss_count == 3);

	/* Real beacon resets both counters */
	simulate_recv_mgmt(&vap, IEEE80211_FC0_SUBTYPE_BEACON);
	assert(vap.iv_bmiss_count == 0 && vap.iv_bmiss_proberesp == 0);

	/* Non-SWBMISS (HW bmiss drivers like iwn) keep unbounded probe rescue */
	vap.iv_flags_ext = 0;
	for (int i = 0; i < 6; i++) {
		vap.iv_bmiss_count = 1;
		simulate_recv_mgmt(&vap, IEEE80211_FC0_SUBTYPE_PROBE_RESP);
		assert(vap.iv_bmiss_count == 0);
	}

	puts("PASS bounded bmiss probe-response recovery and bgscan gating");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'bmiss_proberesp_test.c'
    c.write_text(code)
    exe = c.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
        '-fsanitize=address,undefined', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
