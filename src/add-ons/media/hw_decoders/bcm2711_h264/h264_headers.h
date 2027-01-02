/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef H264_HEADERS_H
#define H264_HEADERS_H


/*!	The little that has to be known of an H.264 stream before it goes to the
	Raspberry Pi 4's decoder: whether it can decode it, and the stream in the
	form it takes, with start codes (Annex B). No system calls, so that a host
	test can run it.
*/


#include <stddef.h>
#include <stdint.h>

#include <vector>


/*!	Reads bits of a NAL unit, leaving out the bytes that only keep start
	codes from appearing in it. Past the end it gives zeros and says so.
*/
class H264BitReader {
public:
	H264BitReader(const uint8_t* data, size_t size)
		:
		fData(data),
		fSize(size),
		fOffset(0),
		fBit(0),
		fZeros(0),
		fOverrun(false)
	{
	}

	uint32_t Bit()
	{
		if (fBit == 0 && fOffset < fSize && fZeros == 2
			&& fData[fOffset] == 3) {
			fOffset++;
			fZeros = 0;
		}
		if (fOffset >= fSize) {
			fOverrun = true;
			return 0;
		}
		uint32_t bit = (fData[fOffset] >> (7 - fBit)) & 1;
		if (++fBit == 8) {
			fZeros = fData[fOffset] == 0 ? fZeros + 1 : 0;
			fBit = 0;
			fOffset++;
		}
		return bit;
	}

	uint32_t Bits(int count)
	{
		uint32_t value = 0;
		while (count-- > 0)
			value = value << 1 | Bit();
		return value;
	}

	//! An unsigned Exp-Golomb code; the signed ones have the same length.
	uint32_t Golomb()
	{
		int zeros = 0;
		while (Bit() == 0) {
			if (++zeros == 32 || fOverrun) {
				fOverrun = true;
				return 0;
			}
		}
		return ((uint32_t)1 << zeros) - 1 + Bits(zeros);
	}

	bool Overrun() const
	{
		return fOverrun;
	}

private:
			const uint8_t*		fData;
			size_t				fSize;
			size_t				fOffset;
			int					fBit;
			int					fZeros;
			bool				fOverrun;
};


/*!	Whether the decoder can do what the sequence parameter set \a data
	(without its start code) says: 8 bit 4:2:0 in whole frames, in the
	profiles Baseline, Main and High, up to 1920x1088.
*/
static inline bool
h264_sps_supported(const uint8_t* data, size_t size)
{
	H264BitReader reader(data, size);
	if ((reader.Bits(8) & 0x1f) != 7)
		return false;
	uint32_t profile = reader.Bits(8);
	reader.Bits(16);
		// constraints, level
	reader.Golomb();
	if (profile == 100) {
		// the chroma format and the bit depths of luma and chroma
		if (reader.Golomb() != 1 || reader.Golomb() != 0
			|| reader.Golomb() != 0) {
			return false;
		}
		reader.Bit();
		if (reader.Bit() != 0) {
			for (int list = 0; list < 8; list++) {
				if (reader.Bit() == 0)
					continue;
				int32_t last = 8;
				int32_t next = 8;
				for (int i = 0; i < (list < 6 ? 16 : 64) && next != 0; i++) {
					uint32_t code = reader.Golomb();
					int32_t delta = code % 2 != 0
						? (int32_t)(code / 2 + 1) : -(int32_t)(code / 2);
					next = (last + delta) & 0xff;
					if (next != 0)
						last = next;
				}
			}
		}
	} else if (profile != 66 && profile != 77)
		return false;

	reader.Golomb();
	uint32_t orderType = reader.Golomb();
	if (orderType == 0)
		reader.Golomb();
	else if (orderType == 1) {
		reader.Bit();
		reader.Golomb();
		reader.Golomb();
		uint32_t count = reader.Golomb();
		for (uint32_t i = 0; i < count && !reader.Overrun(); i++)
			reader.Golomb();
	}
	reader.Golomb();
	reader.Bit();
	uint32_t width = reader.Golomb();
	uint32_t height = reader.Golomb();
		// in macroblocks, minus 1
	bool wholeFrames = reader.Bit() != 0;
	return !reader.Overrun() && wholeFrames && width < 1920 / 16
		&& height < 1088 / 16;
}


/*!	The offset of the next start code (0, 0, 1) from \a offset on, or \a size.
*/
static inline size_t
h264_next_start_code(const uint8_t* data, size_t size, size_t offset)
{
	for (; offset + 3 <= size; offset++) {
		if (data[offset] == 0 && data[offset + 1] == 0 && data[offset + 2] == 1)
			return offset;
	}
	return size;
}


static inline void
h264_append_unit(std::vector<uint8_t>& stream, const uint8_t* data,
	size_t size)
{
	static const uint8_t kStartCode[] = { 0, 0, 0, 1 };
	stream.insert(stream.end(), kStartCode, kStartCode + 4);
	stream.insert(stream.end(), data, data + size);
}


/*!	Takes the codec data of a stream, either with start codes or an
	"AVCDecoderConfigurationRecord" (MP4, Matroska), and puts its parameter
	sets into \a parameterSets. \a _lengthSize is the size of the length
	before each NAL unit of the stream, or 0 if it has start codes.
	Returns false if the decoder cannot decode the stream.
*/
static inline bool
h264_parse_codec_data(const uint8_t* data, size_t size,
	std::vector<uint8_t>& parameterSets, int* _lengthSize)
{
	parameterSets.clear();
	*_lengthSize = 0;
	if (data == NULL || size < 7)
		return false;

	bool supported = false;
	if (data[0] != 1) {
		parameterSets.assign(data, data + size);
		size_t offset = h264_next_start_code(data, size, 0);
		while (offset + 3 < size) {
			size_t end = h264_next_start_code(data, size, offset + 3);
			if ((data[offset + 3] & 0x1f) == 7) {
				if (!h264_sps_supported(data + offset + 3, end - offset - 3))
					return false;
				supported = true;
			}
			offset = end;
		}
		return supported;
	}

	*_lengthSize = (data[4] & 3) + 1;
	size_t offset = 5;
	// the sequence, then the picture parameter sets
	for (int kind = 0; kind < 2; kind++) {
		if (offset >= size)
			return false;
		int count = data[offset++] & (kind == 0 ? 0x1f : 0xff);
		for (int i = 0; i < count; i++) {
			if (size - offset < 2)
				return false;
			size_t length = (size_t)data[offset] << 8 | data[offset + 1];
			offset += 2;
			if (length > size - offset)
				return false;
			if (kind == 0) {
				if (!h264_sps_supported(data + offset, length))
					return false;
				supported = true;
			}
			h264_append_unit(parameterSets, data + offset, length);
			offset += length;
		}
	}
	return supported;
}


/*!	Appends the access unit \a data to \a stream, with start codes. Returns
	false if its lengths don't add up.
*/
static inline bool
h264_append_packet(std::vector<uint8_t>& stream, const uint8_t* data,
	size_t size, int lengthSize)
{
	if (lengthSize == 0) {
		stream.insert(stream.end(), data, data + size);
		return true;
	}

	size_t offset = 0;
	while (offset < size) {
		if (size - offset < (size_t)lengthSize)
			return false;
		size_t length = 0;
		for (int i = 0; i < lengthSize; i++)
			length = length << 8 | data[offset++];
		if (length > size - offset)
			return false;
		h264_append_unit(stream, data + offset, length);
		offset += length;
	}
	return true;
}


#endif	// H264_HEADERS_H
