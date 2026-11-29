/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


// gpunodetest: tests the render node of radeon_hd (/dev/gpu/radeon_hd/<n>)
// through its debug allocator ioctls: allocation patterns, the statistics,
// bad input, a second descriptor, and that a killed team's allocations are
// freed. With --gfx, it has the kernel start the 3D engine instead, runs
// its ring and fence tests, and checks that the engine's memory is not the
// allocator's and that the engine stays up after the last close. With
// --irq, it checks the engine's interrupts: fences waited for by interrupt,
// their latency, no interrupt storm when idle, and two waiters at once.
// With --vm, it runs the kernel's GPU virtual memory self-test: writes
// through a page table in VMID 1, and a fault that must not stall the GPU,
// repeated with interrupt fences in between.
// Exits with 0 only if every check passed.
//
// The tests that need the render node's debug ioctls are
// skipped if the driver was built without them (RADEON_GPU_DEBUG_IOCTLS,
// see radeon_gpu.h).


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <radeon_gpu.h>


static const uint64 kKilobyte = 1024;
static const uint64 kMegabyte = 1024 * 1024;
static const uint64 kPageSize = 4096;
static const int32 kMaxAllocations = 256;

#ifdef B_HAIKU_64_BIT
static void* const kKernelPointer = (void*)(addr_t)0xffffffff80000000ULL;
#else
static void* const kKernelPointer = (void*)(addr_t)0x80000000UL;
#endif


struct Allocation {
	uint32	handle;
	uint64	size;		// rounded up to a page
	uint64	offset;
	uint64	gpuAddress;
};

struct AllocationList {
	Allocation	items[kMaxAllocations];
	int32		count;
};

// What the child of the team-death test reports through its pipe.
struct ChildReport {
	status_t				status;
	radeon_gpu_debug_stats	stats;
};


static int sChecks;
static int sFailed;
static radeon_gpu_info sInfo;


static void
Log(const char* format, ...) __attribute__((format(printf, 1, 2)));


// --vm: each step is written to disk before the next starts, so the last
// line on the stick after a crash names the step that crashed.
static bool sSyncSteps = false;


static void
Step(const char* format, ...) __attribute__((format(printf, 1, 2)));


static void
Log(const char* format, ...)
{
	static int sDprintf = -2;
	if (sDprintf == -2)
		sDprintf = open("/dev/dprintf", O_WRONLY);

	char line[512];
	int length = snprintf(line, sizeof(line), "gpunode: ");

	va_list args;
	va_start(args, format);
	vsnprintf(line + length, sizeof(line) - length - 1, format, args);
	va_end(args);

	length = strlen(line);
	if (length == 0 || line[length - 1] != '\n') {
		line[length++] = '\n';
		line[length] = '\0';
	}

	fputs(line, stdout);
	fflush(stdout);
	if (sDprintf >= 0)
		write(sDprintf, line, length);
}


static void
Step(const char* format, ...)
{
	if (!sSyncSteps)
		return;

	char line[256];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	Log("step: %s", line);
	sync();
}


// Counts a check; logs it only if it failed, unless verbose is set.
static bool
Check(bool ok, bool verbose, const char* format, ...)
	__attribute__((format(printf, 3, 4)));


static bool
Check(bool ok, bool verbose, const char* format, ...)
{
	sChecks++;
	if (!ok)
		sFailed++;
	if (ok && !verbose)
		return ok;

	char text[400];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	Log("%s: %s", ok ? "ok" : "FAIL", text);
	return ok;
}


static inline uint64
round_up(uint64 value, uint64 alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}


static status_t
gpu_ioctl(int fd, uint32 op, void* data, size_t size)
{
	if (ioctl(fd, op, data, size) < 0)
		return errno;
	return B_OK;
}


static status_t
get_stats(int fd, radeon_gpu_debug_stats& stats)
{
	memset(&stats, 0, sizeof(stats));
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_STATS, &stats,
		sizeof(stats));
	Check(status == B_OK, false, "STATS: %s", strerror(status));
	return status;
}


// The DEBUG_* ioctls exist only in a driver built with
// RADEON_GPU_DEBUG_IOCTLS; without them, they return B_NOT_SUPPORTED.
static bool
have_debug_ioctls(int fd)
{
	radeon_gpu_debug_stats stats;
	return gpu_ioctl(fd, RADEON_GPU_DEBUG_STATS, &stats, sizeof(stats))
		!= B_NOT_SUPPORTED;
}


// Ends a test that needs the debug ioctls, which this driver doesn't have.
static int
skip_without_debug_ioctls(int fd, const char* what)
{
	close(fd);
	Log("%s skipped (kernel built without debug ioctls)", what);
	Log("%d checks, %d failed", sChecks, sFailed);
	return sFailed == 0 ? 0 : 1;
}


static void
print_stats(const char* what, const radeon_gpu_debug_stats& stats)
{
	Log("%s: managed %" B_PRIu64 " KB, free %" B_PRIu64 " KB, largest free %"
		B_PRIu64 " KB, %" B_PRIu32 " allocations (%" B_PRIu32 " of this "
		"descriptor), %" B_PRIu32 " clients", what,
		stats.managed_size / kKilobyte, stats.free_bytes / kKilobyte,
		stats.largest_free / kKilobyte, stats.allocations,
		stats.client_allocations, stats.clients);
}


static int
open_node(char* path, size_t pathSize)
{
	DIR* dir = opendir(RADEON_GPU_DEVICE_DIRECTORY);
	if (dir == NULL)
		return -1;

	int fd = -1;
	while (dirent* entry = readdir(dir)) {
		if (strcmp(entry->d_name, ".") == 0
			|| strcmp(entry->d_name, "..") == 0)
			continue;
		snprintf(path, pathSize, "%s/%s", RADEON_GPU_DEVICE_DIRECTORY,
			entry->d_name);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd >= 0)
			break;
		Log("cannot open %s: %s", path, strerror(errno));
	}
	closedir(dir);
	return fd;
}


