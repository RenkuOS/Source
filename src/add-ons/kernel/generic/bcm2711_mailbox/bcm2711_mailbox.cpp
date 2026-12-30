/*
 * Copyright 2026, Bryan Irvine
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * The property channel of the VideoCore firmware mailbox of the BCM2711, as
 * one module for all drivers that use it (moved here from the brcmfmac
 * driver's vc_mailbox.cpp).
 *
 * The mailbox registers and the message format are those documented by
 * Raspberry Pi Ltd for the VideoCore firmware ("Mailbox property interface"
 * in the raspberrypi/firmware wiki). Only these documented facts were used.
 */


#include <bcm2711_mailbox.h>

#include <string.h>

#include <ACPI.h>
#include <KernelExport.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include "acpi.h"


//#define TRACE_BCM2711_MAILBOX
#ifdef TRACE_BCM2711_MAILBOX
#	define TRACE(x...) dprintf("bcm2711_mailbox: " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...) dprintf("bcm2711_mailbox: " x)


// Used when the ACPI tables do not describe the mailbox (RPIQ device).
static const phys_addr_t kDefaultMailboxBase = 0xfe00b880;

static const uint32 kMailboxRead = 0x00 / 4;
static const uint32 kMailboxStatus = 0x18 / 4;
static const uint32 kMailboxWrite = 0x20 / 4;
static const uint32 kMailboxFull = 1u << 31;
static const uint32 kMailboxEmpty = 1u << 30;
static const uint32 kPropertyChannel = 8;

// The firmware sees the buffer through its uncached bus alias, and can only
// access the first GB of RAM.
static const uint32 kVideoCoreBusAlias = 0xc0000000;
static const phys_addr_t kVideoCoreLimit = 0x40000000;

static const uint32 kRequestCode = 0;
static const uint32 kResponseSuccess = 0x80000000;
static const uint32 kTagResponse = 1u << 31;

// Most calls are answered in a few µs, some (switching a GPIO of the
// firmware's expander) take 0.4 ms; this only catches a firmware that never
// answers.
static const bigtime_t kTimeout = 1000000;
static const bigtime_t kSpinTime = 200;

// Limit of property(), which builds the message on the stack.
static const uint32 kMaxPropertyWords = 64;


static mutex sLock = MUTEX_INITIALIZER("bcm2711 mailbox");
static area_id sBufferArea = -1;
static uint32* sBuffer;
static uint32 sBufferBusAddress;
static area_id sRegisterArea = -1;
static volatile uint32* sRegisters;


static inline void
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


static acpi_status
find_memory_resource(ACPI_RESOURCE* resource, void* context)
{
	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
		*(phys_addr_t*)context = resource->Data.FixedMemory32.Address;
		return AE_CTRL_TERMINATE;
	}
	return AE_OK;
}


/*!	Checks that the ACPI tables were made by the Raspberry Pi firmware, and
	gets the mailbox address from its RPIQ device.
*/
static status_t
find_mailbox(phys_addr_t* _base)
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return B_DEVICE_NOT_FOUND;

	status_t status = B_DEVICE_NOT_FOUND;
	ACPI_TABLE_HEADER* header;
	if (acpi->get_table(ACPI_SIG_DSDT, 0, (void**)&header) == B_OK
		&& strncmp(header->OemId, "RPIFDN", 6) == 0) {
		status = B_OK;
		*_base = kDefaultMailboxBase;

		char path[256];
		acpi_handle handle;
		phys_addr_t base = 0;
		if (acpi->get_device("BCM2849", 0, path, sizeof(path)) == B_OK
			&& acpi->get_handle(NULL, path, &handle) == B_OK
			&& acpi->walk_resources(handle, (char*)"_CRS",
				find_memory_resource, &base) == B_OK && base != 0) {
			*_base = base;
		}
	}

	put_module(B_ACPI_MODULE_NAME);
	return status;
}


