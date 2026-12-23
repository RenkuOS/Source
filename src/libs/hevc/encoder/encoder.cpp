/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License (see LICENSE).
 * SPDX-License-Identifier: MIT
 *
 * The encoder's entry point, its parameter sets and NAL units, ported from
 * gen2brain/h265 (hevc/encoder.go, headersenc.go, pcmenc.go and nal.go).
 */

#include "encoder/encoder.h"
#include "encoder/intra_encoder.h"

#include <memory>

namespace hevc::encoder {

namespace {

// A picture dimension rounded up to the minimum coding block size, which
// 7.4.3.2 requires the coded picture to be a multiple of.
int
coded_size(int n)
{
	return (n + 15) & ~15;
}


int
chroma_format_idc(Chroma chroma)
{
	switch (chroma) {
		case Chroma::k422:
			return 2;
		case Chroma::k444:
			return 3;
		case Chroma::kMono:
			return 0;
		default:
			return 1;
	}
}


void
subsampling(Chroma chroma, int& subW, int& subH)
{
	subW = chroma == Chroma::k420 || chroma == Chroma::k422 ? 2 : 1;
	subH = chroma == Chroma::k420 ? 2 : 1;
}


// general_level_idc: the lowest level of Table A.8 whose MaxLumaPs holds
// the coded picture, and Sqrt(MaxLumaPs * 8) its width and height (A.4.1).
// 0 if there is none; the levels from 6.0 up share one limit.
uint8_t
level_idc(int64_t width, int64_t height)
{
	static const struct {
		int64_t samples;
		uint8_t idc;
	} kLevels[] = {
		{ 36864, 30 }, { 122880, 60 }, { 245760, 63 }, { 552960, 90 },
		{ 983040, 93 }, { 2228224, 120 }, { 8912896, 150 },
		{ 35651584, 180 },
	};
	for (const auto& level : kLevels) {
		if (width * height <= level.samples
			&& width * width <= level.samples * 8
			&& height * height <= level.samples * 8) {
			return level.idc;
		}
	}
	return 0;
}


struct Headers {
	int width;
	int height;
	int cropRight;
	int cropBottom;
	int chromaFormat;
	int subW;
	int subH;
	int bitDepth;
	uint8_t level;
	ColorDescription color;
	bool wavefront;

	Headers(const Options& o, bool sync)
		:
		width(coded_size(o.width)),
		height(coded_size(o.height)),
		cropRight(width - o.width),
		cropBottom(height - o.height),
		chromaFormat(chroma_format_idc(o.chroma)),
		bitDepth(std::max(o.bitDepth, 8)),
		level(level_idc(width, height)),
		color(o.color),
		wavefront(sync)
	{
		subsampling(o.chroma, subW, subH);
	}

	// 7.3.3: Main tier, progressive frames only. A.3.2 gives Main 8-bit
	// 4:2:0 alone and A.3.3 gives Main 10 ten bits of it; anything else is
	// the range extension of A.3.5, which spells its limits out in the
	// constraint flags.
	void ProfileTier(BitWriter& w) const
	{
		uint32_t idc;
		uint32_t compatible;
		if (chromaFormat != 1 || bitDepth > 10) {
			idc = 4;
			compatible = 1u << (31 - 4);
		} else if (bitDepth > 8) {
			idc = 2;
			compatible = 1u << (31 - 2);
		} else {
			idc = 1;
			compatible = 1u << (31 - 1) | 1u << (31 - 2);
		}
		w.bits(0, 2);
		w.bit(0);
		w.bits(idc, 5);
		w.bits(compatible, 32);
		w.bit(1);	// progressive_source_flag
		w.bit(0);
		w.bit(1);	// non_packed_constraint_flag
		w.bit(1);	// frame_only_constraint_flag
		if (idc != 4) {
			w.bits(0, 44);
		} else {
			const bool constraints[9] = { bitDepth <= 12, bitDepth <= 10,
				bitDepth <= 8, chromaFormat <= 2, chromaFormat <= 1,
				chromaFormat == 0, true, false, true };
			for (bool set : constraints)
				w.bit(set);
			w.bits(0, 35);
		}
		w.bits(level, 8);
	}

