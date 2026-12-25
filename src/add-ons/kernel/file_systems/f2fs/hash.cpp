/*
 * SPDX-License-Identifier: BSD-2-Clause AND BSD-3-Clause
 *
 * Copyright (c) 2010, 2013 Zheng Liu <lz@freebsd.org>
 * Copyright (c) 2012, Vyacheslav Matyushin
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * f2fs_name_hash(), f2fs_checksum():
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * Modifications Copyright 2026 Akakor. All rights reserved.
 */


#include "f2fs.h"


static void
tea_transform(uint32 buffer[4], const uint32 in[4])
{
	uint32 sum = 0;
	uint32 x = buffer[0];
	uint32 y = buffer[1];

	for (int i = 0; i < 16; i++) {
		sum += 0x9e3779b9;
		x += ((y << 4) + in[0]) ^ (y + sum) ^ ((y >> 5) + in[1]);
		y += ((x << 4) + in[2]) ^ (x + sum) ^ ((x >> 5) + in[3]);
	}

	buffer[0] += x;
	buffer[1] += y;
}


static void
fill_hash_buffer(const char* name, uint32 length, uint32* buffer, int32 count)
{
	const uint32 padding
		= length | (length << 8) | (length << 16) | (length << 24);
	if (length > (uint32)count * 4)
		length = count * 4;

	uint32 value = padding;
	for (uint32 i = 0; i < length; i++) {
		// f2fs_name_hash() differs from ext2 here: a byte above 0x7f counts
		// as a positive number
		value = (value << 8) + (uint8)name[i];
		if (i % 4 == 3) {
			*buffer++ = value;
			count--;
			value = padding;
		}
	}

	if (--count >= 0)
		*buffer++ = value;
	while (--count >= 0)
		*buffer++ = padding;
}


uint32
f2fs_name_hash(const char* name, size_t length)
{
	if (length <= 2 && name[0] == '.' && (length == 1 || name[1] == '.'))
		return 0;

	uint32 in[4];
	uint32 buffer[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };

	while (true) {
		fill_hash_buffer(name, length, in, 4);
		tea_transform(buffer, in);
		if (length <= 16)
			return buffer[0];
		length -= 16;
		name += 16;
	}
}


/*!	CRC-32 without the usual inversions at the beginning and the end. */
uint32
f2fs_checksum(uint32 crc, const void* _data, size_t length)
{
	// the CRCs of the 16 values of four bits
	static const uint32 kTable[16] = {
		0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac,
		0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
		0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
		0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c
	};

	const uint8* data = (const uint8*)_data;
	while (length-- > 0) {
		crc ^= *data++;
		crc = (crc >> 4) ^ kTable[crc & 0xf];
		crc = (crc >> 4) ^ kTable[crc & 0xf];
	}
	return crc;
}
