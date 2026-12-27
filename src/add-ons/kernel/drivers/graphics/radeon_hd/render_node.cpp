/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


// The render node, /dev/gpu/radeon_hd/<n>: one radeon_client per open file
// descriptor, sharing the card's radeon_gpu (the carve-out allocator).
// Everything a client allocated is released in its free hook, which Haiku
// also runs when the owning team dies.
//
// Locking order, outer to inner:
//	radeon_client::lock	the client's buffer objects, VA mappings, GpuVm and
//						its allocation table (changes; see radeon_gpu::lock)
//	radeon_engine::lock	the engine and every GpuVm (lock_engine(), which
//						takes gLock only briefly, before it)
//	radeon_gpu::lock	the carve-out allocator and the counters
// gpu->lock is never held while taking another lock or calling into the VM
// (areas are created and deleted with at most the client's lock held).
// Waits for submitted work (Engine::WaitSequence()) hold none of these: they
// may take up to the hang timeout, and the engine recovers from a hang then.
//
// Freeing does not wait: RADEON_GPU_BO_FREE and RADEON_GPU_VA_UNMAP take
// the BO or the mapping out of the client's view at once and leave what the
// GPU may still reach (the PTEs, the memory) as zombies until the client's
// work submitted before has signalled (see reap_zombies()).
// No later work may reach them: RADEON_GPU_CS_SUBMIT first releases every
// VA range zombie, waiting for it if needed, and RADEON_GPU_VA_MAP does not
// map over one before it is released.


#include "render_node.h"

#include <new>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <boot_item.h>
#include <frame_buffer_console.h>
#include <kernel.h>
#include <kernel/lock.h>
#include <team.h>
#include <util/atomic.h>
#include <vm/vm.h>

#include <radeon_gpu.h>

#include "device.h"
#include "driver.h"
#include "VramAllocator.h"
#include "gfx8/Engine.h"


// The RADEON_GPU_DEBUG_* ioctls are for tests only: they are built if
// RADEON_GPU_DEBUG_IOCTLS is defined (the jam variable of that name, see the
// Jamfile), and return B_NOT_SUPPORTED otherwise.

#define LOG(x...) dprintf("radeon_hd: gpu: " x)


// The same layout for 32- and 64-bit clients, with no padding to leak.
static_assert(sizeof(radeon_gpu_device_info) == 520,
	"radeon_gpu_device_info changed size");
static_assert(offsetof(radeon_gpu_device_info, max_gtt_bo_size) == 512,
	"radeon_gpu_device_info::max_gtt_bo_size moved");
static_assert(sizeof(radeon_gpu_timestamp) == 32,
	"radeon_gpu_timestamp changed size");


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
		// set once, under lock, with atomic_pointer_set(), so that
		// existing_engine() can read it without the lock; never cleared
		// before the driver is unloaded
		// holds a reference to the device (radeon_hd_acquire_device()), so
		// that the register and frame buffer mappings it uses stay
	int64			aliveSignalled;
		// atomic: the last sequence seen signalled while the engine was
		// alive (see alive_signalled())
};


// A buffer object (radeon_gpu.h). VRAM: [offset, offset + size) of the
// carve-out, from the allocator. GTT: a fully locked kernel area, zeroed by
// the VM, whose physical runs the GPU maps.
struct radeon_bo {
	uint32			handle;
	uint32			domain;			// RADEON_GPU_DOMAIN_*
	uint64			size;
	uint64			offset;			// VRAM: into the carve-out
	area_id			kernelArea;		// GTT: the pages, else -1
	physical_entry*	runs;			// GTT: their physical runs
	uint32			runCount;
	uint32			mappings;		// VA mappings of this BO
	area_id			teamArea;		// RADEON_GPU_BO_MAP_CPU's, or -1
	void*			teamAddress;
};


// Something the client freed that the GPU may still reach through work the
// client submitted before: a VA range whose PTEs are still valid (va != 0;
// client VAs start at Engine::kClientVaStart), or the memory of a BO
// (va == 0; bo describes it, its mappings are range zombies of their own).
// Released once `sequence` has signalled (reap_zombies()).
struct radeon_zombie {
	uint64			sequence;		// client->lastSubmitted when freed
	uint64			va;
	uint64			size;			// of the range
	radeon_bo		bo;				// for memory
};


// [va, va + size) of the client's address space maps [offset, offset +
// size) of BO `handle`.
struct radeon_va_mapping {
	uint64			va;
	uint64			size;
	uint64			offset;
	uint32			handle;
	uint32			flags;			// RADEON_GPU_VA_*
};


// The most VA mappings a client may have, which bounds the sorted array
// (inserting is a memmove).
static const uint32 kMaxMappings = 16384;


class ClientVmAllocator;


struct radeon_client {
	radeon_info*	info;
	radeon_gpu*		gpu;
	team_id			team;
	mutex			lock;
		// see the top of the file
	uint32			nextHandle;
	radeon_allocation* allocations;
		// changed with lock and gpu->lock held, read with either
	uint32			allocationCount;
	uint32			allocationCapacity;
	radeon_bo*		bos;
	uint32			boCount;
	uint32			boCapacity;
	uint64			gttBytes;
		// of its GTT BOs, at most RADEON_GPU_GTT_MAX_BYTES; zombies count
		// until their memory is freed
	radeon_va_mapping* mappings;
		// sorted by va, none overlapping
	uint32			mappingCount;
	uint32			mappingCapacity;
	gfx8::GpuVm*	vm;
		// made on the first RADEON_GPU_VA_MAP, bound to vmid; used with the
		// engine lock held
	ClientVmAllocator* vmAllocator;
	uint32			vmid;
	uint64			lastSubmitted;
		// the sequence of its last RADEON_GPU_CS_SUBMIT, 0 if none; set
		// with lock held, in the same hold as the checks of what that work
		// may reach (see wait_client_idle())
	uint32			resetCountAtOpen;
		// Engine::ResetCount() when it was opened (0 without the engine)
	radeon_zombie*	zombies;
		// in the order they were freed, so by sequence
	uint32			zombieCount;
	uint32			zombieCapacity;
	uint32			zombieRanges;
		// how many of them are VA ranges; they count against kMaxMappings
};


/*!	The client's page directory and tables, from the carve-out allocator.
	Locks the gpu itself: GpuVm calls it with the engine lock held.
*/
class ClientVmAllocator : public gfx8::GpuVm::Allocator {
public:
	ClientVmAllocator(radeon_gpu* gpu, uint8* frameBuffer)
		:
		fGpu(gpu),
		fFrameBuffer(frameBuffer),
		fBytes(0)
	{
	}

	virtual status_t Allocate(size_t size, size_t alignment,
		gfx8::GpuVm::Memory& memory)
	{
		uint64 rounded = (size + VramAllocator::kPageSize - 1)
			& ~(uint64)(VramAllocator::kPageSize - 1);
		if (alignment < VramAllocator::kPageSize)
			alignment = VramAllocator::kPageSize;

		uint64 offset;
		mutex_lock(&fGpu->lock);
		status_t status = fGpu->allocator.Allocate(rounded, alignment, offset);
		mutex_unlock(&fGpu->lock);
		if (status != B_OK)
			return status;

		memory.cpu = fFrameBuffer + offset;
		memory.mc = fGpu->vramGpuBase + offset;
		memory.size = rounded;
		fBytes += rounded;
		return B_OK;
	}

	virtual void Free(const gfx8::GpuVm::Memory& memory)
	{
		mutex_lock(&fGpu->lock);
		status_t status = fGpu->allocator.Free(memory.mc - fGpu->vramGpuBase,
			memory.size);
		mutex_unlock(&fGpu->lock);
		if (status != B_OK) {
			LOG("allocator refused to free page table at MC %#" B_PRIx64
				" (%s)\n", memory.mc, strerror(status));
		}
		fBytes -= memory.size;
	}

