/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


// The render node, /dev/gpu/radeon_hd/<n>: one radeon_client per open file
// descriptor, sharing the card's radeon_gpu (the carve-out allocator).
// Everything a client allocated is released in its free hook, which Haiku
// also runs when the owning team dies.


#include "render_node.h"

#include <new>
#include <stdlib.h>
#include <string.h>

#include <boot_item.h>
#include <frame_buffer_console.h>
#include <kernel.h>
#include <kernel/lock.h>
#include <team.h>

#include <radeon_gpu.h>

#include "device.h"
#include "driver.h"
#include "VramAllocator.h"
#include "gfx8/Engine.h"


// The RADEON_GPU_DEBUG_* ioctls are for tests only: they are built if
// RADEON_GPU_DEBUG_IOCTLS is defined (the jam variable of that name, see the
// Jamfile), and return B_NOT_SUPPORTED otherwise.

#define LOG(x...) dprintf("radeon_hd: gpu: " x)


struct radeon_allocation {
	uint64			offset;
	uint64			size;
	uint32			handle;
};


// One per card, while it has render-node clients. Created and destroyed
// under gLock, which also protects radeon_info::gpu.
// Alignment is applied to carve-out offsets; the MC base of the carve-out
// is only known to be 16 MB aligned (MC_VM_FB_LOCATION granularity), so
// larger alignments would not hold in the GPU's address space.
static const uint64 kMaxAlignment = 16 * 1024 * 1024;


struct radeon_gpu {
	mutex			lock;
		// the allocator, every client's allocation table, allocations
	VramAllocator	allocator;
	uint64			vramSize;
	uint64			vramGpuBase;
	uint32			allocations;
	int32			clients;
		// changed under gLock, read atomically
};


// The gfx engine of a card, from the first RADEON_GPU_DEBUG_GFX_TEST until
// the driver is unloaded (radeon_info::engine; created under gLock). It
// outlives every radeon_gpu: once up, the engine stays up for the boot, and
// its memory, the last RADEON_GPU_ENGINE_RESERVED_BYTES of the carve-out,
// is never handed to the allocator.
struct radeon_engine {
	mutex			lock;
		// engine
	gfx8::Engine*	engine;
		// holds a reference to the device (radeon_hd_acquire_device()), so
		// that the register and frame buffer mappings it uses stay
};


struct radeon_client {
	radeon_info*	info;
	radeon_gpu*		gpu;
	team_id			team;
	uint32			nextHandle;
	radeon_allocation* allocations;
	uint32			allocationCount;
	uint32			allocationCapacity;
};


static uint64
frame_buffer_bar_size(const pci_info& pci)
{
	uint64 size = pci.u.h0.base_register_sizes[PCI_BAR_FB];
	if ((pci.u.h0.base_register_flags[PCI_BAR_FB] & PCI_address_type)
			== PCI_address_type_64) {
		size |= (uint64)pci.u.h0.base_register_sizes[PCI_BAR_FB + 1] << 32;
	}
	return size;
}


/*!	The end of the part of the carve-out the display uses, as an offset
	from its start: the accelerant's screen (it always scans out from
	offset 0), and the boot frame buffer, which the kernel debugger's
	frame buffer console keeps drawing into.
*/
static uint64
display_end(const radeon_info& info)
{
	const radeon_shared_info& shared = *info.shared_info;
	uint64 end = (uint64)shared.bytes_per_row
		* shared.current_mode.virtual_height;

	frame_buffer_boot_info* boot
		= (frame_buffer_boot_info*)get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	uint64 mapped = (uint64)shared.frame_buffer_size * 1024;
	if (boot != NULL && boot->physical_frame_buffer >= shared.frame_buffer_phys
		&& boot->physical_frame_buffer < shared.frame_buffer_phys + mapped) {
		uint64 bootEnd = boot->physical_frame_buffer - shared.frame_buffer_phys
			+ (uint64)boot->bytes_per_row * boot->height;
		end = max_c(end, bootEnd);
	}

	return end;
}


