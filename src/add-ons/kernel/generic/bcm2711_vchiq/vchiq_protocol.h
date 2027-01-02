/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef VCHIQ_PROTOCOL_H
#define VCHIQ_PROTOCOL_H


/*!	The shared memory of VCHIQ, the message channel between the ARM and the
	VideoCore firmware, and the plain computations on it: setting it up,
	writing messages into our slots and reading the firmware's. No kernel
	calls, so that a host test can play the firmware's part.

	The memory is cut into 4 KiB slots. Slot zero holds a header and the
	state of each side ("master" is the VideoCore, "slave" the ARM). Each
	side owns half of the other slots: it writes its messages into them one
	after the other (a header with the type, the ports and the size, then the
	data, padded to 8 bytes) and publishes how far it got in tx_pos. The
	reader hands a slot back to its owner's slot_queue once it has read all of
	it. Positions are byte counts that keep growing; the slot a position lies
	in is slot_queue[position / 4096 % 64].

	The layout and the message format are facts of Broadcom's protocol, as
	in vchiq_core.h and vchiq_cfg.h of Raspberry Pi's Linux tree
	(GPL-2.0 OR BSD-3-Clause; only the facts are used here).

	VCHIQ_BARRIER() must be defined before this file is included: a full
	memory barrier on the target, nothing for a host test.
*/


#include <stddef.h>


#define VCHIQ_MAGIC					(('V' << 24) | ('C' << 16) | ('H' << 8) | 'I')
#define VCHIQ_VERSION				8
#define VCHIQ_VERSION_MIN			3

#define VCHIQ_SLOT_SIZE				4096
#define VCHIQ_SLOT_MASK				(VCHIQ_SLOT_SIZE - 1)
#define VCHIQ_MAX_SLOTS				128
#define VCHIQ_MAX_SLOTS_PER_SIDE	64
#define VCHIQ_SLOT_QUEUE_MASK		(VCHIQ_MAX_SLOTS_PER_SIDE - 1)
#define VCHIQ_DEBUG_ENTRIES			11
	// the firmware's state has a debug array of this size

// Our block: slot zero, then 32 slots for each side (as Linux).
#define VCHIQ_SLOTS_PER_SIDE		32
#define VCHIQ_TOTAL_SLOTS			(1 + 2 * VCHIQ_SLOTS_PER_SIDE)

#define VCHIQ_HEADER_SIZE			8
#define VCHIQ_MAX_MESSAGE			(VCHIQ_SLOT_SIZE - VCHIQ_HEADER_SIZE)

enum {
	VCHIQ_MSG_PADDING				= 0,
	VCHIQ_MSG_CONNECT				= 1,
	VCHIQ_MSG_OPEN					= 2,
	VCHIQ_MSG_OPENACK				= 3,
	VCHIQ_MSG_CLOSE					= 4,
	VCHIQ_MSG_DATA					= 5,
	VCHIQ_MSG_BULK_RX				= 6,
	VCHIQ_MSG_BULK_TX				= 7,
	VCHIQ_MSG_BULK_RX_DONE			= 8,
	VCHIQ_MSG_BULK_TX_DONE			= 9,
	VCHIQ_MSG_PAUSE					= 10,
	VCHIQ_MSG_RESUME				= 11,
	VCHIQ_MSG_REMOTE_USE			= 12,
	VCHIQ_MSG_REMOTE_RELEASE		= 13,
	VCHIQ_MSG_REMOTE_USE_ACTIVE		= 14
};

#define VCHIQ_PORT_MASK				0xfff
#define VCHIQ_MAKE_MSG(type, source, destination) \
	((int32)(((uint32)(type) << 24) | (((uint32)(source) & VCHIQ_PORT_MASK) \
		<< 12) | ((uint32)(destination) & VCHIQ_PORT_MASK)))
#define VCHIQ_MSG_TYPE(id)			((uint32)(id) >> 24)
#define VCHIQ_MSG_SOURCE(id)		(((uint32)(id) >> 12) & VCHIQ_PORT_MASK)
#define VCHIQ_MSG_DESTINATION(id)	((uint32)(id) & VCHIQ_PORT_MASK)


struct vchiq_header {
	int32	id;
	uint32	size;
	uint8	data[0];
};

/*!	Stands for a semaphore of the reader: the writer sets "fired", and
	rings the doorbell if the reader has "armed" it (it sleeps).
*/
struct vchiq_remote_event {
	int32	armed;
	int32	fired;
	uint32	unused;
};

