/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the shared memory part of the bcm2711_vchiq module
	(vchiq_protocol.h): the layout the firmware expects and the setup of slot
	zero.
	Also messages in both directions, with this test playing the firmware's
	part (reading and recycling our slots, writing into its own), including
	full slots, positions that wrap past 4 GB, and messages the firmware
	could not have written. And the page lists of bulk transfers.

	Builds for RenkuOS (jam vchiq_protocol_test) and on any host:
	  c++ -std=c++17 -g -fsanitize=address,undefined \
	      -I<tree>/src/add-ons/kernel/generic/bcm2711_vchiq \
	      vchiq_protocol_test.cpp -o vchiq_protocol_test \
	      && ./vchiq_protocol_test
*/


#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __HAIKU__
// what the header under test uses of SupportDefs.h
typedef unsigned char uint8;
typedef short int16;
typedef unsigned short uint16;
typedef int int32;
typedef unsigned int uint32;
typedef unsigned long long uint64;
#else
#	include <SupportDefs.h>
#endif

#define VCHIQ_BARRIER()	do {} while (false)
#include "vchiq_protocol.h"


static int sFailures = 0;
static int sChecks = 0;

#define CHECK(condition) \
	do { \
		sChecks++; \
		if (!(condition)) { \
			sFailures++; \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, \
				#condition); \
		} \
	} while (false)


static uint8* sSlots;


static vchiq_slot_zero*
zero()
{
	return (vchiq_slot_zero*)sSlots;
}


static void
reset_slots()
{
	memset(sSlots, 0, VCHIQ_TOTAL_SLOTS * VCHIQ_SLOT_SIZE);
	vchiq_init_slot_zero(sSlots, 0xc0041000, 64);
}


/*!	The firmware's side of its own state, as it sets it up. */
static void
init_master_queue(uint32 position)
{
	vchiq_shared_state* master = &zero()->master;
	int32 queue = position / VCHIQ_SLOT_SIZE;
	int32 count = 0;
	for (int32 slot = master->slot_first; slot <= master->slot_last; slot++)
		master->slot_queue[(queue + count++) & VCHIQ_SLOT_QUEUE_MASK] = slot;
	master->slot_queue_recycle = queue + count;
	master->tx_pos = position;
}


/*!	Sets our state up as if \a position bytes had been sent and read. */
static void
move_slave_to(uint32 position)
{
	vchiq_shared_state* slave = &zero()->slave;
	int32 queue = position / VCHIQ_SLOT_SIZE;
	int32 count = 0;
	for (int32 slot = slave->slot_first; slot <= slave->slot_last; slot++)
		slave->slot_queue[(queue + count++) & VCHIQ_SLOT_QUEUE_MASK] = slot;
	slave->slot_queue_recycle = queue + count;
	slave->tx_pos = position;
}


static uint32 sRandom = 12345;


static uint32
next_random()
{
	sRandom = sRandom * 1103515245 + 12345;
	return sRandom >> 8;
}


static void
fill(uint8* data, uint32 size, uint32 seed)
{
	for (uint32 i = 0; i < size; i++)
		data[i] = (uint8)(seed * 31 + i);
}


static bool
filled(const uint8* data, uint32 size, uint32 seed)
{
	for (uint32 i = 0; i < size; i++) {
		if (data[i] != (uint8)(seed * 31 + i))
			return false;
	}
	return true;
}


/*!	Writes a message with \a writer and publishes it. */
static bool
write_message(vchiq_tx* writer, uint32 size, uint32 seed)
{
	vchiq_header* header = vchiq_tx_reserve(writer, size);
	if (header == NULL)
		return false;
	header->id = VCHIQ_MAKE_MSG(VCHIQ_MSG_DATA, seed & 0xfff, 7);
	header->size = size;
	fill(header->data, size, seed);
	writer->state->tx_pos = writer->position;
	return true;
}


