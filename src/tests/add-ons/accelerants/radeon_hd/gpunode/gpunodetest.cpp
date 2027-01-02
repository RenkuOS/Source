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
// With --info, it prints and checks what RADEON_GPU_QUERY_INFO reports
// (registers as programmed, firmware versions, CUs and RBs), and that the
// GPU clock counter of RADEON_GPU_TIMESTAMP runs at the reported rate.
// With --vm, it runs the kernel's GPU virtual memory self-test: writes
// through a page table in VMID 1, and a fault that must not stall the GPU,
// repeated with interrupt fences in between. With --bo, it tests buffer
// objects and the client's own GPU address space: creating, CPU mapping
// and GPU mapping BOs, the kernel's GPU copy between them, a second
// client's isolation, how fast the CPU reads and writes VRAM and GTT BOs,
// that GTT is coherent with the GPU's writes, that a dead team's BOs
// and address space are freed, and a GTT BO of all of a client's GTT.
// With --cs, it submits its own IBs: writes
// checked by the CPU, user fences (in VRAM and GTT), many submissions in
// flight, two clients, waiting and timeouts, freeing and closing while
// the GPU is busy, refused input, and last a privileged register write
// and a hang, which may stop the engine. With
// --draw, an ordinary client draws gfx8test's triangle through the render
// node alone, into its own render target, which the CPU checks against
// its own rasterisation: one draw, 100 frames, and two clients at once.
// Exits with 0 only if every check passed.
//
// The tests that need the render node's debug ioctls (all but --info) are
// skipped if the driver was built without them (RADEON_GPU_DEBUG_IOCTLS,
// see radeon_gpu.h).


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <radeon_gpu.h>

#include "Shaders.h"

#include "vid.h"
#include "gfx_8_0_d.h"
#include "gfx_8_0_sh_mask.h"
#include "gfx_8_0_enum.h"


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


// --vm, --bo, --cs: each step is written to disk before the next starts, so
// the last line on the stick after a crash names the step that crashed.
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

	// GPUNODE_LOG (set by gfx8-run.sh): every line straight to the stick,
	// on disk before the test goes on, so a freeze loses nothing.
	static int sLogFile = -2;
	if (sLogFile == -2) {
		const char* path = getenv("GPUNODE_LOG");
		sLogFile = path != NULL
			? open(path, O_WRONLY | O_CREAT | O_APPEND, 0644) : -1;
	}
	if (sLogFile >= 0) {
		write(sLogFile, line, length);
		fsync(sLogFile);
	}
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
	// Gives syslog_daemon time to write the kernel's lines of the previous
	// step, which sync() then puts on disk.
	snooze(250000);
	sync();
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


//	#pragma mark - --info


// What Mesa's Stoney record (src/amd/common/amdgpu_devices.c, "stoney",
// mmr_regs) has for GB_TILE_MODE0-31 and GB_MACROTILE_MODE0-15: what its
// back end assumes until it reads RADEON_GPU_QUERY_INFO.
static const uint32 kMesaStoneyTileModes[32] = {
	0x00800010, 0x00800810, 0x00801010, 0x00801810,
	0x00802810, 0x00802808, 0x00802814, 0x00000000,
	0x00000004, 0x02000008, 0x02000010, 0x06000014,
	0x00000000, 0x02400008, 0x02400010, 0x02400030,
	0x06400014, 0x00000000, 0x0040000c, 0x0100000c,
	0x0100001c, 0x01000034, 0x01000024, 0x00000000,
	0x0040001c, 0x01000020, 0x01000038, 0x02c00008,
	0x02c00010, 0x06c00014, 0x00000000, 0x00000000
};
static const uint32 kMesaStoneyMacrotileModes[16] = {
	0x000000a8, 0x000000a4, 0x00000090, 0x00000090,
	0x00000090, 0x00000090, 0x00000090, 0x00000000,
	0x000000ee, 0x000000ea, 0x000000e9, 0x000000e5,
	0x000000e4, 0x000000e0, 0x00000090, 0x00000000
};
// GB_ADDR_CONFIG as gfx_v8_0_gpu_early_init() gives an APU:
// CARRIZO_GB_ADDR_CONFIG_GOLDEN with ROW_SIZE (bits 29:28) 1 KB, or 2 KB
// with an 8 GB DIMM map; Mesa's record has the 1 KB value.
static const uint32 kStoneyGbAddrConfig = 0x02010001;
static const uint32 kGbAddrConfigRowSizeMask = 0x30000000;


static void
log_fw(const char* name, const radeon_gpu_fw_version& fw)
{
	Log("info:   %-4s version %" B_PRIu32 " (%#" B_PRIx32 "), feature %"
		B_PRIu32, name, fw.version, fw.version, fw.feature);
}


static status_t
read_timestamp(int fd, radeon_gpu_timestamp& timestamp)
{
	memset(&timestamp, 0, sizeof(timestamp));
	return gpu_ioctl(fd, RADEON_GPU_TIMESTAMP, &timestamp, sizeof(timestamp));
}


// RADEON_GPU_TIMESTAMP: the counter advances, and at the frequency
// QUERY_INFO reports (measured against system_time() over 200 ms, within
// 2 %); the system times bracket the capture closely.
static void
test_timestamp(int fd, uint32 frequency)
{
	Step("TIMESTAMP");
	radeon_gpu_timestamp first;
	status_t status = read_timestamp(fd, first);
	if (!Check(status == B_OK, true, "timestamp: TIMESTAMP: %s, counter %"
			B_PRIu64 ", captured within %" B_PRId64 " us", strerror(status),
			first.gpu_counter,
			first.system_time_after - first.system_time_before))
		return;
	Check(first.system_time_before <= first.system_time_after
			&& first.system_time_after - first.system_time_before < 1000,
		true, "timestamp: system times bracket the capture within 1 ms");

	radeon_gpu_timestamp second;
	status = read_timestamp(fd, second);
	Check(status == B_OK && second.gpu_counter > first.gpu_counter, true,
		"timestamp: a second read is later: %" B_PRIu64 " ticks after",
		second.gpu_counter - first.gpu_counter);

	snooze(200000);
	radeon_gpu_timestamp last;
	status = read_timestamp(fd, last);
	if (status == B_OK && frequency != 0) {
		bigtime_t elapsed = (last.system_time_before + last.system_time_after
			- first.system_time_before - first.system_time_after) / 2;
		double measured = elapsed > 0
			? (double)(last.gpu_counter - first.gpu_counter) * 1000.0
				/ elapsed : 0;
		Check(fabs(measured - frequency) < frequency * 0.02, true,
			"timestamp: counter measured at %.0f kHz over %" B_PRId64 " us, "
			"%" B_PRIu32 " kHz reported", measured, elapsed, frequency);
	} else {
		Check(false, true, "timestamp: third TIMESTAMP: %s, frequency %"
			B_PRIu32 " kHz", strerror(status), frequency);
	}

	radeon_gpu_timestamp bad;
	memset(&bad, 0, sizeof(bad));
	bad.flags = 1;
	status = gpu_ioctl(fd, RADEON_GPU_TIMESTAMP, &bad, sizeof(bad));
	Check(status == B_BAD_VALUE, true, "timestamp: unknown flags: %s",
		strerror(status));
	status = gpu_ioctl(fd, RADEON_GPU_TIMESTAMP, &bad, sizeof(bad) - 8);
	Check(status == B_BAD_VALUE, true, "timestamp: a short length: %s",
		strerror(status));
	status = gpu_ioctl(fd, RADEON_GPU_TIMESTAMP, kKernelPointer, sizeof(bad));
	Check(status == B_BAD_ADDRESS, true, "timestamp: to a kernel address: %s",
		strerror(status));
}


// RADEON_GPU_QUERY_INFO: prints what the kernel reports and checks it
// against what it must be on Stoney.
static void
test_query_info(int fd)
{
	Step("QUERY_INFO");
	radeon_gpu_device_info info;
	memset(&info, 0, sizeof(info));
	bigtime_t start = system_time();
	status_t status = gpu_ioctl(fd, RADEON_GPU_QUERY_INFO, &info,
		sizeof(info));
	bigtime_t elapsed = system_time() - start;
	if (!Check(status == B_OK, true, "QUERY_INFO (%d bytes): %s, %" B_PRId64
			" us (brings the engine up if needed)", (int)sizeof(info),
			strerror(status), elapsed))
		return;

	Log("info: version %" B_PRIu32 ", pci 1002:%04" B_PRIx32 " rev %#"
		B_PRIx32 " at %" B_PRIu32 ":%" B_PRIu32 ":%" B_PRIu32 ".%" B_PRIu32
		", chip_rev %" B_PRIu32 ", external %#" B_PRIx32, info.version,
		info.pci_device_id, info.pci_revision, info.pci_domain, info.pci_bus,
		info.pci_device, info.pci_function, info.chip_rev,
		info.chip_external_rev);
	Log("info: VRAM %" B_PRIu64 " MB (%" B_PRIu64 " MB visible), GTT %"
		B_PRIu64 " MB, max BO %" B_PRIu64 " MB, VA [%#" B_PRIx64 ", %#"
		B_PRIx64 ") aligned %" B_PRIu32 ", clocks %" B_PRIu64 "/%" B_PRIu64
		" kHz, counter %" B_PRIu32 " kHz", info.vram_size / kMegabyte,
		info.vram_visible_size / kMegabyte, info.gtt_size / kMegabyte,
		info.max_bo_size / kMegabyte, info.va_start, info.va_end,
		info.va_alignment, info.max_engine_clock, info.max_memory_clock,
		info.gpu_counter_freq);
	Log("info: %" B_PRIu32 " SE x %" B_PRIu32 " SH, %" B_PRIu32 " CUs per "
		"SH at most, %" B_PRIu32 " active (bitmap %#" B_PRIx32 ", always on %#"
		B_PRIx32 "), RBs %" B_PRIu32 " (enabled %#" B_PRIx32
		", CC_RB_BACKEND_DISABLE %#010" B_PRIx32 "), %" B_PRIu32
		" contexts, CE RAM %" B_PRIu32 " bytes", info.num_shader_engines,
		info.num_shader_arrays_per_engine, info.max_cu_per_sh,
		info.cu_active_number, info.cu_bitmap[0][0], info.cu_ao_mask,
		info.num_rb_pipes, info.enabled_rb_pipes_mask,
		info.backend_disable[0], info.num_hw_gfx_contexts, info.ce_ram_size);
	Log("info: GB_ADDR_CONFIG %#010" B_PRIx32 ", MC_ARB_RAMCFG %#010" B_PRIx32
		", PA_SC_RASTER_CONFIG %#010" B_PRIx32 "/%#010" B_PRIx32,
		info.gb_addr_config, info.mc_arb_ramcfg, info.pa_sc_raster_config[0],
		info.pa_sc_raster_config_1[0]);
	for (int i = 0; i < 32; i += 8) {
		Log("info: GB_TILE_MODE%d-%d: %08" B_PRIx32 " %08" B_PRIx32 " %08"
			B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32 " %08"
			B_PRIx32 " %08" B_PRIx32, i, i + 7, info.gb_tile_mode[i],
			info.gb_tile_mode[i + 1], info.gb_tile_mode[i + 2],
			info.gb_tile_mode[i + 3], info.gb_tile_mode[i + 4],
			info.gb_tile_mode[i + 5], info.gb_tile_mode[i + 6],
			info.gb_tile_mode[i + 7]);
	}
	for (int i = 0; i < 16; i += 8) {
		Log("info: GB_MACROTILE_MODE%d-%d: %08" B_PRIx32 " %08" B_PRIx32
			" %08" B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32
			" %08" B_PRIx32 " %08" B_PRIx32, i, i + 7,
			info.gb_macrotile_mode[i], info.gb_macrotile_mode[i + 1],
			info.gb_macrotile_mode[i + 2], info.gb_macrotile_mode[i + 3],
			info.gb_macrotile_mode[i + 4], info.gb_macrotile_mode[i + 5],
			info.gb_macrotile_mode[i + 6], info.gb_macrotile_mode[i + 7]);
	}
	Log("info: firmware (SMU %02" B_PRIu32 ".%02" B_PRIu32 ".%02" B_PRIu32
		", %#010" B_PRIx32 "):", (info.smc_version >> 16) & 0xff,
		(info.smc_version >> 8) & 0xff, info.smc_version & 0xff,
		info.smc_version);
	log_fw("ME", info.me);
	log_fw("PFP", info.pfp);
	log_fw("CE", info.ce);
	log_fw("RLC", info.rlc);
	log_fw("MEC", info.mec);
	log_fw("SDMA", info.sdma);

	Check(info.version == RADEON_GPU_IOCTL_VERSION, true, "info: version %"
		B_PRIu32 ", expected %d", info.version, RADEON_GPU_IOCTL_VERSION);
	Check(info.pci_device_id == sInfo.pci_device_id
			&& info.va_start == sInfo.va_start && info.va_end == sInfo.va_end
			&& info.vram_size == sInfo.managed_size, true,
		"info: PCI id, VA range and VRAM size agree with GET_INFO");
	Check(info.chip_external_rev == info.chip_rev + 0x61, true,
		"info: external revision %#" B_PRIx32 " is chip_rev + 0x61 (Stoney)",
		info.chip_external_rev);
	Check(info.gtt_size == RADEON_GPU_GTT_MAX_BYTES
			&& info.max_bo_size == RADEON_GPU_BO_MAX_SIZE
			&& info.max_gtt_bo_size == RADEON_GPU_GTT_BO_MAX_SIZE
			&& info.va_alignment == kPageSize, true,
		"info: GTT limit, max VRAM and GTT BO sizes and VA alignment as the "
		"header says");

	Check(info.gb_tile_mode[8] == 0x4, true, "info: GB_TILE_MODE8 (linear "
		"aligned) %#" B_PRIx32 ", expected 0x4", info.gb_tile_mode[8]);
	Check((info.gb_addr_config & ~kGbAddrConfigRowSizeMask)
			== kStoneyGbAddrConfig, true, "info: GB_ADDR_CONFIG %#010" B_PRIx32
		" is Carrizo's golden value (row size aside), %s Mesa's %#010"
		B_PRIx32, info.gb_addr_config,
		info.gb_addr_config == kStoneyGbAddrConfig ? "exactly" : "NOT exactly",
		kStoneyGbAddrConfig);
	// The kernel, like Linux, never writes tile modes 7, 12, 17, 23 and
	// macrotile mode 7: they keep the firmware's values, while Linux (and
	// so Mesa's record) report 0 for them. Logged, not counted.
	int tileDiffers = 0;
	for (int i = 0; i < 32; i++) {
		if (info.gb_tile_mode[i] != kMesaStoneyTileModes[i]) {
			if (i != 7 && i != 12 && i != 17 && i != 23)
				tileDiffers++;
			Log("info: GB_TILE_MODE%d %#010" B_PRIx32 ", Mesa's record %#010"
				B_PRIx32, i, info.gb_tile_mode[i], kMesaStoneyTileModes[i]);
		}
	}
	for (int i = 0; i < 16; i++) {
		if (info.gb_macrotile_mode[i] != kMesaStoneyMacrotileModes[i]) {
			if (i != 7)
				tileDiffers++;
			Log("info: GB_MACROTILE_MODE%d %#010" B_PRIx32 ", Mesa's "
				"record %#010" B_PRIx32, i, info.gb_macrotile_mode[i],
				kMesaStoneyMacrotileModes[i]);
		}
	}
	Check(tileDiffers == 0, true, "info: the 43 tile mode registers the "
		"kernel sets match Mesa's Stoney record (%d differ)", tileDiffers);

	uint32 cus = 0;
	for (uint32 bitmap = info.cu_bitmap[0][0]; bitmap != 0; bitmap >>= 1)
		cus += bitmap & 1;
	Check(info.num_shader_engines == 1
			&& info.num_shader_arrays_per_engine == 1
			&& info.cu_active_number == cus && cus >= 1
			&& cus <= info.max_cu_per_sh && info.enabled_rb_pipes_mask != 0
			&& info.num_rb_pipes >= 1, true,
		"info: 1 SE with 1 SH, %" B_PRIu32 " of %" B_PRIu32 " CUs active, RB "
		"mask %#" B_PRIx32, info.cu_active_number, info.max_cu_per_sh,
		info.enabled_rb_pipes_mask);
	Check(info.num_hw_gfx_contexts == 8 && info.ce_ram_size == 32768, true,
		"info: %" B_PRIu32 " hardware contexts and %" B_PRIu32 " bytes of CE "
		"RAM (8 and 32768 expected)", info.num_hw_gfx_contexts,
		info.ce_ram_size);

	const struct {
		const char*						name;
		const radeon_gpu_fw_version&	fw;
	} firmware[] = {
		{ "ME", info.me }, { "PFP", info.pfp }, { "CE", info.ce },
		{ "RLC", info.rlc }, { "MEC", info.mec }, { "SDMA", info.sdma }
	};
	for (size_t i = 0; i < B_COUNT_OF(firmware); i++) {
		Check(firmware[i].fw.version != 0, true, "info: %s firmware version "
			"%" B_PRIu32 " is not 0", firmware[i].name,
			firmware[i].fw.version);
	}
	Check(info.smc_version != 0 && info.smc_version != 0xffffffff, true,
		"info: SMU firmware version %#010" B_PRIx32 " looks sane",
		info.smc_version);

	status = gpu_ioctl(fd, RADEON_GPU_QUERY_INFO, &info, sizeof(info) - 8);
	Check(status == B_BAD_VALUE, true, "info: QUERY_INFO with a short "
		"length: %s", strerror(status));
	status = gpu_ioctl(fd, RADEON_GPU_QUERY_INFO, kKernelPointer,
		sizeof(info));
	Check(status == B_BAD_ADDRESS, true, "info: QUERY_INFO to a kernel "
		"address: %s", strerror(status));

	Check(info.gpu_counter_freq == 100000, true, "info: GPU counter "
		"frequency %" B_PRIu32 " kHz (Linux's 100000 for Stoney)",
		info.gpu_counter_freq);
	test_timestamp(fd, info.gpu_counter_freq);
}


