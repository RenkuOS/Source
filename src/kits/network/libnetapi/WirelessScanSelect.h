/*
 * Copyright 2026, Lionel Touati. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 */
#ifndef _WIRELESS_SCAN_SELECT_H
#define _WIRELESS_SCAN_SELECT_H


#include <stdint.h>


inline bool
is_better_wireless_candidate(int8_t candidateRssi, uint16_t candidateFreq,
	int8_t bestRssi, uint16_t bestFreq)
{
	// net80211 reports isr_rssi relative to the noise floor (0..127), so
	// negative values represent invalid/sub-floor readings rather than dBm.
	int candidateScore = candidateRssi < 0 ? 0 : (int)candidateRssi;
	int bestScore = bestRssi < 0 ? 0 : (int)bestRssi;
	if (candidateScore != bestScore)
		return candidateScore > bestScore;

	// Prefer 5 GHz over 2.4 GHz when signal strengths are equal.
	return candidateFreq >= 5000 && bestFreq < 5000;
}


#endif	// _WIRELESS_SCAN_SELECT_H
