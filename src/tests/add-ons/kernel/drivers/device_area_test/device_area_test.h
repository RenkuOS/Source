/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef DEVICE_AREA_TEST_H
#define DEVICE_AREA_TEST_H

/*
 * Interface of the device_area_test driver, which maps physical memory that
 * is not contiguous into the calling team with
 * vm_map_physical_memory_vecs(). It is used by
 * src/tests/system/kernel/vm/fork_device_area_test.c.
 *
 * The driver owns one run of DEVICE_AREA_TEST_RUN_PAGES physically
 * contiguous pages. The area it maps has DEVICE_AREA_TEST_AREA_PAGES pages
 * and is made from two ranges of that run, the higher one first; the other
 * pages of the run are not part of the area. Every page of the run starts
 * with DEVICE_AREA_TEST_TAG(its index in the run) in its first 32 bits, so
 * that a mapping that has the wrong page shows which one it has.
 */

#include <Drivers.h>
#include <OS.h>


#define DEVICE_AREA_TEST_DEVICE			"misc/device_area_test"
#define DEVICE_AREA_TEST_DRIVER_NAME	"device_area_test"

#define DEVICE_AREA_TEST_RUN_PAGES		8
#define DEVICE_AREA_TEST_AREA_PAGES		4

#define DEVICE_AREA_TEST_TAG_BASE		0xf0e1d200U
#define DEVICE_AREA_TEST_TAG(runPage)	(DEVICE_AREA_TEST_TAG_BASE + (runPage))

enum {
	/* maps the area into the calling team, once per open();
	   it is deleted when the device is closed */
	DEVICE_AREA_TEST_MAP = B_DEVICE_OP_CODES_END + 0x4d41,
	/* returns the first 32 bits of every page of the run, read through the
	   driver's own mapping, then puts the tags of the pages that are not
	   part of the area back */
	DEVICE_AREA_TEST_CHECK
};

typedef struct {
	area_id	area;
	void*	address;
	/* for each page of the area, its index in the run */
	uint32	run_page[DEVICE_AREA_TEST_AREA_PAGES];
} device_area_test_map;

typedef struct {
	uint32	value[DEVICE_AREA_TEST_RUN_PAGES];
} device_area_test_check;


#endif	/* DEVICE_AREA_TEST_H */
