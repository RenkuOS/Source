/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the shared memory part of the bcm2711_vchiq module
	(vchiq_protocol.h): the layout the firmware expects and the setup of slot
	zero.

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


int
main()
{
	sSlots = (uint8*)calloc(VCHIQ_TOTAL_SLOTS, VCHIQ_SLOT_SIZE);
	if (sSlots == NULL)
		return 1;

	test_layout();
	test_slot_zero();

	free(sSlots);
	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