	uint64 Bytes() const
	{
		return fBytes;
	}

private:
	radeon_gpu*		fGpu;
	uint8*			fFrameBuffer;
	uint64			fBytes;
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
	uint64 mapped = (uint64)info.frame_buffer_size * 1024;
	if (boot != NULL && boot->physical_frame_buffer >= info.frame_buffer_phys
		&& boot->physical_frame_buffer < info.frame_buffer_phys + mapped) {
		uint64 bootEnd = boot->physical_frame_buffer - info.frame_buffer_phys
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
	uint64 memSize = (uint64)info.graphics_memory_size * 1024;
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


//	#pragma mark - client allocations (client->lock and gpu->lock held)


static int32
find_allocation(const radeon_client* client, uint32 handle)
{
	for (uint32 i = 0; i < client->allocationCount; i++) {
		if (client->allocations[i].handle == handle)
			return i;
	}
	return -1;
}


static int32
find_bo(const radeon_client* client, uint32 handle)
{
	for (uint32 i = 0; i < client->boCount; i++) {
		if (client->bos[i].handle == handle)
			return i;
	}
	return -1;
}


/*!	Debug allocations and BOs share the handles. Called with client->lock
	held.
*/
static uint32
next_handle(radeon_client* client)
{
	uint32 handle;
	do {
		handle = client->nextHandle++;
	} while (handle == 0 || find_allocation(client, handle) >= 0
		|| find_bo(client, handle) >= 0);
	return handle;
}


template<typename Type>
static status_t
reserve_slots(Type*& array, uint32 needed, uint32& capacity)
{
	if (needed <= capacity)
		return B_OK;

	uint32 newCapacity = capacity == 0 ? 16 : capacity;
	while (newCapacity < needed)
		newCapacity *= 2;
	Type* newArray = (Type*)realloc(array, newCapacity * sizeof(Type));
	if (newArray == NULL)
		return B_NO_MEMORY;

	array = newArray;
	capacity = newCapacity;
	return B_OK;
}


template<typename Type>
static status_t
reserve_slot(Type*& array, uint32 count, uint32& capacity)
{
	return reserve_slots(array, count + 1, capacity);
}


#ifdef RADEON_GPU_DEBUG_IOCTLS
static status_t
reserve_allocation_slot(radeon_client* client)
{
	return reserve_slot(client->allocations, client->allocationCount,
		client->allocationCapacity);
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
			info.engine->aliveSignalled = 0;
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
		gfx8::Engine* gfxEngine = new(std::nothrow) gfx8::Engine(
			(volatile uint32*)info.registers, info.frame_buffer,
			gpu->vramGpuBase, gpu->vramSize, regionOffset,
			RADEON_GPU_ENGINE_RESERVED_BYTES, info.pci, gPCI);
		if (gfxEngine == NULL) {
			radeon_hd_release_device(info);
			mutex_unlock(&engine->lock);
			return B_NO_MEMORY;
		}
		// Published only once constructed: see existing_engine().
		atomic_pointer_set(&engine->engine, gfxEngine);
		LOG("gfx engine region at carve-out offset %#" B_PRIx64 " (MC %#"
			B_PRIx64 "), %d MB\n", regionOffset,
			gpu->vramGpuBase + regionOffset,
			RADEON_GPU_ENGINE_RESERVED_BYTES / (1024 * 1024));
	}

	_engine = engine;
	return B_OK;
}


/*!	Returns the card's radeon_engine if its engine object has been created
	(without creating it), NULL otherwise. Both then stay (at the same
	addresses) until the driver is unloaded, which cannot happen while a
	render-node descriptor is open, so the caller may keep using them after
	this returns. Takes no engine lock, so as not to wait behind a Submit()
	that waits for ring space: the caller only uses what Engine.h allows
	without the lock (WaitSequence() and the lock-free queries).
*/
static radeon_engine*
existing_engine(radeon_client* client)
{
	mutex_lock(&gLock);
	radeon_engine* engine = client->info->engine;
	mutex_unlock(&gLock);
	if (engine == NULL || atomic_pointer_get(&engine->engine) == NULL)
		return NULL;
	return engine;
}


// How much longer than the hang timeout a wait for a client's work may
// take before its memory is given up as leaked: hang recovery (killing
// waves for up to 10 ms, then stopping the engine) has to fit in.
static const bigtime_t kIdleWaitMargin = 1000000;


/*!	Waits until all work the client submitted has finished, so that memory
	the GPU may reach through it (anything mapped in its VMID, user fences
	included) can be unmapped and freed. Called with client->lock held
	and returns with it held, but releases it while waiting, so the caller
	has to look up again whatever it found before.

	Why this is enough: cs_submit() checks what the work may reach, submits
	it and records client->lastSubmitted all in one hold of client->lock.
	When this returns B_OK, the lastSubmitted read since the lock was last
	taken has signalled, and a later submission has to wait for the lock,
	which the caller keeps until it has unmapped or freed what it wanted
	to: that submission's checks no longer find that memory. Each time the
	lock was dropped the loop starts over, since another thread of the
	client may have submitted meanwhile.

	The engine signals some submission within the hang timeout as long as
	work is outstanding (or recovers or stops, which signals everything),
	but the client's last one may be queued behind others: the deadline
	starts again whenever the signalled sequence moves, as the engine's
	hang timer does. B_TIMED_OUT if nothing signalled for that long; the
	caller must then not free anything the GPU may use. Another thread of
	the same client that keeps submitting can keep this waiting, but only
	for that client's own call.
*/
static status_t
wait_client_idle(radeon_client* client)
{
	uint64 waitedFor = 0;
	uint64 progress = 0;
	bigtime_t deadline = 0;

	while (true) {
		uint64 sequence = client->lastSubmitted;
		if (sequence == 0)
			return B_OK;

		// The engine object exists once anything was submitted.
		radeon_engine* engine = existing_engine(client);
		if (engine == NULL)
			return B_ERROR;

		// Lock-free.
		uint64 signalled = engine->engine->LastSignalled64();
		if (signalled >= sequence)
			return B_OK;

		bigtime_t now = system_time();
		if (sequence != waitedFor || signalled != progress) {
			waitedFor = sequence;
			progress = signalled;
			deadline = now + RADEON_GPU_HANG_TIMEOUT_US + kIdleWaitMargin;
		} else if (now >= deadline) {
			LOG("team %" B_PRId32 ": sequence %" B_PRIu64 " still not "
				"signalled (last %" B_PRIu64 ") after the hang timeout\n",
				client->team, sequence, signalled);
			return B_TIMED_OUT;
		}

		mutex_unlock(&client->lock);
		status_t status = engine->engine->WaitSequence(sequence, deadline);
		if (status != B_OK && status != B_TIMED_OUT) {
			// Interrupted, say: don't spin until the deadline.
			snooze(1000);
		}
		mutex_lock(&client->lock);
	}
}


/*!	Waits until `sequence` has signalled, bounded as wait_client_idle()
	waits (B_TIMED_OUT after that). Called with client->lock held and
	returns with it held, but releases it while waiting.
*/
static status_t
wait_for_sequence(radeon_client* client, uint64 sequence)
{
	uint64 progress = 0;
	bigtime_t deadline = 0;

	while (true) {
		radeon_engine* engine = existing_engine(client);
		if (engine == NULL)
			return sequence == 0 ? B_OK : B_ERROR;

		// Lock-free.
		uint64 signalled = engine->engine->LastSignalled64();
		if (signalled >= sequence)
			return B_OK;
		// Restarted whenever the engine signals more, see wait_client_idle().
		bigtime_t now = system_time();
		if (deadline == 0 || signalled != progress) {
			progress = signalled;
			deadline = now + RADEON_GPU_HANG_TIMEOUT_US + kIdleWaitMargin;
		} else if (now >= deadline) {
			LOG("team %" B_PRId32 ": sequence %" B_PRIu64 " still not "
				"signalled (last %" B_PRIu64 ") after the hang timeout\n",
				client->team, sequence, signalled);
			return B_TIMED_OUT;
		}

		mutex_unlock(&client->lock);
		status_t status = engine->engine->WaitSequence(sequence, deadline);
		if (status != B_OK && status != B_TIMED_OUT)
			snooze(1000);
		mutex_lock(&client->lock);
	}
}


/*!	The last sequence known to have signalled while the engine was alive:
	memory that work up to it reached may be freed. Sets `dead`.
	Lock-free; may be called with any of the locks held.

	Once the engine is dead, LastSignalled64() reports every sequence as
	signalled (_Die() force-signals them so that waiters wake), but the CP
	is left where it got stuck, mid-IB, and the rest of its ring (each
	submission's IBs and user fence write) is still ahead of it.
	So a dead engine's word is not taken: only what was seen signalled
	before it died counts. The engine is re-checked after reading the
	sequence, so that a value read while _Die() runs is not taken either;
	that needs _Die() to set fDead before it writes the forced sequence
	(see the report of milestone 4c; otherwise a reader could, for a few
	instructions, read the forced value with fDead still false).
*/
static uint64
alive_signalled(radeon_engine* engine, bool& dead)
{
	gfx8::Engine* gfxEngine = engine->engine;
	dead = gfxEngine->IsDead();
	if (!dead) {
		// LastSignalled64() ends with a memory barrier.
		int64 signalled = (int64)gfxEngine->LastSignalled64();
		dead = gfxEngine->IsDead();
		if (!dead) {
			int64 old = atomic_get64(&engine->aliveSignalled);
			while (signalled > old) {
				int64 previous = atomic_test_and_set64(
					&engine->aliveSignalled, signalled, old);
				if (previous == old)
					break;
				old = previous;
			}
		}
	}
	return (uint64)atomic_get64(&engine->aliveSignalled);
}


//	#pragma mark - buffer objects and VA mappings (client->lock held)


/*!	Index of the first mapping at or above `va`. */
static uint32
lower_mapping(const radeon_client* client, uint64 va)
{
	uint32 low = 0;
	uint32 high = client->mappingCount;
	while (low < high) {
		uint32 middle = (low + high) / 2;
		if (client->mappings[middle].va < va)
			low = middle + 1;
		else
			high = middle;
	}
	return low;
}


/*!	Index of the mapping that contains `va`, or -1. */
static int32
find_mapping_at(const radeon_client* client, uint64 va)
{
	uint32 index = lower_mapping(client, va);
	if (index < client->mappingCount && client->mappings[index].va == va)
		return index;
	if (index == 0)
		return -1;
	const radeon_va_mapping& mapping = client->mappings[index - 1];
	return va - mapping.va < mapping.size ? (int32)index - 1 : -1;
}


/*!	Whether all of [va, va + size) is mapped, with `flag` in every mapping
	it crosses.
*/
static bool
range_mapped(const radeon_client* client, uint64 va, uint64 size,
	uint32 flag)
{
	if (size == 0 || va + size < va)
		return false;
	uint64 end = va + size;

	int32 index = find_mapping_at(client, va);
	while (index >= 0) {
		const radeon_va_mapping& mapping = client->mappings[index];
		if ((mapping.flags & flag) == 0)
			return false;
		uint64 mappingEnd = mapping.va + mapping.size;
		if (mappingEnd >= end)
			return true;
		index++;
		if ((uint32)index >= client->mappingCount
			|| client->mappings[index].va != mappingEnd)
			return false;
	}
	return false;
}


/*!	Index of the mapping at exactly [va, va + size), or -1. */
static int32
find_exact_mapping(const radeon_client* client, uint64 va, uint64 size)
{
	uint32 index = lower_mapping(client, va);
	if (client->vm == NULL || index >= client->mappingCount
		|| client->mappings[index].va != va
		|| client->mappings[index].size != size)
		return -1;
	return index;
}


/*!	The client VA at which [offset, offset + size) of `bo` lies inside one
	of its mappings with RADEON_GPU_VA_WRITE, or 0 if none covers it. Every
	such mapping reaches the same memory, so the first one found will do.
*/
static uint64
writeable_va(const radeon_client* client, const radeon_bo& bo,
	uint64 offset, uint64 size)
{
	if (bo.mappings == 0)
		return 0;
	for (uint32 i = 0; i < client->mappingCount; i++) {
		const radeon_va_mapping& mapping = client->mappings[i];
		if (mapping.handle == bo.handle
			&& (mapping.flags & RADEON_GPU_VA_WRITE) != 0
			&& offset >= mapping.offset
			&& offset + size <= mapping.offset + mapping.size)
			return mapping.va + (offset - mapping.offset);
	}
	return 0;
}


static void
remove_mapping(radeon_client* client, uint32 index)
{
	int32 bo = find_bo(client, client->mappings[index].handle);
	if (bo >= 0)
		client->bos[bo].mappings--;

	memmove(&client->mappings[index], &client->mappings[index + 1],
		(client->mappingCount - index - 1) * sizeof(radeon_va_mapping));
	client->mappingCount--;
}


/*!	Writes the PTEs of [va, va + size) for [offset, offset + size) of `bo`.
	Engine lock held. On failure, the caller unmaps the whole range.
*/
static status_t
map_bo_range(radeon_client* client, const radeon_bo& bo, uint64 va,
	uint64 offset, uint64 size, uint32 vaFlags)
{
	uint32 flags = 0;
	if ((vaFlags & RADEON_GPU_VA_READ) != 0)
		flags |= gfx8::GpuVm::kReadable;
	if ((vaFlags & RADEON_GPU_VA_WRITE) != 0)
		flags |= gfx8::GpuVm::kWriteable;
	if ((vaFlags & RADEON_GPU_VA_EXECUTE) != 0)
		flags |= gfx8::GpuVm::kExecutable;

	if (bo.domain == RADEON_GPU_DOMAIN_VRAM) {
		return client->vm->Map(va, bo.offset + offset, size,
			flags | gfx8::GpuVm::kVram);
	}

	// GTT: the physical runs that [offset, offset + size) crosses.
	flags |= gfx8::GpuVm::kSystem | gfx8::GpuVm::kSnooped;
	uint64 runStart = 0;
	for (uint32 i = 0; i < bo.runCount && size > 0; i++) {
		uint64 runSize = bo.runs[i].size;
		if (offset >= runStart + runSize) {
			runStart += runSize;
			continue;
		}
		uint64 skip = offset - runStart;
		uint64 chunk = min_c(runSize - skip, size);
		status_t status = client->vm->Map(va,
			bo.runs[i].address + skip, chunk, flags);
		if (status != B_OK)
			return status;
		va += chunk;
		offset += chunk;
		size -= chunk;
		runStart += runSize;
	}
	return size == 0 ? B_OK : B_BAD_DATA;
}


/*!	Deletes the BO's area in the client's team, if it still exists there
	(the team may be gone, or have exec()ed, taking its areas with it).
*/
static void
unmap_bo_cpu(radeon_client* client, radeon_bo& bo)
{
	if (bo.teamArea < 0)
		return;
	vm_delete_area(client->team, bo.teamArea, true);
	bo.teamArea = -1;
	bo.teamAddress = NULL;
}


/*!	Returns a BO's memory: to the allocator (VRAM), or to the system (GTT).
	The GPU must no longer reach it.
*/
static void
free_bo_memory(radeon_client* client, const radeon_bo& bo)
{
	radeon_gpu* gpu = client->gpu;

	if (bo.domain == RADEON_GPU_DOMAIN_VRAM) {
		mutex_lock(&gpu->lock);
		status_t status = gpu->allocator.Free(bo.offset, bo.size);
		gpu->allocations--;
		mutex_unlock(&gpu->lock);
		if (status != B_OK) {
			LOG("team %" B_PRId32 ": allocator refused to free BO %" B_PRIu32
				" (%s)\n", client->team, bo.handle, strerror(status));
		}
	} else {
		delete_area(bo.kernelArea);
		free(bo.runs);
		client->gttBytes -= bo.size;
	}
}


/*!	Frees a BO that has no VA mappings left, at once: the GPU must no
	longer reach it.
*/
static void
free_bo(radeon_client* client, uint32 index)
{
	radeon_bo bo = client->bos[index];
	unmap_bo_cpu(client, bo);
	free_bo_memory(client, bo);
	client->bos[index] = client->bos[--client->boCount];
}


/*!	Index of a VA range zombie that overlaps [va, va + size), or -1. A
	linear search: zombies are usually few, since every ioctl reaps them.
*/
static int32
find_zombie_range(const radeon_client* client, uint64 va, uint64 size)
{
	if (client->zombieRanges == 0)
		return -1;
	for (uint32 i = 0; i < client->zombieCount; i++) {
		const radeon_zombie& zombie = client->zombies[i];
		if (zombie.va != 0 && zombie.va < va + size
			&& va < zombie.va + zombie.size)
			return i;
	}
	return -1;
}


/*!	Whether the client has BO memory of `domain` waiting to be freed;
	`sequence` is then the last of their sequences.
*/
static bool
newest_memory_zombie(const radeon_client* client, uint32 domain,
	uint64& sequence)
{
	for (int32 i = client->zombieCount - 1; i >= 0; i--) {
		const radeon_zombie& zombie = client->zombies[i];
		if (zombie.va == 0 && zombie.bo.domain == domain) {
			sequence = zombie.sequence;
			return true;
		}
	}
	return false;
}


/*!	The sequence of the client's last VA range zombie (it has one). */
static uint64
newest_range_zombie(const radeon_client* client)
{
	for (int32 i = client->zombieCount - 1; i >= 0; i--) {
		if (client->zombies[i].va != 0)
			return client->zombies[i].sequence;
	}
	return 0;
}


static uint64
oldest_range_zombie(const radeon_client* client)
{
	for (uint32 i = 0; i < client->zombieCount; i++) {
		if (client->zombies[i].va != 0)
			return client->zombies[i].sequence;
	}
	return 0;
}


static void
add_zombie_range(radeon_client* client, uint64 sequence, uint64 va,
	uint64 size)
{
	radeon_zombie& zombie = client->zombies[client->zombieCount++];
	memset(&zombie, 0, sizeof(zombie));
	zombie.sequence = sequence;
	zombie.va = va;
	zombie.size = size;
	client->zombieRanges++;
}


/*!	Releases the zombies the GPU can no longer reach, without waiting:
	those whose sequence has signalled (a prefix of the list, which is in
	sequence order), or all of them once the engine is dead. First the PTEs
	of every released range are cleared, then the VMID's TLB is invalidated
	once (with the engine lock held), then the memory is freed (with only
	the client's lock held): a BO's ranges are always released together
	with or before its memory, since their sequences are not later.

	A dead engine: its CP is left stuck mid-IB, maybe on something that
	could still change (a WAIT_REG_MEM on memory), so it must be assumed
	that it may run on. Everything it reaches through the client's VMID,
	the IB it is fetching included, goes through the PTEs: once they are
	cleared and the TLB is invalidated (which only needs the memory
	controller, so it works on a dead engine), it reads the dummy page
	and its writes go there, so that memory may be freed. User fences are
	written through the VMID too (the fence IB, Engine::Submit()), and
	nothing of the client's is reached past it. (Page tables and the fence
	IB page stay with the GpuVm until render_free() unbinds the VMID.)

	Called with client->lock held. B_ERROR, leaving the zombies as they
	are, if the engine cannot be locked (cannot happen: ranges exist only
	with a GpuVm, and so the engine object).
*/
static status_t
reap_zombies(radeon_client* client)
{
	if (client->zombieCount == 0)
		return B_OK;

	uint64 signalled = 0;
	bool dead = false;
	radeon_engine* engine = existing_engine(client);
	if (engine != NULL)
		signalled = alive_signalled(engine, dead);

	uint32 count = 0;
	uint32 ranges = 0;
	while (count < client->zombieCount
		&& (dead || client->zombies[count].sequence <= signalled)) {
		if (client->zombies[count].va != 0)
			ranges++;
		count++;
	}
	if (count == 0)
		return B_OK;

	if (ranges > 0) {
		if (client->vm == NULL || lock_engine(client, engine) != B_OK)
			return B_ERROR;
		for (uint32 i = 0; i < count; i++) {
			const radeon_zombie& zombie = client->zombies[i];
			if (zombie.va != 0)
				client->vm->Unmap(zombie.va, zombie.size);
		}
		engine->engine->FlushVm(client->vmid);
		mutex_unlock(&engine->lock);
	}

	for (uint32 i = 0; i < count; i++) {
		const radeon_zombie& zombie = client->zombies[i];
		if (zombie.va == 0)
			free_bo_memory(client, zombie.bo);
	}

	client->zombieRanges -= ranges;
	client->zombieCount -= count;
	memmove(client->zombies, client->zombies + count,
		client->zombieCount * sizeof(radeon_zombie));
	return B_OK;
}


/*!	Takes BO `index` out of the client's view at once (its handle, its VA
	mappings, its area in the team) and leaves its PTEs and memory as
	zombies until the client's work submitted so far has signalled; if it
	has, they are released before this returns. B_NO_MEMORY, changing
	nothing, if the zombie list cannot grow.
*/
static status_t
free_bo_deferred(radeon_client* client, uint32 index)
{
	radeon_bo& bo = client->bos[index];
	status_t status = reserve_slots(client->zombies,
		client->zombieCount + bo.mappings + 1, client->zombieCapacity);
	if (status != B_OK)
		return status;

	uint64 sequence = client->lastSubmitted;
	unmap_bo_cpu(client, bo);

	for (int32 i = client->mappingCount - 1; i >= 0 && bo.mappings > 0;
			i--) {
		const radeon_va_mapping& mapping = client->mappings[i];
		if (mapping.handle != bo.handle)
			continue;
		add_zombie_range(client, sequence, mapping.va, mapping.size);
		remove_mapping(client, i);
	}

	radeon_zombie& zombie = client->zombies[client->zombieCount++];
	memset(&zombie, 0, sizeof(zombie));
	zombie.sequence = sequence;
	zombie.bo = bo;
	client->bos[index] = client->bos[--client->boCount];

	// Fails only where it cannot; the zombies are then reaped later.
	reap_zombies(client);
	return B_OK;
}


/*!	Locks system pages for a GTT BO (zeroed: the VM clears the pages of a
	new area) and collects their physical runs.
*/
static status_t
create_gtt_memory(radeon_bo& bo)
{
	void* address;
	area_id area = create_area("radeon_hd gtt bo", &address,
		B_ANY_KERNEL_ADDRESS, bo.size, B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (area < 0)
		return area;

	uint32 count = bo.size / B_PAGE_SIZE;
	physical_entry* runs = (physical_entry*)malloc(
		count * sizeof(physical_entry));
	if (runs == NULL) {
		delete_area(area);
		return B_NO_MEMORY;
	}

	status_t status = get_memory_map_etc(B_CURRENT_TEAM, address, bo.size,
		runs, &count);
	if (status != B_OK) {
		free(runs);
		delete_area(area);
		return status;
	}

	physical_entry* shrunk = (physical_entry*)realloc(runs,
		count * sizeof(physical_entry));
	if (shrunk != NULL)
		runs = shrunk;

	bo.kernelArea = area;
	bo.runs = runs;
	bo.runCount = count;
	return B_OK;
}


/*!	Makes the client's address space and binds it to a VMID. Engine lock
	held.
*/
static status_t
create_client_vm(radeon_client* client, gfx8::Engine* engine)
{
	ClientVmAllocator* allocator = new(std::nothrow) ClientVmAllocator(
		client->gpu, client->info->frame_buffer);
	if (allocator == NULL)
		return B_NO_MEMORY;

	gfx8::GpuVm* vm = new(std::nothrow) gfx8::GpuVm(engine->GetGpu(),
		*allocator, engine->VramSize());
	if (vm == NULL) {
		delete allocator;
		return B_NO_MEMORY;
	}

	uint32 vmid = 0;
	status_t status = vm->Init(gfx8::Engine::VaSize());
	if (status == B_OK)
		status = engine->BindVm(*vm, vmid);
	if (status != B_OK) {
		LOG("team %" B_PRId32 ": no GPU address space: %s, %" B_PRIu32
			" VMIDs free\n", client->team, strerror(status),
			engine->FreeVmids());
		delete vm;
		delete allocator;
		return status;
	}

	client->vm = vm;
	client->vmAllocator = allocator;
	client->vmid = vmid;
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
	info.va_start = gfx8::Engine::kClientVaStart;
	info.va_end = gfx8::Engine::kClientVaEnd;

	// Without the engine object (nothing has used it yet), every client
	// VMID is free; this does not create it.
	info.vmids_free = 16 - gfx8::Engine::kFirstClientVmid;
	mutex_lock(&gLock);
	radeon_engine* engine = client->info->engine;
	mutex_unlock(&gLock);
	if (engine != NULL) {
		// The radeon_engine lives until the driver is unloaded.
		mutex_lock(&engine->lock);
		if (engine->engine != NULL)
			info.vmids_free = engine->engine->FreeVmids();
		mutex_unlock(&engine->lock);
	}

	if (user_memcpy(buffer, &info, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


static void
copy_firmware_version(radeon_gpu_fw_version& version,
	const gfx8::SmuMemory& firmware, uint32 image)
{
	version.version = firmware.images[image].fw.ucodeVersion;
	version.feature = firmware.images[image].fw.featureVersion;
}


/*!	RADEON_GPU_QUERY_INFO. The engine part comes from Engine::QueryConfig(),
	which brings the engine up if needed and reads no register for the
	call: what it reports was read during the bring-up. The fields follow
	Linux's drm_amdgpu_info_device and libdrm's amdgpu_gpu_info, which
	Mesa's ac_query_gpu_info() fills from (Linux v6.12 amdgpu_kms.c,
	gfx_v8_0.c, vi.c).
*/
static status_t
query_info(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_device_info));
	if (status != B_OK)
		return status;

	gfx8::GfxConfig config;
	const gfx8::SmuMemory* firmware = NULL;
	radeon_engine* engine;
	status = lock_engine(client, engine);
	if (status != B_OK)
		return status;
	status = engine->engine->QueryConfig(config, firmware);
	mutex_unlock(&engine->lock);
	if (status != B_OK)
		return status;

	const radeon_info& info = *client->info;
	radeon_gpu_device_info out;
	memset(&out, 0, sizeof(out));
	out.version = RADEON_GPU_IOCTL_VERSION;
	out.pci_device_id = info.pciID;
	out.pci_revision = info.pci->revision;
	// Haiku's pci_info has no domain: its bus numbers are system-wide.
	out.pci_domain = 0;
	out.pci_bus = info.pci->bus;
	out.pci_device = info.pci->device;
	out.pci_function = info.pci->function;
	// Linux's vi_get_rev_id() reads ATI_REV_ID of CC_DRM_ID_STRAPS through
	// the SMC on APUs, at an index our headers don't have, so chip_rev
	// stays 0; vi_common_early_init() gives Stoney external_rev_id =
	// rev_id + 0x61, which is what Mesa tells Stoney apart by.
	out.chip_rev = 0;
	out.chip_external_rev = out.chip_rev + 0x61;

	// Fixed for the life of the gpu, no lock needed.
	out.vram_size = client->gpu->allocator.Size();
	out.vram_visible_size = out.vram_size;
	out.gtt_size = RADEON_GPU_GTT_MAX_BYTES;
	out.max_bo_size = RADEON_GPU_BO_MAX_SIZE;
	out.max_gtt_bo_size = RADEON_GPU_GTT_BO_MAX_SIZE;
	out.va_start = gfx8::Engine::kClientVaStart;
	out.va_end = gfx8::Engine::kClientVaEnd;
	out.va_alignment = B_PAGE_SIZE;
	out.gpu_counter_freq = gfx8::Engine::kGpuCounterFrequency;

	out.num_shader_engines = config.numShaderEngines;
	out.num_shader_arrays_per_engine = config.numShaderArraysPerEngine;
	out.max_cu_per_sh = config.maxCuPerSh;
	out.cu_active_number = config.cuActiveNumber;
	out.cu_ao_mask = config.cuAoMask;
	memcpy(out.cu_bitmap, config.cuBitmap, sizeof(out.cu_bitmap));
	out.num_rb_pipes = config.numRbs;
	out.enabled_rb_pipes_mask = config.activeRbs;
	memcpy(out.backend_disable, config.rbBackendDisable,
		sizeof(out.backend_disable));
	out.num_hw_gfx_contexts = config.maxHwContexts;
	out.ce_ram_size = config.ceRamSize;

	out.gb_addr_config = config.gbAddrConfig;
	out.mc_arb_ramcfg = config.mcArbRamcfg;
	memcpy(out.gb_tile_mode, config.tileMode, sizeof(out.gb_tile_mode));
	memcpy(out.gb_macrotile_mode, config.macrotileMode,
		sizeof(out.gb_macrotile_mode));
	memcpy(out.pa_sc_raster_config, config.rasterConfig,
		sizeof(out.pa_sc_raster_config));
	memcpy(out.pa_sc_raster_config_1, config.rasterConfig1,
		sizeof(out.pa_sc_raster_config_1));

	copy_firmware_version(out.me, *firmware, gfx8::kSmuImageMe);
	copy_firmware_version(out.pfp, *firmware, gfx8::kSmuImagePfp);
	copy_firmware_version(out.ce, *firmware, gfx8::kSmuImageCe);
	copy_firmware_version(out.rlc, *firmware, gfx8::kSmuImageRlc);
	copy_firmware_version(out.mec, *firmware, gfx8::kSmuImageMec);
	copy_firmware_version(out.sdma, *firmware, gfx8::kSmuImageSdma);
	out.smc_version = firmware->smuVersion;

	if (user_memcpy(buffer, &out, sizeof(out)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


static status_t
gpu_timestamp(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_timestamp));
	if (status != B_OK)
		return status;

	radeon_gpu_timestamp request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.flags != 0 || request._reserved != 0)
		return B_BAD_VALUE;

	// Lock-free once the engine runs, so that a timestamp doesn't wait
	// behind a CS_SUBMIT that holds the engine lock while the ring is full.
	radeon_engine* engine = existing_engine(client);
	if (engine == NULL || !engine->engine->IsRunning()) {
		gfx8::GfxConfig config;
		const gfx8::SmuMemory* firmware;
		status = lock_engine(client, engine);
		if (status != B_OK)
			return status;
		if (engine->engine->IsDead()) {
			// QueryConfig() would log this on every call, a frame's worth
			// of syslog lines per second.
			mutex_unlock(&engine->lock);
			return B_DEV_NOT_READY;
		}
		status = engine->engine->QueryConfig(config, firmware);
		mutex_unlock(&engine->lock);
		if (status != B_OK)
			return status;
	}

	uint64 counter;
	bigtime_t before;
	bigtime_t after;
	status = engine->engine->ReadGpuClock(counter, before, after);
	if (status != B_OK)
		return status;

	request._reserved = 0;
	request.gpu_counter = counter;
	request.system_time_before = before;
	request.system_time_after = after;
	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


/*!	Gets the memory of a new BO: from the carve-out allocator, zeroed
	(VRAM), or locked system pages (GTT, within the client's
	RADEON_GPU_GTT_MAX_BYTES). Called with client->lock held.
*/
static status_t
allocate_bo_memory(radeon_client* client, radeon_bo& bo, uint64 alignment)
{
	radeon_gpu* gpu = client->gpu;

	if (bo.domain == RADEON_GPU_DOMAIN_VRAM) {
		mutex_lock(&gpu->lock);
		status_t status = gpu->allocator.Allocate(bo.size, alignment,
			bo.offset);
		if (status == B_OK)
			gpu->allocations++;
		mutex_unlock(&gpu->lock);
		if (status == B_OK) {
			memset(client->info->frame_buffer + bo.offset, 0,
				bo.size);
		}
		return status;
	}

	if (client->gttBytes + bo.size > RADEON_GPU_GTT_MAX_BYTES)
		return B_NO_MEMORY;
	status_t status = create_gtt_memory(bo);
	if (status == B_OK)
		client->gttBytes += bo.size;
	return status;
}


static status_t
bo_create(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_bo_create));
	if (status != B_OK)
		return status;

	radeon_gpu_bo_create request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	if (request.flags != 0
		|| (request.domain != RADEON_GPU_DOMAIN_VRAM
			&& request.domain != RADEON_GPU_DOMAIN_GTT)
		|| request.size == 0
		|| request.size > (request.domain == RADEON_GPU_DOMAIN_GTT
			? RADEON_GPU_GTT_BO_MAX_SIZE : RADEON_GPU_BO_MAX_SIZE))
		return B_BAD_VALUE;
	if (request.alignment != 0
		&& ((request.alignment & (request.alignment - 1)) != 0
			|| request.alignment > kMaxAlignment))
		return B_BAD_VALUE;

	if (request.domain == RADEON_GPU_DOMAIN_VRAM) {
		// The mode may have changed since the allocator was set up.
		uint64 displayEnd = display_end(*client->info);
		if (displayEnd > RADEON_GPU_RESERVED_BYTES) {
			LOG("team %" B_PRId32 ": BO refused, the display now uses %"
				B_PRIu64 " bytes of the carve-out\n", client->team,
				displayEnd);
			return B_NOT_ALLOWED;
		}
	}

	radeon_bo bo;
	memset(&bo, 0, sizeof(bo));
	bo.domain = request.domain;
	bo.size = (request.size + VramAllocator::kPageSize - 1)
		& ~(uint64)(VramAllocator::kPageSize - 1);
	bo.kernelArea = -1;
	bo.teamArea = -1;

	mutex_lock(&client->lock);

	status = allocate_bo_memory(client, bo, request.alignment);
	uint64 sequence;
	if (status == B_NO_MEMORY
		&& newest_memory_zombie(client, bo.domain, sequence)) {
		// Memory this client freed may only be waiting for its work to
		// finish: wait for that (bounded) rather than fail, as when
		// RADEON_GPU_BO_FREE waited itself. This drops the lock.
		if (wait_for_sequence(client, sequence) == B_OK
			&& reap_zombies(client) == B_OK)
			status = allocate_bo_memory(client, bo, request.alignment);
	}
	if (status == B_OK) {
		status = reserve_slot(client->bos, client->boCount,
			client->boCapacity);
		if (status != B_OK)
			free_bo_memory(client, bo);
	}
	if (status == B_OK) {
		bo.handle = next_handle(client);
		client->bos[client->boCount++] = bo;
	}

	mutex_unlock(&client->lock);

	if (status != B_OK) {
		LOG("team %" B_PRId32 ": %s BO of %#" B_PRIx64 " bytes failed: %s\n",
			client->team,
			bo.domain == RADEON_GPU_DOMAIN_VRAM ? "VRAM" : "GTT", bo.size,
			strerror(status));
		return status;
	}

	request.handle = bo.handle;
	request._reserved = 0;
	request.allocated_size = bo.size;
	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK) {
		// The caller can't learn the handle, so take it back (once its
		// other threads' work, which could have guessed it, has finished;
		// if the zombie list cannot grow, render_free() frees it).
		mutex_lock(&client->lock);
		int32 index = find_bo(client, bo.handle);
		if (index >= 0)
			free_bo_deferred(client, index);
		mutex_unlock(&client->lock);
		return B_BAD_ADDRESS;
	}

	return B_OK;
}


static status_t
bo_free(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_bo_free));
	if (status != B_OK)
		return status;

	radeon_gpu_bo_free request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.handle == 0)
		return B_BAD_VALUE;

	mutex_lock(&client->lock);

	// The GPU may still use it (through its mappings, or as a fence BO)
	// until the client's work has finished: its PTEs and memory stay until
	// then, but the handle goes now.
	int32 index = find_bo(client, request.handle);
	if (index < 0)
		status = B_BAD_VALUE;
	else
		status = free_bo_deferred(client, index);

	mutex_unlock(&client->lock);
	return status;
}