	std::vector<uint8_t> VPS() const
	{
		BitWriter w;
		w.bits(0, 4);
		w.bit(1);
		w.bit(1);
		w.bits(0, 6);
		w.bits(0, 3);
		w.bit(1);
		w.bits(0xffff, 16);
		ProfileTier(w);
		w.bit(1);
		w.ue(1);
		w.ue(0);
		w.ue(0);
		w.bits(0, 6);
		w.ue(0);
		w.bit(0);
		w.bit(0);
		w.rbsp_trailing_bits();
		return std::move(w.data);
	}

	std::vector<uint8_t> SPS() const
	{
		BitWriter w;
		w.bits(0, 4);
		w.bits(0, 3);
		w.bit(1);
		ProfileTier(w);
		w.ue(0);
		w.ue(chromaFormat);
		if (chromaFormat == 3)
			w.bit(0);	// separate_colour_plane_flag
		w.ue(width);
		w.ue(height);
		if ((cropRight | cropBottom) != 0) {
			w.bit(1);
			w.ue(0);
			w.ue(cropRight / subW);
			w.ue(0);
			w.ue(cropBottom / subH);
		} else {
			w.bit(0);
		}
		w.ue(bitDepth - 8);
		w.ue(bitDepth - 8);
		w.ue(4);	// log2_max_pic_order_cnt_lsb_minus4
		w.bit(1);
		w.ue(1);
		w.ue(0);
		w.ue(0);
		w.ue(1);	// log2_min_luma_coding_block_size_minus3: 16x16
		w.ue(2);	// log2_diff_max_min_luma_coding_block_size: 64x64
		w.ue(0);	// log2_min_luma_transform_block_size_minus2: 4x4
		w.ue(3);	// log2_diff_max_min_luma_transform_block_size: 32x32
		w.ue(0);	// max_transform_hierarchy_depth_inter
		w.ue(2);	// max_transform_hierarchy_depth_intra
		w.bit(0);	// scaling_list_enabled_flag
		w.bit(0);	// amp_enabled_flag
		w.bit(0);	// sample_adaptive_offset_enabled_flag
		w.bit(0);	// pcm_enabled_flag
		w.ue(0);	// num_short_term_ref_pic_sets
		w.bit(0);
		w.bit(0);	// sps_temporal_mvp_enabled_flag
		w.bit(0);	// strong_intra_smoothing_enabled_flag
		if (color.IsSet()) {
			w.bit(1);
			// E.2.1 with only video_signal_type present
			w.bit(0);
			w.bit(0);
			w.bit(1);
			w.bits(5, 3);
			w.bit(color.fullRange);
			w.bit(1);
			w.bits(color.primaries, 8);
			w.bits(color.transfer, 8);
			w.bits(color.matrix, 8);
			w.bits(0, 7);
		} else {
			w.bit(0);
		}
		w.bit(0);	// sps_extension_present_flag
		w.rbsp_trailing_bits();
		return std::move(w.data);
	}

