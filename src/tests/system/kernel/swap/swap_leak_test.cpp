/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Tries to leak swap slots in VMAnonymousCache.

	A balloon a quarter larger than RAM makes the system swap. Then several
	threads keep creating anonymous areas, dirtying every page, giving the
	page writer a moment to start writing them out, and then shrinking the
	area (resize_area()) or unmapping parts of it (munmap()) before deleting
	it. If swap slots are left allocated once their reservation is given
	back, the kernel eventually panics with "swap_slot_alloc: swap space
	exhausted!" although the accounting says there is space left. The leak
	does not show in free_swap_pages, which counts reservations: the panic
	is what the test is for.

	Free swap is printed every 10 seconds and at the end, for context.

	Run it on a test machine with swap enabled only.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include <OS.h>


enum {
	MODE_RESIZE		= 0x1,
	MODE_MUNMAP		= 0x2,
	MODE_BOTH		= MODE_RESIZE | MODE_MUNMAP
};

static const size_t kMiB = 1024 * 1024;
static const size_t kMinAreaSize = 2 * kMiB;
static const size_t kMaxAreaSize = 32 * kMiB;
static const bigtime_t kReportInterval = 10000000;
static const bigtime_t kSettleTime = 10000000;

static int sMode = MODE_BOTH;
static bigtime_t sDeadline;
static uint8* sBalloon;
static size_t sBalloonPages;

static int64 sIterations;
static int64 sResizes;
static int64 sUnmaps;
static int64 sAllocationFailures;


static uint32
next_random(uint32& state)
{
	// xorshift32
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}


static void
get_swap(uint64& maxSwap, uint64& freeSwap)
{
	system_info info;
	if (get_system_info(&info) != B_OK) {
		maxSwap = freeSwap = 0;
		return;
	}
	maxSwap = info.max_swap_pages;
	freeSwap = info.free_swap_pages;
}


static void
back_off(uint32& random)
{
	atomic_add64(&sAllocationFailures, 1);
	snooze(10000 + next_random(random) % 90000);
}


static void
fill_pages(uint8* base, size_t size, uint32 tag)
{
	// Distinct, non-zero data in every page, so that every page is dirty
	// and has to go to swap.
	for (size_t offset = 0; offset < size; offset += B_PAGE_SIZE) {
		uint32* page = (uint32*)(base + offset);
		uint32 value = (tag ^ (uint32)(offset / B_PAGE_SIZE)) | 1;
		for (size_t i = 0; i < B_PAGE_SIZE / sizeof(uint32); i += 16)
			page[i] = value + (uint32)i;
	}
}


static void
touch_balloon(uint32& random)
{
	if (sBalloon == NULL || sBalloonPages == 0)
		return;

	// Dirty a few balloon pages again, so they have to be written back and
	// the pressure on RAM stays up.
	for (int i = 0; i < 64; i++) {
		size_t page = next_random(random) % sBalloonPages;
		sBalloon[page * B_PAGE_SIZE + (next_random(random) % B_PAGE_SIZE)]
			= (uint8)(next_random(random) | 1);
	}
}


static void
let_page_writer_run(uint32& random)
{
	// Give the page writer a chance to pick up the dirty pages, so that
	// some of them are busy with I/O when the area shrinks.
	uint32 choice = next_random(random) % 4;
	if (choice == 0)
		return;
	snooze((bigtime_t)(next_random(random) % 50000));
}


