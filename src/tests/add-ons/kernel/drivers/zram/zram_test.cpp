/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that zram swap works: fills more memory than there is RAM with
	compressible pages, each marked with its own number, reads every page
	back, and checks that zram dropped what it kept once the memory is
	freed.

	Needs "zram true" in the virtual_memory settings and no swap file
	("vm false"), so that only zram can make room. Run it on a test machine:
	it drives the system into swapping.

	Every fifth page is random and can't be compressed: zram refuses those,
	and the system must carry on with them in RAM.

	The pages are read back by 64 threads at once, each taking every 64th
	page, so that many swap-ins reach zram at the same time: more than it
	has buffers for. On a small machine the OOM killer may take that for
	thrashing and kill the test; "oom_killer false" in the kernel settings
	turns it off for the run.

	Usage: zram_test [MiB]  (default: the free RAM and half of zram, as far
	as the free memory allows, which counts the zram device as swap; a
	tenth of it, at most 64 MiB, is kept free)
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>

#include <OS.h>

#include <drivers/zram.h>


static const size_t kPageSize = B_PAGE_SIZE;
static const int32 kCheckThreads = 64;


static bool
get_info(zram_info& info)
{
	int fd = open(ZRAM_DEVICE_PATH, O_RDONLY);
	if (fd < 0)
		return false;
	bool ok = ioctl(fd, ZRAM_GET_INFO, &info, sizeof(info)) == 0;
	close(fd);
	return ok;
}


static void
print_info(const char* when)
{
	zram_info info;
	if (!get_info(info)) {
		printf("%s: no zram device (%s)\n", when, strerror(errno));
		return;
	}
	uint64 pages = info.filled_pages + info.compressed_pages;
	printf("%s: %llu pages (%llu MiB) in zram, %llu filled, %llu compressed "
		"into %llu KiB; %llu refused, %llu failed\n", when,
		(unsigned long long)pages, (unsigned long long)(pages * kPageSize >> 20),
		(unsigned long long)info.filled_pages,
		(unsigned long long)info.compressed_pages,
		(unsigned long long)(info.stored_bytes >> 10),
		(unsigned long long)info.refused_writes,
		(unsigned long long)info.failed_writes);
}


// Text-like content that LZ4 compresses about 2:1, made different for
// every page so that nothing is shared; every fifth page is random.
static void
fill_page(uint8* page, uint64 number)
{
	if (number % 5 == 4) {
		uint64 state = number * 0x9e3779b97f4a7c15ULL + 7;
		for (size_t i = 0; i < kPageSize; i += sizeof(state)) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			memcpy(page + i, &state, sizeof(state));
		}
		memcpy(page, &number, sizeof(number));
		return;
	}

	static const char kWords[] = "the quick brown fox jumps over the lazy "
		"dog while zram keeps the pages small; ";
	uint64 state = number * 0x9e3779b97f4a7c15ULL + 1;
	for (size_t i = 0; i < kPageSize; i++) {
		if (i % 64 == 0)
			state = state * 6364136223846793005ULL + 1442695040888963407ULL;
		page[i] = kWords[(i + (state >> 59)) % (sizeof(kWords) - 1)];
	}
	memcpy(page, &number, sizeof(number));
}


struct check_job {
	uint8*	memory;
	uint64	pageCount;
	int32	index;
	int32*	bad;
};


// Checks every kCheckThreads-th page from the job's index on.
static status_t
check_pages(void* data)
{
	check_job& job = *(check_job*)data;
	uint8 expected[B_PAGE_SIZE];
	for (uint64 i = job.index; i < job.pageCount; i += kCheckThreads) {
		fill_page(expected, i);
		if (memcmp(job.memory + i * kPageSize, expected, kPageSize) != 0) {
			if (atomic_add(job.bad, 1) < 5)
				printf("page %llu differs\n", (unsigned long long)i);
		}
	}
	return B_OK;
}