// Allocates and checks the result against the node's managed range and
// the other live allocations in the list, to which it is added.
static status_t
allocate(int fd, uint64 size, uint64 alignment, AllocationList& list,
	bool expectSuccess = true)
{
	radeon_gpu_debug_alloc request;
	memset(&request, 0, sizeof(request));
	request.size = size;
	request.alignment = alignment;
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_ALLOC, &request,
		sizeof(request));
	if (status != B_OK) {
		if (expectSuccess) {
			Check(false, false, "ALLOC %" B_PRIu64 " KB, alignment %" B_PRIu64
				" KB: %s", size / kKilobyte, alignment / kKilobyte,
				strerror(status));
		}
		return status;
	}

	uint64 rounded = round_up(size, kPageSize);
	uint64 effectiveAlignment = alignment < kPageSize ? kPageSize
		: round_up(alignment, kPageSize);
	uint64 start = sInfo.managed_offset;
	uint64 end = sInfo.managed_offset + sInfo.managed_size;

	Check(request.handle != 0, false, "ALLOC returned handle 0");
	Check(request.offset % effectiveAlignment == 0, false,
		"offset %#" B_PRIx64 " not aligned to %#" B_PRIx64, request.offset,
		effectiveAlignment);
	Check(request.gpu_address % effectiveAlignment == 0, false,
		"gpu address %#" B_PRIx64 " not aligned to %#" B_PRIx64,
		request.gpu_address, effectiveAlignment);
	Check(request.offset >= start && request.offset + rounded <= end
			&& request.offset + rounded > request.offset, false,
		"offset %#" B_PRIx64 " + %#" B_PRIx64 " outside [%#" B_PRIx64 ", %#"
		B_PRIx64 ")", request.offset, rounded, start, end);
	Check(request.gpu_address == sInfo.vram_gpu_base + request.offset, false,
		"gpu address %#" B_PRIx64 " is not the carve-out base %#" B_PRIx64
		" + offset %#" B_PRIx64, request.gpu_address, sInfo.vram_gpu_base,
		request.offset);
	for (int32 i = 0; i < list.count; i++) {
		const Allocation& other = list.items[i];
		Check(request.offset + rounded <= other.offset
				|| other.offset + other.size <= request.offset, false,
			"[%#" B_PRIx64 ", +%#" B_PRIx64 ") overlaps handle %" B_PRIu32
			" at [%#" B_PRIx64 ", +%#" B_PRIx64 ")", request.offset, rounded,
			other.handle, other.offset, other.size);
		Check(request.handle != other.handle, false,
			"handle %" B_PRIu32 " returned twice", request.handle);
	}

	if (list.count == kMaxAllocations) {
		Check(false, true, "test: allocation list full, freeing handle %"
			B_PRIu32, request.handle);
		radeon_gpu_debug_free freeRequest = { request.handle };
		gpu_ioctl(fd, RADEON_GPU_DEBUG_FREE, &freeRequest,
			sizeof(freeRequest));
		return B_NO_MEMORY;
	}

	Allocation& allocation = list.items[list.count++];
	allocation.handle = request.handle;
	allocation.size = rounded;
	allocation.offset = request.offset;
	allocation.gpuAddress = request.gpu_address;
	return B_OK;
}


static status_t
free_allocation(int fd, AllocationList& list, int32 index)
{
	radeon_gpu_debug_free request = { list.items[index].handle };
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_FREE, &request,
		sizeof(request));
	Check(status == B_OK, false, "FREE handle %" B_PRIu32 ": %s",
		request.handle, strerror(status));

	list.items[index] = list.items[--list.count];
	return status;
}


static uint64
live_bytes(const AllocationList& list)
{
	uint64 bytes = 0;
	for (int32 i = 0; i < list.count; i++)
		bytes += list.items[i].size;
	return bytes;
}


static void
check_stats(int fd, const char* what, const AllocationList& list,
	const radeon_gpu_debug_stats& base)
{
	radeon_gpu_debug_stats stats;
	if (get_stats(fd, stats) != B_OK)
		return;
	print_stats(what, stats);
	uint64 expectedFree = base.free_bytes - live_bytes(list);
	Check(stats.free_bytes == expectedFree, true,
		"%s: free %" B_PRIu64 " KB, expected %" B_PRIu64 " KB", what,
		stats.free_bytes / kKilobyte, expectedFree / kKilobyte);
	Check(stats.allocations == base.allocations + list.count
			&& stats.client_allocations
				== base.client_allocations + list.count, true,
		"%s: %" B_PRIu32 " allocations (%" B_PRIu32 " of this descriptor), "
		"expected %" B_PRIu32, what, stats.allocations,
		stats.client_allocations, base.allocations + list.count);
	Check(stats.largest_free <= stats.free_bytes, false,
		"%s: largest free %" B_PRIu64 " > free %" B_PRIu64, what,
		stats.largest_free, stats.free_bytes);
}


//	#pragma mark - tests


static void
test_info(int fd)
{
	memset(&sInfo, 0, sizeof(sInfo));
	status_t status = gpu_ioctl(fd, RADEON_GPU_GET_INFO, &sInfo,
		sizeof(sInfo));
	if (!Check(status == B_OK, true, "GET_INFO: %s", strerror(status)))
		return;

	Log("info: version %" B_PRIu32 ", pci 1002:%04" B_PRIx32 ", carve-out %"
		B_PRIu64 " MB at MC %#" B_PRIx64 ", managed [%#" B_PRIx64 ", %#"
		B_PRIx64 ") (%" B_PRIu64 " MB)", sInfo.version, sInfo.pci_device_id,
		sInfo.vram_size / kMegabyte, sInfo.vram_gpu_base,
		sInfo.managed_offset, sInfo.managed_offset + sInfo.managed_size,
		sInfo.managed_size / kMegabyte);
	Check(sInfo.version == RADEON_GPU_IOCTL_VERSION, true,
		"info: version %" B_PRIu32 ", expected %d", sInfo.version,
		RADEON_GPU_IOCTL_VERSION);
	Check(sInfo.managed_offset >= RADEON_GPU_RESERVED_BYTES
			&& sInfo.managed_size > 0
			&& sInfo.managed_offset + sInfo.managed_size <= sInfo.vram_size,
		true, "info: managed range inside the carve-out, above the display's "
		"%d MB", RADEON_GPU_RESERVED_BYTES / (int)kMegabyte);
	Check(sInfo.managed_offset % kPageSize == 0
			&& sInfo.managed_size % kPageSize == 0, true,
		"info: managed range is page aligned");
}


