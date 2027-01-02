/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * The ARM side of VCHIQ, the message channel to the services of the
 * VideoCore firmware of the Raspberry Pi 4. Ported from air/OS's vchiq
 * module (src/add-ons/kernel/generic/vchiq/vchiq.cpp, MIT); it finds its
 * doorbell through ACPI instead of the device tree and uses the shared
 * bcm2711_mailbox module.
 */


/*!	Both sides share a block of memory below 1 GB (vchiq_protocol.h). A
	"remote event" in it stands for a semaphore: the writer sets it and
	rings the reader's doorbell if the reader sleeps on it. The firmware rings
	ours, the interrupt of the ACPI device "BCM2835", by writing its BELL2
	register; we ring the firmware's the same way and read BELL0 to see and
	clear ours.

	One thread reads the firmware's messages and hands those of a service to
	its hook. Senders take the slot lock and write directly into our slots.
	For larger data a message only names memory of ours, and the firmware
	copies from or to it (a bulk transfer).

	Left out, as nothing here needs it yet: services opened by the firmware,
	synchronous services, suspend and resume, and message quotas per service.
*/


#include <bcm2711_vchiq.h>

#include <stdlib.h>
#include <string.h>

#include <ACPI.h>
#include <KernelExport.h>
#include <bcm2711_mailbox.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include "acpi.h"

#define VCHIQ_BARRIER()	asm volatile("dsb sy" : : : "memory")
#include "vchiq_protocol.h"


#define ERROR(x...)	dprintf("bcm2711_vchiq: " x)
//#define TRACE_VCHIQ
#ifdef TRACE_VCHIQ
#	define TRACE(x...)	dprintf("bcm2711_vchiq: " x)
#else
#	define TRACE(x...)	do {} while (false)
#endif


static const uint32 kTagVchiqInit = 0x00048010;

// The doorbell registers, in 32 bit words from the start of the ACPI range.
static const uint32 kBell0 = 0;
static const uint32 kBell2 = 2;
static const uint32 kBellActive = 0x4;
static const size_t kBellRangeSize = (kBell2 + 1) * 4;

// The VideoCore sees the first gigabyte of RAM at this bus address.
static const uint32 kVideoCoreBusAlias = 0xc0000000;
static const phys_addr_t kVideoCoreLimit = 0x40000000;

static const bigtime_t kReplyTimeout = 2000000;
static const bigtime_t kSlotTimeout = 2000000;


static bcm2711_mailbox_module_info* sMailbox;

static phys_addr_t sDoorbellAddress;
static uint32 sInterrupt;

static mutex sStartLock = MUTEX_INITIALIZER("vchiq start");
static status_t sStartStatus = B_NO_INIT;
static bool sMemoryGiven;
	// the firmware was told about the slots
static area_id sDoorbellArea = -1;
static volatile uint32* sDoorbell;
static area_id sSlotArea = -1;
static uint8* sSlots;

static volatile vchiq_shared_state* sLocal;
static volatile vchiq_shared_state* sRemote;
static sem_id sTriggerSem = -1;
static sem_id sRecycleSem = -1;
static sem_id sConnectSem = -1;

static mutex sTxLock = MUTEX_INITIALIZER("vchiq send");
static vchiq_tx sTx;
static vchiq_rx sRx;
	// only the receiving thread uses it

// A service's local port is its index in the table.
static const uint32 kMaxServices = 64;

enum {
	SERVICE_OPENING,
	SERVICE_OPEN,
	SERVICE_CLOSING,
		// we sent CLOSE and wait for the firmware's
	SERVICE_CLOSED
};

struct vchiq_bulk_buffer {
	area_id				area;
	uint8*				data;
	size_t				size;
	uint64*				pages;
	area_id				listArea;
	vchiq_pagelist*		list;
	uint32				listAddress;
		// on the VideoCore's bus
	uint32				fragment;
	size_t				transferSize;
	bool				busy;
		// the firmware may use the memory
};

// The transfers of one direction the firmware has, oldest first.
struct bulk_queue {
	vchiq_bulk_buffer*	buffers[VCHIQ_MAX_BULKS];
	uint32				count;
};

