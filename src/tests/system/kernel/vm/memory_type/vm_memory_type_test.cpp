/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that areas mapping the pages of a write-combining RAM area keep its
	memory type: a userland clone_area(), a driver's clone into a team
	(vm_clone_area(), kernel = true), their copies in a fork()ed child, and
	the part split off when the middle of a clone is unmapped. For each it
	compares the area's memory type and, where the driver can read it, the
	cache attributes of the page table entry with the source's.

	Needs the test driver vm_memory_type_test_driver (driver.cpp) installed; it
	publishes /dev/misc/vm_memory_type_test. Exit status 0: passed, 1: failed,
	2: driver missing.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <KernelExport.h>
#include <OS.h>

#include "vm_memory_type_test.h"


static const uint32 kPages = 8;
static int sDevice = -1;
static int sFailures = 0;
static bool sHavePageAttributes = false;
static uint64 sSourceAttributes = 0;


static status_t
call(uint32 op, vm_memory_type_test_args& args)
{
	if (ioctl(sDevice, op, &args, sizeof(args)) != 0)
		return errno;
	return B_OK;
}


static void
check(const char* what, area_id area, void* address)
{
	vm_memory_type_test_args args = {};
	args.area = area;
	status_t status = call(VM_MEMORY_TYPE_TEST_GET_AREA_TYPE, args);
	if (status != B_OK || args.type != B_WRITE_COMBINING_MEMORY) {
		printf("FAIL %s: area %" B_PRId32 " memory type %#" B_PRIx32
			" (%s), expected write combining %#x\n", what, area, args.type,
			strerror(status), B_WRITE_COMBINING_MEMORY);
		sFailures++;
	} else
		printf("ok   %s: area memory type write combining\n", what);

	if (!sHavePageAttributes)
		return;

	// make sure the page is mapped
	(void)*(volatile uint8*)address;

	args.address = address;
	status = call(VM_MEMORY_TYPE_TEST_GET_PAGE_ATTRIBUTES, args);
	if (status != B_OK || args.attributes != sSourceAttributes) {
		printf("FAIL %s: page attributes %#" B_PRIx64 " (%s), source has %#"
			B_PRIx64 "\n", what, args.attributes, strerror(status),
			sSourceAttributes);
		sFailures++;
	} else {
		printf("ok   %s: page attributes %#" B_PRIx64 " as the source\n", what,
			args.attributes);
	}
}


//!	Checks the child's copy of the area at \a address; returns its failures.
static int
check_in_child(const char* what, void* address)
{
	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		sFailures = 0;
		check(what, area_for(address), address);
		fflush(stdout);
		_exit(sFailures);
	}
	int status;
	if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
		printf("FAIL %s: fork/wait\n", what);
		return 1;
	}
	return WEXITSTATUS(status);
}


int
main()
{
	sDevice = open("/dev/" VM_MEMORY_TYPE_TEST_DEVICE, O_RDWR);
	if (sDevice < 0) {
		printf("vm_memory_type_test: driver not installed (/dev/%s): %s\n",
			VM_MEMORY_TYPE_TEST_DEVICE, strerror(errno));
		return 2;
	}

	vm_memory_type_test_args source = {};
	source.pages = kPages;
	source.type = B_WRITE_COMBINING_MEMORY;
	status_t status = call(VM_MEMORY_TYPE_TEST_CREATE, source);
	if (status != B_OK) {
		printf("FAIL: creating the write-combining area: %s\n",
			strerror(status));
		return 1;
	}
	check("source (kernel area)", source.area, source.address);

	// Page attributes, if the architecture reports them, must differ from
	// those of ordinary memory, or comparing them proves nothing.
	vm_memory_type_test_args args = source;
	if (call(VM_MEMORY_TYPE_TEST_GET_PAGE_ATTRIBUTES, args) == B_OK) {
		sSourceAttributes = args.attributes;
		static volatile uint8 sPlain[B_PAGE_SIZE * 2];
		sPlain[B_PAGE_SIZE] = 1;
		args.address = (void*)&sPlain[B_PAGE_SIZE];
		if (call(VM_MEMORY_TYPE_TEST_GET_PAGE_ATTRIBUTES, args) == B_OK
			&& args.attributes != sSourceAttributes) {
			sHavePageAttributes = true;
			printf("page attributes: write combining %#" B_PRIx64
				", ordinary memory %#" B_PRIx64 "\n", sSourceAttributes,
				args.attributes);
		} else {
			printf("page attributes: not distinguishable here, only the area "
				"types are checked\n");
		}
	} else {
		printf("page attributes: not supported here (%s), only the area types "
			"are checked\n", strerror(errno));
	}

	// 1. userland clone
	void* cloneAddress;
	area_id clone = clone_area("vm memory type test clone", &cloneAddress,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, source.area);
	if (clone < 0) {
		printf("FAIL: clone_area(): %s\n", strerror(clone));
		sFailures++;
	} else
		check("clone_area()", clone, cloneAddress);

	// 2. a driver's clone into the team
	vm_memory_type_test_args kernelClone = source;
	status = call(VM_MEMORY_TYPE_TEST_CLONE_INTO_TEAM, kernelClone);
	if (status != B_OK) {
		printf("FAIL: kernel clone into the team: %s\n", strerror(status));
		sFailures++;
	} else
		check("kernel clone into team", kernelClone.area, kernelClone.address);

	// 3. fork(): both clones are shared areas, so the child shares their pages
	if (clone >= 0)
		sFailures += check_in_child("fork copy of clone_area()", cloneAddress);
	if (status == B_OK) {
		sFailures += check_in_child("fork copy of kernel clone",
			kernelClone.address);
	}

	// 4. unmapping the middle of the clone splits it in two
	if (clone >= 0) {
		uint8* base = (uint8*)cloneAddress;
		if (munmap(base + 2 * B_PAGE_SIZE, 2 * B_PAGE_SIZE) != 0) {
			printf("FAIL: munmap(): %s\n", strerror(errno));
			sFailures++;
		} else {
			check("first part after cut", area_for(base), base);
			void* second = base + 4 * B_PAGE_SIZE;
			check("second part after cut", area_for(second), second);
		}
		delete_area(area_for(base));
		delete_area(area_for(base + 4 * B_PAGE_SIZE));
	}

	if (status == B_OK)
		delete_area(kernelClone.area);
	call(VM_MEMORY_TYPE_TEST_DELETE, source);
	close(sDevice);

	printf("vm_memory_type_test: %d failures: %s\n", sFailures,
		sFailures == 0 ? "PASSED" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