static int
test_query()
{
	char path[B_PATH_NAME_LENGTH];
	int fd = open_node(path, sizeof(path));
	if (fd < 0) {
		Log("FAIL: no radeon_hd render node in " RADEON_GPU_DEVICE_DIRECTORY);
		Log("1 checks, 1 failed");
		return 1;
	}
	Log("opened %s", path);

	test_info(fd);
	if (sFailed == 0)
		test_query_info(fd);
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


//	#pragma mark - --bo


static const uint64 kBoVaSlot = 2 * kMegabyte;
	// the test maps at most one BO (and a guard page) per 2 MB slot
static const int32 kBoVaSlots = 32;
static const uint32 kBoUnknownHandle = 0x7fffffff;
static const uint32 kBoPoison = 0xdeadbeef;
	// what a destination holds before a copy: "untouched" in a failure
static const uint32 kBoFirstVmid = 2;
static const uint32 kBoLastVmid = 15;
static const int kBoRepeats = 20;
static const uint32 kBoIrqFences = 100;
static const status_t kAnyError = 1;
	// copy_refused(): any error will do, the header names none
static const uint32 kVaReadWrite = RADEON_GPU_VA_READ | RADEON_GPU_VA_WRITE;


struct Bo {
	uint32	handle;		// 0: none
	uint32	domain;
	uint64	size;		// allocated size
	area_id	area;		// BO_MAP_CPU's area, or -1
	uint32*	cpu;		// where it is mapped, or NULL
};

// What the child of the --bo team-death test reports through its pipe.
struct BoChildReport {
	status_t				status;
	uint32					vmid;
	uint32					vmidsFree;
	radeon_gpu_debug_stats	stats;
};


static uint64 sVaBase;
static int sCopies;
static uint64 sCopyMinLatency = ~0ULL;
static uint64 sCopyMaxLatency = 0;


static inline uint64
va_slot(int32 slot)
{
	return sVaBase + slot * kBoVaSlot;
}


static const char*
domain_name(uint32 domain)
{
	return domain == RADEON_GPU_DOMAIN_VRAM ? "VRAM"
		: domain == RADEON_GPU_DOMAIN_GTT ? "GTT" : "?";
}


static inline uint32
pattern(uint32 seed, uint32 index)
{
	return (index * 2654435761U) ^ (seed * 0x01000193U) ^ (seed << 28);
}


// The address spaces still free, or ~0 if GET_INFO failed.
static uint32
vmids_free(int fd)
{
	radeon_gpu_info info;
	memset(&info, 0, sizeof(info));
	status_t status = gpu_ioctl(fd, RADEON_GPU_GET_INFO, &info, sizeof(info));
	Check(status == B_OK, false, "GET_INFO: %s", strerror(status));
	return status == B_OK ? info.vmids_free : ~0U;
}


// Polls until vmids_free() is "expected", for at most 3 s (a client's
// address space may be released a little after its team is gone).
static uint32
wait_vmids_free(int fd, uint32 expected, bigtime_t& waited)
{
	bigtime_t start = system_time();
	uint32 vmids;
	while ((vmids = vmids_free(fd)) != expected && vmids != ~0U
		&& system_time() - start < 3000000) {
		snooze(10000);
	}
	waited = system_time() - start;
	return vmids;
}


static status_t
bo_create_raw(int fd, uint64 size, uint64 alignment, uint32 domain,
	uint32 flags, radeon_gpu_bo_create& request)
{
	memset(&request, 0, sizeof(request));
	request.size = size;
	request.alignment = alignment;
	request.domain = domain;
	request.flags = flags;
	return gpu_ioctl(fd, RADEON_GPU_BO_CREATE, &request, sizeof(request));
}


static status_t
bo_free_raw(int fd, uint32 handle)
{
	radeon_gpu_bo_free request = { handle };
	return gpu_ioctl(fd, RADEON_GPU_BO_FREE, &request, sizeof(request));
}


// Creates a BO and checks the result; logs only failures.
static bool
bo_create(int fd, uint64 size, uint64 alignment, uint32 domain, Bo& bo,
	const char* what)
{
	memset(&bo, 0, sizeof(bo));
	bo.area = -1;

	radeon_gpu_bo_create request;
	status_t status = bo_create_raw(fd, size, alignment, domain, 0, request);
	if (!Check(status == B_OK, false, "%s: BO_CREATE %s, %" B_PRIu64
			" bytes, alignment %" B_PRIu64 " KB: %s", what,
			domain_name(domain), size, alignment / kKilobyte,
			strerror(status))) {
		return false;
	}
	Check(request.handle != 0, false, "%s: BO_CREATE returned handle 0",
		what);
	Check(request.allocated_size == round_up(size, kPageSize), false,
		"%s: BO_CREATE of %" B_PRIu64 " bytes allocated %" B_PRIu64
		", expected %" B_PRIu64, what, size, request.allocated_size,
		round_up(size, kPageSize));

	bo.handle = request.handle;
	bo.domain = domain;
	bo.size = request.allocated_size;
	return true;
}


// Frees the BO and checks that its CPU mapping went with it.
static void
bo_free(int fd, Bo& bo, const char* what)
{
	if (bo.handle == 0)
		return;
	status_t status = bo_free_raw(fd, bo.handle);
	Check(status == B_OK, false, "%s: BO_FREE handle %" B_PRIu32 ": %s",
		what, bo.handle, strerror(status));
	if (status == B_OK && bo.area >= 0) {
		area_info info;
		Check(get_area_info(bo.area, &info) != B_OK, true, "%s: area %"
			B_PRId32 " of BO_MAP_CPU is gone after BO_FREE", what, bo.area);
	}
	bo.handle = 0;
	bo.area = -1;
	bo.cpu = NULL;
}


static status_t
bo_map_cpu_raw(int fd, uint32 handle, radeon_gpu_bo_map_cpu& request)
{
	memset(&request, 0, sizeof(request));
	request.handle = handle;
	return gpu_ioctl(fd, RADEON_GPU_BO_MAP_CPU, &request, sizeof(request));
}


// Maps the BO into this team and checks the area; logs only failures.
static bool
bo_map_cpu(int fd, Bo& bo, const char* what)
{
	radeon_gpu_bo_map_cpu request;
	status_t status = bo_map_cpu_raw(fd, bo.handle, request);
	if (!Check(status == B_OK, false, "%s: BO_MAP_CPU of the %" B_PRIu64
			" KB %s BO: %s", what, bo.size / kKilobyte, domain_name(bo.domain),
			strerror(status))) {
		return false;
	}

	area_info info;
	memset(&info, 0, sizeof(info));
	status_t areaStatus = get_area_info(request.area, &info);
	if (!Check(areaStatus == B_OK && info.team == getpid()
			&& (addr_t)info.address == request.address
			&& info.size >= bo.size && request.size == bo.size
			&& (info.protection & (B_READ_AREA | B_WRITE_AREA))
				== (B_READ_AREA | B_WRITE_AREA), false,
			"%s: BO_MAP_CPU area %" B_PRId32 " (%s): team %" B_PRId32
			" (ours %" B_PRId32 "), address %p (returned %#" B_PRIx64 "), "
			"area size %" B_PRIu64 ", returned size %" B_PRIu64 " (BO %"
			B_PRIu64 "), protection %#" B_PRIx32, what, request.area,
			strerror(areaStatus), info.team, (team_id)getpid(), info.address,
			request.address, (uint64)info.size, request.size, bo.size,
			info.protection)) {
		return false;
	}

	bo.area = request.area;
	bo.cpu = (uint32*)(addr_t)request.address;
	return true;
}


static status_t
va_map(int fd, uint32 handle, uint32 flags, uint64 va, uint64 offset,
	uint64 size)
{
	radeon_gpu_va_map request;
	memset(&request, 0, sizeof(request));
	request.handle = handle;
	request.flags = flags;
	request.va = va;
	request.offset = offset;
	request.size = size;
	return gpu_ioctl(fd, RADEON_GPU_VA_MAP, &request, sizeof(request));
}


static status_t
va_unmap(int fd, uint64 va, uint64 size)
{
	radeon_gpu_va_unmap request;
	memset(&request, 0, sizeof(request));
	request.va = va;
	request.size = size;
	return gpu_ioctl(fd, RADEON_GPU_VA_UNMAP, &request, sizeof(request));
}


// Runs RADEON_GPU_DEBUG_COPY_TEST. Returns the ioctl's status, or the
// request's if the ioctl went through.
static status_t
copy_test(int fd, uint64 src, uint64 dst, uint64 size,
	radeon_gpu_debug_copy_test& request)
{
	memset(&request, 0, sizeof(request));
	request.src = src;
	request.dst = dst;
	request.size = size;
	status_t status = gpu_ioctl(fd, RADEON_GPU_DEBUG_COPY_TEST, &request,
		sizeof(request));
	if (status == B_OK)
		status = request.status;
	return status;
}


static void
poison(const Bo& bo, uint64 offset, uint64 size)
{
	for (uint64 i = offset / 4; i < (offset + size) / 4; i++)
		bo.cpu[i] = kBoPoison;
}


// Counts the dwords of [offset, offset + size) of the BO that are no
// longer poison.
static uint32
not_poison(const Bo& bo, uint64 offset, uint64 size)
{
	uint32 count = 0;
	for (uint64 i = offset / 4; i < (offset + size) / 4; i++) {
		if (bo.cpu[i] != kBoPoison)
			count++;
	}
	return count;
}


// Fills [srcOffset, srcOffset + size) of src with a pattern through the
// CPU, poisons dst (and the page after the copy, if dst has one), has the
// GPU copy srcVa to dstVa (which must map src at srcOffset and dst at 0),
// and checks every dword on the CPU. "vmid" is the client's VMID: if 0, it
// is set from this copy, else checked against it.
static bool
copy_check(int fd, const Bo& src, uint64 srcOffset, uint64 srcVa,
	const Bo& dst, uint64 dstVa, uint64 size, uint32 seed, uint32& vmid,
	bool verbose, const char* what)
{
	uint32 count = size / 4;
	uint32* in = src.cpu + srcOffset / 4;
	for (uint32 i = 0; i < count; i++)
		in[i] = pattern(seed, i);
	uint64 guard = dst.size >= size + kPageSize ? kPageSize : 0;
	poison(dst, 0, size + guard);
	__sync_synchronize();
		// drains the write-combining buffers of VRAM mappings

	radeon_gpu_debug_copy_test request;
	status_t status = copy_test(fd, srcVa, dstVa, size, request);
	if (!Check(status == B_OK, true, "%s: COPY_TEST %#" B_PRIx64 " -> %#"
			B_PRIx64 ", %" B_PRIu64 " KB: %s (latency %" B_PRIu64 " us, vmid %"
			B_PRIu32 ")", what, srcVa, dstVa, size / kKilobyte,
			strerror(status), request.latency_us, request.vmid)) {
		return false;
	}

	uint32 wrong = 0;
	uint32 first = 0;
	for (uint32 i = 0; i < count; i++) {
		if (dst.cpu[i] != pattern(seed, i) && wrong++ == 0)
			first = i;
	}
	uint32 pastEnd = not_poison(dst, size, guard);

	char detail[160] = "";
	if (wrong > 0) {
		snprintf(detail, sizeof(detail), " (first at byte %#" B_PRIx32 ": %#"
			B_PRIx32 ", expected %#" B_PRIx32 "%s)", first * 4,
			dst.cpu[first], pattern(seed, first),
			dst.cpu[first] == kBoPoison ? ", not written" : "");
	}

	if (vmid == 0) {
		vmid = request.vmid;
		Check(vmid >= kBoFirstVmid && vmid <= kBoLastVmid, true, "%s: the "
			"client's vmid is %" B_PRIu32 " (%" B_PRIu32 "..%" B_PRIu32
			" expected)", what, vmid, kBoFirstVmid, kBoLastVmid);
	}

	sCopies++;
	if (request.latency_us < sCopyMinLatency)
		sCopyMinLatency = request.latency_us;
	if (request.latency_us > sCopyMaxLatency)
		sCopyMaxLatency = request.latency_us;

	return Check(wrong == 0 && pastEnd == 0 && request.vmid == vmid, verbose,
		"%s: %" B_PRIu64 " KB %s -> %s in %" B_PRIu64 " us, vmid %" B_PRIu32
		" (client's %" B_PRIu32 "): %" B_PRIu32 " of %" B_PRIu32 " dwords "
		"wrong%s, %" B_PRIu32 " written past the end", what,
		size / kKilobyte, domain_name(src.domain), domain_name(dst.domain),
		request.latency_us, request.vmid, vmid, wrong, count, detail,
		pastEnd);
}


// Checks that a copy fails with "expected" (or any error, for kAnyError)
// and does not write [dstOffset, ...) of dst, if given.
static void
copy_refused(int fd, uint64 srcVa, uint64 dstVa, uint64 size,
	status_t expected, const Bo* dst, uint64 dstOffset, const char* what)
{
	uint64 watched = 0;
	if (dst != NULL) {
		watched = size > kPageSize ? size : kPageSize;
		if (watched > dst->size - dstOffset)
			watched = dst->size - dstOffset;
		poison(*dst, dstOffset, watched);
	}

	radeon_gpu_debug_copy_test request;
	status_t status = copy_test(fd, srcVa, dstVa, size, request);
	uint32 written = dst != NULL ? not_poison(*dst, dstOffset, watched) : 0;
	Check((expected == kAnyError ? status != B_OK : status == expected)
			&& written == 0, true, "COPY_TEST %s (%#" B_PRIx64 " -> %#"
		B_PRIx64 ", %" B_PRIu64 " bytes) fails: %s (expected %s), %" B_PRIu32
		" dwords of the destination written", what, srcVa, dstVa, size,
		strerror(status), expected == kAnyError ? "an error"
			: strerror(expected), written);
}


static void
check_bo_stats(int fd, const radeon_gpu_debug_stats& base, const char* what)
{
	radeon_gpu_debug_stats stats;
	if (get_stats(fd, stats) != B_OK)
		return;
	print_stats(what, stats);
	Check(stats.free_bytes == base.free_bytes
			&& stats.allocations == base.allocations
			&& stats.client_allocations == base.client_allocations, true,
		"%s: %" B_PRIu64 " KB free, %" B_PRIu32 " allocations (%" B_PRIu32
		" of this descriptor), as at the start", what,
		stats.free_bytes / kKilobyte, stats.allocations,
		stats.client_allocations);
}


static bool
same_totals(const radeon_gpu_debug_stats& a, const radeon_gpu_debug_stats& b)
{
	return a.allocations == b.allocations
		&& a.client_allocations == b.client_allocations
		&& a.clients == b.clients && a.free_bytes == b.free_bytes
		&& a.largest_free == b.largest_free;
}


static bool
test_bo_info(int fd)
{
	Step("GET_INFO");
	test_info(fd);
	if (sFailed > 0)
		return false;

	Log("info: GPU VA range [%#" B_PRIx64 ", %#" B_PRIx64 ") (%" B_PRIu64
		" MB), %" B_PRIu32 " address spaces free", sInfo.va_start,
		sInfo.va_end, (sInfo.va_end - sInfo.va_start) / kMegabyte,
		sInfo.vmids_free);
	sVaBase = round_up(sInfo.va_start, kBoVaSlot);
	bool ok = Check(sInfo.va_start < sInfo.va_end
			&& sInfo.va_start % kPageSize == 0
			&& sInfo.va_end % kPageSize == 0, true,
		"info: VA range is page aligned and not empty");
	ok &= Check(sVaBase >= sInfo.va_start
			&& sInfo.va_end >= sVaBase + kBoVaSlots * kBoVaSlot, true,
		"info: VA range holds the test's %" B_PRId32 " MB from %#" B_PRIx64,
		kBoVaSlots * (int32)(kBoVaSlot / kMegabyte), sVaBase);
	ok &= Check(sInfo.vmids_free >= 1 && sInfo.vmids_free <= 14, true,
		"info: %" B_PRIu32 " address spaces free (1..14 expected)",
		sInfo.vmids_free);
	return ok;
}


static void
test_bo_bad_pointers(int fd)
{
	static const struct {
		uint32		op;
		const char*	name;
	} kOps[] = {
		{ RADEON_GPU_BO_CREATE, "BO_CREATE" },
		{ RADEON_GPU_BO_FREE, "BO_FREE" },
		{ RADEON_GPU_BO_MAP_CPU, "BO_MAP_CPU" },
		{ RADEON_GPU_VA_MAP, "VA_MAP" },
		{ RADEON_GPU_VA_UNMAP, "VA_UNMAP" },
		{ RADEON_GPU_DEBUG_COPY_TEST, "COPY_TEST" },
	};
	static const size_t kSizes[] = {
		sizeof(radeon_gpu_bo_create), sizeof(radeon_gpu_bo_free),
		sizeof(radeon_gpu_bo_map_cpu), sizeof(radeon_gpu_va_map),
		sizeof(radeon_gpu_va_unmap), sizeof(radeon_gpu_debug_copy_test),
	};

	Step("new ioctls with NULL and kernel pointers");
	int failedBefore = sFailed;
	for (size_t i = 0; i < B_COUNT_OF(kOps); i++) {
		status_t status = gpu_ioctl(fd, kOps[i].op, NULL, kSizes[i]);
		Check(status != B_OK, false, "%s with a NULL pointer: %s",
			kOps[i].name, strerror(status));
		status = gpu_ioctl(fd, kOps[i].op, kKernelPointer, kSizes[i]);
		Check(status != B_OK, false, "%s with a kernel pointer: %s",
			kOps[i].name, strerror(status));
	}
	Check(sFailed == failedBefore, true, "the %d new ioctls fail with NULL "
		"and kernel pointers", (int)B_COUNT_OF(kOps));
}


static void
test_bo_create(int fd, const radeon_gpu_debug_stats& base)
{
	static const struct {
		uint64	size;
		uint64	alignment;
		uint32	domain;
	} kBos[] = {
		{ 4 * kKilobyte, 0, RADEON_GPU_DOMAIN_VRAM },
		{ 1000, 0, RADEON_GPU_DOMAIN_VRAM },
		{ 12 * kKilobyte + 1, 64 * kKilobyte, RADEON_GPU_DOMAIN_VRAM },
		{ 4 * kMegabyte, kMegabyte, RADEON_GPU_DOMAIN_VRAM },
		{ 4 * kKilobyte, 0, RADEON_GPU_DOMAIN_GTT },
		{ 5000, 0, RADEON_GPU_DOMAIN_GTT },
		{ 4 * kMegabyte, 0, RADEON_GPU_DOMAIN_GTT },
		{ 64 * kKilobyte, kMegabyte, RADEON_GPU_DOMAIN_GTT },
			// the alignment does not apply to GTT
		{ RADEON_GPU_BO_MAX_SIZE, 0, RADEON_GPU_DOMAIN_GTT },
	};
	static const int32 kCount = B_COUNT_OF(kBos);

	Step("BO_CREATE of %" B_PRId32 " BOs", kCount);
	Bo bos[kCount];
	uint64 vramBytes = 0;
	int32 created = 0;
	int32 vramCount = 0;
	int failedBefore = sFailed;
	for (int32 i = 0; i < kCount; i++) {
		char what[32];
		snprintf(what, sizeof(what), "BO %" B_PRId32, i + 1);
		if (!bo_create(fd, kBos[i].size, kBos[i].alignment, kBos[i].domain,
				bos[i], what)) {
			continue;
		}
		created++;
		if (kBos[i].domain == RADEON_GPU_DOMAIN_VRAM) {
			vramBytes += bos[i].size;
			vramCount++;
		}
		for (int32 j = 0; j < i; j++) {
			Check(bos[j].handle != bos[i].handle, false, "handle %" B_PRIu32
				" returned twice", bos[i].handle);
		}
	}
	Check(sFailed == failedBefore, true, "BO_CREATE: %" B_PRId32 " BOs in "
		"VRAM and GTT, 1000 bytes to 64 MB: sizes rounded up to 4 KB, handles "
		"unique and not 0", created);

	radeon_gpu_debug_stats stats;
	if (get_stats(fd, stats) == B_OK) {
		print_stats("BOs created", stats);
		Check(stats.free_bytes == base.free_bytes - vramBytes, true,
			"BOs created: %" B_PRIu64 " KB free, expected %" B_PRIu64 " KB "
			"(the %" B_PRId32 " VRAM BOs take %" B_PRIu64 " KB of the "
			"carve-out, the GTT BOs none)", stats.free_bytes / kKilobyte,
			(base.free_bytes - vramBytes) / kKilobyte, vramCount,
			vramBytes / kKilobyte);
		Log("BOs created: %" B_PRIu32 " new allocations of this descriptor "
			"for %" B_PRId32 " VRAM and %" B_PRId32 " GTT BOs",
			stats.client_allocations - base.client_allocations, vramCount,
			created - vramCount);
	}

	static const struct {
		uint64		size;
		uint64		alignment;
		uint32		domain;
		uint32		flags;
		const char*	what;
	} kBad[] = {
		{ 0, 0, RADEON_GPU_DOMAIN_VRAM, 0, "of size 0" },
		{ RADEON_GPU_GTT_BO_MAX_SIZE + 1, 0, RADEON_GPU_DOMAIN_GTT, 0,
			"of 256 MB + 1 byte in GTT" },
		{ RADEON_GPU_BO_MAX_SIZE + kPageSize, 0, RADEON_GPU_DOMAIN_VRAM, 0,
			"of 64 MB + 4 KB in VRAM" },
		{ ~0ULL - 100, 0, RADEON_GPU_DOMAIN_GTT, 0, "of 2^64 - 101 bytes" },
		{ kPageSize, 0, 0, 0, "with domain 0" },
		{ kPageSize, 0, RADEON_GPU_DOMAIN_VRAM | RADEON_GPU_DOMAIN_GTT, 0,
			"with both domains" },
		{ kPageSize, 0, 0x4, 0, "with domain 4" },
		{ kPageSize, 0, RADEON_GPU_DOMAIN_VRAM, 1, "with flags 1" },
		{ kPageSize, 0, RADEON_GPU_DOMAIN_GTT, 0x80000000,
			"with flags 0x80000000" },
		{ kPageSize, 3, RADEON_GPU_DOMAIN_VRAM, 0, "with alignment 3" },
		{ kPageSize, 32 * kMegabyte, RADEON_GPU_DOMAIN_VRAM, 0,
			"with alignment 32 MB" },
	};
	Step("BO_CREATE with bad arguments");
	for (size_t i = 0; i < B_COUNT_OF(kBad); i++) {
		radeon_gpu_bo_create request;
		status_t status = bo_create_raw(fd, kBad[i].size, kBad[i].alignment,
			kBad[i].domain, kBad[i].flags, request);
		Check(status != B_OK, true, "BO_CREATE %s fails (%s)", kBad[i].what,
			strerror(status));
		if (status == B_OK)
			bo_free_raw(fd, request.handle);
	}

	// The per-client GTT limit would refuse it with B_NO_MEMORY anyway: this
	// is the BO size check itself.
	{
		radeon_gpu_bo_create request;
		status_t status = bo_create_raw(fd, RADEON_GPU_GTT_BO_MAX_SIZE + 1, 0,
			RADEON_GPU_DOMAIN_GTT, 0, request);
		Check(status == B_BAD_VALUE, true, "BO_CREATE of 256 MB + 1 byte in "
			"GTT is refused as too large: %s", strerror(status));
		if (status == B_OK)
			bo_free_raw(fd, request.handle);
	}

	// a valid request, with the wrong length
	static const ssize_t kLengthDelta[] = { -8, 8 };
	for (size_t i = 0; i < B_COUNT_OF(kLengthDelta); i++) {
		union {
			radeon_gpu_bo_create	request;
			uint8					bytes[sizeof(radeon_gpu_bo_create) + 8];
		} buffer;
		memset(&buffer, 0, sizeof(buffer));
		buffer.request.size = kPageSize;
		buffer.request.domain = RADEON_GPU_DOMAIN_GTT;
		size_t length = sizeof(radeon_gpu_bo_create) + kLengthDelta[i];
		status_t status = gpu_ioctl(fd, RADEON_GPU_BO_CREATE, &buffer, length);
		Check(status != B_OK, true, "BO_CREATE with length %d instead of %d "
			"fails (%s)", (int)length, (int)sizeof(radeon_gpu_bo_create),
			strerror(status));
		if (status == B_OK && buffer.request.handle != 0)
			bo_free_raw(fd, buffer.request.handle);
	}

	Step("BO_FREE of bad handles");
	status_t status = bo_free_raw(fd, 0);
	Check(status != B_OK, true, "BO_FREE of handle 0 fails (%s)",
		strerror(status));
	status = bo_free_raw(fd, kBoUnknownHandle);
	Check(status != B_OK, true, "BO_FREE of an unknown handle fails (%s)",
		strerror(status));

	Step("BO_FREE of the BOs");
	uint32 freedHandle = 0;
	for (int32 i = 0; i < kCount; i++) {
		if (freedHandle == 0)
			freedHandle = bos[i].handle;
		bo_free(fd, bos[i], "BO_CREATE test");
	}
	if (freedHandle != 0) {
		status = bo_free_raw(fd, freedHandle);
		Check(status != B_OK, true, "second BO_FREE of a handle fails (%s)",
			strerror(status));
	}
	check_bo_stats(fd, base, "BOs freed");
}


static void
test_bo_cpu(int fd)
{
	static const struct {
		uint64	size;
		uint32	domain;
	} kMaps[] = {
		{ 4 * kKilobyte, RADEON_GPU_DOMAIN_VRAM },
		{ 4 * kMegabyte, RADEON_GPU_DOMAIN_VRAM },
		{ 4 * kKilobyte, RADEON_GPU_DOMAIN_GTT },
		{ 4 * kMegabyte, RADEON_GPU_DOMAIN_GTT },
	};

	for (size_t i = 0; i < B_COUNT_OF(kMaps); i++) {
		char what[64];
		snprintf(what, sizeof(what), "BO_MAP_CPU of %" B_PRIu64 " KB %s",
			kMaps[i].size / kKilobyte, domain_name(kMaps[i].domain));
		Step("%s", what);

		Bo bo;
		if (!bo_create(fd, kMaps[i].size, 0, kMaps[i].domain, bo, what))
			continue;
		if (bo_map_cpu(fd, bo, what)) {
			uint32 count = bo.size / 4;
			uint32 nonZero = 0;
			for (uint32 j = 0; j < count; j++) {
				if (bo.cpu[j] != 0)
					nonZero++;
			}
			for (uint32 j = 0; j < count; j++)
				bo.cpu[j] = pattern(i + 1, j);
			uint32 wrong = 0;
			for (uint32 j = 0; j < count; j++) {
				if (bo.cpu[j] != pattern(i + 1, j))
					wrong++;
			}

			radeon_gpu_bo_map_cpu again;
			status_t status = bo_map_cpu_raw(fd, bo.handle, again);
			Check(nonZero == 0 && wrong == 0 && status == B_OK
					&& again.area == bo.area
					&& again.address == (addr_t)bo.cpu, true,
				"%s: area %" B_PRId32 " at %p, %" B_PRIu32 " of %" B_PRIu32
				" dwords not zeroed, %" B_PRIu32 " read back wrong; second "
				"call: %s, area %" B_PRId32 " at %#" B_PRIx64, what, bo.area,
				(void*)bo.cpu, nonZero, count, wrong, strerror(status), again.area,
				again.address);
		}
		bo_free(fd, bo, what);
	}

	radeon_gpu_bo_map_cpu request;
	status_t status = bo_map_cpu_raw(fd, kBoUnknownHandle, request);
	Check(status != B_OK, true, "BO_MAP_CPU of an unknown handle fails (%s)",
		strerror(status));
}


// The second client: maps its own BOs at the VAs where the first has C and
// D, copies between them, and must neither touch D nor reach the first's
// BOs by handle.
static void
test_bo_second_client(int fd, const char* path, uint32 startVmids,
	uint32 vmid, Bo* firstBos, int32 firstCount, Bo& d)
{
	radeon_gpu_debug_stats before;
	if (get_stats(fd, before) != B_OK)
		return;

	Step("second client: open, BOs, VA_MAP, COPY_TEST");
	int fd2 = open(path, O_RDWR | O_CLOEXEC);
	if (!Check(fd2 >= 0, true, "second open of %s (%s)", path,
			fd2 >= 0 ? "ok" : strerror(errno))) {
		return;
	}

	Bo f, g;
	memset(&f, 0, sizeof(f));
	memset(&g, 0, sizeof(g));
	f.area = g.area = -1;
	bool ok = bo_create(fd2, 64 * kKilobyte, 0, RADEON_GPU_DOMAIN_GTT, f,
			"second client")
		&& bo_create(fd2, 64 * kKilobyte, 0, RADEON_GPU_DOMAIN_GTT, g,
			"second client")
		&& bo_map_cpu(fd2, f, "second client")
		&& bo_map_cpu(fd2, g, "second client");
	if (ok) {
		status_t status = va_map(fd2, f.handle, kVaReadWrite, va_slot(2), 0,
			f.size);
		ok = Check(status == B_OK, true, "second client: VA_MAP at %#" B_PRIx64
			", where the first client has C: %s", va_slot(2),
			strerror(status));
		status = va_map(fd2, g.handle, kVaReadWrite, va_slot(3), 0, g.size);
		ok &= Check(status == B_OK, true, "second client: VA_MAP at %#"
			B_PRIx64 ", where the first client has D: %s", va_slot(3),
			strerror(status));
	}
	if (ok) {
		poison(d, 0, 128 * kKilobyte);
		uint32 vmid2 = 0;
		copy_check(fd2, f, 0, va_slot(2), g, va_slot(3), 64 * kKilobyte, 100,
			vmid2, true, "second client");
		Check(vmid2 != vmid, true, "second client: vmid %" B_PRIu32
			", the first's is %" B_PRIu32, vmid2, vmid);
		uint32 written = not_poison(d, 0, 128 * kKilobyte);
		Check(written == 0, true, "second client's copy to its VA %#" B_PRIx64
			" left the first client's D there alone (%" B_PRIu32 " dwords "
			"written)", va_slot(3), written);
		uint32 vmids = vmids_free(fd);
		Check(vmids == startVmids - 2, true, "two clients with mappings: %"
			B_PRIu32 " address spaces free (%" B_PRIu32 " expected)", vmids,
			startVmids - 2);
	}

	// Handles are per descriptor: one of the second's must not work on the
	// first (pick one the first does not also have).
	uint32 foreign = 0;
	for (int32 k = 0; k < 2 && foreign == 0; k++) {
		uint32 handle = k == 0 ? f.handle : g.handle;
		bool taken = handle == 0;
		for (int32 i = 0; i < firstCount; i++)
			taken |= firstBos[i].handle == handle;
		if (!taken)
			foreign = handle;
	}
	if (foreign != 0) {
		radeon_gpu_bo_map_cpu mapRequest;
		status_t mapStatus = bo_map_cpu_raw(fd, foreign, mapRequest);
		status_t vaStatus = va_map(fd, foreign, kVaReadWrite, va_slot(8), 0,
			kPageSize);
		if (vaStatus == B_OK)
			va_unmap(fd, va_slot(8), kPageSize);
		status_t freeStatus = bo_free_raw(fd, foreign);
		Check(mapStatus != B_OK && vaStatus != B_OK && freeStatus != B_OK,
			true, "the second client's handle %" B_PRIu32 " on the first "
			"descriptor: BO_MAP_CPU %s, VA_MAP %s, BO_FREE %s (all must fail)",
			foreign, strerror(mapStatus), strerror(vaStatus),
			strerror(freeStatus));
	}
	status_t status = va_unmap(fd2, va_slot(0), kMegabyte);
	Check(status == B_ENTRY_NOT_FOUND, true, "second client: VA_UNMAP of the "
		"first client's mapping of A fails (%s)", strerror(status));

	Step("second client: close");
	area_id areas[2] = { f.area, g.area };
	close(fd2);
	for (int32 i = 0; i < 2; i++) {
		area_info info;
		if (areas[i] >= 0) {
			Check(get_area_info(areas[i], &info) != B_OK, true, "second "
				"client closed: its BO_MAP_CPU area %" B_PRId32 " is gone",
				areas[i]);
		}
	}
	bigtime_t waited;
	uint32 vmids = wait_vmids_free(fd, startVmids - 1, waited);
	Check(vmids == startVmids - 1, true, "second client closed: %" B_PRIu32
		" address spaces free (%" B_PRIu32 " expected, after %" B_PRId64
		" ms)", vmids, startVmids - 1, waited / 1000);
	radeon_gpu_debug_stats after;
	if (get_stats(fd, after) == B_OK) {
		print_stats("second client closed", after);
		Check(same_totals(before, after), true, "second client closed: the "
			"statistics are as before it opened");
	}
}


static void
test_bo_gpu(int fd, const char* path, uint32 startVmids)
{
	enum { A, B, C, D, E, kBoCount };
	static const struct {
		uint64		size;
		uint32		domain;
		const char*	name;
	} kBos[kBoCount] = {
		{ kMegabyte, RADEON_GPU_DOMAIN_VRAM, "A" },
		{ kMegabyte, RADEON_GPU_DOMAIN_VRAM, "B" },
		{ kMegabyte, RADEON_GPU_DOMAIN_GTT, "C" },
		{ kMegabyte, RADEON_GPU_DOMAIN_GTT, "D" },
		{ 64 * kKilobyte, RADEON_GPU_DOMAIN_GTT, "E" },
	};

	Step("BO_CREATE and BO_MAP_CPU of A, B (VRAM), C, D, E (GTT)");
	Bo bos[kBoCount];
	memset(bos, 0, sizeof(bos));
	bool ok = true;
	for (int32 i = 0; i < kBoCount && ok; i++) {
		ok = bo_create(fd, kBos[i].size, 0, kBos[i].domain, bos[i],
				kBos[i].name)
			&& bo_map_cpu(fd, bos[i], kBos[i].name);
	}
	if (!Check(ok, true, "BOs A to E created and mapped on the CPU")) {
		for (int32 i = 0; i < kBoCount; i++)
			bo_free(fd, bos[i], kBos[i].name);
		return;
	}
	Bo& a = bos[A];
	Bo& b = bos[B];
	Bo& c = bos[C];
	Bo& d = bos[D];
	Bo& e = bos[E];

	// --- VA_MAP

	static const uint64 k64K = 64 * kKilobyte;
	const struct {
		const Bo*	bo;
		int32		slot;
		uint32		flags;
		uint64		offset;
		uint64		size;
		const char*	what;
	} kMaps[] = {
		{ &a, 0, kVaReadWrite, 0, kMegabyte, "A (VRAM)" },
		{ &b, 1, kVaReadWrite, 0, kMegabyte, "B (VRAM)" },
		{ &c, 2, kVaReadWrite, 0, kMegabyte, "C (GTT)" },
		{ &d, 3, kVaReadWrite, 0, kMegabyte, "D (GTT)" },
		{ &a, 4, RADEON_GPU_VA_READ, 0, kMegabyte, "A again, read-only" },
		{ &c, 5, RADEON_GPU_VA_READ, k64K, k64K,
			"64 KB of C from offset 64 KB, read-only" },
	};
	Step("VA_MAP of A, B, C, D, A again, part of C");
	for (size_t i = 0; i < B_COUNT_OF(kMaps); i++) {
		status_t status = va_map(fd, kMaps[i].bo->handle, kMaps[i].flags,
			va_slot(kMaps[i].slot), kMaps[i].offset, kMaps[i].size);
		ok &= Check(status == B_OK, true, "VA_MAP %s at %#" B_PRIx64 ": %s",
			kMaps[i].what, va_slot(kMaps[i].slot), strerror(status));
	}
	uint32 vmids = vmids_free(fd);
	Check(vmids == startVmids - 1, true, "after the first VA_MAP: %" B_PRIu32
		" address spaces free (%" B_PRIu32 " expected)", vmids,
		startVmids - 1);

	const uint64 bad = va_slot(8);
	const uint64 topPage = ~0ULL & ~(kPageSize - 1);
	const uint64 belowStart = sInfo.va_start >= kPageSize
		? sInfo.va_start - kPageSize : topPage;
	const struct {
		uint32		handle;
		uint32		flags;
		uint64		va;
		uint64		offset;
		uint64		size;
		bool		overlap;
		const char*	what;
	} kBadMaps[] = {
		{ e.handle, kVaReadWrite, bad + 0x800, 0, k64K, false,
			"at an unaligned VA" },
		{ e.handle, kVaReadWrite, bad, 0x800, 32 * kKilobyte, false,
			"at an unaligned offset" },
		{ e.handle, kVaReadWrite, bad, 0, 0x1800, false,
			"of an unaligned size" },
		{ e.handle, kVaReadWrite, bad, 0, 0, false, "of size 0" },
		{ e.handle, kVaReadWrite, bad, 32 * kKilobyte, k64K, false,
			"with offset + size beyond the BO" },
		{ e.handle, kVaReadWrite, bad, k64K, kPageSize, false,
			"at the BO's end" },
		{ e.handle, kVaReadWrite, bad, topPage, kPageSize, false,
			"at offset 2^64 - 4 KB" },
		{ e.handle, kVaReadWrite, bad, kPageSize, topPage, false,
			"of size 2^64 - 4 KB" },
		{ e.handle, kVaReadWrite, sInfo.va_end, 0, kPageSize, false,
			"at va_end" },
		{ e.handle, kVaReadWrite, sInfo.va_end - kPageSize, 0, 8 * kKilobyte,
			false, "across va_end" },
		{ e.handle, kVaReadWrite, belowStart, 0, kPageSize, false,
			"below va_start" },
		{ e.handle, kVaReadWrite, topPage, 0, 8 * kKilobyte, false,
			"wrapping around 2^64" },
		{ e.handle, 0, bad, 0, kPageSize, false, "with flags 0" },
		{ e.handle, RADEON_GPU_VA_WRITE, bad, 0, kPageSize, false,
			"with WRITE but not READ" },
		{ 0, kVaReadWrite, bad, 0, kPageSize, false, "of handle 0" },
		{ kBoUnknownHandle, kVaReadWrite, bad, 0, kPageSize, false,
			"of an unknown handle" },
		{ e.handle, RADEON_GPU_VA_READ, va_slot(0), 0, kPageSize, true,
			"at A's VA" },
		{ e.handle, RADEON_GPU_VA_READ, va_slot(0) + 512 * kKilobyte, 0, k64K,
			true, "inside A's mapping" },
		{ e.handle, RADEON_GPU_VA_READ, va_slot(1) - 32 * kKilobyte, 0, k64K,
			true, "across the start of B's mapping" },
	};
	Step("VA_MAP with bad arguments");
	for (size_t i = 0; i < B_COUNT_OF(kBadMaps); i++) {
		status_t status = va_map(fd, kBadMaps[i].handle, kBadMaps[i].flags,
			kBadMaps[i].va, kBadMaps[i].offset, kBadMaps[i].size);
		Check(kBadMaps[i].overlap
				? status == B_BAD_VALUE || status == B_BUSY : status != B_OK,
			true, "VA_MAP %s (va %#" B_PRIx64 ", offset %#" B_PRIx64 ", size %#"
			B_PRIx64 ", flags %#" B_PRIx32 ") fails (%s)", kBadMaps[i].what,
			kBadMaps[i].va, kBadMaps[i].offset, kBadMaps[i].size,
			kBadMaps[i].flags, strerror(status));
		if (status == B_OK)
			va_unmap(fd, kBadMaps[i].va, kBadMaps[i].size);
	}

	// None of them may have left anything behind at the bad VA.
	status_t status = va_map(fd, e.handle, kVaReadWrite, bad, 0, e.size);
	Check(status == B_OK, true, "VA_MAP of E at %#" B_PRIx64 " after the bad "
		"ones: %s", bad, strerror(status));

	static const struct {
		int32		slot;
		uint64		offset;
		uint64		size;
		const char*	what;
	} kBadUnmaps[] = {
		{ 6, 0, kPageSize, "of a range never mapped" },
		{ 0, 0, 512 * kKilobyte, "of half of A's mapping" },
		{ 0, kPageSize, kMegabyte - kPageSize, "of A's mapping but its first "
			"page" },
	};
	Step("VA_UNMAP with bad arguments");
	for (size_t i = 0; i < B_COUNT_OF(kBadUnmaps); i++) {
		status = va_unmap(fd, va_slot(kBadUnmaps[i].slot) + kBadUnmaps[i].offset,
			kBadUnmaps[i].size);
		Check(status == B_ENTRY_NOT_FOUND, true, "VA_UNMAP %s fails (%s)",
			kBadUnmaps[i].what, strerror(status));
	}
	status = va_unmap(fd, bad, e.size);
	Check(status == B_OK, true, "VA_UNMAP of E: %s", strerror(status));
	status = va_unmap(fd, bad, e.size);
	Check(status == B_ENTRY_NOT_FOUND, true, "second VA_UNMAP of E fails (%s)",
		strerror(status));

	if (!ok) {
		Log("FAIL: the copy tests need the mappings above, skipped");
		for (int32 i = 0; i < kBoCount; i++)
			bo_free(fd, bos[i], kBos[i].name);
		return;
	}

	// --- COPY_TEST

	const struct {
		const Bo*	src;
		uint64		srcOffset;
		int32		srcSlot;
		const Bo*	dst;
		int32		dstSlot;
		uint64		size;
		const char*	what;
	} kCopies[] = {
		{ &a, 0, 0, &c, 2, k64K, "VRAM -> GTT" },
		{ &c, 0, 2, &a, 0, k64K, "GTT -> VRAM" },
		{ &c, 0, 2, &d, 3, k64K, "GTT -> GTT" },
		{ &a, 0, 0, &b, 1, k64K, "VRAM -> VRAM" },
		{ &a, 0, 4, &d, 3, k64K, "A through its read-only second mapping" },
		{ &c, k64K, 5, &b, 1, k64K, "C through its mapping at offset 64 KB" },
		{ &a, 0, 0, &c, 2, kPageSize, "one page" },
		{ &b, 0, 1, &d, 3, kMegabyte, "1 MB VRAM -> GTT" },
		{ &d, 0, 3, &a, 0, kMegabyte, "1 MB GTT -> VRAM" },
	};
	uint32 vmid = 0;
	for (size_t i = 0; i < B_COUNT_OF(kCopies); i++) {
		Step("COPY_TEST %s", kCopies[i].what);
		copy_check(fd, *kCopies[i].src, kCopies[i].srcOffset,
			va_slot(kCopies[i].srcSlot), *kCopies[i].dst,
			va_slot(kCopies[i].dstSlot), kCopies[i].size, i + 1, vmid, true,
			kCopies[i].what);
	}

	const struct {
		uint64		src;
		uint64		dst;
		uint64		size;
		status_t	expected;
		const Bo*	watched;
		uint64		watchedOffset;
		const char*	what;
	} kRefused[] = {
		{ va_slot(6), va_slot(3), k64K, B_BAD_ADDRESS, &d, 0,
			"from an unmapped VA" },
		{ va_slot(2), va_slot(4), k64K, B_BAD_ADDRESS, &a, 0,
			"into A's read-only mapping" },
		{ va_slot(5), va_slot(3), 2 * k64K, B_BAD_ADDRESS, &d, 0,
			"from a range mapped only in part" },
		{ va_slot(2), va_slot(3) + kMegabyte - kPageSize, 8 * kKilobyte,
			B_BAD_ADDRESS, &d, kMegabyte - kPageSize,
			"into a range mapped only in part" },
		{ va_slot(2), va_slot(3), 0, kAnyError, &d, 0, "of 0 bytes" },
		{ va_slot(2), va_slot(3), 2 * kKilobyte, kAnyError, &d, 0,
			"of 2 KB" },
		{ va_slot(2), va_slot(3), kMegabyte + kPageSize, kAnyError, &d, 0,
			"of 1 MB + 4 KB" },
	};
	Step("COPY_TEST with bad arguments");
	for (size_t i = 0; i < B_COUNT_OF(kRefused); i++) {
		copy_refused(fd, kRefused[i].src, kRefused[i].dst, kRefused[i].size,
			kRefused[i].expected, kRefused[i].watched,
			kRefused[i].watchedOffset, kRefused[i].what);
	}

	// Repeated, with interrupt fences in between, for intermittent faults.
	int failedBefore = sFailed;
	for (int i = 0; i < kBoRepeats; i++) {
		char what[64];
		snprintf(what, sizeof(what), "copy %d of %d", i + 1, kBoRepeats);

		radeon_gpu_debug_irq_test irq;
		Step("IRQ_TEST before %s", what);
		status = irq_test(fd, kBoIrqFences, irq);
		Check(status == B_OK && irq.completed == kBoIrqFences, false,
			"IRQ_TEST count %" B_PRIu32 " before %s: %s, %" B_PRIu32
			" completed", kBoIrqFences, what, strerror(status), irq.completed);

		Step("%s", what);
		bool odd = i % 2 != 0;
		copy_check(fd, odd ? a : c, 0, va_slot(odd ? 0 : 2), odd ? d : b,
			va_slot(odd ? 3 : 1), 256 * kKilobyte, 1000 + i, vmid, false, what);
	}
	Check(sFailed == failedBefore, true, "%d more 256 KB copies, GTT -> VRAM "
		"and VRAM -> GTT, each after an IRQ_TEST of %" B_PRIu32 " fences: %d "
		"checks failed", kBoRepeats, kBoIrqFences, sFailed - failedBefore);

	test_bo_second_client(fd, path, startVmids, vmid, bos, kBoCount, d);

	Step("COPY_TEST after the second client closed");
	copy_check(fd, b, 0, va_slot(1), c, va_slot(2), k64K, 200, vmid, true,
		"after the second client closed");

	// --- unmapping and freeing mapped BOs

	Step("VA_UNMAP of D, then a copy into it");
	status = va_unmap(fd, va_slot(3), kMegabyte);
	Check(status == B_OK, true, "VA_UNMAP of D: %s", strerror(status));
	copy_refused(fd, va_slot(2), va_slot(3), k64K, B_BAD_ADDRESS, &d, 0,
		"into D after its VA_UNMAP");

	Step("BO_FREE of C while it is mapped twice");
	bo_free(fd, c, "C");
	status = va_unmap(fd, va_slot(5), k64K);
	Check(status == B_ENTRY_NOT_FOUND, true, "VA_UNMAP of C's second mapping "
		"after BO_FREE fails (%s)", strerror(status));
	copy_refused(fd, va_slot(2), va_slot(1), k64K, B_BAD_ADDRESS, &b, 0,
		"from C after BO_FREE");
	status = va_map(fd, e.handle, kVaReadWrite, va_slot(2), 0, e.size);
	Check(status == B_OK, true, "VA_MAP of E where C was: %s",
		strerror(status));

	Step("BO_FREE of A, B, D, E");
	for (int32 i = 0; i < kBoCount; i++)
		bo_free(fd, bos[i], kBos[i].name);
}


static const uint64 kSpeedBoSize = 4 * kMegabyte;
static const int32 kSpeedSlotVram = 16;
	// a 4 MB BO takes two slots: 16 and 17
static const int32 kSpeedSlotGtt = 18;
	// 18 and 19
static const bigtime_t kSpeedMinTime = 100000;
static const int kSpeedMaxPasses = 64;

// cpu_speed() stores a byte it copied here, so that the copies cannot be
// left out.
static volatile uint8 sSpeedSink;


// Bytes per microsecond to MB (2^20 bytes) per second.
static inline uint64
megabytes_per_second(uint64 bytes, bigtime_t time)
{
	return time > 0 ? bytes * 1000000 / ((uint64)time * kMegabyte) : 0;
}


// Copies the whole BO from (read) or to (write) ordinary memory with
// memcpy(), as Mesa does with a mapped buffer, for at least
// kSpeedMinTime, and returns MB/s.
static uint64
cpu_speed(const Bo& bo, uint8* host, bool read)
{
	int passes = 0;
	bigtime_t start = system_time();
	bigtime_t time;
	do {
		if (read)
			memcpy(host, bo.cpu, bo.size);
		else
			memcpy(bo.cpu, host, bo.size);
		__sync_synchronize();
			// drains the write-combining buffers of VRAM mappings
		passes++;
		time = system_time() - start;
	} while (time < kSpeedMinTime && passes < kSpeedMaxPasses);

	sSpeedSink = host[bo.size - 1];

	return megabytes_per_second(bo.size * passes, time);
}


// Not checks, only measured: how fast the CPU reads and writes a VRAM BO
// (the BAR, write-combining) and a GTT BO (cached) through their
// BO_MAP_CPU areas. Then a check that a GTT BO is coherent: the CPU
// writes and reads each MB (so that its lines are in the CPU caches,
// dirty), the GPU copies a pattern over it, and the CPU must read the
// pattern without any cache flush, as Mesa reads back a frame.
static void
test_bo_speed(int fd)
{
	Step("BO_CREATE, BO_MAP_CPU and VA_MAP of 4 MB in VRAM and in GTT");
	Bo vram;
	Bo gtt;
	memset(&vram, 0, sizeof(vram));
	memset(&gtt, 0, sizeof(gtt));
	vram.area = gtt.area = -1;
	uint8* host = (uint8*)malloc(kSpeedBoSize);
	bool ok = Check(host != NULL, true, "speed: %" B_PRIu64 " MB of memory",
			kSpeedBoSize / kMegabyte)
		&& bo_create(fd, kSpeedBoSize, 0, RADEON_GPU_DOMAIN_VRAM, vram,
			"speed VRAM")
		&& bo_map_cpu(fd, vram, "speed VRAM")
		&& bo_create(fd, kSpeedBoSize, 0, RADEON_GPU_DOMAIN_GTT, gtt,
			"speed GTT")
		&& bo_map_cpu(fd, gtt, "speed GTT");
	if (ok) {
		status_t status = va_map(fd, vram.handle, kVaReadWrite,
			va_slot(kSpeedSlotVram), 0, vram.size);
		if (status == B_OK) {
			status = va_map(fd, gtt.handle, kVaReadWrite,
				va_slot(kSpeedSlotGtt), 0, gtt.size);
		}
		ok = Check(status == B_OK, false, "speed: VA_MAP of the 4 MB BOs: "
			"%s", strerror(status));
	}
	if (!ok) {
		bo_free(fd, gtt, "speed GTT");
		bo_free(fd, vram, "speed VRAM");
		free(host);
		return;
	}

	Step("CPU speed of the VRAM and GTT mappings");
	memset(host, 0x5a, kSpeedBoSize);
	const Bo* bos[] = { &vram, &gtt };
	for (size_t i = 0; i < B_COUNT_OF(bos); i++) {
		uint64 write = cpu_speed(*bos[i], host, false);
		uint64 read = cpu_speed(*bos[i], host, true);
		Log("speed: CPU %s %" B_PRIu64 " MB: write %" B_PRIu64 " MB/s, "
			"read %" B_PRIu64 " MB/s", domain_name(bos[i]->domain),
			bos[i]->size / kMegabyte, write, read);
	}

	Step("GPU write, then CPU read of GTT without a cache flush");
	const uint32 seed = 0x5eed;
	const uint32 count = kSpeedBoSize / 4;
	for (uint32 i = 0; i < count; i++)
		vram.cpu[i] = pattern(seed, i);
	__sync_synchronize();

	static const uint64 kChunk = kMegabyte;
		// the most COPY_TEST copies at once
	uint32 wrong = 0;
	uint32 first = 0;
	uint32 firstValue = 0;
	bigtime_t readTime = 0;
	status_t status = B_OK;
	for (uint64 offset = 0; offset < kSpeedBoSize && status == B_OK;
			offset += kChunk) {
		// Dirty in the CPU caches, and read back to keep them there.
		poison(gtt, offset, kChunk);
		if (not_poison(gtt, offset, kChunk) != 0) {
			Log("speed: poisoning GTT at %" B_PRIu64 " KB did not stick",
				offset / kKilobyte);
		}

		radeon_gpu_debug_copy_test request;
		status = copy_test(fd, va_slot(kSpeedSlotVram) + offset,
			va_slot(kSpeedSlotGtt) + offset, kChunk, request);
		if (status != B_OK)
			break;

		bigtime_t start = system_time();
		for (uint32 i = offset / 4; i < (offset + kChunk) / 4; i++) {
			uint32 value = gtt.cpu[i];
			if (value != pattern(seed, i) && wrong++ == 0) {
				first = i;
				firstValue = value;
			}
		}
		readTime += system_time() - start;
	}

	char detail[160] = "";
	if (wrong > 0) {
		snprintf(detail, sizeof(detail), " (first at byte %#" B_PRIx32 ": %#"
			B_PRIx32 ", expected %#" B_PRIx32 "%s)", first * 4, firstValue,
			pattern(seed, first),
			firstValue == kBoPoison ? ", the CPU's stale poison" : "");
	}
	if (status == B_OK) {
		Log("speed: GPU write (COPY_TEST VRAM -> GTT), then CPU read of %"
			B_PRIu64 " MB GTT: %" B_PRIu32 " of %" B_PRIu32 " dwords wrong%s, "
			"read %" B_PRIu64 " MB/s", kSpeedBoSize / kMegabyte, wrong, count,
			detail, megabytes_per_second(kSpeedBoSize, readTime));
	} else {
		Log("speed: COPY_TEST VRAM -> GTT failed: %s", strerror(status));
	}
	Check(status == B_OK && wrong == 0, false, "speed: GTT is coherent "
		"with the GPU's writes: %s, %" B_PRIu32 " dwords wrong%s",
		strerror(status), wrong, detail);

	bo_free(fd, gtt, "speed GTT");
	bo_free(fd, vram, "speed VRAM");
	free(host);
}


static void
bo_child_main(const char* path, int reportFd)
{
	BoChildReport report;
	memset(&report, 0, sizeof(report));
	report.status = B_ERROR;

	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		Log("child: cannot open %s: %s", path, strerror(errno));
		report.status = errno;
		write(reportFd, &report, sizeof(report));
		_exit(1);
	}

	int failedBefore = sFailed;
	Bo vram, gtt;
	if (bo_create(fd, kMegabyte, 0, RADEON_GPU_DOMAIN_VRAM, vram, "child")
		&& bo_create(fd, kMegabyte, 0, RADEON_GPU_DOMAIN_GTT, gtt, "child")
		&& bo_map_cpu(fd, vram, "child") && bo_map_cpu(fd, gtt, "child")) {
		status_t status = va_map(fd, vram.handle, kVaReadWrite, va_slot(0), 0,
			vram.size);
		Check(status == B_OK, false, "child: VA_MAP: %s", strerror(status));
		status = va_map(fd, gtt.handle, kVaReadWrite, va_slot(1), 0,
			gtt.size);
		Check(status == B_OK, false, "child: VA_MAP: %s", strerror(status));
		copy_check(fd, gtt, 0, va_slot(1), vram, va_slot(0), kMegabyte, 300,
			report.vmid, false, "child");
	}
	report.vmidsFree = vmids_free(fd);
	get_stats(fd, report.stats);
	if (sFailed == failedBefore)
		report.status = B_OK;
	write(reportFd, &report, sizeof(report));

	// exit holding everything: the team's death must free it
	_exit(0);
}


