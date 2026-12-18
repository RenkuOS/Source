/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * The deblocking filter of 8.7.2 over the encoder's reconstruction, ported
 * from gen2brain/h265 (hevc/deblockenc.go and deblock.go).
 */

#include "encoder/intra_encoder.h"

#include <cstdlib>

namespace hevc::encoder {

namespace {

enum : uint8_t {
	// the first column, or the first row, of a transform block
	kEdgeV = 1,
	kEdgeH = 2,
};

// What 8.7.2.5.3 decides for one group of four lines.
struct LumaPlan {
	int32_t tc = 0;
	enum { kNone, kStrong, kNormal } mode = kNone;
	bool dp = false;
	bool dq = false;
};


// beta and tC of 8.7.2.5.3 and 8.7.2.5.5 for bS 2, no offsets.
void
beta_tc(int32_t qp, int bitDepth, int32_t& beta, int32_t& tc)
{
	beta = kBetaTable[clip3(qp, 0, 51)] * (1 << (bitDepth - 8));
	tc = kTcTable[clip3(qp + 2, 0, 53)] * (1 << (bitDepth - 8));
}


template<typename P>
LumaPlan
luma_plan(const P* plane, ptrdiff_t base, ptrdiff_t line, ptrdiff_t step,
	int32_t beta, int32_t tc)
{
	auto at = [&](int l, int i) {
		return static_cast<int32_t>(plane[base + l * line + i * step]);
	};
	int32_t dp0 = std::abs(at(0, -3) - 2 * at(0, -2) + at(0, -1));
	int32_t dq0 = std::abs(at(0, 2) - 2 * at(0, 1) + at(0, 0));
	int32_t dp3 = std::abs(at(3, -3) - 2 * at(3, -2) + at(3, -1));
	int32_t dq3 = std::abs(at(3, 2) - 2 * at(3, 1) + at(3, 0));
	int32_t dp = dp0 + dp3;
	int32_t dq = dq0 + dq3;
	LumaPlan plan;
	if (dp + dq >= beta)
		return plan;

	auto strong = [&](int l, int32_t d2) {
		return 2 * d2 < (beta >> 2)
			&& std::abs(at(l, -4) - at(l, -1)) + std::abs(at(l, 0) - at(l, 3))
				< (beta >> 3)
			&& std::abs(at(l, -1) - at(l, 0)) < ((5 * tc + 1) >> 1);
	};
	plan.tc = tc;
	if (strong(0, dp0 + dq0) && strong(3, dp3 + dq3)) {
		plan.mode = LumaPlan::kStrong;
		return plan;
	}
	plan.mode = LumaPlan::kNormal;
	int32_t side = (beta + (beta >> 1)) >> 3;
	plan.dp = dp < side;
	plan.dq = dq < side;
	return plan;
}


// 8.7.2.5.7 over the four lines its plan was taken from.
template<typename P>
void
luma_filter(P* plane, ptrdiff_t base, ptrdiff_t line, ptrdiff_t step,
	const LumaPlan& plan, int bitDepth)
{
	int32_t tc = plan.tc;
	int32_t maxValue = (1 << bitDepth) - 1;
	auto at = [&](int l, int i) {
		return static_cast<int32_t>(plane[base + l * line + i * step]);
	};
	auto set = [&](int l, int i, int32_t v) {
		plane[base + l * line + i * step] = static_cast<P>(clip3(v, 0,
			maxValue));
	};

	if (plan.mode == LumaPlan::kStrong) {
		int32_t c = 2 * tc;
		for (int l = 0; l < 4; l++) {
			int32_t p0 = at(l, -1), p1 = at(l, -2), p2 = at(l, -3), p3 = at(l, -4);
			int32_t q0 = at(l, 0), q1 = at(l, 1), q2 = at(l, 2), q3 = at(l, 3);
			set(l, -1, clip3((p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3,
				p0 - c, p0 + c));
			set(l, -2, clip3((p2 + p1 + p0 + q0 + 2) >> 2, p1 - c, p1 + c));
			set(l, -3, clip3((2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3,
				p2 - c, p2 + c));
			set(l, 0, clip3((p1 + 2 * p0 + 2 * q0 + 2 * q1 + q2 + 4) >> 3,
				q0 - c, q0 + c));
			set(l, 1, clip3((p0 + q0 + q1 + q2 + 2) >> 2, q1 - c, q1 + c));
			set(l, 2, clip3((p0 + q0 + q1 + 3 * q2 + 2 * q3 + 4) >> 3,
				q2 - c, q2 + c));
		}
		return;
	}

	for (int l = 0; l < 4; l++) {
		int32_t p0 = at(l, -1), p1 = at(l, -2), p2 = at(l, -3);
		int32_t q0 = at(l, 0), q1 = at(l, 1), q2 = at(l, 2);
		int32_t delta = (9 * (q0 - p0) - 3 * (q1 - p1) + 8) >> 4;
		if (std::abs(delta) >= tc * 10)
			continue;
		delta = clip3(delta, -tc, tc);
		set(l, -1, p0 + delta);
		set(l, 0, q0 - delta);
		if (plan.dp) {
			set(l, -2, p1 + clip3((((p2 + p0 + 1) >> 1) - p1 + delta) >> 1,
				-(tc >> 1), tc >> 1));
		}
		if (plan.dq) {
			set(l, 1, q1 + clip3((((q2 + q0 + 1) >> 1) - q1 - delta) >> 1,
				-(tc >> 1), tc >> 1));
		}
	}
}


// 8.7.2.5.5 on one line of one chroma component.
template<typename P>
void
chroma_filter(P* plane, ptrdiff_t offset, ptrdiff_t step, int32_t tc,
	int32_t maxValue)
{
	int32_t p0 = plane[offset - step];
	int32_t p1 = plane[offset - 2 * step];
	int32_t q0 = plane[offset];
	int32_t q1 = plane[offset + step];
	int32_t delta = clip3(((q0 - p0) * 4 + p1 - q1 + 4) >> 3, -tc, tc);
	plane[offset - step] = static_cast<P>(clip3(p0 + delta, 0, maxValue));
	plane[offset] = static_cast<P>(clip3(q0 - delta, 0, maxValue));
}


}	// namespace


// #pragma mark - deblocking


// Records where a transform block begins, on the 4x4 grid 8.7.2 reads its
// edges in.
template<typename P>
void
IntraEncoder<P>::_MarkTU(int x, int y, int n)
{
	int blocksWide = fWidth / 4;
	for (int j = 0; j < n / 4; j++) {
		uint8_t* row = fEdges.data() + (y / 4 + j) * blocksWide + x / 4;
		if (j == 0) {
			for (int i = 0; i < n / 4; i++)
				row[i] |= kEdgeH;
		}
		row[0] |= kEdgeV;
	}
}


// 8.7.2 over the reconstruction: every vertical edge, then every horizontal
// one, on the 8-sample grid, once the picture is whole.
template<typename P>
void
IntraEncoder<P>::_DeblockRecon()
{
	for (int pass = 0; pass < 2; pass++) {
		bool vertical = pass == 0;
		for (int y = vertical ? 0 : 8; y < fHeight; y += 8) {
			for (int x = vertical ? 8 : 0; x < fWidth; x += 8)
				_DeblockEdge(x, y, vertical);
		}
	}
}


// The two four-line segments of one edge. Every coding unit is intra, so
// 8.7.2.4 gives each of them bS 2.
template<typename P>
void
IntraEncoder<P>::_DeblockEdge(int x, int y, bool vertical)
{
	int blocksWide = fWidth / 4;
	ptrdiff_t step = vertical ? 1 : fWidth;
	ptrdiff_t line = vertical ? fWidth : 1;
	ptrdiff_t base = static_cast<ptrdiff_t>(y) * fWidth + x;
	uint8_t mask = vertical ? kEdgeV : kEdgeH;

	int32_t beta;
	int32_t tc;
	beta_tc(fQp, fBitDepth, beta, tc);
	int32_t betaC;
	int32_t tcC;
	beta_tc(fQpDeblockC, fBitDepth, betaC, tcC);
	int32_t maxValue = (1 << fBitDepth) - 1;

	LumaPlan plan[2];
	for (int k = 0; k < 8; k += 4) {
		int qx = vertical ? x : x + k;
		int qy = vertical ? y + k : y;
		if (qx >= fWidth || qy >= fHeight
			|| (fEdges[qy / 4 * blocksWide + qx / 4] & mask) == 0) {
			continue;
		}
		if (beta != 0 && tc != 0) {
			plan[k >> 2] = luma_plan(fRecon[0].data(), base + k * line, line,
				step, beta, tc);
		}

		if (fChromaArrayType == 0 || tcC == 0)
			continue;
		if ((vertical && (x & ((8 << fShiftW) - 1)) != 0)
			|| (!vertical && (y & ((8 << fShiftH) - 1)) != 0)) {
			continue;
		}
		int lines = vertical ? 4 >> fShiftH : 4 >> fShiftW;
		ptrdiff_t cStep = vertical ? 1 : fStrideC;
		ptrdiff_t cLine = vertical ? fStrideC : 1;
		ptrdiff_t cBase = static_cast<ptrdiff_t>(qy >> fShiftH) * fStrideC
			+ (qx >> fShiftW);
		for (int l = 0; l < lines; l++) {
			chroma_filter(fRecon[1].data(), cBase + l * cLine, cStep, tcC,
				maxValue);
			chroma_filter(fRecon[2].data(), cBase + l * cLine, cStep, tcC,
				maxValue);
		}
	}

	for (int g = 0; g < 2; g++) {
		if (plan[g].mode != LumaPlan::kNone) {
			luma_filter(fRecon[0].data(), base + g * 4 * line, line, step,
				plan[g], fBitDepth);
		}
	}
}


template class IntraEncoder<uint8_t>;
template class IntraEncoder<uint16_t>;

}	// namespace hevc::encoder