	std::vector<uint8_t> PPS() const
	{
		BitWriter w;
		w.ue(0);
		w.ue(0);
		w.bit(0);
		w.bit(0);
		w.bits(0, 3);
		w.bit(0);	// sign_data_hiding_enabled_flag
		w.bit(0);
		w.ue(0);
		w.ue(0);
		w.se(0);	// init_qp_minus26
		w.bit(0);
		w.bit(0);	// transform_skip_enabled_flag
		w.bit(0);	// cu_qp_delta_enabled_flag
		w.se(0);
		w.se(0);
		w.bits(0, 5);
		w.bit(wavefront);	// entropy_coding_sync_enabled_flag
		w.bit(1);	// pps_loop_filter_across_slices_enabled_flag
		w.bit(1);	// deblocking_filter_control_present_flag
		w.bit(0);
		w.bit(0);	// pps_deblocking_filter_disabled_flag
		w.se(0);
		w.se(0);
		w.bit(0);
		w.bit(0);
		w.ue(0);
		w.bit(0);
		w.bit(0);
		w.rbsp_trailing_bits();
		return std::move(w.data);
	}
};


bool
valid(const Options& o)
{
	int subW;
	int subH;
	subsampling(o.chroma, subW, subH);
	return o.width > 0 && o.height > 0 && o.width % subW == 0
		&& o.height % subH == 0 && o.qp >= 1 && o.qp <= 51
		&& o.bitDepth >= 8 && o.bitDepth <= 12
		&& fits_level(o.width, o.height)
		&& o.color.primaries <= 255 && o.color.transfer <= 255
		&& o.color.matrix <= 255;
}


// Gathers a strided plane into one of paddedW x paddedH, repeating the last
// column and row into what the picture does not reach.
template<typename P>
void
pad_plane(std::vector<P>& dst, const P* src, int stride, int width, int height,
	int paddedW, int paddedH)
{
	dst.resize(static_cast<size_t>(paddedW) * paddedH);
	for (int y = 0; y < paddedH; y++) {
		const P* row = src + static_cast<size_t>(std::min(y, height - 1))
			* stride;
		P* out = dst.data() + static_cast<size_t>(y) * paddedW;
		std::copy_n(row, width, out);
		std::fill(out + width, out + paddedW, row[width - 1]);
	}
}


template<typename P>
bool
encode_planes(const Options& o, const P* const planes[3], int strideY,
	int strideC, std::vector<NalUnit>& nals)
{
	int subW;
	int subH;
	subsampling(o.chroma, subW, subH);
	bool mono = o.chroma == Chroma::kMono;
	if (planes[0] == nullptr || strideY < o.width
		|| (!mono && (planes[1] == nullptr || planes[2] == nullptr
			|| strideC < o.width / subW))) {
		return false;
	}

	int cw = coded_size(o.width);
	int ch = coded_size(o.height);
	std::vector<P> padded[3];
	pad_plane(padded[0], planes[0], strideY, o.width, o.height, cw, ch);
	if (!mono) {
		for (int c = 1; c < 3; c++) {
			pad_plane(padded[c], planes[c], strideC, o.width / subW,
				o.height / subH, cw / subW, ch / subH);
		}
	}

	auto encoder = std::make_unique<IntraEncoder<P>>();
	std::vector<uint8_t> slice = encoder->Slice(padded[0].data(),
		mono ? nullptr : padded[1].data(), mono ? nullptr : padded[2].data(),
		cw, ch, o.chroma, o.qp, o.bitDepth, o.threads);

	Headers headers(o, encoder->Wavefront());
	nals.clear();
	nals.push_back({ kNalVPS, headers.VPS() });
	nals.push_back({ kNalSPS, headers.SPS() });
	nals.push_back({ kNalPPS, headers.PPS() });
	nals.push_back({ kNalIdrNLP, std::move(slice) });
	return true;
}

}	// namespace


bool
fits_level(int width, int height)
{
	return level_idc(coded_size(width), coded_size(height)) != 0;
}


bool
encode_picture(const Options& options, const Frame& frame,
	std::vector<NalUnit>& nals)
{
	if (!valid(options))
		return false;
	if (options.bitDepth <= 8) {
		const uint8_t* planes[3] = { frame.y, frame.cb, frame.cr };
		return encode_planes(options, planes, frame.strideY, frame.strideC,
			nals);
	}
	const uint16_t* planes[3] = { frame.y16, frame.cb16, frame.cr16 };
	return encode_planes(options, planes, frame.strideY, frame.strideC, nals);
}


std::vector<uint8_t>
profile_tier_level(const Options& options)
{
	BitWriter w;
	Headers(options, false).ProfileTier(w);
	return std::move(w.data);
}


std::vector<uint8_t>
marshal_nal(const NalUnit& nal)
{
	std::vector<uint8_t> out;
	out.reserve(nal.rbsp.size() + nal.rbsp.size() / 64 + 2);
	out.push_back(static_cast<uint8_t>(nal.type << 1));
	out.push_back(1);	// nuh_layer_id 0, nuh_temporal_id_plus1 1
	int zeros = 0;
	for (uint8_t b : nal.rbsp) {
		// emulation prevention, 7.4.2
		if (zeros == 2 && b <= 3) {
			out.push_back(3);
			zeros = 0;
		}
		out.push_back(b);
		zeros = b == 0 ? zeros + 1 : 0;
	}
	return out;
}

}	// namespace hevc::encoder