static void
test_patterns(int fd, const radeon_gpu_debug_stats& base)
{
	static const struct {
		uint64	size;
		uint64	alignment;
	} kPattern[] = {
		{ 4 * kKilobyte, 4 * kKilobyte },
		{ 16 * kMegabyte, 1 * kMegabyte },
		{ 8 * kKilobyte, 64 * kKilobyte },
		{ 1 * kMegabyte, 1 * kMegabyte },
		{ 64 * kKilobyte, 0 },
		{ 2 * kMegabyte, 256 * kKilobyte },
		{ 12 * kKilobyte, 8 * kKilobyte },
		{ 4 * kMegabyte, 1 * kMegabyte },
		{ 256 * kKilobyte, 256 * kKilobyte },
		{ 132 * kKilobyte, 4 * kKilobyte },
		{ 8 * kMegabyte, 4 * kKilobyte },
		{ 512 * kKilobyte, 512 * kKilobyte },
		{ 20 * kKilobyte, 16 * kKilobyte },
		{ 16 * kMegabyte, 4 * kKilobyte },
		{ 3 * kMegabyte, 128 * kKilobyte },
		{ 4 * kKilobyte, 1 * kMegabyte },
		{ 1000, 4 * kKilobyte },
			// not a page multiple: rounded up to 4 KB
	};

	static AllocationList list;
	list.count = 0;

	int failedBefore = sFailed;
	for (size_t i = 0; i < B_COUNT_OF(kPattern); i++)
		allocate(fd, kPattern[i].size, kPattern[i].alignment, list);
	Check(sFailed == failedBefore, true, "pattern: %" B_PRId32 " allocations "
		"of 4 KB..16 MB, alignment 4 KB..1 MB: aligned, in range, no overlap",
		list.count);
	check_stats(fd, "pattern", list, base);

	// free every other one
	for (int32 i = list.count - 1; i >= 0; i -= 2)
		free_allocation(fd, list, i);
	check_stats(fd, "pattern, half freed", list, base);

	// fill the rest in 1 MB pieces
	int32 patternCount = list.count;
	status_t status = B_OK;
	failedBefore = sFailed;
	while (list.count < kMaxAllocations) {
		status = allocate(fd, kMegabyte, 0, list, false);
		if (status != B_OK)
			break;
	}
	Check(status == B_NO_MEMORY && sFailed == failedBefore, true,
		"fill: %" B_PRId32 " more MB until \"%s\", all checked",
		list.count - patternCount, strerror(status));
	radeon_gpu_debug_stats stats;
	if (get_stats(fd, stats) == B_OK) {
		print_stats("full", stats);
		Check(stats.largest_free < kMegabyte, true,
			"full: largest free %" B_PRIu64 " KB is below 1 MB",
			stats.largest_free / kKilobyte);
	}
	check_stats(fd, "full", list, base);

	while (list.count > 0)
		free_allocation(fd, list, list.count - 1);
	check_stats(fd, "all freed", list, base);
	if (get_stats(fd, stats) == B_OK && base.allocations == 0) {
		Check(stats.free_bytes == stats.managed_size
				&& stats.largest_free == stats.managed_size, true,
			"all freed: free and largest free are the whole %" B_PRIu64
			" KB again", stats.managed_size / kKilobyte);
	}
}


static void
test_bad_input(int fd, const radeon_gpu_debug_stats& base)
{
	AllocationList* list = new AllocationList;
	list->count = 0;

	status_t status = allocate(fd, 0, 0, *list, false);
	Check(status != B_OK, true, "ALLOC size 0 fails (%s)", strerror(status));
	status = allocate(fd, kPageSize, 3, *list, false);
	Check(status != B_OK, true, "ALLOC alignment 3 fails (%s)",
		strerror(status));
	status = allocate(fd, kPageSize, 3 * kPageSize, *list, false);
	Check(status != B_OK, true, "ALLOC alignment 12 KB fails (%s)",
		strerror(status));
	status = allocate(fd, kPageSize, 1ULL << 40, *list, false);
	Check(status != B_OK, true, "ALLOC alignment 1 TB fails (%s)",
		strerror(status));
	status = allocate(fd, sInfo.managed_size + kPageSize, 0, *list, false);
	Check(status != B_OK, true, "ALLOC larger than the managed range fails "
		"(%s)", strerror(status));
	status = allocate(fd, ~0ULL - 100, 0, *list, false);
	Check(status != B_OK, true, "ALLOC of 2^64 - 101 bytes fails (%s)",
		strerror(status));

	radeon_gpu_debug_free freeRequest = { 0 };
	status = gpu_ioctl(fd, RADEON_GPU_DEBUG_FREE, &freeRequest,
		sizeof(freeRequest));
	Check(status != B_OK, true, "FREE handle 0 fails (%s)", strerror(status));
	freeRequest.handle = 0x7fffffff;
	status = gpu_ioctl(fd, RADEON_GPU_DEBUG_FREE, &freeRequest,
		sizeof(freeRequest));
	Check(status != B_OK, true, "FREE of an unknown handle fails (%s)",
		strerror(status));

	if (allocate(fd, kPageSize, 0, *list) == B_OK) {
		freeRequest.handle = list->items[0].handle;
		free_allocation(fd, *list, 0);
		status = gpu_ioctl(fd, RADEON_GPU_DEBUG_FREE, &freeRequest,
			sizeof(freeRequest));
		Check(status != B_OK, true, "second FREE of a handle fails (%s)",
			strerror(status));
	}

	static const struct {
		uint32		op;
		const char*	name;
	} kOps[] = {
		{ RADEON_GPU_GET_INFO, "GET_INFO" },
		{ RADEON_GPU_DEBUG_ALLOC, "ALLOC" },
		{ RADEON_GPU_DEBUG_FREE, "FREE" },
		{ RADEON_GPU_DEBUG_STATS, "STATS" },
	};
	for (size_t i = 0; i < B_COUNT_OF(kOps); i++) {
		status = gpu_ioctl(fd, kOps[i].op, NULL, 64);
		Check(status != B_OK, true, "%s with a NULL pointer fails (%s)",
			kOps[i].name, strerror(status));
		status = gpu_ioctl(fd, kOps[i].op, kKernelPointer, 64);
		Check(status != B_OK, true, "%s with a kernel pointer fails (%s)",
			kOps[i].name, strerror(status));
	}
	status = gpu_ioctl(fd, RADEON_GPU_DEBUG_STATS + 100, &freeRequest,
		sizeof(freeRequest));
	Check(status != B_OK, true, "an unknown ioctl fails (%s)",
		strerror(status));

	// none of that may have leaked or freed anything
	check_stats(fd, "after bad input", *list, base);
	delete list;
}


