/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the parts of the bcm2711_v3d driver that are plain computations:
	page table entries, mapping and unmapping runs of pages, the first-fit
	search for GPU address space, the decoding of MMU faults (v3d_mmu.h),
	the board revision (v3d_board.h) and the checks of submit requests
	(v3d_job_checks.h).

	Builds for RenkuOS (jam bcm2711_v3d_test) and on any host:
	  c++ -std=c++17 -g -fsanitize=address,undefined \
	      -idirafter <tree>/headers/os/support -I<tree>/headers/private \
	      -I<tree>/src/add-ons/kernel/drivers/gpu/bcm2711_v3d \
	      bcm2711_v3d_test.cpp -o bcm2711_v3d_test && ./bcm2711_v3d_test
*/


#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __HAIKU__
// what the headers under test use of SupportDefs.h
#	define _SUPPORT_DEFS_H
typedef unsigned char uint8;
typedef unsigned short uint16;
typedef unsigned int uint32;
typedef unsigned long long uint64;
typedef int int32;
typedef long long int64;
typedef int status_t;
enum {
	B_OK = 0,
	B_BAD_VALUE = -1000
};
#else
#	include <SupportDefs.h>
#endif

#include <graphics/v3d/v3d_drm.h>

#include "v3d_board.h"
#include "v3d_registers.h"
#include "v3d_mmu.h"
#include "v3d_job_checks.h"


static int sFailures = 0;
static int sChecks = 0;

#define CHECK(condition) \
	do { \
		sChecks++; \
		if (!(condition)) { \
			sFailures++; \
			fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, \
				#condition); \
		} \
	} while (0)


struct Range {
	Range*	next;
	uint32	page;
	uint32	pageCount;
};


static void
test_page_entries()
{
	// valid and writeable, page number in the low 28 bits
	CHECK(v3d_page_entry(0, 40) == (kPteValid | kPteWriteable));
	CHECK(v3d_page_entry(0x12345000, 40)
		== (0x12345 | kPteValid | kPteWriteable));
	// the top of what 28 bits of page number reach (40 bits)
	CHECK(v3d_page_entry(0xfffffff000ull, 40)
		== (0x0fffffff | kPteValid | kPteWriteable));
	CHECK(v3d_page_entry(0x10000000000ull, 64) == 0);
	// the MMU's own width (35 bits on the Pi 4)
	CHECK(v3d_page_entry(0x7fffff000ull, 35)
		== (0x7fffff | kPteValid | kPteWriteable));
	CHECK(v3d_page_entry(0x800000000ull, 35) == 0);
	// not page aligned
	CHECK(v3d_page_entry(0x1001, 40) == 0);
}


static void
test_map_runs()
{
	uint32* table = (uint32*)calloc(kV3dPageCount, sizeof(uint32));

	// two physically separate runs, one after the other in GPU space
	uint32 next = v3d_map_run(table, 1, 0x40000000, 3 * kV3dPageSize, 35);
	CHECK(next == 4);
	next = v3d_map_run(table, next, 0x20000000, 2 * kV3dPageSize, 35);
	CHECK(next == 6);
	CHECK(table[0] == 0);
	CHECK(table[1] == (0x40000 | kPteValid | kPteWriteable));
	CHECK(table[3] == (0x40002 | kPteValid | kPteWriteable));
	CHECK(table[4] == (0x20000 | kPteValid | kPteWriteable));
	CHECK(table[5] == (0x20001 | kPteValid | kPteWriteable));
	CHECK(table[6] == 0);

	// page 0 stays unmapped
	CHECK(v3d_map_run(table, 0, 0x1000, kV3dPageSize, 35) == 0);
	CHECK(table[0] == 0);

	// up to the last page, and not past it
	CHECK(v3d_map_run(table, kV3dPageCount - 1, 0x1000, kV3dPageSize, 35)
		== kV3dPageCount);
	CHECK(v3d_map_run(table, kV3dPageCount - 1, 0x1000, 2 * kV3dPageSize, 35)
		== 0);
	CHECK(v3d_map_run(table, kV3dPageCount, 0x1000, kV3dPageSize, 35) == 0);

	// a run whose end is beyond the MMU's reach writes nothing
	CHECK(v3d_map_run(table, 100, 0x7fffff000ull, 2 * kV3dPageSize, 35) == 0);
	CHECK(table[100] == 0 && table[101] == 0);

	v3d_unmap_pages(table, 1, 5);
	for (uint32 i = 0; i < 8; i++)
		CHECK(table[i] == 0);

	free(table);
}


