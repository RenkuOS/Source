/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * The intra picture encoder, ported from gen2brain/h265 (hevc/lossyenc.go,
 * rdoq.go, intrapred.go, transformenc.go and deblockenc.go).
 */
#pragma once

#include "encoder/cabac_writer.h"
#include "encoder/encoder.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace hevc::encoder {

// p[][] of 8.4.4.2.2 flattened in the order it is scanned: the left column
// bottom to top, the corner, then the top row left to right.
struct RefSamples {
	int32_t s[4 * 32 + 1];
	int n = 0;

	int32_t corner() const { return s[2 * n]; }
	int32_t top(int x) const { return s[2 * n + 1 + x]; }
	int32_t left(int y) const { return s[2 * n - 1 - y]; }
};


// How many of the 35 intra modes are coded in full after the SATD sweep.
constexpr int kModeShortlist = 6;

struct Wave;


// Codes one picture as a single intra slice of 64x64 coding tree blocks. P is
// the sample type: uint8_t for 8 bits, uint16_t for 9 to 12.
template<typename P>
class IntraEncoder {
public:
	// The planes are the coded picture, padded to a multiple of 16; chroma is
	// null for monochrome. More than one thread codes the rows as a
	// wavefront (entropy_coding_sync_enabled_flag).
	std::vector<uint8_t> Slice(const P* y, const P* cb, const P* cr, int width,
		int height, Chroma chroma, int qp, int bitDepth, int threads);

	bool Wavefront() const { return fWavefront; }

private:
	struct Block {
		int cIdx = 0;
		int x = 0;
		int y = 0;
		int n = 0;
		int mode = 0;
		bool dst = false;
		// a prediction the mode search already made
		const P* pred = nullptr;
	};

	struct BlockResult {
		const int32_t* coef;
		const P* block;
		bool cbf;
	};

	// Both ways of coding a 32x32 coding unit's transform tree: one unit of
	// its own size, or four 16x16 ones.
	struct CuTransform {
		bool split;
		int32_t y32[32 * 32];
		int32_t y[4][16 * 16];
		// chroma levels, Cb then Cr, the two 4:2:2 blocks one after the other
		int32_t c32[2][32 * 32];
		int32_t c[2][4][16 * 16];
		bool whole;
		bool quad[4];
		bool wholeC[2][2];
		bool quadC[4][2][2];

		bool Flat() const
		{
			return !split && !whole && !wholeC[0][0] && !wholeC[0][1]
				&& !wholeC[1][0] && !wholeC[1][1];
		}
	};

	// Everything coding one 32x32 block changes, so that an arm of a
	// decision can be taken back.
	struct CuState {
		CabacWriter cabac;
		std::vector<uint8_t> bits;
		uint8_t cur;
		uint8_t nbits;
		P y[32 * 32];
		P cb[32 * 32];
		P cr[32 * 32];
		int modes[4];
		uint8_t depth[4];
		uint8_t codedY[64];
		uint8_t codedC[64];
		uint8_t edges[64];
	};

	struct Tu8Plan {
		bool split = false;
		int32_t y[4][4 * 4];
		int32_t y8[8 * 8];
		bool cbfY[4] = {};
		bool cbfY8 = false;
		// the chroma of the whole 8x8 block, and of its four 4x4 ones, which
		// only 4:4:4 splits chroma down to
		int32_t c8[2][8 * 8];
		int32_t c[2][4][4 * 4];
		bool cbfC8[2][2] = {};
		bool cbfC[4][2][2] = {};
	};

	struct Tu8State {
		P y[8 * 8];
		uint8_t coded[4];
	};

	// coding
	std::vector<uint8_t> _CodeSlice(int qp);
	std::vector<uint8_t> _SliceRBSP(
		const std::vector<std::vector<uint8_t>>& data) const;
	std::vector<std::vector<uint8_t>> _EncodeWavefront(int rows, int cols,
		int workers);
	bool _WaveRow(Wave& wave, int k, int rows, int cols,
		std::vector<uint8_t>& substream);
	void _Reset(int qp);
	void _Tree(int x0, int y0, int log2Size, int depth);
	void _CuSize(int x0, int y0, int depth);
	void _Leaf(int x0, int y0, int depth, int mode);
	void _Cu32(int x0, int y0, int depth, int mode);
	Tu8Plan _Tu8(int x, int y, int mode);
	void _Tu8Code(CabacWriter& w, const Tu8Plan& plan, int mode,
		const bool up[2][2]);
	void _Tu32Tree(CabacWriter& w, int mode);
	int64_t _Tu32Rate(int mode);
	int64_t _Tu8Rate(const Tu8Plan& plan, int mode);
	int _LumaMode(int x, int y, const int cand[3]);
	int64_t _ModeRate(const int cand[3], int mode, const int32_t* coef,
		bool cbf);
	void _CodeChroma(int x, int y, int log2, int mode, int32_t* cb,
		int32_t* cr, bool cbf[2][2]);
	void _ChromaCbf(CabacWriter& w, int depth, const bool cbf[2][2],
		const bool up[2][2], bool second) const;
	void _ChromaResidual(CabacWriter& w, int log2, int mode,
		const int32_t* cb, const int32_t* cr, const bool cbf[2][2]) const;
	void _CodedResidual(CabacWriter& w, const int32_t* coef, bool cbf,
		int log2Size, int mode, int trafoDepth) const;
	void _RateResidual(CabacWriter& w, const int32_t* coef, bool cbf,
		int log2Size, int mode) const;
	void _ChromaPredMode(CabacWriter& w) const;
	int _SplitCtx(int x0, int y0, int depth) const;