/*!	Finds the carve-out and sets up its allocator. Called with gLock held
	and the shared device state up (registers mapped).
*/
static status_t
radeon_gpu_create(radeon_info& info)
{
	// Where the carve-out is in the GPU's MC address space and how large
	// the MC thinks it is (FB_BASE/FB_TOP in 16 MB units), as
	// gmc_v8_0_vram_gtt_location() and gfx8test's Gpu.cpp.
	uint32 fbLocation = read32(info.registers + EVERGREEN_MC_VM_FB_LOCATION);
	uint64 mcBase = (uint64)(fbLocation & 0xffff) << 24;
	uint64 mcTop = ((uint64)(fbLocation >> 16) << 24) | 0xffffff;
	uint64 mcSize = mcTop >= mcBase ? mcTop + 1 - mcBase : 0;

	// CONFIG_MEMSIZE, as radeon_hd_init() read it, and the frame buffer
	// BAR, through which the CPU sees the carve-out.
	uint64 memSize = (uint64)info.shared_info->graphics_memory_size * 1024;
	uint64 barSize = frame_buffer_bar_size(*info.pci);

	uint64 vramSize = min_c(min_c(mcSize, memSize), barSize);
	vramSize &= ~(uint64)(VramAllocator::kPageSize - 1);

	LOG("MC_VM_FB_LOCATION %#" B_PRIx32 ": carve-out at MC %#" B_PRIx64
		", %" B_PRIu64 " MB; CONFIG_MEMSIZE %" B_PRIu64 " MB, BAR %" B_PRIu64
		" MB\n", fbLocation, mcBase, mcSize / (1024 * 1024),
		memSize / (1024 * 1024), barSize / (1024 * 1024));

	if (vramSize <= RADEON_GPU_RESERVED_BYTES
			+ RADEON_GPU_ENGINE_RESERVED_BYTES) {
		LOG("no render node: the carve-out (%" B_PRIu64 " bytes) has no room "
			"past the display's %d MB and the engine's %d MB\n", vramSize,
			RADEON_GPU_RESERVED_BYTES / (1024 * 1024),
			RADEON_GPU_ENGINE_RESERVED_BYTES / (1024 * 1024));
		return B_NO_MEMORY;
	}

	// Keep room for app_server to double the screen (a back buffer in the
	// virtual screen, or a mode of twice the size) without reaching the
	// allocator's part.
	uint64 displayEnd = display_end(info);
	if (displayEnd * 2 > RADEON_GPU_RESERVED_BYTES) {
		LOG("no render node: the display uses the first %" B_PRIu64 " bytes "
			"of the carve-out, twice that could reach the allocator at %d MB\n",
			displayEnd, RADEON_GPU_RESERVED_BYTES / (1024 * 1024));
		return B_BUSY;
	}

	radeon_gpu* gpu = new(std::nothrow) radeon_gpu;
	if (gpu == NULL)
		return B_NO_MEMORY;

	status_t status = gpu->allocator.Init(RADEON_GPU_RESERVED_BYTES,
		vramSize - RADEON_GPU_RESERVED_BYTES
			- RADEON_GPU_ENGINE_RESERVED_BYTES);
	if (status != B_OK) {
		LOG("allocator init failed: %s\n", strerror(status));
		delete gpu;
		return status;
	}

	mutex_init(&gpu->lock, "radeon_hd gpu");
	gpu->vramSize = vramSize;
	gpu->vramGpuBase = mcBase;
	gpu->allocations = 0;
	gpu->clients = 0;

	LOG("allocator over [%#x, %#" B_PRIx64 ") of the carve-out, %" B_PRIu64
		" pages; display uses %" B_PRIu64 " bytes; engine region [%#" B_PRIx64
		", %#" B_PRIx64 ")\n", RADEON_GPU_RESERVED_BYTES,
		vramSize - RADEON_GPU_ENGINE_RESERVED_BYTES,
		gpu->allocator.FreeBytes() / VramAllocator::kPageSize, displayEnd,
		vramSize - RADEON_GPU_ENGINE_RESERVED_BYTES, vramSize);

	info.gpu = gpu;
	return B_OK;
}