static status_t
bo_map_cpu(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_bo_map_cpu));
	if (status != B_OK)
		return status;

	radeon_gpu_bo_map_cpu request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.handle == 0)
		return B_BAD_VALUE;

	mutex_lock(&client->lock);

	int32 index = find_bo(client, request.handle);
	if (index < 0) {
		mutex_unlock(&client->lock);
		return B_BAD_VALUE;
	}
	radeon_bo& bo = client->bos[index];

	if (bo.teamArea >= 0) {
		// Still there? An exec() deletes the team's areas.
		area_info areaInfo;
		if (get_area_info(bo.teamArea, &areaInfo) != B_OK
			|| areaInfo.team != client->team
			|| areaInfo.address != bo.teamAddress) {
			bo.teamArea = -1;
			bo.teamAddress = NULL;
		}
	}

	if (bo.teamArea < 0) {
		// The area is created in the calling team (the client's: see
		// render_ioctl()) by the kernel, B_KERNEL_AREA so that the team
		// cannot delete, resize, clone or reprotect it, and not cloneable
		// by other teams. VRAM: the frame buffer BAR, write-combined like
		// the kernel's mapping of it. GTT: a clone of the kernel area,
		// sharing its locked pages (kernel = true, so the source needn't
		// be B_CLONEABLE_AREA).
		void* address = NULL;
		uint32 protection = B_READ_AREA | B_WRITE_AREA | B_KERNEL_AREA;
		area_id area;
		if (bo.domain == RADEON_GPU_DOMAIN_VRAM) {
			// B_SHARED_AREA (as vm_clone_area() sets for GTT): fork() then
			// shares the device cache instead of making the parent's
			// mapping copy-on-write, which has no pages to copy; the
			// child's copy has no PTEs and faults if touched.
			area = vm_map_physical_memory(client->team, "radeon_hd bo",
				&address, B_RANDOMIZED_ANY_ADDRESS | B_WRITE_COMBINING_MEMORY,
				bo.size, protection | B_SHARED_AREA,
				client->info->frame_buffer_phys + bo.offset,
				false);
		} else {
			area = vm_clone_area(client->team, "radeon_hd bo", &address,
				B_RANDOMIZED_ANY_ADDRESS, protection, REGION_NO_PRIVATE_MAP,
				bo.kernelArea, true);
		}
		if (area < 0) {
			mutex_unlock(&client->lock);
			LOG("team %" B_PRId32 ": cannot map BO %" B_PRIu32 " for the "
				"CPU: %s\n", client->team, bo.handle, strerror(area));
			return area;
		}
		bo.teamArea = area;
		bo.teamAddress = address;
	}

	request.area = bo.teamArea;
	request.address = (addr_t)bo.teamAddress;
	request.size = bo.size;

	mutex_unlock(&client->lock);

	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


