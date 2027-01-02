/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2013 Adrian Chadd <adrian@freebsd.org>
 * Copyright (c) 2019 Vladimir Kondratyev <wulf@FreeBSD.org>
 * Copyright (c) 2023 Future Crew LLC.
 * Copyright (c) 2026 RenkuOS contributors.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

// See rtlbt_firmware.h. Adapted from FreeBSD usr.sbin/bluetooth/rtlbtfw
// (rtlbt_fw.c and rtlbt_hw.c) at freebsd-src commit
// 87ed6840a0a6320295f6abb43a987d20ae126cf7.


#include "rtlbt_firmware.h"

#include <stdlib.h>
#include <string.h>


static const uint8 kSignatureV2[8]
	= { 0x52, 0x54, 0x42, 0x54, 0x43, 0x6f, 0x72, 0x65 };	// "RTBTCore"
static const uint8 kExtensionSignature[4] = { 0x51, 0x04, 0xfd, 0x77 };

// signature, fw_version[8], num_sections (LE32)
#define HEADER_SIZE				20
// the project id instruction and the extension signature at the end of the
// file are not part of the sections
#define TRAILER_SIZE			7
#define SECTION_SNIPPETS		0x01
#define SECTION_DUMMY_HEADER	0x02
	// 0x03, the security header, only applies to secure parts
#define MAX_PATCH_ENTRIES		32


typedef struct patch_entry {
	uint8			priority;
	const uint8*	data;
	uint32			length;
} patch_entry;


static uint16
read_le16(const uint8* p)
{
	return p[0] | (p[1] << 8);
}


static uint32
read_le32(const uint8* p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32)p[3] << 24);
}


uint16
rtlbt_project_lmp_subversion(int32 projectID)
{
	// as FreeBSD's project_ids[]
	switch (projectID) {
		case 0:		return 0x1200;	// 8723A
		case 1:		return 0x8723;	// 8723B
		case 2:		return 0x8821;	// 8821A
		case 3:		return 0x8761;	// 8761A
		case 7:		return 0x8703;	// 8703B
		case 8:		return 0x8822;	// 8822B
		case 9:		return 0x8723;	// 8723DU
		case 10:	return 0x8821;	// 8821CU
		case 13:	return 0x8822;	// 8822CU
		case 14:	return 0x8761;	// 8761BU
		case 18:	return 0x8852;	// 8852AU
		case 19:	return 0x8723;	// 8723FU
		case 20:	return 0x8852;	// 8852BU
		case 25:	return 0x8852;	// 8852CU
		case 33:	return 0x8822;	// 8822EU
		case 36:	return 0x8851;	// 8851BU
		case 44:	return 0x8922;	// 8922A
		case 47:	return 0x8852;	// 8852BT
		default:	return 0;
	}
}


// Walks the instructions of the extension section backwards from its
// signature at the end of the file: each one is data, length, opcode.
// Opcode 0 is the project id, 0xff ends the list.
static int32
find_project_id(const uint8* file, size_t length)
{
	const uint8* start = file + HEADER_SIZE;
	const uint8* p = file + length - sizeof(kExtensionSignature);
	while (p - start >= 2) {
		uint8 opcode = *--p;
		uint8 instructionLength = *--p;
		if (p - start < instructionLength)
			break;
		p -= instructionLength;
		if (opcode == 0x00)
			return instructionLength == 1 ? *p : -1;
		if (opcode == 0xff)
			break;
	}
	return -1;
}


static status_t
parse_error(rtlbt_patch_info* info, const char* error, status_t status)
{
	info->error = error;
	return status;
}