static void
radeon_gpu_destroy(radeon_info& info)
{
	radeon_gpu* gpu = info.gpu;
	info.gpu = NULL;

	LOG("last client gone, allocator released\n");

	mutex_destroy(&gpu->lock);
	delete gpu;
}


//	#pragma mark - client allocations (gpu->lock held)


#ifdef RADEON_GPU_DEBUG_IOCTLS
static int32
find_allocation(const radeon_client* client, uint32 handle)
{
	for (uint32 i = 0; i < client->allocationCount; i++) {
		if (client->allocations[i].handle == handle)
			return i;
	}
	return -1;
}
#endif


#ifdef RADEON_GPU_DEBUG_IOCTLS
static uint32
next_handle(radeon_client* client)
{
	uint32 handle;
	do {
		handle = client->nextHandle++;
	} while (handle == 0 || find_allocation(client, handle) >= 0);
	return handle;
}
#endif


#ifdef RADEON_GPU_DEBUG_IOCTLS
static status_t
reserve_allocation_slot(radeon_client* client)
{
	if (client->allocationCount < client->allocationCapacity)
		return B_OK;

	uint32 capacity = client->allocationCapacity == 0
		? 16 : client->allocationCapacity * 2;
	radeon_allocation* allocations = (radeon_allocation*)realloc(
		client->allocations, capacity * sizeof(radeon_allocation));
	if (allocations == NULL)
		return B_NO_MEMORY;

	client->allocations = allocations;
	client->allocationCapacity = capacity;
	return B_OK;
}
#endif


static void
free_allocation(radeon_client* client, uint32 index, const char* why,
	bool verbose = true)
{
	radeon_gpu* gpu = client->gpu;
	radeon_allocation allocation = client->allocations[index];

	status_t status = gpu->allocator.Free(allocation.offset, allocation.size);
	if (status != B_OK) {
		LOG("team %" B_PRId32 ": allocator refused to free handle %" B_PRIu32
			" (%s)\n", client->team, allocation.handle, strerror(status));
	}
	gpu->allocations--;

	client->allocations[index]
		= client->allocations[--client->allocationCount];

	if (verbose) {
		LOG("team %" B_PRId32 ": free%s handle %" B_PRIu32 " offset %#"
			B_PRIx64 " size %#" B_PRIx64 ", %" B_PRIu64 " pages free\n",
			client->team, why, allocation.handle, allocation.offset,
			allocation.size,
			gpu->allocator.FreeBytes() / VramAllocator::kPageSize);
	}
}


//	#pragma mark - ioctls


static status_t
check_user_buffer(void* buffer, size_t length, size_t expected)
{
	if (length != expected)
		return B_BAD_VALUE;
	if (buffer == NULL || !IS_USER_ADDRESS(buffer)
		|| !IS_USER_ADDRESS((addr_t)buffer + length - 1)
		|| (addr_t)buffer + length < (addr_t)buffer)
		return B_BAD_ADDRESS;
	return B_OK;
}