	// blocks
	BlockResult _CodeBlock(const Block& b, bool rdoq);
	BlockResult _BlockData(const Block& b, bool rdoq);
	void _PrepareRef(const Block& b);
	void _MarkCoded(int cIdx, int x, int y, int n);
	void _Rdoq(int32_t* coef, const int32_t* raw, int n, int qp, int cIdx,
		int mode);
	void _Truncate(int32_t* coef, const ScanPos* sbScan,
		const ScanPos* coeffScan, int last, int n, int cIdx, int scanIdx,
		int64_t lambda);
	int64_t _LastBits(int idx, int n, int cIdx, int scanIdx) const;
	int64_t _LastCoordBits(int base, int v, int log2Size, int cIdx) const;

	// costs
	int64_t _RdCost(int64_t dist, int64_t rate) const;
	int64_t _Distortion(int cIdx, int x, int y, int n, const P* block,
		int blockStride) const;
	int64_t _CuDistortion(int x0, int y0, int n) const;
	int64_t _Satd(int x, int y, const P* pred, int n, int64_t limit) const;

	// undo
	void _Save(CuState& s, int x0, int y0, size_t base);
	void _Load(const CuState& s, int x0, int y0, size_t base);
	void _SaveTu8(Tu8State& s, int x, int y) const;
	void _LoadTu8(const Tu8State& s, int x, int y);

	// loop filters
	void _MarkTU(int x, int y, int n);
	void _DeblockRecon();
	void _DeblockEdge(int x, int y, bool vertical);


	int _Stride(int cIdx) const { return cIdx == 0 ? fWidth : fStrideC; }
	int _ChromaTBs() const
	{
		return fChromaArrayType == 0 ? 0 : fChromaArrayType == 2 ? 2 : 1;
	}
	int _ChromaMode(int luma) const
	{
		return fChromaArrayType == 2 ? kChroma422Map[luma] : luma;
	}
	int _ChromaLog2(int log2) const { return log2 - fShiftW; }
	bool _ChromaAt(int n) const
	{
		return _ChromaTBs() > 0 && (n > 4 || fChromaArrayType == 3);
	}
	bool _ChromaSecond(int n, bool split) const
	{
		return fChromaArrayType == 2 && (!split || n == 8);
	}
	int _BlockQP(int cIdx) const { return cIdx == 0 ? fQpY : fQpC; }

	int fWidth = 0;
	int fHeight = 0;
	int fChromaArrayType = 1;
	int fShiftW = 1;
	int fShiftH = 1;
	int fStrideC = 0;
	int fBitDepth = 8;

	// SliceQpY, the Qp' of 8.6.1 behind it, and the chroma QP 8.7.2 filters by
	int fQp = 26;
	int fQpY = 26;
	int fQpC = 26;
	int fQpDeblockC = 26;
	int64_t fLambda = 1;
	// the same weight at eight bits, which the RDOQ weighs by
	int64_t fLambdaBase = 1;

	int fThreads = 1;
	bool fWavefront = false;

	const P* fSrc[3] = {};

	// The picture's reconstruction and, per 16x16 block, the luma mode and
	// the coding tree depth; per 4x4 block of each plane, luma then chroma,
	// whether it is reconstructed; per 4x4 luma block, where a transform
	// block begins. Shared with the wavefront's row workers, which are
	// copies of this encoder.
	struct Tables {
		std::vector<P> recon[3];
		std::vector<int> modes;
		std::vector<uint8_t> depth;
		std::vector<uint8_t> coded[2];
		std::vector<uint8_t> edges;
	};
	std::shared_ptr<Tables> fTables;
	P* fRecon[3] = {};
	int* fModes = nullptr;
	uint8_t* fDepth = nullptr;
	uint8_t* fCoded[2] = {};
	uint8_t* fEdges = nullptr;

	BitWriter fBits;
	CabacWriter fCabac;
	size_t fHint = 0;

	struct Scratch {
		P pred[32 * 32];
		P modePred[kModeShortlist][16 * 16];
		bool avail[4 * 32 + 1];
		int32_t residual[32 * 32];
		int32_t coef[32 * 32];
		int32_t reconCoef[32 * 32];
		int16_t scaled[32 * 32];
		int16_t inverse[32 * 32];
		int64_t num[32 * 32];
		int64_t cost[32 * 32];
		int64_t costZero[32 * 32];
		int64_t costSig[32 * 32];
		RefSamples base;
		RefSamples ref;
	} fScratch;

	CuState fBefore;
	CuState fKept;
	CuState fTuBase;
	CuState fTuKept;
	CuTransform fTu;
};

extern template class IntraEncoder<uint8_t>;
extern template class IntraEncoder<uint16_t>;

}	// namespace hevc::encoder
