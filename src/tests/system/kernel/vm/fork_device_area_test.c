/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * fork_device_area_test: an area that maps device memory must map the same
 * physical memory in the child after fork().
 *
 * The test maps device memory into its own team through /dev/misc/poke and
 * forks. The child must read what the parent wrote, and what the child
 * writes must reach the device and be seen by the parent. Whether a write
 * reached the device is checked through a second, new mapping of the same
 * physical memory. This is done for the area as poke created it (not shared)
 * and for a clone of it made with clone_area() (B_SHARED_AREA), which is how
 * an accelerant gets at a frame buffer the driver has mapped.
 *
 * Before the fix, vm_copy_area() gave the child an area that mapped nothing:
 * the child read zeros from pages the fault handler allocated, and for the
 * area that was not shared, the parent lost its device mapping too, at its
 * first write after fork().
 *
 * The device memory has to be memory that keeps what is written to it and
 * that nothing else uses. By default that is BAR 2 of a QEMU ivshmem device
 * (-device ivshmem-plain,memdev=...), which is found on the PCI bus through
 * poke.
 *
 * The same is done for an area whose physical memory is not contiguous, as
 * vm_map_physical_memory_vecs() makes it: the copy in the child and a clone
 * must map the same page as the original for every page, not the pages that
 * follow the first one. That area comes from the device_area_test driver
 * (src/tests/add-ons/kernel/drivers/device_area_test), which has to be
 * installed; this part is skipped if it is not. What the memory has is then
 * checked through the driver, which also tells whether a page of its own
 * that is not part of the area was written to.
 *
 * usage: fork_device_area_test [physical-address [rounds [areas]]]
 *   physical-address  page aligned address of four pages of such memory;
 *                     0 or nothing looks for the ivshmem device
 *   rounds            number of fork() rounds per area, 20 by default
 *   areas             "mapped", "cloned" or "multi" tests only that area
 *                     ("multi" needs the driver only, not poke); "all" (the
 *                     default) all of them
 * Exit status: 0 passed, 1 failed, 2 the test could not be run.
 */


#include <OS.h>
#include <PCI.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <poke.h>

#include "device_area_test.h"


#define TEST_PAGES	4

#define IVSHMEM_VENDOR	0x1af4
#define IVSHMEM_DEVICE	0x1110


static int sPoke = -1;
static phys_addr_t sPhysicalAddress;
static int sFailures;

/* set while the area with the scattered pages is tested */
static int sMultiRange = -1;
static device_area_test_map sMultiRangeMap;


static void
fail(const char* format, ...)
{
	va_list args;

	va_start(args, format);
	printf("FAIL: ");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	fflush(stdout);

	sFailures++;
}


static phys_addr_t
find_ivshmem(void)
{
	int index;

	for (index = 0; index < 256; index++) {
		pci_info info;
		pci_info_args args;
		uint64 address;

		args.signature = POKE_SIGNATURE;
		args.index = index;
		args.info = &info;
		args.status = B_ERROR;
		if (ioctl(sPoke, POKE_GET_NTH_PCI_INFO, &args, sizeof(args)) != 0
			|| args.status != B_OK) {
			break;
		}

		if (info.vendor_id != IVSHMEM_VENDOR
			|| info.device_id != IVSHMEM_DEVICE) {
			continue;
		}

		address = info.u.h0.base_registers[2];
		if ((info.u.h0.base_register_flags[2] & PCI_address_type)
				== PCI_address_type_64) {
			address |= (uint64)info.u.h0.base_registers[3] << 32;
		}

		if (info.u.h0.base_register_sizes[2] < TEST_PAGES * B_PAGE_SIZE)
			return 0;
		if ((phys_addr_t)address != address)
			return 0;

		return (phys_addr_t)address;
	}

	return 0;
}


static area_id
map_device(const char* name, volatile uint32** _address)
{
	mem_map_args args;

	memset(&args, 0, sizeof(args));
	args.signature = POKE_SIGNATURE;
	args.name = name;
	args.physical_address = sPhysicalAddress;
	args.size = TEST_PAGES * B_PAGE_SIZE;
	args.flags = B_ANY_ADDRESS;
	args.protection = B_READ_AREA | B_WRITE_AREA;
	args.address = NULL;

	if (ioctl(sPoke, POKE_MAP_MEMORY, &args, sizeof(args)) < 0)
		return errno;

	*_address = (volatile uint32*)args.address;
	return args.area;
}