static status_t
get_info(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_info));
	if (status != B_OK)
		return status;

	radeon_gpu* gpu = client->gpu;
	radeon_gpu_info info;
	memset(&info, 0, sizeof(info));
	info.version = RADEON_GPU_IOCTL_VERSION;
	info.pci_device_id = client->info->pciID;
	info.vram_size = gpu->vramSize;
	info.vram_gpu_base = gpu->vramGpuBase;
	info.managed_offset = RADEON_GPU_RESERVED_BYTES;
	info.managed_size = gpu->allocator.Size();
		// both fixed for the life of the gpu, no lock needed

	if (user_memcpy(buffer, &info, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


#ifdef RADEON_GPU_DEBUG_IOCTLS


static status_t
debug_alloc(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_debug_alloc));
	if (status != B_OK)
		return status;

	radeon_gpu_debug_alloc request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	radeon_gpu* gpu = client->gpu;
	uint64 managedSize = gpu->allocator.Size();
	if (request.size == 0 || request.size > managedSize)
		return B_BAD_VALUE;
	if (request.alignment != 0
		&& ((request.alignment & (request.alignment - 1)) != 0
			|| request.alignment > managedSize
			|| request.alignment > kMaxAlignment))
		return B_BAD_VALUE;

	// The mode may have changed since the allocator was set up.
	uint64 displayEnd = display_end(*client->info);
	if (displayEnd > RADEON_GPU_RESERVED_BYTES) {
		LOG("team %" B_PRId32 ": alloc refused, the display now uses %"
			B_PRIu64 " bytes of the carve-out\n", client->team, displayEnd);
		return B_NOT_ALLOWED;
	}

	uint64 size = (request.size + VramAllocator::kPageSize - 1)
		& ~(uint64)(VramAllocator::kPageSize - 1);
	uint64 offset = 0;
	uint32 handle = 0;

	mutex_lock(&gpu->lock);

	status = reserve_allocation_slot(client);
	if (status == B_OK)
		status = gpu->allocator.Allocate(size, request.alignment, offset);
	if (status == B_OK) {
		handle = next_handle(client);
		radeon_allocation& allocation
			= client->allocations[client->allocationCount++];
		allocation.offset = offset;
		allocation.size = size;
		allocation.handle = handle;
		gpu->allocations++;
	}
	uint64 freePages = gpu->allocator.FreeBytes() / VramAllocator::kPageSize;

	mutex_unlock(&gpu->lock);

	if (status != B_OK) {
		LOG("team %" B_PRId32 ": alloc size %#" B_PRIx64 " alignment %#"
			B_PRIx64 " failed: %s, %" B_PRIu64 " pages free\n", client->team,
			size, request.alignment, strerror(status), freePages);
		return status;
	}

	LOG("team %" B_PRId32 ": alloc handle %" B_PRIu32 " offset %#" B_PRIx64
		" size %#" B_PRIx64 ", %" B_PRIu64 " pages free\n", client->team,
		handle, offset, size, freePages);

	request.handle = handle;
	request._reserved = 0;
	request.offset = offset;
	request.gpu_address = gpu->vramGpuBase + offset;

	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK) {
		// The caller can't learn the handle, so take it back.
		mutex_lock(&gpu->lock);
		int32 index = find_allocation(client, handle);
		if (index >= 0)
			free_allocation(client, index, " (bad address)");
		mutex_unlock(&gpu->lock);
		return B_BAD_ADDRESS;
	}

	return B_OK;
}


static status_t
debug_free(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_debug_free));
	if (status != B_OK)
		return status;

	radeon_gpu_debug_free request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.handle == 0)
		return B_BAD_VALUE;

	radeon_gpu* gpu = client->gpu;
	mutex_lock(&gpu->lock);

	int32 index = find_allocation(client, request.handle);
	if (index >= 0)
		free_allocation(client, index, "");

	mutex_unlock(&gpu->lock);

	return index >= 0 ? B_OK : B_BAD_VALUE;
}


