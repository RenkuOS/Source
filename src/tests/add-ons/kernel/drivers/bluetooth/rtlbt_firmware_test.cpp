/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


// Tests of h2generic's parser of Realtek "RTBTCore" (v2) firmware files, on a
// file put together here: run on the build host, it needs no controller.


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

#include "rtlbt_firmware.h"


static int sFailures = 0;

#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
			sFailures++; \
		} \
	} while (0)


static void
add_le16(std::vector<uint8>& data, uint16 value)
{
	data.push_back(value & 0xff);
	data.push_back(value >> 8);
}


static void
add_le32(std::vector<uint8>& data, uint32 value)
{
	add_le16(data, value & 0xffff);
	add_le16(data, value >> 16);
}


struct subsection {
	uint8	eco;
	uint8	priority;
	uint8	fill;		// every byte of its data
	uint32	length;
};


/*!	A file with a snippets section holding \a subsections, an empty section
	of opcode 8 as in rtl8852bu_fw.bin, and the extension with project id 20.
*/
static std::vector<uint8>
make_file(const subsection* subsections, size_t count)
{
	std::vector<uint8> section;
	add_le16(section, count);
	add_le16(section, 0);
	for (size_t i = 0; i < count; i++) {
		section.push_back(subsections[i].eco);
		section.push_back(subsections[i].priority);
		section.push_back(0);
		section.push_back(0);
		add_le32(section, subsections[i].length);
		section.insert(section.end(), subsections[i].length,
			subsections[i].fill);
	}

	static const char kSignature[] = "RTBTCore";
	std::vector<uint8> file(kSignature, kSignature + 8);
	for (int i = 0; i < 8; i++)
		file.push_back(0x10 + i);
	add_le32(file, 2);
	add_le32(file, 1);
	add_le32(file, section.size());
	file.insert(file.end(), section.begin(), section.end());
	add_le32(file, 8);
	add_le32(file, 0);

	// project id 20: data, length 1, opcode 0, then the signature
	static const uint8 kExtension[] = { 0x14, 0x01, 0x00, 0x51, 0x04, 0xfd,
		0x77 };
	file.insert(file.end(), kExtension, kExtension + sizeof(kExtension));
	return file;
}


// room for the config file, as the loader asks for
static const size_t kExtraLength = 16;


static status_t
parse(const std::vector<uint8>& file, uint8 romVersion, uint8 keyID,
	std::vector<uint8>* patch = NULL, rtlbt_patch_info* _info = NULL)
{
	uint8* data;
	size_t length;
	rtlbt_patch_info info;
	status_t status = rtlbt_parse_v2(file.empty() ? NULL : &file[0],
		file.size(), romVersion, keyID, kExtraLength, &data, &length, &info);
	if (status == B_OK) {
		// a sanitizer notices if the room is missing
		memset(data + length, 0xff, kExtraLength);
		if (patch != NULL)
			patch->assign(data, data + length);
		free(data);
	}
	if (_info != NULL)
		*_info = info;
	return status;
}


static bool
fails_with(const std::vector<uint8>& file, uint8 romVersion, const char* error)
{
	rtlbt_patch_info info;
	return parse(file, romVersion, 0, NULL, &info) == B_BAD_DATA
		&& strcmp(info.error, error) == 0;
}


static bool
is_filled(const std::vector<uint8>& data, size_t offset, size_t length,
	uint8 fill)
{
	if (offset + length > data.size())
		return false;
	for (size_t i = offset; i < offset + length; i++) {
		if (data[i] != fill)
			return false;
	}
	return true;
}


static void
test_selection()
{
	// as in rtl8852bu_fw.bin: one patch each for ROM versions 0, 1 and 3
	static const subsection kSubsections[] = {
		{ 1, 15, 0xa1, 300 },
		{ 2, 15, 0xa2, 200 },
		{ 4, 15, 0xa4, 260 },
	};
	std::vector<uint8> file = make_file(kSubsections, 3);

	for (int i = 0; i < 3; i++) {
		std::vector<uint8> patch;
		rtlbt_patch_info info;
		CHECK(parse(file, kSubsections[i].eco - 1, 0, &patch, &info) == B_OK);
		CHECK(patch.size() == kSubsections[i].length);
		CHECK(is_filled(patch, 0, patch.size(), kSubsections[i].fill));
		CHECK(info.project_id == 20);
		CHECK(info.num_sections == 2);
		CHECK(info.subsections == 1);
		CHECK(info.fw_version[0] == 0x10 && info.fw_version[7] == 0x17);
	}
	CHECK(rtlbt_project_lmp_subversion(20) == 0x8852);

	// no patch for ROM version 2, and none for a secure part
	CHECK(parse(file, 2, 0) == B_NAME_NOT_FOUND);
	CHECK(parse(file, 3, 0xef) == B_NOT_SUPPORTED);

	// a patch without data is none
	static const subsection kEmpty[] = { { 4, 15, 0xa4, 0 } };
	CHECK(parse(make_file(kEmpty, 1), 3, 0) == B_NAME_NOT_FOUND);
}


