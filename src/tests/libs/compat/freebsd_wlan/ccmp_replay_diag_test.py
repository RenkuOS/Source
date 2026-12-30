#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Test CCMP PN-jump detection (ieee80211_crypto_ccmp.c) and replay-failure
log rate limiting (ieee80211_haiku.cpp)."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[5])

ccmp_src = (
    root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_crypto_ccmp.c'
).read_text()
max_start = ccmp_src.index('static uint64_t\nccmp_key_max_rsc(')
max_func = ccmp_src[max_start:ccmp_src.index('\n}\n', max_start) + 3]
pn_start = ccmp_src.index('static bool\nccmp_pn_jump_is_anomalous(')
pn_func = ccmp_src[pn_start:ccmp_src.index('\n}\n', pn_start) + 3]

haiku_src = (
    root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_haiku.cpp'
).read_text()
rl_start = haiku_src.index('static bool\nieee80211_replay_log_allow(')
rl_func = haiku_src[rl_start:haiku_src.index('\n}\n', rl_start) + 3]

fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int64_t bigtime_t;
#define IEEE80211_TID_SIZE 17
struct ieee80211_key {
	uint64_t wk_keyrsc[IEEE80211_TID_SIZE];
};
'''

checks = r'''
int
main(void)
{
	/* Cross-TID PN progression (common AP PN space) must not flag false jumps */
	struct ieee80211_key key;
	memset(&key, 0, sizeof(key));
	key.wk_keyrsc[6] = 1000;
	key.wk_keyrsc[0] = 101500;
	uint64_t prev_rsc = ccmp_key_max_rsc(&key);
	assert(prev_rsc == 101500);
	assert(!ccmp_pn_jump_is_anomalous(prev_rsc, 101505));
	assert(!ccmp_pn_jump_is_anomalous(prev_rsc, 201500));
	assert(ccmp_pn_jump_is_anomalous(prev_rsc, 201501));

	/* Normal PN progression must not flag anomalous jumps */
	assert(!ccmp_pn_jump_is_anomalous(0, 0));
	assert(!ccmp_pn_jump_is_anomalous(0, 1));
	assert(!ccmp_pn_jump_is_anomalous(0, 50000));
	assert(!ccmp_pn_jump_is_anomalous(0, 0x10000000ULL));
	assert(!ccmp_pn_jump_is_anomalous(1000, 1000));
	assert(!ccmp_pn_jump_is_anomalous(1000, 999));
	assert(!ccmp_pn_jump_is_anomalous(1000, 1001));
	assert(!ccmp_pn_jump_is_anomalous(1000, 101000));

	/* Sudden huge PN jump (e.g. corrupted / wrong-key / bogus A-MSDU frame) */
	assert(ccmp_pn_jump_is_anomalous(1000, 101001));
	assert(ccmp_pn_jump_is_anomalous(50, 0x123456789abcULL));
	assert(ccmp_pn_jump_is_anomalous(0, 0x10000001ULL));
	assert(ccmp_pn_jump_is_anomalous(0, 0x7fff12345678ULL));

	/* Replay log rate limiter: first 10 unconditional, then 1 per 5s */
	uint32_t logged = 0;
	uint32_t suppressed = 0;
	bigtime_t last_log = 0;
	uint32_t out_suppressed = 99;
	const bigtime_t kInterval = 5000000;

	for (uint32_t i = 0; i < 10; i++) {
		assert(ieee80211_replay_log_allow(1000 + i, kInterval, 10,
			&logged, &suppressed, &last_log, &out_suppressed));
		assert(out_suppressed == 0);
	}
	assert(logged == 10);
	assert(suppressed == 0);

	/* Events within 5s window after initial burst are suppressed */
	assert(!ieee80211_replay_log_allow(1000 + 1000, kInterval, 10,
		&logged, &suppressed, &last_log, &out_suppressed));
	assert(!ieee80211_replay_log_allow(1009 + kInterval - 1, kInterval, 10,
		&logged, &suppressed, &last_log, &out_suppressed));
	assert(suppressed == 2);

	/* Once interval elapses, next event logs and reports suppressed count */
	assert(ieee80211_replay_log_allow(1009 + kInterval, kInterval, 10,
		&logged, &suppressed, &last_log, &out_suppressed));
	assert(out_suppressed == 2);
	assert(suppressed == 0);
	assert(logged == 11);

	/* Subsequent event inside new window is suppressed again */
	assert(!ieee80211_replay_log_allow(1009 + kInterval + 1, kInterval, 10,
		&logged, &suppressed, &last_log, &out_suppressed));
	assert(suppressed == 1);

	/* Backward clock step allows logging and flushes suppressed count */
	assert(ieee80211_replay_log_allow(500, kInterval, 10,
		&logged, &suppressed, &last_log, &out_suppressed));
	assert(out_suppressed == 1);
	assert(suppressed == 0);
	assert(last_log == 500);

	puts("PASS CCMP PN-jump detector and replay log rate limiter");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'ccmp_replay_diag.c'
    c.write_text(fixture + max_func + '\n' + pn_func + '\n' + rl_func + '\n' + checks)
    exe = c.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
        '-fsanitize=address,undefined', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
