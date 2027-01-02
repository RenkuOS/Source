/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_low_4g_test: the kernel places no area of a 64-bit team below
	4 GB unless asked for that exact address, so that programs can map 16- and
	32-bit code and data there (Wine's WoW64, Neo98).

	- a new team: the runtime_loader, its heap, the images, the stacks and
	  every other area it starts with
	- areas made with every address specification but B_EXACT_ADDRESS,
	  randomized or not, through create_area(), the raw syscalls, mmap(),
	  clone_area() and address range reservations, also with a base below
	  4 GB
	- images loaded as add-ons
	- areas, mappings and reservations at exact addresses below 4 GB
	- areas made in a forked child, behind an exact area below 4 GB
*/


#include <OS.h>
#include <image.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <syscalls.h>


#define LOW_4G			0x100000000ull
#define AREA_SIZE		(16 * B_PAGE_SIZE)
#define ROUNDS			300
#define CHILDREN		50
#define ADD_ON_ROUNDS	100
#define LOW_BASE		0x10000000


static int sFailures;

#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			printf("  FAIL line %d: ", __LINE__); \
			printf(__VA_ARGS__); \
			printf("\n"); \
			sFailures++; \
		} \
	} while (0)


static bool
is_low(const void* address)
{
	return (addr_t)address < LOW_4G;
}


/*!	Prints and counts the areas of the team below 4 GB that are not in
	\a allowed (\a allowedCount of them).
*/
static int
count_low_areas(const area_id* allowed, int allowedCount)
{
	area_info info;
	ssize_t cookie = 0;
	int count = 0;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (!is_low(info.address))
			continue;
		bool isAllowed = false;
		for (int i = 0; i < allowedCount; i++) {
			if (allowed[i] == info.area)
				isAllowed = true;
		}
		if (isAllowed)
			continue;
		if (count < 5) {
			printf("  area %" B_PRId32 " \"%s\" at %p, %#lx bytes\n",
				info.area, info.name, info.address, info.size);
		}
		count++;
	}
	return count;
}


//	#pragma mark - tests


static void
test_children(const char* path)
{
	printf("new teams: no area below 4 GB, %d teams\n", CHILDREN);

	int lowTeams = 0;
	for (int i = 0; i < CHILDREN; i++) {
		const char* args[] = { path, "--child", NULL };
		thread_id child = load_image(2, args, (const char**)environ);
		CHECK(child >= 0, "load_image(): %s", strerror(child));
		if (child < 0)
			return;
		resume_thread(child);
		status_t result = -1;
		wait_for_thread(child, &result);
		if (result != 0)
			lowTeams++;
	}
	CHECK(lowTeams == 0, "%d of %d teams started with areas below 4 GB",
		lowTeams, CHILDREN);
}


struct area_kind {
	const char*	what;
	int			low;
};


