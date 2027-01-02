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
#include <string.h>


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


//	#pragma mark - writing


/*!	The writing side of one end. \c position is the writer's copy of
	state->tx_pos (only the writer changes it).
*/
struct vchiq_tx {
	volatile vchiq_shared_state*	state;
	uint8*							slots;
	uint32							position;
};


/*!	Whether the slot that starts at \a position has come back from the
	reader: slot_queue_recycle counts the slots handed out so far.
*/
static inline bool
vchiq_tx_slot_free(const vchiq_tx* tx, uint32 position)
{
	VCHIQ_BARRIER();
	uint32 end = (uint32)tx->state->slot_queue_recycle * VCHIQ_SLOT_SIZE;
	return (int32)(end - position) > 0;
}


/*!	Room for a message of \a size bytes (at most VCHIQ_MAX_MESSAGE): returns
	where its header goes and moves the position past it, or NULL if the next
	slot is still with the reader (wait for it to recycle one, then try
	again; nothing was changed). A message never crosses the end of a slot:
	the rest of the slot becomes a padding message.
*/
static inline vchiq_header*
vchiq_tx_reserve(vchiq_tx* tx, uint32 size)
{
	uint32 stride = vchiq_stride(size);
	uint32 position = tx->position;
	uint32 room = VCHIQ_SLOT_SIZE - (position & VCHIQ_SLOT_MASK);
	uint32 start = stride > room ? position + room : position;

	if ((start & VCHIQ_SLOT_MASK) == 0 && !vchiq_tx_slot_free(tx, start))
		return NULL;

	if (start != position) {
		vchiq_header* padding = vchiq_slot_header(tx->slots,
			tx->state->slot_queue[(position / VCHIQ_SLOT_SIZE)
				& VCHIQ_SLOT_QUEUE_MASK], position);
		padding->id = VCHIQ_MAKE_MSG(VCHIQ_MSG_PADDING, 0, 0);
		padding->size = room - VCHIQ_HEADER_SIZE;
	}

	tx->position = start + stride;
	return vchiq_slot_header(tx->slots,
		tx->state->slot_queue[(start / VCHIQ_SLOT_SIZE) & VCHIQ_SLOT_QUEUE_MASK],
		start);
}


//	#pragma mark - reading


/*!	The reading side of one end: \c state is the writer's shared state,
	\c first and \c last the slots it may write into (from our own setup, not
	from the shared memory).
*/
struct vchiq_rx {
	volatile vchiq_shared_state*	state;
	uint8*							slots;
	int32							first;
	int32							last;
	uint32							position;
};


/*!	The next message, or NULL if there is none. A message the writer could
	not have written (a slot outside its range, a size that leaves the slot)
	sets \a _broken: the stream cannot be followed after it.
*/
static inline vchiq_header*
vchiq_rx_next(vchiq_rx* rx, bool* _broken)
{
	*_broken = false;
	VCHIQ_BARRIER();
	if (rx->position == rx->state->tx_pos)
		return NULL;
	VCHIQ_BARRIER();

	int32 slot = rx->state->slot_queue[(rx->position / VCHIQ_SLOT_SIZE)
		& VCHIQ_SLOT_QUEUE_MASK];
	if (slot < rx->first || slot > rx->last) {
		*_broken = true;
		return NULL;
	}

	vchiq_header* header = vchiq_slot_header(rx->slots, slot, rx->position);
	uint32 size = header->size;
	if (size > VCHIQ_MAX_MESSAGE || (rx->position & VCHIQ_SLOT_MASK)
			+ vchiq_stride(size) > VCHIQ_SLOT_SIZE) {
		*_broken = true;
		return NULL;
	}
	return header;
}


/*!	Moves past a message of \a size bytes that vchiq_rx_next() returned.
	Returns the slot that has been read to its end, which goes back to the
	writer with vchiq_rx_recycle(), or -1.
*/
static inline int32
vchiq_rx_advance(vchiq_rx* rx, uint32 size)
{
	int32 slot = rx->state->slot_queue[(rx->position / VCHIQ_SLOT_SIZE)
		& VCHIQ_SLOT_QUEUE_MASK];
	rx->position += vchiq_stride(size);
	return (rx->position & VCHIQ_SLOT_MASK) == 0 ? slot : -1;
}