// fork() copies a team's areas, BO_MAP_CPU's included: the parent's VRAM
// mapping must keep working afterwards (a copy-on-write device mapping
// would fault on the next write).
static void
test_bo_fork(int fd)
{
	Step("fork with a VRAM BO mapped on the CPU");
	Bo bo;
	if (!bo_create(fd, 64 * kKilobyte, 0, RADEON_GPU_DOMAIN_VRAM, bo, "fork")
		|| !bo_map_cpu(fd, bo, "fork")) {
		bo_free(fd, bo, "fork");
		return;
	}
	uint32 dwords = (uint32)(bo.size / 4);
	for (uint32 i = 0; i < dwords; i++)
		bo.cpu[i] = 0x5a000000 | i;

	pid_t child = fork();
	if (child == 0)
		_exit(0);
	int childStatus = 0;
	if (child > 0)
		waitpid(child, &childStatus, 0);
	Check(child > 0, true, "fork with a mapped VRAM BO: %s",
		child > 0 ? "ok" : strerror(errno));

	Step("parent writes its VRAM BO after the fork");
	uint32 bad = 0;
	for (uint32 i = 0; i < dwords; i++) {
		if (bo.cpu[i] != (0x5a000000 | i))
			bad++;
		bo.cpu[i] = 0xa5000000 | i;
	}
	for (uint32 i = 0; i < dwords; i++) {
		if (bo.cpu[i] != (0xa5000000 | i))
			bad++;
	}
	Check(bad == 0, true, "parent's VRAM BO mapping after fork: %" B_PRIu32
		" wrong dwords of %" B_PRIu32, bad, dwords * 2);
	bo_free(fd, bo, "fork");
}


