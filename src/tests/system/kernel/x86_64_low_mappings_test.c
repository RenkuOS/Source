/*
 * Copyright 2026, Ian Dumych.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_low_mappings_test: user mappings from 64 KB up on x86_64.

	A program can map at an exact address from 0x10000 (64 KB) up, as on
	Linux with its default mmap_min_addr, but the kernel places no other area
	below 0x100000 (1 MB), and nothing can be mapped below 64 KB. An emulator
	like Neo98 reserves 0x10000 to 4 GB for the code it runs.

	Run without arguments.
*/


#include <OS.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <syscalls.h>


#define LOW			0x10000ul
#define ANY_BASE	0x100000ul
#define TOP			0x100000000ul
#define SHARED_AT	0x400000ul
#define SHARED_SIZE	(64ul << 20)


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


static void
test_create_area(void)
{
	printf("create_area() with B_EXACT_ADDRESS\n");
	void* address = (void*)LOW;
	area_id area = create_area("low", &address, B_EXACT_ADDRESS, B_PAGE_SIZE,
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	CHECK(area >= 0 && address == (void*)LOW, "at %#lx: %s, %p", LOW,
		strerror(area), address);
	if (area >= 0) {
		*(volatile uint32*)LOW = 0xcafe;
		CHECK(*(volatile uint32*)LOW == 0xcafe, "no memory at %#lx", LOW);
		delete_area(area);
	}

	static const addr_t refused[][2] = {
		{ 0, B_PAGE_SIZE }, { B_PAGE_SIZE, B_PAGE_SIZE },
		{ LOW - B_PAGE_SIZE, B_PAGE_SIZE }, { LOW - B_PAGE_SIZE, 2 * B_PAGE_SIZE }
	};
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		address = (void*)refused[i][0];
		area = create_area("below", &address, B_EXACT_ADDRESS, refused[i][1],
			B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		CHECK(area < 0, "area at %#lx, size %#lx accepted", refused[i][0],
			refused[i][1]);
		if (area >= 0)
			delete_area(area);
	}

	printf("other areas start at %#lx\n", ANY_BASE);
	address = (void*)LOW;
	area = create_area("base", &address, B_BASE_ADDRESS, B_PAGE_SIZE,
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	CHECK(area >= 0 && (addr_t)address >= ANY_BASE,
		"B_BASE_ADDRESS %#lx: %p", LOW, address);
	if (area >= 0)
		delete_area(area);
}


static void
test_mmap(void)
{
	printf("mmap() with MAP_FIXED and MAP_FIXED_NOREPLACE\n");
	void* result = mmap((void*)LOW, B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	CHECK(result == (void*)LOW, "MAP_FIXED at %#lx: %p", LOW, result);
	if (result == (void*)LOW) {
		*(volatile uint32*)LOW = 0xbeef;
		CHECK(*(volatile uint32*)LOW == 0xbeef, "no memory at %#lx", LOW);

		// MAP_FIXED_NOREPLACE refuses the range now
		errno = 0;
		result = mmap((void*)LOW, B_PAGE_SIZE, PROT_READ,
			MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		CHECK(result == MAP_FAILED && errno == EEXIST,
			"MAP_FIXED_NOREPLACE over a mapping: %p, %s", result,
			strerror(errno));
		CHECK(*(volatile uint32*)LOW == 0xbeef, "mapping replaced");
		munmap((void*)LOW, B_PAGE_SIZE);
	}

	result = mmap((void*)LOW, B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	CHECK(result == (void*)LOW, "MAP_FIXED_NOREPLACE at %#lx: %p", LOW,
		result);
	if (result == (void*)LOW)
		munmap(result, B_PAGE_SIZE);

	errno = 0;
	result = mmap((void*)(LOW + 1), B_PAGE_SIZE, PROT_READ,
		MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	CHECK(result == MAP_FAILED && errno == EINVAL,
		"MAP_FIXED_NOREPLACE unaligned: %p, %s", result, strerror(errno));

	static const addr_t refused[] = { 0, B_PAGE_SIZE, LOW - B_PAGE_SIZE };
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		result = mmap((void*)refused[i], B_PAGE_SIZE, PROT_READ | PROT_WRITE,
			MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		CHECK(result == MAP_FAILED, "MAP_FIXED at %#lx accepted",
			refused[i]);
		result = mmap((void*)refused[i], B_PAGE_SIZE, PROT_READ | PROT_WRITE,
			MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		CHECK(result == MAP_FAILED, "MAP_FIXED_NOREPLACE at %#lx accepted",
			refused[i]);
	}

	// A hint is no exact address.
	result = mmap((void*)LOW, B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	CHECK(result != MAP_FAILED && (addr_t)result >= ANY_BASE,
		"hint %#lx: %p", LOW, result);
	if (result != MAP_FAILED)
		munmap(result, B_PAGE_SIZE);
}


/*!	The search for room starts behind the last area below 1 MB, which can be
	the one at LOW. In a forked child the next-insert hint is not set yet, so
	that area is where the search starts. A guard page at ANY_BASE + 1 page
	leaves one page free at ANY_BASE, so that the randomized search has
	(almost) nothing but the space below 1 MB to choose from if it goes there.
*/
static void
test_any_after_low_area(void)
{
	static const uint32 kSpecs[] = { B_ANY_ADDRESS, B_RANDOMIZED_ANY_ADDRESS };
	static const char* const kNames[] = { "B_ANY_ADDRESS",
		"B_RANDOMIZED_ANY_ADDRESS" };

	printf("forked child: B_ANY_ADDRESS areas start at %#lx, not behind an "
		"area at %#lx\n", ANY_BASE, LOW);
	void* low = (void*)LOW;
	area_id lowArea = create_area("low", &low, B_EXACT_ADDRESS, B_PAGE_SIZE,
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	void* guard = (void*)(ANY_BASE + B_PAGE_SIZE);
	area_id guardArea = area_for((void*)ANY_BASE) < 0
		? create_area("guard", &guard, B_EXACT_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
			B_READ_AREA) : -1;
	CHECK(lowArea >= 0, "area at %#lx: %s", LOW, strerror(lowArea));
	if (guardArea < 0)
		printf("  no guard page at %#lx\n", ANY_BASE + B_PAGE_SIZE);

	for (size_t i = 0; lowArea >= 0 && i < sizeof(kSpecs) / sizeof(kSpecs[0]);
			i++) {
		pid_t child = fork();
		if (child == 0) {
			void* address = NULL;
			area_id area = _kern_create_area("any", &address, kSpecs[i],
				B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
			if (area < 0)
				_exit(2);
			if ((addr_t)address < ANY_BASE) {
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
	if (lowArea >= 0)
		delete_area(lowArea);
}


static bool
low_range_free(void)
{
	ssize_t cookie = 0;
	area_info info;
	bool free = true;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if ((addr_t)info.address < TOP) {
			printf("  area \"%s\" at %p\n", info.name, info.address);
			free = false;
		}
	}
	return free;
}


static void
test_reservation(void)
{
	printf("reserving %#lx to %#lx (PROT_NONE, MAP_NORESERVE)\n", LOW, TOP);
	bool free = low_range_free();
	errno = 0;
	void* result = mmap((void*)LOW, TOP - LOW, PROT_NONE,
		MAP_FIXED_NOREPLACE | MAP_NORESERVE | MAP_ANONYMOUS | MAP_PRIVATE, -1,
		0);
	if (!free) {
		// Address space layout randomization put something there.
		CHECK(result == MAP_FAILED && errno == EEXIST,
			"reservation over areas: %p, %s", result, strerror(errno));
		printf("  range in use, reservation refused as it should be\n");
		return;
	}
	CHECK(result == (void*)LOW, "reservation: %p, %s", result,
		strerror(errno));
	if (result != (void*)LOW)
		return;

	// Shared memory mapped into it, as Neo98 maps its memfd
	char name[64];
	snprintf(name, sizeof(name), "/low_mappings_test_%d", (int)getpid());
	int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
	CHECK(fd >= 0, "shm_open(): %s", strerror(errno));
	if (fd >= 0) {
		shm_unlink(name);
		CHECK(ftruncate(fd, SHARED_SIZE) == 0, "ftruncate(): %s",
			strerror(errno));
		uint8* low = (uint8*)mmap((void*)SHARED_AT, SHARED_SIZE,
			PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
		uint8* other = (uint8*)mmap(NULL, SHARED_SIZE, PROT_READ | PROT_WRITE,
			MAP_SHARED, fd, 0);
		CHECK(low == (uint8*)SHARED_AT && other != MAP_FAILED,
			"MAP_SHARED: %p, %p", low, other);
		if (low == (uint8*)SHARED_AT && other != MAP_FAILED) {
			low[SHARED_SIZE - 1] = 0x5a;
			other[0] = 0xa5;
			CHECK(other[SHARED_SIZE - 1] == 0x5a && low[0] == 0xa5,
				"the two mappings do not share memory");
		}
		if (other != MAP_FAILED)
			munmap(other, SHARED_SIZE);

		// A free range, but a mapping past the end of the object: that is
		// not EEXIST.
		void* span = mmap(NULL, 2 * SHARED_SIZE, PROT_NONE,
			MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		CHECK(span != MAP_FAILED, "mmap(): %s", strerror(errno));
		if (span != MAP_FAILED) {
			munmap(span, 2 * SHARED_SIZE);
			errno = 0;
			void* past = mmap(span, 2 * SHARED_SIZE, PROT_READ,
				MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
			CHECK(past == MAP_FAILED && errno == EINVAL,
				"MAP_FIXED_NOREPLACE past the end: %p, %s", past,
				strerror(errno));
			if (past != MAP_FAILED)
				munmap(past, 2 * SHARED_SIZE);
		}
		close(fd);
	}

	// The reservation is still there around the shared mapping.
	errno = 0;
	result = mmap((void*)(TOP - B_PAGE_SIZE), B_PAGE_SIZE, PROT_READ,
		MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	CHECK(result == MAP_FAILED && errno == EEXIST,
		"page in the reservation: %p, %s", result, strerror(errno));

	CHECK(munmap((void*)LOW, TOP - LOW) == 0, "munmap(): %s", strerror(errno));
	CHECK(low_range_free(), "something left below %#lx", TOP);
}


static void
report_large_shared_memory(void)
{
	// Not a check: whether a 4 GB shared memory object can be mapped whole.
	char name[64];
	snprintf(name, sizeof(name), "/low_mappings_test_big_%d", (int)getpid());
	int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0)
		return;
	shm_unlink(name);
	int truncated = ftruncate(fd, TOP);
	void* result = truncated == 0 ? mmap(NULL, TOP, PROT_READ | PROT_WRITE,
		MAP_SHARED, fd, 0) : MAP_FAILED;
	printf("info: 4 GB shared memory object: ftruncate %s, mmap %s\n",
		truncated == 0 ? "ok" : strerror(errno),
		result != MAP_FAILED ? "ok" : strerror(errno));
	if (result != MAP_FAILED)
		munmap(result, TOP);
	close(fd);
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	test_create_area();
	test_mmap();
	test_any_after_low_area();
	test_reservation();
	report_large_shared_memory();

	if (sFailures != 0) {
		printf("%d FAILURES\n", sFailures);
		return 1;
	}
	printf("all tests passed\n");
	return 0;
}