static bool
iterate_resize(uint32& random, uint32 tag)
{
	size_t size = kMinAreaSize
		+ (next_random(random) % ((kMaxAreaSize - kMinAreaSize) / B_PAGE_SIZE))
			* B_PAGE_SIZE;

	void* address;
	area_id area = create_area("swap leak test", &address, B_ANY_ADDRESS,
		size, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (area < 0) {
		back_off(random);
		return false;
	}

	fill_pages((uint8*)address, size, tag);
	touch_balloon(random);
	let_page_writer_run(random);

	size_t smallSize = (1 + next_random(random) % 16) * B_PAGE_SIZE;
	if (resize_area(area, smallSize) == B_OK)
		atomic_add64(&sResizes, 1);

	delete_area(area);
	return true;
}


static bool
iterate_munmap(uint32& random, uint32 tag)
{
	size_t size = kMinAreaSize
		+ (next_random(random) % ((kMaxAreaSize - kMinAreaSize) / B_PAGE_SIZE))
			* B_PAGE_SIZE;

	void* address = mmap(NULL, size, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (address == MAP_FAILED) {
		back_off(random);
		return false;
	}

	uint8* base = (uint8*)address;
	fill_pages(base, size, tag);
	touch_balloon(random);
	let_page_writer_run(random);

	// Cut a hole into the middle (splits the area), then cut off the tail
	// of the first part (shrinks it), then unmap everything that is left.
	size_t pages = size / B_PAGE_SIZE;
	size_t holeStart = pages / 4;
	size_t holeEnd = holeStart + pages / 2;
	if (munmap(base + holeStart * B_PAGE_SIZE,
			(holeEnd - holeStart) * B_PAGE_SIZE) == 0) {
		atomic_add64(&sUnmaps, 1);
	}

	size_t keep = 1 + next_random(random) % (holeStart > 1 ? holeStart - 1 : 1);
	if (keep < holeStart && munmap(base + keep * B_PAGE_SIZE,
			(holeStart - keep) * B_PAGE_SIZE) == 0) {
		atomic_add64(&sUnmaps, 1);
	}

	munmap(base, size);
	return true;
}


static status_t
worker(void* data)
{
	uint32 index = (uint32)(addr_t)data;
	uint32 random = 0x9e3779b9u * (index + 1) ^ (uint32)system_time();
	if (random == 0)
		random = 1;

	uint32 iteration = 0;
	while (system_time() < sDeadline) {
		uint32 tag = (index << 24) ^ (iteration++ * 2654435761u);

		bool useResize;
		if (sMode == MODE_BOTH)
			useResize = (next_random(random) & 1) != 0;
		else
			useResize = sMode == MODE_RESIZE;

		bool done = useResize
			? iterate_resize(random, tag) : iterate_munmap(random, tag);
		if (done)
			atomic_add64(&sIterations, 1);
	}

	return B_OK;
}


static area_id
create_balloon()
{
	system_info info;
	if (get_system_info(&info) != B_OK)
		return -1;

	// More than RAM, so that the system has to swap.
	uint64 pages = info.max_pages * 5 / 4;

	while (pages >= 256) {
		void* address;
		area_id area = create_area("swap leak test balloon", &address,
			B_ANY_ADDRESS, pages * B_PAGE_SIZE, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA);
		if (area >= 0) {
			sBalloon = (uint8*)address;
			sBalloonPages = pages;
			printf("balloon: %" B_PRIu64 " MiB, touching it...\n",
				pages * B_PAGE_SIZE / kMiB);
			for (uint64 i = 0; i < pages; i++)
				sBalloon[i * B_PAGE_SIZE] = (uint8)(i | 1);
			return area;
		}
		pages /= 2;
	}

	printf("balloon: could not allocate one, running without\n");
	return -1;
}


static void
usage(const char* name)
{
	fprintf(stderr, "usage: %s [threads [seconds [resize|munmap|both]]]\n"
		"  threads  worker threads (default 8)\n"
		"  seconds  run time (default 600)\n"
		"  mode     how areas are shrunk (default both)\n", name);
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	int threadCount = 8;
	int seconds = 600;
	if (argc > 4) {
		usage(argv[0]);
		return 1;
	}
	if (argc > 1) {
		threadCount = atoi(argv[1]);
		if (threadCount <= 0 || threadCount > 256) {
			usage(argv[0]);
			return 1;
		}
	}
	if (argc > 2) {
		seconds = atoi(argv[2]);
		if (seconds <= 0) {
			usage(argv[0]);
			return 1;
		}
	}
	if (argc > 3) {
		if (strcmp(argv[3], "resize") == 0)
			sMode = MODE_RESIZE;
		else if (strcmp(argv[3], "munmap") == 0)
			sMode = MODE_MUNMAP;
		else if (strcmp(argv[3], "both") == 0)
			sMode = MODE_BOTH;
		else {
			usage(argv[0]);
			return 1;
		}
	}

	uint64 maxSwap;
	uint64 startFreeSwap;
	get_swap(maxSwap, startFreeSwap);
	printf("start: %d threads, %d s, mode %s\n", threadCount, seconds,
		sMode == MODE_RESIZE ? "resize"
			: sMode == MODE_MUNMAP ? "munmap" : "both");
	printf("start: swap %" B_PRIu64 " pages, free %" B_PRIu64 " pages\n",
		maxSwap, startFreeSwap);
	if (maxSwap == 0)
		printf("warning: no swap space, nothing can leak\n");

	area_id balloon = create_balloon();

	uint64 freeSwap;
	get_swap(maxSwap, freeSwap);
	printf("balloon: free swap %" B_PRIu64 " pages\n", freeSwap);

	const bigtime_t start = system_time();
	sDeadline = start + (bigtime_t)seconds * 1000000;

	thread_id* threads = new thread_id[threadCount];
	for (int i = 0; i < threadCount; i++) {
		threads[i] = spawn_thread(worker, "swap leak worker",
			B_NORMAL_PRIORITY, (void*)(addr_t)i);
		if (threads[i] >= 0)
			resume_thread(threads[i]);
	}

	bigtime_t nextReport = start + kReportInterval;
	while (true) {
		bigtime_t now = system_time();
		if (now >= sDeadline)
			break;
		bigtime_t wakeUp = nextReport < sDeadline ? nextReport : sDeadline;
		if (wakeUp > now)
			snooze(wakeUp - now);
		if (system_time() >= nextReport) {
			get_swap(maxSwap, freeSwap);
			printf("%4d s: %" B_PRId64 " iterations (%" B_PRId64 " resizes, %"
				B_PRId64 " unmaps, %" B_PRId64 " failures), swap %" B_PRIu64
				" free %" B_PRIu64 " pages\n",
				(int)((system_time() - start) / 1000000),
				atomic_get64(&sIterations), atomic_get64(&sResizes),
				atomic_get64(&sUnmaps), atomic_get64(&sAllocationFailures),
				maxSwap, freeSwap);
			nextReport += kReportInterval;
		}
	}

	for (int i = 0; i < threadCount; i++) {
		if (threads[i] >= 0) {
			status_t result;
			wait_for_thread(threads[i], &result);
		}
	}
	delete[] threads;

	if (balloon >= 0) {
		delete_area(balloon);
		sBalloon = NULL;
		sBalloonPages = 0;
	}

	printf("end: everything freed, waiting %d s for the page writer\n",
		(int)(kSettleTime / 1000000));
	snooze(kSettleTime);

	uint64 endFreeSwap;
	get_swap(maxSwap, endFreeSwap);
	printf("end: %" B_PRId64 " iterations, swap %" B_PRIu64 " free %" B_PRIu64
		" pages (start %" B_PRIu64 ")\n", atomic_get64(&sIterations), maxSwap,
		endFreeSwap, startFreeSwap);

	// Other teams' pages swapped out during the run stay in swap.
	int64 inUse = (int64)startFreeSwap - (int64)endFreeSwap;
	if (inUse < 0)
		inUse = 0;
	printf("swap in use since the start: %" B_PRId64 " pages (%" B_PRId64
		" MiB)\n", inUse, inUse * B_PAGE_SIZE / (int64)kMiB);
	printf("PASS: no panic\n");

	return 0;
}