static status_t
call_property(uint32* message, size_t size)
{
	if (size < 12 || size > BCM2711_MAILBOX_MAX_MESSAGE_SIZE || size % 4 != 0
		|| message[0] != size) {
		return B_BAD_VALUE;
	}

	MutexLocker locker(sLock);

	memcpy(sBuffer, message, size);
	sBuffer[1] = kRequestCode;
	clean_invalidate_dcache(sBuffer, size);

	bigtime_t start = system_time();
	bigtime_t timeout = start + kTimeout;

	// Replies to calls that timed out earlier
	while ((sRegisters[kMailboxStatus] & kMailboxEmpty) == 0
		&& system_time() < timeout) {
		(void)sRegisters[kMailboxRead];
	}
	while ((sRegisters[kMailboxStatus] & kMailboxFull) != 0
		&& system_time() < timeout) {
		spin(1);
	}
	if (system_time() >= timeout)
		return B_TIMED_OUT;

	uint32 request = sBufferBusAddress | kPropertyChannel;
	sRegisters[kMailboxWrite] = request;

	while (true) {
		bigtime_t now = system_time();
		if (now >= timeout) {
			ERROR("no answer to a %" B_PRIuSIZE " byte message\n", size);
			return B_TIMED_OUT;
		}
		if ((sRegisters[kMailboxStatus] & kMailboxEmpty) != 0) {
			// Do not spin through the slower calls.
			if (now - start < kSpinTime)
				spin(1);
			else
				snooze(100);
			continue;
		}
		if (sRegisters[kMailboxRead] == request)
			break;
	}

	clean_invalidate_dcache(sBuffer, size);
	memcpy(message, sBuffer, size);
	TRACE("message of %" B_PRIuSIZE " bytes took %" B_PRId64 " µs\n", size,
		system_time() - start);

	return message[1] == kResponseSuccess ? B_OK : B_ERROR;
}


static status_t
property(uint32 tag, uint32* values, uint32 valueWords)
{
	if (valueWords > kMaxPropertyWords)
		return B_BAD_VALUE;

	// size, request code, tag, value size, tag code, values, end tag
	uint32 message[6 + kMaxPropertyWords];
	uint32 words = 6 + valueWords;
	message[0] = words * 4;
	message[1] = kRequestCode;
	message[2] = tag;
	message[3] = valueWords * 4;
	message[4] = 0;
	memcpy(&message[5], values, valueWords * 4);
	message[words - 1] = 0;

	status_t status = call_property(message, words * 4);
	if (status != B_OK)
		return status;
	if ((message[4] & kTagResponse) == 0)
		return B_ERROR;

	memcpy(values, &message[5], valueWords * 4);
	return B_OK;
}


static status_t
init_mailbox()
{
	phys_addr_t base;
	status_t status = find_mailbox(&base);
	if (status != B_OK)
		return status;

	void* registerPage;
	sRegisterArea = map_physical_memory("bcm2711 mailbox registers",
		base & ~(B_PAGE_SIZE - 1), B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &registerPage);
	if (sRegisterArea < 0)
		return sRegisterArea;
	sRegisters = (volatile uint32*)((addr_t)registerPage
		+ (base & (B_PAGE_SIZE - 1)));

	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address_specification = B_ANY_KERNEL_ADDRESS;
	physical_address_restrictions physicalRestrictions = {};
	physicalRestrictions.high_address = kVideoCoreLimit;
	sBufferArea = create_area_etc(B_SYSTEM_TEAM, "bcm2711 mailbox buffer",
		BCM2711_MAILBOX_MAX_MESSAGE_SIZE, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0, &virtualRestrictions,
		&physicalRestrictions, (void**)&sBuffer);
	physical_entry entry;
	if (sBufferArea < 0
		|| get_memory_map(sBuffer, B_PAGE_SIZE, &entry, 1) != B_OK) {
		status = sBufferArea < 0 ? sBufferArea : B_ERROR;
		delete_area(sBufferArea);
		delete_area(sRegisterArea);
		return status;
	}
	sBufferBusAddress = (uint32)entry.address | kVideoCoreBusAlias;

	TRACE("mailbox at %#" B_PRIxPHYSADDR "\n", base);
	return B_OK;
}


static void
uninit_mailbox()
{
	delete_area(sBufferArea);
	delete_area(sRegisterArea);
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init_mailbox();
		case B_MODULE_UNINIT:
			uninit_mailbox();
			return B_OK;
	}
	return B_ERROR;
}


static bcm2711_mailbox_module_info sMailboxModule = {
	{
		BCM2711_MAILBOX_MODULE_NAME,
		0,
		std_ops
	},
	call_property,
	property
};


module_info* modules[] = {
	(module_info*)&sMailboxModule,
	NULL
};