static void
test_find_free_pages()
{
	Range* head = NULL;
	Range** link = NULL;

	// an empty space starts at page 1
	CHECK(v3d_find_free_pages(&head, 4, link) == 1);
	CHECK(link == &head);

	// [1, 5) and [9, 10) in use: 4 pages fit at 5, 5 pages only after 10
	Range b = { NULL, 9, 1 };
	Range a = { &b, 1, 4 };
	head = &a;
	CHECK(v3d_find_free_pages(&head, 4, link) == 5);
	CHECK(link == &a.next);
	CHECK(v3d_find_free_pages(&head, 5, link) == 10);
	CHECK(link == &b.next);

	// nothing, or everything, does not fit
	CHECK(v3d_find_free_pages(&head, 0, link) == 0);
	CHECK(v3d_find_free_pages(&head, kV3dPageCount, link) == 0);

	// the space is full up to its last page
	Range full = { NULL, 1, kV3dPageCount - 2 };
	head = &full;
	CHECK(v3d_find_free_pages(&head, 1, link) == kV3dPageCount - 1);
	CHECK(v3d_find_free_pages(&head, 2, link) == 0);
}


static void
test_faults()
{
	// a 32 bit address space reports the address as it is
	CHECK(v3d_fault_address(0x12345678, 32) == 0x12345678ull);
	CHECK(v3d_fault_address(0x12345678, 30) == 0x12345678ull);
	// a wider one reports its upper bits
	CHECK(v3d_fault_address(0x12345678, 36) == 0x123456780ull);

	CHECK(strcmp(v3d_fault_client(0 << 5), "L2T") == 0);
	CHECK(strcmp(v3d_fault_client(4 << 5), "CLE") == 0);
	CHECK(strcmp(v3d_fault_client((5 << 5) | 0x1f), "TFU") == 0);
	CHECK(strcmp(v3d_fault_client(7 << 5), "GMP") == 0);
	CHECK(strcmp(v3d_fault_client(8 << 5), "?") == 0);

	CHECK(mmu_virtual_width(0x00000020) == 32);
	CHECK(mmu_physical_width(0x00000a00) == 40);
}


static void
test_board()
{
	// new-style codes: Pi 4 B, Pi 400, CM4 (BCM2711)
	CHECK(v3d_board_is_bcm2711(0xc03111));
	CHECK(v3d_board_is_bcm2711(0xc03130));
	CHECK(v3d_board_is_bcm2711(0xb03140));
	// Pi 3 B (BCM2837), Pi 5 (BCM2712)
	CHECK(!v3d_board_is_bcm2711(0xa02082));
	CHECK(!v3d_board_is_bcm2711(0xc04170));
	// an old-style code, and a processor field of 3 without the new-style bit
	CHECK(!v3d_board_is_bcm2711(0x0010));
	CHECK(!v3d_board_is_bcm2711(0x003111));
	CHECK(!v3d_board_is_bcm2711(0));
}


static drm_v3d_submit_cl
make_cl()
{
	drm_v3d_submit_cl request;
	memset(&request, 0, sizeof(request));
	request.bcl_start = 0x10000;
	request.bcl_end = 0x10100;
	request.rcl_start = 0x20000;
	request.rcl_end = 0x20100;
	request.qma = 0x30000;
	request.qms = 0x1000;
	request.bo_handle_count = 3;
	return request;
}


static void
test_cl_checks()
{
	drm_v3d_submit_cl request = make_cl();
	CHECK(v3d_check_cl(request) == B_OK);

	// no binner list
	request.bcl_start = request.bcl_end = 0;
	CHECK(v3d_check_cl(request) == B_OK);

	request = make_cl();
	request.flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE | DRM_V3D_SUBMIT_EXTENSION;
	CHECK(v3d_check_cl(request) == B_OK);
	request.flags = 0x4;
	CHECK(v3d_check_cl(request) == B_BAD_VALUE);

	request = make_cl();
	request.bo_handle_count = kV3dMaxJobBuffers;
	CHECK(v3d_check_cl(request) == B_OK);
	request.bo_handle_count = kV3dMaxJobBuffers + 1;
	CHECK(v3d_check_cl(request) == B_BAD_VALUE);

	// lists that run backwards, an empty render list
	request = make_cl();
	request.bcl_end = request.bcl_start - 4;
	CHECK(v3d_check_cl(request) == B_BAD_VALUE);
	request = make_cl();
	request.rcl_end = request.rcl_start;
	CHECK(v3d_check_cl(request) == B_BAD_VALUE);
	request.rcl_end = request.rcl_start - 4;
	CHECK(v3d_check_cl(request) == B_BAD_VALUE);

	request = make_cl();
	request.pad = 1;
	CHECK(v3d_check_cl(request) == B_BAD_VALUE);
}