struct vchiq_service {
	uint32				fourcc;
	uint32				localPort;
	uint32				remotePort;
	int32				state;
	int16				peerVersion;
	vchiq_service_hook	hook;
	void*				cookie;
	sem_id				replySem;
		// the firmware answered our OPEN or CLOSE
	bulk_queue			bulks[2];
		// to send, to receive
};

struct open_payload {
	uint32	fourcc;
	int32	client_id;
	int16	version;
	int16	version_min;
};

static mutex sServiceLock = MUTEX_INITIALIZER("vchiq services");
	// the table and the services' states; held while a hook runs
static vchiq_service* sServices[kMaxServices];
static uint32 sNextPort;

static mutex sBulkLock = MUTEX_INITIALIZER("vchiq bulk");
	// the bulk queues, in the order of their messages, and what follows
static uint64 sUsedFragments;
static uint8* sFragments;


//	#pragma mark - remote events


/*!	Waits until the firmware signals \a event, or \a timeout passes. */
static status_t
wait_remote_event(volatile vchiq_remote_event* event, sem_id sem,
	bigtime_t timeout)
{
	while (event->fired == 0) {
		event->armed = 1;
		VCHIQ_BARRIER();
		if (event->fired != 0)
			break;

		status_t status = acquire_sem_etc(sem, 1, B_RELATIVE_TIMEOUT,
			timeout);
		if (status != B_OK) {
			event->armed = 0;
			return status;
		}
	}

	event->armed = 0;
	VCHIQ_BARRIER();
	event->fired = 0;
	// The caller looks at what the event announces only after this: a read
	// that came first could miss what the next event, lost here, stood for.
	VCHIQ_BARRIER();
	return B_OK;
}


static void
signal_remote_event(volatile vchiq_remote_event* event)
{
	VCHIQ_BARRIER();
	event->fired = 1;
	VCHIQ_BARRIER();
	if (event->armed != 0)
		sDoorbell[kBell2] = 0;
}


/*!	Wakes our waiter of \a event if the firmware fired it while it slept. */
static bool
poll_remote_event(volatile vchiq_remote_event* event, sem_id sem)
{
	if (event->fired == 0 || event->armed == 0)
		return false;

	event->armed = 0;
	release_sem_etc(sem, 1, B_DO_NOT_RESCHEDULE);
	return true;
}


static int32
doorbell_interrupt(void* data)
{
	// reading clears it
	if ((sDoorbell[kBell0] & kBellActive) == 0)
		return B_UNHANDLED_INTERRUPT;

	bool wake = poll_remote_event(&sLocal->trigger, sTriggerSem);
	wake |= poll_remote_event(&sLocal->recycle, sRecycleSem);
	return wake ? B_INVOKE_SCHEDULER : B_HANDLED_INTERRUPT;
}


//	#pragma mark - messages


static status_t
send_message(int32 id, const void* data, size_t size)
{
	if (size > VCHIQ_MAX_MESSAGE)
		return B_BAD_VALUE;

	MutexLocker locker(sTxLock);

	bigtime_t deadline = system_time() + kSlotTimeout;
	vchiq_header* header;
	while ((header = vchiq_tx_reserve(&sTx, size)) == NULL) {
		// All of our slots are with the firmware: wait until it hands one
		// back.
		signal_remote_event(&sRemote->trigger);
		if (wait_remote_event(&sLocal->recycle, sRecycleSem,
				deadline - system_time()) != B_OK) {
			ERROR("no free slot: the firmware does not read\n");
			return B_TIMED_OUT;
		}
	}

	header->id = id;
	header->size = size;
	if (size > 0)
		memcpy(header->data, data, size);

	VCHIQ_BARRIER();
	sLocal->tx_pos = sTx.position;
	locker.Unlock();

	signal_remote_event(&sRemote->trigger);
	return B_OK;
}


/*!	Writes the CPU cache's lines of the range back and drops them. */
static void
clean_invalidate_dcache(const void* address, size_t size)
{
	uint64 ctr;
	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	size_t line = 4 << ((ctr >> 16) & 0xf);
	addr_t end = (addr_t)address + size;
	for (addr_t p = (addr_t)address & ~(line - 1); p < end; p += line)
		asm volatile("dc civac, %0" : : "r"(p) : "memory");
	asm volatile("dsb sy" : : : "memory");
}