struct vchiq_shared_state {
	int32						initialised;
	int32						slot_first;
	int32						slot_last;
	int32						slot_sync;
	vchiq_remote_event			trigger;
	uint32						tx_pos;
	vchiq_remote_event			recycle;
	int32						slot_queue_recycle;
	vchiq_remote_event			sync_trigger;
	vchiq_remote_event			sync_release;
	int32						slot_queue[VCHIQ_MAX_SLOTS_PER_SIDE];
	int32						debug[VCHIQ_DEBUG_ENTRIES];
};

struct vchiq_slot_info {
	int16	use_count;
	int16	release_count;
};

struct vchiq_slot_zero {
	int32						magic;
	int16						version;
	int16						version_min;
	int32						slot_zero_size;
	int32						slot_size;
	int32						max_slots;
	int32						max_slots_per_side;
	int32						platform_data[2];
		// the fragment buffers of bulk reads: bus address, count
	vchiq_shared_state			master;
	vchiq_shared_state			slave;
	vchiq_slot_info				slots[VCHIQ_MAX_SLOTS];
};

static_assert(sizeof(vchiq_shared_state) == 372, "firmware layout");
static_assert(offsetof(vchiq_slot_zero, slave) == 404, "firmware layout");
static_assert(sizeof(vchiq_slot_zero) == 1288, "firmware layout");
static_assert(sizeof(vchiq_slot_zero) <= VCHIQ_SLOT_SIZE, "one slot");


/*!	The room a message of \a size bytes takes: the header and the data,
	rounded up to 8 bytes.
*/
static inline uint32
vchiq_stride(uint32 size)
{
	return (size + 2 * VCHIQ_HEADER_SIZE - 1) & ~(uint32)(VCHIQ_HEADER_SIZE - 1);
}


static inline vchiq_header*
vchiq_slot_header(uint8* slots, int32 slot, uint32 position)
{
	return (vchiq_header*)(slots + (size_t)slot * VCHIQ_SLOT_SIZE
		+ (position & VCHIQ_SLOT_MASK));
}


/*!	Sets up slot zero of a zeroed block of VCHIQ_TOTAL_SLOTS slots (as the
	ARM side must before it tells the firmware where the block is): the
	header, the slots of each side, and our queue of free slots.
	\a fragments is the bus address of \a fragmentCount fragment buffers.
*/
static inline void
vchiq_init_slot_zero(uint8* slots, uint32 fragments, int32 fragmentCount)
{
	vchiq_slot_zero* zero = (vchiq_slot_zero*)slots;
	zero->magic = VCHIQ_MAGIC;
	zero->version = VCHIQ_VERSION;
	zero->version_min = VCHIQ_VERSION_MIN;
	zero->slot_zero_size = sizeof(vchiq_slot_zero);
	zero->slot_size = VCHIQ_SLOT_SIZE;
	zero->max_slots = VCHIQ_MAX_SLOTS;
	zero->max_slots_per_side = VCHIQ_MAX_SLOTS_PER_SIDE;
	zero->platform_data[0] = (int32)fragments;
	zero->platform_data[1] = fragmentCount;

	// slot 1 and 33 are each side's slot for synchronous messages
	zero->master.slot_sync = 1;
	zero->master.slot_first = 2;
	zero->master.slot_last = VCHIQ_SLOTS_PER_SIDE;
	zero->slave.slot_sync = 1 + VCHIQ_SLOTS_PER_SIDE;
	zero->slave.slot_first = 2 + VCHIQ_SLOTS_PER_SIDE;
	zero->slave.slot_last = 2 * VCHIQ_SLOTS_PER_SIDE;

	vchiq_shared_state* local = &zero->slave;
	int32 count = 0;
	for (int32 slot = local->slot_first; slot <= local->slot_last; slot++)
		local->slot_queue[count++] = slot;
	local->slot_queue_recycle = count;
	local->tx_pos = 0;
	local->debug[0] = VCHIQ_DEBUG_ENTRIES;

	vchiq_slot_header(slots, local->slot_sync, 0)->id
		= VCHIQ_MAKE_MSG(VCHIQ_MSG_PADDING, 0, 0);
	// the sync slot is free
	local->sync_release.fired = 1;
}


#endif	// VCHIQ_PROTOCOL_H
