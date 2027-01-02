/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * The coding tree and the mode, size and level decisions of the intra
 * encoder, ported from gen2brain/h265 (hevc/lossyenc.go, rdoq.go,
 * intrapred.go and transformenc.go).
 */

#include "encoder/intra_encoder.h"
#include "encoder/residual_writer.h"

#include "decoding/transform.h"

#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

namespace hevc::encoder {

namespace {

// 8.4.4.2.2: fills what is not available from its neighbour in scan order.
void
substitute(RefSamples& r, const bool* avail, int bitDepth)
{
	int count = 4 * r.n + 1;
	int first = -1;
	for (int i = 0; i < count; i++) {
		if (avail[i]) {
			first = i;
			break;
		}
	}
	if (first < 0) {
		std::fill_n(r.s, count, 1 << (bitDepth - 1));
		return;
	}
	r.s[0] = r.s[first];
	for (int i = 1; i < count; i++) {
		if (!avail[i])
			r.s[i] = r.s[i - 1];
	}
}


// filterFlag of 8.4.4.2.3.
bool
filter_flag(int mode, int n, int cIdx, int chromaArrayType)
{
	if ((cIdx != 0 && chromaArrayType != 3) || mode == kIntraDC || n == 4)
		return false;
	int threshold;
	switch (n) {
		case 8:
			threshold = 7;
			break;
		case 16:
			threshold = 1;
			break;
		case 32:
			threshold = 0;
			break;
		default:
			return false;
	}
	return std::min(std::abs(mode - kIntraVer), std::abs(mode - kIntraHor))
		> threshold;
}


// 8.4.4.2.3 with strong_intra_smoothing_enabled_flag off, as the SPS has it.
void
filter_ref(RefSamples& r, int mode, int cIdx, int chromaArrayType)
{
	if (!filter_flag(mode, r.n, cIdx, chromaArrayType))
		return;
	int count = 4 * r.n;
	int32_t filtered[4 * 32 + 1];
	filtered[0] = r.s[0];
	filtered[count] = r.s[count];
	for (int i = 1; i < count; i++)
		filtered[i] = (r.s[i - 1] + 2 * r.s[i] + r.s[i + 1] + 2) >> 2;
	std::copy_n(filtered, count + 1, r.s);
}


template<typename P>
P
clip1(int32_t v, int bitDepth)
{
	return static_cast<P>(clip3(v, 0, (1 << bitDepth) - 1));
}


template<typename P>
void
predict_planar(P* dst, const RefSamples& r)
{
	int n = r.n;
	int shift = log2_of(n) + 1;
	int32_t topRight = r.top(n);
	int32_t bottomLeft = r.left(n);
	for (int y = 0; y < n; y++) {
		int32_t left = r.left(y);
		for (int x = 0; x < n; x++) {
			dst[y * n + x] = static_cast<P>(((n - 1 - x) * left
				+ (x + 1) * topRight + (n - 1 - y) * r.top(x)
				+ (y + 1) * bottomLeft + n) >> shift);
		}
	}
}


template<typename P>
void
predict_dc(P* dst, const RefSamples& r, int cIdx)
{
	int n = r.n;
	int32_t sum = 0;
	for (int i = 0; i < n; i++)
		sum += r.top(i) + r.left(i);
	int32_t dc = (sum + n) >> (log2_of(n) + 1);
	std::fill_n(dst, n * n, static_cast<P>(dc));
	if (cIdx != 0 || n >= 32)
		return;
	dst[0] = static_cast<P>((r.left(0) + 2 * dc + r.top(0) + 2) >> 2);
	for (int x = 1; x < n; x++)
		dst[x] = static_cast<P>((r.top(x) + 3 * dc + 2) >> 2);
	for (int y = 1; y < n; y++)
		dst[y * n] = static_cast<P>((r.left(y) + 3 * dc + 2) >> 2);
}


template<typename P>
void
predict_angular(P* dst, const RefSamples& r, int mode, int cIdx, int bitDepth)
{
	int n = r.n;
	int32_t angle = kIntraPredAngle[mode - 2];
	bool vertical = mode >= 18;

	// ref[] of 8.4.4.2.6, with index 0 at kBase
	constexpr int kBase = 64;
	int32_t ref[3 * 64];
	int m = angle >= 0 ? 2 * n : n;
	int origin = 2 * n;
	if (vertical) {
		for (int x = 0; x <= m; x++)
			ref[kBase + x] = r.s[origin + x];
	} else {
		for (int x = 0; x <= m; x++)
			ref[kBase + x] = r.s[origin - x];
	}
	if (angle < 0) {
		int limit = (n * angle) >> 5;
		if (limit < -1) {
			int32_t inverse = kIntraInvAngle[mode - 11];
			for (int x = -1; x >= limit; x--) {
				int i = (x * inverse + 128) >> 8;
				ref[kBase + x] = i == 0 ? r.s[origin]
					: vertical ? r.s[origin - i] : r.s[origin + i];
			}
		}
	}

	// a horizontal mode is the vertical one transposed: rows b of the
	// prediction become its columns
	ptrdiff_t rowStep = vertical ? n : 1;
	ptrdiff_t sampleStep = vertical ? 1 : n;
	for (int b = 0; b < n; b++) {
		int index = ((b + 1) * angle) >> 5;
		int32_t fact = ((b + 1) * angle) & 31;
		const int32_t* row = ref + kBase + index + 1;
		P* out = dst + b * rowStep;
		if (fact == 0) {
			for (int a = 0; a < n; a++)
				out[a * sampleStep] = static_cast<P>(row[a]);
		} else {
			for (int a = 0; a < n; a++) {
				out[a * sampleStep] = static_cast<P>(((32 - fact) * row[a]
					+ fact * row[a + 1] + 16) >> 5);
			}
		}
	}

	// the boundary smoothing of 8.4.4.2.6
	if (cIdx != 0 || n >= 32)
		return;
	if (mode == kIntraVer) {
		for (int y = 0; y < n; y++) {
			dst[y * n] = clip1<P>(r.top(0) + ((r.left(y) - r.corner()) >> 1),
				bitDepth);
		}
	} else if (mode == kIntraHor) {
		for (int x = 0; x < n; x++) {
			dst[x] = clip1<P>(r.left(0) + ((r.top(x) - r.corner()) >> 1),
				bitDepth);
		}
	}
}


// 8.4.4.2.4 to 8.4.4.2.6 into an n x n block.
template<typename P>
void
intra_predict(P* dst, const RefSamples& r, int mode, int cIdx, int bitDepth)
{
	if (mode == kIntraPlanar)
		predict_planar(dst, r);
	else if (mode == kIntraDC)
		predict_dc(dst, r, cIdx);
	else
		predict_angular(dst, r, mode, cIdx, bitDepth);
}


// One forward DCT of N points, unshifted: out[k] = sum of the basis row of k
// times in[]. The even and odd halves are split off as in the inverse of
// 8.6.4.2, which takes the same products in fewer multiplications; the sums
// are exact, so they equal the matrix product.
template<int N>
void
dct_1d(const int32_t* in, ptrdiff_t inStride, int32_t* out)
{
	constexpr int kHalf = N / 2;
	constexpr int kRow = 32 / N;
	int32_t even[kHalf];
	int32_t odd[kHalf];
	for (int x = 0; x < kHalf; x++) {
		int32_t a = in[x * inStride];
		int32_t b = in[(N - 1 - x) * inStride];
		even[x] = a + b;
		odd[x] = a - b;
	}
	if constexpr (N == 2) {
		out[0] = 64 * even[0];
		out[1] = 64 * odd[0];
	} else {
		int32_t evenOut[kHalf];
		dct_1d<kHalf>(even, 1, evenOut);
		for (int m = 0; m < kHalf; m++)
			out[2 * m] = evenOut[m];
		for (int k = 1; k < N; k += 2) {
			const int8_t* basis = kTransMatrix[k * kRow];
			int32_t sum = 0;
			for (int x = 0; x < kHalf; x++)
				sum += basis[x] * odd[x];
			out[k] = sum;
		}
	}
}


// The forward DCT of 8.6.4.2 run backwards, rows then columns. The sums stay
// inside 32 bits up to 12-bit samples.
template<int N>
void
forward_dct(int32_t* dst, const int32_t* src, int bitDepth)
{
	constexpr int kLog2 = log2_of(N);
	int shift1 = kLog2 + bitDepth - 9;
	constexpr int kShift2 = kLog2 + 6;
	int32_t mid[N * N];
	int32_t sums[N];
	for (int y = 0; y < N; y++) {
		dct_1d<N>(src + y * N, 1, sums);
		for (int k = 0; k < N; k++)
			mid[y * N + k] = (sums[k] + (1 << (shift1 - 1))) >> shift1;
	}
	for (int k = 0; k < N; k++) {
		dct_1d<N>(mid + k, N, sums);
		for (int v = 0; v < N; v++)
			dst[v * N + k] = (sums[v] + (1 << (kShift2 - 1))) >> kShift2;
	}
}


void
forward_transform(int32_t* dst, const int32_t* src, int n, int bitDepth)
{
	switch (n) {
		case 4:
			forward_dct<4>(dst, src, bitDepth);
			break;
		case 8:
			forward_dct<8>(dst, src, bitDepth);
			break;
		case 16:
			forward_dct<16>(dst, src, bitDepth);
			break;
		default:
			forward_dct<32>(dst, src, bitDepth);
			break;
	}
}


void
forward_dst4(int32_t* dst, const int32_t* src, int bitDepth)
{
	int shift1 = bitDepth - 7;
	int shift2 = 8;
	int32_t mid[16];
	for (int y = 0; y < 4; y++) {
		for (int k = 0; k < 4; k++) {
			int32_t sum = 0;
			for (int x = 0; x < 4; x++)
				sum += kDstMatrix[k][x] * src[y * 4 + x];
			mid[y * 4 + k] = (sum + (1 << (shift1 - 1))) >> shift1;
		}
	}
	for (int k = 0; k < 4; k++) {
		for (int v = 0; v < 4; v++) {
			int32_t sum = 0;
			for (int y = 0; y < 4; y++)
				sum += kDstMatrix[v][y] * mid[y * 4 + k];
			dst[v * 4 + k] = (sum + (1 << (shift2 - 1))) >> shift2;
		}
	}
}


// The multiplier of 8.6.3 run backwards, and the shift behind it.
void
quant_scale(int n, int qp, int bitDepth, int64_t& scale, int& qbits)
{
	qbits = 14 + qp / 6 + 15 - bitDepth - log2_of(n);
	int64_t level = kLevelScale[qp % 6];
	scale = ((int64_t(1) << 20) + level / 2) / level;
}


void
quantize(int32_t* dst, const int32_t* src, int n, int qp, int bitDepth)
{
	int64_t scale;
	int qbits;
	quant_scale(n, qp, bitDepth, scale, qbits);
	int64_t offset = (int64_t(1) << qbits) / 3;
	for (int i = 0; i < n * n; i++) {
		int64_t level = std::min(
			(std::abs(static_cast<int64_t>(src[i])) * scale + offset) >> qbits,
			int64_t(0x7fff));
		dst[i] = static_cast<int32_t>(src[i] < 0 ? -level : level);
	}
}


// The flat scaling of 8.6.3 into the 16 bits the inverse transform reads,
// and the extent of what it scaled.
CoeffExtent
dequantize(int16_t* dst, const int32_t* coef, int n, int qp, int bitDepth)
{
	int shift = bitDepth + log2_of(n) + 10 - 15;
	int64_t scale = static_cast<int64_t>(kLevelScale[qp % 6]) << (qp / 6);
	int64_t round = int64_t(1) << (shift - 1);
	CoeffExtent extent;
	for (int i = 0; i < n * n; i++) {
		if (coef[i] == 0) {
			dst[i] = 0;
			continue;
		}
		int64_t v = (coef[i] * 16 * scale + round) >> shift;
		dst[i] = static_cast<int16_t>(v < -32768 ? -32768 : v > 32767 ? 32767
			: v);
		extent.max_x = std::max(extent.max_x, i % n);
		extent.max_y = std::max(extent.max_y, i / n);
	}
	return extent;
}


bool
has_coefficients(const int32_t* coef, int count)
{
	for (int i = 0; i < count; i++) {
		if (coef[i] != 0)
			return true;
	}
	return false;
}


// int64 arithmetic that stops at the limits instead of wrapping. The squared
// error of a large coefficient at a high QP does not fit in 64 bits; wrapped,
// it made dropping the coefficient look free, and a flat white area came out
// grey. Where nothing overflows, the results are the plain sums and products.
int64_t
saturated_add(int64_t a, int64_t b)
{
	int64_t sum;
	if (__builtin_add_overflow(a, b, &sum))
		return a > 0 ? INT64_MAX : INT64_MIN;
	return sum;
}


int64_t
saturated_mul(int64_t a, int64_t b)
{
	int64_t product;
	if (__builtin_mul_overflow(a, b, &product))
		return (a < 0) != (b < 0) ? INT64_MIN : INT64_MAX;
	return product;
}


// The remaining binarisation of 9.3.3.11, all of it bypass.
int64_t
remaining_bits(int32_t v, int rice)
{
	if (v < (3 << rice))
		return static_cast<int64_t>((v >> rice) + 1 + rice) << kRateShift;
	int k = 0;
	while (v >= (((1 << (k + 1)) + 2) << rice))
		k++;
	return static_cast<int64_t>(2 * k + 4 + rice) << kRateShift;
}


// The candidate list of 8.4.2. A block on the top edge of its coding tree
// block has no candidate above it.
void
most_probable_modes(const int* modes, int blocksWide, int x,
	int y, int cand[3])
{
	int candA = x > 0 ? modes[y * blocksWide + x - 1] : kIntraDC;
	int candB = y > 0 && y % 4 != 0 ? modes[(y - 1) * blocksWide + x]
		: kIntraDC;
	if (candA == candB && candA < 2) {
		cand[0] = kIntraPlanar;
		cand[1] = kIntraDC;
		cand[2] = kIntraVer;
	} else if (candA == candB) {
		cand[0] = candA;
		cand[1] = 2 + (candA + 29) % 32;
		cand[2] = 2 + (candA - 2 + 1) % 32;
	} else {
		cand[0] = candA;
		cand[1] = candB;
		if (candA != kIntraPlanar && candB != kIntraPlanar)
			cand[2] = kIntraPlanar;
		else if (candA != kIntraDC && candB != kIntraDC)
			cand[2] = kIntraDC;
		else
			cand[2] = kIntraVer;
	}
}


void
intra_luma_mode(CabacWriter& w, int mode, const int cand[3])
{
	for (int i = 0; i < 3; i++) {
		if (mode != cand[i])
			continue;
		w.encode_bin(kCtxPrevIntraLumaPredFlag, 1);
		if (i == 0) {
			w.encode_bypass(0);
		} else {
			w.encode_bypass(1);
			w.encode_bypass(static_cast<uint32_t>(i - 1));
		}
		return;
	}
	w.encode_bin(kCtxPrevIntraLumaPredFlag, 0);
	int rem = mode;
	for (int i = 0; i < 3; i++) {
		if (mode > cand[i])
			rem--;
	}
	w.encode_bypass_bits(static_cast<uint32_t>(rem), 5);
}


void
hadamard8(int32_t* v)
{
	int32_t t[8];
	for (int i = 0; i < 4; i++) {
		t[i] = v[i] + v[i + 4];
		t[i + 4] = v[i] - v[i + 4];
	}
	int32_t u[8];
	for (int o = 0; o < 8; o += 4) {
		u[o] = t[o] + t[o + 2];
		u[o + 1] = t[o + 1] + t[o + 3];
		u[o + 2] = t[o] - t[o + 2];
		u[o + 3] = t[o + 1] - t[o + 3];
	}
	for (int o = 0; o < 8; o += 2) {
		v[o] = u[o] + u[o + 1];
		v[o + 1] = u[o] - u[o + 1];
	}
}


template<typename P>
int64_t
satd8x8(const P* src, int srcStride, const P* pred, int predStride)
{
	// The 2-D transform is separable, so the columns are taken first, eight
	// at a time across whole rows, and then each row in place.
	int32_t d[8][8];
	for (int j = 0; j < 8; j++) {
		for (int i = 0; i < 8; i++)
			d[j][i] = int32_t(src[j * srcStride + i])
				- int32_t(pred[j * predStride + i]);
	}
	for (int i = 0; i < 8; i++) {
		int32_t t0 = d[0][i] + d[4][i], t4 = d[0][i] - d[4][i];
		int32_t t1 = d[1][i] + d[5][i], t5 = d[1][i] - d[5][i];
		int32_t t2 = d[2][i] + d[6][i], t6 = d[2][i] - d[6][i];
		int32_t t3 = d[3][i] + d[7][i], t7 = d[3][i] - d[7][i];
		int32_t u0 = t0 + t2, u2 = t0 - t2, u1 = t1 + t3, u3 = t1 - t3;
		int32_t u4 = t4 + t6, u6 = t4 - t6, u5 = t5 + t7, u7 = t5 - t7;
		d[0][i] = u0 + u1;
		d[1][i] = u0 - u1;
		d[2][i] = u2 + u3;
		d[3][i] = u2 - u3;
		d[4][i] = u4 + u5;
		d[5][i] = u4 - u5;
		d[6][i] = u6 + u7;
		d[7][i] = u6 - u7;
	}
	int64_t sum = 0;
	for (int j = 0; j < 8; j++) {
		hadamard8(d[j]);
		for (int i = 0; i < 8; i++)
			sum += std::abs(d[j][i]);
	}
	return sum;
}


template<typename T>
void
save_rect(T* dst, const T* src, int stride, int x, int y, int w, int h)
{
	for (int j = 0; j < h; j++)
		std::copy_n(src + (y + j) * stride + x, w, dst + j * w);
}


template<typename T>
void
load_rect(T* dst, const T* src, int stride, int x, int y, int w, int h)
{
	for (int j = 0; j < h; j++)
		std::copy_n(src + j * w, w, dst + (y + j) * stride + x);
}


template<typename T>
void
regrow(std::vector<T>& v, size_t n)
{
	v.assign(n, T());
}

}	// namespace


// #pragma mark - slice


template<typename P>
std::vector<uint8_t>
IntraEncoder<P>::Slice(const P* y, const P* cb, const P* cr, int width,
	int height, Chroma chroma, int qp, int bitDepth, int threads)
{
	fWidth = width;
	fHeight = height;
	fSrc[0] = y;
	fSrc[1] = cb;
	fSrc[2] = cr;
	fBitDepth = sizeof(P) == 1 ? 8 : std::max(bitDepth, 8);
	switch (chroma) {
		case Chroma::k420:
			fChromaArrayType = 1;
			fShiftW = fShiftH = 1;
			break;
		case Chroma::k422:
			fChromaArrayType = 2;
			fShiftW = 1;
			fShiftH = 0;
			break;
		case Chroma::k444:
			fChromaArrayType = 3;
			fShiftW = fShiftH = 0;
			break;
		case Chroma::kMono:
			fChromaArrayType = 0;
			fShiftW = fShiftH = 0;
			break;
	}
	fStrideC = width >> fShiftW;
	fThreads = threads;
	return _CodeSlice(qp);
}


template<typename P>
std::vector<uint8_t>
IntraEncoder<P>::_CodeSlice(int qp)
{
	_Reset(qp);

	int rows = ctb_count(fHeight);
	int cols = ctb_count(fWidth);
	fWavefront = fThreads > 1 && rows > 1 && cols > 1;
	std::vector<std::vector<uint8_t>> substreams;
	if (fWavefront) {
		try {
			substreams = _EncodeWavefront(rows, cols, std::min(fThreads, rows));
		} catch (const std::system_error&) {
			// not every thread could be started: code the picture on this one
			fWavefront = false;
			_Reset(qp);
		}
	}
	if (!fWavefront) {
		fBits = BitWriter();
		fBits.data.reserve(fHint);
		fCabac.init(&fBits, fQp);
		for (int k = 0; k < rows; k++) {
			for (int x = 0; x < cols; x++) {
				_Tree(x * 64, k * 64, 6, 0);
				fCabac.encode_terminate(k == rows - 1 && x == cols - 1);
			}
		}
		substreams.push_back(std::move(fCabac.bytes()));
	}

	_DeblockRecon();

	std::vector<uint8_t> out = _SliceRBSP(substreams);
	fHint = out.size() + out.size() / 8;
	return out;
}


// The row progress the wavefront synchronises on: done[k] counts the coding
// tree blocks of row k that are reconstructed, and contexts[k] is the state
// 9.3.1 hands to the row below, valid once done[k] reaches two.
struct Wave {
	std::mutex lock;
	std::condition_variable changed;
	std::vector<int> done;
	std::vector<std::array<uint8_t, kContexts>> contexts;
	bool failed = false;

