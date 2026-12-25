/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * Tables and context offsets of the HEVC encoder, ported from gen2brain/h265.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace hevc::encoder {

constexpr int kContexts = 179;

// The fraction of a bit the rate estimates count in.
constexpr int kRateShift = 15;
// The fraction kLambda carries.
constexpr int kLambdaShift = 8;

// The first context of each syntax element, 9.3.2.2.
enum : int {
	kCtxSplitCodingUnitFlag = 2,
	kCtxPartMode = 13,
	kCtxPrevIntraLumaPredFlag = 17,
	kCtxIntraChromaPredMode = 18,
	kCtxSplitTransformFlag = 37,
	kCtxCbfLuma = 40,
	kCtxCbfCbCr = 42,
	kCtxLastSigCoeffXPrefix = 53,
	kCtxLastSigCoeffYPrefix = 71,
	kCtxSigCoeffGroupFlag = 89,
	kCtxSigCoeffFlag = 93,
	kCtxCoeffAbsLevelGreater1Flag = 137,
	kCtxCoeffAbsLevelGreater2Flag = 161,
};

enum : int { kScanDiag = 0, kScanHor = 1, kScanVer = 2 };

enum : int { kIntraPlanar = 0, kIntraDC = 1, kIntraHor = 10, kIntraVer = 26 };

struct ScanPos {
	uint8_t x;
	uint8_t y;
};

// ScanOrder[log2BlockSize][scanIdx] of 6.5 for blocks of 1 to 8 positions.
struct ScanOrders {
	ScanPos pos[4][3][64];
};

extern const uint32_t kEntropyBits[128];
extern const int64_t kLambda[88];
extern const int8_t kTransMatrix[32][32];
extern const uint8_t kInitValues[kContexts];
extern const uint8_t kRangeTabLps[64][4];
extern const std::array<uint8_t, 256> kTransState;
extern const ScanOrders kScanOrders;
extern const std::array<std::array<uint8_t, 16>, 4> kSigCtxByCsbf;

constexpr int32_t kLevelScale[6] = { 40, 45, 51, 57, 64, 72 };

constexpr int8_t kDstMatrix[4][4] = {
	{ 29, 55, 74, 84 },
	{ 74, 74, 0, -74 },
	{ 84, -29, -74, 55 },
	{ 55, -84, 74, -29 },
};

// Table 8-4, indexed by predModeIntra - 2, and Table 8-5, by predModeIntra - 11.
constexpr int32_t kIntraPredAngle[33] = {
	32, 26, 21, 17, 13, 9, 5, 2, 0, -2, -5, -9, -13, -17, -21, -26, -32,
	-26, -21, -17, -13, -9, -5, -2, 0, 2, 5, 9, 13, 17, 21, 26, 32,
};
constexpr int32_t kIntraInvAngle[15] = {
	-4096, -1638, -910, -630, -482, -390, -315, -256, -315, -390, -482, -630,
	-910, -1638, -4096,
};

// Table 8-3, the chroma mode of 4:2:2.
constexpr uint8_t kChroma422Map[35] = {
	0, 1, 2, 2, 2, 2, 3, 5, 7, 8, 10, 12, 13, 15, 17, 18, 19, 20,
	21, 22, 23, 23, 24, 24, 25, 25, 26, 27, 27, 28, 28, 29, 29, 30, 31,
};

// Table 8-10 for ChromaArrayType 1, indexed by qPi - 30.
constexpr int8_t kChromaQpTable[14] = {
	29, 30, 31, 32, 33, 33, 34, 34, 35, 35, 36, 36, 37, 37,
};

// Table 8-12.
constexpr uint8_t kBetaTable[52] = {
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 22, 24,
	26, 28, 30, 32, 34, 36, 38, 40, 42, 44, 46, 48, 50, 52, 54, 56,
	58, 60, 62, 64,
};
constexpr uint8_t kTcTable[54] = {
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3,
	3, 3, 3, 4, 4, 4, 5, 5, 6, 6, 7, 8, 9, 10, 11, 13,
	14, 16, 18, 20, 22, 24,
};

// Table 9-43, the sig_coeff_flag context map of 4x4 blocks.
constexpr uint8_t kSigCtxMap4x4[16] = {
	0, 1, 4, 5, 2, 3, 4, 5, 6, 6, 8, 8, 7, 7, 8, 8,
};

constexpr int32_t
clip3(int32_t v, int32_t lo, int32_t hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

constexpr int
log2_of(int n)
{
	int k = 0;
	while (n > 1) {
		n >>= 1;
		k++;
	}
	return k;
}

// How many coding tree blocks of 64 samples a dimension takes.
constexpr int
ctb_count(int n)
{
	return (n + 63) / 64;
}


// QpC of 8.6.1: Table 8-10 for 4:2:0, Min(qPi, 51) otherwise.
constexpr int32_t
chroma_qp(int32_t qPi, int chromaArrayType)
{
	if (chromaArrayType != 1)
		return std::min(qPi, 51);
	if (qPi < 30)
		return qPi;
	if (qPi > 43)
		return qPi - 6;
	return kChromaQpTable[qPi - 30];
}

}	// namespace hevc::encoder
