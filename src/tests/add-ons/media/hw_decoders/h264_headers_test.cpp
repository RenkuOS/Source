/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests what the Raspberry Pi 4's decoder add-on reads of an H.264 stream
	(h264_headers.h): which streams it takes, and start codes in place of
	lengths; each header also cut short and with each bit changed.

	Builds for RenkuOS (jam h264_headers_test) and on any host:
	  c++ -std=c++17 -g -fsanitize=address,undefined \
	      -I<tree>/src/add-ons/media/hw_decoders/bcm2711_h264 \
	      h264_headers_test.cpp -o h264_headers_test && ./h264_headers_test
*/


#include <stdio.h>
#include <string.h>

#include "h264_headers.h"


static int sFailures = 0;
static int sChecks = 0;

#define CHECK(condition) \
	do { \
		sChecks++; \
		if (!(condition)) { \
			sFailures++; \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, \
				#condition); \
		} \
	} while (false)


typedef std::vector<uint8_t> bytes;


class BitWriter {
public:
	BitWriter()
		:
		fCount(0)
	{
	}

	BitWriter& Bits(uint32_t value, int count)
	{
		while (count-- > 0) {
			if (fCount++ % 8 == 0)
				fData.push_back(0);
			fData.back() |= ((value >> count) & 1) << (7 - (fCount - 1) % 8);
		}
		return *this;
	}

	BitWriter& Golomb(uint32_t value)
	{
		int length = 0;
		while (((value + 1) >> length) > 1)
			length++;
		Bits(0, length);
		return Bits(value + 1, length + 1);
	}

	//! With the bytes that keep start codes out.
	bytes Unit() const
	{
		bytes unit;
		int zeros = 0;
		for (size_t i = 0; i < fData.size(); i++) {
			if (zeros == 2 && fData[i] <= 3) {
				unit.push_back(3);
				zeros = 0;
			}
			unit.push_back(fData[i]);
			zeros = fData[i] == 0 ? zeros + 1 : 0;
		}
		return unit;
	}

private:
			bytes				fData;
			int					fCount;
};


struct stream_info {
	uint32_t	profile = 100;
	uint32_t	chroma = 1;
	uint32_t	lumaDepth = 0;
	uint32_t	chromaDepth = 0;
	bool		scalingLists = false;
	uint32_t	orderType = 0;
	uint32_t	width = 120;
	uint32_t	height = 68;
	bool		wholeFrames = true;
};


static bytes
make_sps(const stream_info& info)
{
	BitWriter writer;
	writer.Bits(0x67, 8).Bits(info.profile, 8).Bits(0, 8).Bits(40, 8).Golomb(0);
	if (info.profile >= 100) {
		writer.Golomb(info.chroma).Golomb(info.lumaDepth)
			.Golomb(info.chromaDepth).Bits(0, 1).Bits(info.scalingLists, 1);
		for (int list = 0; info.scalingLists && list < 8; list++) {
			if (list % 3 == 1) {
				// present, and ends at once: the default list
				writer.Bits(1, 1).Golomb(16);
			} else if (list % 3 == 2) {
				// present and complete: +1 and -1 in turn
				writer.Bits(1, 1);
				for (int i = 0; i < (list < 6 ? 16 : 64); i++)
					writer.Golomb(1 + i % 2);
			} else
				writer.Bits(0, 1);
		}
	}
	writer.Golomb(0).Golomb(info.orderType);
	if (info.orderType == 0)
		writer.Golomb(4);
	else if (info.orderType == 1)
		writer.Bits(0, 1).Golomb(3).Golomb(4).Golomb(2).Golomb(5).Golomb(6);
	writer.Golomb(4).Bits(0, 1).Golomb(info.width - 1).Golomb(info.height - 1)
		.Bits(info.wholeFrames, 1).Bits(1, 1).Bits(1, 2).Bits(0x80, 8);
	return writer.Unit();
}


static bool
supported(const stream_info& info)
{
	bytes sps = make_sps(info);
	return h264_sps_supported(sps.data(), sps.size());
}