static void
unmap_device(area_id area)
{
	mem_map_args args;

	memset(&args, 0, sizeof(args));
	args.signature = POKE_SIGNATURE;
	args.area = area;
	ioctl(sPoke, POKE_UNMAP_MEMORY, &args, sizeof(args));
}


static uint32
pattern(uint32 seed, int page)
{
	return seed + (uint32)page * 0x01010101;
}


static void
write_pages(volatile uint32* memory, uint32 seed)
{
	int page;

	for (page = 0; page < TEST_PAGES; page++)
		memory[page * (B_PAGE_SIZE / sizeof(uint32))] = pattern(seed, page);
}


/*!	Returns the number of pages in which \a memory does not have the pattern
	made from \a seed, and reports the first one.
*/
static int
check_pages(const char* who, const char* what, volatile uint32* memory,
	uint32 seed)
{
	int page;
	int wrong = 0;

	for (page = 0; page < TEST_PAGES; page++) {
		uint32 value = memory[page * (B_PAGE_SIZE / sizeof(uint32))];
		if (value == pattern(seed, page))
			continue;

		if (wrong++ != 0)
			continue;

		if (sMultiRange >= 0 && value >= DEVICE_AREA_TEST_TAG_BASE
			&& value < DEVICE_AREA_TEST_TAG(DEVICE_AREA_TEST_RUN_PAGES)) {
			fail("%s: %s: page %d has %#" B_PRIx32 ", expected %#" B_PRIx32
				": it maps page %d of the driver's memory, the area has "
				"page %d there", who, what, page, value, pattern(seed, page),
				(int)(value - DEVICE_AREA_TEST_TAG_BASE),
				(int)sMultiRangeMap.run_page[page]);
		} else {
			fail("%s: %s: page %d has %#" B_PRIx32 ", expected %#" B_PRIx32,
				who, what, page, value, pattern(seed, page));
		}
	}

	return wrong;
}


/*!	Checks through the driver what the pages of the area with the scattered
	pages have, and that the driver's other pages were not written to.
*/
static int
check_multi_range(const char* who, const char* what, uint32 seed)
{
	device_area_test_check check;
	int wrong = 0;
	int page;
	int i;

	if (ioctl(sMultiRange, DEVICE_AREA_TEST_CHECK, &check, sizeof(check))
			< 0) {
		fail("%s: %s: asking the driver failed: %s", who, what,
			strerror(errno));
		return 1;
	}

	for (i = 0; i < TEST_PAGES; i++) {
		uint32 value = check.value[sMultiRangeMap.run_page[i]];
		if (value == pattern(seed, i))
			continue;

		if (wrong++ == 0) {
			fail("%s: %s: page %d has %#" B_PRIx32 ", expected %#" B_PRIx32,
				who, what, i, value, pattern(seed, i));
		}
	}

	for (page = 0; page < DEVICE_AREA_TEST_RUN_PAGES; page++) {
		for (i = 0; i < TEST_PAGES; i++) {
			if (sMultiRangeMap.run_page[i] == (uint32)page)
				break;
		}
		if (i < TEST_PAGES || check.value[page] == DEVICE_AREA_TEST_TAG(page))
			continue;

		wrong++;
		fail("%s: %s: page %d of the driver's memory, which is not part of "
			"the area, was written to: it has %#" B_PRIx32, who, what, page,
			check.value[page]);
	}

	return wrong;
}


/*!	Checks through a new mapping what the device memory has. */
static int
check_device(const char* who, const char* what, uint32 seed)
{
	volatile uint32* witness;
	area_id area;
	int wrong;

	if (sMultiRange >= 0)
		return check_multi_range(who, what, seed);

	area = map_device("fork_device witness", &witness);
	if (area < 0) {
		fail("%s: %s: mapping the device again failed: %s", who, what,
			strerror(area));
		return 1;
	}

	wrong = check_pages(who, what, witness, seed);
	unmap_device(area);
	return wrong;
}