static void
test_second_descriptor(int fd, const char* path,
	const radeon_gpu_debug_stats& base)
{
	AllocationList* list = new AllocationList;
	AllocationList* list2 = new AllocationList;
	list->count = 0;
	list2->count = 0;

	allocate(fd, 64 * kKilobyte, 0, *list);
	allocate(fd, 64 * kKilobyte, 0, *list);

	int fd2 = open(path, O_RDWR | O_CLOEXEC);
	if (!Check(fd2 >= 0, true, "second open of %s (%s)", path,
			fd2 >= 0 ? "ok" : strerror(errno))) {
		while (list->count > 0)
			free_allocation(fd, *list, list->count - 1);
		delete list;
		delete list2;
		return;
	}

	radeon_gpu_debug_stats stats;
	if (get_stats(fd2, stats) == B_OK) {
		print_stats("second descriptor", stats);
		Check(stats.client_allocations == 0
				&& stats.allocations == base.allocations + 2
				&& stats.clients == base.clients + 1, true,
			"second descriptor: 0 of its own, %" B_PRIu32 " in all, %"
			B_PRIu32 " clients", stats.allocations, stats.clients);
	}

	allocate(fd2, 128 * kKilobyte, 0, *list2);
	// the first descriptor's allocations must not overlap it either
	for (int32 i = 0; i < list->count && list2->count > 0; i++) {
		const Allocation& a = list->items[i];
		const Allocation& b = list2->items[0];
		Check(a.offset + a.size <= b.offset || b.offset + b.size <= a.offset,
			false, "allocations of two descriptors overlap");
	}
	if (get_stats(fd2, stats) == B_OK) {
		Check(stats.client_allocations == 1
				&& stats.allocations == base.allocations + 3, true,
			"second descriptor: %" B_PRIu32 " of its own, %" B_PRIu32
			" in all", stats.client_allocations, stats.allocations);
	}
	if (get_stats(fd, stats) == B_OK) {
		Check(stats.client_allocations == base.client_allocations + 2, true,
			"first descriptor still has %" B_PRIu32 " of its own",
			stats.client_allocations);
	}

	// handles are per descriptor: one of the first's must not work on the
	// second (pick one the second does not also have)
	for (int32 i = 0; i < list->count && list2->count > 0; i++) {
		if (list->items[i].handle == list2->items[0].handle)
			continue;
		radeon_gpu_debug_free request = { list->items[i].handle };
		status_t status = gpu_ioctl(fd2, RADEON_GPU_DEBUG_FREE, &request,
			sizeof(request));
		Check(status != B_OK, true, "FREE of the first descriptor's handle "
			"through the second fails (%s)", strerror(status));
		break;
	}

	// closing the second frees what it still holds
	close(fd2);
	if (get_stats(fd, stats) == B_OK) {
		print_stats("second descriptor closed", stats);
		Check(stats.allocations == base.allocations + 2
				&& stats.clients == base.clients
				&& stats.free_bytes == base.free_bytes - live_bytes(*list),
			true, "closing the second descriptor freed its allocation");
	}

	while (list->count > 0)
		free_allocation(fd, *list, list->count - 1);
	delete list;
	delete list2;
}


static void
child_main(const char* path, int reportFd)
{
	ChildReport report;
	memset(&report, 0, sizeof(report));
	report.status = B_ERROR;

	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		Log("child: cannot open %s: %s", path, strerror(errno));
		report.status = errno;
		write(reportFd, &report, sizeof(report));
		_exit(1);
	}

	static const uint64 kSizes[] = {
		8 * kMegabyte, 8 * kMegabyte, 8 * kMegabyte, 8 * kMegabyte,
		4 * kMegabyte, 4 * kMegabyte
	};
	report.status = B_OK;
	for (size_t i = 0; i < B_COUNT_OF(kSizes); i++) {
		radeon_gpu_debug_alloc request;
		memset(&request, 0, sizeof(request));
		request.size = kSizes[i];
		request.alignment = i % 2 == 0 ? kMegabyte : 0;
		status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_ALLOC, &request,
			sizeof(request));
		if (status != B_OK) {
			Log("child: ALLOC %" B_PRIu64 " MB: %s", kSizes[i] / kMegabyte,
				strerror(status));
			report.status = status;
		}
	}
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_STATS, &report.stats,
		sizeof(report.stats));
	if (status != B_OK && report.status == B_OK)
		report.status = status;
	print_stats("child: holding 40 MB", report.stats);
	write(reportFd, &report, sizeof(report));

	// wait to be killed
	while (true)
		snooze(1000000);
}