static void
test_streams()
{
	stream_info info;
	CHECK(supported(info));
	info.scalingLists = true;
	CHECK(supported(info));
	info.orderType = 1;
	CHECK(supported(info));
	info.orderType = 2;
	CHECK(supported(info));
	info.height = 69;
	CHECK(!supported(info));
	info.height = 68;
	info.width = 121;
	CHECK(!supported(info));
	info.width = 1;
	info.height = 1;
	CHECK(supported(info));
	info.width = 0xffffffff;
	CHECK(!supported(info));

	info = stream_info();
	info.wholeFrames = false;
	CHECK(!supported(info));
	info = stream_info();
	info.chroma = 0;
	CHECK(!supported(info));
	info.chroma = 2;
	CHECK(!supported(info));
	info = stream_info();
	info.lumaDepth = 2;
	CHECK(!supported(info));
	info = stream_info();
	info.chromaDepth = 2;
	CHECK(!supported(info));

	static const uint32_t kOtherProfiles[] = { 44, 88, 110, 118, 122, 244 };
	for (size_t i = 0; i < sizeof(kOtherProfiles) / sizeof(uint32_t); i++) {
		info = stream_info();
		info.profile = kOtherProfiles[i];
		CHECK(!supported(info));
	}
	info = stream_info();
	info.profile = 66;
	CHECK(supported(info));
	info.profile = 77;
	CHECK(supported(info));
}


static bytes
make_record(const bytes& sps, const bytes& pps)
{
	bytes record = { 1, 100, 0, 40, 0xff, 0xe1, (uint8_t)(sps.size() >> 8),
		(uint8_t)sps.size() };
	record.insert(record.end(), sps.begin(), sps.end());
	record.push_back(1);
	record.push_back(pps.size() >> 8);
	record.push_back(pps.size());
	record.insert(record.end(), pps.begin(), pps.end());
	return record;
}


static void
test_codec_data()
{
	stream_info info;
	bytes sps = make_sps(info);
	bytes pps = { 0x68, 0xce, 0x3c, 0x80 };
	bytes expected;
	h264_append_unit(expected, sps.data(), sps.size());
	h264_append_unit(expected, pps.data(), pps.size());

	bytes sets;
	int lengthSize;
	bytes record = make_record(sps, pps);
	CHECK(h264_parse_codec_data(record.data(), record.size(), sets,
		&lengthSize));
	CHECK(sets == expected && lengthSize == 4);

	CHECK(h264_parse_codec_data(expected.data(), expected.size(), sets,
		&lengthSize));
	CHECK(sets == expected && lengthSize == 0);

	// cut anywhere, in memory of exactly that size
	for (size_t size = 0; size < record.size(); size++) {
		bytes cut(record.begin(), record.begin() + size);
		CHECK(!h264_parse_codec_data(cut.data(), size, sets, &lengthSize));
	}
	for (size_t size = 0; size < expected.size(); size++) {
		bytes cut(expected.begin(), expected.begin() + size);
		h264_parse_codec_data(cut.data(), size, sets, &lengthSize);
	}
	for (size_t bit = 0; bit < record.size() * 8; bit++) {
		bytes changed = record;
		changed[bit / 8] ^= 1 << (bit % 8);
		h264_parse_codec_data(changed.data(), changed.size(), sets,
			&lengthSize);
	}

	info.wholeFrames = false;
	record = make_record(make_sps(info), pps);
	CHECK(!h264_parse_codec_data(record.data(), record.size(), sets,
		&lengthSize));
	// no sequence parameter set at all
	bytes none = { 1, 100, 0, 40, 0xff, 0xe0, 0, 0 };
	CHECK(!h264_parse_codec_data(none.data(), none.size(), sets,
		&lengthSize));
	CHECK(!h264_parse_codec_data(NULL, 0, sets, &lengthSize));
}


static void
test_packets()
{
	const bytes packet = { 0, 0, 0, 2, 0x65, 9, 0, 0, 0, 0, 0, 0, 0, 1, 0x41 };
	const bytes expected = { 7, 0, 0, 0, 1, 0x65, 9, 0, 0, 0, 1, 0, 0, 0, 1,
		0x41 };
	bytes stream = { 7 };
	CHECK(h264_append_packet(stream, packet.data(), packet.size(), 4));
	CHECK(stream == expected);

	for (size_t size = 1; size < packet.size(); size++) {
		bytes cut(packet.begin(), packet.begin() + size);
		stream.clear();
		CHECK(h264_append_packet(stream, cut.data(), size, 4)
			== (size == 6 || size == 10));
	}
	const bytes huge = { 0xff, 0xff, 0xff, 0xff, 1 };
	CHECK(!h264_append_packet(stream, huge.data(), huge.size(), 4));

	const bytes shortLengths = { 1, 0x65, 2, 0x41, 5 };
	const bytes shortExpected = { 0, 0, 0, 1, 0x65, 0, 0, 0, 1, 0x41, 5 };
	stream.clear();
	CHECK(h264_append_packet(stream, shortLengths.data(), shortLengths.size(),
		1));
	CHECK(stream == shortExpected);

	stream.clear();
	CHECK(h264_append_packet(stream, expected.data(), expected.size(), 0));
	CHECK(stream == expected);
}


int
main()
{
	test_streams();
	test_codec_data();
	test_packets();

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