static int
count_areas(void)
{
	area_info info;
	ssize_t cookie = 0;
	int count = 0;

	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
		count++;

	return count;
}


/*!	One fork() with the area at \a memory, which maps the device. */
static void
fork_round(const char* who, volatile uint32* memory, uint32 seed)
{
	char name[64];
	pid_t child;
	int status;

	write_pages(memory, seed);

	fflush(stdout);
	child = fork();
	if (child < 0) {
		fail("%s: fork() failed: %s", who, strerror(errno));
		return;
	}

	if (child == 0) {
		area_info info;

		snprintf(name, sizeof(name), "%s child", who);
		sFailures = 0;

		check_pages(name, "read of what the parent wrote", memory, seed);

		if (get_area_info(area_for((void*)memory), &info) != B_OK)
			fail("%s: the area does not exist", name);
		else if (info.size != TEST_PAGES * B_PAGE_SIZE)
			fail("%s: the area has size %#lx", name, (unsigned long)info.size);

		write_pages(memory, seed + 1);
		check_pages(name, "read back of its own write", memory, seed + 1);
		check_device(name, "device after the child wrote", seed + 1);

		fflush(stdout);
		_exit(sFailures != 0 ? 1 : 0);
	}

	if (waitpid(child, &status, 0) != child) {
		fail("%s: waitpid() failed: %s", who, strerror(errno));
		return;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		sFailures++;
		if (!WIFEXITED(status))
			fail("%s: the child ended with status %#x", who, status);
	}

	snprintf(name, sizeof(name), "%s parent", who);
	check_pages(name, "read of what the child wrote", memory, seed + 1);

	/* The parent's own mapping must still be the device after the fork. */
	write_pages(memory, seed + 2);
	check_pages(name, "read back of its own write", memory, seed + 2);
	check_device(name, "device after the parent wrote", seed + 2);
}


static void
test_area(const char* who, volatile uint32* memory, int rounds)
{
	int areasBefore = count_areas();
	int failuresBefore = sFailures;
	int areasAfter;
	int round;

	for (round = 0; round < rounds; round++) {
		fork_round(who, memory, 0x10000000 * (round % 15 + 1) + 0x1234);
		if (sFailures != failuresBefore) {
			/* one round says it all */
			break;
		}
	}

	areasAfter = count_areas();
	if (areasAfter != areasBefore) {
		fail("%s: the team has %d areas after the test, %d before", who,
			areasAfter, areasBefore);
	}

	printf("%s: %s after %d round%s\n", who,
		sFailures == failuresBefore ? "passed" : "FAILED",
		round < rounds ? round + 1 : rounds, rounds == 1 ? "" : "s");
	fflush(stdout);
}