/*!	Reads every published message with \a reader (and hands back the slots
	it has read), checks them against the seeds written, and returns the
	number of data messages, or -1 for a broken stream.
*/
static int
read_messages(vchiq_rx* reader, uint32* nextSeed, int* _slotsRecycled)
{
	int count = 0;
	bool broken;
	vchiq_header* header;
	while ((header = vchiq_rx_next(reader, &broken)) != NULL) {
		uint32 size = header->size;
		if (VCHIQ_MSG_TYPE(header->id) == VCHIQ_MSG_DATA) {
			uint32 seed = *nextSeed;
			bool ok = VCHIQ_MSG_SOURCE(header->id) == (seed & 0xfff)
				&& VCHIQ_MSG_DESTINATION(header->id) == 7
				&& filled(header->data, size, seed);
			if (!ok) {
				fprintf(stderr, "message %u is wrong\n", seed);
				return -1;
			}
			(*nextSeed)++;
			count++;
		} else if (VCHIQ_MSG_TYPE(header->id) != VCHIQ_MSG_PADDING)
			return -1;

		int32 slot = vchiq_rx_advance(reader, size);
		if (slot >= 0) {
			vchiq_rx_recycle(reader, slot);
			if (_slotsRecycled != NULL)
				(*_slotsRecycled)++;
		}
	}
	return broken ? -1 : count;
}


static void
test_layout()
{
	CHECK(offsetof(vchiq_slot_zero, platform_data) == 24);
	CHECK(offsetof(vchiq_slot_zero, master) == 32);
	CHECK(offsetof(vchiq_shared_state, trigger) == 16);
	CHECK(offsetof(vchiq_shared_state, tx_pos) == 28);
	CHECK(offsetof(vchiq_shared_state, recycle) == 32);
	CHECK(offsetof(vchiq_shared_state, slot_queue_recycle) == 44);
	CHECK(offsetof(vchiq_shared_state, sync_trigger) == 48);
	CHECK(offsetof(vchiq_shared_state, sync_release) == 60);
	CHECK(offsetof(vchiq_shared_state, slot_queue) == 72);
	CHECK(offsetof(vchiq_shared_state, debug) == 328);
	CHECK(offsetof(vchiq_slot_zero, slots) == 776);
	CHECK(sizeof(vchiq_header) == VCHIQ_HEADER_SIZE);

	CHECK(vchiq_stride(0) == 8);
	CHECK(vchiq_stride(1) == 16);
	CHECK(vchiq_stride(8) == 16);
	CHECK(vchiq_stride(9) == 24);
	CHECK(vchiq_stride(VCHIQ_MAX_MESSAGE) == VCHIQ_SLOT_SIZE);

	int32 id = VCHIQ_MAKE_MSG(VCHIQ_MSG_BULK_TX_DONE, 0xabc, 0x123);
	CHECK(VCHIQ_MSG_TYPE(id) == VCHIQ_MSG_BULK_TX_DONE);
	CHECK(VCHIQ_MSG_SOURCE(id) == 0xabc);
	CHECK(VCHIQ_MSG_DESTINATION(id) == 0x123);
	CHECK(VCHIQ_MAKE_MSG(VCHIQ_MSG_CONNECT, 0, 0) == 0x01000000);
}


static void
test_slot_zero()
{
	reset_slots();
	vchiq_slot_zero* z = zero();
	CHECK(z->magic == 0x56434849);
	CHECK(z->version == 8 && z->version_min == 3);
	CHECK(z->slot_zero_size == 1288 && z->slot_size == 4096);
	CHECK(z->max_slots == 128 && z->max_slots_per_side == 64);
	CHECK((uint32)z->platform_data[0] == 0xc0041000);
	CHECK(z->platform_data[1] == 64);

	// as Linux: slot 1 and 33 for synchronous messages, 31 slots each
	CHECK(z->master.slot_sync == 1);
	CHECK(z->master.slot_first == 2 && z->master.slot_last == 32);
	CHECK(z->slave.slot_sync == 33);
	CHECK(z->slave.slot_first == 34 && z->slave.slot_last == 64);
	CHECK(z->slave.slot_last < VCHIQ_TOTAL_SLOTS);

	CHECK(z->slave.slot_queue_recycle == 31);
	bool queueOk = true;
	for (int32 i = 0; i < 31; i++)
		queueOk &= z->slave.slot_queue[i] == 34 + i;
	CHECK(queueOk);
	CHECK(z->slave.tx_pos == 0);
	CHECK(z->slave.debug[0] == VCHIQ_DEBUG_ENTRIES);
	CHECK(z->slave.sync_release.fired == 1);
	CHECK(z->slave.initialised == 0);
		// set by the module once its interrupt handler is in place
	CHECK(vchiq_slot_header(sSlots, 33, 0)->id == 0);
		// a padding message
	CHECK(z->master.slot_queue_recycle == 0 && z->master.tx_pos == 0);
		// the firmware's own
}


