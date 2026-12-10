/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * mmap_cut_busy_test: stress test for cutting an area while pages behind the
 * cut are busy (being read back from swap or written out to it).
 *
 * A big anonymous area is filled with a pattern and pushed out to swap by a
 * memory hog. Then toucher threads read the upper half of the area, so that
 * every page is faulted back in from swap, while the main thread munmap()s
 * single pages in the lower half, which splits the area each time and moves
 * the pages above the cut to a new cache (VMCache::Adopt()). A page that is
 * busy while it is read back from swap used to be moved as well; the fault
 * then marked it unbusy in the old cache and the kernel panicked with
 * "ASSERT FAILED (VMCache.h): page->Cache() == this" (or, without KDEBUG,
 * left threads waiting on the page forever). A page being written to swap by
 * the page writer could lose its swap slot the same way, so every page of the
 * upper half is checked against the pattern at the end of each round.
 *
 * usage: mmap_cut_busy_test [seconds [area-MB [hog-MB [touchers [pause-us]]]]]
 *   seconds defaults to 300, area-MB to 256, touchers to 4. hog-MB defaults
 *   to the amount of physical memory, which is enough to push most of the
 *   area out. The system needs swap space for area-MB + hog-MB - RAM.
 *   pause-us is the pause between two cuts, 100 by default; with 0, the
 *   cuts come much faster than a page is read back from swap, so a page
 *   being read in is cut away from under its fault several times.
 */

#include <OS.h>

#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>


#define CUT_STEP_PAGES	2
	// every cut lands in the middle of the last piece of the area
#define MAX_TOUCHERS	16


static uint8_t* sArea;
static size_t sAreaPages;
static uint32_t sRound;
static volatile int32 sNextPage;
	// next page of the upper half a toucher takes
static volatile int32 sTouchersDone;
static volatile int64_t sBadPages;


static void
report(const char* format, ...)
{
	char line[512];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);

	fputs(line, stdout);
	fflush(stdout);

	int fd = open("/dev/dprintf", O_WRONLY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}


static uint32_t
pattern(size_t page, size_t word)
{
	return (uint32_t)(page * 2654435761u) ^ (sRound << 24) ^ (uint32_t)word;
}


static int
check_page(size_t page)
{
	const uint32_t* words = (const uint32_t*)(sArea + page * B_PAGE_SIZE);
	for (size_t i = 0; i < B_PAGE_SIZE / sizeof(uint32_t); i += 61) {
		if (words[i] != pattern(page, i))
			return 0;
	}
	return 1;
}


static void*
toucher(void* _unused)
{
	while (true) {
		int32 page = atomic_add((int32*)&sNextPage, 1);
		if ((size_t)page >= sAreaPages)
			break;
		if (!check_page(page)) {
			if (atomic_add64((int64*)&sBadPages, 1) < 5)
				report("mmap_cut_busy_test: round %u: page %d wrong while "
					"faulting in\n", sRound, (int)page);
		}
	}
	atomic_add((int32*)&sTouchersDone, 1);
	return NULL;
}


static size_t
resident_pages(area_id area)
{
	area_info info;
	if (get_area_info(area, &info) != B_OK)
		return 0;
	return info.ram_size / B_PAGE_SIZE;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 300;
	size_t areaSize = (size_t)(argc > 2 ? atoi(argv[2]) : 256) << 20;
	system_info systemInfo;
	get_system_info(&systemInfo);
	size_t hogSize = argc > 3 ? (size_t)atoi(argv[3]) << 20
		: (size_t)systemInfo.max_pages * B_PAGE_SIZE;
	int touchers = argc > 4 ? atoi(argv[4]) : 4;
	if (touchers < 1)
		touchers = 1;
	if (touchers > MAX_TOUCHERS)
		touchers = MAX_TOUCHERS;
	int pause = argc > 5 ? atoi(argv[5]) : 100;

	sAreaPages = areaSize / B_PAGE_SIZE;
	const size_t lowerPages = sAreaPages / 2;

	report("mmap_cut_busy_test: start, %d s, area %zu MB, hog %zu MB, "
		"%d touchers, %d us between cuts\n", seconds, areaSize >> 20,
		hogSize >> 20, touchers, pause);

	bigtime_t end = system_time() + (bigtime_t)seconds * 1000000;
	int64_t cuts = 0, cutErrors = 0, pagesIn = 0;
	int rounds = 0;
	while (system_time() < end && sBadPages == 0) {
		sRound++;

		void* address = NULL;
		area_id area = create_area("mmap_cut_busy_test", &address,
			B_ANY_ADDRESS, areaSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (area < 0) {
			report("mmap_cut_busy_test: create_area: %s\n", strerror(area));
			return 1;
		}
		sArea = (uint8_t*)address;

		for (size_t page = 0; page < sAreaPages; page++) {
			uint32_t* words = (uint32_t*)(sArea + page * B_PAGE_SIZE);
			for (size_t i = 0; i < B_PAGE_SIZE / sizeof(uint32_t); i += 61)
				words[i] = pattern(page, i);
		}

		// Push the area out to swap.
		void* hogAddress = NULL;
		area_id hog = create_area("mmap_cut_busy_test hog", &hogAddress,
			B_ANY_ADDRESS, hogSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (hog < 0) {
			report("mmap_cut_busy_test: hog create_area: %s\n", strerror(hog));
			return 1;
		}
		for (size_t offset = 0; offset < hogSize; offset += B_PAGE_SIZE)
			((volatile uint8_t*)hogAddress)[offset] = 1;
		delete_area(hog);

		size_t resident = resident_pages(area);

		// Fault the upper half back in while cutting the lower half.
		sNextPage = (int32)lowerPages;
		sTouchersDone = 0;
		pthread_t threads[MAX_TOUCHERS];
		for (int i = 0; i < touchers; i++)
			pthread_create(&threads[i], NULL, toucher, NULL);

		// Cut in ascending order, so that each cut splits the piece that
		// holds the upper half and moves all of its pages to a new cache.
		for (size_t cutPage = CUT_STEP_PAGES; cutPage < lowerPages
				&& sTouchersDone < touchers; cutPage += CUT_STEP_PAGES) {
			if (munmap(sArea + cutPage * B_PAGE_SIZE, B_PAGE_SIZE) == 0)
				cuts++;
			else
				cutErrors++;
			if (pause > 0)
				snooze(pause);
		}
		for (int i = 0; i < touchers; i++)
			pthread_join(threads[i], NULL);

		// Every page above the cuts must still hold its data.
		for (size_t page = lowerPages; page < sAreaPages; page++) {
			if (!check_page(page)) {
				if (atomic_add64((int64*)&sBadPages, 1) < 5)
					report("mmap_cut_busy_test: round %u: page %zu wrong "
						"after the cuts\n", sRound, page);
			}
		}

		pagesIn += sAreaPages - lowerPages;
		munmap(sArea, areaSize);
		rounds++;
		report("mmap_cut_busy_test: round %d: %zu of %zu pages were resident "
			"before faulting in, %lld cuts\n", rounds, resident, sAreaPages,
			(long long)cuts);
	}

	if (sBadPages != 0) {
		report("mmap_cut_busy_test: FAILED: %lld pages with wrong data\n",
			(long long)sBadPages);
		return 1;
	}

	report("mmap_cut_busy_test: done after %d rounds without a panic: %lld "
		"cuts (%lld failed), %lld pages checked\n", rounds, (long long)cuts,
		(long long)cutErrors, (long long)pagesIn);
	return 0;
}
