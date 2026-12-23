// SPDX-License-Identifier: MIT
/*
 * When no free address range is left, the kernel places a new area in a
 * reserved range. The reserved ranges of userland keep their base free
 * (RESERVED_AVOID_BASE). A randomized area that landed on the base anyway
 * left a reserved range of size 0 at the same address, and the area could
 * no longer be found by its address: area_for() failed, and the first
 * access to the area crashed. A 32-bit team with a full address space hit
 * this in malloc(), in an area placed in the runtime_loader's heap
 * reservation.
 *
 * Unreserving an address range also left the first reserved range in it
 * in place, so the address space filled with reservations that were meant
 * to be gone. The test first checks that a reserved range can be reserved
 * again after unreserving it.
 *
 * Then the test removes the team's reservations, reserves all free address
 * space, and makes the lowest reserved range two pages large, so that the
 * kernel has to place randomized one page areas in it. Every area must be
 * found by area_for(), must be writable, and must not use the base of the
 * range.
 *
 * Last, the range is filled completely: as many one page areas as it has
 * pages are created and kept, so that the last one exactly fills what is
 * left of the range and the range is gone. After each new area all areas
 * created so far are checked again: found by address, distinct, inside the
 * range, and holding the pattern written to them.
 *
 *   reserved_area_fallback_test [rounds]
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <syscalls.h>


static const int kMaxRanges = 65536;

static addr_t sRanges[kMaxRanges];
static size_t sSizes[kMaxRanges];
static int sRangeCount;


static void
unreserve_all()
{
	_kern_unreserve_address_range(0, ~(addr_t)0);
}


//!	Reserves all free address space, largest ranges first.
static void
reserve_all()
{
	for (size_t size = (size_t)1 << (sizeof(addr_t) * 8 - 2);
			size >= B_PAGE_SIZE; size /= 2) {
		while (sRangeCount < kMaxRanges) {
			addr_t address = 0;
			if (_kern_reserve_address_range(&address, B_ANY_ADDRESS, size)
					!= B_OK) {
				break;
			}
			sRanges[sRangeCount] = address;
			sSizes[sRangeCount] = size;
			sRangeCount++;
		}
	}
}


static bool
reserve_exactly(addr_t address, size_t size)
{
	addr_t base = address;
	return _kern_reserve_address_range(&base, B_EXACT_ADDRESS, size) == B_OK
		&& base == address;
}


//!	A range must be free again after unreserving it at its own address.
static bool
test_unreserve()
{
	addr_t address = 0;
	if (_kern_reserve_address_range(&address, B_ANY_ADDRESS,
			4 * B_PAGE_SIZE) != B_OK) {
		printf("FAIL: could not reserve 4 pages\n");
		return false;
	}
	_kern_unreserve_address_range(address, 4 * B_PAGE_SIZE);
	bool ok = reserve_exactly(address, 4 * B_PAGE_SIZE);
	printf("%s: the range at %#lx %s reserved again after unreserving it\n",
		ok ? "PASS" : "FAIL", (unsigned long)address,
		ok ? "could be" : "could not be");
	_kern_unreserve_address_range(address, 4 * B_PAGE_SIZE);
	return ok;
}


/*!	Fills a reserved range of \a pages pages at \a rangeBase with one page
	areas and checks all of them after each one. The range must be reserved
	(and nothing else free) when this is called; it is reserved again
	afterwards. Returns the number of failed checks, -1 if the range could
	not be restored. Must not allocate memory.
*/
static int
fill_range(addr_t rangeBase, int pages)
{
	static const int kMaxPages = 8;
	area_id areas[kMaxPages];
	void* addresses[kMaxPages];
	int errors = 0;
	int count = 0;

	for (; count < pages && count < kMaxPages; count++) {
		addresses[count] = NULL;
		areas[count] = create_area("reserved area fill", &addresses[count],
			B_RANDOMIZED_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA);
		if (areas[count] < 0) {
			errors++;
			break;
		}

		addr_t address = (addr_t)addresses[count];
		if (address < rangeBase
			|| address >= rangeBase + pages * B_PAGE_SIZE) {
			errors++;
		}
		if (area_for(addresses[count]) == areas[count])
			memset(addresses[count], 0x40 + count, B_PAGE_SIZE);

		// all areas so far, the new one included
		for (int i = 0; i <= count; i++) {
			if (area_for(addresses[i]) != areas[i]
				|| area_for((char*)addresses[i] + B_PAGE_SIZE - 1)
					!= areas[i]) {
				errors++;
				continue;
			}

			area_info info;
			if (get_area_info(areas[i], &info) != B_OK
				|| info.address != addresses[i]
				|| info.size != B_PAGE_SIZE) {
				errors++;
			}

			const uint8* data = (const uint8*)addresses[i];
			if (data[0] != 0x40 + i || data[B_PAGE_SIZE - 1] != 0x40 + i)
				errors++;

			for (int j = 0; j < i; j++) {
				if (addresses[j] == addresses[i])
					errors++;
			}
		}
	}

	// The range is full now, so nothing of it may be reserved any more: an
	// area at any of its pages must be one of ours.
	if (count == pages) {
		for (int page = 0; page < pages; page++) {
			area_id found = area_for((void*)(rangeBase + page * B_PAGE_SIZE));
			bool ours = false;
			for (int i = 0; i < count; i++)
				ours |= found == areas[i];
			if (!ours)
				errors++;
		}
	}

	for (int i = 0; i < count; i++)
		delete_area(areas[i]);

	_kern_unreserve_address_range(rangeBase, pages * B_PAGE_SIZE);
	if (!reserve_exactly(rangeBase, pages * B_PAGE_SIZE))
		return -1;

	return errors;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 200;

	if (!test_unreserve())
		return 1;

	// Nothing below may allocate memory until the reservations are gone:
	// the allocator would take address space from the test's ranges.
	printf("reserved_area_fallback_test: %d rounds\n", rounds);
	fflush(stdout);

	unreserve_all();
	reserve_all();

	int lowest = -1;
	for (int i = 0; i < sRangeCount; i++) {
		if (lowest < 0 || sRanges[i] < sRanges[lowest])
			lowest = i;
	}

	int notFound = 0, atBase = 0, failed = 0, outside = 0, done = 0;
	bool setup = false;
	addr_t rangeBase = 0;
	if (lowest >= 0) {
		// Split the lowest range into one of two pages and the rest.
		rangeBase = sRanges[lowest];
		const size_t rangeSize = sSizes[lowest];
		_kern_unreserve_address_range(rangeBase, rangeSize);
		setup = reserve_exactly(rangeBase, 2 * B_PAGE_SIZE)
			&& (rangeSize == 2 * B_PAGE_SIZE
				|| reserve_exactly(rangeBase + 2 * B_PAGE_SIZE,
					rangeSize - 2 * B_PAGE_SIZE));
	}

	for (; setup && done < rounds; done++) {
		void* address = NULL;
		area_id area = create_area("reserved area fallback", &address,
			B_RANDOMIZED_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA);
		if (area < 0) {
			failed++;
			break;
		}

		if ((addr_t)address < rangeBase
			|| (addr_t)address >= rangeBase + 2 * B_PAGE_SIZE) {
			outside++;
		} else if ((addr_t)address == rangeBase)
			atBase++;

		if (area_for(address) != area
				|| area_for((char*)address + B_PAGE_SIZE - 1) != area) {
			notFound++;
		} else
			memset(address, 0x5a, B_PAGE_SIZE);

		delete_area(area);

		// Restore the reserved range of two pages.
		_kern_unreserve_address_range(rangeBase, 2 * B_PAGE_SIZE);
		if (!reserve_exactly(rangeBase, 2 * B_PAGE_SIZE)) {
			failed++;
			break;
		}
	}

	// Fill the range of two pages completely (the second area exactly fills
	// what the first one left), then one of four pages.
	int fillRounds = 0, fillErrors = 0, fill4Rounds = 0, fill4Errors = 0;
	bool fillBroken = failed != 0;
	for (; setup && !fillBroken && fillRounds < rounds; fillRounds++) {
		int errors = fill_range(rangeBase, 2);
		if (errors < 0) {
			fillBroken = true;
			break;
		}
		fillErrors += errors;
	}

	if (setup && !fillBroken && sSizes[lowest] >= 4 * B_PAGE_SIZE) {
		// Split the lowest range again, into four pages and the rest.
		const size_t rangeSize = sSizes[lowest];
		_kern_unreserve_address_range(rangeBase, rangeSize);
		fillBroken = !reserve_exactly(rangeBase, 4 * B_PAGE_SIZE)
			|| (rangeSize > 4 * B_PAGE_SIZE
				&& !reserve_exactly(rangeBase + 4 * B_PAGE_SIZE,
					rangeSize - 4 * B_PAGE_SIZE));
		for (; !fillBroken && fill4Rounds < rounds; fill4Rounds++) {
			int errors = fill_range(rangeBase, 4);
			if (errors < 0) {
				fillBroken = true;
				break;
			}
			fill4Errors += errors;
		}
	}

	unreserve_all();

	if (!setup) {
		printf("FAIL: could not reserve the address space (%d ranges)\n",
			sRangeCount);
		return 1;
	}

	printf("%d areas in a reserved range of two pages (%d ranges reserved): "
		"%d not found by address, %d at the base of the range, "
		"%d outside of it, %d failures\n", done, sRangeCount, notFound, atBase,
		outside, failed);
	printf("%d times a range of two pages filled with two areas: %d failed "
		"checks; %d times a range of four pages filled with four areas: "
		"%d failed checks%s\n", fillRounds, fillErrors, fill4Rounds,
		fill4Errors, fillBroken ? "; the range could not be restored" : "");
	bool ok = done == rounds && notFound == 0 && atBase == 0 && outside == 0
		&& failed == 0 && !fillBroken && fillRounds == rounds
		&& fillErrors == 0 && fill4Rounds == rounds && fill4Errors == 0;
	printf("%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
