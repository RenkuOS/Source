/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, Jason K. Firth <jkfirth@gmail.com>
 * RenkuOS Intel SST, SstProtocol.h
 * Decode the 22A8 firmware layout and mailbox messages in ordinary memory.
 * Based on Haiku terraSound. No device access or audio routing belongs here.
 */
#ifndef INTEL_SST_PROTOCOL_H
#define INTEL_SST_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>


namespace IntelSst {


// FixedMemory32 descriptors from the 808622A8 ACPI device, in _CRS order.
enum {
	kRegisters,
	kConfiguration,
	kFirmwareMemory,
	kRangeCount
};


struct Range {
	uint32_t	base;
	uint32_t	size;
};


struct Resources {
	Range		memory[kRangeCount];
	uint32_t	interrupt;
};


inline bool
ValidResources(const Resources& resources)
{
	// The register aperture ends after the mailbox at 0x144000. The
	// current firmware's last DDR block spans 0x80000 through 0x800ff.
	static const uint32_t kMinimum[] = { 0x145000, 0x1000, 0x80100 };
	for (int i = 0; i < kRangeCount; i++) {
		const Range& range = resources.memory[i];
		if (range.base == 0 || (range.base & 3) != 0 || range.size < kMinimum[i]
			|| range.size - 1 > UINT32_MAX - range.base) {
			return false;
		}

		for (int j = 0; j < i; j++) {
			const Range& other = resources.memory[j];
			if (other.base < (uint64_t)range.base + range.size
				&& range.base < (uint64_t)other.base + other.size) {
				return false;
			}
		}
	}
	return resources.interrupt != 0 && resources.interrupt != UINT32_MAX;
}


/* ------------------------------------------------------------------------- */
/* Firmware image                                                            */
/* ------------------------------------------------------------------------- */

const size_t kImageSize = 701694;	// intel/fw_sst_22a8.bin
const size_t kBlockCount = 19;		// includes one metadata record

enum {
	kInstruction = 1,
	kData = 2,
	kExternal = 5,
	kMetadata = 7
};


struct Block {
	uint32_t	type;
	uint32_t	offset;
	uint32_t	size;
	uint32_t	source;
};


struct Image {
	Block		blocks[kBlockCount];
	uint8_t		bytes[kImageSize];
};


inline uint32_t
Read32(const uint8_t* bytes)
{
	// Payloads need not occupy whole words. The following header may
	// therefore be unaligned even when the file begins on a page boundary.
	return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16
		| (uint32_t)bytes[3] << 24;
}


inline bool
ParseImage(const uint8_t* bytes, size_t size, uint32_t externalSize,
	Block (&blocks)[kBlockCount])
{
	// Each size excludes its own header. This firmware has one module,
	// so its payload must consume the rest of the file exactly.
	const size_t kHeader = 32;
	const size_t kModuleHeader = 20;
	const size_t kBlockHeader = 16;
	if (bytes == NULL || size != kImageSize || memcmp(bytes, "$SST", 4) != 0
		|| Read32(bytes + 4) != size - kHeader || Read32(bytes + 8) != 1) {
		return false;
	}

	const uint8_t* module = bytes + kHeader;
	size_t cursor = kHeader + kModuleHeader;
	if (memcmp(module, "$SST", 4) != 0 || Read32(module + 4) != size - cursor
		|| Read32(module + 8) != kBlockCount) {
		return false;
	}

	Block plan[kBlockCount];
	unsigned memories = 0;
	for (size_t i = 0; i < kBlockCount; i++) {
		if (size - cursor < kBlockHeader)
			return false;
		const uint8_t* header = bytes + cursor;
		cursor += kBlockHeader;
		Block& block = plan[i];
		block.type = Read32(header);
		block.size = Read32(header + 4);
		block.offset = Read32(header + 8);
		block.source = (uint32_t)cursor;
		if (block.size == 0 || block.size > size - cursor)
			return false;
		cursor += block.size;

		// The first record describes the image. It has no RAM destination.
		if (i == 0) {
			if (block.type != kMetadata || block.offset != UINT32_MAX)
				return false;
			continue;
		}

		uint32_t capacity;
		switch (block.type) {
			case kInstruction:
				capacity = 0x14000;	// IRAM, register offset 0xc0000
				break;
			case kData:
				capacity = 0x28000;	// DRAM, register offset 0x100000
				break;
			case kExternal:
				capacity = externalSize;
				break;
			default:
				return false;
		}
		if ((block.offset & 3) != 0 || block.offset >= capacity
			|| block.size > capacity - block.offset) {
			return false;
		}
		for (size_t j = 1; j < i; j++) {
			const Block& other = plan[j];
			if (block.type == other.type && block.offset < other.offset + other.size
				&& other.offset < block.offset + block.size) {
				return false;
			}
		}
		memories |= 1U << block.type;
	}
	if (cursor != size
		|| memories != ((1U << kInstruction) | (1U << kData) | (1U << kExternal))) {
		return false;
	}
	memcpy(blocks, plan, sizeof(plan));
	return true;
}


/* ------------------------------------------------------------------------- */
/* Merrifield mailbox framing                                                */
/* ------------------------------------------------------------------------- */

// The low word counts bytes. The high word contains the message, task,
// transaction, result and handshake flags. Outbox and inbox share 4 KiB.
const uint64_t kLarge = UINT64_C(1) << 61;
const uint64_t kBusy = UINT64_C(1) << 63;
const uint64_t kReplyRequested = UINT64_C(1) << 60;
const size_t kOutboxSize = 0x400;
const size_t kInboxSize = 0x1000 - kOutboxSize;


inline bool
BuildRequest(uint8_t message, uint8_t task, uint8_t transaction,
	size_t length, uint64_t& header)
{
	// Transaction zero is reserved for unsolicited firmware messages.
	if (transaction == 0 || transaction > 15 || task > 15 || length > kOutboxSize)
		return false;
	header = kBusy | kLarge | kReplyRequested | (uint64_t)transaction << 44
		| (uint64_t)task << 40 | (uint64_t)message << 32 | length;
	return true;
}


inline bool
SuccessfulReply(uint64_t request, uint64_t reply)
{
	const uint64_t identity = UINT64_C(0xffff) << 32;
	// Only a pending DSP message can satisfy a host transaction.
	return (request & kReplyRequested) != 0 && ((request >> 44) & 15) != 0
		&& (reply & kBusy) != 0 && (request & identity) == (reply & identity)
		&& ((reply >> 56) & 15) == 0
		&& ((reply & kLarge) == 0 || (uint32_t)reply <= kInboxSize);
}


inline bool
FirmwareReady(uint64_t header, const uint8_t* payload, size_t capacity)
{
	// The DSP header is eight bytes. FW_INIT_COMPLETE (command 1)
	// reports a 4-byte version, a 12-byte date and time, then a result.
	const size_t length = (uint32_t)header;
	if (payload == NULL || (header & (kBusy | kLarge)) != (kBusy | kLarge)
		|| ((header >> 56) & 15) != 0
		|| ((header >> 44) & 15) != 0 || ((header >> 32) & 255) != 1
		|| length < 38 || length > capacity || length > kInboxSize) {
		return false;
	}
	uint32_t command = Read32(payload + 4);
	size_t body = command >> 16;
	return (command & 0xffff) == 1
		&& (body == 0 || (body >= 30 && body <= length - 8))
		&& payload[36] == 0 && payload[37] == 0;
}


} // namespace IntelSst

#endif // INTEL_SST_PROTOCOL_H