static status_t
va_map(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_va_map));
	if (status != B_OK)
		return status;

	radeon_gpu_va_map request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	const uint64 pageMask = VramAllocator::kPageSize - 1;
	const uint64 vaStart = gfx8::Engine::kClientVaStart;
	const uint64 vaEnd = gfx8::Engine::kClientVaEnd;
	if (request.handle == 0
		|| (request.flags & RADEON_GPU_VA_READ) == 0
		|| (request.flags & ~(uint32)(RADEON_GPU_VA_READ | RADEON_GPU_VA_WRITE
			| RADEON_GPU_VA_EXECUTE)) != 0
		|| ((request.va | request.offset | request.size) & pageMask) != 0
		|| request.size == 0
		|| request.va < vaStart || request.va >= vaEnd
		|| request.size > vaEnd - request.va)
		return B_BAD_VALUE;

	mutex_lock(&client->lock);

	int32 index;
	uint32 insert;
	while (true) {
		index = find_bo(client, request.handle);
		if (index < 0 || request.offset >= client->bos[index].size
			|| request.size > client->bos[index].size - request.offset) {
			mutex_unlock(&client->lock);
			return B_BAD_VALUE;
		}

		insert = lower_mapping(client, request.va);
		if ((insert > 0 && client->mappings[insert - 1].va
					+ client->mappings[insert - 1].size > request.va)
			|| (insert < client->mappingCount
				&& client->mappings[insert].va < request.va + request.size)) {
			mutex_unlock(&client->lock);
			return B_BUSY;
		}

		// A range the client unmapped or freed whose PTEs its earlier work
		// may still use: wait for that work (bounded by the hang timeout;
		// B_BUSY if it doesn't finish), release it, and check everything
		// again, since waiting drops the lock.
		int32 zombie = find_zombie_range(client, request.va, request.size);
		if (zombie >= 0) {
			status = wait_for_sequence(client,
				client->zombies[zombie].sequence);
			if (status == B_OK)
				status = reap_zombies(client);
			if (status != B_OK) {
				mutex_unlock(&client->lock);
				return B_BUSY;
			}
			continue;
		}

		// Dying ranges count against the limit until released: wait for the
		// oldest before refusing, and check everything again, since waiting
		// drops the lock.
		if (client->mappingCount + client->zombieRanges >= kMaxMappings
			&& client->zombieRanges > 0
			&& wait_for_sequence(client, oldest_range_zombie(client)) == B_OK
			&& reap_zombies(client) == B_OK) {
			continue;
		}
		break;
	}

	if (client->mappingCount + client->zombieRanges >= kMaxMappings)
		status = B_NO_MEMORY;
	else {
		status = reserve_slot(client->mappings, client->mappingCount,
			client->mappingCapacity);
	}

	radeon_engine* engine = NULL;
	if (status == B_OK)
		status = lock_engine(client, engine);
	if (status != B_OK) {
		mutex_unlock(&client->lock);
		return status;
	}

	if (client->vm == NULL)
		status = create_client_vm(client, engine->engine);
	if (status == B_OK) {
		radeon_bo& bo = client->bos[index];
		status = map_bo_range(client, bo, request.va, request.offset,
			request.size, request.flags);
		if (status != B_OK)
			client->vm->Unmap(request.va, request.size);
		engine->engine->FlushVm(client->vmid);

		if (status == B_OK) {
			memmove(&client->mappings[insert + 1], &client->mappings[insert],
				(client->mappingCount - insert) * sizeof(radeon_va_mapping));
			radeon_va_mapping& mapping = client->mappings[insert];
			mapping.va = request.va;
			mapping.size = request.size;
			mapping.offset = request.offset;
			mapping.handle = request.handle;
			mapping.flags = request.flags;
			client->mappingCount++;
			bo.mappings++;
		}
	}

	mutex_unlock(&engine->lock);
	mutex_unlock(&client->lock);

	if (status != B_OK && status != B_BUSY) {
		LOG("team %" B_PRId32 ": VA map of BO %" B_PRIu32 " at %#" B_PRIx64
			" failed: %s\n", client->team, request.handle, request.va,
			strerror(status));
	}
	return status;
}