static void
test_bo_team_death(int fd, const char* path)
{
	Step("team death: fork a child that holds BOs and exits");
	radeon_gpu_debug_stats before;
	if (get_stats(fd, before) != B_OK)
		return;
	uint32 vmidsBefore = vmids_free(fd);

	int pipeFds[2];
	if (!Check(pipe(pipeFds) == 0, false, "pipe: %s", strerror(errno)))
		return;

	pid_t child = fork();
	if (child == 0) {
		// the child keeps only its own descriptor to the node
		close(fd);
		close(pipeFds[0]);
		bo_child_main(path, pipeFds[1]);
		_exit(1);
	}
	close(pipeFds[1]);
	if (!Check(child > 0, true, "fork: %s", child > 0 ? "ok"
			: strerror(errno))) {
		close(pipeFds[0]);
		return;
	}

	BoChildReport report;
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
			true, "child made a 1 MB VRAM and GTT BO, mapped both on the CPU "
			"and the GPU, and copied between them (%s)",
			bytesRead == (ssize_t)sizeof(report)
				? strerror(report.status) : "no report")) {
		print_stats("child: holding its BOs", report.stats);
		Check(report.vmid != 0 && report.vmidsFree == vmidsBefore - 1
				&& report.stats.clients == before.clients + 1
				&& report.stats.allocations > before.allocations, true,
			"child: vmid %" B_PRIu32 ", %" B_PRIu32 " address spaces free (%"
			B_PRIu32 " expected), %" B_PRIu32 " clients, %" B_PRIu32
			" allocations (%" B_PRIu32 " before)", report.vmid,
			report.vmidsFree, vmidsBefore - 1, report.stats.clients,
			report.stats.allocations, before.allocations);
	}

	int childStatus = 0;
	pid_t waited;
	do {
		waited = waitpid(child, &childStatus, 0);
	} while (waited < 0 && errno == EINTR);
	Check(waited == child && WIFEXITED(childStatus)
			&& WEXITSTATUS(childStatus) == 0, true,
		"child exited without closing the node");

	// The team's descriptors may be closed a little after waitpid() returns.
	Step("team death: waiting for the cleanup");
	radeon_gpu_debug_stats after;
	memset(&after, 0, sizeof(after));
	uint32 vmids = ~0U;
	bigtime_t start = system_time();
	bool restored = false;
	while (true) {
		if (get_stats(fd, after) != B_OK)
			break;
		vmids = vmids_free(fd);
		restored = same_totals(before, after) && vmids == vmidsBefore;
		if (restored || system_time() - start > 3000000)
			break;
		snooze(10000);
	}
	print_stats("after the child died", after);
	Check(restored, true, "after the child died: allocations, clients and "
		"free bytes as before, %" B_PRIu32 " address spaces free (%" B_PRIu32
		" expected, after %" B_PRId64 " ms)", vmids, vmidsBefore,
		(system_time() - start) / 1000);
}


// A GTT BO of all of a client's GTT (over the VRAM BO limit), on a
// descriptor of its own: created, written by the CPU at both ends, mapped
// in the GPU's address space, copied by the GPU from its last page to its
// first, and then no more GTT is left for the client.
static void
test_bo_large_gtt(const char* path)
{
	Step("a GTT BO of %d MB", RADEON_GPU_GTT_BO_MAX_SIZE / (int)kMegabyte);
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (!Check(fd >= 0, true, "large GTT BO: open %s (%s)", path,
			fd >= 0 ? "ok" : strerror(errno)))
		return;

	Bo bo;
	if (!bo_create(fd, RADEON_GPU_GTT_BO_MAX_SIZE, 0, RADEON_GPU_DOMAIN_GTT,
			bo, "large GTT BO")) {
		close(fd);
		return;
	}
	Check(true, true, "large GTT BO: BO_CREATE of %" B_PRIu64 " MB in GTT",
		bo.size / kMegabyte);

	radeon_gpu_bo_create request;
	status_t status = bo_create_raw(fd, kPageSize, 0, RADEON_GPU_DOMAIN_GTT,
		0, request);
	Check(status == B_NO_MEMORY, true, "large GTT BO: one more GTT page for "
		"the same client is refused: %s", strerror(status));
	if (status == B_OK)
		bo_free_raw(fd, request.handle);

	uint64 lastPage = bo.size - kPageSize;
	if (bo_map_cpu(fd, bo, "large GTT BO")) {
		uint32 dwords = kPageSize / 4;
		for (uint32 i = 0; i < dwords; i++) {
			bo.cpu[i] = 0;
			bo.cpu[lastPage / 4 + i] = pattern(0x1a76e, i);
		}
		uint64 va = sVaBase;
		status = va_map(fd, bo.handle, kVaReadWrite, va, 0, bo.size);
		if (Check(status == B_OK, true, "large GTT BO: VA_MAP of all %"
				B_PRIu64 " MB at %#" B_PRIx64 ": %s", bo.size / kMegabyte, va,
				strerror(status))) {
			radeon_gpu_debug_copy_test copy;
			status = copy_test(fd, va + lastPage, va, kPageSize, copy);
			uint32 wrong = 0;
			for (uint32 i = 0; status == B_OK && i < dwords; i++) {
				if (bo.cpu[i] != pattern(0x1a76e, i))
					wrong++;
			}
			Check(status == B_OK && wrong == 0, true, "large GTT BO: GPU copy "
				"of its last page to its first: %s, %" B_PRIu32 " of %"
				B_PRIu32 " dwords wrong", strerror(status), wrong, dwords);
			status = va_unmap(fd, va, bo.size);
			Check(status == B_OK, true, "large GTT BO: VA_UNMAP: %s",
				strerror(status));
		}
	}
	bo_free(fd, bo, "large GTT BO");

	// Its GTT is free again for the client.
	radeon_gpu_bo_create again;
	status = bo_create_raw(fd, RADEON_GPU_GTT_BO_MAX_SIZE, 0,
		RADEON_GPU_DOMAIN_GTT, 0, again);
	Check(status == B_OK, true, "large GTT BO: after BO_FREE, the same size "
		"can be created again: %s", strerror(status));
	if (status == B_OK)
		bo_free_raw(fd, again.handle);
	close(fd);
}


static int
test_bo()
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
		return skip_without_debug_ioctls(fd, "--bo");

	radeon_gpu_debug_stats base;
	if (!test_bo_info(fd) || get_stats(fd, base) != B_OK) {
		close(fd);
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	print_stats("start", base);
	uint32 startVmids = sInfo.vmids_free;

	// brings the engine up if needed
	Step("IRQ_TEST count 0 (IH statistics)");
	radeon_gpu_debug_irq_test irqStart;
	bool haveIrqStart = irq_stats(fd, "IH before", irqStart);

	test_bo_bad_pointers(fd);
	test_bo_create(fd, base);
	test_bo_cpu(fd);
	// no VA_MAP so far, so no page tables either
	check_bo_stats(fd, base, "after the CPU tests");

	test_bo_gpu(fd, path, startVmids);
	radeon_gpu_debug_stats stats;
	if (get_stats(fd, stats) == B_OK) {
		// not checked: the client's page tables may still take memory
		print_stats("after the GPU tests", stats);
	}

	test_bo_speed(fd);
	test_bo_fork(fd);
	test_bo_team_death(fd, path);
	test_bo_large_gtt(path);

	Step("IRQ_TEST count 0 (IH statistics)");
	radeon_gpu_debug_irq_test irqEnd;
	if (haveIrqStart && irq_stats(fd, "IH after", irqEnd))
		check_irq_clean("--bo", irqStart, irqEnd);
	if (sCopies > 0) {
		Log("COPY_TEST submit to fence: min %" B_PRIu64 " us, max %" B_PRIu64
			" us over %d copies", sCopyMinLatency, sCopyMaxLatency, sCopies);
	}

	// Closing releases the address space and everything else.
	Step("closing and reopening the render node");
	close(fd);
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (Check(fd >= 0, true, "reopen %s (%s)", path,
			fd >= 0 ? "ok" : strerror(errno))) {
		bigtime_t waited;
		uint32 vmids = wait_vmids_free(fd, startVmids, waited);
		Check(vmids == startVmids, true, "closed and reopened: %" B_PRIu32
			" address spaces free, as at the start (after %" B_PRId64 " ms)",
			vmids, waited / 1000);
		if (get_stats(fd, stats) == B_OK) {
			print_stats("end", stats);
			Check(same_totals(base, stats), true, "end: back to the start");
		}
		close(fd);
	}

	Log("%d checks, %d failed", sChecks, sFailed);
	return sFailed == 0 ? 0 : 1;
}


//	#pragma mark - --cs


// PM4 type-3 packets for the client IBs, encoded as Linux v6.12
// drivers/gpu/drm/amd/amdgpu/vid.h and gfx_v8_0.c (MIT) define and emit
// them, and as gfx8test (gfx8/Ib.cpp, Vm.cpp) runs them on Stoney.
static const uint32 kPacketWriteData = 0x37;
static const uint32 kPacketWaitRegMem = 0x3c;
static const uint32 kPacketDmaData = 0x50;
static const uint32 kIbNop = 0xffff1000;
	// PACKET3(PACKET3_NOP, 0x3fff): a one-dword NOP
static const uint32 kWriteDataDstRegister = 0 << 8;
static const uint32 kWriteDataDstMemory = 5 << 8;
	// memory, async (direct); engine ME
static const uint32 kWriteDataConfirm = 1 << 20;
static const uint32 kWaitRegMemEqual = 3;
static const uint32 kWaitRegMemMemory = 1 << 4;
static const uint32 kWaitRegMemPollInterval = 4;
	// gfx_v8_0_ring_emit_pipeline_sync()'s
static const uint32 kDmaDataCpSync = 1u << 31;
	// engine ME, source and destination by address (SEL 0)
// Test 9a's privileged register (Linux gmc_8_1_d.h): VMID 1 belongs to the
// kernel's VM test, which rewrites it on use, so a write that lands is
// harmless.
static const uint32 kRegVmContext1PageTableBase = 0x550;
static const uint32 kPrivilegedValue = 0x0badc0de;

// The test's GPU address space, in kBoVaSlot slots.
enum {
	kCsSlotIbVram = 0,		// 64 KB VRAM, READ | EXECUTE
	kCsSlotIbGtt,			// 64 KB GTT, READ | EXECUTE
	kCsSlotTarget,			// 64 KB GTT, READ | WRITE
	kCsSlotPoll,			// 4 KB GTT, READ | WRITE: WAIT_REG_MEM's dword
	kCsSlotFreed,			// test 6's target
	kCsSlotCopySource,		// test 7
	kCsSlotCopyDestination,
	kCsSlotUnmap,			// test 6b
	kCsSlotFenceVram,		// 4 KB VRAM, READ | WRITE: the user fence
	kCsSlotFenceGtt,		// 4 KB GTT, READ | WRITE: test 2b's user fence
	kCsSlotUnmapped = 20
};

static const uint64 kCsIbSize = 64 * kKilobyte;
static const uint32 kCsIbAlign = 8;
// Dword offsets in the IB BOs (dwords 0-7999: tests 1-4)
static const uint32 kCsWaitIb = 0x2000;
static const uint32 kCsFreeIb = 0x2100;
static const uint32 kCsUnmapIb = 0x2140;
static const uint32 kCsRemapIb = 0x2180;
static const uint32 kCsPrivilegedIb = 0x2200;
static const uint32 kCsNopIb = 0x3c00;
static const uint32 kCsWaitIndex = 0x3000;
	// target dword of test 5
static const bigtime_t kCsWait = 2000000;
static const bigtime_t kCsLongWait = 10000000;
	// longer than the hang timeout: what a test waits at most
static const bigtime_t kCsHangLimit = RADEON_GPU_HANG_TIMEOUT_US + 1500000;
static const bigtime_t kCsQuick = 50000;
	// what BO_FREE and VA_UNMAP of busy memory may take
static const uint64 kCsFreedSize = 64 * kKilobyte;
static const int kCsPipelined = 1000;
static const int kCsInterleaved = 100;
static const int kCsCopies = 200;
static const int kCsGttFences = 100;
static const bigtime_t kCsFenceLagLimit = 100000;
	// how long test 2b polls a user fence that WAIT returned before
static const uint32 kCsRelease = 0x600d600d;
static const uint32 kCsNever = 0x0dead0ff;
static const uint32 kCsMarker = 0x4d41524b;
static const uint32 kVaExecute = RADEON_GPU_VA_READ | RADEON_GPU_VA_EXECUTE;


struct CsClient {
	int	fd;
	Bo	ibVram;
	Bo	ibGtt;
	Bo	target;
	Bo	poll;
	Bo	fence;		// VRAM: the user fence at offset 0
	Bo	fenceGtt;	// GTT: test 2b's user fence at offset 0
};

static int sSkipped;
static int sBusyRetries;


static inline uint32
packet3(uint32 opcode, uint32 count)
{
	// PACKET3(op, n): n is the number of dwords after the header, minus 1
	return (3u << 30) | ((count & 0x3fff) << 16) | ((opcode & 0xff) << 8);
}


static inline uint64
cs_va(int32 slot, uint32 dword = 0)
{
	return va_slot(slot) + dword * 4;
}


static uint32
write_memory(uint32* packets, uint32 count, uint64 va, uint32 value)
{
	packets[count++] = packet3(kPacketWriteData, 3);
	packets[count++] = kWriteDataDstMemory | kWriteDataConfirm;
	packets[count++] = (uint32)va;
	packets[count++] = (uint32)(va >> 32);
	packets[count++] = value;
	return count;
}


static uint32
write_register(uint32* packets, uint32 count, uint32 reg, uint32 value)
{
	packets[count++] = packet3(kPacketWriteData, 3);
	packets[count++] = kWriteDataDstRegister | kWriteDataConfirm;
	packets[count++] = reg;
	packets[count++] = 0;
	packets[count++] = value;
	return count;
}


// gfx_v8_0_wait_reg_mem(): the ME polls the dword at va until it equals
// value.
static uint32
wait_memory(uint32* packets, uint32 count, uint64 va, uint32 value)
{
	packets[count++] = packet3(kPacketWaitRegMem, 5);
	packets[count++] = kWaitRegMemEqual | kWaitRegMemMemory;
	packets[count++] = (uint32)va;
	packets[count++] = (uint32)(va >> 32);
	packets[count++] = value;
	packets[count++] = 0xffffffff;
	packets[count++] = kWaitRegMemPollInterval;
	return count;
}


// Puts the packets at dword `offset` of the IB BO, padded with NOPs to a
// multiple of 8 dwords as Linux pads its IBs; returns the padded size.
static uint32
put_ib(const Bo& bo, uint32 offset, const uint32* packets, uint32 count)
{
	volatile uint32* ib = bo.cpu + offset;
	uint32 i = 0;
	for (; i < count; i++)
		ib[i] = packets[i];
	for (; i % kCsIbAlign != 0; i++)
		ib[i] = kIbNop;
	// drains the write-combining buffers of a VRAM mapping
	__sync_synchronize();
	return i;
}


static inline volatile uint64*
user_fence(const CsClient& client)
{
	return (volatile uint64*)client.fence.cpu;
}


static void
cs_close(CsClient& client)
{
	if (client.fd >= 0)
		close(client.fd);
	client.fd = -1;
}


// Opens a client with the BOs every test uses, mapped on the CPU and the
// GPU, its IBs filled with NOPs.
static bool
cs_open(const char* path, CsClient& client, const char* what)
{
	memset(&client, 0, sizeof(client));
	client.fd = open(path, O_RDWR | O_CLOEXEC);
	if (!Check(client.fd >= 0, true, "%s: open %s: %s", what, path,
			client.fd >= 0 ? "ok" : strerror(errno)))
		return false;

	const struct {
		Bo*		bo;
		uint64	size;
		uint32	domain;
		int32	slot;		// -1: not mapped on the GPU
		uint32	flags;
	} bos[] = {
		{ &client.ibVram, kCsIbSize, RADEON_GPU_DOMAIN_VRAM, kCsSlotIbVram,
			kVaExecute },
		{ &client.ibGtt, kCsIbSize, RADEON_GPU_DOMAIN_GTT, kCsSlotIbGtt,
			kVaExecute },
		{ &client.target, 64 * kKilobyte, RADEON_GPU_DOMAIN_GTT,
			kCsSlotTarget, kVaReadWrite },
		{ &client.poll, kPageSize, RADEON_GPU_DOMAIN_GTT, kCsSlotPoll,
			kVaReadWrite },
		{ &client.fence, kPageSize, RADEON_GPU_DOMAIN_VRAM, kCsSlotFenceVram,
			kVaReadWrite },
		{ &client.fenceGtt, kPageSize, RADEON_GPU_DOMAIN_GTT,
			kCsSlotFenceGtt, kVaReadWrite },
	};
	for (size_t i = 0; i < sizeof(bos) / sizeof(bos[0]); i++) {
		Bo& bo = *bos[i].bo;
		if (!bo_create(client.fd, bos[i].size, 0, bos[i].domain, bo, what)
			|| !bo_map_cpu(client.fd, bo, what)) {
			cs_close(client);
			return false;
		}
		if (bos[i].slot < 0)
			continue;
		status_t status = va_map(client.fd, bo.handle, bos[i].flags,
			va_slot(bos[i].slot), 0, bo.size);
		if (!Check(status == B_OK, false, "%s: VA_MAP of the %" B_PRIu64
				" KB %s BO at %#" B_PRIx64 ": %s", what, bo.size / kKilobyte,
				domain_name(bo.domain), va_slot(bos[i].slot),
				strerror(status))) {
			cs_close(client);
			return false;
		}
	}

	for (uint32 i = 0; i < kCsIbSize / 4; i++) {
		client.ibVram.cpu[i] = kIbNop;
		client.ibGtt.cpu[i] = kIbNop;
	}
	__sync_synchronize();
	return true;
}


static status_t
cs_submit(int fd, uint64 va, uint32 dwords, uint32 fenceHandle,
	uint64& sequence)
{
	radeon_gpu_cs_ib ib = { va, dwords, 0 };
	radeon_gpu_cs_submit request;
	memset(&request, 0, sizeof(request));
	request.ibs = (uint64)(addr_t)&ib;
	request.ib_count = 1;
	request.fence_handle = fenceHandle;
	// B_BUSY: the ring is full but moving; retry for a bounded time.
	bigtime_t start = system_time();
	status_t status;
	while ((status = gpu_ioctl(fd, RADEON_GPU_CS_SUBMIT, &request,
			sizeof(request))) == B_BUSY
		&& system_time() - start < kCsLongWait) {
		sBusyRetries++;
		snooze(1000);
	}
	sequence = request.sequence;
	return status;
}


static status_t
cs_wait(int fd, uint64 sequence, bigtime_t timeout, radeon_gpu_wait& wait,
	bigtime_t* _elapsed = NULL)
{
	memset(&wait, 0, sizeof(wait));
	wait.sequence = sequence;
	wait.timeout = timeout;
	bigtime_t start = system_time();
	status_t status = gpu_ioctl(fd, RADEON_GPU_WAIT, &wait, sizeof(wait));
	if (_elapsed != NULL)
		*_elapsed = system_time() - start;
	return status;
}


// The client state from a WAIT for sequence 0, or ~0 if that failed.
static uint32
client_state(int fd)
{
	radeon_gpu_wait wait;
	status_t status = cs_wait(fd, 0, 0, wait);
	if (status != B_OK) {
		Log("WAIT for sequence 0: %s", strerror(status));
		return ~0U;
	}
	return wait.client_state;
}


static const char*
state_name(uint32 state)
{
	switch (state & (RADEON_GPU_CLIENT_GUILTY | RADEON_GPU_CLIENT_RESET)) {
		case 0:
			return "none";
		case RADEON_GPU_CLIENT_GUILTY:
			return "GUILTY";
		case RADEON_GPU_CLIENT_RESET:
			return "RESET";
		default:
			return "GUILTY|RESET";
	}
}


// The IH statistics without counting a check: for after the tests that may
// stop the engine.
static bool
irq_snapshot(int fd, const char* what, radeon_gpu_debug_irq_test& stats)
{
	status_t status = irq_test(fd, 0, stats);
	if (status != B_OK) {
		Log("%s: IRQ_TEST count 0: %s", what, strerror(status));
		return false;
	}
	return true;
}


static void
log_irq_delta(const char* what, const radeon_gpu_debug_irq_test& before,
	const radeon_gpu_debug_irq_test& after)
{
	Log("%s: IH delta: %" B_PRIu64 " interrupts, %" B_PRIu64 " entries, %"
		B_PRIu64 " EOP, %" B_PRIu64 " VM faults, %" B_PRIu64 " unknown "
		"sources (where privileged faults, 184/185, count unless the kernel "
		"names them), %" B_PRIu64 " overflows", what,
		after.interrupts - before.interrupts,
		after.ih_entries - before.ih_entries,
		after.eop_interrupts - before.eop_interrupts,
		after.vm_faults - before.vm_faults,
		after.unknown_sources - before.unknown_sources,
		after.ih_overflows - before.ih_overflows);
}


// Test 1 (and the check after the disruptive tests): an IB in VRAM or GTT
// does a WRITE_DATA of `value` to target dword `index`; WAIT; the CPU
// checks the value, the user fence and the sequence.
static bool
cs_basic(CsClient& client, bool gttIb, uint32 index, uint32 value,
	const char* what, bool gttFence = false)
{
	const Bo& ib = gttIb ? client.ibGtt : client.ibVram;
	uint64 ibVa = va_slot(gttIb ? kCsSlotIbGtt : kCsSlotIbVram);
	uint32 packets[8];
	uint32 count = write_memory(packets, 0, cs_va(kCsSlotTarget, index),
		value);
	count = put_ib(ib, 0, packets, count);
	volatile uint32* target = client.target.cpu;
	target[index] = kBoPoison;
	const Bo& fenceBo = gttFence ? client.fenceGtt : client.fence;
	volatile uint64* userFence = (volatile uint64*)fenceBo.cpu;
	*userFence = 0;
	__sync_synchronize();

	bigtime_t start = system_time();
	uint64 sequence = 0;
	status_t status = cs_submit(client.fd, ibVa, count, fenceBo.handle,
		sequence);
	if (!Check(status == B_OK, true, "%s: CS_SUBMIT of a %s IB: %s", what,
			domain_name(ib.domain), strerror(status)))
		return false;

	radeon_gpu_wait wait;
	status = cs_wait(client.fd, sequence, kCsWait, wait);
	bigtime_t latency = system_time() - start;
	uint64 fence = *userFence;
	uint32 written = target[index];
	return Check(status == B_OK && sequence != 0 && wait.busy == 0
			&& wait.client_state == 0 && wait.signalled >= sequence
			&& written == value && fence == sequence, true,
		"%s: %s IB, sequence %" B_PRIu64 ": WAIT %s, busy %" B_PRIu32
		", state %s, signalled %" B_PRIu64 "; value %#" B_PRIx32
		" (expected %#" B_PRIx32 "), %s user fence %" B_PRIu64 "; submit "
		"to wake %" B_PRId64 " us", what, domain_name(ib.domain), sequence,
		strerror(status), wait.busy, state_name(wait.client_state),
		wait.signalled, written, value, domain_name(fenceBo.domain), fence,
		latency);
}


// Checks the IH statistics against the last reading, then keeps this one.
static void
irq_step(int fd, const char* what, bool& have,
	radeon_gpu_debug_irq_test& last)
{
	radeon_gpu_debug_irq_test now;
	if (!have || !irq_stats(fd, what, now))
		return;
	check_irq_clean(what, last, now);
	last = now;
}