/*!	The firmware is through with the oldest transfer of \a service in this
	direction: \a actual bytes, or it gave up (-1). Returns false if there is
	none. Called by the receiving thread with the service lock held; \a notify
	is false if the owner is closing the service.
*/
static bool
finish_bulk(vchiq_service* service, bool receive, int32 actual, bool notify)
{
	MutexLocker locker(sBulkLock);
	bulk_queue& queue = service->bulks[receive];
	if (queue.count == 0)
		return false;

	vchiq_bulk_buffer* buffer = queue.buffers[0];
	queue.count--;
	memmove(&queue.buffers[0], &queue.buffers[1],
		queue.count * sizeof(queue.buffers[0]));

	bool done = actual >= 0 && (size_t)actual <= buffer->transferSize;
	if (done && receive) {
		// Again, after the one before the transfer: the CPU may have loaded
		// old contents in between.
		clean_invalidate_dcache(buffer->data, buffer->transferSize);
		vchiq_finish_receive(buffer->list, buffer->data, actual, sFragments);
	}
	uint8* data = buffer->data;
	buffer->busy = false;
	locker.Unlock();

	if (notify) {
		service->hook(service->cookie,
			done ? VCHIQ_EVENT_BULK_DONE : VCHIQ_EVENT_BULK_ABORTED, data,
			done ? actual : 0);
	}
	return true;
}


/*!	The firmware closed \a service: it does not use our memory any more. */
static void
set_closed(vchiq_service* service, bool notify)
{
	// with the lock, so that no transfer is queued after the last one ended
	MutexLocker locker(sBulkLock);
	service->state = SERVICE_CLOSED;
	locker.Unlock();

	while (finish_bulk(service, false, -1, notify)
		|| finish_bulk(service, true, -1, notify)) {
	}
}


/*!	A message for one of our services. */
static void
handle_service_message(const vchiq_header* header)
{
	int32 id = header->id;
	uint32 type = VCHIQ_MSG_TYPE(id);
	uint32 localPort = VCHIQ_MSG_DESTINATION(id);
	uint32 remotePort = VCHIQ_MSG_SOURCE(id);
	bool answerClose = false;

	MutexLocker locker(sServiceLock);
	vchiq_service* service = localPort < kMaxServices
		? sServices[localPort] : NULL;
	if (service == NULL) {
		ERROR("message type %" B_PRIu32 " for port %" B_PRIu32
			", which is not open\n", type, localPort);
		return;
	}

	switch (type) {
		case VCHIQ_MSG_OPENACK:
			if (service->state != SERVICE_OPENING)
				break;
			if (header->size >= sizeof(int16))
				service->peerVersion = *(const int16*)header->data;
			service->remotePort = remotePort;
			service->state = SERVICE_OPEN;
			release_sem(service->replySem);
			break;

		case VCHIQ_MSG_CLOSE:
			if (service->state == SERVICE_OPENING
				|| service->state == SERVICE_CLOSING) {
				// the firmware refused our OPEN, or answered our CLOSE
				set_closed(service, false);
				release_sem(service->replySem);
			} else if (service->state == SERVICE_OPEN
				&& service->remotePort == remotePort) {
				// the firmware's doing: answer, and tell the owner
				set_closed(service, true);
				answerClose = true;
				service->hook(service->cookie, VCHIQ_EVENT_CLOSED, NULL, 0);
			}
			break;

		case VCHIQ_MSG_DATA:
			if (service->state == SERVICE_OPEN
				&& service->remotePort == remotePort) {
				service->hook(service->cookie, VCHIQ_EVENT_MESSAGE,
					header->data, header->size);
			}
			break;

		case VCHIQ_MSG_BULK_RX_DONE:
		case VCHIQ_MSG_BULK_TX_DONE:
			if (service->remotePort != remotePort
				|| header->size < sizeof(int32)
				|| !finish_bulk(service, type == VCHIQ_MSG_BULK_RX_DONE,
					*(const int32*)header->data,
					service->state == SERVICE_OPEN)) {
				ERROR("unexpected end of a bulk transfer for port %" B_PRIu32
					"\n", localPort);
			}
			break;

		default:
			ERROR("unexpected message type %" B_PRIu32 " for port %" B_PRIu32
				"\n", type, localPort);
			break;
	}
	locker.Unlock();

	if (answerClose) {
		send_message(VCHIQ_MAKE_MSG(VCHIQ_MSG_CLOSE, localPort, remotePort),
			NULL, 0);
	}
}