int
main(int argc, char** argv)
{
	zram_info info;
	if (!get_info(info)) {
		printf("FAIL: no zram device at %s\n", ZRAM_DEVICE_PATH);
		return 1;
	}

	system_info system;
	get_system_info(&system);
	// More than fits in RAM, as far as zram can make room. The free memory
	// also counts what other teams have committed but not touched, so on a
	// big machine it is only a little more than the free RAM: keeping a
	// tenth of it free left nothing for zram on a 4 GiB Chromebook. A tenth,
	// but at most 64 MiB, is kept, well above where the OOM killer acts.
	const uint64 freeRam
		= (uint64)(system.max_pages - system.used_pages) * kPageSize;
	const uint64 freeMemory = (uint64)system.free_memory;
	const uint64 keepFree = std::min(freeMemory / 10, (uint64)64 << 20);
	uint64 megabytes = argc > 1 ? strtoull(argv[1], NULL, 10)
		: std::min(freeMemory - keepFree, freeRam + info.size / 2) >> 20;
	const uint64 pageCount = (megabytes << 20) / kPageSize;

	print_info("before");
	zram_info before = {};
	get_info(before);
	printf("filling %llu MiB, RAM is %llu MiB (%llu MiB free), zram %llu MiB\n",
		(unsigned long long)megabytes,
		(unsigned long long)((uint64)system.max_pages * kPageSize >> 20),
		(unsigned long long)((uint64)(system.max_pages - system.used_pages) * kPageSize >> 20),
		(unsigned long long)(info.size >> 20));

	// An area of its own, so that what of it is in RAM can be told exactly.
	uint8* memory = NULL;
	const area_id memoryArea = create_area("zram test", (void**)&memory,
		B_ANY_ADDRESS, pageCount * kPageSize, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA);
	if (memoryArea < 0) {
		printf("FAIL: could not allocate %llu MiB\n",
			(unsigned long long)megabytes);
		return 1;
	}

	const bigtime_t start = system_time();
	for (uint64 i = 0; i < pageCount; i++)
		fill_page(memory + i * kPageSize, i);
	printf("filled in %d s\n", (int)((system_time() - start) / 1000000));
	print_info("filled");
	zram_info filled = {};
	get_info(filled);

	// With zram as the only swap, what of our memory isn't in RAM now is in
	// zram. Reading it back keeps zram's copy, so all of it must leave zram
	// when the memory is freed; other teams' pages may stay.
	area_info area;
	uint64 swappedOut = 0;
	if (get_area_info(memoryArea, &area) == B_OK
		&& area.size > area.ram_size) {
		swappedOut = (area.size - area.ram_size) / kPageSize;
	}
	printf("%llu of our pages are out of RAM\n",
		(unsigned long long)swappedOut);

	// A swap-in that zram fails is a memory fault in that thread, which
	// ends the test.
	int32 badPages = 0;
	check_job jobs[kCheckThreads];
	thread_id threads[kCheckThreads];
	for (int32 i = 0; i < kCheckThreads; i++) {
		jobs[i].memory = memory;
		jobs[i].pageCount = pageCount;
		jobs[i].index = i;
		jobs[i].bad = &badPages;
		threads[i] = spawn_thread(check_pages, "zram test check",
			B_NORMAL_PRIORITY, &jobs[i]);
		if (threads[i] < 0) {
			printf("FAIL: could not start a checking thread\n");
			return 1;
		}
	}
	for (int32 i = 0; i < kCheckThreads; i++)
		resume_thread(threads[i]);
	for (int32 i = 0; i < kCheckThreads; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}
	const uint64 bad = badPages;
	printf("checked in %d s\n", (int)((system_time() - start) / 1000000));
	print_info("checked");

	zram_info used;
	get_info(used);
	delete_area(memoryArea);
	snooze(2000000);
	print_info("freed");

	zram_info after;
	get_info(after);
	const uint64 usedPages = used.filled_pages + used.compressed_pages;
	const uint64 afterPages = after.filled_pages + after.compressed_pages;

	if (bad != 0) {
		printf("FAIL: %llu of %llu pages came back wrong\n",
			(unsigned long long)bad, (unsigned long long)pageCount);
		return 1;
	}
	if (swappedOut == 0) {
		if ((megabytes << 20) <= freeRam) {
			// Memory allows no more than fits in RAM: zram had nothing to do.
			printf("SKIP: could fill only %llu MiB with %llu MiB of RAM free\n",
				(unsigned long long)megabytes,
				(unsigned long long)(freeRam >> 20));
			return 0;
		}
		const uint64 othersPages
			= filled.filled_pages + filled.compressed_pages
				- std::min(filled.filled_pages + filled.compressed_pages,
					before.filled_pages + before.compressed_pages);
		if (othersPages > 0) {
			// The system made room by swapping other teams' pages to zram
			// instead, which they had more of than we filled past the RAM.
			printf("SKIP: zram took %llu MiB of other teams' pages instead of "
				"ours; give a larger size\n",
				(unsigned long long)(othersPages * kPageSize >> 20));
			return 0;
		}
		printf("FAIL: nothing of ours was swapped to zram\n");
		return 1;
	}
	const uint64 dropped = usedPages - std::min(usedPages, afterPages);
	// With another swap device (a swap file), some of our pages may be
	// there instead, so the count can only be reported.
	system_info after_system;
	get_system_info(&after_system);
	const bool otherSwap
		= after_system.max_swap_pages * kPageSize > info.size + kPageSize;
	if (otherSwap) {
		printf("there is other swap: zram dropped %llu pages for our %llu "
			"swapped out somewhere\n", (unsigned long long)dropped,
			(unsigned long long)swappedOut);
	} else if (dropped < swappedOut / 10 * 9) {
		printf("FAIL: zram dropped %llu pages when the memory was freed, but "
			"%llu of ours were swapped out\n", (unsigned long long)dropped,
			(unsigned long long)swappedOut);
		return 1;
	}
	printf("PASS: %llu MiB filled, %llu MiB in zram at once, every page "
		"intact; freeing dropped %llu pages for our %llu swapped out\n",
		(unsigned long long)megabytes,
		(unsigned long long)(usedPages * kPageSize >> 20),
		(unsigned long long)dropped, (unsigned long long)swappedOut);
	return 0;
}