/*!	Our messages, read by the "firmware", starting at \a position. */
static void
test_sending(uint32 position)
{
	reset_slots();
	move_slave_to(position);
	vchiq_tx writer = { &zero()->slave, sSlots, position };
	vchiq_rx firmware = { &zero()->slave, sSlots, zero()->slave.slot_first,
		zero()->slave.slot_last, position };

	uint32 written = 0;
	uint32 read = 0;
	int failures = 0;
	for (int round = 0; round < 2000; round++) {
		uint32 size = next_random() % (VCHIQ_MAX_MESSAGE + 1);
		if (round % 7 == 0)
			size = VCHIQ_MAX_MESSAGE;
		if (!write_message(&writer, size, written)) {
			failures++;
			continue;
		}
		written++;
		if (round % 3 == 0 && read_messages(&firmware, &read, NULL) < 0)
			break;
	}
	CHECK(read_messages(&firmware, &read, NULL) >= 0);
	CHECK(read == written);
	CHECK(failures == 0);
		// the reader keeps up: never more than 31 slots in use
	CHECK(firmware.position == writer.position);
	CHECK(writer.position - position > 2000u * 2000);
}


/*!	Without a reader the writer fills exactly its 31 slots, changes nothing
	while it has to wait, and goes on once slots come back.
*/
static void
test_full_slots(uint32 position)
{
	reset_slots();
	move_slave_to(position);
	vchiq_tx writer = { &zero()->slave, sSlots, position };
	vchiq_rx firmware = { &zero()->slave, sSlots, zero()->slave.slot_first,
		zero()->slave.slot_last, position };

	// messages of 1000 bytes: four fit into a slot (4 x 1008 = 4032)
	uint32 written = 0;
	while (write_message(&writer, 1000, written))
		written++;
	CHECK(written == 31 * 4);
	CHECK(writer.position == position + 30 * 4096 + 4032);

	uint8 before[VCHIQ_SLOT_SIZE];
	int32 lastSlot = zero()->slave.slot_queue[((position + 30 * 4096) / 4096)
		& VCHIQ_SLOT_QUEUE_MASK];
	memcpy(before, sSlots + lastSlot * 4096, sizeof(before));
	uint32 stuck = writer.position;
	CHECK(vchiq_tx_reserve(&writer, 1000) == NULL);
	CHECK(vchiq_tx_reserve(&writer, 1000) == NULL);
	CHECK(writer.position == stuck);
	CHECK(memcmp(before, sSlots + lastSlot * 4096, sizeof(before)) == 0);
		// no padding written yet

	// a message that still fits in the slot is fine
	CHECK(write_message(&writer, 56, written));
	written++;
	CHECK(vchiq_tx_reserve(&writer, 0) == NULL);

	uint32 read = 0;
	int recycled = 0;
	CHECK(read_messages(&firmware, &read, &recycled) == (int)written);
	CHECK(recycled == 31);
	CHECK(zero()->slave.slot_queue_recycle - (int32)(position / 4096) == 62);

	CHECK(write_message(&writer, 1000, written));
	written++;
	CHECK(read_messages(&firmware, &read, NULL) == 1);
	CHECK(read == written);
}