static status_t
debug_stats(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_debug_stats));
	if (status != B_OK)
		return status;

	radeon_gpu* gpu = client->gpu;
	radeon_gpu_debug_stats stats;
	memset(&stats, 0, sizeof(stats));

	mutex_lock(&gpu->lock);
	stats.managed_size = gpu->allocator.Size();
	stats.free_bytes = gpu->allocator.FreeBytes();
	stats.largest_free = gpu->allocator.LargestFree();
	stats.allocations = gpu->allocations;
	stats.client_allocations = client->allocationCount;
	mutex_unlock(&gpu->lock);
	stats.clients = atomic_get(&gpu->clients);

	if (user_memcpy(buffer, &stats, sizeof(stats)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


/*!	Returns the card's engine with its lock held, creating it (and the
	radeon_engine) if needed. The engine is not brought up here.
*/
static status_t
lock_engine(radeon_client* client, radeon_engine*& _engine)
{
	radeon_info& info = *client->info;
	radeon_gpu* gpu = client->gpu;

	mutex_lock(&gLock);
	if (info.engine == NULL) {
		info.engine = new(std::nothrow) radeon_engine;
		if (info.engine != NULL) {
			mutex_init(&info.engine->lock, "radeon_hd engine");
			info.engine->engine = NULL;
		}
	}
	radeon_engine* engine = info.engine;
	mutex_unlock(&gLock);
	if (engine == NULL)
		return B_NO_MEMORY;

	mutex_lock(&engine->lock);

	if (engine->engine == NULL) {
		// The engine's own reference keeps the registers and the frame
		// buffer mapped (at the same addresses) for as long as it exists.
		status_t status = radeon_hd_acquire_device(info);
		if (status != B_OK) {
			mutex_unlock(&engine->lock);
			return status;
		}

		uint64 regionOffset = gpu->vramSize - RADEON_GPU_ENGINE_RESERVED_BYTES;
		engine->engine = new(std::nothrow) gfx8::Engine(
			(volatile uint32*)info.registers, info.shared_info->frame_buffer,
			gpu->vramGpuBase, gpu->vramSize, regionOffset,
			RADEON_GPU_ENGINE_RESERVED_BYTES, info.pci, gPCI);
		if (engine->engine == NULL) {
			radeon_hd_release_device(info);
			mutex_unlock(&engine->lock);
			return B_NO_MEMORY;
		}
		LOG("gfx engine region at carve-out offset %#" B_PRIx64 " (MC %#"
			B_PRIx64 "), %d MB\n", regionOffset,
			gpu->vramGpuBase + regionOffset,
			RADEON_GPU_ENGINE_RESERVED_BYTES / (1024 * 1024));
	}

	_engine = engine;
	return B_OK;
}


static status_t
debug_gfx_test(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_debug_gfx_test));
	if (status != B_OK)
		return status;

	radeon_gpu_debug_gfx_test request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.flags != 0)
		return B_BAD_VALUE;

	uint32 steps = 0;
	bigtime_t fenceTime = 0;

	radeon_engine* engine;
	status = lock_engine(client, engine);
	if (status == B_OK) {
		status = engine->engine->Test(steps, fenceTime);
		mutex_unlock(&engine->lock);
	}

	LOG("team %" B_PRId32 ": gfx test: steps %#" B_PRIx32 ", fence %" B_PRId64
		" us: %s\n", client->team, steps, fenceTime, strerror(status));

	request.result_steps = steps;
	request.fence_us = fenceTime;
	request.status = status;
	request._reserved = 0;
	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	return status;
}


static status_t
debug_irq_test(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_debug_irq_test));
	if (status != B_OK)
		return status;

	radeon_gpu_debug_irq_test request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.count > RADEON_GPU_IRQ_TEST_MAX_COUNT)
		return B_BAD_VALUE;

	gfx8::Engine::IrqTestResult result;
	memset(&result, 0, sizeof(result));

	radeon_engine* engine;
	status = lock_engine(client, engine);
	if (status == B_OK) {
		status = engine->engine->IrqTest(request.count, result);
		mutex_unlock(&engine->lock);
	}

	LOG("team %" B_PRId32 ": irq test: %" B_PRIu32 "/%" B_PRIu32 " fences, "
		"latency %" B_PRId64 "/%" B_PRId64 "/%" B_PRId64 " us, %" B_PRIu64
		" interrupts (%s), %" B_PRIu64 " entries, %" B_PRIu64 " EOP, %"
		B_PRIu64 " overflows, %" B_PRIu64 " VM faults, %" B_PRIu64
		" unknown (last src %" B_PRIu32 " data %#" B_PRIx32 "): %s\n",
		client->team, result.completed, request.count,
		result.latencyMin, result.latencyAvg, result.latencyMax,
		result.stats.interrupts, result.stats.msi ? "MSI" : "legacy",
		result.stats.entries, result.stats.eop, result.stats.overflows,
		result.stats.vmFaults, result.stats.unknown,
		result.stats.lastUnknownSource, result.stats.lastUnknownSrcData,
		strerror(status));

	request.completed = result.completed;
	request.latency_min_us = result.latencyMin;
	request.latency_avg_us = result.latencyAvg;
	request.latency_max_us = result.latencyMax;
	request.interrupts = result.stats.interrupts;
	request.ih_entries = result.stats.entries;
	request.ih_overflows = result.stats.overflows;
	request.eop_interrupts = result.stats.eop;
	request.vm_faults = result.stats.vmFaults;
	request.unknown_sources = result.stats.unknown;
	request.status = status;
	request.msi = result.stats.msi ? 1 : 0;
	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	return status;
}