static void
handle_message(const vchiq_header* header)
{
	int32 id = header->id;
	uint32 type = VCHIQ_MSG_TYPE(id);

	TRACE("received type %" B_PRIu32 " %" B_PRIu32 "->%" B_PRIu32 ", %"
		B_PRIu32 " bytes\n", type, VCHIQ_MSG_SOURCE(id),
		VCHIQ_MSG_DESTINATION(id), header->size);

	switch (type) {
		case VCHIQ_MSG_PADDING:
		case VCHIQ_MSG_REMOTE_RELEASE:
		case VCHIQ_MSG_REMOTE_USE_ACTIVE:
			break;

		case VCHIQ_MSG_CONNECT:
			release_sem(sConnectSem);
			break;

		case VCHIQ_MSG_REMOTE_USE:
			// the firmware asks whether we are awake
			send_message(VCHIQ_MAKE_MSG(VCHIQ_MSG_REMOTE_USE_ACTIVE, 0, 0),
				NULL, 0);
			break;

		case VCHIQ_MSG_OPEN:
			// the firmware wants a service of ours: there are none
			send_message(VCHIQ_MAKE_MSG(VCHIQ_MSG_CLOSE, 0,
				VCHIQ_MSG_SOURCE(id)), NULL, 0);
			break;

		case VCHIQ_MSG_OPENACK:
		case VCHIQ_MSG_CLOSE:
		case VCHIQ_MSG_DATA:
		case VCHIQ_MSG_BULK_RX_DONE:
		case VCHIQ_MSG_BULK_TX_DONE:
			handle_service_message(header);
			break;

		default:
			ERROR("unexpected message type %" B_PRIu32 "\n", type);
			break;
	}
}


static int32
receive_thread(void* data)
{
	while (true) {
		wait_remote_event(&sLocal->trigger, sTriggerSem, B_INFINITE_TIMEOUT);

		bool broken;
		vchiq_header* header;
		while ((header = vchiq_rx_next(&sRx, &broken)) != NULL) {
			uint32 size = header->size;
			handle_message(header);

			int32 slot = vchiq_rx_advance(&sRx, size);
			if (slot >= 0) {
				vchiq_rx_recycle(&sRx, slot);
				signal_remote_event(&sRemote->recycle);
			}
		}

		if (broken) {
			ERROR("the firmware's message at %#" B_PRIx32 " cannot be read;"
				" receiving stops\n", sRx.position);
			return B_BAD_DATA;
		}
	}
	return B_OK;
}


//	#pragma mark - start


static acpi_status
parse_resource(ACPI_RESOURCE* resource, void* context)
{
	bool* found = (bool*)context;
	switch (resource->Type) {
		case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
			if (!found[0]
				&& resource->Data.FixedMemory32.AddressLength
					>= kBellRangeSize) {
				sDoorbellAddress = resource->Data.FixedMemory32.Address;
				found[0] = true;
			}
			break;
		case ACPI_RESOURCE_TYPE_EXTENDED_IRQ:
			if (!found[1] && resource->Data.ExtendedIrq.InterruptCount > 0) {
				sInterrupt = resource->Data.ExtendedIrq.Interrupts[0];
				found[1] = true;
			}
			break;
	}
	return AE_OK;
}