static void
test_priority()
{
	// taken by priority, and the later one first among equal ones
	static const subsection kSubsections[] = {
		{ 4, 2, 0xc2, 10 },
		{ 4, 1, 0xc1, 20 },
		{ 1, 0, 0xee, 30 },
		{ 4, 2, 0xd2, 40 },
	};
	std::vector<uint8> patch;
	rtlbt_patch_info info;
	CHECK(parse(make_file(kSubsections, 4), 3, 0, &patch, &info) == B_OK);
	CHECK(info.subsections == 3);
	CHECK(patch.size() == 70);
	CHECK(is_filled(patch, 0, 20, 0xc1));
	CHECK(is_filled(patch, 20, 40, 0xd2));
	CHECK(is_filled(patch, 60, 10, 0xc2));
}


static void
test_malformed()
{
	static const subsection kSubsections[] = {
		{ 1, 15, 0xa1, 300 },
		{ 4, 15, 0xa4, 260 },
	};
	std::vector<uint8> file = make_file(kSubsections, 2);

	// every shorter file is refused
	int accepted = 0;
	for (size_t length = 0; length < file.size(); length++) {
		std::vector<uint8> truncated(file.begin(), file.begin() + length);
		if (parse(truncated, 3, 0) == B_OK)
			accepted++;
	}
	CHECK(accepted == 0);

	// The same with the 7 bytes of the extension put back, so that the lengths
	// are what is wrong: first the sections (at 20, and the empty one in the
	// last 8 bytes before the extension) ...
	const std::vector<uint8> extension(file.end() - 7, file.end());
	const size_t bodyLength = file.size() - extension.size();
	int wrong = 0;
	for (size_t length = 20; length < bodyLength; length++) {
		std::vector<uint8> truncated(file.begin(), file.begin() + length);
		truncated.insert(truncated.end(), extension.begin(), extension.end());
		bool inHeader = length < 28 || length >= bodyLength - 8;
		if (!fails_with(truncated, 3, inHeader
				? "truncated section header" : "section past the end")) {
			wrong++;
		}
	}
	CHECK(wrong == 0);

	// ... then the subsections (at 4 and 4 + 8 + 300 in the first section),
	// with that section as the only one and its length made to match
	wrong = 0;
	for (size_t length = 0; length < bodyLength - 8 - 28; length++) {
		std::vector<uint8> truncated(file.begin(), file.begin() + 28 + length);
		truncated.insert(truncated.end(), extension.begin(), extension.end());
		truncated[16] = 1;
		truncated[24] = length & 0xff;
		truncated[25] = length >> 8;
		const char* error = "subsection past the end";
		if (length < 4)
			error = "section without header";
		else if (length < 12 || (length >= 312 && length < 320))
			error = "truncated subsection header";
		if (!fails_with(truncated, 3, error))
			wrong++;
	}
	CHECK(wrong == 0);

	// lengths past the end of the file
	std::vector<uint8> broken = file;
	broken[24] = broken[25] = broken[26] = 0xff;
	broken[27] = 0x7f;
	CHECK(parse(broken, 3, 0) == B_BAD_DATA);

	broken = file;
	broken[20 + 8 + 4 + 4] = 0xff;
	broken[20 + 8 + 4 + 7] = 0x7f;
	CHECK(parse(broken, 0, 0) == B_BAD_DATA);

	broken = file;
	broken[0] = 'X';
	CHECK(parse(broken, 3, 0) == B_BAD_DATA);

	broken = file;
	broken[broken.size() - 1] = 0;
	CHECK(parse(broken, 3, 0) == B_BAD_DATA);
}


static void
test_fragments()
{
	// 252 bytes per command; a multiple of 252 ends with an empty one
	CHECK(rtlbt_fragment_count(0) == 1);
	CHECK(rtlbt_fragment_count(251) == 1);
	CHECK(rtlbt_fragment_count(252) == 2);
	CHECK(rtlbt_fragment_length(1, 2, 252) == 0);
	CHECK(rtlbt_fragment_length(0, 2, 252) == 252);

	// 66190 bytes, the patch of an RTL8852BU with ROM version 3
	size_t count = rtlbt_fragment_count(66190);
	CHECK(count == 263);
	CHECK(rtlbt_fragment_length(262, count, 66190) == 166);

	// 0 to 0x7f, then 1 to 0x7f again, and the end flag on the last one
	CHECK(rtlbt_fragment_index(0, count) == 0x00);
	CHECK(rtlbt_fragment_index(127, count) == 0x7f);
	CHECK(rtlbt_fragment_index(128, count) == 0x01);
	CHECK(rtlbt_fragment_index(254, count) == 0x7f);
	CHECK(rtlbt_fragment_index(255, count) == 0x01);
	CHECK(rtlbt_fragment_index(262, count) == 0x88);
	CHECK(rtlbt_fragment_index(0, 1) == 0x80);
}


int
main()
{
	test_selection();
	test_priority();
	test_malformed();
	test_fragments();

	if (sFailures != 0) {
		printf("rtlbt_firmware_test: %d failures\n", sFailures);
		return 1;
	}
	printf("rtlbt_firmware_test: all passed\n");
	return 0;
}