static status_t
debug_vm_test(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_debug_vm_test));
	if (status != B_OK)
		return status;

	radeon_gpu_debug_vm_test request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.flags != 0)
		return B_BAD_VALUE;

	gfx8::Engine::VmTestResult result;
	memset(&result, 0, sizeof(result));

	radeon_engine* engine;
	status = lock_engine(client, engine);
	if (status == B_OK) {
		status = engine->engine->VmTest(result);
		mutex_unlock(&engine->lock);
	}

	LOG("team %" B_PRId32 ": vm test: result %#" B_PRIx32 ", fault VA %#"
		B_PRIx64 " vmid %" B_PRIu32 " status %#" B_PRIx32 ", %" B_PRIu64
		" VM faults, latency %" B_PRId64 " us: %s\n", client->team,
		result.steps, result.faultVa, result.faultVmid, result.faultStatus,
		result.vmFaults, result.latency, strerror(status));

	request.result = result.steps;
	request.fault_va = result.faultVa;
	request.fault_vmid = result.faultVmid;
	request.fault_status = result.faultStatus;
	request.vm_faults = result.vmFaults;
	request.latency_us = result.latency;
	request.status = status;
	request._reserved = 0;
	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	return status;
}


#endif	// RADEON_GPU_DEBUG_IOCTLS


//	#pragma mark - device hooks


static status_t
render_open(const char* name, uint32 /*flags*/, void** _cookie)
{
	int32 id;
	for (id = 0; gDeviceNames[id] != NULL; id++) {
		if (gRenderNodeNames[id] != NULL
			&& strcmp(name, gRenderNodeNames[id]) == 0)
			break;
	}
	if (gDeviceNames[id] == NULL)
		return B_BAD_VALUE;

	radeon_info& info = *gDeviceInfo[id];

	radeon_client* client = (radeon_client*)calloc(1, sizeof(radeon_client));
	if (client == NULL)
		return B_NO_MEMORY;
	client->info = &info;
	client->team = team_get_current_team_id();
	client->nextHandle = 1;

	// Brings up the shared device state if the display node isn't open.
	status_t status = radeon_hd_acquire_device(info);
	if (status != B_OK) {
		free(client);
		return status;
	}

	int32 clients = 0;
	mutex_lock(&gLock);
	if (info.gpu == NULL)
		status = radeon_gpu_create(info);
	if (status == B_OK) {
		client->gpu = info.gpu;
		clients = atomic_add(&info.gpu->clients, 1) + 1;
	}
	mutex_unlock(&gLock);

	if (status != B_OK) {
		LOG("open by team %" B_PRId32 " failed: %s\n", client->team,
			strerror(status));
		radeon_hd_release_device(info);
		free(client);
		return status;
	}

	LOG("open %s by team %" B_PRId32 ", %" B_PRId32 " clients\n", name,
		client->team, clients);

	*_cookie = client;
	return B_OK;
}


static status_t
render_close(void* cookie)
{
	radeon_client* client = (radeon_client*)cookie;
	LOG("close by team %" B_PRId32 " (client of team %" B_PRId32 ")\n",
		team_get_current_team_id(), client->team);
	return B_OK;
}


