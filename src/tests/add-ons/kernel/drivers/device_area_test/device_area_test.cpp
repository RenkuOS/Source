/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * device_area_test: a driver for tests that need an area that maps physical
 * memory which is not contiguous, as vm_map_physical_memory_vecs() makes it
 * for a driver that maps scattered buffer pages into a team. See
 * device_area_test.h.
 *
 * To use it, copy the driver to
 * /boot/system/non-packaged/add-ons/kernel/drivers/bin and link to it from
 * ../dev/misc.
 */


#include <stdlib.h>
#include <string.h>

#include <Drivers.h>
#include <KernelExport.h>

#include <kernel.h>
#include <team.h>
#include <util/iovec_support.h>
#include <vm/vm.h>

#include "device_area_test.h"


// the ranges of the run the area is made of: the higher one first, so that
// the area is neither contiguous nor ascending
static const uint32 kRangeCount = 2;
static const uint32 kRangePages = 2;
static const uint32 kRangeStart[kRangeCount] = { 4, 0 };

struct test_cookie {
	area_id		runArea;
	uint32*		run;
	area_id		userArea;
	team_id		team;
	uint32		runPage[DEVICE_AREA_TEST_AREA_PAGES];
};

int32 api_version = B_CUR_DRIVER_API_VERSION;


static uint32*
run_page(test_cookie* cookie, uint32 page)
{
	return (uint32*)((addr_t)cookie->run + page * B_PAGE_SIZE);
}


static bool
is_area_page(test_cookie* cookie, uint32 page)
{
	for (uint32 i = 0; i < DEVICE_AREA_TEST_AREA_PAGES; i++) {
		if (cookie->runPage[i] == page)
			return true;
	}

	return false;
}


static status_t
copy_out(void* buffer, size_t length, const void* data, size_t size)
{
	if (buffer == NULL || length < size)
		return B_BAD_VALUE;

	if (IS_USER_ADDRESS(buffer))
		return user_memcpy(buffer, data, size);

	memcpy(buffer, data, size);
	return B_OK;
}


static status_t
test_open(const char* name, uint32 flags, void** _cookie)
{
	test_cookie* cookie = (test_cookie*)malloc(sizeof(test_cookie));
	if (cookie == NULL)
		return B_NO_MEMORY;

	cookie->userArea = -1;
	cookie->team = -1;

	void* address;
	cookie->runArea = create_area("device_area_test run", &address,
		B_ANY_KERNEL_ADDRESS, DEVICE_AREA_TEST_RUN_PAGES * B_PAGE_SIZE,
		B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (cookie->runArea < 0) {
		status_t status = cookie->runArea;
		free(cookie);
		return status;
	}

	cookie->run = (uint32*)address;
	memset(address, 0, DEVICE_AREA_TEST_RUN_PAGES * B_PAGE_SIZE);
	for (uint32 page = 0; page < DEVICE_AREA_TEST_RUN_PAGES; page++)
		*run_page(cookie, page) = DEVICE_AREA_TEST_TAG(page);

	uint32 index = 0;
	for (uint32 i = 0; i < kRangeCount; i++) {
		for (uint32 page = 0; page < kRangePages; page++)
			cookie->runPage[index++] = kRangeStart[i] + page;
	}

	*_cookie = cookie;
	return B_OK;
}


static status_t
test_close(void* cookie)
{
	return B_OK;
}


static status_t
test_free(void* _cookie)
{
	test_cookie* cookie = (test_cookie*)_cookie;

	// The area must be gone before the pages are. An area a test made from
	// it (a clone, a copy in a child that still runs) is the test's to
	// delete before it closes the device.
	if (cookie->userArea >= 0)
		vm_delete_area(cookie->team, cookie->userArea, true);

	delete_area(cookie->runArea);
	free(cookie);
	return B_OK;
}


static status_t
test_map(test_cookie* cookie, void* buffer, size_t length)
{
	if (cookie->userArea >= 0)
		return B_BUSY;

	physical_entry entry;
	status_t status = get_memory_map(cookie->run,
		DEVICE_AREA_TEST_RUN_PAGES * B_PAGE_SIZE, &entry, 1);
	if (status != B_OK)
		return status;
	if (entry.size != DEVICE_AREA_TEST_RUN_PAGES * B_PAGE_SIZE)
		return B_ERROR;

	generic_io_vec vecs[kRangeCount];
	for (uint32 i = 0; i < kRangeCount; i++) {
		vecs[i].base = entry.address + kRangeStart[i] * B_PAGE_SIZE;
		vecs[i].length = kRangePages * B_PAGE_SIZE;
	}

	device_area_test_map map;
	memset(&map, 0, sizeof(map));
	memcpy(map.run_page, cookie->runPage, sizeof(map.run_page));

	addr_t size = 0;
	team_id team = team_get_current_team_id();
	map.address = NULL;
	map.area = vm_map_physical_memory_vecs(team, "device_area_test area",
		&map.address, B_ANY_ADDRESS, &size, B_READ_AREA | B_WRITE_AREA,
		vecs, kRangeCount);
	if (map.area < 0)
		return map.area;

	status = copy_out(buffer, length, &map, sizeof(map));
	if (status != B_OK) {
		vm_delete_area(team, map.area, true);
		return status;
	}

	dprintf("device_area_test: area %" B_PRId32 " of team %" B_PRId32
		" maps %#" B_PRIxPHYSADDR " and %#" B_PRIxPHYSADDR ", %" B_PRIu32
		" pages each\n", map.area, team, (phys_addr_t)vecs[0].base,
		(phys_addr_t)vecs[1].base, kRangePages);

	cookie->userArea = map.area;
	cookie->team = team;
	return B_OK;
}


static status_t
test_check(test_cookie* cookie, void* buffer, size_t length)
{
	device_area_test_check check;

	for (uint32 page = 0; page < DEVICE_AREA_TEST_RUN_PAGES; page++) {
		check.value[page] = *run_page(cookie, page);
		if (!is_area_page(cookie, page))
			*run_page(cookie, page) = DEVICE_AREA_TEST_TAG(page);
	}

	return copy_out(buffer, length, &check, sizeof(check));
}


static status_t
test_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	switch (op) {
		case DEVICE_AREA_TEST_MAP:
			return test_map((test_cookie*)cookie, buffer, length);
		case DEVICE_AREA_TEST_CHECK:
			return test_check((test_cookie*)cookie, buffer, length);
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
test_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
test_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static device_hooks sHooks = {
	test_open,
	test_close,
	test_free,
	test_control,
	test_read,
	test_write
};

static const char* sDevices[] = {
	DEVICE_AREA_TEST_DEVICE,
	NULL
};


status_t
init_hardware(void)
{
	return B_OK;
}


status_t
init_driver(void)
{
	return B_OK;
}


void
uninit_driver(void)
{
}


const char**
publish_devices(void)
{
	return sDevices;
}


device_hooks*
find_device(const char* name)
{
	return &sHooks;
}
