/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Test-only driver for vm_memory_type_test: makes RAM areas with a
	non-default memory type and reports the memory type of areas and the
	cache attributes of page table entries. Not part of any image.
*/


#include <Drivers.h>
#include <KernelExport.h>
#include <string.h>

#include <kernel.h>
#include <team.h>
#include <vm/vm.h>
#include <vm/VMArea.h>

#ifdef __x86_64__
#	include <arch/x86/arch_cpuasm.h>
#	include <arch/x86/arch_kernel.h>
#endif

#include "vm_memory_type_test.h"


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDevices[] = { VM_MEMORY_TYPE_TEST_DEVICE, NULL };


static status_t
get_page_attributes(addr_t address, uint64* _attributes)
{
	// Access the page first: without hardware access flag management, a page
	// not accessed yet reads as a fault.
	uint8 dummy;
	if (IS_KERNEL_ADDRESS(address))
		dummy = *(volatile uint8*)address;
	else if (user_memcpy(&dummy, (void*)address, 1) != B_OK)
		return B_BAD_ADDRESS;
	(void)dummy;

#if defined(__aarch64__)
	// Translate as an EL1 read; PAR_EL1 then holds the MAIR attribute byte of
	// the entry (bits 63-56), or bit 0 set on a translation fault.
	cpu_status state = disable_interrupts();
	asm volatile("at s1e1r, %0" : : "r"(address));
	asm volatile("isb");
	uint64 par;
	asm volatile("mrs %0, par_el1" : "=r"(par));
	restore_interrupts(state);

	if ((par & 1) != 0)
		return B_ENTRY_NOT_FOUND;
	*_attributes = par >> 56;
	return B_OK;
#elif defined(__x86_64__)
	// Walk the current page tables through the physical map.
	const uint64 addressMask = 0x000ffffffffff000ULL;
	uint64 table = x86_read_cr3() & addressMask;
	for (int level = 0; level < 4; level++) {
		int shift = 39 - 9 * level;
		uint64 entry = ((uint64*)(KERNEL_PMAP_BASE + table))
			[(address >> shift) & 511];
		if ((entry & 1) == 0)
			return B_ENTRY_NOT_FOUND;

		bool largePage = level > 0 && level < 3 && (entry & (1 << 7)) != 0;
		if (level == 3 || largePage) {
			// The PAT bit is bit 7 in a 4 KiB entry, bit 12 in a large one.
			uint64 pat = (entry >> (largePage ? 12 : 7)) & 1;
			*_attributes = pat << 2 | ((entry >> 4) & 1) << 1
				| ((entry >> 3) & 1);
			return B_OK;
		}
		table = entry & addressMask;
	}
	return B_ERROR;
#else
	(void)address;
	(void)_attributes;
	return B_NOT_SUPPORTED;
#endif
}


static status_t
create_test_area(vm_memory_type_test_args& args)
{
	void* address;
	area_id area = create_area("vm memory type test", &address,
		B_ANY_KERNEL_ADDRESS, args.pages * B_PAGE_SIZE, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (area < 0)
		return area;

	physical_entry entry;
	status_t status = get_memory_map(address, B_PAGE_SIZE, &entry, 1);
	if (status == B_OK)
		status = vm_set_area_memory_type(area, entry.address, args.type);
	if (status != B_OK) {
		delete_area(area);
		return status;
	}

	args.area = area;
	args.address = address;
	return B_OK;
}


static status_t
get_area_type(vm_memory_type_test_args& args)
{
	// The areas lock keeps the area from being deleted meanwhile.
	status_t status = VMAreas::ReadLock();
	if (status != B_OK)
		return status;

	VMArea* area = VMAreas::LookupLocked(args.area);
	if (area != NULL)
		args.type = area->MemoryType();
	VMAreas::ReadUnlock();

	return area != NULL ? B_OK : B_BAD_VALUE;
}


static status_t
test_open(const char*, uint32, void** _cookie)
{
	*_cookie = NULL;
	return B_OK;
}


static status_t
test_close(void*)
{
	return B_OK;
}


static status_t
test_free(void*)
{
	return B_OK;
}


static status_t
test_read(void*, off_t, void*, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
test_write(void*, off_t, const void*, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
test_control(void*, uint32 op, void* buffer, size_t length)
{
	vm_memory_type_test_args args;
	if (buffer == NULL || length < sizeof(args)
		|| user_memcpy(&args, buffer, sizeof(args)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	status_t status;
	switch (op) {
		case VM_MEMORY_TYPE_TEST_CREATE:
			status = create_test_area(args);
			break;
		case VM_MEMORY_TYPE_TEST_DELETE:
			status = delete_area(args.area);
			break;
		case VM_MEMORY_TYPE_TEST_GET_AREA_TYPE:
			status = get_area_type(args);
			break;
		case VM_MEMORY_TYPE_TEST_GET_PAGE_ATTRIBUTES:
			status = get_page_attributes((addr_t)args.address,
				&args.attributes);
			break;
		case VM_MEMORY_TYPE_TEST_CLONE_INTO_TEAM:
		{
			area_id area = vm_clone_area(team_get_current_team_id(),
				"vm memory type test kernel clone", &args.address,
				B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA
					| B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
				REGION_NO_PRIVATE_MAP, args.area, true);
			status = area >= 0 ? B_OK : area;
			if (area >= 0)
				args.area = area;
			break;
		}
		default:
			return B_DEV_INVALID_IOCTL;
	}

	if (status != B_OK)
		return status;
	return user_memcpy(buffer, &args, sizeof(args));
}


static device_hooks sHooks = {
	test_open,
	test_close,
	test_free,
	test_control,
	test_read,
	test_write
};


status_t
init_hardware()
{
	return B_OK;
}


status_t
init_driver()
{
	return B_OK;
}


void
uninit_driver()
{
}


const char**
publish_devices()
{
	return sDevices;
}


device_hooks*
find_device(const char*)
{
	return &sHooks;
}
