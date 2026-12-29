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

// Realtek Bluetooth patch file ("RTBTCore" v2) parsing and the numbering of
// the download commands. Adapted from FreeBSD usr.sbin/bluetooth/rtlbtfw
// (rtlbt_fw.c, rtlbt_fw.h, rtlbt_hw.c) at freebsd-src commit
// 87ed6840a0a6320295f6abb43a987d20ae126cf7: only the v2 format, plain C++
// without the C library's lists so that it builds for the kernel with every
// compiler, and bounds checks reported as errors. Kept free of kernel
// interfaces, it also builds in userland.
#ifndef _RTLBT_FIRMWARE_H_
#define _RTLBT_FIRMWARE_H_


#include <SupportDefs.h>


// bytes of patch data in one vendor download command (0xfc20)
#define RTLBT_FRAGMENT_SIZE		252


typedef struct rtlbt_patch_info {
	uint8		fw_version[8];		// as stored, byte 0 first
	uint32		num_sections;
	int32		project_id;			// -1 if the file has none
	uint32		subsections;		// subsections taken
	const char*	error;				// what was wrong, if it failed
} rtlbt_patch_info;


// The LMP subversion of the ROM code of Realtek project \a projectID (from
// the patch file's extension section), or 0 if it is not known.
uint16 rtlbt_project_lmp_subversion(int32 projectID);

// Parses the "RTBTCore" v2 patch file \a file of \a length bytes and returns
// in \a _patch (allocated with malloc(), the caller frees it) the
// subsections for \a romVersion (eco == romVersion + 1), ordered by their
// priority, those of equal priority in the reverse of their file order (as
// Linux does), followed by \a extraLength bytes of room for the config file.
// \a _patchLength does not include that room.
// Secure parts (\a keyID != 0) are not supported.
status_t rtlbt_parse_v2(const uint8* file, size_t length, uint8 romVersion,
	uint8 keyID, size_t extraLength, uint8** _patch, size_t* _patchLength,
	rtlbt_patch_info* info);

// The number of download commands for \a length bytes of patch: a length
// that is a multiple of the fragment size ends with an empty fragment that
// carries the end flag.
size_t rtlbt_fragment_count(size_t length);

// The index byte of download command \a fragment (0 based) of \a count:
// 0, 1, ... 0x7f, then 1, 2, ... again, with 0x80 set on the last one.
uint8 rtlbt_fragment_index(size_t fragment, size_t count);

// The number of patch bytes in download command \a fragment.
size_t rtlbt_fragment_length(size_t fragment, size_t count, size_t length);


#endif	// _RTLBT_FIRMWARE_H_
