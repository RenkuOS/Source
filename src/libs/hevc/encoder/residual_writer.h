/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * residual_coding of 7.3.8.11, ported from gen2brain/h265
 * (hevc/residualenc.go and residual.go).
 */
#pragma once

#include "encoder/cabac_writer.h"

namespace hevc::encoder {

constexpr int kSbCoeffs = 16;

// scanIdx of 7.4.9.11: only small intra blocks leave the diagonal scan, and
// only for near-horizontal or near-vertical modes.
inline int
scan_index(int log2Size, int cIdx, int mode, int chromaArrayType)
{
	if (log2Size != 2 && !(log2Size == 3 && (cIdx == 0 || chromaArrayType == 3)))
		return kScanDiag;
	if (mode >= 6 && mode <= 14)
		return kScanVer;
	if (mode >= 22 && mode <= 30)
		return kScanHor;
	return kScanDiag;
}

// The context of a bin of last_sig_coeff_x_prefix or _y_prefix, 9.3.4.2.3.
inline int
last_sig_coeff_ctx(int log2Size, int cIdx, int binIdx)
{
	if (cIdx == 0) {
		return (binIdx >> ((log2Size + 1) >> 2)) + 3 * (log2Size - 2)
			+ ((log2Size - 1) >> 2);
	}
	return (binIdx >> (log2Size - 2)) + 15;
}

inline int
last_sig_coeff_prefix(int v)
{
	if (v <= 3)
		return v;
	int n = 0;
	while ((1 << (n + 2)) <= v)
		n++;
	return 2 * n + 2 + ((v >> n) & 1);
}

// 9.3.4.2.5 with what is fixed for a sub-block resolved, so a coefficient's
// context is one lookup and an add.
struct SigCtxSet {
	int base = 0;
	int dc = 0;
	int small = 0;
	int prevCsbf = 0;
	bool is4x4 = false;
	bool sbDC = false;

	SigCtxSet(int xS, int yS, int log2Size, int cIdx, int scanIdx, int prev)
		:
		prevCsbf(prev),
		is4x4(log2Size == 2),
		sbDC((xS | yS) == 0)
	{
		if (cIdx != 0) {
			dc = small = 27;
			base = log2Size == 3 ? 27 + 9 : 27 + 12;
			return;
		}
		if (xS + yS > 0)
			base = 3;
		if (log2Size == 3)
			base += scanIdx == kScanDiag ? 9 : 15;
		else
			base += 21;
	}

	int at(int x, int y) const
	{
		if (is4x4)
			return small + kSigCtxMap4x4[(y << 2) + x];
		if (sbDC && (x | y) == 0)
			return dc;
		return base + kSigCtxByCsbf[prevCsbf][((y & 3) << 2) | (x & 3)];
	}
};

// Writes the levels of one transform block, held in raster order. The block
// must have a nonzero level. Sign data hiding, transform skip and the range
// extension tools are not used by this encoder.
void encode_residual(CabacWriter& w, const int32_t* coef, int log2Size,
	int cIdx, int mode, int chromaArrayType);

}	// namespace hevc::encoder