static void
test_team_death(int fd, const char* path, const radeon_gpu_debug_stats& base)
{
	static const uint64 kChildBytes = 40 * kMegabyte;
	static const uint32 kChildAllocations = 6;

	AllocationList* list = new AllocationList;
	list->count = 0;
	allocate(fd, 4 * kKilobyte, 0, *list);
	allocate(fd, 64 * kKilobyte, 0, *list);

	radeon_gpu_debug_stats before;
	if (get_stats(fd, before) != B_OK) {
		delete list;
		return;
	}

	int pipeFds[2];
	if (!Check(pipe(pipeFds) == 0, false, "pipe: %s", strerror(errno))) {
		delete list;
		return;
	}

	pid_t child = fork();
	if (child == 0) {
		// the child keeps only its own descriptor to the node
		close(fd);
		close(pipeFds[0]);
		child_main(path, pipeFds[1]);
		_exit(1);
	}
	close(pipeFds[1]);
	if (!Check(child > 0, true, "fork: %s", child > 0 ? "ok"
			: strerror(errno))) {
		close(pipeFds[0]);
		delete list;
		return;
	}

	ChildReport report;
	ssize_t bytesRead = 0;
	while (bytesRead < (ssize_t)sizeof(report)) {
		ssize_t result = read(pipeFds[0], (uint8*)&report + bytesRead,
			sizeof(report) - bytesRead);
		if (result <= 0) {
			if (result < 0 && errno == EINTR)
				continue;
			break;
		}
		bytesRead += result;
	}
	close(pipeFds[0]);

	if (Check(bytesRead == (ssize_t)sizeof(report) && report.status == B_OK,
			true, "child allocated %" B_PRIu64 " MB in %" B_PRIu32 " pieces "
			"(%s)", kChildBytes / kMegabyte, kChildAllocations,
			bytesRead == (ssize_t)sizeof(report)
				? strerror(report.status) : "no report")) {
		Check(report.stats.client_allocations == kChildAllocations
				&& report.stats.clients == before.clients + 1, true,
			"child: %" B_PRIu32 " of its own, %" B_PRIu32 " clients",
			report.stats.client_allocations, report.stats.clients);

		radeon_gpu_debug_stats during;
		if (get_stats(fd, during) == B_OK) {
			print_stats("while the child holds them", during);
			Check(during.allocations == before.allocations + kChildAllocations
					&& during.client_allocations == before.client_allocations
					&& during.clients == before.clients + 1
					&& during.free_bytes == before.free_bytes - kChildBytes,
				true, "while the child holds them: the counts include its "
				"allocations, ours unchanged");
		}
	}

	kill(child, SIGKILL);
	int childStatus = 0;
	pid_t waited;
	do {
		waited = waitpid(child, &childStatus, 0);
	} while (waited < 0 && errno == EINTR);
	Check(waited == child && WIFSIGNALED(childStatus)
			&& WTERMSIG(childStatus) == SIGKILL, true,
		"child killed with SIGKILL");

	// The team's descriptors may be closed a little after waitpid() returns.
	radeon_gpu_debug_stats after;
	bigtime_t start = system_time();
	bool restored = false;
	while (true) {
		if (get_stats(fd, after) != B_OK)
			break;
		restored = after.allocations == before.allocations
			&& after.client_allocations == before.client_allocations
			&& after.clients == before.clients
			&& after.free_bytes == before.free_bytes
			&& after.largest_free == before.largest_free;
		if (restored || system_time() - start > 3000000)
			break;
		snooze(10000);
	}
	print_stats("after the child died", after);
	Check(restored, true, "after the child died: allocations, clients and "
		"free bytes back to ours (after %" B_PRId64 " ms)",
		(system_time() - start) / 1000);

	while (list->count > 0)
		free_allocation(fd, *list, list->count - 1);
	delete list;
}


//	#pragma mark - --gfx


static const uint32 kGfxAllSteps = 0xf;
static const uint32 kGfxTestSteps = 0xc;
	// ring and fence: what a call does once the engine is up
static const int kGfxRepeats = 100;


// Runs RADEON_GPU_DEBUG_GFX_TEST; checks the status and that the steps
// include "steps". Logs only failures unless verbose is set.
static bool
gfx_test(int fd, uint32 steps, bool verbose, uint64& fenceMicroseconds,
	const char* what)
{
	radeon_gpu_debug_gfx_test request;
	memset(&request, 0, sizeof(request));
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_GFX_TEST, &request,
		sizeof(request));
	if (status == B_OK)
		status = request.status;
	fenceMicroseconds = request.fence_us;
	return Check(status == B_OK && (request.result_steps & steps) == steps,
		verbose, "%s: %s, steps %#" B_PRIx32 " (expected %#" B_PRIx32 "), "
		"fence %" B_PRIu64 " us", what, strerror(status),
		request.result_steps, steps, request.fence_us);
}


// Checks that the statistics are what they were before the first
// GFX_TEST. This descriptor holds nothing in either; the totals are only
// compared when no other client could have changed them.
static void
check_unchanged(const char* what, const radeon_gpu_debug_stats& before,
	const radeon_gpu_debug_stats& now)
{
	Check(now.managed_size == before.managed_size
			&& now.client_allocations == 0, true,
		"%s: managed size unchanged (%" B_PRIu64 " KB), this descriptor "
		"holds %" B_PRIu32 " allocations", what, now.managed_size / kKilobyte,
		now.client_allocations);

	if (before.clients != 1 || now.clients != 1) {
		Log("%s: %" B_PRIu32 " clients (%" B_PRIu32 " before), totals not "
			"compared", what, now.clients, before.clients);
		return;
	}
	Check(now.allocations == before.allocations
			&& now.free_bytes == before.free_bytes
			&& now.largest_free == before.largest_free, true,
		"%s: %" B_PRIu32 " allocations, %" B_PRIu64 " KB free, as before the "
		"first GFX_TEST", what, now.allocations, now.free_bytes / kKilobyte);
}