// Test 2b: the user fence in a GTT BO, which the kernel's fence IB
// writes through the client's address space. It must hold the sequence
// as soon as WAIT returns, since the kernel's fence that wakes WAIT comes
// after it on the ring and the fence IB's write is confirmed first: read at
// once after WAIT, and if it doesn't, polled in a tight loop to see by how
// much it trails (a failure either way).
static void
test_cs_gtt_fence(CsClient& client)
{
	Step("2b: user fence in GTT, %d submissions", kCsGttFences);
	if (!cs_basic(client, false, 11, pattern(2, 1), "2b: first", true))
		return;

	volatile uint64* fence = (volatile uint64*)client.fenceGtt.cpu;
	volatile uint32* target = client.target.cpu;
	int late = 0;
	int never = 0;
	int wrongValue = 0;
	bigtime_t worstLag = 0;
	uint32 worstPolls = 0;
	for (int i = 0; i < kCsGttFences; i++) {
		uint32 packets[8];
		uint32 count = write_memory(packets, 0, cs_va(kCsSlotTarget, 12),
			pattern(2, i));
		count = put_ib(client.ibVram, 0, packets, count);
		target[12] = kBoPoison;
		*fence = 0;
		__sync_synchronize();

		uint64 sequence = 0;
		status_t status = cs_submit(client.fd, va_slot(kCsSlotIbVram), count,
			client.fenceGtt.handle, sequence);
		radeon_gpu_wait wait;
		memset(&wait, 0, sizeof(wait));
		if (status == B_OK)
			status = cs_wait(client.fd, sequence, kCsWait, wait);
		// at once: nothing between WAIT and this read
		uint64 value = *fence;
		if (!Check(status == B_OK && wait.busy == 0, true, "2b: submission "
				"%d: CS_SUBMIT/WAIT %s, busy %" B_PRIu32, i, strerror(status),
				wait.busy))
			return;

		if (value != sequence) {
			late++;
			bigtime_t start = system_time();
			bigtime_t lag = 0;
			uint32 polls = 0;
			while ((value = *fence) != sequence) {
				polls++;
				lag = system_time() - start;
				if (lag >= kCsFenceLagLimit)
					break;
			}
			if (value != sequence)
				never++;
			if (lag > worstLag) {
				worstLag = lag;
				worstPolls = polls;
			}
		}
		if (target[12] != pattern(2, i))
			wrongValue++;
	}
	Check(late == 0 && wrongValue == 0, true, "2b: GTT user fence held the "
		"sequence as soon as WAIT returned, %d submissions (%d times not, %d "
		"of them not within %" B_PRId64 " ms, worst lag %" B_PRId64 " us / %"
		B_PRIu32 " polls; %d IB writes missing)", kCsGttFences, late, never,
		kCsFenceLagLimit / 1000, worstLag, worstPolls, wrongValue);
}


static void
test_cs_pipeline(CsClient& client)
{
	Step("3: %d submissions, waiting for the last only", kCsPipelined);
	volatile uint32* target = client.target.cpu;
	for (int i = 0; i < kCsPipelined; i++) {
		uint32 packets[8];
		uint32 count = write_memory(packets, 0, cs_va(kCsSlotTarget, i),
			pattern(3, i));
		put_ib(client.ibVram, i * kCsIbAlign, packets, count);
		target[i] = kBoPoison;
	}
	volatile uint64* fence = user_fence(client);
	*fence = 0;
	__sync_synchronize();

	uint64 last = 0;
	uint64 lastFence = 0;
	int submitted = 0;
	int notIncreasing = 0;
	int fenceWrong = 0;
	status_t status = B_OK;
	bigtime_t start = system_time();
	for (; submitted < kCsPipelined; submitted++) {
		uint64 sequence;
		status = cs_submit(client.fd, cs_va(kCsSlotIbVram,
			submitted * kCsIbAlign), kCsIbAlign, client.fence.handle,
			sequence);
		if (status != B_OK)
			break;
		if (sequence <= last)
			notIncreasing++;
		last = sequence;
		uint64 value = *fence;
		if (value < lastFence || value > sequence)
			fenceWrong++;
		lastFence = value;
	}
	bigtime_t submitTime = system_time() - start;
	Check(submitted == kCsPipelined, true, "3: %d of %d submitted (%s) in %"
		B_PRId64 " ms", submitted, kCsPipelined, strerror(status),
		submitTime / 1000);
	Check(notIncreasing == 0, true, "3: sequences strictly increasing (%d "
		"not), the last %" B_PRIu64, notIncreasing, last);
	Check(fenceWrong == 0, true, "3: user fence monotonic and never ahead "
		"of the submission (%d times not)", fenceWrong);
	if (submitted == 0)
		return;

	radeon_gpu_wait wait;
	status = cs_wait(client.fd, last, kCsLongWait, wait);
	bigtime_t total = system_time() - start;
	Check(status == B_OK && wait.busy == 0 && wait.client_state == 0, true,
		"3: WAIT for the last: %s, busy %" B_PRIu32 ", state %s, %" B_PRId64
		" ms after the first submission", strerror(status), wait.busy,
		state_name(wait.client_state), total / 1000);

	int wrong = 0;
	int first = -1;
	for (int i = 0; i < submitted; i++) {
		if (target[i] != pattern(3, i)) {
			if (wrong++ == 0)
				first = i;
		}
	}
	Check(wrong == 0, true, "3: all %d values present (%d wrong, the first "
		"at %d: %#" B_PRIx32 ")", submitted, wrong, first,
		first >= 0 ? target[first] : 0);
	Check(*fence == last, true, "3: user fence %" B_PRIu64 " is the last "
		"sequence %" B_PRIu64, *fence, last);
}


static void
test_cs_two_clients(CsClient& a, const char* path)
{
	Step("4: two descriptors, interleaved submissions");
	CsClient b;
	if (!cs_open(path, b, "4: descriptor B"))
		return;

	CsClient* clients[2] = { &a, &b };
	for (int k = 0; k < 2; k++) {
		for (int i = 0; i < kCsInterleaved * 2; i++)
			clients[k]->target.cpu[i] = kBoPoison;
		for (int i = 0; i < kCsInterleaved; i++) {
			uint32 packets[8];
			uint32 count = write_memory(packets, 0, cs_va(kCsSlotTarget, i),
				pattern(10 + k, i));
			put_ib(clients[k]->ibVram, i * kCsIbAlign, packets, count);
		}
	}

	uint64 last[2] = { 0, 0 };
	int failed = 0;
	status_t firstError = B_OK;
	for (int i = 0; i < kCsInterleaved; i++) {
		for (int k = 0; k < 2; k++) {
			status_t status = cs_submit(clients[k]->fd,
				cs_va(kCsSlotIbVram, i * kCsIbAlign), kCsIbAlign, 0, last[k]);
			if (status != B_OK && failed++ == 0)
				firstError = status;
		}
	}
	Check(failed == 0, true, "4: %d interleaved submissions each, %d failed "
		"(%s)", kCsInterleaved, failed, strerror(firstError));

	radeon_gpu_wait wait;
	status_t status = cs_wait(a.fd, last[1], kCsWait, wait);
	Check(status == B_OK && wait.busy == 0, true, "4: descriptor A waited "
		"for B's sequence %" B_PRIu64 ": %s, busy %" B_PRIu32, last[1],
		strerror(status), wait.busy);
	status = cs_wait(a.fd, last[0], 0, wait);
	Check(status == B_OK && wait.busy == 0, true, "4: so A's own last, %"
		B_PRIu64 ", has signalled: %s, busy %" B_PRIu32, last[0],
		strerror(status), wait.busy);

	for (int k = 0; k < 2; k++) {
		const uint32* target = clients[k]->target.cpu;
		int wrong = 0;
		int stray = 0;
		for (int i = 0; i < kCsInterleaved; i++) {
			if (target[i] != pattern(10 + k, i))
				wrong++;
			if (target[kCsInterleaved + i] != kBoPoison)
				stray++;
		}
		Check(wrong == 0 && stray == 0, true, "4: descriptor %c: %d of its %d "
			"values wrong, %d writes past them", 'A' + k, wrong,
			kCsInterleaved, stray);
	}
	cs_close(b);
}


// Puts and submits an IB that waits until the poll dword holds kCsRelease,
// then writes `value` to `va`.
static bool
submit_waiting_ib(CsClient& client, uint32 offset, uint64 va, uint32 value,
	uint64& sequence, const char* what)
{
	client.poll.cpu[0] = 0;
	uint32 packets[16];
	uint32 count = wait_memory(packets, 0, va_slot(kCsSlotPoll), kCsRelease);
	count = write_memory(packets, count, va, value);
	count = put_ib(client.ibVram, offset, packets, count);
	status_t status = cs_submit(client.fd, cs_va(kCsSlotIbVram, offset),
		count, 0, sequence);
	return Check(status == B_OK, false, "%s: CS_SUBMIT: %s", what,
		strerror(status));
}


static void
release_poll(CsClient& client)
{
	((volatile uint32*)client.poll.cpu)[0] = kCsRelease;
	__sync_synchronize();
}


static void
test_cs_busy(CsClient& client)
{
	Step("5: WAIT_REG_MEM on a GTT dword: busy, timeout, release");
	volatile uint32* target = client.target.cpu;
	target[kCsWaitIndex] = kBoPoison;
	uint32 value = pattern(5, 0);
	uint64 sequence;
	if (!submit_waiting_ib(client, kCsWaitIb,
			cs_va(kCsSlotTarget, kCsWaitIndex), value, sequence, "5"))
		return;

	radeon_gpu_wait wait;
	status_t status = cs_wait(client.fd, sequence, 0, wait);
	Check(status == B_OK && wait.busy == 1, true, "5: WAIT with timeout 0: "
		"%s, busy %" B_PRIu32 ", signalled %" B_PRIu64 ", submitted %"
		B_PRIu64, strerror(status), wait.busy, wait.signalled,
		wait.submitted);
	bigtime_t elapsed;
	status = cs_wait(client.fd, sequence, 100000, wait, &elapsed);
	Check(status == B_OK && wait.busy == 1 && elapsed >= 100000, true,
		"5: WAIT with timeout 100 ms: %s, busy %" B_PRIu32 " after %" B_PRId64
		" us", strerror(status), wait.busy, elapsed);
	Check(target[kCsWaitIndex] == kBoPoison, true, "5: the write after the "
		"WAIT_REG_MEM has not happened yet");

	release_poll(client);
	status = cs_wait(client.fd, sequence, kCsWait, wait, &elapsed);
	Check(status == B_OK && wait.busy == 0 && wait.client_state == 0, true,
		"5: released: WAIT %s, busy %" B_PRIu32 ", state %s, after %" B_PRId64
		" us", strerror(status), wait.busy, state_name(wait.client_state),
		elapsed);
	Check(target[kCsWaitIndex] == value, true, "5: then the write arrived (%#"
		B_PRIx32 ")", target[kCsWaitIndex]);
}


// What a test 6b thread does (after `delay`) and reports.
struct CsThread {
	CsClient*		client;
	bool			release;	// else VA_MAP of `handle` at `va`
	uint32			handle;
	uint64			va;
	bigtime_t		delay;
	status_t		status;
	bigtime_t		end;		// when it returned (or released)
	volatile bool	done;
};


static status_t
cs_thread(void* data)
{
	CsThread* request = (CsThread*)data;
	snooze(request->delay);
	if (request->release) {
		request->end = system_time();
		release_poll(*request->client);
		request->status = B_OK;
	} else {
		request->status = va_map(request->client->fd, request->handle,
			kVaReadWrite, request->va, 0, kPageSize);
		request->end = system_time();
	}
	request->done = true;
	return request->status;
}


// Starts a test 6b thread; the request must outlive it (static), since a
// thread blocked in the kernel cannot be stopped.
static thread_id
start_cs_thread(CsThread& request, const char* what)
{
	request.status = B_ERROR;
	request.end = 0;
	request.done = false;
	thread_id thread = spawn_thread(cs_thread, "cs test", B_NORMAL_PRIORITY,
		&request);
	if (Check(thread >= 0, false, "%s: spawn_thread: %s", what,
			strerror(thread)))
		resume_thread(thread);
	return thread;
}


// Waits (bounded) for a test 6b thread; false if it is still blocked.
static bool
join_cs_thread(thread_id thread, const char* what)
{
	if (thread < 0)
		return false;
	status_t result;
	status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
		kCsLongWait, &result);
	return Check(status == B_OK, false, "%s: still blocked after %" B_PRId64
		" s", what, kCsLongWait / 1000000);
}


static void
test_cs_free_busy(CsClient& client)
{
	Step("6: BO_FREE of a busy IB's target returns at once");
	radeon_gpu_debug_stats base;
	if (get_stats(client.fd, base) != B_OK)
		return;

	// VRAM, so that DEBUG_STATS shows when its memory is released.
	Bo freed;
	if (!bo_create(client.fd, kCsFreedSize, 0, RADEON_GPU_DOMAIN_VRAM, freed,
			"6")
		|| !bo_map_cpu(client.fd, freed, "6")) {
		bo_free(client.fd, freed, "6");
		return;
	}
	radeon_gpu_debug_stats created;
	status_t status = va_map(client.fd, freed.handle, kVaReadWrite,
		va_slot(kCsSlotFreed), 0, freed.size);
	uint64 sequence;
	if (!Check(status == B_OK, false, "6: VA_MAP: %s", strerror(status))
		|| get_stats(client.fd, created) != B_OK
		|| !submit_waiting_ib(client, kCsFreeIb, va_slot(kCsSlotFreed),
			pattern(6, 0), sequence, "6")) {
		bo_free(client.fd, freed, "6");
		return;
	}

	radeon_gpu_wait wait;
	status = cs_wait(client.fd, sequence, 0, wait);
	Check(status == B_OK && wait.busy == 1, true, "6: the IB waits: %s, busy %"
		B_PRIu32, strerror(status), wait.busy);

	bigtime_t start = system_time();
	status = bo_free_raw(client.fd, freed.handle);
	bigtime_t elapsed = system_time() - start;
	uint32 handle = freed.handle;
	area_id area = freed.area;
	freed.handle = 0;
	Check(status == B_OK && elapsed < kCsQuick, true, "6: BO_FREE while the "
		"IB waits: %s after %" B_PRId64 " us (limit %" B_PRId64 ")",
		strerror(status), elapsed, kCsQuick);

	radeon_gpu_bo_map_cpu map;
	status = bo_map_cpu_raw(client.fd, handle, map);
	Check(status != B_OK, true, "6: BO_MAP_CPU of the freed handle at once: "
		"%s", strerror(status));
	status = bo_free_raw(client.fd, handle);
	Check(status != B_OK, true, "6: BO_FREE of it again: %s",
		strerror(status));
	area_info info;
	Check(get_area_info(area, &info) != B_OK, true, "6: its area is gone at "
		"once");
	radeon_gpu_debug_stats stats;
	if (get_stats(client.fd, stats) == B_OK) {
		Check(stats.free_bytes == created.free_bytes
				&& stats.allocations == created.allocations, true,
			"6: its memory stays allocated while the IB waits (free %"
			B_PRIu64 " KB, %" B_PRIu32 " allocations; with it %" B_PRIu64
			" KB, %" B_PRIu32 ")", stats.free_bytes / kKilobyte,
			stats.allocations, created.free_bytes / kKilobyte,
			created.allocations);
	}

	release_poll(client);
	status = cs_wait(client.fd, sequence, kCsWait, wait);
	Check(status == B_OK && wait.busy == 0 && wait.client_state == 0, true,
		"6: released: WAIT %s, busy %" B_PRIu32 ", state %s",
		strerror(status), wait.busy, state_name(wait.client_state));
	// The next ioctl, this one, releases the BO's memory. The page table
	// its VA_MAP may have added stays (tables are kept), so compare with
	// the state while it existed, not with the one before it was made.
	if (get_stats(client.fd, stats) == B_OK) {
		Check(stats.free_bytes == created.free_bytes + freed.size
				&& stats.allocations == created.allocations - 1, true,
			"6: then released: free %" B_PRIu64 " KB, %" B_PRIu32
			" allocations (with the BO: %" B_PRIu64 " KB, %" B_PRIu32
			"; the BO %" B_PRIu64 " KB; before it: %" B_PRIu64 " KB)",
			stats.free_bytes / kKilobyte, stats.allocations,
			created.free_bytes / kKilobyte, created.allocations,
			freed.size / kKilobyte, base.free_bytes / kKilobyte);
	}
	status = cs_submit(client.fd, cs_va(kCsSlotIbVram, kCsNopIb),
		kCsIbAlign, handle, sequence);
	Check(status != B_OK, true, "6: the freed handle as user fence: %s",
		strerror(status));
}


static void
test_cs_unmap_busy(CsClient& client)
{
	Step("6b: VA_UNMAP of a busy IB's target, mapping and submitting after");
	Bo first;
	Bo second;
	if (!bo_create(client.fd, kPageSize, 0, RADEON_GPU_DOMAIN_GTT, first,
			"6b")
		|| !bo_map_cpu(client.fd, first, "6b")
		|| !bo_create(client.fd, kPageSize, 0, RADEON_GPU_DOMAIN_GTT, second,
			"6b")
		|| !bo_map_cpu(client.fd, second, "6b")) {
		bo_free(client.fd, first, "6b");
		bo_free(client.fd, second, "6b");
		return;
	}
	uint64 va = va_slot(kCsSlotUnmap);
	uint32 value = pattern(6, 1);
	first.cpu[0] = kBoPoison;
	second.cpu[0] = kBoPoison;
	status_t status = va_map(client.fd, first.handle, kVaReadWrite, va, 0,
		kPageSize);
	uint64 sequence;
	if (!Check(status == B_OK, false, "6b: VA_MAP: %s", strerror(status))
		|| !submit_waiting_ib(client, kCsUnmapIb, va, value, sequence,
			"6b")) {
		bo_free(client.fd, first, "6b");
		bo_free(client.fd, second, "6b");
		return;
	}

	radeon_gpu_wait wait;
	status = cs_wait(client.fd, sequence, 0, wait);
	Check(status == B_OK && wait.busy == 1, true, "6b: the IB waits: %s, "
		"busy %" B_PRIu32, strerror(status), wait.busy);

	bigtime_t start = system_time();
	status = va_unmap(client.fd, va, kPageSize);
	bigtime_t elapsed = system_time() - start;
	Check(status == B_OK && elapsed < kCsQuick, true, "6b: VA_UNMAP while "
		"the IB waits: %s after %" B_PRId64 " us", strerror(status), elapsed);

	radeon_gpu_debug_copy_test copy;
	start = system_time();
	status = copy_test(client.fd, va, va_slot(kCsSlotTarget), kPageSize,
		copy);
	elapsed = system_time() - start;
	Check(status == B_BAD_ADDRESS && elapsed < kCsQuick, true, "6b: COPY_TEST"
		" from the unmapped range: %s after %" B_PRId64 " us",
		strerror(status), elapsed);

	// VA_MAP over the dying range waits for the IB; so does any CS_SUBMIT.
	static CsThread sMap;
	sMap.client = &client;
	sMap.release = false;
	sMap.handle = second.handle;
	sMap.va = va;
	sMap.delay = 0;
	thread_id mapThread = start_cs_thread(sMap, "6b: VA_MAP");
	snooze(300000);
	Check(!sMap.done, true, "6b: VA_MAP of another BO there blocks while "
		"the IB waits (%s after 300 ms: %s)",
		sMap.done ? "returned" : "still blocked", strerror(sMap.status));

	static CsThread sRelease;
	sRelease.client = &client;
	sRelease.release = true;
	sRelease.delay = 300000;
	thread_id releaseThread = start_cs_thread(sRelease, "6b: release");
	if (releaseThread < 0)
		release_poll(client);
	uint64 next;
	start = system_time();
	status = cs_submit(client.fd, cs_va(kCsSlotIbVram, kCsNopIb), kCsIbAlign,
		0, next);
	bigtime_t end = system_time();
	join_cs_thread(releaseThread, "6b: the releasing thread");
	Check(status == B_OK && sRelease.done && end >= sRelease.end, true,
		"6b: CS_SUBMIT right after the unmap: %s, returned %" B_PRId64
		" us after the release (%" B_PRId64 " ms after the call)",
		strerror(status), end - sRelease.end, (end - start) / 1000);
	status = cs_wait(client.fd, sequence, 0, wait);
	Check(status == B_OK && wait.busy == 0, true, "6b: so the IB had "
		"finished: %s, busy %" B_PRIu32, strerror(status), wait.busy);
	if (!join_cs_thread(mapThread, "6b: VA_MAP")) {
		bo_free(client.fd, first, "6b");
		return;
	}
	Check(sMap.status == B_OK && sMap.end >= sRelease.end, true, "6b: VA_MAP"
		" then succeeded: %s, %" B_PRId64 " us after the release",
		strerror(sMap.status), sMap.end - sRelease.end);
	Check(first.cpu[0] == value, true, "6b: the IB's write reached the "
		"unmapped BO through the PTEs kept for it (%#" B_PRIx32 ")",
		first.cpu[0]);

	if (sMap.status == B_OK) {
		uint32 packets[8];
		uint32 count = write_memory(packets, 0, va, pattern(6, 2));
		count = put_ib(client.ibVram, kCsRemapIb, packets, count);
		status = cs_submit(client.fd, cs_va(kCsSlotIbVram, kCsRemapIb), count,
			0, next);
		if (status == B_OK)
			status = cs_wait(client.fd, next, kCsWait, wait);
		Check(status == B_OK && wait.busy == 0 && second.cpu[0] == pattern(6, 2)
				&& first.cpu[0] == value, true, "6b: a write to the VA now "
			"reaches the new BO (%#" B_PRIx32 ") and not the old (%#" B_PRIx32
			"): %s", second.cpu[0], first.cpu[0], strerror(status));
	}
	bo_free(client.fd, first, "6b");
	bo_free(client.fd, second, "6b");
}


static void
test_cs_close_busy(CsClient& client, const char* path)
{
	Step("7: %d CP DMA copies of 1 MB, closing at once", kCsCopies);
	CsClient d;
	if (!cs_open(path, d, "7"))
		return;
	Bo source;
	Bo destination;
	if (!bo_create(d.fd, kMegabyte, 0, RADEON_GPU_DOMAIN_VRAM, source, "7")
		|| !bo_create(d.fd, kMegabyte, 0, RADEON_GPU_DOMAIN_VRAM, destination,
			"7")) {
		cs_close(d);
		return;
	}
	status_t status = va_map(d.fd, source.handle, RADEON_GPU_VA_READ,
		va_slot(kCsSlotCopySource), 0, kMegabyte);
	if (status == B_OK) {
		status = va_map(d.fd, destination.handle, kVaReadWrite,
			va_slot(kCsSlotCopyDestination), 0, kMegabyte);
	}
	if (!Check(status == B_OK, false, "7: VA_MAP: %s", strerror(status))) {
		cs_close(d);
		return;
	}

	uint64 from = va_slot(kCsSlotCopySource);
	uint64 to = va_slot(kCsSlotCopyDestination);
	uint32 packets[8];
	uint32 count = 0;
	packets[count++] = packet3(kPacketDmaData, 5);
	packets[count++] = kDmaDataCpSync;
	packets[count++] = (uint32)from;
	packets[count++] = (uint32)(from >> 32);
	packets[count++] = (uint32)to;
	packets[count++] = (uint32)(to >> 32);
	packets[count++] = (uint32)kMegabyte;
	count = put_ib(d.ibGtt, 0, packets, count);

	int submitted = 0;
	uint64 sequence = 0;
	for (; submitted < kCsCopies; submitted++) {
		status = cs_submit(d.fd, va_slot(kCsSlotIbGtt), count, 0, sequence);
		if (status != B_OK)
			break;
	}
	bigtime_t start = system_time();
	cs_close(d);
	bigtime_t closeTime = system_time() - start;
	Check(submitted == kCsCopies, true, "7: %d of %d copies submitted (%s); "
		"close took %" B_PRId64 " ms", submitted, kCsCopies, strerror(status),
		closeTime / 1000);

	radeon_gpu_wait wait;
	status = cs_wait(client.fd, sequence, 0, wait);
	Check(status == B_OK && wait.busy == 0, true, "7: the closed descriptor's "
		"last copy (%" B_PRIu64 ") has signalled: %s, busy %" B_PRIu32,
		sequence, strerror(status), wait.busy);
	cs_basic(client, false, 7, pattern(7, 0), "7: afterwards");
}