/*!	The doorbell's registers and interrupt, from the ACPI device "BCM2835"
	of the Raspberry Pi UEFI firmware (the mailbox module checks that the
	tables are from that firmware). Touches no hardware.
*/
static status_t
find_doorbell()
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return B_DEVICE_NOT_FOUND;

	bool found[2] = { false, false };
	char path[256];
	acpi_handle handle;
	if (acpi->get_device("BCM2835", 0, path, sizeof(path)) == B_OK
		&& acpi->get_handle(NULL, path, &handle) == B_OK) {
		acpi->walk_resources(handle, (char*)"_CRS", parse_resource, found);
	}
	put_module(B_ACPI_MODULE_NAME);

	if (!found[0] || !found[1])
		return B_DEVICE_NOT_FOUND;
	return B_OK;
}


/*!	Gives the firmware the slots and connects. If that fails before the
	firmware knew about the memory, everything is freed again; after that
	(sMemoryGiven) the memory stays, as the firmware may still write to it.
*/
static status_t
start_channel()
{
	void* address;
	sDoorbellArea = map_physical_memory("vchiq doorbell",
		sDoorbellAddress & ~(phys_addr_t)(B_PAGE_SIZE - 1), B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&address);
	if (sDoorbellArea < 0)
		return sDoorbellArea;
	sDoorbell = (volatile uint32*)((addr_t)address
		+ (sDoorbellAddress & (B_PAGE_SIZE - 1)));

	// the slots, then the fragments, where the VideoCore reaches them
	size_t slotsSize = VCHIQ_TOTAL_SLOTS * VCHIQ_SLOT_SIZE;
	size_t size = slotsSize
		+ ROUNDUP(VCHIQ_FRAGMENT_COUNT * VCHIQ_FRAGMENT_SIZE, B_PAGE_SIZE);
	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address_specification = B_ANY_KERNEL_ADDRESS;
	physical_address_restrictions physicalRestrictions = {};
	physicalRestrictions.high_address = kVideoCoreLimit;
	sSlotArea = create_area_etc(B_SYSTEM_TEAM, "vchiq slots", size,
		B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0,
		&virtualRestrictions, &physicalRestrictions, (void**)&sSlots);
	physical_entry entry = {};
	status_t status = sSlotArea < 0 ? sSlotArea
		: get_memory_map(sSlots, size, &entry, 1);
	if (status == B_OK) {
		// The firmware reads and writes the memory behind the cache's back.
		// Before the mapping changes: the zeros go to memory through the
		// cached mapping that wrote them, so that no dirty line is left to
		// be written back over later data.
		memset(sSlots, 0, size);
		clean_invalidate_dcache(sSlots, size);
		status = vm_set_area_memory_type(sSlotArea, entry.address,
			B_WRITE_COMBINING_MEMORY);
	}
	if (status == B_OK) {
		// And after it: the CPU may have loaded (clean) lines again for as
		// long as the memory was still mapped cached.
		clean_invalidate_dcache(sSlots, size);
	}

	sTriggerSem = create_sem(0, "vchiq trigger");
	sRecycleSem = create_sem(0, "vchiq recycle");
	sConnectSem = create_sem(0, "vchiq connect");
	if (status == B_OK && (sTriggerSem < 0 || sRecycleSem < 0
			|| sConnectSem < 0)) {
		status = B_NO_MORE_SEMS;
	}

	uint32 busAddress = (uint32)entry.address | kVideoCoreBusAlias;
	if (status == B_OK) {
		vchiq_init_slot_zero(sSlots, busAddress + slotsSize, VCHIQ_FRAGMENT_COUNT);
		sFragments = sSlots + slotsSize;
		vchiq_slot_zero* zero = (vchiq_slot_zero*)sSlots;
		sLocal = &zero->slave;
		sRemote = &zero->master;
		sTx.state = sLocal;
		sTx.slots = sSlots;
		sRx.state = sRemote;
		sRx.slots = sSlots;
		sRx.first = zero->master.slot_first;
		sRx.last = zero->master.slot_last;

		status = install_io_interrupt_handler(sInterrupt, doorbell_interrupt,
			NULL, 0);
	}
	thread_id thread = -1;
	if (status == B_OK) {
		// Last, as it cannot be undone: a signal makes a kernel thread that
		// never ran start, not end.
		thread = spawn_kernel_thread(receive_thread, "vchiq receive",
			B_REAL_TIME_DISPLAY_PRIORITY, NULL);
		if (thread < 0) {
			status = thread;
			remove_io_interrupt_handler(sInterrupt, doorbell_interrupt, NULL);
		}
	}
	if (status != B_OK) {
		delete_sem(sTriggerSem);
		delete_sem(sRecycleSem);
		delete_sem(sConnectSem);
		delete_area(sSlotArea);
		delete_area(sDoorbellArea);
		return status;
	}
	resume_thread(thread);

	sLocal->initialised = 1;
	VCHIQ_BARRIER();

	// From here on the firmware knows the memory: it is never freed.
	sMemoryGiven = true;
	uint32 message[7] = { 7 * 4, 0, kTagVchiqInit, 4, 0, busAddress, 0 };
	status = sMailbox->call_property(message, sizeof(message));
	if (status != B_OK || message[5] != 0) {
		ERROR("the firmware refused the slots at %#" B_PRIx32 ": %s, answer %#"
			B_PRIx32 "\n", busAddress, strerror(status), message[5]);
		return status != B_OK ? status : B_ERROR;
	}

	status = send_message(VCHIQ_MAKE_MSG(VCHIQ_MSG_CONNECT, 0, 0), NULL, 0);
	if (status == B_OK) {
		status = acquire_sem_etc(sConnectSem, 1, B_RELATIVE_TIMEOUT,
			kReplyTimeout);
	}
	if (status != B_OK) {
		ERROR("no connection to the firmware: %s\n", strerror(status));
		return status;
	}

	dprintf("bcm2711_vchiq: connected, firmware state %s, slots at %#"
		B_PRIxPHYSADDR ", doorbell %#" B_PRIxPHYSADDR ", interrupt %" B_PRIu32
		"\n", sRemote->initialised != 0 ? "ready" : "not ready",
		entry.address, sDoorbellAddress, sInterrupt);
	return B_OK;
}


