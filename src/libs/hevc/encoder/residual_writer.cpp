/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * residual_coding of 7.3.8.11, ported from gen2brain/h265
 * (hevc/residualenc.go).
 */

#include "encoder/residual_writer.h"

#include <cstdlib>

namespace hevc::encoder {

namespace {

// What the greater1 context carries from one sub-block to the next, 9.3.4.2.6.
struct ResidualState {
	bool started = false;
	int greater1Ctx = 0;
	bool lastGreater1 = false;
};


int
encode_last_prefix(CabacWriter& w, int base, int v, int log2Size, int cIdx)
{
	int prefix = last_sig_coeff_prefix(v);
	int cMax = (log2Size << 1) - 1;
	for (int i = 0; i < prefix; i++)
		w.encode_bin(base + last_sig_coeff_ctx(log2Size, cIdx, i), 1);
	if (prefix < cMax)
		w.encode_bin(base + last_sig_coeff_ctx(log2Size, cIdx, prefix), 0);
	return prefix;
}


void
encode_last_suffix(CabacWriter& w, int v, int prefix)
{
	if (prefix > 3) {
		int n = (prefix >> 1) - 1;
		w.encode_bypass_bits(
			static_cast<uint32_t>(v - (1 << n) * (2 + (prefix & 1))), n);
	}
}


// coeff_abs_level_remaining, binarised as 9.3.3.11 without extended precision.
void
encode_remaining(CabacWriter& w, int32_t v, int rice)
{
	if (v < (3 << rice)) {
		for (int i = 0; i < (v >> rice); i++)
			w.encode_bypass(1);
		w.encode_bypass(0);
		w.encode_bypass_bits(static_cast<uint32_t>(v) & ((1u << rice) - 1), rice);
		return;
	}

	int k = 0;
	while (v >= (((1 << (k + 1)) + 2) << rice))
		k++;
	int prefix = k + 3;
	for (int i = 0; i < prefix; i++)
		w.encode_bypass(1);
	if (prefix < 32)
		w.encode_bypass(0);
	w.encode_bypass_bits(static_cast<uint32_t>(v - (((1 << k) + 2) << rice)),
		k + rice);
}


// The level passes of 7.3.8.11 for one 4x4 sub-block.
void
encode_levels(CabacWriter& w, const int32_t* coef, int cIdx, ScanPos sb,
	const ScanPos* coeffScan, const bool* sig, int subBlock, int n,
	ResidualState& st)
{
	int ctxSet = subBlock > 0 && cIdx == 0 ? 2 : 0;
	int lastCtx = 1;
	if (st.started) {
		lastCtx = st.greater1Ctx;
		if (lastCtx > 0)
			lastCtx = st.lastGreater1 ? 0 : lastCtx + 1;
	}
	if (lastCtx == 0)
		ctxSet++;
	st.started = true;

	// The passes visit the significant levels in one order, so they are
	// gathered once and then addressed by rank.
	int32_t levels[kSbCoeffs];
	int count = 0;
	int origin = (sb.y * n + sb.x) << 2;
	for (int k = kSbCoeffs - 1; k >= 0; k--) {
		if (sig[k]) {
			levels[count++] = coef[origin + coeffScan[k].y * n
				+ coeffScan[k].x];
		}
	}
	if (count == 0)
		return;

	bool greater1[kSbCoeffs] = {};
	int lastGreater1 = -1;
	int greater1Ctx = 1;
	for (int i = 0; i < std::min(count, 8); i++) {
		greater1[i] = std::abs(levels[i]) > 1;
		int ctx = ctxSet * 4 + std::min(3, greater1Ctx) + (cIdx > 0 ? 16 : 0);
		w.encode_bin(kCtxCoeffAbsLevelGreater1Flag + ctx, greater1[i]);
		st.greater1Ctx = greater1Ctx;
		st.lastGreater1 = greater1[i];
		if (greater1[i]) {
			greater1Ctx = 0;
			if (lastGreater1 < 0)
				lastGreater1 = i;
		} else if (greater1Ctx > 0) {
			greater1Ctx++;
		}
	}

	if (lastGreater1 >= 0) {
		int ctx = ctxSet + (cIdx > 0 ? 4 : 0);
		w.encode_bin(kCtxCoeffAbsLevelGreater2Flag + ctx,
			std::abs(levels[lastGreater1]) > 2);
	}

	for (int i = 0; i < count; i++)
		w.encode_bypass(levels[i] < 0);

	int rice = 0;
	for (int i = 0; i < count; i++) {
		int32_t level = std::abs(levels[i]);
		int32_t base = greater1[i] ? 2 : 1;
		if (i == lastGreater1 && level > 2)
			base++;
		int32_t want = i < 8 ? (i == lastGreater1 ? 3 : 2) : 1;
		if (base == want) {
			encode_remaining(w, level - base, rice);
			if (level > (3 << rice))
				rice = std::min(rice + 1, 4);
		}
	}
}

}	// namespace


void
encode_residual(CabacWriter& w, const int32_t* coef, int log2Size, int cIdx,
	int mode, int chromaArrayType)
{
	int n = 1 << log2Size;
	int scanIdx = scan_index(log2Size, cIdx, mode, chromaArrayType);
	int sbLog2 = log2Size - 2;
	const ScanPos* sbScan = kScanOrders.pos[sbLog2][scanIdx];
	const ScanPos* coeffScan = kScanOrders.pos[2][scanIdx];
	int sbCount = 1 << (2 * sbLog2);
	int sbWidth = n >> 2;

	int lastSubBlock = -1;
	int lastScanPos = -1;
	bool csbf[64] = {};
	for (int i = 0; i < sbCount; i++) {
		int xS = sbScan[i].x;
		int yS = sbScan[i].y;
		for (int k = 0; k < kSbCoeffs; k++) {
			int32_t level = coef[((yS << 2) + coeffScan[k].y) * n + (xS << 2)
				+ coeffScan[k].x];
			if (level != 0) {
				csbf[yS * sbWidth + xS] = true;
				lastSubBlock = i;
				lastScanPos = k;
			}
		}
	}
	if (lastSubBlock < 0)
		return;

	ScanPos lastSB = sbScan[lastSubBlock];
	ScanPos lastPos = coeffScan[lastScanPos];
	int lastX = (lastSB.x << 2) + lastPos.x;
	int lastY = (lastSB.y << 2) + lastPos.y;
	if (scanIdx == kScanVer)
		std::swap(lastX, lastY);

	int xPrefix = encode_last_prefix(w, kCtxLastSigCoeffXPrefix, lastX,
		log2Size, cIdx);
	int yPrefix = encode_last_prefix(w, kCtxLastSigCoeffYPrefix, lastY,
		log2Size, cIdx);
	encode_last_suffix(w, lastX, xPrefix);
	encode_last_suffix(w, lastY, yPrefix);

	ResidualState st;
	for (int i = lastSubBlock; i >= 0; i--) {
		int xS = sbScan[i].x;
		int yS = sbScan[i].y;
		bool right = xS + 1 < sbWidth && csbf[yS * sbWidth + xS + 1];
		bool below = yS + 1 < sbWidth && csbf[(yS + 1) * sbWidth + xS];

		bool inferSbDcSig = false;
		if (i < lastSubBlock && i > 0) {
			int base = kCtxSigCoeffGroupFlag + (cIdx > 0 ? 2 : 0);
			w.encode_bin(base + ((right || below) ? 1 : 0),
				csbf[yS * sbWidth + xS]);
			inferSbDcSig = true;
		}
		if (!csbf[yS * sbWidth + xS] && i != 0)
			continue;

		int prevCsbf = (right ? 1 : 0) + (below ? 2 : 0);
		int start = i == lastSubBlock ? lastScanPos - 1 : kSbCoeffs - 1;
		bool sig[kSbCoeffs] = {};
		if (i == lastSubBlock)
			sig[lastScanPos] = true;

		SigCtxSet sigSet(xS, yS, log2Size, cIdx, scanIdx, prevCsbf);
		bool anyLater = i == lastSubBlock;
		for (int k = start; k >= 0; k--) {
			if (k == 0 && inferSbDcSig && !anyLater) {
				sig[0] = true;
				continue;
			}
			ScanPos pos = coeffScan[k];
			sig[k] = coef[((yS << 2) + pos.y) * n + (xS << 2) + pos.x] != 0;
			anyLater = anyLater || sig[k];
			w.encode_bin(kCtxSigCoeffFlag + sigSet.at(pos.x, pos.y), sig[k]);
		}

		encode_levels(w, coef, cIdx, sbScan[i], coeffScan, sig, i, n, st);
	}
}

}	// namespace hevc::encoder