static void
test_cs_rejects(CsClient& client, const char* path)
{
	Step("8: CS_SUBMIT and WAIT refuse bad input");
	// The user fence may be in GTT too, but it must lie in a writeable
	// mapping of the BO: a BO mapped READ | EXECUTE only (the GTT IB BO)
	// and one not mapped at all are refused.
	enum { kFenceNone, kFenceVram, kFenceNoWrite, kFenceUnmapped,
		kFenceUnknown };
	static const struct {
		const char*	what;
		int32		slot;
		uint32		offset;		// bytes into the slot
		uint32		dwords;
		uint32		ibCount;
		uint32		ibFlags;
		uint32		flags;
		int			fence;
		uint32		fenceOffset;
		uint32		reserved;	// index + 1 of _reserved[] set to 1, or 0
		status_t	expected;
		status_t	alternative;	// also accepted; kAnyError: any error
	} kRejects[] = {
		{ "unmapped IB address", kCsSlotUnmapped, 0, 8, 1, 0, 0, kFenceNone,
			0, 0, B_BAD_ADDRESS, B_BAD_ADDRESS },
		{ "IB mapped without EXECUTE", kCsSlotTarget, 0, 8, 1, 0, 0,
			kFenceNone, 0, 0, B_BAD_ADDRESS, B_BAD_ADDRESS },
		{ "IB running past its mapping", kCsSlotIbVram, kCsIbSize - 16, 8, 1,
			0, 0, kFenceNone, 0, 0, B_BAD_ADDRESS, B_BAD_ADDRESS },
		{ "IB address not 4-byte aligned", kCsSlotIbVram, kCsNopIb * 4 + 2,
			8, 1, 0, 0, kFenceNone, 0, 0, B_BAD_VALUE, B_BAD_ADDRESS },
		{ "0 dwords", kCsSlotIbVram, kCsNopIb * 4, 0, 1, 0, 0, kFenceNone, 0,
			0, B_BAD_VALUE, B_BAD_VALUE },
		{ "0x100000 dwords", kCsSlotIbVram, kCsNopIb * 4,
			RADEON_GPU_CS_MAX_IB_DWORDS + 1, 1, 0, 0, kFenceNone, 0, 0,
			B_BAD_VALUE, B_BAD_ADDRESS },
		{ "ib_count 0", kCsSlotIbVram, kCsNopIb * 4, 8, 0, 0, 0, kFenceNone,
			0, 0, B_BAD_VALUE, B_BAD_VALUE },
		{ "ib_count 5", kCsSlotIbVram, kCsNopIb * 4, 8,
			RADEON_GPU_CS_MAX_IBS + 1, 0, 0, kFenceNone, 0, 0, B_BAD_VALUE,
			B_BAD_VALUE },
		{ "IB flags 1", kCsSlotIbVram, kCsNopIb * 4, 8, 1, 1, 0, kFenceNone,
			0, 0, B_BAD_VALUE, B_BAD_VALUE },
		{ "flags 1", kCsSlotIbVram, kCsNopIb * 4, 8, 1, 0, 1, kFenceNone, 0,
			0, B_BAD_VALUE, B_BAD_VALUE },
		{ "_reserved[0] 1", kCsSlotIbVram, kCsNopIb * 4, 8, 1, 0, 0,
			kFenceNone, 0, 1, B_BAD_VALUE, B_BAD_VALUE },
		{ "_reserved[1] 1", kCsSlotIbVram, kCsNopIb * 4, 8, 1, 0, 0,
			kFenceNone, 0, 2, B_BAD_VALUE, B_BAD_VALUE },
		{ "user fence in a BO mapped without WRITE", kCsSlotIbVram,
			kCsNopIb * 4, 8, 1, 0, 0, kFenceNoWrite, 0, 0, B_BAD_VALUE,
			B_BAD_VALUE },
		{ "user fence in a BO not mapped on the GPU", kCsSlotIbVram,
			kCsNopIb * 4, 8, 1, 0, 0, kFenceUnmapped, 0, 0, B_BAD_VALUE,
			B_BAD_VALUE },
		{ "user fence handle unknown", kCsSlotIbVram, kCsNopIb * 4, 8, 1, 0,
			0, kFenceUnknown, 0, 0, B_BAD_VALUE, kAnyError },
		{ "user fence offset 4", kCsSlotIbVram, kCsNopIb * 4, 8, 1, 0, 0,
			kFenceVram, 4, 0, B_BAD_VALUE, B_BAD_VALUE },
		{ "user fence offset at the BO's end", kCsSlotIbVram, kCsNopIb * 4,
			8, 1, 0, 0, kFenceVram, kPageSize, 0, B_BAD_VALUE, B_BAD_VALUE },
		{ "user fence offset past the BO", kCsSlotIbVram, kCsNopIb * 4, 8, 1,
			0, 0, kFenceVram, 2 * kPageSize, 0, B_BAD_VALUE, B_BAD_VALUE },
	};

	Bo unmapped;
	if (!bo_create(client.fd, kPageSize, 0, RADEON_GPU_DOMAIN_GTT, unmapped,
			"8"))
		return;

	radeon_gpu_wait wait;
	status_t status = cs_wait(client.fd, 0, 0, wait);
	uint64 submitted = wait.submitted;
	Check(status == B_OK, false, "8: WAIT for sequence 0: %s",
		strerror(status));

	for (size_t i = 0; i < sizeof(kRejects) / sizeof(kRejects[0]); i++) {
		const auto& reject = kRejects[i];
		radeon_gpu_cs_ib ibs[RADEON_GPU_CS_MAX_IBS + 1];
		for (int32 j = 0; j <= RADEON_GPU_CS_MAX_IBS; j++) {
			ibs[j].va = cs_va(kCsSlotIbVram, kCsNopIb);
			ibs[j].dwords = kCsIbAlign;
			ibs[j].flags = 0;
		}
		ibs[0].va = va_slot(reject.slot) + reject.offset;
		ibs[0].dwords = reject.dwords;
		ibs[0].flags = reject.ibFlags;

		radeon_gpu_cs_submit request;
		memset(&request, 0, sizeof(request));
		request.ibs = (uint64)(addr_t)ibs;
		request.ib_count = reject.ibCount;
		request.flags = reject.flags;
		request.fence_handle = reject.fence == kFenceVram
				? client.fence.handle
			: reject.fence == kFenceNoWrite ? client.ibGtt.handle
			: reject.fence == kFenceUnmapped ? unmapped.handle
			: reject.fence == kFenceUnknown ? kBoUnknownHandle : 0;
		request.fence_offset = reject.fenceOffset;
		if (reject.reserved != 0)
			request._reserved[reject.reserved - 1] = 1;
		status = gpu_ioctl(client.fd, RADEON_GPU_CS_SUBMIT, &request,
			sizeof(request));
		Check(status == reject.expected || status == reject.alternative
				|| (reject.alternative == kAnyError && status != B_OK), true,
			"8: %s: %s (expected %s)", reject.what, strerror(status),
			strerror(reject.expected));
	}

	radeon_gpu_cs_ib ib = { cs_va(kCsSlotIbVram, kCsNopIb), kCsIbAlign, 0 };
	radeon_gpu_cs_submit request;
	memset(&request, 0, sizeof(request));
	request.ibs = (uint64)(addr_t)kKernelPointer;
	request.ib_count = 1;
	status = gpu_ioctl(client.fd, RADEON_GPU_CS_SUBMIT, &request,
		sizeof(request));
	Check(status == B_BAD_ADDRESS, true, "8: IB array at a kernel address: %s",
		strerror(status));
	request.ibs = (uint64)(addr_t)&ib;
	status = gpu_ioctl(client.fd, RADEON_GPU_CS_SUBMIT, &request,
		sizeof(request) - 8);
	Check(status != B_OK, true, "8: CS_SUBMIT with a short length: %s",
		strerror(status));

	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (Check(fd >= 0, false, "8: open: %s", strerror(errno))) {
		uint64 sequence;
		status = cs_submit(fd, ib.va, ib.dwords, 0, sequence);
		Check(status == B_NO_INIT, true, "8: CS_SUBMIT before any VA_MAP: %s",
			strerror(status));
		close(fd);
	}

	status = cs_wait(client.fd, submitted + 1000, 0, wait);
	Check(status == B_BAD_VALUE, true, "8: WAIT for a sequence not issued "
		"yet: %s", strerror(status));
	status = cs_wait(client.fd, 0, 0, wait);
	Check(status == B_OK && wait.submitted == submitted, true, "8: no "
		"refused submission took a sequence (%" B_PRIu64 " before, %" B_PRIu64
		" after)", submitted, wait.submitted);
	bo_free(client.fd, unmapped, "8");
	cs_basic(client, false, 8, pattern(8, 0), "8: afterwards");
}


// Test 9a; returns false if the engine stopped.
static bool
test_cs_privileged(CsClient& client, const char* path)
{
	Step("9a: privileged register writes from a client IB");
	CsClient p;
	if (!cs_open(path, p, "9a"))
		return true;

	uint32 packets[24];
	uint32 count = write_register(packets, 0, kRegVmContext1PageTableBase,
		kPrivilegedValue);
	count = write_memory(packets, count, va_slot(kCsSlotTarget), kCsMarker);
	count = put_ib(p.ibVram, kCsPrivilegedIb, packets, count);
	volatile uint32* target = p.target.cpu;
	target[0] = kBoPoison;
	Log("9a: IB: WRITE_DATA to register %#" B_PRIx32 " "
		"(VM_CONTEXT1_PAGE_TABLE_BASE_ADDR) of %#" B_PRIx32 ", then "
		"WRITE_DATA of a marker to memory", kRegVmContext1PageTableBase,
		kPrivilegedValue);

	radeon_gpu_debug_irq_test before;
	radeon_gpu_debug_irq_test after;
	bool haveBefore = irq_snapshot(client.fd, "9a", before);
	uint64 sequence;
	status_t status = cs_submit(p.fd, cs_va(kCsSlotIbVram, kCsPrivilegedIb),
		count, p.fence.handle, sequence);
	if (!Check(status == B_OK, true, "9a: CS_SUBMIT: %s", strerror(status))) {
		cs_close(p);
		return true;
	}
	radeon_gpu_wait wait;
	bigtime_t elapsed;
	status = cs_wait(p.fd, sequence, kCsLongWait, wait, &elapsed);
	// the fault's interrupt may trail the fence
	snooze(100000);
	bool haveAfter = irq_snapshot(client.fd, "9a", after);
	// read after the snooze, as the fault's interrupt sets it
	uint32 state = client_state(p.fd);
	if (state == ~0U)
		state = wait.client_state;

	bool guilty = (state & RADEON_GPU_CLIENT_GUILTY) != 0;
	bool marker = target[0] == kCsMarker;
	Log("9a: WAIT %s after %" B_PRId64 " ms: busy %" B_PRIu32 ", signalled %"
		B_PRIu64 " (sequence %" B_PRIu64 "), client state %s (100 ms later:"
		" %s); marker %s; user fence %" B_PRIu64, strerror(status),
		elapsed / 1000, wait.busy, wait.signalled, sequence,
		state_name(wait.client_state), state_name(state),
		marker ? "written (the IB ran to its end)" : "not written",
		*user_fence(p));
	if (haveBefore && haveAfter)
		log_irq_delta("9a", before, after);
	Log("9a: whether the register changed is in the kernel's read-back: "
		"check kernel.txt (radeon_hd:)");
	Check(guilty, true, "9a: the privileged write made the client guilty "
		"(%s)", guilty ? "the CP enforces them"
			: marker ? "no fault: the write took effect or was dropped"
			: "nothing happened");

	uint64 dummy;
	status = cs_submit(p.fd, cs_va(kCsSlotIbVram, kCsNopIb), kCsIbAlign, 0,
		dummy);
	if (guilty) {
		Check(status == B_NOT_ALLOWED || status == B_DEV_NOT_READY, true,
			"9a: CS_SUBMIT of the guilty client: %s", strerror(status));
	} else
		Log("9a: CS_SUBMIT afterwards: %s", strerror(status));

	state = client_state(p.fd);
	cs_close(p);
	return state == ~0U || (state & RADEON_GPU_CLIENT_RESET) == 0;
}


static void
test_cs_hang(const char* path)
{
	Step("10: a hang: WAIT_REG_MEM on a value never written");
	CsClient h;
	if (!cs_open(path, h, "10"))
		return;

	h.poll.cpu[0] = 0;
	uint32 packets[8];
	uint32 count = wait_memory(packets, 0, va_slot(kCsSlotPoll), kCsNever);
	count = put_ib(h.ibVram, kCsWaitIb, packets, count);
	bigtime_t start = system_time();
	uint64 sequence;
	status_t status = cs_submit(h.fd, cs_va(kCsSlotIbVram, kCsWaitIb), count,
		0, sequence);
	if (!Check(status == B_OK, true, "10: CS_SUBMIT: %s", strerror(status))) {
		cs_close(h);
		return;
	}
	radeon_gpu_wait wait;
	status = cs_wait(h.fd, sequence, kCsLongWait, wait);
	bigtime_t elapsed = system_time() - start;
	uint32 both = RADEON_GPU_CLIENT_GUILTY | RADEON_GPU_CLIENT_RESET;
	Check(status == B_OK && wait.busy == 0 && (wait.client_state & both)
			== both && elapsed <= kCsHangLimit, true, "10: WAIT %s %" B_PRId64
		" ms after the submission (limit %" B_PRId64 "): busy %" B_PRIu32
		", client state %s, signalled %" B_PRIu64 " (sequence %" B_PRIu64 ")",
		strerror(status), elapsed / 1000, kCsHangLimit / 1000, wait.busy,
		state_name(wait.client_state), wait.signalled, sequence);
	if (status != B_OK || wait.busy != 0) {
		// No hang detection: let the IB finish rather than stay stuck.
		((volatile uint32*)h.poll.cpu)[0] = kCsNever;
		__sync_synchronize();
		status = cs_wait(h.fd, sequence, kCsWait, wait);
		Log("10: released the WAIT_REG_MEM from the CPU: WAIT %s, busy %"
			B_PRIu32, strerror(status), wait.busy);
	}

	uint64 dummy;
	status = cs_submit(h.fd, cs_va(kCsSlotIbVram, kCsNopIb), kCsIbAlign, 0,
		dummy);
	Check(status == B_NOT_ALLOWED || status == B_DEV_NOT_READY, true,
		"10: CS_SUBMIT of the hung client: %s", strerror(status));
	start = system_time();
	cs_close(h);
	Log("10: close took %" B_PRId64 " ms", (system_time() - start) / 1000);
}


static int
test_cs()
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
		return skip_without_debug_ioctls(fd, "--cs");
	bool ok = test_bo_info(fd);
	close(fd);
	if (!ok) {
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}

	Step("BOs and address space of the main descriptor");
	CsClient client;
	if (!cs_open(path, client, "main descriptor")) {
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}

	// brings the engine up if needed
	Step("IRQ_TEST count 0 (IH statistics)");
	radeon_gpu_debug_irq_test irq;
	bool haveIrq = irq_stats(client.fd, "IH before", irq);

	Step("1: WRITE_DATA from a VRAM IB");
	cs_basic(client, false, 1, pattern(1, 0), "1");
	irq_step(client.fd, "1", haveIrq, irq);

	Step("2: WRITE_DATA from a GTT IB");
	cs_basic(client, true, 2, pattern(2, 0), "2");
	irq_step(client.fd, "2", haveIrq, irq);

	test_cs_gtt_fence(client);
	irq_step(client.fd, "2b", haveIrq, irq);

	test_cs_pipeline(client);
	irq_step(client.fd, "3", haveIrq, irq);
	test_cs_two_clients(client, path);
	irq_step(client.fd, "4", haveIrq, irq);
	test_cs_busy(client);
	irq_step(client.fd, "5", haveIrq, irq);
	test_cs_free_busy(client);
	irq_step(client.fd, "6", haveIrq, irq);
	test_cs_unmap_busy(client);
	irq_step(client.fd, "6b", haveIrq, irq);
	test_cs_close_busy(client, path);
	irq_step(client.fd, "7", haveIrq, irq);
	test_cs_rejects(client, path);
	irq_step(client.fd, "8", haveIrq, irq);

	// 9 and 10 may stop the engine for the rest of the boot.
	if (!test_cs_privileged(client, path)) {
		Log("engine stopped after the privileged test: 10 skipped");
		sSkipped++;
	} else {
		Step("9a: a new descriptor afterwards");
		CsClient fresh;
		if (cs_open(path, fresh, "9a: new descriptor")) {
			cs_basic(fresh, false, 9, pattern(9, 0), "9a: new descriptor");
			cs_close(fresh);
		}
		test_cs_hang(path);
	}

	Step("after the last test: close, open, GET_INFO, BO_CREATE");
	uint32 state = client_state(client.fd);
	bool stopped = state != ~0U && (state & RADEON_GPU_CLIENT_RESET) != 0;
	Log("the engine is %s (main descriptor's state %s)",
		stopped ? "stopped" : "running", state_name(state));
	if (stopped) {
		// The main descriptor had a VM before the stop and is not guilty.
		uint64 sequence;
		status_t status = cs_submit(client.fd, cs_va(kCsSlotIbVram, kCsNopIb),
			kCsIbAlign, 0, sequence);
		Check(status == B_DEV_NOT_READY, true, "end: CS_SUBMIT on the main "
			"descriptor with the engine stopped: %s", strerror(status));
	}
	bigtime_t start = system_time();
	cs_close(client);
	Log("closing the main descriptor took %" B_PRId64 " ms",
		(system_time() - start) / 1000);

	if (stopped) {
		// A stopped engine takes no new address spaces: no cs_open().
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (Check(fd >= 0, true, "end: open %s: %s", path,
				fd >= 0 ? "ok" : strerror(errno))) {
			radeon_gpu_info info;
			memset(&info, 0, sizeof(info));
			status_t status = gpu_ioctl(fd, RADEON_GPU_GET_INFO, &info,
				sizeof(info));
			Check(status == B_OK, true, "end: GET_INFO on a new descriptor: "
				"%s", strerror(status));
			Bo bo;
			if (bo_create(fd, kPageSize, 0, RADEON_GPU_DOMAIN_GTT, bo,
					"end")) {
				Check(true, true, "end: BO_CREATE on a new descriptor");
				status = va_map(fd, bo.handle, kVaReadWrite,
					va_slot(kCsSlotTarget), 0, kPageSize);
				Check(status == B_DEV_NOT_READY, true, "end: VA_MAP with the "
					"engine stopped: %s", strerror(status));
			}
			close(fd);
		}
	} else {
		CsClient last;
		if (cs_open(path, last, "end")) {
			radeon_gpu_info info;
			memset(&info, 0, sizeof(info));
			status_t status = gpu_ioctl(last.fd, RADEON_GPU_GET_INFO, &info,
				sizeof(info));
			Check(status == B_OK, true, "end: GET_INFO on a new descriptor: "
				"%s", strerror(status));
			cs_basic(last, false, 10, pattern(10, 0), "end");
			cs_close(last);
		}
	}

	Log("%d checks, %d failed", sChecks, sFailed);
	if (sBusyRetries > 0)
		Log("CS_SUBMIT returned B_BUSY (ring full) %d times", sBusyRetries);
	if (sSkipped > 0)
		Log("%d tests skipped (the engine stopped)", sSkipped);
	return sFailed == 0 ? 0 : 1;
}


//	#pragma mark - --draw


// An ordinary client draws gfx8test's triangle (gfx8/Draw.cpp, proven on
// Stoney from the kernel ring) through the render node alone: its own BOs,
// its own address space, its own IBs. The IB carries all the 3D state a
// fresh client needs, and only what a user IB may write: SET_CONTEXT_REG,
// SET_SH_REG and SET_UCONFIG_REG of registers radeonsi itself emits from
// its IBs on GFX8 (Mesa src/amd/common/ac_cmdbuf.c
// gfx6_init_graphics_preamble_state, src/gallium/drivers/radeonsi
// si_state*.c, si_state_draw.cpp; MIT), and the packets radeonsi sends
// (CONTEXT_CONTROL, CLEAR_STATE, EVENT_WRITE, SURFACE_SYNC, NUM_INSTANCES,
// INDEX_TYPE, DRAW_INDEX_AUTO, EVENT_WRITE_EOP, WRITE_DATA to memory). No
// SET_CONFIG_REG, no register WRITE_DATA, no GRBM_GFX_INDEX.
//
// Not settable here: the tile mode table. CB_COLOR0_ATTRIB picks entry 8,
// which Linux programs as LINEAR_ALIGNED on Stoney; GB_TILE_MODE8 is a
// config register (privileged), and on this Chromebook it boots with a
// tiled mode. If the kernel has not set it, the triangle lands scrambled
// and the checks say so.
//
// The IB writes markers to the client's aux BO along the way (WRITE_DATA
// after each block, an EOP at the end), so a failure shows how far it got.


static const uint32 kDrawWidth = 256;
static const uint32 kDrawHeight = 256;
static const uint64 kDrawTargetSize = 1 * kMegabyte;
	// the 256 KB picture and room behind it: a target the CB treats as
	// tiled (see above) may write past 256 KB, and must not fault
static const uint32 kDrawClear = 0xff1a237e;	// B_RGB32, dark blue
static const uint32 kDrawGreen = 0xff00c853;	// gfx8test's kTriangleGreen
static const uint32 kDrawMagenta = 0xffd81b60;
static const int kDrawFrames = 100;
static const uint32 kDrawIbSlotDwords = 1024;
static const uint64 kDrawIbSize = 512 * kKilobyte;
	// kDrawFrames + 1 slots of kDrawIbSlotDwords
static const uint32 kDrawFirstSlot = kDrawFrames;
	// the IB slot and marker slot of the first draw
static const uint64 kDrawAuxSize = 8 * kKilobyte;
static const uint32 kDrawAuxDummy = 0;
	// the first EOP's dword (Mesa's eop_bug_va)
static const uint32 kDrawAuxMarkers = 16;
static const uint32 kDrawAuxStride = 8;
static const uint32 kDrawStages = 5;
static const uint32 kShaderAlignment = 256;
static const uint32 kDrawMaxValues = 4;
	// distinct pixel values a check logs

// The client's GPU address space, in kBoVaSlot slots; both clients use
// the same addresses, so a mix-up of address spaces shows in the pictures.
enum {
	kDrawSlotIb = 0,		// GTT, READ | EXECUTE
	kDrawSlotShaders,		// VRAM, READ | EXECUTE
	kDrawSlotTarget,		// VRAM, READ | WRITE
	kDrawSlotAux,			// GTT, READ | WRITE: the IB's markers
	kDrawSlotFence			// VRAM, READ | WRITE: the user fence
};

// RB+ (Stoney has it) registers the gfx_8_0 headers lack, as in
// gfx8/Draw.cpp: Mesa's amd/registers R_028754 - R_028760.
static const uint32 kRegSxPsDownconvert = 0xa1d5;
static const uint32 kRegSxBlendOptEpsilon = 0xa1d6;
static const uint32 kRegSxBlendOptControl = 0xa1d7;
static const uint32 kRegSxMrt0BlendOpt = 0xa1d8;
static const uint32 kSxOptCombBlendDisabled = 7;
static const uint32 kSxMrtBlendOptColorCombFcnShift = 8;
static const uint32 kSxMrtBlendOptAlphaCombFcnShift = 24;
static const uint32 kLinearAlignedTileIndex = 8;


struct DrawTriangle {
	float	x[3];
	float	y[3];
};

// The triangle of gfx8test's draw, apex up, and the second client's,
// apex down: where one has its triangle the other has clear colour.
static const DrawTriangle kDrawTriangleA = {
	{ 128.0f, 232.0f, 24.0f }, { 24.0f, 216.0f, 216.0f }
};
static const DrawTriangle kDrawTriangleB = {
	{ 24.0f, 232.0f, 128.0f }, { 40.0f, 40.0f, 232.0f }
};


struct DrawClient {
	const char*		name;
	int				fd;
	Bo				ib;
	Bo				shaders;
	Bo				target;
	Bo				aux;
	Bo				fence;		// VRAM: the user fence at offset 0, mapped
								// writeable (the kernel writes it through
								// the client's address space)
	uint64			vsVa;
	uint64			psVa;
	DrawTriangle	triangle;
};

// What a check of the render target found.
struct DrawResult {
	uint32	inside;			// pixels well inside the triangle
	uint32	insideWrong;	// ... not of the triangle's colour
	uint32	outside;		// pixels well outside
	uint32	outsideWrong;	// ... not of the clear colour
	uint32	edge;			// within a pixel of an edge: either colour
	uint32	edgeOther;		// ... of neither colour
	uint32	ownTotal;		// every pixel of the triangle's colour
	uint32	clearTotal;
	int32	firstWrongX;
	int32	firstWrongY;
	uint32	firstWrongValue;
};

struct IbWriter {
	uint32*	dwords;
	uint32	count;
	uint32	max;
	bool	log;
	bool	overflow;
};


static inline uint32
float_bits(float value)
{
	uint32 bits;
	memcpy(&bits, &value, sizeof(bits));
	return bits;
}


static inline uint32
draw_marker(uint32 slot, uint32 stage)
{
	return 0x4d000000 | (slot << 8) | stage;
}


static inline uint32
draw_aux_index(uint32 slot, uint32 stage)
{
	// stages 1..kDrawStages
	return kDrawAuxMarkers + slot * kDrawAuxStride + stage - 1;
}


static void
ib_put(IbWriter& ib, uint32 value)
{
	if (ib.count < ib.max)
		ib.dwords[ib.count++] = value;
	else
		ib.overflow = true;
}