/*!	Starts the channel on first use. A start that failed is only tried again
	if the firmware was not told about the memory yet (too little of it below
	1 GB, for example).
*/
static status_t
start()
{
	MutexLocker _(sStartLock);
	if (sStartStatus != B_OK && !sMemoryGiven) {
		sStartStatus = start_channel();
		if (sStartStatus != B_OK)
			ERROR("not started: %s\n", strerror(sStartStatus));
	}
	return sStartStatus;
}


//	#pragma mark - module API


static status_t
vchiq_open_service(uint32 fourcc, int16 version, int16 minVersion,
	vchiq_service_hook hook, void* cookie, vchiq_service** _service)
{
	if (hook == NULL || _service == NULL)
		return B_BAD_VALUE;

	status_t status = start();
	if (status != B_OK)
		return status;

	vchiq_service* service = (vchiq_service*)calloc(1, sizeof(vchiq_service));
	if (service == NULL)
		return B_NO_MEMORY;
	service->fourcc = fourcc;
	service->state = SERVICE_OPENING;
	service->hook = hook;
	service->cookie = cookie;
	service->replySem = create_sem(0, "vchiq service reply");
	if (service->replySem < 0) {
		free(service);
		return B_NO_MORE_SEMS;
	}

	MutexLocker locker(sServiceLock);
	status = B_NO_MORE_PORTS;
	for (uint32 i = 0; i < kMaxServices; i++) {
		// not the port closed last: late messages for it may follow
		uint32 port = (sNextPort + i) % kMaxServices;
		if (sServices[port] == NULL) {
			service->localPort = port;
			sServices[port] = service;
			sNextPort = port + 1;
			status = B_OK;
			break;
		}
	}
	locker.Unlock();

	if (status == B_OK) {
		open_payload payload = { fourcc, 0, version, minVersion };
		status = send_message(VCHIQ_MAKE_MSG(VCHIQ_MSG_OPEN,
			service->localPort, 0), &payload, sizeof(payload));
		if (status == B_OK) {
			status = acquire_sem_etc(service->replySem, 1, B_RELATIVE_TIMEOUT,
				kReplyTimeout);
		}
		if (status == B_OK && service->state != SERVICE_OPEN) {
			// the firmware has no such service, or not in these versions
			status = B_ENTRY_NOT_FOUND;
		}

		if (status != B_OK) {
			locker.Lock();
			sServices[service->localPort] = NULL;
			locker.Unlock();
		}
	}
	if (status != B_OK) {
		delete_sem(service->replySem);
		free(service);
		return status;
	}

	*_service = service;
	return B_OK;
}


