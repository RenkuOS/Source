/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


//!	LZ4 block format decoder, written from the LZ4 Block Format Description.


#include "decompress.h"


//!	Reads an LZ4 length continuation: bytes of 255 add up until a smaller one.
static bool
read_length(const uint8*& in, const uint8* end, size_t& length)
{
	uint8 byte;
	do {
		if (in == end)
			return false;
		byte = *in++;
		length += byte;
	} while (byte == 255);
	return true;
}


status_t
lz4_decompress(const uint8* in, size_t inputLength, uint8* output,
	size_t capacity, size_t* _outputLength)
{
	const uint8* inEnd = in + inputLength;
	uint8* out = output;
	uint8* outEnd = output + capacity;

	while (in < inEnd) {
		uint8 token = *in++;

		size_t length = token >> 4;
		if (length == 15 && !read_length(in, inEnd, length))
			return B_BAD_DATA;
		if (length > (size_t)(inEnd - in) || length > (size_t)(outEnd - out))
			return B_BAD_DATA;
		for (size_t i = 0; i < length; i++)
			*out++ = *in++;

		// the last sequence has only literals
		if (in == inEnd)
			break;

		if (inEnd - in < 2)
			return B_BAD_DATA;
		size_t offset = in[0] | (in[1] << 8);
		in += 2;
		if (offset == 0 || offset > (size_t)(out - output))
			return B_BAD_DATA;

		length = token & 0xf;
		if (length == 15 && !read_length(in, inEnd, length))
			return B_BAD_DATA;
		length += 4;
		if (length > (size_t)(outEnd - out))
			return B_BAD_DATA;

		// the match may overlap the bytes it produces
		const uint8* match = out - offset;
		for (size_t i = 0; i < length; i++)
			*out++ = *match++;
	}

	*_outputLength = out - output;
	return B_OK;
}