/*!	The firmware's messages, read by us. */
static void
test_receiving(uint32 position)
{
	reset_slots();
	init_master_queue(position);
	vchiq_tx firmware = { &zero()->master, sSlots, position };
	vchiq_rx reader = { &zero()->master, sSlots, zero()->master.slot_first,
		zero()->master.slot_last, position };

	uint32 written = 0;
	uint32 read = 0;
	int recycled = 0;
	for (int round = 0; round < 3000; round++) {
		uint32 size = next_random() % 600;
		CHECK(write_message(&firmware, size, written));
		written++;
		if (round % 5 == 4)
			CHECK(read_messages(&reader, &read, &recycled) == 5);
	}
	CHECK(read == written);
	CHECK(recycled > 31);
	// the slots went back into the firmware's own queue, never ours
	CHECK(zero()->master.slot_queue_recycle - (int32)(position / 4096)
		== 31 + recycled);
	bool inRange = true;
	for (int32 i = 0; i < VCHIQ_MAX_SLOTS_PER_SIDE; i++) {
		int32 slot = zero()->master.slot_queue[i];
		inRange &= slot >= 2 && slot <= 32;
	}
	CHECK(inRange);
	CHECK(zero()->slave.slot_queue_recycle == 31);
}


static void
test_broken_streams()
{
	bool broken;

	// a message that would leave its slot
	reset_slots();
	init_master_queue(0);
	vchiq_tx firmware = { &zero()->master, sSlots, 0 };
	vchiq_rx reader = { &zero()->master, sSlots, 2, 32, 0 };
	CHECK(write_message(&firmware, 4000, 1));
	CHECK(write_message(&firmware, 16, 2));
	vchiq_slot_header(sSlots, 2, 0)->size = 4089;
	CHECK(vchiq_rx_next(&reader, &broken) == NULL && broken);
	CHECK(reader.position == 0);

	// a slot that is not the firmware's
	reset_slots();
	init_master_queue(0);
	firmware.position = 0;
	CHECK(write_message(&firmware, 16, 1));
	zero()->master.slot_queue[0] = 40;
	CHECK(vchiq_rx_next(&reader, &broken) == NULL && broken);
	zero()->master.slot_queue[0] = 1;
		// its sync slot is not a message slot either
	CHECK(vchiq_rx_next(&reader, &broken) == NULL && broken);

	// nothing published: no message, not broken
	reset_slots();
	init_master_queue(0);
	CHECK(vchiq_rx_next(&reader, &broken) == NULL && !broken);
}


//	#pragma mark - bulk transfers


/*!	Reads \a list as the firmware does and compares it with \a pages. */
static bool
list_covers(const vchiq_pagelist* list, uint32 runs, const uint64* pages,
	uint32 pageCount)
{
	uint32 page = 0;
	for (uint32 i = 0; i < runs; i++) {
		uint64 address = (uint64)(list->runs[i] & ~0xffu) << 4;
		for (uint32 k = 0; k <= (list->runs[i] & 0xff); k++) {
			if (page == pageCount || pages[page++] != address + k * 4096ull)
				return false;
		}
	}
	return page == pageCount;
}