static void
vchiq_close_service(vchiq_service* service)
{
	MutexLocker locker(sServiceLock);
	bool open = service->state == SERVICE_OPEN;
	if (open)
		service->state = SERVICE_CLOSING;
	locker.Unlock();

	if (open && (send_message(VCHIQ_MAKE_MSG(VCHIQ_MSG_CLOSE,
				service->localPort, service->remotePort), NULL, 0) != B_OK
			|| acquire_sem_etc(service->replySem, 1, B_RELATIVE_TIMEOUT,
				kReplyTimeout) != B_OK)) {
		// The firmware may still have bulk transfers of this service and
		// answer later: nobody else gets the port, and the hook is not called
		// in this state.
		ERROR("the firmware did not answer the close of port %" B_PRIu32
			", which stays taken\n", service->localPort);
		return;
	}

	locker.Lock();
	sServices[service->localPort] = NULL;
	locker.Unlock();

	delete_sem(service->replySem);
	free(service);
}


static int16
vchiq_peer_version(vchiq_service* service)
{
	return service->peerVersion;
}


static status_t
vchiq_queue_message(vchiq_service* service, const void* data, size_t size)
{
	if (service->state != SERVICE_OPEN)
		return B_DEV_NOT_READY;

	return send_message(VCHIQ_MAKE_MSG(VCHIQ_MSG_DATA, service->localPort,
		service->remotePort), data, size);
}


/*!	Kernel memory below \a limit (0: anywhere) that stays where it is. */
static area_id
create_locked_area(const char* name, size_t size, phys_addr_t limit,
	void** _address)
{
	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address_specification = B_ANY_KERNEL_ADDRESS;
	physical_address_restrictions physicalRestrictions = {};
	physicalRestrictions.high_address = limit;
	return create_area_etc(B_SYSTEM_TEAM, name, size,
		limit != 0 ? B_CONTIGUOUS : B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0, &virtualRestrictions,
		&physicalRestrictions, _address);
}


static void
free_bulk_buffer(vchiq_bulk_buffer* buffer)
{
	if (buffer->fragment < VCHIQ_FRAGMENT_COUNT) {
		MutexLocker _(sBulkLock);
		sUsedFragments &= ~((uint64)1 << buffer->fragment);
	}
	if (buffer->area >= 0)
		delete_area(buffer->area);
	if (buffer->listArea >= 0)
		delete_area(buffer->listArea);
	free(buffer->pages);
	free(buffer);
}


static status_t
vchiq_create_bulk_buffer(size_t size, vchiq_bulk_buffer** _buffer,
	void** _address)
{
	if (size == 0 || size > VCHIQ_MAX_BULK)
		return B_BAD_VALUE;
	size = ROUNDUP(size, B_PAGE_SIZE);
	size_t pageCount = size / B_PAGE_SIZE;

	vchiq_bulk_buffer* buffer
		= (vchiq_bulk_buffer*)calloc(1, sizeof(vchiq_bulk_buffer));
	if (buffer == NULL)
		return B_NO_MEMORY;
	buffer->size = size;
	buffer->fragment = VCHIQ_FRAGMENT_COUNT;
	buffer->listArea = -1;
	buffer->area = create_locked_area("vchiq bulk", size, 0,
		(void**)&buffer->data);
	status_t status = buffer->area < 0 ? buffer->area : B_OK;
	if (status == B_OK) {
		// the firmware gets the list's address in 32 bits
		buffer->listArea = create_locked_area("vchiq page list", B_PAGE_SIZE,
			kVideoCoreLimit, (void**)&buffer->list);
		status = buffer->listArea < 0 ? buffer->listArea : B_OK;
	}

	physical_entry entry;
	if (status == B_OK)
		status = get_memory_map(buffer->list, B_PAGE_SIZE, &entry, 1);
	if (status == B_OK) {
		buffer->listAddress = (uint32)entry.address | kVideoCoreBusAlias;
		buffer->pages = (uint64*)malloc(pageCount * sizeof(uint64));
		if (buffer->pages == NULL)
			status = B_NO_MEMORY;
	}
	for (size_t i = 0; i < pageCount && status == B_OK; i++) {
		status = get_memory_map(buffer->data + i * B_PAGE_SIZE, B_PAGE_SIZE,
			&entry, 1);
		buffer->pages[i] = entry.address;
	}

	if (status == B_OK) {
		MutexLocker _(sBulkLock);
		uint32 fragment = 0;
		while (fragment < VCHIQ_FRAGMENT_COUNT
			&& (sUsedFragments & ((uint64)1 << fragment)) != 0) {
			fragment++;
		}
		if (fragment < VCHIQ_FRAGMENT_COUNT) {
			sUsedFragments |= (uint64)1 << fragment;
			buffer->fragment = fragment;
		} else
			status = B_BUSY;
	}
	if (status != B_OK) {
		free_bulk_buffer(buffer);
		return status;
	}

	memset(buffer->data, 0, size);
	*_buffer = buffer;
	*_address = buffer->data;
	return B_OK;
}