/*!	The area whose physical memory is not contiguous, and a clone of it.
	Returns 2 if the test could not be run.
*/
static int
test_multi_range(int rounds)
{
	const char* path = "/dev/" DEVICE_AREA_TEST_DEVICE;
	volatile uint32* mapped;
	volatile uint32* clone;
	area_id cloneArea;
	int page;

	sMultiRange = open(path, O_RDWR);
	if (sMultiRange < 0) {
		printf("multi-range area: SKIPPED, cannot open %s: %s\n", path,
			strerror(errno));
		return 2;
	}

	if (ioctl(sMultiRange, DEVICE_AREA_TEST_MAP, &sMultiRangeMap,
			sizeof(sMultiRangeMap)) < 0) {
		printf("multi-range area: SKIPPED, mapping it failed: %s\n",
			strerror(errno));
		close(sMultiRange);
		sMultiRange = -1;
		return 2;
	}

	mapped = (volatile uint32*)sMultiRangeMap.address;

	/* the area must be what the driver says it is */
	for (page = 0; page < TEST_PAGES; page++) {
		uint32 value = mapped[page * (B_PAGE_SIZE / sizeof(uint32))];
		if (value != DEVICE_AREA_TEST_TAG(sMultiRangeMap.run_page[page])) {
			printf("multi-range area: page %d has %#" B_PRIx32 ", not page "
				"%d of the driver's memory\n", page, value,
				(int)sMultiRangeMap.run_page[page]);
			close(sMultiRange);
			sMultiRange = -1;
			return 2;
		}
	}

	/* the area as the driver mapped it into the team */
	test_area("multi-range area", mapped, rounds);

	/* a clone of it, which makes both shared areas */
	cloneArea = clone_area("fork_device multi-range clone", (void**)&clone,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, sMultiRangeMap.area);
	if (cloneArea < 0) {
		fail("multi-range area: clone_area() failed: %s",
			strerror(cloneArea));
	} else {
		int failuresBefore = sFailures;

		write_pages(mapped, 0xc10e0000);
		check_pages("multi-range clone", "read of what was written to the "
			"area", clone, 0xc10e0000);
		write_pages(clone, 0xc10e0001);
		check_pages("multi-range clone", "read through the area of what was "
			"written to the clone", mapped, 0xc10e0001);
		check_device("multi-range clone", "device after a write to the clone",
			0xc10e0001);
		printf("multi-range clone: %s in the team itself\n",
			sFailures == failuresBefore ? "passed" : "FAILED");

		test_area("multi-range clone", clone, rounds);
		test_area("multi-range area, now shared", mapped, rounds);
		delete_area(cloneArea);
	}

	/* closing the device deletes the area */
	close(sMultiRange);
	sMultiRange = -1;
	return 0;
}


int
main(int argc, char** argv)
{
	volatile uint32* mapped;
	volatile uint32* clone;
	area_id mappedArea;
	area_id cloneArea;
	int rounds = 20;
	const char* areas = "all";

	if (argc > 1)
		sPhysicalAddress = (phys_addr_t)strtoull(argv[1], NULL, 0);
	if (argc > 2)
		rounds = atoi(argv[2]);
	if (argc > 3)
		areas = argv[3];

	if (strcmp(areas, "multi") == 0) {
		if (test_multi_range(rounds) != 0)
			return 2;

		printf("fork_device_area_test: %s\n",
			sFailures == 0 ? "PASSED" : "FAILED");
		return sFailures == 0 ? 0 : 1;
	}

	sPoke = open(POKE_DEVICE_FULLNAME, O_RDWR);
	if (sPoke < 0) {
		printf("cannot open %s: %s\n", POKE_DEVICE_FULLNAME, strerror(errno));
		return 2;
	}

	if (sPhysicalAddress == 0)
		sPhysicalAddress = find_ivshmem();
	if (sPhysicalAddress == 0 || sPhysicalAddress % B_PAGE_SIZE != 0) {
		printf("no ivshmem device with a usable BAR 2 found, and no page "
			"aligned physical address given\n");
		return 2;
	}
	printf("using physical memory at %#" B_PRIxPHYSADDR "\n",
		sPhysicalAddress);

	mappedArea = map_device("fork_device mapped", &mapped);
	if (mappedArea < 0) {
		printf("mapping the device failed: %s\n", strerror(mappedArea));
		return 2;
	}

	/* the memory must keep what is written to it, or the test cannot work */
	write_pages(mapped, 0x5eed0000);
	if (check_device("setup", "device after the first write", 0x5eed0000)
			!= 0) {
		printf("the physical memory does not keep what is written to it\n");
		return 2;
	}

	/* the area as the driver mapped it into the team */
	if (strcmp(areas, "cloned") != 0)
		test_area("mapped area", mapped, rounds);

	/* a clone of it, which makes both shared areas */
	if (strcmp(areas, "mapped") != 0) {
		cloneArea = clone_area("fork_device clone", (void**)&clone,
			B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, mappedArea);
		if (cloneArea < 0) {
			fail("clone_area() failed: %s", strerror(cloneArea));
		} else {
			test_area("cloned area", clone, rounds);
			test_area("mapped area, now shared", mapped, rounds);
			delete_area(cloneArea);
		}
	}

	unmap_device(mappedArea);

	if (strcmp(areas, "all") == 0)
		test_multi_range(rounds);

	printf("fork_device_area_test: %s\n", sFailures == 0 ? "PASSED" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
