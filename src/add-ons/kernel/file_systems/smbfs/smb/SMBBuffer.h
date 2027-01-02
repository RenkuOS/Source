/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * Little-endian wire-format reader/writer helpers. SMB2 structures are
 * documented in MS-SMB2 as packed little-endian layouts; reading and
 * writing goes through these helpers so alignment and endianness of the
 * host never matter.
 */
#ifndef SMB_BUFFER_H
#define SMB_BUFFER_H

#include <SupportDefs.h>

#include <string.h>


static inline uint16
get_le16(const uint8* p)
{
	return p[0] | (p[1] << 8);
}


static inline uint32
get_le32(const uint8* p)
{
	return p[0] | (p[1] << 8) | ((uint32)p[2] << 16) | ((uint32)p[3] << 24);
}


static inline uint64
get_le64(const uint8* p)
{
	return get_le32(p) | ((uint64)get_le32(p + 4) << 32);
}


static inline void
put_le16(uint8* p, uint16 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
}


static inline void
put_le32(uint8* p, uint32 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}


static inline void
put_le64(uint8* p, uint64 v)
{
	put_le32(p, v & 0xffffffff);
	put_le32(p + 4, v >> 32);
}


#endif	// SMB_BUFFER_H
