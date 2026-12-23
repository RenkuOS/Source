/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * An intra-only HEVC encoder for still pictures, ported from gen2brain/h265
 * (hevc/encoder.go, headersenc.go and nal.go). Every picture is one IDR access
 * unit: Main, Main 10 or Main 4:4:4 (Rext) as the sampling and the sample size
 * require, 64x64 coding tree blocks, one slice, deblocking and no SAO.
 */
#pragma once

#include <cstdint>
#include <vector>

namespace hevc::encoder {

enum class Chroma { k420, k422, k444, kMono };

// The colour description of E.2.1, written in the VUI unless all zero.
struct ColorDescription {
	uint16_t primaries = 0;
	uint16_t transfer = 0;
	uint16_t matrix = 0;
	bool fullRange = false;

	bool IsSet() const
	{
		return primaries != 0 || transfer != 0 || matrix != 0 || fullRange;
	}
};

struct Options {
	int width = 0;
	int height = 0;
	// 1 to 51
	int qp = 26;
	Chroma chroma = Chroma::k420;
	// 8 to 12; above 8 the samples come in the 16-bit planes of Frame
	int bitDepth = 8;
	// More than one codes the coding tree block rows at once as a wavefront
	// (7.3.8.1), for a slightly larger stream.
	int threads = 1;
	ColorDescription color;
};

// One picture in the sampling of Options::chroma. Strides are in samples.
// Monochrome leaves the chroma planes null.
struct Frame {
	const uint8_t* y = nullptr;
	const uint8_t* cb = nullptr;
	const uint8_t* cr = nullptr;
	const uint16_t* y16 = nullptr;
	const uint16_t* cb16 = nullptr;
	const uint16_t* cr16 = nullptr;
	int strideY = 0;
	int strideC = 0;
};

enum : uint8_t {
	kNalIdrNLP = 20,
	kNalVPS = 32,
	kNalSPS = 33,
	kNalPPS = 34,
};

struct NalUnit {
	uint8_t type;
	std::vector<uint8_t> rbsp;
};

// Whether a picture of this size, rounded up to whole coding blocks, fits a
// level of Table A.8. One that does not cannot be coded; a caller splits it
// over a grid.
bool fits_level(int width, int height);

// Codes one picture as its parameter sets (VPS, SPS, PPS) and the IDR slice.
// False if the options or the frame cannot be coded.
bool encode_picture(const Options& options, const Frame& frame,
	std::vector<NalUnit>& nals);

// profile_tier_level of 7.3.3 as the SPS of these options carries it, from
// general_profile_space through general_level_idc (12 bytes), which an hvcC
// record repeats.
std::vector<uint8_t> profile_tier_level(const Options& options);

// The NAL unit with its header and with emulation prevention.
std::vector<uint8_t> marshal_nal(const NalUnit& nal);

}	// namespace hevc::encoder