	explicit Wave(int rows) : done(rows, 0), contexts(rows) {}

	// Waits until row k has n blocks; false when another row failed.
	bool Await(int k, int n)
	{
		std::unique_lock<std::mutex> hold(lock);
		changed.wait(hold, [&] { return done[k] >= n || failed; });
		return !failed;
	}

	void Advance(int k, int n, const uint8_t* state = nullptr)
	{
		{
			std::lock_guard<std::mutex> hold(lock);
			if (state != nullptr)
				std::copy_n(state, kContexts, contexts[k].data());
			done[k] = n;
		}
		changed.notify_all();
	}

	void Fail()
	{
		{
			std::lock_guard<std::mutex> hold(lock);
			failed = true;
		}
		changed.notify_all();
	}
};


// 7.3.8.1 with the coding tree block rows coded at once, each two blocks
// behind the row above, which carries 9.3.1's contexts down and leaves the
// samples 8.4.4.2.2 reads reconstructed. Each worker is a copy of this
// encoder: the picture's tables stay shared, the writers and the scratch
// are its own. The output does not depend on the number of workers.
template<typename P>
std::vector<std::vector<uint8_t>>
IntraEncoder<P>::_EncodeWavefront(int rows, int cols, int workers)
{
	Wave wave(rows);
	std::vector<std::vector<uint8_t>> substreams(rows);
	std::vector<std::exception_ptr> errors(workers);
	auto work = [&](int id) {
		try {
			auto row = std::make_unique<IntraEncoder<P>>(*this);
			for (int k = id; k < rows; k += workers) {
				if (!row->_WaveRow(wave, k, rows, cols, substreams[k]))
					return;
			}
		} catch (...) {
			errors[id] = std::current_exception();
			wave.Fail();
		}
	};

	std::vector<std::thread> threads;
	try {
		for (int id = 1; id < workers; id++)
			threads.emplace_back(work, id);
	} catch (...) {
		// the rows of a worker that did not start would never come: stop
		// the others and let the caller code the picture without threads
		wave.Fail();
		for (std::thread& thread : threads)
			thread.join();
		throw;
	}
	work(0);
	for (std::thread& thread : threads)
		thread.join();
	for (const std::exception_ptr& error : errors) {
		if (error)
			std::rethrow_exception(error);
	}
	return substreams;
}


template<typename P>
bool
IntraEncoder<P>::_WaveRow(Wave& wave, int k, int rows, int cols,
	std::vector<uint8_t>& substream)
{
	fBits = BitWriter();
	fCabac.init(&fBits, fQp);
	if (k > 0) {
		if (!wave.Await(k - 1, std::min(2, cols)))
			return false;
		std::copy_n(wave.contexts[k - 1].data(), kContexts, fCabac.state);
	}
	for (int x = 0; x < cols; x++) {
		if (k > 0 && !wave.Await(k - 1, std::min(x + 2, cols)))
			return false;
		_Tree(x * 64, k * 64, 6, 0);
		bool last = k == rows - 1 && x == cols - 1;
		fCabac.encode_terminate(last);
		wave.Advance(k, x + 1, x == std::min(1, cols - 1) ? fCabac.state
			: nullptr);
		// end_of_subset_one_bit
		if (!last && x == cols - 1)
			fCabac.encode_terminate(1);
	}
	substream = std::move(fCabac.bytes());
	return true;
}


// The slice segment header in front of the slice data.
template<typename P>
std::vector<uint8_t>
IntraEncoder<P>::_SliceRBSP(const std::vector<std::vector<uint8_t>>& data)
	const
{
	BitWriter w;
	w.bit(1);		// first_slice_segment_in_pic_flag
	w.bit(0);		// no_output_of_prior_pics_flag
	w.ue(0);		// slice_pic_parameter_set_id
	w.ue(2);		// slice_type: I
	w.se(fQp - 26);
	// slice_loop_filter_across_slices_enabled_flag, there while a loop
	// filter is on
	w.bit(1);
	if (fWavefront) {
		// 7.4.7.1 counts the entry points in the bytes a decoder sees, with
		// the emulation prevention of 7.3.1.1; the header ends on a set bit,
		// so no run of zeros carries over into the data
		std::vector<uint32_t> sizes;
		int zeros = 0;
		for (size_t i = 0; i < data.size(); i++) {
			uint32_t n = 0;
			for (uint8_t b : data[i]) {
				if (zeros == 2 && b <= 3) {
					n++;
					zeros = 0;
				}
				n++;
				zeros = b == 0 ? zeros + 1 : 0;
			}
			if (i + 1 < data.size())
				sizes.push_back(n);
		}
		w.ue(static_cast<uint32_t>(sizes.size()));
		if (!sizes.empty()) {
			uint32_t largest = *std::max_element(sizes.begin(), sizes.end());
			int bits = 1;
			while ((largest >> bits) != 0)
				bits++;
			w.ue(bits - 1);
			for (uint32_t n : sizes)
				w.bits(n - 1, bits);
		}
	}
	w.rbsp_trailing_bits();

	std::vector<uint8_t> out = std::move(w.data);
	for (const std::vector<uint8_t>& substream : data)
		out.insert(out.end(), substream.begin(), substream.end());
	return out;
}


template<typename P>
void
IntraEncoder<P>::_Reset(int qp)
{
	int offset = 6 * (fBitDepth - 8);
	fQp = qp;
	fQpY = qp + offset;
	fQpDeblockC = chroma_qp(clip3(qp, 0, 57), fChromaArrayType);
	fQpC = chroma_qp(clip3(qp, -offset, 57), fChromaArrayType) + offset;
	fLambda = kLambda[fQpY];
	fLambdaBase = kLambda[qp];

	size_t lumaSize = static_cast<size_t>(fWidth) * fHeight;
	size_t chromaSize = fChromaArrayType == 0 ? 0
		: lumaSize >> (fShiftW + fShiftH);
	if (fTables == nullptr)
		fTables = std::make_shared<Tables>();
	Tables& t = *fTables;
	for (int c = 0; c < 3; c++) {
		regrow(t.recon[c], c == 0 ? lumaSize : chromaSize);
		fRecon[c] = t.recon[c].data();
	}
	regrow(t.modes, lumaSize / 256);
	regrow(t.depth, lumaSize / 256);
	regrow(t.coded[0], lumaSize / 16);
	regrow(t.coded[1], chromaSize / 16);
	regrow(t.edges, lumaSize / 16);
	fModes = t.modes.data();
	fDepth = t.depth.data();
	fCoded[0] = t.coded[0].data();
	fCoded[1] = t.coded[1].data();
	fEdges = t.edges.data();
}


// #pragma mark - coding tree


// The coding quadtree of 7.3.8.4. A whole 32x32 chooses its own size; a
// block at the picture edge splits without a flag.
template<typename P>
void
IntraEncoder<P>::_Tree(int x0, int y0, int log2Size, int depth)
{
	if (log2Size == 4) {
		_Leaf(x0, y0, depth, -1);
		return;
	}
	int size = 1 << log2Size;
	if (x0 + size <= fWidth && y0 + size <= fHeight) {
		if (log2Size == 5) {
			_CuSize(x0, y0, depth);
			return;
		}
		fCabac.encode_bin(kCtxSplitCodingUnitFlag + _SplitCtx(x0, y0, depth),
			1);
	}
	int half = size / 2;
	for (int i = 0; i < 4; i++) {
		int x = x0 + (i & 1) * half;
		int y = y0 + (i >> 1) * half;
		if (x < fWidth && y < fHeight)
			_Tree(x, y, log2Size - 1, depth + 1);
	}
}


// Codes a whole 32x32 block both ways and keeps the cheaper: one coding unit
// of its own, or four 16x16 ones.
template<typename P>
void
IntraEncoder<P>::_CuSize(int x0, int y0, int depth)
{
	size_t base = fBits.data.size();
	int64_t start = fCabac.rate;
	int ctx = kCtxSplitCodingUnitFlag + _SplitCtx(x0, y0, depth);

	// Both arms pick their first mode by searching the same top-left 16x16
	// against the same reconstruction, so the search is done once for both.
	int cand[3];
	most_probable_modes(fModes, fWidth / 16, x0 / 16, y0 / 16, cand);
	int mode = _LumaMode(x0, y0, cand);

	_Save(fBefore, x0, y0, base);
	fCabac.encode_bin(ctx, 0);
	_Cu32(x0, y0, depth, mode);
	if (fTu.Flat())
		return;

	int64_t whole = _RdCost(_CuDistortion(x0, y0, 32), fCabac.rate - start);
	_Save(fKept, x0, y0, base);
	_Load(fBefore, x0, y0, base);
	fCabac.encode_bin(ctx, 1);

	// Both halves of the cost only grow with each quadrant, so a split that
	// has already lost is abandoned where it stands.
	int64_t split = 0;
	for (int i = 0; i < 4; i++) {
		int x = x0 + (i & 1) * 16;
		int y = y0 + (i >> 1) * 16;
		_Leaf(x, y, depth + 1, i == 0 ? mode : -1);
		split += _CuDistortion(x, y, 16);
		if (_RdCost(split, fCabac.rate - start) > whole) {
			_Load(fKept, x0, y0, base);
			return;
		}
	}
	if (whole <= _RdCost(split, fCabac.rate - start))
		_Load(fKept, x0, y0, base);
}


template<typename P>
int
IntraEncoder<P>::_SplitCtx(int x0, int y0, int depth) const
{
	int blocksWide = fWidth / 16;
	int ctx = 0;
	if (x0 > 0 && fDepth[y0 / 16 * blocksWide + (x0 - 1) / 16] > depth)
		ctx++;
	if (y0 > 0 && fDepth[(y0 - 1) / 16 * blocksWide + x0 / 16] > depth)
		ctx++;
	return ctx;
}


// A 16x16 coding unit, whose transform tree splits to 8x8 and then to 4x4
// where that is cheaper. A negative mode is searched for.
template<typename P>
void
IntraEncoder<P>::_Leaf(int x0, int y0, int depth, int mode)
{
	int blocksWide = fWidth / 16;
	int cand[3];
	most_probable_modes(fModes, blocksWide, x0 / 16, y0 / 16, cand);
	if (mode < 0)
		mode = _LumaMode(x0, y0, cand);

	Tu8Plan tus[4];
	for (int i = 0; i < 4; i++)
		tus[i] = _Tu8(x0 + (i & 1) * 8, y0 + (i >> 1) * 8, mode);

	bool root[2][2] = {};
	for (int i = 0; i < 4; i++) {
		int x = x0 + (i & 1) * 8;
		int y = y0 + (i >> 1) * 8;
		for (int c = 0; c < 2; c++) {
			root[c][0] = root[c][0] || tus[i].cbfC8[c][0]
				|| tus[i].cbfC8[c][1];
		}
		if (!tus[i].split) {
			_MarkTU(x, y, 8);
			continue;
		}
		for (int j = 0; j < 4; j++)
			_MarkTU(x + (j & 1) * 4, y + (j >> 1) * 4, 4);
	}

	fCabac.encode_bin(kCtxPartMode, 1);
	intra_luma_mode(fCabac, mode, cand);
	_ChromaPredMode(fCabac);
	fCabac.encode_bin(kCtxSplitTransformFlag + 1, 1);
	_ChromaCbf(fCabac, 0, root, root, _ChromaSecond(16, true));
	for (int i = 0; i < 4; i++)
		_Tu8Code(fCabac, tus[i], mode, root);

	int index = y0 / 16 * blocksWide + x0 / 16;
	fModes[index] = mode;
	fDepth[index] = static_cast<uint8_t>(depth);
}


// A 32x32 coding unit, choosing between one transform unit of its own size
// and four 16x16 ones. A negative mode is searched for.
template<typename P>
void
IntraEncoder<P>::_Cu32(int x0, int y0, int depth, int mode)
{
	int blocksWide = fWidth / 16;
	int cand[3];
	most_probable_modes(fModes, blocksWide, x0 / 16, y0 / 16, cand);
	if (mode < 0)
		mode = _LumaMode(x0, y0, cand);

	CuTransform& t = fTu;
	size_t base = fBits.data.size();
	_Save(fTuBase, x0, y0, base);

	Block block;
	block.x = x0;
	block.y = y0;
	block.n = 32;
	block.mode = mode;
	BlockResult result = _CodeBlock(block, true);
	std::copy_n(result.coef, 32 * 32, t.y32);
	t.whole = result.cbf;
	_CodeChroma(x0, y0, 5, mode, t.c32[0], t.c32[1], t.wholeC);
	t.split = false;
	int64_t whole = _RdCost(_CuDistortion(x0, y0, 32), _Tu32Rate(mode));

	_Save(fTuKept, x0, y0, base);
	_Load(fTuBase, x0, y0, base);

	for (int i = 0; i < 4; i++) {
		block.x = x0 + (i & 1) * 16;
		block.y = y0 + (i >> 1) * 16;
		block.n = 16;
		result = _CodeBlock(block, true);
		std::copy_n(result.coef, 16 * 16, t.y[i]);
		t.quad[i] = result.cbf;
		_CodeChroma(block.x, block.y, 4, mode, t.c[0][i], t.c[1][i],
			t.quadC[i]);
	}
	t.split = true;
	if (whole <= _RdCost(_CuDistortion(x0, y0, 32), _Tu32Rate(mode))) {
		t.split = false;
		_Load(fTuKept, x0, y0, base);
	}

	if (t.split) {
		for (int i = 0; i < 4; i++)
			_MarkTU(x0 + (i & 1) * 16, y0 + (i >> 1) * 16, 16);
	} else {
		_MarkTU(x0, y0, 32);
	}

	intra_luma_mode(fCabac, mode, cand);
	_ChromaPredMode(fCabac);
	_Tu32Tree(fCabac, mode);

	for (int j = 0; j < 2; j++) {
		for (int i = 0; i < 2; i++) {
			int index = (y0 / 16 + j) * blocksWide + x0 / 16 + i;
			fModes[index] = mode;
			fDepth[index] = static_cast<uint8_t>(depth);
		}
	}
}


// intra_chroma_pred_mode of 7.3.8.5, coded as 4: the luma mode itself.
template<typename P>
void
IntraEncoder<P>::_ChromaPredMode(CabacWriter& w) const
{
	if (_ChromaTBs() > 0)
		w.encode_bin(kCtxIntraChromaPredMode, 0);
}


// Codes the chroma transform blocks under a luma block of log2 samples at
// (x, y), and returns their coded block flags.
template<typename P>
void
IntraEncoder<P>::_CodeChroma(int x, int y, int log2, int mode, int32_t* cb,
	int32_t* cr, bool cbf[2][2])
{
	cbf[0][0] = cbf[0][1] = cbf[1][0] = cbf[1][1] = false;
	int cn = 1 << _ChromaLog2(log2);
	int32_t* dst[2] = { cb, cr };
	Block block;
	block.x = x >> fShiftW;
	block.n = cn;
	block.mode = _ChromaMode(mode);
	for (int c = 0; c < 2; c++) {
		block.cIdx = c + 1;
		for (int t = 0; t < _ChromaTBs(); t++) {
			block.y = (y >> fShiftH) + t * cn;
			BlockResult result = _CodeBlock(block, true);
			std::copy_n(result.coef, cn * cn, dst[c] + t * cn * cn);
			cbf[c][t] = result.cbf;
		}
	}
}


// cbf_cb and cbf_cr of 7.3.8.8, which up gates below the root.
template<typename P>
void
IntraEncoder<P>::_ChromaCbf(CabacWriter& w, int depth, const bool cbf[2][2],
	const bool up[2][2], bool second) const
{
	if (_ChromaTBs() == 0)
		return;
	for (int c = 0; c < 2; c++) {
		if (depth != 0 && !up[c][0])
			continue;
		w.encode_bin(kCtxCbfCbCr + depth, cbf[c][0]);
		if (second)
			w.encode_bin(kCtxCbfCbCr + depth, cbf[c][1]);
	}
}


// The chroma levels under one luma block. 7.3.8.10 codes both Cb blocks
// before either Cr one.
template<typename P>
void
IntraEncoder<P>::_ChromaResidual(CabacWriter& w, int log2, int mode,
	const int32_t* cb, const int32_t* cr, const bool cbf[2][2]) const
{
	int clog2 = _ChromaLog2(log2);
	int count = 1 << (2 * clog2);
	const int32_t* src[2] = { cb, cr };
	for (int c = 0; c < 2; c++) {
		for (int t = 0; t < _ChromaTBs(); t++) {
			if (cbf[c][t]) {
				encode_residual(w, src[c] + t * count, clog2, c + 1,
					_ChromaMode(mode), fChromaArrayType);
			}
		}
	}
}


template<typename P>
int64_t
IntraEncoder<P>::_Tu32Rate(int mode)
{
	CabacWriter w = fCabac.counter();
	_Tu32Tree(w, mode);
	return w.rate;
}


// The transform_tree of 7.3.8.8 for a 32x32 coding unit.
template<typename P>
void
IntraEncoder<P>::_Tu32Tree(CabacWriter& w, int mode)
{
	const CuTransform& t = fTu;
	bool root[2][2];
	std::memcpy(root, t.wholeC, sizeof(root));
	if (t.split) {
		std::memset(root, 0, sizeof(root));
		for (int i = 0; i < 4; i++) {
			for (int c = 0; c < 2; c++) {
				root[c][0] = root[c][0] || t.quadC[i][c][0]
					|| t.quadC[i][c][1];
			}
		}
	}

	w.encode_bin(kCtxSplitTransformFlag, t.split);
	_ChromaCbf(w, 0, root, root, _ChromaSecond(32, t.split));
	if (!t.split) {
		_CodedResidual(w, t.y32, t.whole, 5, mode, 0);
		_ChromaResidual(w, 5, mode, t.c32[0], t.c32[1], t.wholeC);
		return;
	}
	for (int i = 0; i < 4; i++) {
		w.encode_bin(kCtxSplitTransformFlag + 1, 0);
		_ChromaCbf(w, 1, t.quadC[i], root, _ChromaSecond(16, false));
		_CodedResidual(w, t.y[i], t.quad[i], 4, mode, 1);
		_ChromaResidual(w, 4, mode, t.c[0][i], t.c[1][i], t.quadC[i]);
	}
}


// cbf_luma and the levels behind it. Table 9-49 gives the flag its own
// context at the root of a transform tree.
template<typename P>
void
IntraEncoder<P>::_CodedResidual(CabacWriter& w, const int32_t* coef, bool cbf,
	int log2Size, int mode, int trafoDepth) const
{
	w.encode_bin(kCtxCbfLuma + (trafoDepth == 0 ? 1 : 0), cbf);
	if (cbf)
		encode_residual(w, coef, log2Size, 0, mode, fChromaArrayType);
}


template<typename P>
void
IntraEncoder<P>::_RateResidual(CabacWriter& w, const int32_t* coef, bool cbf,
	int log2Size, int mode) const
{
	w.encode_bin(kCtxCbfLuma, cbf);
	if (cbf)
		encode_residual(w, coef, log2Size, 0, mode, fChromaArrayType);
}


// One 8x8 quadrant of a 16x16 coding unit: one 8x8 transform or four 4x4
// ones, whichever codes cheaper.
template<typename P>
typename IntraEncoder<P>::Tu8Plan
IntraEncoder<P>::_Tu8(int x, int y, int mode)
{
	Tu8State before;
	Tu8State kept;
	_SaveTu8(before, x, y);

	Tu8Plan split;
	split.split = true;
	Block block;
	block.n = 4;
	block.mode = mode;
	block.dst = true;
	for (int j = 0; j < 4; j++) {
		block.x = x + (j & 1) * 4;
		block.y = y + (j >> 1) * 4;
		BlockResult result = _CodeBlock(block, true);
		std::copy_n(result.coef, 16, split.y[j]);
		split.cbfY[j] = result.cbf;
	}
	int64_t splitCost = _RdCost(_Distortion(0, x, y, 8,
		fRecon[0] + y * fWidth + x, fWidth), _Tu8Rate(split, mode));

	_SaveTu8(kept, x, y);
	_LoadTu8(before, x, y);

	Tu8Plan chosen;
	block.x = x;
	block.y = y;
	block.n = 8;
	block.dst = false;
	BlockResult result = _CodeBlock(block, true);
	std::copy_n(result.coef, 64, chosen.y8);
	chosen.cbfY8 = result.cbf;
	if (splitCost < _RdCost(_Distortion(0, x, y, 8,
			fRecon[0] + y * fWidth + x, fWidth),
			_Tu8Rate(chosen, mode))) {
		chosen = split;
		_LoadTu8(kept, x, y);
	}

	if (_ChromaTBs() == 0)
		return chosen;

	// The luma arms are weighed on luma alone, so the chroma is coded once
	// the split it has to follow is settled.
	if (!chosen.split || !_ChromaAt(4)) {
		_CodeChroma(x, y, 3, mode, chosen.c8[0], chosen.c8[1], chosen.cbfC8);
		return chosen;
	}
	for (int j = 0; j < 4; j++) {
		_CodeChroma(x + (j & 1) * 4, y + (j >> 1) * 4, 2, mode,
			chosen.c[0][j], chosen.c[1][j], chosen.cbfC[j]);
		for (int c = 0; c < 2; c++)
			chosen.cbfC8[c][0] = chosen.cbfC8[c][0] || chosen.cbfC[j][c][0];
	}
	return chosen;
}


// One 8x8 quadrant of a 16x16 coding unit: its split flag, the chroma flags
// 7.3.8.8 puts at this depth, and the levels behind them.
template<typename P>
void
IntraEncoder<P>::_Tu8Code(CabacWriter& w, const Tu8Plan& p, int mode,
	const bool up[2][2])
{
	w.encode_bin(kCtxSplitTransformFlag + 2, p.split);
	_ChromaCbf(w, 1, p.cbfC8, up, _ChromaSecond(8, p.split));
	if (!p.split) {
		_CodedResidual(w, p.y8, p.cbfY8, 3, mode, 1);
		_ChromaResidual(w, 3, mode, p.c8[0], p.c8[1], p.cbfC8);
		return;
	}

	bool deep = _ChromaAt(4);
	for (int j = 0; j < 4; j++) {
		if (deep)
			_ChromaCbf(w, 2, p.cbfC[j], p.cbfC8, false);
		_CodedResidual(w, p.y[j], p.cbfY[j], 2, mode, 2);
		if (deep)
			_ChromaResidual(w, 2, mode, p.c[0][j], p.c[1][j], p.cbfC[j]);
	}
	// 7.3.8.10 codes the one chroma block of the whole quadrant behind the
	// last of its luma blocks.
	if (!deep)
		_ChromaResidual(w, 3, mode, p.c8[0], p.c8[1], p.cbfC8);
}


template<typename P>
void
IntraEncoder<P>::_SaveTu8(Tu8State& s, int x, int y) const
{
	save_rect(s.y, fRecon[0], fWidth, x, y, 8, 8);
	save_rect(s.coded, fCoded[0], fWidth / 4, x / 4, y / 4, 2, 2);
}


template<typename P>
void
IntraEncoder<P>::_LoadTu8(const Tu8State& s, int x, int y)
{
	load_rect(fRecon[0], s.y, fWidth, x, y, 8, 8);
	load_rect(fCoded[0], s.coded, fWidth / 4, x / 4, y / 4, 2, 2);
}


// The luma mode of a 16x16 block: every mode by SATD of its prediction, then
// the best few coded in full.
template<typename P>
int
IntraEncoder<P>::_LumaMode(int x, int y, const int cand[3])
{
	Block block;
	block.x = x;
	block.y = y;
	block.n = 16;
	_PrepareRef(block);

	int shortlist[kModeShortlist];
	int64_t score[kModeShortlist];
	int slot[kModeShortlist];
	for (int i = 0; i < kModeShortlist; i++) {
		shortlist[i] = kIntraPlanar;
		score[i] = int64_t(1) << 62;
		slot[i] = i;
	}

	P* pred = fScratch.pred;
	// The smoothing has one outcome at a fixed size, so it is built once.
	bool filtered = false;
	for (int mode = kIntraPlanar; mode <= 34; mode++) {
		const RefSamples* ref = &fScratch.base;
		if (filter_flag(mode, 16, 0, fChromaArrayType)) {
			if (!filtered) {
				fScratch.ref = fScratch.base;
				filter_ref(fScratch.ref, mode, 0, fChromaArrayType);
				filtered = true;
			}
			ref = &fScratch.ref;
		}
		intra_predict(pred, *ref, mode, 0, fBitDepth);

		int64_t s = _Satd(x, y, pred, 16, score[kModeShortlist - 1]);
		for (int i = 0; i < kModeShortlist; i++) {
			if (s >= score[i])
				continue;
			// The prediction goes in the slot the evicted mode gives up.
			int free = slot[kModeShortlist - 1];
			for (int j = kModeShortlist - 1; j > i; j--) {
				shortlist[j] = shortlist[j - 1];
				score[j] = score[j - 1];
				slot[j] = slot[j - 1];
			}
			shortlist[i] = mode;
			score[i] = s;
			slot[i] = free;
			std::copy_n(pred, 16 * 16, fScratch.modePred[free]);
			break;
		}
	}

	int bestMode = shortlist[0];
	int64_t bestCost = -1;
	for (int i = 0; i < kModeShortlist; i++) {
		block.mode = shortlist[i];
		block.pred = fScratch.modePred[slot[i]];
		BlockResult result = _BlockData(block, false);

		// The rate only adds, so a mode whose distortion alone has lost is
		// not coded to find out what it costs.
		int64_t dist = _Distortion(0, x, y, 16, result.block, 16);
		if (bestCost >= 0 && _RdCost(dist, 0) >= bestCost)
			continue;
		int64_t cost = _RdCost(dist, _ModeRate(cand, shortlist[i],
			result.coef, result.cbf));
		if (bestCost < 0 || cost < bestCost) {
			bestMode = shortlist[i];
			bestCost = cost;
		}
	}
	return bestMode;
}


// The Hadamard transformed difference between the source and a prediction,
// 8x8 at a time, returned short once it reaches limit.
template<typename P>
int64_t
IntraEncoder<P>::_Satd(int x, int y, const P* pred, int n, int64_t limit) const
{
	int64_t sum = 0;
	for (int by = 0; by < n; by += 8) {
		for (int bx = 0; bx < n; bx += 8) {
			if (sum >= limit)
				return sum;
			sum += satd8x8(fSrc[0] + (y + by) * fWidth + x + bx, fWidth,
				pred + by * n + bx, n);
		}
	}
	return sum;
}


template<typename P>
int64_t
IntraEncoder<P>::_ModeRate(const int cand[3], int mode, const int32_t* coef,
	bool cbf)
{
	CabacWriter w = fCabac.counter();
	intra_luma_mode(w, mode, cand);
	w.encode_bin(kCtxCbfLuma, cbf);
	if (cbf)
		encode_residual(w, coef, 4, 0, mode, fChromaArrayType);
	return w.rate;
}


template<typename P>
int64_t
IntraEncoder<P>::_Tu8Rate(const Tu8Plan& plan, int mode)
{
	CabacWriter w = fCabac.counter();
	w.encode_bin(kCtxSplitTransformFlag + 2, plan.split);
	if (plan.split) {
		for (int i = 0; i < 4; i++)
			_RateResidual(w, plan.y[i], plan.cbfY[i], 2, mode);
	} else {
		_RateResidual(w, plan.y8, plan.cbfY8, 3, mode);
	}
	return w.rate;
}


// #pragma mark - costs


// Squared error against bits, both at kRateShift. The products are taken
// modulo 2^64 as the original does, which they never reach.
template<typename P>
int64_t
IntraEncoder<P>::_RdCost(int64_t dist, int64_t rate) const
{
	return static_cast<int64_t>((static_cast<uint64_t>(dist)
		<< (kRateShift + kLambdaShift)) + static_cast<uint64_t>(fLambda)
		* static_cast<uint64_t>(rate));
}


// The squared error between the source and block, a trial reconstruction or
// a window on the picture reconstruction.
template<typename P>
int64_t
IntraEncoder<P>::_Distortion(int cIdx, int x, int y, int n, const P* block,
	int blockStride) const
{
	int stride = _Stride(cIdx);
	const P* src = fSrc[cIdx] + y * stride + x;
	int64_t dist = 0;
	for (int j = 0; j < n; j++) {
		for (int i = 0; i < n; i++) {
			int64_t d = int64_t(src[j * stride + i])
				- int64_t(block[j * blockStride + i]);
			dist += d * d;
		}
	}
	return dist;
}


// The squared error of a block, chroma included, which is what the two arms
// of the size decision differ over.
template<typename P>
int64_t
IntraEncoder<P>::_CuDistortion(int x0, int y0, int n) const
{
	int64_t dist = _Distortion(0, x0, y0, n, fRecon[0] + y0 * fWidth
		+ x0, fWidth);
	int cx = x0 >> fShiftW;
	int cy = y0 >> fShiftH;
	int cn = n >> fShiftW;
	for (int c = 1; c < 3; c++) {
		for (int t = 0; t < _ChromaTBs(); t++) {
			int y = cy + t * cn;
			dist += _Distortion(c, cx, y, cn, fRecon[c] + y * fStrideC
				+ cx, fStrideC);
		}
	}
	return dist;
}


// #pragma mark - undo


template<typename P>
void
IntraEncoder<P>::_Save(CuState& s, int x0, int y0, size_t base)
{
	s.cabac = fCabac;
	s.bits.assign(fBits.data.begin() + base, fBits.data.end());
	s.cur = fBits.cur;
	s.nbits = fBits.nbits;

	int blocksWide = fWidth / 16;
	save_rect(s.y, fRecon[0], fWidth, x0, y0, 32, 32);
	save_rect(s.modes, fModes, blocksWide, x0 / 16, y0 / 16, 2, 2);
	save_rect(s.depth, fDepth, blocksWide, x0 / 16, y0 / 16, 2, 2);
	save_rect(s.codedY, fCoded[0], fWidth / 4, x0 / 4, y0 / 4, 8, 8);
	save_rect(s.edges, fEdges, fWidth / 4, x0 / 4, y0 / 4, 8, 8);
	if (fChromaArrayType == 0)
		return;

	int cw = 32 >> fShiftW;
	int ch = 32 >> fShiftH;
	int cx = x0 >> fShiftW;
	int cy = y0 >> fShiftH;
	save_rect(s.cb, fRecon[1], fStrideC, cx, cy, cw, ch);
	save_rect(s.cr, fRecon[2], fStrideC, cx, cy, cw, ch);
	save_rect(s.codedC, fCoded[1], fStrideC / 4, cx / 4, cy / 4, cw / 4,
		ch / 4);
}


template<typename P>
void
IntraEncoder<P>::_Load(const CuState& s, int x0, int y0, size_t base)
{
	BitWriter* out = fCabac.out;
	fCabac = s.cabac;
	fCabac.out = out;
	fBits.data.resize(base);
	fBits.data.insert(fBits.data.end(), s.bits.begin(), s.bits.end());
	fBits.cur = s.cur;
	fBits.nbits = s.nbits;

	int blocksWide = fWidth / 16;
	load_rect(fRecon[0], s.y, fWidth, x0, y0, 32, 32);
	load_rect(fModes, s.modes, blocksWide, x0 / 16, y0 / 16, 2, 2);
	load_rect(fDepth, s.depth, blocksWide, x0 / 16, y0 / 16, 2, 2);
	load_rect(fCoded[0], s.codedY, fWidth / 4, x0 / 4, y0 / 4, 8, 8);
	load_rect(fEdges, s.edges, fWidth / 4, x0 / 4, y0 / 4, 8, 8);
	if (fChromaArrayType == 0)
		return;

	int cw = 32 >> fShiftW;
	int ch = 32 >> fShiftH;
	int cx = x0 >> fShiftW;
	int cy = y0 >> fShiftH;
	load_rect(fRecon[1], s.cb, fStrideC, cx, cy, cw, ch);
	load_rect(fRecon[2], s.cr, fStrideC, cx, cy, cw, ch);
	load_rect(fCoded[1], s.codedC, fStrideC / 4, cx / 4, cy / 4, cw / 4,
		ch / 4);
}


// #pragma mark - blocks


// Codes one transform block and writes its reconstruction back.
template<typename P>
typename IntraEncoder<P>::BlockResult
IntraEncoder<P>::_CodeBlock(const Block& b, bool rdoq)
{
	_PrepareRef(b);
	BlockResult result = _BlockData(b, rdoq);
	int stride = _Stride(b.cIdx);
	P* recon = fRecon[b.cIdx];
	for (int j = 0; j < b.n; j++)
		std::copy_n(result.block + j * b.n, b.n, recon + (b.y + j) * stride + b.x);
	_MarkCoded(b.cIdx, b.x, b.y, b.n);
	return result;
}


// Records that a block of the plane is reconstructed, at the 4x4
// granularity the reference samples are looked up in.
template<typename P>
void
IntraEncoder<P>::_MarkCoded(int cIdx, int x, int y, int n)
{
	uint8_t* coded = fCoded[std::min(cIdx, 1)];
	int blocksWide = _Stride(cIdx) / 4;
	for (int j = 0; j < n / 4; j++)
		std::fill_n(coded + (y / 4 + j) * blocksWide + x / 4, n / 4, 1);
}


// Predicts, transforms, quantises and reconstructs one block against the
// reference samples _PrepareRef built.
template<typename P>
typename IntraEncoder<P>::BlockResult
IntraEncoder<P>::_BlockData(const Block& b, bool rdoq)
{
	int n = b.n;
	int count = n * n;
	int stride = _Stride(b.cIdx);
	int qp = _BlockQP(b.cIdx);
	Scratch& s = fScratch;

	if (b.pred != nullptr) {
		std::copy_n(b.pred, count, s.pred);
	} else {
		s.ref = s.base;
		filter_ref(s.ref, b.mode, b.cIdx, fChromaArrayType);
		intra_predict(s.pred, s.ref, b.mode, b.cIdx, fBitDepth);
	}

	const P* src = fSrc[b.cIdx] + b.y * stride + b.x;
	for (int j = 0; j < n; j++) {
		for (int i = 0; i < n; i++)
			s.residual[j * n + i] = int32_t(src[j * stride + i])
				- int32_t(s.pred[j * n + i]);
	}

	if (b.dst)
		forward_dst4(s.reconCoef, s.residual, fBitDepth);
	else
		forward_transform(s.reconCoef, s.residual, n, fBitDepth);
	if (rdoq)
		_Rdoq(s.coef, s.reconCoef, n, qp, b.cIdx, b.mode);
	else
		quantize(s.coef, s.reconCoef, n, qp, fBitDepth);

	if (!has_coefficients(s.coef, count))
		return { s.coef, s.pred, false };

	CoeffExtent extent = dequantize(s.scaled, s.coef, n, qp, fBitDepth);
	perform_transform_inverse(log2_of(n), b.dst ? 0 : 1, true, false,
		fBitDepth, extent, s.scaled, s.inverse);
	int32_t maxValue = (1 << fBitDepth) - 1;
	for (int i = 0; i < count; i++)
		s.pred[i] = static_cast<P>(clip3(s.pred[i] + s.inverse[i], 0, maxValue));
	return { s.coef, s.pred, true };
}


// The reference samples of 8.4.4.2.2, which do not depend on the mode.
template<typename P>
void
IntraEncoder<P>::_PrepareRef(const Block& b)
{
	int n = b.n;
	int stride = _Stride(b.cIdx);
	const P* recon = fRecon[b.cIdx];
	int rows = b.cIdx == 0 ? fHeight : fHeight >> fShiftH;
	const uint8_t* coded = fCoded[std::min(b.cIdx, 1)];
	int blocksWide = stride / 4;
	RefSamples& base = fScratch.base;
	bool* avail = fScratch.avail;
	base.n = n;

	for (int i = 0; i < 4 * n + 1; i++) {
		int nx;
		int ny;
		if (i < 2 * n) {
			nx = b.x - 1;
			ny = b.y + 2 * n - 1 - i;
		} else if (i == 2 * n) {
			nx = b.x - 1;
			ny = b.y - 1;
		} else {
			nx = b.x + i - 2 * n - 1;
			ny = b.y - 1;
		}
		avail[i] = nx >= 0 && ny >= 0 && nx < stride && ny < rows
			&& coded[ny / 4 * blocksWide + nx / 4] != 0;
		if (avail[i])
			base.s[i] = recon[ny * stride + nx];
	}
	substitute(base, avail, fBitDepth);
}


// #pragma mark - rate distortion optimised quantisation


namespace {

// What the level passes make the next coefficient cost.
struct RdoqState {
	int ctxSet = 0;
	int greater1Ctx = 0;
	int lastGreater1 = 0;
	int numSig = 0;
	int rice = 0;
	bool started = false;