static int
test_gfx()
{
	char path[B_PATH_NAME_LENGTH];
	int fd = open_node(path, sizeof(path));
	if (fd < 0) {
		Log("FAIL: no radeon_hd render node in " RADEON_GPU_DEVICE_DIRECTORY);
		Log("1 checks, 1 failed");
		return 1;
	}
	Log("opened %s", path);
	if (!have_debug_ioctls(fd))
		return skip_without_debug_ioctls(fd, "--gfx");

	radeon_gpu_debug_stats start;
	if (get_stats(fd, start) != B_OK) {
		close(fd);
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	print_stats("before GFX_TEST", start);

	uint64 fence;
	if (!gfx_test(fd, kGfxAllSteps, true, fence, "first GFX_TEST (firmware, "
			"start, ring, fence)")) {
		close(fd);
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	Log("first fence: %" B_PRIu64 " us", fence);

	uint64 minFence = ~0ULL;
	uint64 maxFence = 0;
	int failedBefore = sFailed;
	for (int i = 0; i < kGfxRepeats; i++) {
		char what[64];
		snprintf(what, sizeof(what), "GFX_TEST %d", i + 2);
		if (!gfx_test(fd, kGfxTestSteps, false, fence, what))
			continue;
		if (fence < minFence)
			minFence = fence;
		if (fence > maxFence)
			maxFence = fence;
	}
	Check(sFailed == failedBefore, true, "%d more GFX_TESTs (ring, fence): "
		"%d failed", kGfxRepeats, sFailed - failedBefore);
	if (sFailed - failedBefore < kGfxRepeats) {
		Log("fence: min %" B_PRIu64 " us, max %" B_PRIu64 " us", minFence,
			maxFence);
	}

	// The engine's memory is its own region of the carve-out, outside the
	// allocator: GFX_TEST must not change the statistics at all.
	radeon_gpu_debug_stats running;
	if (get_stats(fd, running) != B_OK) {
		close(fd);
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	print_stats("engine running", running);
	check_unchanged("engine running", start, running);

	// Closing the last client leaves the engine up for the rest of the
	// boot: after reopening, it only re-runs the tests.
	close(fd);
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (!Check(fd >= 0, true, "reopen %s (%s)", path,
			fd >= 0 ? "ok" : strerror(errno))) {
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}

	radeon_gpu_debug_stats reopened;
	if (get_stats(fd, reopened) == B_OK) {
		print_stats("closed and reopened", reopened);
		check_unchanged("closed and reopened", start, reopened);
	}

	if (gfx_test(fd, kGfxAllSteps, true, fence, "GFX_TEST after reopening "
			"(engine still up)")) {
		Log("fence after reopening: %" B_PRIu64 " us", fence);
		radeon_gpu_debug_stats again;
		if (get_stats(fd, again) == B_OK) {
			print_stats("after reopening", again);
			check_unchanged("after reopening", start, again);
		}
	}
	close(fd);

	Log("%d checks, %d failed", sChecks, sFailed);
	return sFailed == 0 ? 0 : 1;
}


//	#pragma mark - --irq


static const uint32 kIrqFences = 10000;
static const uint32 kIrqBurstFences = 2000;
static const uint64 kIrqEopSlack = 10;
	// An EOP entry is counted when the interrupt handler drains the IH
	// ring, which can lag the fence write a waiter sees (it checks the fence
	// before sleeping). The test settles for 100 ms before reading the
	// counts, so the slack only covers the last few entries of a drain that
	// is still running; a missing interrupt per fence would be far more.
static const uint64 kIrqIdleLimit = 10;
	// interrupts in 3 s with nothing submitted: a storm is thousands


// Runs RADEON_GPU_DEBUG_IRQ_TEST with "count" fences. Returns the ioctl's
// status, or the request's if the ioctl went through.
static status_t
irq_test(int fd, uint32 count, radeon_gpu_debug_irq_test& request)
{
	memset(&request, 0, sizeof(request));
	request.count = count;
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_IRQ_TEST, &request,
		sizeof(request));
	if (status == B_OK)
		status = request.status;
	return status;
}


static void
print_irq_stats(const char* what, const radeon_gpu_debug_irq_test& stats)
{
	Log("%s: %" B_PRIu64 " interrupts, %" B_PRIu64 " IH entries, %" B_PRIu64
		" overflows, %" B_PRIu64 " EOP, %" B_PRIu64 " VM faults, %" B_PRIu64
		" unknown sources, %s", what, stats.interrupts, stats.ih_entries,
		stats.ih_overflows, stats.eop_interrupts, stats.vm_faults,
		stats.unknown_sources, stats.msi ? "MSI" : "legacy interrupt");
}


// Reads the cumulative counts (count 0) into "stats"; false on failure.
static bool
irq_stats(int fd, const char* what, radeon_gpu_debug_irq_test& stats)
{
	status_t status = irq_test(fd, 0, stats);
	if (!Check(status == B_OK, false, "%s: IRQ_TEST count 0: %s", what,
			strerror(status)))
		return false;
	print_irq_stats(what, stats);
	return true;
}


// Checks that nothing went wrong between two readings: no new overflows,
// VM faults or unknown sources.
static void
check_irq_clean(const char* what, const radeon_gpu_debug_irq_test& before,
	const radeon_gpu_debug_irq_test& now)
{
	Check(now.ih_overflows == before.ih_overflows, true,
		"%s: %" B_PRIu64 " new IH overflows", what,
		now.ih_overflows - before.ih_overflows);
	Check(now.vm_faults == before.vm_faults
			&& now.unknown_sources == before.unknown_sources, true,
		"%s: %" B_PRIu64 " new VM faults, %" B_PRIu64 " new unknown sources",
		what, now.vm_faults - before.vm_faults,
		now.unknown_sources - before.unknown_sources);
}


struct IrqBurst {
	const char*					path;
	status_t					status;
	radeon_gpu_debug_irq_test	result;
};


static status_t
irq_burst_thread(void* data)
{
	IrqBurst* burst = (IrqBurst*)data;
	int fd = open(burst->path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		burst->status = errno;
		return burst->status;
	}
	burst->status = irq_test(fd, kIrqBurstFences, burst->result);
	close(fd);
	return burst->status;
}


static int
test_irq()
{
	char path[B_PATH_NAME_LENGTH];
	int fd = open_node(path, sizeof(path));
	if (fd < 0) {
		Log("FAIL: no radeon_hd render node in " RADEON_GPU_DEVICE_DIRECTORY);
		Log("1 checks, 1 failed");
		return 1;
	}
	Log("opened %s", path);
	if (!have_debug_ioctls(fd))
		return skip_without_debug_ioctls(fd, "--irq");

	// brings the engine up if needed
	radeon_gpu_debug_irq_test base;
	status_t status = irq_test(fd, 0, base);
	if (!Check(status == B_OK, true, "IRQ_TEST count 0 (baseline): %s",
			strerror(status))) {
		close(fd);
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	print_irq_stats("baseline", base);

	// fences one by one, each waited for by interrupt
	radeon_gpu_debug_irq_test run;
	bigtime_t start = system_time();
	status = irq_test(fd, kIrqFences, run);
	bigtime_t elapsed = system_time() - start;
	Check(status == B_OK && run.completed == kIrqFences, true,
		"IRQ_TEST count %" B_PRIu32 ": %s, %" B_PRIu32 " completed in %"
		B_PRId64 " ms", kIrqFences, strerror(status), run.completed,
		elapsed / 1000);
	Log("latency (submit to wake): min %" B_PRIu64 " us, avg %" B_PRIu64
		" us, max %" B_PRIu64 " us", run.latency_min_us, run.latency_avg_us,
		run.latency_max_us);

	snooze(100000);
	radeon_gpu_debug_irq_test after;
	if (irq_stats(fd, "after the fences", after)) {
		uint64 eop = after.eop_interrupts - base.eop_interrupts;
		uint64 entries = after.ih_entries - base.ih_entries;
		Check(eop + kIrqEopSlack >= kIrqFences, true, "%" B_PRIu64 " new EOP "
			"entries for %" B_PRIu32 " fences (at least %" B_PRIu64 ")", eop,
			kIrqFences, kIrqFences - kIrqEopSlack);
		Check(entries >= eop, true, "%" B_PRIu64 " new IH entries, at least "
			"the %" B_PRIu64 " EOP", entries, eop);
		Log("%" B_PRIu64 " new interrupts for %" B_PRIu64 " new IH entries "
			"(fewer means coalesced)", after.interrupts - base.interrupts,
			entries);
		check_irq_clean("after the fences", base, after);
	}

	// nothing submitted: next to no interrupts
	radeon_gpu_debug_irq_test idleStart;
	radeon_gpu_debug_irq_test idleEnd;
	if (irq_stats(fd, "idle start", idleStart)) {
		snooze(3000000);
		if (irq_stats(fd, "idle end", idleEnd)) {
			uint64 idle = idleEnd.interrupts - idleStart.interrupts;
			Check(idle < kIrqIdleLimit, true, "idle: %" B_PRIu64 " interrupts "
				"in 3 s (fewer than %" B_PRIu64 ")", idle, kIrqIdleLimit);
			check_irq_clean("idle", base, idleEnd);
		}
	}

	// two waiters at once, each on its own descriptor
	radeon_gpu_debug_irq_test burstStart;
	if (irq_stats(fd, "before the burst", burstStart)) {
		static IrqBurst bursts[2];
			// static: a thread that hangs may outlive this block
		thread_id threads[2];
		for (int i = 0; i < 2; i++) {
			memset(&bursts[i], 0, sizeof(bursts[i]));
			bursts[i].path = path;
			bursts[i].status = B_ERROR;
			threads[i] = spawn_thread(irq_burst_thread, "irq burst",
				B_NORMAL_PRIORITY, &bursts[i]);
			Check(threads[i] >= 0, false, "spawn_thread: %s",
				strerror(threads[i]));
		}
		start = system_time();
		for (int i = 0; i < 2; i++) {
			if (threads[i] >= 0)
				resume_thread(threads[i]);
		}
		for (int i = 0; i < 2; i++) {
			if (threads[i] < 0)
				continue;
			status_t result;
			status = wait_for_thread_etc(threads[i], B_RELATIVE_TIMEOUT,
				60000000, &result);
			if (status != B_OK) {
				// leave it: the process exits at the end anyway
				Check(false, true, "burst %d: still waiting after 60 s (%s)",
					i + 1, strerror(status));
				continue;
			}
			Check(bursts[i].status == B_OK
					&& bursts[i].result.completed == kIrqBurstFences, true,
				"burst %d: %s, %" B_PRIu32 " of %" B_PRIu32 " completed, "
				"latency min %" B_PRIu64 " / avg %" B_PRIu64 " / max %" B_PRIu64
				" us", i + 1, strerror(bursts[i].status),
				bursts[i].result.completed, kIrqBurstFences,
				bursts[i].result.latency_min_us,
				bursts[i].result.latency_avg_us,
				bursts[i].result.latency_max_us);
		}
		Log("burst: %" B_PRId64 " ms for both", (system_time() - start) / 1000);

		snooze(100000);
		radeon_gpu_debug_irq_test burstEnd;
		if (irq_stats(fd, "after the burst", burstEnd)) {
			uint64 eop = burstEnd.eop_interrupts - burstStart.eop_interrupts;
			Check(eop + kIrqEopSlack >= 2 * kIrqBurstFences, true,
				"burst: %" B_PRIu64 " new EOP entries for %" B_PRIu32
				" fences (at least %" B_PRIu64 ")", eop, 2 * kIrqBurstFences,
				2 * kIrqBurstFences - kIrqEopSlack);
			check_irq_clean("after the burst", base, burstEnd);
		}
	}
	close(fd);

	Log("%d checks, %d failed", sChecks, sFailed);
	return sFailed == 0 ? 0 : 1;
}


//	#pragma mark - --vm


static const uint32 kVmAllSteps = 0x3f;
	// 1 GMC init, 2 VRAM write, 4 system write, 8 fault raised, 16 no stall
	// after the fault, 32 fault cleared
static const uint32 kVmFaultVmid = 1;
static const uint64 kVmFaultPage = 0x900;
	// the unmapped VA 0x900000 the second IB writes to
static const int kVmRepeats = 20;
static const uint32 kVmIrqFences = 100;


// Runs RADEON_GPU_DEBUG_VM_TEST. Returns the ioctl's status, or the
// request's if the ioctl went through.
static status_t
vm_test(int fd, radeon_gpu_debug_vm_test& request)
{
	memset(&request, 0, sizeof(request));
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_VM_TEST, &request,
		sizeof(request));
	if (status == B_OK)
		status = request.status;
	return status;
}


// Checks one VM_TEST's results. Logs only failures unless verbose is set.
static bool
check_vm_test(status_t status, const radeon_gpu_debug_vm_test& request,
	bool verbose, const char* what)
{
	return Check(status == B_OK && request.result == kVmAllSteps
			&& request.fault_vmid == kVmFaultVmid
			&& request.fault_va >> 12 == kVmFaultPage, verbose,
		"%s: %s, result %#" B_PRIx32 " (expected %#" B_PRIx32 "), fault at "
		"%#" B_PRIx64 " (page %#" B_PRIx64 " expected) in VMID %" B_PRIu32
		" (%" B_PRIu32 " expected), status %#" B_PRIx32, what,
		strerror(status), request.result, kVmAllSteps, request.fault_va,
		kVmFaultPage, request.fault_vmid, kVmFaultVmid, request.fault_status);
}


static int
test_vm()
{
	Step("opening the render node");
	char path[B_PATH_NAME_LENGTH];
	int fd = open_node(path, sizeof(path));
	if (fd < 0) {
		Log("FAIL: no radeon_hd render node in " RADEON_GPU_DEVICE_DIRECTORY);
		Log("1 checks, 1 failed");
		return 1;
	}
	Log("opened %s", path);
	if (!have_debug_ioctls(fd))
		return skip_without_debug_ioctls(fd, "--vm");

	radeon_gpu_debug_vm_test request;
	Step("first VM_TEST");
	status_t status = vm_test(fd, request);
	if (!check_vm_test(status, request, true, "first VM_TEST")) {
		close(fd);
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	Log("first VM_TEST: mapped IB submit to fence %" B_PRIu64 " us, fault "
		"status %#" B_PRIx32 ", %" B_PRIu64 " VM faults so far",
		request.latency_us, request.fault_status, request.vm_faults);

	// Repeated faults must neither stall the GPU nor stop the interrupt
	// fences: an IRQ_TEST between the runs checks the latter.
	uint64 vmFaults = request.vm_faults;
	uint64 minLatency = ~0ULL;
	uint64 maxLatency = 0;
	int passed = 0;
	int failedBefore = sFailed;
	for (int i = 0; i < kVmRepeats; i++) {
		char what[64];
		snprintf(what, sizeof(what), "VM_TEST %d", i + 2);

		radeon_gpu_debug_irq_test irq;
		Step("IRQ_TEST before %s", what);
		status = irq_test(fd, kVmIrqFences, irq);
		Check(status == B_OK && irq.completed == kVmIrqFences, false,
			"IRQ_TEST count %" B_PRIu32 " before %s: %s, %" B_PRIu32
			" completed", kVmIrqFences, what, strerror(status), irq.completed);

		Step("%s", what);
		status = vm_test(fd, request);
		if (!check_vm_test(status, request, false, what))
			continue;
		uint64 newFaults = request.vm_faults - vmFaults;
		Check(request.vm_faults > vmFaults, false, "%s: VM faults %" B_PRIu64
			", did not grow from %" B_PRIu64, what, request.vm_faults,
			vmFaults);
		// Each VM_TEST makes two faulting writes.
		if (newFaults != 2) {
			Log("%s: %" B_PRIu64 " new VM faults (2 expected)", what,
				newFaults);
		}
		vmFaults = request.vm_faults;
		passed++;
		if (request.latency_us < minLatency)
			minLatency = request.latency_us;
		if (request.latency_us > maxLatency)
			maxLatency = request.latency_us;
	}
	Check(sFailed == failedBefore, true, "%d more VM_TESTs, each after an "
		"IRQ_TEST of %" B_PRIu32 " fences: %d checks failed", kVmRepeats,
		kVmIrqFences, sFailed - failedBefore);
	if (passed > 0) {
		Log("mapped IB submit to fence: min %" B_PRIu64 " us, max %" B_PRIu64
			" us", minLatency, maxLatency);
	}

	// and once more after the last fault
	radeon_gpu_debug_irq_test irq;
	Step("IRQ_TEST after the last fault");
	status = irq_test(fd, kVmIrqFences, irq);
	Check(status == B_OK && irq.completed == kVmIrqFences, true,
		"IRQ_TEST count %" B_PRIu32 " after the last fault: %s, %" B_PRIu32
		" completed", kVmIrqFences, strerror(status), irq.completed);
	if (status == B_OK)
		print_irq_stats("after the VM tests", irq);
	close(fd);

	Log("%d checks, %d failed", sChecks, sFailed);
	return sFailed == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "--gfx") == 0)
		return test_gfx();
	if (argc == 2 && strcmp(argv[1], "--irq") == 0)
		return test_irq();
	if (argc == 2 && strcmp(argv[1], "--vm") == 0) {
		sSyncSteps = true;
		return test_vm();
	}
	if (argc != 1) {
		fprintf(stderr, "usage: %s [--gfx | --irq | --vm]\n", argv[0]);
		return 1;
	}

	char path[B_PATH_NAME_LENGTH];
	int fd = open_node(path, sizeof(path));
	if (fd < 0) {
		Log("FAIL: no radeon_hd render node in " RADEON_GPU_DEVICE_DIRECTORY
			" (the driver is not loaded, or too old to publish one)");
		Log("1 checks, 1 failed");
		return 1;
	}
	Log("opened %s", path);

	test_info(fd);
	if (sFailed > 0) {
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	if (!have_debug_ioctls(fd))
		return skip_without_debug_ioctls(fd, "the allocator tests");

	radeon_gpu_debug_stats base;
	if (get_stats(fd, base) != B_OK) {
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	print_stats("start", base);
	Check(base.managed_size == sInfo.managed_size, true,
		"STATS managed size matches GET_INFO");
	Check(base.client_allocations == 0 && base.clients >= 1, true,
		"start: this descriptor holds nothing, %" B_PRIu32 " clients",
		base.clients);
	Check(base.allocations == 0 && base.free_bytes == base.managed_size,
		true, "start: nobody else holds memory");

	test_patterns(fd, base);
	test_bad_input(fd, base);
	test_second_descriptor(fd, path, base);
	test_team_death(fd, path, base);

	radeon_gpu_debug_stats end;
	if (get_stats(fd, end) == B_OK) {
		print_stats("end", end);
		Check(end.allocations == base.allocations
				&& end.free_bytes == base.free_bytes
				&& end.clients == base.clients, true,
			"end: back to the start");
	}
	close(fd);

	Log("%d checks, %d failed", sChecks, sFailed);
	return sFailed == 0 ? 0 : 1;
}