// SET_CONTEXT_REG / SET_SH_REG / SET_UCONFIG_REG of one register, with an
// index in the offset dword's top bits where radeonsi uses one.
static void
ib_set_reg(IbWriter& ib, const char* space, uint32 opcode, uint32 start,
	const char* name, uint32 reg, uint32 value, uint32 index = 0)
{
	ib_put(ib, packet3(opcode, 1));
	ib_put(ib, (reg - start) | (index << 28));
	ib_put(ib, value);
	if (ib.log) {
		Log("draw: IB %4" B_PRIu32 ": %s %s (0x%04" B_PRIx32 "%s) = 0x%08"
			B_PRIx32, ib.count - 3, space, name, reg,
			index != 0 ? ", index 1" : "", value);
	}
}

#define IB_CONTEXT(reg, value) \
	ib_set_reg(ib, "context", PACKET3_SET_CONTEXT_REG, \
		PACKET3_SET_CONTEXT_REG_START, #reg, mm##reg, value)
#define IB_SH(reg, value) \
	ib_set_reg(ib, "sh", PACKET3_SET_SH_REG, PACKET3_SET_SH_REG_START, \
		#reg, mm##reg, value)
#define IB_UCONFIG(reg, value) \
	ib_set_reg(ib, "uconfig", PACKET3_SET_UCONFIG_REG, \
		PACKET3_SET_UCONFIG_REG_START, #reg, mm##reg, value)


static void
ib_packet(IbWriter& ib, const char* what, uint32 opcode, const uint32* body,
	uint32 count)
{
	uint32 start = ib.count;
	ib_put(ib, packet3(opcode, count - 1));
	for (uint32 i = 0; i < count; i++)
		ib_put(ib, body[i]);
	if (ib.log) {
		char text[200];
		int length = snprintf(text, sizeof(text), "%s:", what);
		for (uint32 i = 0; i < count && length < (int)sizeof(text) - 12; i++)
			length += snprintf(text + length, sizeof(text) - length,
				" 0x%08" B_PRIx32, body[i]);
		Log("draw: IB %4" B_PRIu32 ": %s", start, text);
	}
}


static void
ib_event(IbWriter& ib, const char* what, uint32 event, uint32 index)
{
	uint32 body[1] = { EVENT_TYPE(event) | EVENT_INDEX(index) };
	ib_packet(ib, what, PACKET3_EVENT_WRITE, body, 1);
}


// WRITE_DATA of a marker to the client's aux BO (memory, confirmed, ME).
static void
ib_marker(IbWriter& ib, uint32 slot, uint32 stage)
{
	uint64 va = va_slot(kDrawSlotAux) + draw_aux_index(slot, stage) * 4;
	uint32 body[4] = { kWriteDataDstMemory | kWriteDataConfirm, (uint32)va,
		(uint32)(va >> 32), draw_marker(slot, stage) };
	ib_packet(ib, "WRITE_DATA marker to memory", kPacketWriteData, body, 4);
}


// EVENT_WRITE_EOP CACHE_FLUSH_AND_INV_TS_EVENT with an L2 writeback, 32-bit
// data, no interrupt: what the kernel's fence and radeonsi's GFX8 release
// (ac_emit_cp_release_mem, two EOPs) send.
static void
ib_eop(IbWriter& ib, const char* what, uint64 va, uint32 value)
{
	uint32 body[5] = {
		EVENT_TYPE(CACHE_FLUSH_AND_INV_TS_EVENT) | EVENT_INDEX(5)
			| EOP_TC_ACTION_EN | EOP_TC_WB_ACTION_EN,
		(uint32)va & 0xfffffffc,
		((uint32)(va >> 32) & 0xffff) | DATA_SEL(1) | INT_SEL(0),
		value,
		0
	};
	ib_packet(ib, what, PACKET3_EVENT_WRITE_EOP, body, 5);
}


// Builds the IB of one draw into `dwords`; returns its length, 0 if it
// did not fit. The values are gfx8/Draw.cpp's, which drew this triangle on
// Stoney, with the colour buffer at the client's VA; comments there name
// where each comes from. With `log`, every packet is logged.
static uint32
build_draw_ib(const DrawClient& client, uint32 slot, uint32 color,
	uint32* dwords, uint32 max, bool log)
{
	IbWriter ib = { dwords, 0, max, log, false };

	// si_init_cs_preamble_state on a gfx queue with clear state:
	// CONTEXT_CONTROL with UPDATE_LOAD_ENABLES and UPDATE_SHADOW_ENABLES
	// (load and shadow nothing), then CLEAR_STATE, which resets every
	// context register to the clear state the kernel's ring loaded.
	uint32 control[2] = { 0x80000000, 0x80000000 };
	ib_packet(ib, "CONTEXT_CONTROL", PACKET3_CONTEXT_CONTROL, control, 2);
	uint32 zero[1] = { 0 };
	ib_packet(ib, "CLEAR_STATE", PACKET3_CLEAR_STATE, zero, 1);

	// Earlier work (another client's) drains before the state changes;
	// then the shader caches and the L1/L2 are invalidated for this
	// client's code, as radeonsi's GFX8 barrier does it (SURFACE_SYNC,
	// bit 31: in the ME; ac_emit_cp_acquire_mem).
	ib_event(ib, "EVENT_WRITE PS_PARTIAL_FLUSH", PS_PARTIAL_FLUSH, 4);
	ib_event(ib, "EVENT_WRITE VS_PARTIAL_FLUSH", VS_PARTIAL_FLUSH, 4);
	uint32 sync[4] = {
		0x80000000 | PACKET3_TCL1_ACTION_ENA | PACKET3_TC_ACTION_ENA
			| PACKET3_SH_KCACHE_ACTION_ENA | PACKET3_SH_ICACHE_ACTION_ENA,
		0xffffffff, 0, 0x0000000a
	};
	ib_packet(ib, "SURFACE_SYNC (CP_COHER_CNTL, SIZE, BASE, poll)",
		PACKET3_SURFACE_SYNC, sync, 4);
	ib_marker(ib, slot, 1);

	// --- VGT: VS-PS only.
	IB_CONTEXT(VGT_SHADER_STAGES_EN, 0);
	IB_CONTEXT(VGT_GS_MODE, 0);
	IB_CONTEXT(VGT_PRIMITIVEID_EN, 0);
	IB_CONTEXT(VGT_REUSE_OFF, 0);
	IB_CONTEXT(VGT_VTX_CNT_EN, 0);
	IB_CONTEXT(VGT_LS_HS_CONFIG, 0);
	IB_CONTEXT(VGT_STRMOUT_CONFIG, 0);
	IB_CONTEXT(VGT_MULTI_PRIM_IB_RESET_EN, 0);
	IB_CONTEXT(VGT_MAX_VTX_INDX, 0xffffffff);
	IB_CONTEXT(VGT_MIN_VTX_INDX, 0);
	IB_CONTEXT(VGT_INDX_OFFSET, 0);
	ib_set_reg(ib, "context", PACKET3_SET_CONTEXT_REG,
		PACKET3_SET_CONTEXT_REG_START, "IA_MULTI_VGT_PARAM",
		mmIA_MULTI_VGT_PARAM,
		(127 << IA_MULTI_VGT_PARAM__PRIMGROUP_SIZE__SHIFT)
			| (1 << IA_MULTI_VGT_PARAM__WD_SWITCH_ON_EOP__SHIFT)
			| (2 << IA_MULTI_VGT_PARAM__MAX_PRIMGRP_IN_WAVE__SHIFT), 1);

	// --- PA: window coordinates, no clipping or culling, one sample.
	// Stoney has one SE and one RB: raster config 0 (ac_get_raster_config,
	// radeonsi writes it as a context register on GFX6-8).
	IB_CONTEXT(PA_SC_RASTER_CONFIG, 0);
	IB_CONTEXT(PA_SC_RASTER_CONFIG_1, 0);
	IB_CONTEXT(PA_CL_CLIP_CNTL, PA_CL_CLIP_CNTL__CLIP_DISABLE_MASK
		| PA_CL_CLIP_CNTL__DX_CLIP_SPACE_DEF_MASK);
	IB_CONTEXT(PA_CL_VTE_CNTL, PA_CL_VTE_CNTL__VTX_XY_FMT_MASK
		| PA_CL_VTE_CNTL__VTX_Z_FMT_MASK | PA_CL_VTE_CNTL__VTX_W0_FMT_MASK);
	IB_CONTEXT(PA_CL_VS_OUT_CNTL, 0);
	IB_CONTEXT(PA_CL_GB_VERT_CLIP_ADJ, float_bits(1.0f));
	IB_CONTEXT(PA_CL_GB_VERT_DISC_ADJ, float_bits(1.0f));
	IB_CONTEXT(PA_CL_GB_HORZ_CLIP_ADJ, float_bits(1.0f));
	IB_CONTEXT(PA_CL_GB_HORZ_DISC_ADJ, float_bits(1.0f));
	IB_CONTEXT(PA_SU_VTX_CNTL, (1 << PA_SU_VTX_CNTL__PIX_CENTER__SHIFT)
		| (5 << PA_SU_VTX_CNTL__QUANT_MODE__SHIFT));
	IB_CONTEXT(PA_SU_SC_MODE_CNTL, 0);
	IB_CONTEXT(PA_SU_HARDWARE_SCREEN_OFFSET, 0);
	IB_CONTEXT(PA_SC_MODE_CNTL_0, 0);
	IB_CONTEXT(PA_SC_MODE_CNTL_1, 0);
	IB_CONTEXT(PA_SC_LINE_CNTL, 0);
	IB_CONTEXT(PA_SC_AA_CONFIG, 0);
	IB_CONTEXT(PA_SC_AA_MASK_X0Y0_X1Y0, 0xffffffff);
	IB_CONTEXT(PA_SC_AA_MASK_X0Y1_X1Y1, 0xffffffff);
	IB_CONTEXT(PA_SC_EDGERULE, 0xaa99aaaa);
	IB_CONTEXT(PA_SC_CLIPRECT_RULE, 0xffff);

	uint32 targetBr = (kDrawHeight << 16) | kDrawWidth;
	IB_CONTEXT(PA_SC_SCREEN_SCISSOR_TL, 0);
	IB_CONTEXT(PA_SC_SCREEN_SCISSOR_BR, targetBr);
	IB_CONTEXT(PA_SC_WINDOW_OFFSET, 0);
	IB_CONTEXT(PA_SC_WINDOW_SCISSOR_TL,
		PA_SC_WINDOW_SCISSOR_TL__WINDOW_OFFSET_DISABLE_MASK);
	IB_CONTEXT(PA_SC_WINDOW_SCISSOR_BR, targetBr);
	IB_CONTEXT(PA_SC_GENERIC_SCISSOR_TL,
		PA_SC_GENERIC_SCISSOR_TL__WINDOW_OFFSET_DISABLE_MASK);
	IB_CONTEXT(PA_SC_GENERIC_SCISSOR_BR, targetBr);
	IB_CONTEXT(PA_SC_VPORT_SCISSOR_0_TL,
		PA_SC_VPORT_SCISSOR_0_TL__WINDOW_OFFSET_DISABLE_MASK);
	IB_CONTEXT(PA_SC_VPORT_SCISSOR_0_BR, targetBr);
	IB_CONTEXT(PA_SC_VPORT_ZMIN_0, float_bits(0.0f));
	IB_CONTEXT(PA_SC_VPORT_ZMAX_0, float_bits(1.0f));

	// --- SPI: one parameter, POS0 4 components, PS with PERSP_CENTER only,
	// MRT0 as 32_ABGR, no Z export.
	IB_CONTEXT(SPI_VS_OUT_CONFIG, 0);
	IB_CONTEXT(SPI_SHADER_POS_FORMAT, SPI_SHADER_4COMP);
	IB_CONTEXT(SPI_PS_INPUT_ENA, SPI_PS_INPUT_ENA__PERSP_CENTER_ENA_MASK);
	IB_CONTEXT(SPI_PS_INPUT_ADDR, SPI_PS_INPUT_ADDR__PERSP_CENTER_ENA_MASK);
	IB_CONTEXT(SPI_PS_IN_CONTROL, 0);
	IB_CONTEXT(SPI_PS_INPUT_CNTL_0, 0);
	IB_CONTEXT(SPI_BARYC_CNTL, SPI_BARYC_CNTL__FRONT_FACE_ALL_BITS_MASK);
	IB_CONTEXT(SPI_SHADER_Z_FORMAT, 0);
	IB_CONTEXT(SPI_SHADER_COL_FORMAT,
		SPI_SHADER_32_ABGR << SPI_SHADER_COL_FORMAT__COL0_EXPORT_FORMAT__SHIFT);

	// --- CB: MRT0 only, no blending, ROP3 copy; RB+ off for MRT0.
	IB_CONTEXT(CB_SHADER_MASK, 0xf);
	IB_CONTEXT(CB_TARGET_MASK, 0xf);
	IB_CONTEXT(CB_COLOR_CONTROL, (CB_NORMAL << CB_COLOR_CONTROL__MODE__SHIFT)
		| (0xcc << CB_COLOR_CONTROL__ROP3__SHIFT));
	IB_CONTEXT(CB_BLEND0_CONTROL, 0);
	ib_set_reg(ib, "context", PACKET3_SET_CONTEXT_REG,
		PACKET3_SET_CONTEXT_REG_START, "SX_PS_DOWNCONVERT",
		kRegSxPsDownconvert, 0);
	ib_set_reg(ib, "context", PACKET3_SET_CONTEXT_REG,
		PACKET3_SET_CONTEXT_REG_START, "SX_BLEND_OPT_EPSILON",
		kRegSxBlendOptEpsilon, 0);
	ib_set_reg(ib, "context", PACKET3_SET_CONTEXT_REG,
		PACKET3_SET_CONTEXT_REG_START, "SX_BLEND_OPT_CONTROL",
		kRegSxBlendOptControl, 0);
	ib_set_reg(ib, "context", PACKET3_SET_CONTEXT_REG,
		PACKET3_SET_CONTEXT_REG_START, "SX_MRT0_BLEND_OPT",
		kRegSxMrt0BlendOpt,
		(kSxOptCombBlendDisabled << kSxMrtBlendOptColorCombFcnShift)
			| (kSxOptCombBlendDisabled << kSxMrtBlendOptAlphaCombFcnShift));

	// The colour buffer: the client's target, linear aligned (tile mode
	// index 8), 8888 UNORM, B, G, R, A in memory (SWAP_ALT), no CMASK,
	// FMASK or DCC. CB_COLOR0_BASE holds VA bits 39..8.
	uint64 targetVa = va_slot(kDrawSlotTarget);
	uint32 base = (uint32)(targetVa >> 8);
	uint32 pitchTileMax = kDrawWidth / 8 - 1;
	uint32 sliceTileMax = kDrawWidth * kDrawHeight / 64 - 1;
	IB_CONTEXT(CB_COLOR0_BASE, base);
	IB_CONTEXT(CB_COLOR0_PITCH,
		(pitchTileMax << CB_COLOR0_PITCH__TILE_MAX__SHIFT)
		| (pitchTileMax << CB_COLOR0_PITCH__FMASK_TILE_MAX__SHIFT));
	IB_CONTEXT(CB_COLOR0_SLICE,
		sliceTileMax << CB_COLOR0_SLICE__TILE_MAX__SHIFT);
	IB_CONTEXT(CB_COLOR0_VIEW, 0);
	IB_CONTEXT(CB_COLOR0_INFO,
		(COLOR_8_8_8_8 << CB_COLOR0_INFO__FORMAT__SHIFT)
		| (NUMBER_UNORM << CB_COLOR0_INFO__NUMBER_TYPE__SHIFT)
		| (SWAP_ALT << CB_COLOR0_INFO__COMP_SWAP__SHIFT)
		| CB_COLOR0_INFO__BLEND_CLAMP_MASK
		| CB_COLOR0_INFO__SIMPLE_FLOAT_MASK);
	IB_CONTEXT(CB_COLOR0_ATTRIB,
		(kLinearAlignedTileIndex << CB_COLOR0_ATTRIB__TILE_MODE_INDEX__SHIFT)
		| (kLinearAlignedTileIndex
			<< CB_COLOR0_ATTRIB__FMASK_TILE_MODE_INDEX__SHIFT));
	IB_CONTEXT(CB_COLOR0_DCC_CONTROL, 0);
	IB_CONTEXT(CB_COLOR0_CMASK, base);
	IB_CONTEXT(CB_COLOR0_CMASK_SLICE, 0);
	IB_CONTEXT(CB_COLOR0_FMASK, base);
	IB_CONTEXT(CB_COLOR0_FMASK_SLICE, sliceTileMax);

	// --- DB: off.
	IB_CONTEXT(DB_RENDER_CONTROL, 0);
	IB_CONTEXT(DB_RENDER_OVERRIDE,
		(FORCE_DISABLE << DB_RENDER_OVERRIDE__FORCE_HIZ_ENABLE__SHIFT)
		| (FORCE_DISABLE << DB_RENDER_OVERRIDE__FORCE_HIS_ENABLE0__SHIFT)
		| (FORCE_DISABLE << DB_RENDER_OVERRIDE__FORCE_HIS_ENABLE1__SHIFT));
	IB_CONTEXT(DB_DEPTH_CONTROL, 0);
	IB_CONTEXT(DB_STENCIL_CONTROL, 0);
	IB_CONTEXT(DB_Z_INFO, 0);
	IB_CONTEXT(DB_STENCIL_INFO, 0);
	IB_CONTEXT(DB_SHADER_CONTROL,
		EARLY_Z_THEN_LATE_Z << DB_SHADER_CONTROL__Z_ORDER__SHIFT);
	ib_marker(ib, slot, 2);

	// --- Shaders (CLEAR_STATE does not touch SH registers: all of them).
	// VS user SGPRs: the vertices; PS user SGPRs: the colour.
	IB_SH(SPI_SHADER_PGM_LO_VS, (uint32)(client.vsVa >> 8));
	IB_SH(SPI_SHADER_PGM_HI_VS, (uint32)(client.vsVa >> 40));
	IB_SH(SPI_SHADER_PGM_RSRC1_VS, gfx8::kTriangleVs.rsrc1);
	IB_SH(SPI_SHADER_PGM_RSRC2_VS, gfx8::kTriangleVs.rsrc2);
	IB_SH(SPI_SHADER_PGM_RSRC3_VS,
		(0xffff << SPI_SHADER_PGM_RSRC3_VS__CU_EN__SHIFT)
		| (0x3f << SPI_SHADER_PGM_RSRC3_VS__WAVE_LIMIT__SHIFT));
	IB_SH(SPI_SHADER_LATE_ALLOC_VS, 0);
	for (uint32 i = 0; i < 3; i++) {
		ib_set_reg(ib, "sh", PACKET3_SET_SH_REG, PACKET3_SET_SH_REG_START,
			"SPI_SHADER_USER_DATA_VS_n (x)", mmSPI_SHADER_USER_DATA_VS_0
				+ 2 * i, float_bits(client.triangle.x[i]));
		ib_set_reg(ib, "sh", PACKET3_SET_SH_REG, PACKET3_SET_SH_REG_START,
			"SPI_SHADER_USER_DATA_VS_n (y)", mmSPI_SHADER_USER_DATA_VS_0
				+ 2 * i + 1, float_bits(client.triangle.y[i]));
	}

	float rgba[4] = {
		((color >> 16) & 0xff) / 255.0f,
		((color >> 8) & 0xff) / 255.0f,
		(color & 0xff) / 255.0f,
		((color >> 24) & 0xff) / 255.0f
	};
	IB_SH(SPI_SHADER_PGM_LO_PS, (uint32)(client.psVa >> 8));
	IB_SH(SPI_SHADER_PGM_HI_PS, (uint32)(client.psVa >> 40));
	IB_SH(SPI_SHADER_PGM_RSRC1_PS, gfx8::kConstantPs.rsrc1);
	IB_SH(SPI_SHADER_PGM_RSRC2_PS, gfx8::kConstantPs.rsrc2);
	IB_SH(SPI_SHADER_PGM_RSRC3_PS,
		(0xffff << SPI_SHADER_PGM_RSRC3_PS__CU_EN__SHIFT)
		| (0x3f << SPI_SHADER_PGM_RSRC3_PS__WAVE_LIMIT__SHIFT));
	for (uint32 i = 0; i < 4; i++) {
		ib_set_reg(ib, "sh", PACKET3_SET_SH_REG, PACKET3_SET_SH_REG_START,
			"SPI_SHADER_USER_DATA_PS_n", mmSPI_SHADER_USER_DATA_PS_0 + i,
			float_bits(rgba[i]));
	}
	ib_marker(ib, slot, 3);

	// --- The draw (si_emit_draw_packets on GFX8).
	IB_UCONFIG(VGT_PRIMITIVE_TYPE, DI_PT_TRILIST);
	uint32 indexType[1] = { 0 };
	ib_packet(ib, "INDEX_TYPE", PACKET3_INDEX_TYPE, indexType, 1);
	uint32 instances[1] = { 1 };
	ib_packet(ib, "NUM_INSTANCES", PACKET3_NUM_INSTANCES, instances, 1);
	uint32 draw[2] = { 3,
		DI_SRC_SEL_AUTO_INDEX << VGT_DRAW_INITIATOR__SOURCE_SELECT__SHIFT };
	ib_packet(ib, "DRAW_INDEX_AUTO (3 vertices)", PACKET3_DRAW_INDEX_AUTO,
		draw, 2);
	ib_marker(ib, slot, 4);

	// --- End: flush the CB's metadata, then two EOPs (GFX8 needs two for
	// the flushes to be done before the data; ac_emit_cp_release_mem) that
	// write back the CB and the L2; the second writes the last marker. The
	// kernel's fence after the IB flushes the same way.
	ib_event(ib, "EVENT_WRITE FLUSH_AND_INV_CB_META", FLUSH_AND_INV_CB_META,
		0);
	uint64 auxVa = va_slot(kDrawSlotAux);
	ib_eop(ib, "EVENT_WRITE_EOP (dummy)", auxVa + kDrawAuxDummy * 4, 0);
	ib_eop(ib, "EVENT_WRITE_EOP marker",
		auxVa + draw_aux_index(slot, kDrawStages) * 4,
		draw_marker(slot, kDrawStages));

	if (ib.overflow) {
		Log("draw: the IB needs more than %" B_PRIu32 " dwords", max);
		return 0;
	}
	if (log)
		Log("draw: IB: %" B_PRIu32 " dwords", ib.count);
	return ib.count;
}


static void
draw_close(DrawClient& client)
{
	if (client.fd >= 0)
		close(client.fd);
	client.fd = -1;
}


static void
fill_target(const DrawClient& client, uint32 value)
{
	volatile uint32* pixels = client.target.cpu;
	for (uint32 i = 0; i < kDrawWidth * kDrawHeight; i++)
		pixels[i] = value;
	__sync_synchronize();
}


// Opens a client: its BOs, the shaders and the clear colour written
// through the CPU before the GPU mappings (VA_MAP flushes the HDP after
// it), then mapped at the same VAs for every client.
static bool
draw_open(const char* path, DrawClient& client, const char* name,
	const DrawTriangle& triangle)
{
	memset(&client, 0, sizeof(client));
	client.name = name;
	client.triangle = triangle;
	client.fd = open(path, O_RDWR | O_CLOEXEC);
	if (!Check(client.fd >= 0, true, "%s: open %s: %s", name, path,
			client.fd >= 0 ? "ok" : strerror(errno)))
		return false;

	const struct {
		Bo*		bo;
		uint64	size;
		uint32	domain;
		int32	slot;		// -1: not mapped on the GPU
		uint32	flags;
	} bos[] = {
		{ &client.ib, kDrawIbSize, RADEON_GPU_DOMAIN_GTT, kDrawSlotIb,
			kVaExecute },
		{ &client.shaders, kPageSize, RADEON_GPU_DOMAIN_VRAM,
			kDrawSlotShaders, kVaExecute },
		{ &client.target, kDrawTargetSize, RADEON_GPU_DOMAIN_VRAM,
			kDrawSlotTarget, kVaReadWrite },
		{ &client.aux, kDrawAuxSize, RADEON_GPU_DOMAIN_GTT, kDrawSlotAux,
			kVaReadWrite },
		{ &client.fence, kPageSize, RADEON_GPU_DOMAIN_VRAM, kDrawSlotFence,
			kVaReadWrite },
	};
	for (size_t i = 0; i < B_COUNT_OF(bos); i++) {
		if (!bo_create(client.fd, bos[i].size, 0, bos[i].domain,
				*bos[i].bo, name)
			|| !bo_map_cpu(client.fd, *bos[i].bo, name)) {
			draw_close(client);
			return false;
		}
	}

	const gfx8::ShaderBinary& vs = gfx8::kTriangleVs;
	const gfx8::ShaderBinary& ps = gfx8::kConstantPs;
	uint32 psOffset = round_up(vs.dwords * 4, kShaderAlignment);
	volatile uint32* code = client.shaders.cpu;
	for (uint32 i = 0; i < vs.dwords; i++)
		code[i] = vs.code[i];
	for (uint32 i = 0; i < ps.dwords; i++)
		code[psOffset / 4 + i] = ps.code[i];
	client.vsVa = va_slot(kDrawSlotShaders);
	client.psVa = va_slot(kDrawSlotShaders) + psOffset;

	fill_target(client, kDrawClear);
	for (uint32 i = 0; i < kDrawAuxSize / 4; i++)
		client.aux.cpu[i] = kBoPoison;
	for (uint32 i = 0; i < kDrawIbSize / 4; i++)
		client.ib.cpu[i] = kIbNop;
	__sync_synchronize();

	// The CPU's writes through the frame buffer BAR read back.
	uint32 vsBack = code[0];
	uint32 psBack = code[psOffset / 4];
	uint32 targetBack = client.target.cpu[kDrawWidth * kDrawHeight - 1];
	Check(vsBack == vs.code[0] && psBack == ps.code[0]
			&& targetBack == kDrawClear, true,
		"%s: shaders and clear colour read back through the BAR: VS %#"
		B_PRIx32 " (%#" B_PRIx32 "), PS %#" B_PRIx32 " (%#" B_PRIx32 "), "
		"last pixel %#" B_PRIx32 " (%#" B_PRIx32 ")", name, vsBack,
		vs.code[0], psBack, ps.code[0], targetBack, kDrawClear);

	for (size_t i = 0; i < B_COUNT_OF(bos); i++) {
		if (bos[i].slot < 0)
			continue;
		Bo& bo = *bos[i].bo;
		status_t status = va_map(client.fd, bo.handle, bos[i].flags,
			va_slot(bos[i].slot), 0, bo.size);
		if (!Check(status == B_OK, false, "%s: VA_MAP of the %" B_PRIu64
				" KB %s BO at %#" B_PRIx64 ": %s", name, bo.size / kKilobyte,
				domain_name(bo.domain), va_slot(bos[i].slot),
				strerror(status))) {
			draw_close(client);
			return false;
		}
	}
	Log("%s: IBs at VA %#" B_PRIx64 " (GTT), VS at %#" B_PRIx64 " and PS at %#"
		B_PRIx64 " (VRAM), %" B_PRIu32 "x%" B_PRIu32 " target at %#" B_PRIx64
		" (VRAM), markers at %#" B_PRIx64 " (GTT)", name,
		va_slot(kDrawSlotIb), client.vsVa, client.psVa, kDrawWidth,
		kDrawHeight, va_slot(kDrawSlotTarget), va_slot(kDrawSlotAux));
	return true;
}


// Builds the IB of `slot` and puts it in the client's IB BO; returns its
// GPU VA in `va` and its padded length, 0 on failure.
static uint32
draw_prepare(DrawClient& client, uint32 slot, uint32 color, bool log,
	uint64& va)
{
	uint32 packets[kDrawIbSlotDwords];
	uint32 count = build_draw_ib(client, slot, color, packets,
		kDrawIbSlotDwords - kCsIbAlign, log);
	if (count == 0)
		return 0;
	for (uint32 stage = 1; stage <= kDrawStages; stage++)
		client.aux.cpu[draw_aux_index(slot, stage)] = kBoPoison;
	va = va_slot(kDrawSlotIb) + slot * kDrawIbSlotDwords * 4;
	return put_ib(client.ib, slot * kDrawIbSlotDwords, packets, count);
}


// How many of the IB's markers of `slot` are there, in order: 0 means it
// did not even pass its first block, kDrawStages that it ran to its end
// and the pipeline drained.
static uint32
draw_markers(const DrawClient& client, uint32 slot)
{
	uint32 stage = 0;
	while (stage < kDrawStages
		&& client.aux.cpu[draw_aux_index(slot, stage + 1)]
			== draw_marker(slot, stage + 1)) {
		stage++;
	}
	return stage;
}


static const char*
marker_meaning(uint32 markers)
{
	switch (markers) {
		case 0:
			return "stopped in the preamble (CONTEXT_CONTROL, CLEAR_STATE, "
				"SURFACE_SYNC)";
		case 1:
			return "stopped in the context registers";
		case 2:
			return "stopped in the shader registers";
		case 3:
			return "stopped at the draw";
		case 4:
			return "drew, but the end-of-IB EOP did not land";
		default:
			return "ran to its end";
	}
}


// Signed distance of (px, py) from the edge a -> b, positive on the
// side of `cx, cy` (the third vertex).
static float
edge_distance(float ax, float ay, float bx, float by, float cx, float cy,
	float px, float py)
{
	float dx = bx - ax;
	float dy = by - ay;
	float length = sqrtf(dx * dx + dy * dy);
	float side = dx * (cy - ay) - dy * (cx - ax);
	float d = (dx * (py - ay) - dy * (px - ax)) / length;
	return side < 0 ? -d : d;
}


// -1: well outside, 1: well inside, 0: within a pixel of an edge, judged
// at the pixel's centre (PA_SU_VTX_CNTL.PIX_CENTER: x + 0.5, y + 0.5).
static int
classify_pixel(const DrawTriangle& t, uint32 x, uint32 y)
{
	float px = x + 0.5f;
	float py = y + 0.5f;
	float d = 1e9f;
	for (int i = 0; i < 3; i++) {
		int j = (i + 1) % 3;
		int k = (i + 2) % 3;
		float e = edge_distance(t.x[i], t.y[i], t.x[j], t.y[j], t.x[k],
			t.y[k], px, py);
		if (e < d)
			d = e;
	}
	if (d > 1.0f)
		return 1;
	if (d < -1.0f)
		return -1;
	return 0;
}


// Logs a picture of the target, `columns` x `rows` characters: '#' a cell
// all of the triangle's colour or mostly, '.' clear colour, '?' a cell
// with any other value.
static void
log_thumbnail(const char* what, const uint32* pixels, uint32 color,
	uint32 columns, uint32 rows)
{
	uint32 cellWidth = kDrawWidth / columns;
	uint32 cellHeight = kDrawHeight / rows;
	Log("%s: the target, %" B_PRIu32 "x%" B_PRIu32 " pixels per character "
		"('#' %#" B_PRIx32 ", '.' clear %#" B_PRIx32 ", '?' anything else):",
		what, cellWidth, cellHeight, color, kDrawClear);
	char line[160];
	for (uint32 row = 0; row < rows; row++) {
		uint32 c = 0;
		line[c++] = '|';
		for (uint32 column = 0; column < columns && c < sizeof(line) - 3;
				column++) {
			uint32 own = 0;
			uint32 clear = 0;
			uint32 other = 0;
			for (uint32 y = row * cellHeight; y < (row + 1) * cellHeight;
					y++) {
				for (uint32 x = column * cellWidth;
						x < (column + 1) * cellWidth; x++) {
					uint32 value = pixels[y * kDrawWidth + x];
					if (value == color)
						own++;
					else if (value == kDrawClear)
						clear++;
					else
						other++;
				}
			}
			line[c++] = other > 0 ? '?' : own >= clear ? '#' : '.';
		}
		line[c++] = '|';
		line[c] = '\0';
		Log("%s", line);
	}
}


// Logs the most frequent pixel values of the target.
static void
log_values(const char* what, const uint32* pixels)
{
	uint32 values[kDrawMaxValues * 4];
	uint32 counts[kDrawMaxValues * 4];
	uint32 distinct = 0;
	uint32 untracked = 0;
	for (uint32 i = 0; i < kDrawWidth * kDrawHeight; i++) {
		uint32 j = 0;
		while (j < distinct && values[j] != pixels[i])
			j++;
		if (j < distinct)
			counts[j]++;
		else if (distinct < B_COUNT_OF(values)) {
			values[distinct] = pixels[i];
			counts[distinct++] = 1;
		} else
			untracked++;
	}
	char text[300];
	int length = 0;
	for (uint32 n = 0; n < kDrawMaxValues && n < distinct; n++) {
		uint32 best = n;
		for (uint32 j = n + 1; j < distinct; j++) {
			if (counts[j] > counts[best])
				best = j;
		}
		uint32 value = values[best];
		uint32 count = counts[best];
		values[best] = values[n];
		counts[best] = counts[n];
		values[n] = value;
		counts[n] = count;
		length += snprintf(text + length, sizeof(text) - length,
			"%s%#010" B_PRIx32 " x %" B_PRIu32, n > 0 ? ", " : "", value,
			count);
	}
	Log("%s: pixel values: %s%s (%" B_PRIu32 " pixels of further values)",
		what, length > 0 ? text : "none",
		distinct > kDrawMaxValues ? ", ..." : "", untracked);
}


// Reads the target back and compares it with a CPU rasterisation of the
// client's triangle in `color` on the clear colour. Counts one check;
// logs the result, the values and, with `columns`, a picture.
static bool
check_target(const DrawClient& client, uint32 color, const char* what,
	uint32 columns, uint32 rows)
{
	uint32* pixels = (uint32*)malloc(kDrawWidth * kDrawHeight * 4);
	if (pixels == NULL) {
		Check(false, true, "%s: no memory for a copy of the target", what);
		return false;
	}
	volatile uint32* target = client.target.cpu;
	for (uint32 i = 0; i < kDrawWidth * kDrawHeight; i++)
		pixels[i] = target[i];

	DrawResult r;
	memset(&r, 0, sizeof(r));
	r.firstWrongX = -1;
	r.firstWrongY = -1;
	for (uint32 y = 0; y < kDrawHeight; y++) {
		for (uint32 x = 0; x < kDrawWidth; x++) {
			uint32 value = pixels[y * kDrawWidth + x];
			bool own = value == color;
			bool clear = value == kDrawClear;
			if (own)
				r.ownTotal++;
			else if (clear)
				r.clearTotal++;
			bool wrong = false;
			switch (classify_pixel(client.triangle, x, y)) {
				case 1:
					r.inside++;
					wrong = !own;
					if (wrong)
						r.insideWrong++;
					break;
				case -1:
					r.outside++;
					wrong = !clear;
					if (wrong)
						r.outsideWrong++;
					break;
				default:
					r.edge++;
					wrong = !own && !clear;
					if (wrong)
						r.edgeOther++;
					break;
			}
			if (wrong && r.firstWrongX < 0) {
				r.firstWrongX = x;
				r.firstWrongY = y;
				r.firstWrongValue = value;
			}
		}
	}

	bool ok = r.inside > 0 && r.insideWrong == 0 && r.outsideWrong == 0
		&& r.edgeOther == 0;
	Check(ok, true, "%s: inside the triangle %" B_PRIu32 " of %" B_PRIu32
		" pixels %#" B_PRIx32 ", outside %" B_PRIu32 " of %" B_PRIu32
		" clear %#" B_PRIx32 ", %" B_PRIu32 " edge pixels (%" B_PRIu32
		" of neither colour); first wrong pixel (%" B_PRId32 ", %" B_PRId32
		") = %#" B_PRIx32, what, r.inside - r.insideWrong, r.inside, color,
		r.outside - r.outsideWrong, r.outside, kDrawClear, r.edge,
		r.edgeOther, r.firstWrongX, r.firstWrongY, r.firstWrongValue);
	log_values(what, pixels);
	if (columns > 0)
		log_thumbnail(what, pixels, color, columns, rows);

	if (!ok) {
		// What the numbers suggest, for the report.
		uint32 expected = r.inside + r.edge / 2;
		if (r.ownTotal == 0 && r.clearTotal == kDrawWidth * kDrawHeight) {
			Log("%s: hint: the target is untouched: the GPU wrote nothing "
				"there (the draw was dropped, or the CB wrote elsewhere)",
				what);
		} else if (r.ownTotal > expected * 3 / 4
			&& r.ownTotal < expected * 5 / 4
			&& r.insideWrong > r.inside / 10) {
			Log("%s: hint: about the right number of pixels (%" B_PRIu32
				", %" B_PRIu32 " expected) in the wrong places: the target "
				"is probably laid out tiled, i.e. tile mode index 8 "
				"(GB_TILE_MODE8, privileged, the kernel must set it to "
				"LINEAR_ALIGNED = 0x00000004) is not linear", what,
				r.ownTotal, expected);
		} else if (r.ownTotal == 0 && r.clearTotal < kDrawWidth * kDrawHeight) {
			Log("%s: hint: the target changed, but nowhere to %#" B_PRIx32
				": wrong colour (channel order or format), see the values "
				"above", what, color);
		}
	}
	free(pixels);
	return ok;
}




static inline uint64
draw_fence(const DrawClient& client)
{
	return *(volatile uint64*)client.fence.cpu;
}


// Waits (longer than the hang timeout) for `sequence`, then checks the
// WAIT, the client's state and its user fence. Returns whether the GPU
// finished without trouble; if not, explains what that means.
static bool
draw_wait(DrawClient& client, uint64 sequence, const char* what)
{
	radeon_gpu_wait wait;
	bigtime_t elapsed;
	status_t status = cs_wait(client.fd, sequence, kCsLongWait, wait,
		&elapsed);
	uint64 fence = draw_fence(client);
	bool finished = status == B_OK && wait.busy == 0
		&& wait.client_state == 0;
	Check(finished && wait.signalled >= sequence && fence == sequence, true,
		"%s: client %s: WAIT for sequence %" B_PRIu64 ": %s after %" B_PRId64
		" ms, busy %" B_PRIu32 ", state %s, signalled %" B_PRIu64
		"; user fence %" B_PRIu64, what, client.name, sequence,
		strerror(status), elapsed / 1000, wait.busy,
		state_name(wait.client_state), wait.signalled, fence);
	if (finished)
		return true;

	if (wait.busy != 0) {
		Log("%s: the GPU did not finish within %" B_PRId64 " s: a hang",
			what, kCsLongWait / 1000000);
	}
	if ((wait.client_state & RADEON_GPU_CLIENT_GUILTY) != 0) {
		Log("%s: client %s is guilty: its IB hung, faulted (a VM fault: "
			"see kernel.txt) or wrote a privileged register", what,
			client.name);
	}
	if ((wait.client_state & RADEON_GPU_CLIENT_RESET) != 0) {
		Log("%s: the kernel stopped the 3D engine until the next boot",
			what);
	}
	return false;
}


static inline uint32
frame_color(uint32 step, int frame)
{
	// a different colour for every frame and step, opaque
	return 0xff000000 | (((step * 0x50 + frame) & 0xff) << 16) | (0xc8 << 8)
		| ((0xff - frame) & 0xff);
}


static inline uint32
frame_color_b(int frame)
{
	return 0xff000000 | (0xd8 << 16) | ((frame & 0xff) << 8) | 0x60;
}


// Step 1: one draw, its IB logged packet by packet. False if the GPU did
// not finish it (the later steps would only pile up behind a hang).
static bool
test_draw_first(DrawClient& client)
{
	Step("1: client %s draws the triangle (its IB follows)", client.name);
	uint64 va;
	uint32 dwords = draw_prepare(client, kDrawFirstSlot, kDrawGreen, true,
		va);
	if (!Check(dwords != 0, true, "1: the IB fits in %" B_PRIu32 " dwords",
			kDrawIbSlotDwords))
		return false;
	*(volatile uint64*)client.fence.cpu = 0;
	__sync_synchronize();

	Step("1: CS_SUBMIT of the %" B_PRIu32 " dword IB at VA %#" B_PRIx64,
		dwords, va);
	bigtime_t start = system_time();
	uint64 sequence = 0;
	status_t status = cs_submit(client.fd, va, dwords, client.fence.handle,
		sequence);
	if (!Check(status == B_OK, true, "1: CS_SUBMIT: %s", strerror(status)))
		return false;

	Step("1: WAIT for sequence %" B_PRIu64, sequence);
	bool finished = draw_wait(client, sequence, "1");
	bigtime_t latency = system_time() - start;
	uint32 markers = draw_markers(client, kDrawFirstSlot);
	Check(markers == kDrawStages, true, "1: IB markers: %" B_PRIu32 " of %"
		B_PRIu32 ": the IB %s; submit to wake %" B_PRId64 " us", markers,
		kDrawStages, marker_meaning(markers), latency);
	if (!finished)
		return false;

	Step("1: reading the target back");
	check_target(client, kDrawGreen, "1", 64, 32);
	return true;
}


// Submits frame `frame` of `client`; false (and counted) on failure.
static bool
draw_frame(DrawClient& client, int frame, uint32 color, uint64& sequence,
	int& failed, status_t& firstError)
{
	uint64 va;
	uint32 dwords = draw_prepare(client, frame, color, false, va);
	status_t status = dwords != 0
		? cs_submit(client.fd, va, dwords, client.fence.handle, sequence)
		: B_BAD_VALUE;
	if (status != B_OK && failed++ == 0)
		firstError = status;
	return status == B_OK;
}


// Counts the frames whose IB ran to its end.
static int
complete_frames(const DrawClient& client, int frames)
{
	int complete = 0;
	for (int i = 0; i < frames; i++) {
		if (draw_markers(client, i) == kDrawStages)
			complete++;
	}
	return complete;
}


static bool
test_draw_frames(DrawClient& client)
{
	Step("2: client %s draws %d frames, the colour in a user SGPR, waits "
		"for the last", client.name, kDrawFrames);
	*(volatile uint64*)client.fence.cpu = 0;
	__sync_synchronize();
	uint64 last = 0;
	int failed = 0;
	status_t firstError = B_OK;
	bigtime_t start = system_time();
	for (int i = 0; i < kDrawFrames; i++) {
		if (!draw_frame(client, i, frame_color(2, i), last, failed,
				firstError)) {
			break;
		}
	}
	bigtime_t submitTime = system_time() - start;
	Check(failed == 0, true, "2: %d frames submitted in %" B_PRId64 " ms, "
		"%d failed (%s)", kDrawFrames, submitTime / 1000, failed,
		strerror(firstError));
	if (last == 0)
		return false;

	bool finished = draw_wait(client, last, "2");
	bigtime_t total = system_time() - start;
	int complete = complete_frames(client, kDrawFrames);
	Check(complete == kDrawFrames, true, "2: %d of %d IBs ran to their end; "
		"%d frames in %" B_PRId64 " ms (%" B_PRId64 " frames/s)", complete,
		kDrawFrames, kDrawFrames, total / 1000,
		total > 0 ? kDrawFrames * (bigtime_t)1000000 / total : 0);
	if (!finished)
		return false;

	check_target(client, frame_color(2, kDrawFrames - 1),
		"2: after the last frame", 32, 16);
	return true;
}


// Step 3: a second client in its own address space, the same VAs, its
// own target and triangle, interleaved frame by frame with the first.
static bool
test_draw_two_clients(DrawClient& a, const char* path)
{
	Step("3: client B opens, maps everything at A's VAs");
	uint32 vmids = vmids_free(a.fd);
	if (vmids == 0 || vmids == ~0U) {
		Log("3: skipped: no address space free for a second client (%"
			B_PRIu32 ")", vmids);
		sSkipped++;
		return true;
	}
	DrawClient b;
	if (!draw_open(path, b, "B", kDrawTriangleB))
		return true;

	Step("3: A and B draw %d frames each, interleaved", kDrawFrames);
	*(volatile uint64*)a.fence.cpu = 0;
	*(volatile uint64*)b.fence.cpu = 0;
	__sync_synchronize();
	uint64 lastA = 0;
	uint64 lastB = 0;
	int failed = 0;
	status_t firstError = B_OK;
	bigtime_t start = system_time();
	for (int i = 0; i < kDrawFrames; i++) {
		if (!draw_frame(a, i, frame_color(3, i), lastA, failed, firstError)
			|| !draw_frame(b, i, frame_color_b(i), lastB, failed,
				firstError)) {
			break;
		}
	}
	Check(failed == 0, true, "3: %d frames each submitted, %d failed (%s)",
		kDrawFrames, failed, strerror(firstError));

	bool finished = lastA != 0 && lastB != 0;
	if (finished) {
		finished = draw_wait(b, lastB, "3");
		finished &= draw_wait(a, lastA, "3");
	}
	bigtime_t total = system_time() - start;
	int completeA = complete_frames(a, kDrawFrames);
	int completeB = complete_frames(b, kDrawFrames);
	Check(completeA == kDrawFrames && completeB == kDrawFrames, true,
		"3: IBs that ran to their end: A %d, B %d of %d; %d frames in %"
		B_PRId64 " ms", completeA, completeB, kDrawFrames, 2 * kDrawFrames,
		total / 1000);

	if (finished) {
		check_target(a, frame_color(3, kDrawFrames - 1),
			"3: A's target (B's triangle must not be in it)", 32, 16);
		check_target(b, frame_color_b(kDrawFrames - 1),
			"3: B's target (A's triangle must not be in it)", 32, 16);
	}

	uint32 state = client_state(b.fd);
	Check(state == 0, true, "3: client B's state afterwards: %s",
		state == ~0U ? "WAIT failed" : state_name(state));
	draw_close(b);
	return finished;
}


static int
test_draw()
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
		return skip_without_debug_ioctls(fd, "--draw");
	bool ok = test_bo_info(fd);
	close(fd);
	if (!ok) {
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}
	Log("draw: %" B_PRIu32 "x%" B_PRIu32 " B_RGB32 target cleared to %#"
		B_PRIx32 " by the CPU; triangle A (%.0f, %.0f) (%.0f, %.0f) (%.0f, "
		"%.0f), B (%.0f, %.0f) (%.0f, %.0f) (%.0f, %.0f); VS %" B_PRIu32
		" dwords, PS %" B_PRIu32 " dwords from gfx8test", kDrawWidth,
		kDrawHeight, kDrawClear, kDrawTriangleA.x[0], kDrawTriangleA.y[0],
		kDrawTriangleA.x[1], kDrawTriangleA.y[1], kDrawTriangleA.x[2],
		kDrawTriangleA.y[2], kDrawTriangleB.x[0], kDrawTriangleB.y[0],
		kDrawTriangleB.x[1], kDrawTriangleB.y[1], kDrawTriangleB.x[2],
		kDrawTriangleB.y[2], gfx8::kTriangleVs.dwords,
		gfx8::kConstantPs.dwords);

	Step("client A: BOs, shaders, target, address space");
	DrawClient a;
	if (!draw_open(path, a, "A", kDrawTriangleA)) {
		Log("%d checks, %d failed", sChecks, sFailed);
		return 1;
	}

	// brings the engine up if needed
	Step("IRQ_TEST count 0 (IH statistics)");
	radeon_gpu_debug_irq_test irq;
	bool haveIrq = irq_stats(a.fd, "IH before", irq);

	bool running = test_draw_first(a);
	irq_step(a.fd, "1", haveIrq, irq);
	if (running) {
		running = test_draw_frames(a);
		irq_step(a.fd, "2", haveIrq, irq);
	}
	if (running) {
		running = test_draw_two_clients(a, path);
		irq_step(a.fd, "3", haveIrq, irq);
	}
	if (!running) {
		Log("draw: stopped early: the GPU did not finish a draw; --cs after "
			"this may find the engine stopped");
	}

	Step("end: client A's state, close");
	uint32 state = client_state(a.fd);
	Check(state == 0, true, "end: client A's state: %s",
		state == ~0U ? "WAIT failed" : state_name(state));
	bigtime_t start = system_time();
	draw_close(a);
	Log("closing client A took %" B_PRId64 " ms",
		(system_time() - start) / 1000);

	Log("%d checks, %d failed", sChecks, sFailed);
	if (sBusyRetries > 0)
		Log("CS_SUBMIT returned B_BUSY (ring full) %d times", sBusyRetries);
	if (sSkipped > 0)
		Log("%d tests skipped", sSkipped);
	return sFailed == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "--gfx") == 0)
		return test_gfx();
	if (argc == 2 && strcmp(argv[1], "--irq") == 0)
		return test_irq();
	if (argc == 2 && strcmp(argv[1], "--info") == 0) {
		sSyncSteps = true;
		return test_query();
	}
	if (argc == 2 && strcmp(argv[1], "--vm") == 0) {
		sSyncSteps = true;
		return test_vm();
	}
	if (argc == 2 && strcmp(argv[1], "--bo") == 0) {
		sSyncSteps = true;
		return test_bo();
	}
	if (argc == 2 && strcmp(argv[1], "--cs") == 0) {
		sSyncSteps = true;
		return test_cs();
	}
	if (argc == 2 && strcmp(argv[1], "--draw") == 0) {
		sSyncSteps = true;
		return test_draw();
	}
	if (argc != 1) {
		fprintf(stderr, "usage: %s [--gfx | --info | --irq | --vm | --bo | "
			"--cs | --draw]\n", argv[0]);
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