status_t
rtlbt_parse_v2(const uint8* file, size_t length, uint8 romVersion,
	uint8 keyID, size_t extraLength, uint8** _patch, size_t* _patchLength,
	rtlbt_patch_info* info)
{
	memset(info, 0, sizeof(*info));
	info->project_id = -1;
	*_patch = NULL;
	*_patchLength = 0;

	if (length < HEADER_SIZE + TRAILER_SIZE
		|| memcmp(file, kSignatureV2, sizeof(kSignatureV2)) != 0) {
		return parse_error(info, "not a RTBTCore (v2) patch file",
			B_BAD_DATA);
	}
	if (memcmp(file + length - sizeof(kExtensionSignature),
			kExtensionSignature, sizeof(kExtensionSignature)) != 0) {
		return parse_error(info, "no extension section signature",
			B_BAD_DATA);
	}
	if (keyID != 0) {
		// the security header sections of secure parts are not handled
		return parse_error(info, "secure parts are not supported",
			B_NOT_SUPPORTED);
	}

	memcpy(info->fw_version, file + 8, sizeof(info->fw_version));
	info->num_sections = read_le32(file + 16);
	info->project_id = find_project_id(file, length);

	patch_entry entries[MAX_PATCH_ENTRIES];
	uint32 entryCount = 0;
	size_t patchLength = 0;
	size_t offset = HEADER_SIZE;
	const size_t end = length - TRAILER_SIZE;
	for (uint32 s = 0; s < info->num_sections; s++) {
		if (end - offset < 8)
			return parse_error(info, "truncated section header", B_BAD_DATA);
		uint32 opcode = read_le32(file + offset);
		uint32 sectionLength = read_le32(file + offset + 4);
		offset += 8;
		if (sectionLength > end - offset)
			return parse_error(info, "section past the end", B_BAD_DATA);
		const uint8* section = file + offset;
		offset += sectionLength;

		if (opcode != SECTION_SNIPPETS && opcode != SECTION_DUMMY_HEADER)
			continue;
		if (sectionLength < 4)
			return parse_error(info, "section without header", B_BAD_DATA);

		uint16 count = read_le16(section);
		size_t sub = 4;
		for (uint16 i = 0; i < count; i++) {
			if (sectionLength - sub < 8) {
				return parse_error(info, "truncated subsection header",
					B_BAD_DATA);
			}
			uint8 eco = section[sub];
			uint8 priority = section[sub + 1];
			uint32 subLength = read_le32(section + sub + 4);
			sub += 8;
			if (subLength > sectionLength - sub) {
				return parse_error(info, "subsection past the end",
					B_BAD_DATA);
			}
			if (eco == romVersion + 1) {
				if (entryCount == MAX_PATCH_ENTRIES) {
					return parse_error(info, "too many subsections",
						B_BAD_DATA);
				}
				// a later one goes before the earlier ones of equal priority
				uint32 j = entryCount++;
				while (j > 0 && entries[j - 1].priority >= priority) {
					entries[j] = entries[j - 1];
					j--;
				}
				entries[j].priority = priority;
				entries[j].data = section + sub;
				entries[j].length = subLength;
				patchLength += subLength;
			}
			sub += subLength;
		}
	}

	if (patchLength == 0)
		return parse_error(info, "no patch for this ROM version",
			B_NAME_NOT_FOUND);

	uint8* patch = (uint8*)malloc(patchLength + extraLength);
	if (patch == NULL)
		return parse_error(info, "out of memory", B_NO_MEMORY);

	size_t position = 0;
	for (uint32 i = 0; i < entryCount; i++) {
		memcpy(patch + position, entries[i].data, entries[i].length);
		position += entries[i].length;
	}

	info->subsections = entryCount;
	*_patch = patch;
	*_patchLength = patchLength;
	return B_OK;
}


size_t
rtlbt_fragment_count(size_t length)
{
	return length / RTLBT_FRAGMENT_SIZE + 1;
}


uint8
rtlbt_fragment_index(size_t fragment, size_t count)
{
	uint8 index = fragment <= 0x7f
		? fragment : (fragment - 0x80) % 0x7f + 1;
	if (fragment == count - 1)
		index |= 0x80;
	return index;
}


size_t
rtlbt_fragment_length(size_t fragment, size_t count, size_t length)
{
	return fragment == count - 1 ? length % RTLBT_FRAGMENT_SIZE
		: RTLBT_FRAGMENT_SIZE;
}