	void Advance(int32_t level)
	{
		if (numSig < 8) {
			if (level > 1) {
				if (lastGreater1 < 0)
					lastGreater1 = numSig;
				greater1Ctx = 0;
			} else if (greater1Ctx > 0) {
				greater1Ctx++;
			}
		}
		if (level > (3 << rice))
			rice = std::min(rice + 1, 4);
		numSig++;
	}
};


// What coding one significant coefficient of this magnitude costs, its sign
// included.
int64_t
level_bits(const CabacWriter& w, const RdoqState& st, int32_t level, int cIdx)
{
	int64_t bits = int64_t(1) << kRateShift;
	int32_t base = 1;
	int32_t want = 1;
	if (st.numSig < 8) {
		int ctx = st.ctxSet * 4 + std::min(3, st.greater1Ctx)
			+ (cIdx > 0 ? 16 : 0);
		bits += w.bin_bits(kCtxCoeffAbsLevelGreater1Flag + ctx, level > 1);
		want = 2;
		if (level > 1) {
			base = 2;
			if (st.lastGreater1 < 0) {
				int ctx2 = st.ctxSet + (cIdx > 0 ? 4 : 0);
				bits += w.bin_bits(kCtxCoeffAbsLevelGreater2Flag + ctx2,
					level > 2);
				want = 3;
				if (level > 2)
					base = 3;
			}
		}
	}
	if (base == want)
		bits += remaining_bits(level - base, st.rice);
	return bits;
}

}	// namespace


// Quantises raw into coef, choosing each level for what it costs rather than
// for how near it is, in the order 7.3.8.11 codes them.
template<typename P>
void
IntraEncoder<P>::_Rdoq(int32_t* coef, const int32_t* raw, int n, int qp,
	int cIdx, int mode)
{
	int64_t scale;
	int qbits;
	quant_scale(n, qp, fBitDepth, scale, qbits);

	// Only the ratio of error to bits is weighed, so both run at the eight
	// bit scale, which is the one the squares fit inside.
	int distQp = qp - 6 * (fBitDepth - 8);
	int64_t dist = (static_cast<int64_t>(kLevelScale[distQp % 6])
		* kLevelScale[distQp % 6]) << (2 * (distQp / 6));
	int shift = qbits - 15;
	int64_t lambda = fLambdaBase << 19;
	auto levelError = [&](int64_t error) {
		int64_t e = error >> shift;
		return saturated_mul(saturated_mul(e, e), dist);
	};

	int log2 = log2_of(n);
	int scanIdx = scan_index(log2, cIdx, mode, fChromaArrayType);
	const ScanPos* sbScan = kScanOrders.pos[log2 - 2][scanIdx];
	const ScanPos* coeffScan = kScanOrders.pos[2][scanIdx];
	int sbCount = 1 << (2 * (log2 - 2));
	int sbWidth = n >> 2;
	int count = n * n;

	int64_t* num = fScratch.num;
	for (int i = 0; i < count; i++)
		num[i] = std::abs(static_cast<int64_t>(raw[i])) * scale;

	// The significance of a sub-block feeds the contexts of the ones before
	// it, so it is taken from where the levels round to.
	bool csbf[64] = {};
	int lastSB = -1;
	int lastPos = -1;
	int64_t half = int64_t(1) << (qbits - 1);
	for (int i = 0; i < sbCount; i++) {
		ScanPos sb = sbScan[i];
		for (int k = 0; k < kSbCoeffs; k++) {
			int index = ((sb.y << 2) + coeffScan[k].y) * n + (sb.x << 2)
				+ coeffScan[k].x;
			if (((num[index] + half) >> qbits) == 0)
				continue;
			csbf[sb.y * sbWidth + sb.x] = true;
			lastSB = i;
			lastPos = k;
		}
	}

	std::fill_n(coef, count, 0);
	if (lastSB < 0)
		return;

	// Each coefficient's cost is kept so that the last significant position
	// can be reconsidered once every level is known.
	int64_t* cost = fScratch.cost;
	int64_t* costZero = fScratch.costZero;
	int64_t* costSig = fScratch.costSig;
	int used = (lastSB + 1) * kSbCoeffs;
	std::fill_n(cost, used, 0);
	std::fill_n(costZero, used, 0);
	std::fill_n(costSig, used, 0);

	RdoqState st;
	for (int i = lastSB; i >= 0; i--) {
		int xS = sbScan[i].x;
		int yS = sbScan[i].y;
		if (!csbf[yS * sbWidth + xS])
			continue;

		int prevCsbf = 0;
		if (xS + 1 < sbWidth && csbf[yS * sbWidth + xS + 1])
			prevCsbf++;
		if (yS + 1 < sbWidth && csbf[(yS + 1) * sbWidth + xS])
			prevCsbf += 2;
		SigCtxSet sigSet(xS, yS, log2, cIdx, scanIdx, prevCsbf);

		st.ctxSet = i > 0 && cIdx == 0 ? 2 : 0;
		if (st.started && st.greater1Ctx == 0)
			st.ctxSet++;
		st.started = true;
		st.greater1Ctx = 1;
		st.lastGreater1 = -1;
		st.numSig = 0;

		// A sub-block whose levels cost more than the error of dropping
		// them is dropped, a saving the flag itself pays for.
		int64_t coded = 0;
		int64_t dropped = 0;
		bool optional = i > 0 && i < lastSB;
		int start = i == lastSB ? lastPos : kSbCoeffs - 1;
		for (int k = start; k >= 0; k--) {
			ScanPos pos = coeffScan[k];
			int index = ((yS << 2) + pos.y) * n + (xS << 2) + pos.x;
			int scan = i * kSbCoeffs + k;
			int64_t t = num[index];
			int sig = kCtxSigCoeffFlag + sigSet.at(pos.x, pos.y);
			int32_t nearest = static_cast<int32_t>((t + half) >> qbits);
			int64_t zero = levelError(t);

			int32_t best = 0;
			int64_t chosen = saturated_add(zero, lambda * fCabac.bin_bits(sig, 0));
			int64_t sigBits = lambda * fCabac.bin_bits(sig, 0);
			for (int32_t level = nearest; level >= std::max(1, nearest - 1);
					level--) {
				int64_t c = saturated_add(
					levelError(t - (static_cast<int64_t>(level) << qbits)),
					lambda * (fCabac.bin_bits(sig, 1)
						+ level_bits(fCabac, st, level, cIdx)));
				if (c < chosen) {
					best = level;
					chosen = c;
					sigBits = lambda * fCabac.bin_bits(sig, 1);
				}
			}

			cost[scan] = chosen;
			costZero[scan] = zero;
			costSig[scan] = sigBits;
			dropped = saturated_add(dropped, zero);
			coded = saturated_add(coded, chosen);
			if (best == 0)
				continue;
			int32_t level = std::min(best, int32_t(0x7fff));
			coef[index] = raw[index] < 0 ? -level : level;
			st.Advance(best);
		}

		if (!optional)
			continue;
		int ctx = kCtxSigCoeffGroupFlag + std::min(prevCsbf, 1)
			+ (cIdx > 0 ? 2 : 0);
		if (saturated_add(dropped, lambda * fCabac.bin_bits(ctx, 0))
				>= saturated_add(coded, lambda * fCabac.bin_bits(ctx, 1))) {
			continue;
		}
		csbf[yS * sbWidth + xS] = false;
		for (int k = 0; k < kSbCoeffs; k++) {
			ScanPos pos = coeffScan[k];
			coef[((yS << 2) + pos.y) * n + (xS << 2) + pos.x] = 0;
			int scan = i * kSbCoeffs + k;
			cost[scan] = costZero[scan];
			costSig[scan] = 0;
		}
	}

	_Truncate(coef, sbScan, coeffScan, lastSB * kSbCoeffs + lastPos, n, cIdx,
		scanIdx, lambda);
}


// Reconsiders where the block ends. Coding a nearer coefficient as the last
// drops everything past it, which pays when what is dropped costs more in
// bits than it is worth in error.
template<typename P>
void
IntraEncoder<P>::_Truncate(int32_t* coef, const ScanPos* sbScan,
	const ScanPos* coeffScan, int last, int n, int cIdx, int scanIdx,
	int64_t lambda)
{
	const int64_t* cost = fScratch.cost;
	const int64_t* costZero = fScratch.costZero;
	const int64_t* costSig = fScratch.costSig;
	auto at = [&](int scan) {
		ScanPos sb = sbScan[scan / kSbCoeffs];
		ScanPos pos = coeffScan[scan % kSbCoeffs];
		return ((sb.y << 2) + pos.y) * n + (sb.x << 2) + pos.x;
	};

	int64_t base = 0;
	for (int scan = 0; scan <= last; scan++)
		base = saturated_add(base, cost[scan]);

	int64_t best = int64_t(1) << 62;
	int bestLast = last;
	for (int scan = last; scan >= 0; scan--) {
		int index = at(scan);
		int32_t level = std::abs(coef[index]);
		if (level == 0) {
			base -= costSig[scan];
			continue;
		}
		int64_t total = saturated_add(base - costSig[scan],
			lambda * _LastBits(index, n, cIdx, scanIdx));
		if (total < best) {
			best = total;
			bestLast = scan;
		}
		// Past a level above one there is nothing left worth dropping.
		if (level > 1)
			break;
		base = saturated_add(base, costZero[scan] - cost[scan]);
	}

	for (int scan = bestLast + 1; scan <= last; scan++)
		coef[at(scan)] = 0;
}


// What last_sig_coeff_x and _y cost for a position.
template<typename P>
int64_t
IntraEncoder<P>::_LastBits(int index, int n, int cIdx, int scanIdx) const
{
	int x = index % n;
	int y = index / n;
	if (scanIdx == kScanVer)
		std::swap(x, y);
	return _LastCoordBits(kCtxLastSigCoeffXPrefix, x, log2_of(n), cIdx)
		+ _LastCoordBits(kCtxLastSigCoeffYPrefix, y, log2_of(n), cIdx);
}


template<typename P>
int64_t
IntraEncoder<P>::_LastCoordBits(int base, int v, int log2Size, int cIdx) const
{
	int prefix = last_sig_coeff_prefix(v);
	int cMax = (log2Size << 1) - 1;
	int64_t bits = 0;
	for (int i = 0; i < prefix; i++)
		bits += fCabac.bin_bits(base + last_sig_coeff_ctx(log2Size, cIdx, i), 1);
	if (prefix < cMax) {
		bits += fCabac.bin_bits(base + last_sig_coeff_ctx(log2Size, cIdx,
			prefix), 0);
	}
	if (prefix > 3)
		bits += static_cast<int64_t>((prefix >> 1) - 1) << kRateShift;
	return bits;
}


template class IntraEncoder<uint8_t>;
template class IntraEncoder<uint16_t>;

}	// namespace hevc::encoder