static void
test_areas(void)
{
	printf("areas without an exact address, %d of each kind\n", ROUNDS);

	enum {
		CREATE_ANY,
		CREATE_BASE,
		RAW_ANY,
		RAW_RANDOMIZED_ANY,
		RAW_BASE,
		RAW_RANDOMIZED_BASE,
		CLONE_ANY,
		CLONE_BASE,
		MMAP_ANY,
		MMAP_HINT,
		RESERVE_ANY,
		RESERVE_RANDOMIZED_ANY,
		RESERVE_BASE,
		KIND_COUNT
	};
	struct area_kind kinds[KIND_COUNT] = {
		{ "create_area(B_ANY_ADDRESS)", 0 },
		{ "create_area(B_BASE_ADDRESS) at a base below 4 GB", 0 },
		{ "_kern_create_area(B_ANY_ADDRESS)", 0 },
		{ "_kern_create_area(B_RANDOMIZED_ANY_ADDRESS)", 0 },
		{ "_kern_create_area(B_BASE_ADDRESS) at a base below 4 GB", 0 },
		{ "_kern_create_area(B_RANDOMIZED_BASE_ADDRESS) at a base below 4 GB",
			0 },
		{ "clone_area(B_ANY_ADDRESS)", 0 },
		{ "clone_area(B_BASE_ADDRESS) at a base below 4 GB", 0 },
		{ "mmap() without an address", 0 },
		{ "mmap() with an address below 4 GB, not MAP_FIXED", 0 },
		{ "_kern_reserve_address_range(B_ANY_ADDRESS)", 0 },
		{ "_kern_reserve_address_range(B_RANDOMIZED_ANY_ADDRESS)", 0 },
		{ "_kern_reserve_address_range(B_BASE_ADDRESS) at a base below 4 GB",
			0 },
	};

	void* sourceAddress;
	area_id source = create_area("low 4g source", &sourceAddress,
		B_ANY_ADDRESS, AREA_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	CHECK(source >= 0, "creating the area to clone: %s", strerror(source));
	if (source < 0)
		return;

	static area_id areas[ROUNDS * KIND_COUNT];
	static void* mappings[ROUNDS * 2];
	int areaCount = 0, mappingCount = 0;
	for (int round = 0; round < ROUNDS; round++) {
		for (int kind = 0; kind < KIND_COUNT; kind++) {
			void* address = (void*)LOW_BASE;
			area_id area = -1;
			addr_t reserved = LOW_BASE;
			status_t status = B_OK;
			const uint32 protection = B_READ_AREA | B_WRITE_AREA;
			switch (kind) {
				case CREATE_ANY:
					area = create_area("low 4g", &address, B_ANY_ADDRESS,
						AREA_SIZE, B_NO_LOCK, protection);
					break;
				case CREATE_BASE:
					area = create_area("low 4g", &address, B_BASE_ADDRESS,
						AREA_SIZE, B_NO_LOCK, protection);
					break;
				case RAW_ANY:
				case RAW_RANDOMIZED_ANY:
				case RAW_BASE:
				case RAW_RANDOMIZED_BASE:
				{
					static const uint32 kSpecs[] = { B_ANY_ADDRESS,
						B_RANDOMIZED_ANY_ADDRESS, B_BASE_ADDRESS,
						B_RANDOMIZED_BASE_ADDRESS };
					area = _kern_create_area("low 4g", &address,
						kSpecs[kind - RAW_ANY], AREA_SIZE, B_NO_LOCK,
						protection);
					break;
				}
				case CLONE_ANY:
					area = clone_area("low 4g", &address, B_ANY_ADDRESS,
						protection, source);
					break;
				case CLONE_BASE:
					area = clone_area("low 4g", &address, B_BASE_ADDRESS,
						protection, source);
					break;
				case MMAP_ANY:
				case MMAP_HINT:
					address = mmap(kind == MMAP_ANY ? NULL : (void*)LOW_BASE,
						AREA_SIZE, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
					if (address == MAP_FAILED)
						status = B_NO_MEMORY;
					else
						mappings[mappingCount++] = address;
					break;
				case RESERVE_ANY:
				case RESERVE_RANDOMIZED_ANY:
				case RESERVE_BASE:
				{
					static const uint32 kSpecs[] = { B_ANY_ADDRESS,
						B_RANDOMIZED_ANY_ADDRESS, B_BASE_ADDRESS };
					status = _kern_reserve_address_range(&reserved,
						kSpecs[kind - RESERVE_ANY], AREA_SIZE);
					address = (void*)reserved;
					if (status == B_OK)
						_kern_unreserve_address_range(reserved, AREA_SIZE);
					break;
				}
			}
			if (area >= 0)
				areas[areaCount++] = area;
			else if (kind < MMAP_ANY)
				status = area;

			if (status != B_OK) {
				CHECK(false, "%s: %s", kinds[kind].what, strerror(status));
				continue;
			}
			if (is_low(address)) {
				if (kinds[kind].low == 0)
					printf("  %s gave %p\n", kinds[kind].what, address);
				kinds[kind].low++;
			}
		}
	}

	for (int kind = 0; kind < KIND_COUNT; kind++) {
		CHECK(kinds[kind].low == 0, "%s: %d of %d below 4 GB",
			kinds[kind].what, kinds[kind].low, ROUNDS);
	}

	// Whatever else the team has now, the heap included.
	CHECK(count_low_areas(NULL, 0) == 0, "the team has areas below 4 GB");

	for (int i = 0; i < areaCount; i++)
		delete_area(areas[i]);
	for (int i = 0; i < mappingCount; i++)
		munmap(mappings[i], AREA_SIZE);
	delete_area(source);
}


static void
test_images(void)
{
	static const char* const kAddOns[] = {
		"/boot/system/lib/libbnetapi.so",
		"/boot/system/lib/libmedia.so",
		"/boot/system/lib/libtextencoding.so",
	};
	const char* path = NULL;
	for (size_t i = 0; i < sizeof(kAddOns) / sizeof(kAddOns[0]); i++) {
		image_id image = load_add_on(kAddOns[i]);
		if (image >= 0) {
			unload_add_on(image);
			path = kAddOns[i];
			break;
		}
	}
	CHECK(path != NULL, "no add-on to load");
	if (path == NULL)
		return;

	printf("images: %s and the libraries it needs, loaded %d times\n", path,
		ADD_ON_ROUNDS);

	int lowImages = 0;
	for (int round = 0; round < ADD_ON_ROUNDS; round++) {
		image_id addOn = load_add_on(path);
		CHECK(addOn >= 0, "load_add_on(): %s", strerror(addOn));
		if (addOn < 0)
			return;

		image_info info;
		int32 cookie = 0;
		while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
			// The commpage image has no data.
			if ((info.text != NULL && is_low(info.text))
				|| (info.data != NULL && is_low(info.data))) {
				if (lowImages == 0) {
					printf("  %s: text %p, data %p\n", info.name, info.text,
						info.data);
				}
				lowImages++;
			}
		}
		unload_add_on(addOn);
	}
	CHECK(lowImages == 0, "%d images were below 4 GB", lowImages);
}


/*!	Exact addresses below 4 GB stay allowed: an area, a reservation and a
	fixed mapping at the first free ones from 1 GB up.
*/
static void
test_exact(void)
{
	printf("exact addresses below 4 GB\n");

	area_id area = -1;
	void* address = NULL;
	for (addr_t base = 0x40000000; base < LOW_4G; base += 0x10000000) {
		address = (void*)base;
		area = create_area("low 4g exact", &address, B_EXACT_ADDRESS,
			AREA_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (area >= 0)
			break;
	}
	CHECK(area >= 0, "no area at an exact address below 4 GB: %s",
		strerror(area));
	if (area < 0)
		return;
	*(volatile uint32*)address = 0x4c4f5734;

	addr_t reserved = (addr_t)address + 0x1000000;
	status_t status = _kern_reserve_address_range(&reserved, B_EXACT_ADDRESS,
		AREA_SIZE);
	CHECK(status == B_OK && reserved == (addr_t)address + 0x1000000,
		"reserving at %p: %s", (void*)reserved, strerror(status));
	void* inReserved = (void*)reserved;
	area_id reservedArea = create_area("low 4g in reserved", &inReserved,
		B_EXACT_ADDRESS, AREA_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	CHECK(reservedArea >= 0 && inReserved == (void*)reserved,
		"an area in the reserved range: %s", strerror(reservedArea));

	void* fixedAddress = (uint8*)address + 0x2000000;
	void* mapping = mmap(fixedAddress, AREA_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(mapping == fixedAddress, "mmap(MAP_FIXED) at %p gave %p",
		fixedAddress, mapping);

	area_id allowed[] = { area, reservedArea,
		mapping != MAP_FAILED ? area_for(mapping) : -1 };
	CHECK(count_low_areas(allowed, 3) == 0, "other areas below 4 GB");

	if (mapping != MAP_FAILED)
		munmap(mapping, AREA_SIZE);
	if (reservedArea >= 0)
		delete_area(reservedArea);
	delete_area(area);
}


/*!	The search for room starts behind the last area below 4 GB, which can be
	one at an exact address. In a forked child the next-insert hint is not set
	yet, so that area is where the search starts. A guard page leaves room for
	one area at 4 GB, so that the randomized search has (almost) nothing but
	the space below 4 GB to choose from if it goes there.
*/
static void
test_any_after_exact(void)
{
	static const uint32 kSpecs[] = { B_ANY_ADDRESS, B_RANDOMIZED_ANY_ADDRESS };
	static const char* const kNames[] = { "B_ANY_ADDRESS",
		"B_RANDOMIZED_ANY_ADDRESS" };

	printf("forked child: B_ANY_ADDRESS areas not behind an exact one below "
		"4 GB\n");
	void* exact = (void*)0x40000000;
	area_id exactArea = create_area("low 4g exact", &exact, B_EXACT_ADDRESS,
		AREA_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	void* guard = (void*)(LOW_4G + AREA_SIZE);
	area_id guardArea = area_for((void*)LOW_4G) < 0
		? create_area("low 4g guard", &guard, B_EXACT_ADDRESS, B_PAGE_SIZE,
			B_NO_LOCK, B_READ_AREA) : -1;
	CHECK(exactArea >= 0, "area at %p: %s", exact, strerror(exactArea));
	if (guardArea < 0)
		printf("  no guard page at %p\n", guard);

	for (size_t i = 0;
			exactArea >= 0 && i < sizeof(kSpecs) / sizeof(kSpecs[0]); i++) {
		pid_t child = fork();
		if (child == 0) {
			void* address = NULL;
			area_id area = _kern_create_area("low 4g", &address, kSpecs[i],
				AREA_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
			if (area < 0)
				_exit(2);
			if (is_low(address)) {
				printf("  %s in the child: %p\n", kNames[i], address);
				_exit(1);
			}
			_exit(0);
		}
		int status = -1;
		CHECK(child > 0 && waitpid(child, &status, 0) == child
				&& WIFEXITED(status) && WEXITSTATUS(status) == 0,
			"%s in a forked child: status %#x", kNames[i], status);
	}

	if (guardArea >= 0)
		delete_area(guardArea);
	if (exactArea >= 0)
		delete_area(exactArea);
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc > 1 && strcmp(argv[1], "--child") == 0) {
		// What the team started with; the exit status counts what is low.
		int count = count_low_areas(NULL, 0);
		return count > 100 ? 100 : count;
	}

	test_children(argv[0]);
	test_areas();
	test_images();
	test_exact();
	test_any_after_exact();

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