static void
test_tfu_and_csd_checks()
{
	drm_v3d_submit_tfu tfu;
	memset(&tfu, 0, sizeof(tfu));
	CHECK(v3d_check_tfu(tfu) == B_OK);
	tfu.flags = DRM_V3D_SUBMIT_EXTENSION;
	CHECK(v3d_check_tfu(tfu) == B_OK);
	tfu.flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;
	CHECK(v3d_check_tfu(tfu) == B_BAD_VALUE);

	drm_v3d_submit_csd csd;
	memset(&csd, 0, sizeof(csd));
	CHECK(v3d_check_csd(csd) == B_OK);
	csd.bo_handle_count = kV3dMaxJobBuffers + 1;
	CHECK(v3d_check_csd(csd) == B_BAD_VALUE);
	csd.bo_handle_count = 1;
	csd.flags = 0x80;
	CHECK(v3d_check_csd(csd) == B_BAD_VALUE);
	csd.flags = 0;
	csd.pad = 2;
	CHECK(v3d_check_csd(csd) == B_BAD_VALUE);

	// workgroup counts in the upper 16 bits of the first three words
	csd.pad = 0;
	CHECK(!v3d_csd_has_work(csd));
	csd.cfg[0] = 1 << 16;
	csd.cfg[1] = 2 << 16;
	csd.cfg[2] = 1 << 16;
	CHECK(v3d_csd_has_work(csd));
	csd.cfg[1] = 0xffff;
	CHECK(!v3d_csd_has_work(csd));

	// the binner's overflow memory, 256 KiB at a time, up to 64 MiB
	const size_t chunk = 256 * 1024;
	size_t allocated = 0;
	uint32 chunks = 0;
	while (v3d_overflow_fits(allocated, chunk)) {
		allocated += chunk;
		chunks++;
	}
	CHECK(chunks == 256 && allocated == kV3dMaxOverflowBytes);
	CHECK(!v3d_overflow_fits(0, (size_t)kV3dMaxOverflowBytes + 1));
	CHECK(!v3d_overflow_fits(~(size_t)0, chunk));
}


struct Chunk {
	Chunk*	chain;
};


/*!	The binner's pool across jobs: the newest overflow buffer of a job is
	kept until the next job that gives the binner one ends, or a reset.
*/
static void
test_binner_pool()
{
	Chunk a = {}, b = {}, c = {}, d = {};
	Chunk* pool = NULL;

	// job 1 gave the binner a, then b (newest first): b stays, a goes
	b.chain = &a;
	Chunk* chain = &b;
	Chunk* stale = v3d_next_binner_pool(pool, chain, false);
	CHECK(stale == NULL && pool == &b && b.chain == NULL && chain == &a);

	// job 2 needed no memory: the binner may still have used b
	chain = NULL;
	CHECK(v3d_next_binner_pool(pool, chain, false) == NULL && pool == &b);

	// job 3 gave c, then d: b is freed now (job 3, which may have used it,
	// is over), d stays
	d.chain = &c;
	chain = &d;
	stale = v3d_next_binner_pool(pool, chain, false);
	CHECK(stale == &b && pool == &d && d.chain == NULL && chain == &c);

	// a reset empties the binner's pool, also without a new chain
	chain = NULL;
	stale = v3d_next_binner_pool(pool, chain, true);
	CHECK(stale == &d && pool == NULL && chain == NULL);
	CHECK(v3d_next_binner_pool(pool, chain, true) == NULL && pool == NULL);

	// a failed job's chain is not taken (the executor frees all of it)
	chain = &c;
	CHECK(v3d_next_binner_pool(pool, chain, true) == NULL && pool == NULL
		&& chain == &c);
}


/*!	The memory port's status: idle only without outstanding reads, writes
	or configuration change (spec 2.3, step 0).
*/
static void
test_memory_port()
{
	CHECK(!gmp_status_busy(0));
	// reset, read/write active and violation bits alone are not "busy"
	CHECK(!gmp_status_busy(1u << 31 | 1 << 5 | 1 << 4 | 1 << 0));
	CHECK(gmp_status_busy(1 << 16) && gmp_status_reads(5 << 16) == 5);
	CHECK(gmp_status_busy(1 << 24) && gmp_status_writes(0x7fu << 24) == 0x7f);
	CHECK(gmp_status_busy(kGmpStatusConfigBusy));
	// configuration busy is bit 3; bit 2 (a counter overflow) is not busy
	CHECK(gmp_status_busy(1 << 3) && !gmp_status_busy(1 << 2));
	CHECK(gmp_status_reads(0x7fu << 24) == 0
		&& gmp_status_writes(0x7f << 16) == 0);
	// bit 23, between the two counts, belongs to neither
	CHECK(gmp_status_reads(1 << 23) == 0 && gmp_status_writes(1 << 23) == 0);
}


int
main()
{
	test_page_entries();
	test_map_runs();
	test_find_free_pages();
	test_faults();
	test_board();
	test_cl_checks();
	test_tfu_and_csd_checks();
	test_binner_pool();
	test_memory_port();

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