static void
vchiq_delete_bulk_buffer(vchiq_bulk_buffer* buffer)
{
	MutexLocker locker(sBulkLock);
	bool busy = buffer->busy;
	locker.Unlock();

	if (busy) {
		ERROR("%" B_PRIuSIZE " bytes stay allocated: the firmware did not end"
			" a bulk transfer\n", buffer->size);
		return;
	}
	free_bulk_buffer(buffer);
}


static status_t
vchiq_queue_bulk(vchiq_service* service, vchiq_bulk_buffer* buffer,
	size_t size, bool receive)
{
	if (size == 0 || size > buffer->size)
		return B_BAD_VALUE;

	MutexLocker _(sBulkLock);
	if (service->state != SERVICE_OPEN)
		return B_DEV_NOT_READY;
	if (buffer->busy)
		return B_BUSY;
	bulk_queue& queue = service->bulks[receive];
	if (queue.count == VCHIQ_MAX_BULKS)
		return B_WOULD_BLOCK;

	uint32 runs = vchiq_build_pagelist(buffer->list, buffer->pages, size,
		receive, buffer->fragment);
	if (runs == 0)
		return B_BAD_ADDRESS;

	// The firmware has to find what the CPU wrote; and when it writes, no
	// line of the cache may be written back over that later.
	clean_invalidate_dcache(buffer->list,
		sizeof(vchiq_pagelist) + runs * sizeof(uint32));
	clean_invalidate_dcache(buffer->data, size);

	// before the message: its answer may be faster than we are
	buffer->transferSize = size;
	buffer->busy = true;
	queue.buffers[queue.count++] = buffer;

	uint32 payload[2] = { buffer->listAddress, (uint32)size };
	status_t status = send_message(VCHIQ_MAKE_MSG(
			receive ? VCHIQ_MSG_BULK_RX : VCHIQ_MSG_BULK_TX,
			service->localPort, service->remotePort), payload,
		sizeof(payload));
	if (status != B_OK) {
		// nothing was sent
		queue.count--;
		buffer->busy = false;
	}
	return status;
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			// No hardware access here: only find the doorbell.
			return find_doorbell();

		case B_MODULE_UNINIT:
			// B_KEEP_LOADED: only reached when the module was never used
			return B_OK;
	}
	return B_ERROR;
}


module_dependency module_dependencies[] = {
	{ BCM2711_MAILBOX_MODULE_NAME, (module_info**)&sMailbox },
	{}
};


static bcm2711_vchiq_module_info sModule = {
	{
		BCM2711_VCHIQ_MODULE_NAME,
		B_KEEP_LOADED,
		std_ops
	},
	start,
	vchiq_open_service,
	vchiq_close_service,
	vchiq_peer_version,
	vchiq_queue_message,
	vchiq_create_bulk_buffer,
	vchiq_delete_bulk_buffer,
	vchiq_queue_bulk
};


module_info* modules[] = {
	(module_info*)&sModule,
	NULL
};
