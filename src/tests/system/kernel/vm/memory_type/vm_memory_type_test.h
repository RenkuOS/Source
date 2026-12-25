/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef VM_MEMORY_TYPE_TEST_H
#define VM_MEMORY_TYPE_TEST_H


#include <Drivers.h>


//!	Test-only driver interface of vm_memory_type_test (see driver.cpp).

#define VM_MEMORY_TYPE_TEST_DEVICE	"misc/vm_memory_type_test"

enum {
	// in: pages, type; out: area, address. A cloneable, physically
	// contiguous kernel RAM area with the given memory type.
	VM_MEMORY_TYPE_TEST_CREATE = B_DEVICE_OP_CODES_END + 1,
	// in: area
	VM_MEMORY_TYPE_TEST_DELETE,
	// in: area (of any team); out: type (VMArea::MemoryType())
	VM_MEMORY_TYPE_TEST_GET_AREA_TYPE,
	// in: address (mapped, in the calling team or the kernel); out:
	// attributes, the architecture's cache attributes of its page table
	// entry: arm64 the MAIR attribute byte, x86_64 PAT << 2 | PCD << 1 |
	// PWT. B_NOT_SUPPORTED on other architectures.
	VM_MEMORY_TYPE_TEST_GET_PAGE_ATTRIBUTES,
	// in: area (a kernel area); out: area, address. Clones it into the
	// calling team the way drivers do (vm_clone_area(), kernel = true).
	VM_MEMORY_TYPE_TEST_CLONE_INTO_TEAM
};


struct vm_memory_type_test_args {
	area_id		area;
	uint32		pages;
	uint32		type;
	void*		address;
	uint64		attributes;
};


#endif	// VM_MEMORY_TYPE_TEST_H