/*!	Hands \a slot back to the writer; it is told with its recycle event. */
static inline void
vchiq_rx_recycle(vchiq_rx* rx, int32 slot)
{
	volatile vchiq_shared_state* state = rx->state;
	int32 recycle = state->slot_queue_recycle;
	state->slot_queue[recycle & VCHIQ_SLOT_QUEUE_MASK] = slot;
	VCHIQ_BARRIER();
	state->slot_queue_recycle = recycle + 1;
	VCHIQ_BARRIER();
}


//	#pragma mark - bulk transfers


/*!	In a bulk transfer the firmware copies from or to our memory itself. Our
	message only has the bus address of a page list and the size. Transfers
	of a service in one direction are done in the order of their messages;
	the firmware keeps at most VCHIQ_MAX_BULKS of them.
*/
#define VCHIQ_MAX_BULKS				4

#define VCHIQ_PAGE_SIZE				4096
#define VCHIQ_CACHE_LINE_SIZE		64
#define VCHIQ_FRAGMENT_SIZE			(2 * VCHIQ_CACHE_LINE_SIZE)
#define VCHIQ_FRAGMENT_COUNT		64

enum {
	VCHIQ_PAGELIST_WRITE				= 0,
	VCHIQ_PAGELIST_READ					= 1,
	VCHIQ_PAGELIST_READ_WITH_FRAGMENTS	= 2
		// plus the number of the fragment buffer
};

struct vchiq_pagelist {
	uint32	length;
	uint16	type;
	uint16	offset;
	uint32	runs[0];
};

// A list is one page, which also limits the size of a transfer.
#define VCHIQ_MAX_RUNS \
	((VCHIQ_PAGE_SIZE - sizeof(vchiq_pagelist)) / sizeof(uint32))
#define VCHIQ_MAX_BULK				(VCHIQ_MAX_RUNS * VCHIQ_PAGE_SIZE)

// A run on the BCM2711: bits 8 to 31 are bits 12 to 35 of the physical
// address, the low bits the number of pages that follow the first one.
#define VCHIQ_MAX_RUN_PAGES			256


/*!	Fills in \a list for a transfer of the first \a size bytes of the memory
	made of \a pages. When the firmware writes (\a receive) and the last
	cache line is not full, it puts that part into the fragment buffer
	\a fragment, see vchiq_finish_receive().
	Returns the number of runs, or 0 if the transfer is impossible.
*/
static inline uint32
vchiq_build_pagelist(vchiq_pagelist* list, const uint64* pages, size_t size,
	bool receive, uint32 fragment)
{
	if (size == 0 || size > VCHIQ_MAX_BULK || fragment >= VCHIQ_FRAGMENT_COUNT)
		return 0;

	list->length = size;
	list->offset = 0;
	if (!receive)
		list->type = VCHIQ_PAGELIST_WRITE;
	else if (size % VCHIQ_CACHE_LINE_SIZE == 0)
		list->type = VCHIQ_PAGELIST_READ;
	else
		list->type = VCHIQ_PAGELIST_READ_WITH_FRAGMENTS + fragment;

	uint32 pageCount = (size + VCHIQ_PAGE_SIZE - 1) / VCHIQ_PAGE_SIZE;
	uint32 runs = 0;
	for (uint32 i = 0; i < pageCount;) {
		uint64 address = pages[i];
		if (address % VCHIQ_PAGE_SIZE != 0 || (address >> 36) != 0)
			return 0;

		uint32 count = 1;
		while (i + count < pageCount && count < VCHIQ_MAX_RUN_PAGES
			&& pages[i + count] == address + (uint64)count * VCHIQ_PAGE_SIZE) {
			count++;
		}
		list->runs[runs++] = (uint32)(address >> 4) | (count - 1);
		i += count;
	}
	return runs;
}


/*!	Completes \a data after the firmware wrote \a actual bytes to it as
	\a list says: the last, partial cache line comes from the second half of
	the fragment buffer (the first half is for a partial first line, which
	our page aligned memory never has).
*/
static inline void
vchiq_finish_receive(const vchiq_pagelist* list, uint8* data, uint32 actual,
	const uint8* fragments)
{
	uint32 tail = actual % VCHIQ_CACHE_LINE_SIZE;
	if (list->type < VCHIQ_PAGELIST_READ_WITH_FRAGMENTS || tail == 0)
		return;

	memcpy(data + actual - tail, fragments + VCHIQ_CACHE_LINE_SIZE
			+ (list->type - VCHIQ_PAGELIST_READ_WITH_FRAGMENTS)
				* VCHIQ_FRAGMENT_SIZE, tail);
}


#endif	// VCHIQ_PROTOCOL_H
