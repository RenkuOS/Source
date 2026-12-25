/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * The bit writer and the arithmetic encoder of 9.3.4, ported from
 * gen2brain/h265 (hevc/putbits.go and cabacenc.go).
 */
#pragma once

#include "encoder/tables.h"

#include <vector>

namespace hevc::encoder {

// Writes bits most significant first.
struct BitWriter {
	std::vector<uint8_t> data;
	uint8_t cur = 0;
	uint8_t nbits = 0;

	void bit(uint32_t v)
	{
		cur = static_cast<uint8_t>((cur << 1) | (v & 1));
		if (++nbits == 8) {
			data.push_back(cur);
			cur = 0;
			nbits = 0;
		}
	}

	void bits(uint64_t v, int n)
	{
		while (n > 0) {
			n--;
			bit(static_cast<uint32_t>((v >> n) & 1));
		}
	}

	void ue(uint32_t v)
	{
		int n = 0;
		for (uint64_t x = static_cast<uint64_t>(v) + 1; x > 1; x >>= 1)
			n++;
		bits(0, n);
		bits(static_cast<uint64_t>(v) + 1, n + 1);
	}

	void se(int32_t v)
	{
		ue(v <= 0 ? static_cast<uint32_t>(-static_cast<int64_t>(v)) << 1
			: (static_cast<uint32_t>(v) << 1) - 1);
	}

	void rbsp_trailing_bits()
	{
		bit(1);
		while (nbits != 0)
			bit(0);
	}
};


// The arithmetic encoder. It always counts what it codes in rate, at
// kRateShift; one without a BitWriter only counts.
struct CabacWriter {
	uint32_t low = 0;
	uint32_t range = 510;
	int outstanding = 0;
	bool firstBit = true;
	BitWriter* out = nullptr;
	int64_t rate = 0;
	uint8_t state[kContexts] = {};

	void init(BitWriter* writer, int qp)
	{
		out = writer;
		reinit();
		qp = clip3(qp, 0, 51);
		for (int i = 0; i < kContexts; i++) {
			int32_t m = (kInitValues[i] >> 4) * 5 - 45;
			int32_t n = ((kInitValues[i] & 15) << 3) - 16;
			int32_t s = 2 * (((m * qp) >> 4) + n) - 127;
			s ^= s >> 31;
			if (s > 124)
				s = 124 + (s & 1);
			state[i] = static_cast<uint8_t>(s);
		}
	}

	void reinit()
	{
		low = 0;
		range = 510;
		outstanding = 0;
		firstBit = true;
	}

	// A copy that codes nothing, for rate estimates.
	CabacWriter counter() const
	{
		CabacWriter c = *this;
		c.out = nullptr;
		c.rate = 0;
		return c;
	}

	// What one bin costs against the contexts as they stand.
	int64_t bin_bits(int ctx, uint32_t bin) const
	{
		return kEntropyBits[state[ctx] ^ (bin & 1)];
	}

	void encode_bin(int ctx, uint32_t bin)
	{
		uint8_t s = state[ctx];
		bool mps = bin == static_cast<uint32_t>(s & 1);
		int32_t index = mps ? s : -static_cast<int32_t>(s) - 1;
		state[ctx] = kTransState[128 + index];
		rate += kEntropyBits[s ^ (bin & 1)];
		if (out == nullptr)
			return;

		uint32_t lps = kRangeTabLps[s >> 1][(range >> 6) & 3];
		range -= lps;
		if (!mps) {
			low += range;
			range = lps;
		}
		renorm();
	}

	void encode_bypass(uint32_t bin)
	{
		rate += 1 << kRateShift;
		if (out == nullptr)
			return;

		low <<= 1;
		if (bin != 0)
			low += range;
		if (low >= 1024) {
			low -= 1024;
			put_bit(1);
		} else if (low < 512) {
			put_bit(0);
		} else {
			low -= 512;
			outstanding++;
		}
	}

	void encode_bypass_bits(uint32_t v, int n)
	{
		if (out == nullptr) {
			rate += static_cast<int64_t>(n) << kRateShift;
			return;
		}
		for (int i = n - 1; i >= 0; i--)
			encode_bypass((v >> i) & 1);
	}

	// A bin against the fixed range of two, which state 63 holds.
	void encode_terminate(uint32_t bin)
	{
		rate += kEntropyBits[126 + (bin & 1)];
		if (out == nullptr)
			return;

		range -= 2;
		if (bin == 0) {
			renorm();
			return;
		}
		low += range;
		range = 2;
		renorm();
		put_bit((low >> 9) & 1);
		out->bit((low >> 8) & 1);
		out->bit(1);
	}

	// The bytes written, padded to a byte.
	std::vector<uint8_t>& bytes()
	{
		while (out->nbits != 0)
			out->bit(0);
		return out->data;
	}

private:
	void put_bit(uint32_t v)
	{
		if (firstBit)
			firstBit = false;
		else
			out->bit(v);
		for (; outstanding > 0; outstanding--)
			out->bit(1 - v);
	}

	void renorm()
	{
		while (range < 256) {
			if (low < 256) {
				put_bit(0);
			} else if (low >= 512) {
				low -= 512;
				put_bit(1);
			} else {
				low -= 256;
				outstanding++;
			}
			range <<= 1;
			low <<= 1;
		}
	}
};

}	// namespace hevc::encoder
