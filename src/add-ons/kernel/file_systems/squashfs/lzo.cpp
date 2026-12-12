/*
 * Copyright 2018 Jack Andersen.
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */


/*!	LZO1X decoder, based on decompress() of lzokay (jackoalan/lzokay
	db2df1f, lzokay.cpp). Changed: every read is bounds checked (the
	original scanned runs of zero bytes past the end of the input), back
	references are checked before the pointer is formed, and it uses
	status_t.
*/


#include "decompress.h"


//!	Reads an LZO length continuation: zero bytes add 255, then one more byte.
static bool
read_length(const uint8*& in, const uint8* end, size_t& length)
{
	size_t zeros = 0;
	while (in < end && *in == 0) {
		in++;
		zeros++;
	}
	if (in == end || zeros > ((size_t)-1) / 255 / 2)
		return false;
	length += zeros * 255 + *in++;
	return true;
}


static bool
copy_literals(const uint8*& in, const uint8* inEnd, uint8*& out,
	const uint8* outEnd, size_t count)
{
	if (count > (size_t)(inEnd - in) || count > (size_t)(outEnd - out))
		return false;
	for (size_t i = 0; i < count; i++)
		*out++ = *in++;
	return true;
}


status_t
lzo1x_decompress(const uint8* in, size_t inputLength, uint8* output,
	size_t capacity, size_t* _outputLength)
{
	const uint8* inEnd = in + inputLength;
	uint8* out = output;
	const uint8* outEnd = output + capacity;
	size_t state = 0;
	size_t matchLength = 0;

	if (inputLength < 3)
		return B_BAD_DATA;

	// the first byte may start with a literal run
	if (*in >= 22) {
		size_t count = *in++ - 17;
		if (!copy_literals(in, inEnd, out, outEnd, count))
			return B_BAD_DATA;
		state = 4;
	} else if (*in >= 18) {
		state = *in++ - 17;
		if (!copy_literals(in, inEnd, out, outEnd, state))
			return B_BAD_DATA;
	}

	while (true) {
		if (in == inEnd)
			return B_BAD_DATA;
		uint8 instruction = *in++;
		size_t distance;
		size_t next;

		if ((instruction & 0xc0) != 0) {
			// M2: 3-8 bytes within 2 KiB
			if (in == inEnd)
				return B_BAD_DATA;
			distance = (*in++ << 3) + ((instruction >> 2) & 0x7) + 1;
			matchLength = (instruction >> 5) + 1;
			next = instruction & 0x3;
		} else if ((instruction & 0x20) != 0) {
			// M3: within 16 KiB
			matchLength = (instruction & 0x1f) + 2;
			if (matchLength == 2) {
				matchLength += 31;
				if (!read_length(in, inEnd, matchLength))
					return B_BAD_DATA;
			}
			if (inEnd - in < 2)
				return B_BAD_DATA;
			size_t word = in[0] | (in[1] << 8);
			in += 2;
			distance = (word >> 2) + 1;
			next = word & 0x3;
		} else if ((instruction & 0x10) != 0) {
			// M4: within 16-48 KiB, or the end of the stream
			matchLength = (instruction & 0x7) + 2;
			if (matchLength == 2) {
				matchLength += 7;
				if (!read_length(in, inEnd, matchLength))
					return B_BAD_DATA;
			}
			if (inEnd - in < 2)
				return B_BAD_DATA;
			size_t word = in[0] | (in[1] << 8);
			in += 2;
			distance = ((instruction & 0x8) << 11) + (word >> 2);
			next = word & 0x3;
			if (distance == 0) {
				// the end marker, a match of 3 bytes at distance 16384
				if (matchLength != 3 || in != inEnd)
					return B_BAD_DATA;
				break;
			}
			distance += 16384;
		} else if (state == 0) {
			// M1 after no literals: a long literal run
			size_t count = instruction + 3;
			if (count == 3) {
				count += 15;
				if (!read_length(in, inEnd, count))
					return B_BAD_DATA;
			}
			if (!copy_literals(in, inEnd, out, outEnd, count))
				return B_BAD_DATA;
			state = 4;
			continue;
		} else {
			// M1 after literals: 2 bytes within 1 KiB, or 3 bytes at 2-3 KiB
			if (in == inEnd)
				return B_BAD_DATA;
			distance = (instruction >> 2) + (*in++ << 2) + 1;
			matchLength = 2;
			if (state == 4) {
				distance += 2048;
				matchLength = 3;
			}
			next = instruction & 0x3;
		}

		if (distance > (size_t)(out - output)
			|| matchLength > (size_t)(outEnd - out))
			return B_BAD_DATA;
		const uint8* match = out - distance;
		for (size_t i = 0; i < matchLength; i++)
			*out++ = *match++;

		state = next;
		if (!copy_literals(in, inEnd, out, outEnd, state))
			return B_BAD_DATA;
	}

	*_outputLength = out - output;
	return B_OK;
}