static void
test_page_lists()
{
	// on the heap, exactly as large as the real ones
	vchiq_pagelist* list = (vchiq_pagelist*)malloc(VCHIQ_PAGE_SIZE);
	uint64* pages = (uint64*)malloc(VCHIQ_MAX_RUNS * sizeof(uint64));

	CHECK(sizeof(vchiq_pagelist) == 8 && offsetof(vchiq_pagelist, type) == 4);
	CHECK(VCHIQ_MAX_BULK == 1022 * 4096);

	// no two pages next to each other, all above 4 GB: the longest list
	for (uint32 i = 0; i < VCHIQ_MAX_RUNS; i++)
		pages[i] = 0xfffffe000ull - i * 0x2000;
	CHECK(vchiq_build_pagelist(list, pages, VCHIQ_MAX_BULK, true, 0) == 1022);
	CHECK(list_covers(list, 1022, pages, 1022));
	CHECK(list->runs[0] == 0xfffffe00);
	CHECK(list->length == VCHIQ_MAX_BULK && list->offset == 0);
	CHECK(vchiq_build_pagelist(list, pages, VCHIQ_MAX_BULK + 1, true, 0) == 0);
	CHECK(vchiq_build_pagelist(list, pages, 0, true, 0) == 0);
	CHECK(vchiq_build_pagelist(list, pages, 64, true, 64) == 0);

	// all in one piece: 256 pages in a run at most
	for (uint32 i = 0; i < VCHIQ_MAX_RUNS; i++)
		pages[i] = 0x40000000ull + i * 4096ull;
	CHECK(vchiq_build_pagelist(list, pages, 600 * 4096, false, 0) == 3);
	CHECK(list->runs[0] == 0x040000ff && list->runs[2] == (0x04020000 | 87));
	CHECK(list_covers(list, 3, pages, 600));

	// only the pages the size needs
	CHECK(vchiq_build_pagelist(list, pages, 4096, true, 0) == 1);
	CHECK(list->runs[0] == 0x04000000);
	CHECK(vchiq_build_pagelist(list, pages, 4097, true, 0) == 1);
	CHECK(list->runs[0] == 0x04000001);

	// addresses the list cannot hold
	pages[1] = 1ull << 36;
	CHECK(vchiq_build_pagelist(list, pages, 8192, true, 0) == 0);
	CHECK(vchiq_build_pagelist(list, pages, 4096, true, 0) == 1);
	pages[0] = 0x1234;
	CHECK(vchiq_build_pagelist(list, pages, 4096, true, 0) == 0);

	for (int round = 0; round < 500; round++) {
		uint32 count = 1 + next_random() % VCHIQ_MAX_RUNS;
		uint64 address = (uint64)(next_random() % 0x100000) * 4096;
		for (uint32 i = 0; i < count; i++) {
			pages[i] = address;
			address += next_random() % 8 == 0 ? 3 * 4096 : 4096;
		}
		uint32 size = (count - 1) * 4096 + 1 + next_random() % 4096;
		uint32 runs = vchiq_build_pagelist(list, pages, size, true, 5);
		CHECK(runs > 0 && list_covers(list, runs, pages, count));
	}

	free(pages);
	free(list);
}


/*!	The firmware's part of a transfer to us of \a actual bytes: whole cache
	lines go to the memory, the rest into the fragment.
*/
static void
test_fragment(uint32 size, uint32 actual, uint32 number)
{
	uint64 page = 0x1000;
	uint8 listMemory[16];
	vchiq_pagelist* list = (vchiq_pagelist*)listMemory;
	uint8* data = (uint8*)calloc(1, size);
	uint8* fragments
		= (uint8*)calloc(VCHIQ_FRAGMENT_COUNT, VCHIQ_FRAGMENT_SIZE);
	uint8 source[4096];
	fill(source, sizeof(source), number);

	CHECK(vchiq_build_pagelist(list, &page, size, true, number) == 1);
	CHECK(list->type == (size % 64 == 0 ? 1 : 2 + number));
	uint32 tail = list->type >= 2 ? actual % 64 : 0;
	memcpy(data, source, actual - tail);
	memcpy(fragments + number * 128 + 64, source + actual - tail, tail);

	vchiq_finish_receive(list, data, actual, fragments);
	CHECK(memcmp(data, source, actual) == 0);
	bool untouched = true;
	for (uint32 i = actual; i < size; i++)
		untouched &= data[i] == 0;
	CHECK(untouched);

	CHECK(vchiq_build_pagelist(list, &page, size, false, number) == 1);
	CHECK(list->type == 0);

	free(fragments);
	free(data);
}


int
main()
{
	sSlots = (uint8*)calloc(VCHIQ_TOTAL_SLOTS, VCHIQ_SLOT_SIZE);
	if (sSlots == NULL)
		return 1;

	test_layout();
	test_slot_zero();

	// from the start, and across the end of the 32 bit positions
	static const uint32 kStarts[] = { 0, 0xfffc0000, 0xffffe000 };
	for (size_t i = 0; i < sizeof(kStarts) / sizeof(kStarts[0]); i++) {
		test_sending(kStarts[i]);
		test_full_slots(kStarts[i]);
		test_receiving(kStarts[i]);
	}
	test_broken_streams();
	test_page_lists();
	test_fragment(64, 64, 0);
	test_fragment(100, 100, 0);
	test_fragment(100, 100, 63);
	test_fragment(8, 8, 7);
	test_fragment(96, 96, 7);
	test_fragment(4092, 4092, 63);
	test_fragment(4092, 130, 1);
	test_fragment(4092, 0, 1);
	test_fragment(4092, 128, 1);
	test_fragment(4096, 70, 1);

	free(sSlots);
	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