static status_t
va_unmap(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_va_unmap));
	if (status != B_OK)
		return status;

	radeon_gpu_va_unmap request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	mutex_lock(&client->lock);

	// The client's work may still use the mapping: its PTEs stay (as a
	// zombie, which VA_MAP doesn't map over) until that has finished, but
	// the mapping goes now.
	int32 index = find_exact_mapping(client, request.va, request.size);
	if (index < 0)
		status = B_ENTRY_NOT_FOUND;
	else {
		status = reserve_slot(client->zombies, client->zombieCount,
			client->zombieCapacity);
	}
	if (status == B_OK) {
		add_zombie_range(client, client->lastSubmitted, request.va,
			request.size);
		remove_mapping(client, index);
		// Releases it now if that work has finished (it fails only where
		// it cannot; it is then reaped later).
		reap_zombies(client);
	}

	mutex_unlock(&client->lock);
	return status;
}


static status_t
cs_submit(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_cs_submit));
	if (status != B_OK)
		return status;

	radeon_gpu_cs_submit request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;

	if (request.ib_count == 0 || request.ib_count > RADEON_GPU_CS_MAX_IBS
		|| request.flags != 0 || request._reserved[0] != 0
		|| request._reserved[1] != 0 || (request.fence_offset & 7) != 0)
		return B_BAD_VALUE;

	// Everything from userland is copied before any lock is taken.
	if ((addr_t)request.ibs != request.ibs)
		return B_BAD_ADDRESS;
	void* userIbs = (void*)(addr_t)request.ibs;
	size_t ibsLength = request.ib_count * sizeof(radeon_gpu_cs_ib);
	radeon_gpu_cs_ib ibs[RADEON_GPU_CS_MAX_IBS];
	status = check_user_buffer(userIbs, ibsLength, ibsLength);
	if (status != B_OK)
		return status;
	if (user_memcpy(ibs, userIbs, ibsLength) != B_OK)
		return B_BAD_ADDRESS;

	gfx8::Engine::SubmitIb submitIbs[RADEON_GPU_CS_MAX_IBS];
	for (uint32 i = 0; i < request.ib_count; i++) {
		const radeon_gpu_cs_ib& ib = ibs[i];
		if ((ib.va & 3) != 0 || ib.dwords == 0
			|| ib.dwords > RADEON_GPU_CS_MAX_IB_DWORDS || ib.flags != 0
			|| ib.va > ~(uint64)0 - (uint64)ib.dwords * 4)
			return B_BAD_VALUE;
		submitIbs[i].va = ib.va;
		submitIbs[i].dwords = ib.dwords;
	}

	uint64 sequence = 0;

	// The checks of what the work may reach, the submission and recording
	// lastSubmitted happen in one hold of the client's lock: see
	// wait_client_idle().
	mutex_lock(&client->lock);

	// The PTEs of a range the client unmapped or freed stay valid until
	// its earlier work has finished, and the new work could reach them
	// (an IB may use any address of the VMID, not only what the checks
	// below see): its memory would then be freed under it. So no
	// submission is made while such a range exists: wait for that earlier
	// work first (bounded; B_BUSY, retry, if it doesn't finish) and release
	// it. Waiting drops the lock, and another thread may unmap meanwhile,
	// hence the loop; the checks below come after it, in the same hold as
	// the submission.
	while (status == B_OK && client->zombieRanges > 0) {
		status = reap_zombies(client);
		if (status != B_OK || client->zombieRanges == 0)
			break;
		if (wait_for_sequence(client, newest_range_zombie(client)) != B_OK)
			status = B_BUSY;
	}

	if (status == B_OK && client->vm == NULL)
		status = B_NO_INIT;

	for (uint32 i = 0; status == B_OK && i < request.ib_count; i++) {
		if (!range_mapped(client, submitIbs[i].va,
				(uint64)submitIbs[i].dwords * 4, RADEON_GPU_VA_EXECUTE))
			status = B_BAD_ADDRESS;
	}

	// The fence IB writes the user fence through the client's VMID, so it
	// needs a writeable mapping of it, VRAM or GTT alike.
	uint64 fenceVa = 0;
	if (status == B_OK && request.fence_handle != 0) {
		int32 index = find_bo(client, request.fence_handle);
		if (index < 0 || request.fence_offset > client->bos[index].size - 8)
			status = B_BAD_VALUE;
		else {
			fenceVa = writeable_va(client, client->bos[index],
				request.fence_offset, 8);
			if (fenceVa == 0)
				status = B_BAD_VALUE;
		}
	}

	if (status == B_OK) {
		// The engine object exists while the client has a GpuVm, and the
		// client keeps its VMID until render_free(). Submit() refuses a
		// dead engine (B_DEV_NOT_READY) and a guilty VMID (B_NOT_ALLOWED).
		radeon_engine* engine;
		status = lock_engine(client, engine);
		if (status == B_OK) {
			status = engine->engine->Submit(client->vmid, submitIbs,
				request.ib_count, fenceVa, sequence);
			mutex_unlock(&engine->lock);
		}
		if (status == B_OK)
			client->lastSubmitted = sequence;
	}

	mutex_unlock(&client->lock);

	if (status != B_OK) {
		if (status != B_BAD_VALUE && status != B_BAD_ADDRESS
			&& status != B_NO_INIT && status != B_NOT_ALLOWED
			&& status != B_DEV_NOT_READY && status != B_BUSY) {
			LOG("team %" B_PRId32 ": submission of %" B_PRIu32 " IBs failed: "
				"%s\n", client->team, request.ib_count, strerror(status));
		}
		return status;
	}

	// The work runs anyway if this fails; lastSubmitted still covers it.
	if (user_memcpy((uint8*)buffer + offsetof(radeon_gpu_cs_submit, sequence),
			&sequence, sizeof(sequence)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


/*!	The deadline (absolute system_time()) of a RADEON_GPU_WAIT; one that has
	passed already means poll.
*/
static bigtime_t
wait_deadline(const radeon_gpu_wait& request)
{
	if ((request.flags & RADEON_GPU_WAIT_ABSOLUTE) != 0)
		return max_c(request.timeout, 0);

	bigtime_t now = system_time();
	if (request.timeout <= 0)
		return now;
	if (request.timeout >= B_INFINITE_TIMEOUT - now)
		return B_INFINITE_TIMEOUT;
	return now + request.timeout;
}


static status_t
gpu_wait(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_wait));
	if (status != B_OK)
		return status;

	radeon_gpu_wait request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if ((request.flags & ~(uint32)RADEON_GPU_WAIT_ABSOLUTE) != 0)
		return B_BAD_VALUE;

	bigtime_t deadline = wait_deadline(request);

	// Without the engine object nothing has been submitted yet.
	// The engine's queries here are lock-free, so a Submit() waiting for
	// ring space doesn't hold this up.
	radeon_engine* engine = existing_engine(client);
	if (engine != NULL) {
		if (request.sequence > engine->engine->LastSubmitted64())
			return B_BAD_VALUE;
	} else if (request.sequence != 0)
		return B_BAD_VALUE;

	// Neither lock is held while waiting: it may take up to the hang
	// timeout, and the engine takes its lock itself to recover from a
	// hang. The engine object stays until the driver is unloaded, and
	// devfs keeps this descriptor (so the driver) while the ioctl runs.
	if (engine != NULL && request.sequence != 0) {
		status = engine->engine->WaitSequence(request.sequence, deadline);
		if (status != B_OK && status != B_TIMED_OUT)
			return status;
	}

	// The client keeps the VMID it got with its GpuVm until render_free(),
	// which cannot run during an ioctl, so IsGuilty() is about this client.
	// Read after the wait: another thread may have submitted meanwhile.
	mutex_lock(&client->lock);
	bool hasVm = client->vm != NULL;
	uint32 vmid = client->vmid;
	uint32 resetCountAtOpen = client->resetCountAtOpen;
	mutex_unlock(&client->lock);

	request.busy = 0;
	request.signalled = 0;
	request.submitted = 0;
	request.client_state = 0;
	request._reserved = 0;

	if (engine == NULL)
		engine = existing_engine(client);
	if (engine != NULL) {
		gfx8::Engine* gfxEngine = engine->engine;
		// Keeps what is known to have finished before any engine death up
		// to date, for clients that don't reap often (see reap_zombies()).
		bool dead;
		alive_signalled(engine, dead);
		request.signalled = gfxEngine->LastSignalled64();
		request.submitted = gfxEngine->LastSubmitted64();
		if (hasVm && gfxEngine->IsGuilty(vmid))
			request.client_state |= RADEON_GPU_CLIENT_GUILTY;
		if (gfxEngine->ResetCount() != resetCountAtOpen || gfxEngine->IsDead())
			request.client_state |= RADEON_GPU_CLIENT_RESET;
	}
	request.busy = request.signalled < request.sequence ? 1 : 0;

	if (user_memcpy(buffer, &request, sizeof(request)) != B_OK)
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

	mutex_lock(&client->lock);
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
	mutex_unlock(&client->lock);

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
		mutex_lock(&client->lock);
		mutex_lock(&gpu->lock);
		int32 index = find_allocation(client, handle);
		if (index >= 0)
			free_allocation(client, index, " (bad address)");
		mutex_unlock(&gpu->lock);
		mutex_unlock(&client->lock);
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
	mutex_lock(&client->lock);
	mutex_lock(&gpu->lock);

	int32 index = find_allocation(client, request.handle);
	if (index >= 0)
		free_allocation(client, index, "");

	mutex_unlock(&gpu->lock);
	mutex_unlock(&client->lock);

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


static status_t
debug_copy_test(radeon_client* client, void* buffer, size_t length)
{
	status_t status = check_user_buffer(buffer, length,
		sizeof(radeon_gpu_debug_copy_test));
	if (status != B_OK)
		return status;

	radeon_gpu_debug_copy_test request;
	if (user_memcpy(&request, buffer, sizeof(request)) != B_OK)
		return B_BAD_ADDRESS;
	if (request.size == 0 || request.size > 1024 * 1024
		|| (request.size & (VramAllocator::kPageSize - 1)) != 0)
		return B_BAD_VALUE;

	bigtime_t latency = 0;
	uint32 vmid = 0;

	mutex_lock(&client->lock);

	if (client->vm == NULL
		|| !range_mapped(client, request.src, request.size,
			RADEON_GPU_VA_READ)
		|| !range_mapped(client, request.dst, request.size,
			RADEON_GPU_VA_WRITE)) {
		status = B_BAD_ADDRESS;
	} else {
		// The client's lock keeps the mappings while the copy runs.
		vmid = client->vmid;
		radeon_engine* engine;
		status = lock_engine(client, engine);
		if (status == B_OK) {
			status = engine->engine->CopyTest(vmid, request.src,
				request.dst, request.size, latency);
			mutex_unlock(&engine->lock);
		}
	}

	mutex_unlock(&client->lock);

	LOG("team %" B_PRId32 ": copy test VMID %" B_PRIu32 " %#" B_PRIx64
		" -> %#" B_PRIx64 ", %#" B_PRIx64 " bytes, %" B_PRId64 " us: %s\n",
		client->team, vmid, request.src, request.dst, request.size, latency,
		strerror(status));

	request.latency_us = latency;
	request.vmid = vmid;
	request.status = status;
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
	mutex_init(&client->lock, "radeon_hd gpu client");

	// Brings up the shared device state if the display node isn't open.
	status_t status = radeon_hd_acquire_device(info);
	if (status != B_OK) {
		mutex_destroy(&client->lock);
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
		mutex_destroy(&client->lock);
		free(client);
		return status;
	}

	// For RADEON_GPU_CLIENT_RESET. Without the engine object yet, 0: a new
	// engine has not been reset.
	radeon_engine* engine = existing_engine(client);
	if (engine != NULL) {
		// Lock-free.
		client->resetCountAtOpen = engine->engine->ResetCount();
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

	// No ioctl can run any more, so no new submission either; the lock is
	// only taken for form (wait_client_idle() wants it). First the client's
	// work has to finish (the engine recovers from a hang within the
	// timeout), which releases its zombies. Then the GPU address space goes
	// (its VMID pointed back at the empty directory, so the GPU no longer
	// reaches the BOs; the page table of the engine's IB pages and the
	// client's fence IB page in it come from our allocator), then the BOs
	// and their areas.
	// If the work doesn't finish, or the VMID cannot be unbound, the page
	// tables, the VMID, the BOs and the zombies are leaked rather than freed
	// while the GPU may use them, and so is the gpu (the allocator they came
	// from): this client's reference to it is kept.
	mutex_lock(&client->lock);
	bool leak = false;
	if (wait_client_idle(client) != B_OK) {
		LOG("team %" B_PRId32 ": its GPU work did not finish\n",
			client->team);
		leak = true;
	}

	uint32 zombies = client->zombieCount;
	if (!leak && reap_zombies(client) != B_OK)
		leak = true;

	radeon_engine* engine;
	uint32 vmid = client->vm != NULL ? client->vmid : 0;
	uint32 mappings = client->mappingCount;
	uint64 tableBytes = 0;
	if (client->vm != NULL && !leak) {
		if (lock_engine(client, engine) == B_OK) {
			engine->engine->UnbindVm(client->vmid);
			tableBytes = client->vmAllocator->Bytes();
			delete client->vm;
			mutex_unlock(&engine->lock);
			delete client->vmAllocator;
		} else {
			// Cannot happen (the engine object exists while a GpuVm
			// does).
			leak = true;
		}
	}
	if (leak) {
		LOG("team %" B_PRId32 ": VMID %" B_PRIu32 ", its page tables, %"
			B_PRIu32 " BOs and %" B_PRIu32 " zombies are leaked\n",
			client->team, vmid, client->boCount, client->zombieCount);
		for (uint32 i = 0; i < client->boCount; i++)
			unmap_bo_cpu(client, client->bos[i]);
		client->boCount = 0;
		client->zombieCount = 0;
		client->zombieRanges = 0;
	}
	client->vm = NULL;
	client->vmAllocator = NULL;
	client->mappingCount = 0;

	uint32 bos = client->boCount;
	uint64 boBytes = 0;
	while (client->boCount > 0) {
		uint32 index = client->boCount - 1;
		boBytes += client->bos[index].size;
		free_bo(client, index);
	}
	mutex_unlock(&client->lock);

	if (vmid != 0 || bos > 0 || zombies > 0) {
		LOG("client of team %" B_PRId32 ": %" B_PRIu32 " BOs (%" B_PRIu64
			" KB) freed, %" B_PRIu32 " VA mappings, %" B_PRIu32 " zombies and "
			"VMID %" B_PRIu32 " (%" B_PRIu64 " KB of page tables) released\n",
			client->team, bos, boBytes / 1024, mappings, zombies, vmid,
			tableBytes / 1024);
	}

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

	if (!leak) {
		mutex_lock(&gLock);
		if (atomic_add(&gpu->clients, -1) == 1)
			radeon_gpu_destroy(info);
		mutex_unlock(&gLock);
	}

	radeon_hd_release_device(info);

	mutex_destroy(&client->lock);
	free(client->allocations);
	free(client->bos);
	free(client->mappings);
	free(client->zombies);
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

	// Releases what the client freed and the GPU has finished with (a
	// lock-free sequence check when there is nothing to release yet). Only
	// if the lock is free: another thread of the client may hold it for
	// long (a CS_SUBMIT waiting for ring space), and RADEON_GPU_WAIT must
	// not wait behind it; a later ioctl reaps then.
	// Not for RADEON_GPU_WAIT or RADEON_GPU_TIMESTAMP: releasing ranges takes
	// the engine lock, which another client's CS_SUBMIT may hold while it
	// waits for ring space.
	if (op != RADEON_GPU_WAIT && op != RADEON_GPU_TIMESTAMP
		&& mutex_trylock(&client->lock) == B_OK) {
		reap_zombies(client);
		mutex_unlock(&client->lock);
	}

	switch (op) {
		case RADEON_GPU_GET_INFO:
			return get_info(client, buffer, length);
		case RADEON_GPU_BO_CREATE:
			return bo_create(client, buffer, length);
		case RADEON_GPU_BO_FREE:
			return bo_free(client, buffer, length);
		case RADEON_GPU_BO_MAP_CPU:
			return bo_map_cpu(client, buffer, length);
		case RADEON_GPU_VA_MAP:
			return va_map(client, buffer, length);
		case RADEON_GPU_VA_UNMAP:
			return va_unmap(client, buffer, length);
		case RADEON_GPU_CS_SUBMIT:
			return cs_submit(client, buffer, length);
		case RADEON_GPU_WAIT:
			return gpu_wait(client, buffer, length);
		case RADEON_GPU_QUERY_INFO:
			return query_info(client, buffer, length);
		case RADEON_GPU_TIMESTAMP:
			return gpu_timestamp(client, buffer, length);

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
		case RADEON_GPU_DEBUG_COPY_TEST:
			return debug_copy_test(client, buffer, length);
#else
		case RADEON_GPU_DEBUG_ALLOC:
		case RADEON_GPU_DEBUG_FREE:
		case RADEON_GPU_DEBUG_STATS:
		case RADEON_GPU_DEBUG_GFX_TEST:
		case RADEON_GPU_DEBUG_IRQ_TEST:
		case RADEON_GPU_DEBUG_VM_TEST:
		case RADEON_GPU_DEBUG_COPY_TEST:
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
