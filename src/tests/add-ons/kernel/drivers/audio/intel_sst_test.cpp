/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, Jason K. Firth <jkfirth@gmail.com>
 * RenkuOS Intel SST, intel_sst_test.cpp
 * Exercise ACPI range checks, firmware parsing and IPC in host memory.
 * The default fixture is synthetic. No DSP access or firmware is required.
 */

#include "SstProtocol.h"

#include <stdio.h>


using namespace IntelSst;


#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "failed at line %d, %s\n", __LINE__, #condition); \
		return 1; \
	} \
} while (0)


static void
write32(uint8_t* p, uint32_t value)
{
	for (int i = 0; i < 4; i++) {
		p[i] = (uint8_t)value;
		value >>= 8;
	}
}


static void
make_image(uint8_t* bytes)
{
	static const uint8_t kMagic[] = {'$', 'S', 'S', 'T'};
	memcpy(bytes, kMagic, sizeof(kMagic));
	write32(bytes + 4, (uint32_t)kImageSize - 32);
	write32(bytes + 8, 1);
	memcpy(bytes + 32, kMagic, sizeof(kMagic));
	write32(bytes + 36, (uint32_t)kImageSize - 52);
	write32(bytes + 40, (uint32_t)kBlockCount);
	size_t cursor = 52;
	for (size_t i = 0; i < kBlockCount; i++) {
		uint32_t type = i == 0 ? kMetadata : i == 1 ? kInstruction
			: i == 2 ? kData : kExternal;
		uint32_t size = i + 1 == kBlockCount
			? (uint32_t)(kImageSize - cursor - 16) : 4;
		write32(bytes + cursor, type);
		write32(bytes + cursor + 4, size);
		write32(bytes + cursor + 8, i == 0 ? UINT32_MAX : (uint32_t)i * 4);
		cursor += 16 + size;
	}
}


int
main(int argc, char** argv)
{
	Resources resources = {
		{{0x91000000, 0x200000}, {0x9131e000, 0x1000}, {0x20000000, 0x200000}},
		29
	};
	CHECK(ValidResources(resources));
	resources.memory[1].base = 0x911ff000;
	CHECK(!ValidResources(resources));
	resources.memory[1].base = 0xfffff004;
	CHECK(!ValidResources(resources));
	resources.memory[1].base = 0x9131e000;
	resources.interrupt = 0;
	CHECK(!ValidResources(resources));

	static Image image;
	uint8_t* bytes = image.bytes;
	make_image(bytes);
	CHECK(ParseImage(bytes, kImageSize, 0x200000, image.blocks));
	CHECK(!ParseImage(bytes, kImageSize - 1, 0x200000, image.blocks));
	CHECK(!ParseImage(bytes, kImageSize, 0x1000, image.blocks));
	const size_t invalid[] = {0, 4, 8, 32, 36, 40, 52, 56, 72, 76, 80};
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		size_t offset = invalid[i];
		uint32_t saved = Read32(bytes + offset);
		write32(bytes + offset, UINT32_MAX);
		CHECK(!ParseImage(bytes, kImageSize, 0x200000, image.blocks));
		write32(bytes + offset, saved);
	}
	// Aim the fifth block at the fourth block's external RAM.
	const size_t fifthBlock = 52 + 4 * 20;
	write32(bytes + fifthBlock + 8, 12);
	CHECK(!ParseImage(bytes, kImageSize, 0x200000, image.blocks));
	CHECK(image.blocks[4].offset == 16);

	uint64_t header;
	CHECK(!BuildRequest(1, 0, 0, 4, header));
	CHECK(!BuildRequest(1, 0, 1, 1025, header));
	CHECK(BuildRequest(1, 2, 3, 8, header));
	CHECK(header == UINT64_C(0xb000320100000008));
	CHECK(SuccessfulReply(header, UINT64_C(0x8000320100000000)));
	CHECK(!SuccessfulReply(0, kBusy));
	CHECK(!SuccessfulReply(header, UINT64_C(0x0000320100000000)));
	CHECK(!SuccessfulReply(header, UINT64_C(0xa000320100000c01)));
	CHECK(!SuccessfulReply(header, UINT64_C(0x8000320200000000)));
	CHECK(!SuccessfulReply(header, UINT64_C(0x8000120100000000)));
	CHECK(!SuccessfulReply(header, UINT64_C(0x8100320100000000)));

	uint8_t payload[38] = {};
	payload[4] = 1;
	payload[6] = 30;
	header = UINT64_C(0xa000000100000026);
	CHECK(FirmwareReady(header, payload, sizeof(payload)));
	CHECK(!FirmwareReady(header & ~kBusy, payload, sizeof(payload)));
	CHECK(!FirmwareReady(header | (UINT64_C(1) << 56), payload, sizeof(payload)));
	CHECK(!FirmwareReady(header, payload, sizeof(payload) - 1));
	payload[36] = 1;
	CHECK(!FirmwareReady(header, payload, sizeof(payload)));

	if (argc == 2) {
		FILE* file = fopen(argv[1], "rb");
		CHECK(file != NULL);
		size_t count = fread(bytes, 1, kImageSize, file);
		bool complete = fgetc(file) == EOF && !ferror(file);
		CHECK(fclose(file) == 0 && complete);
		CHECK(ParseImage(bytes, count, 0x200000, image.blocks));
	}
	return 0;
}