static status_t
render_free(void* cookie)
{
	radeon_client* client = (radeon_client*)cookie;
	radeon_info& info = *client->info;
	radeon_gpu* gpu = client->gpu;

	mutex_lock(&gpu->lock);
	uint32 released = client->allocationCount;
	// One line each for the first few, then only the summary below: a
	// client may hold thousands, and this runs under the lock.
	while (client->allocationCount > 0) {
		free_allocation(client, client->allocationCount - 1, " at close",
			released - client->allocationCount < 8);
	}
	uint64 freePages = gpu->allocator.FreeBytes() / VramAllocator::kPageSize;
	mutex_unlock(&gpu->lock);

	LOG("client of team %" B_PRId32 " freed, %" B_PRIu32 " allocations "
		"released, %" B_PRIu64 " pages free\n", client->team, released,
		freePages);

	mutex_lock(&gLock);
	if (atomic_add(&gpu->clients, -1) == 1)
		radeon_gpu_destroy(info);
	mutex_unlock(&gLock);

	radeon_hd_release_device(info);

	free(client->allocations);
	free(client);
	return B_OK;
}


static status_t
render_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	radeon_client* client = (radeon_client*)cookie;

	// The descriptor belongs to the team that opened it (not to one that
	// inherited it across fork()).
	if (team_get_current_team_id() != client->team)
		return B_NOT_ALLOWED;

	switch (op) {
		case RADEON_GPU_GET_INFO:
			return get_info(client, buffer, length);

#ifdef RADEON_GPU_DEBUG_IOCTLS
		case RADEON_GPU_DEBUG_ALLOC:
			return debug_alloc(client, buffer, length);
		case RADEON_GPU_DEBUG_FREE:
			return debug_free(client, buffer, length);
		case RADEON_GPU_DEBUG_STATS:
			return debug_stats(client, buffer, length);
		case RADEON_GPU_DEBUG_GFX_TEST:
			return debug_gfx_test(client, buffer, length);
		case RADEON_GPU_DEBUG_IRQ_TEST:
			return debug_irq_test(client, buffer, length);
		case RADEON_GPU_DEBUG_VM_TEST:
			return debug_vm_test(client, buffer, length);
#else
		case RADEON_GPU_DEBUG_ALLOC:
		case RADEON_GPU_DEBUG_FREE:
		case RADEON_GPU_DEBUG_STATS:
		case RADEON_GPU_DEBUG_GFX_TEST:
		case RADEON_GPU_DEBUG_IRQ_TEST:
		case RADEON_GPU_DEBUG_VM_TEST:
			return B_NOT_SUPPORTED;
#endif
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
render_read(void* /*cookie*/, off_t /*position*/, void* /*buffer*/,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
render_write(void* /*cookie*/, off_t /*position*/, const void* /*buffer*/,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


device_hooks gRenderNodeHooks = {
	render_open,
	render_close,
	render_free,
	render_ioctl,
	render_read,
	render_write,
	NULL,
	NULL,
	NULL,
	NULL
};


//	#pragma mark -


bool
radeon_gpu_has_render_node(const radeon_info& info)
{
	// The GFX8 APUs whose engine bring-up has been tested: only Stoney
	// Ridge so far. Widen this as others are brought up.
	if (info.pciID != 0x98e4)
		return false;

	uint64 barSize = frame_buffer_bar_size(*info.pci);
	if (barSize <= RADEON_GPU_RESERVED_BYTES) {
		LOG("no render node: the frame buffer BAR (%" B_PRIu64 " bytes) does "
			"not reach past the display's %d MB\n", barSize,
			RADEON_GPU_RESERVED_BYTES / (1024 * 1024));
		return false;
	}

	return true;
}


void
radeon_gpu_uninit_engine(radeon_info& info)
{
	radeon_engine* engine = info.engine;
	if (engine == NULL)
		return;
	info.engine = NULL;

	if (engine->engine != NULL) {
		// The region is not freed (it never is): the SMU keeps the TOC's
		// address in it.
		engine->engine->Shutdown();
		delete engine->engine;
		radeon_hd_release_device(info);
	}

	mutex_destroy(&engine->lock);
	delete engine;
}
