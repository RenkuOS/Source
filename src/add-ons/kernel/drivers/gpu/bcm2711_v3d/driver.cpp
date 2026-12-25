/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The render node of the Raspberry Pi 4's 3D core, Broadcom V3D 4.2
	(/dev/gpu/bcm2711_v3d), for Mesa's v3d and v3dv drivers; see
	<graphics/v3d/v3d_haiku.h> for the interface. Scan-out is the display
	driver's business.

	The core works in a 4 GB address space of its own, through an MMU with
	a flat page table shared by all clients. Buffer objects are areas of
	locked, write-combining RAM with a range of that address space; user
	space gets them cloned into its team.

	Isolation is that of Linux's v3d driver: jobs are not checked for the
	GPU addresses they use, so any client can read and write the buffer
	objects of every other client through the GPU. The page table maps
	buffer objects only, so the GPU cannot reach any other memory.

	The driver attaches to the ACPI device of the Raspberry Pi UEFI firmware
	that describes the GPU (BCM2850). The V3D registers, the power manager
	and bridge registers that power it and its interrupt come from that
	device's resources, or, for pftf's known-wrong description, from the
	fixed BCM2711 addresses (see find_resources()); nothing else is mapped.
	The V3D clock belongs to the VideoCore firmware and is switched through
	the mailbox.
*/


#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>

#include <ACPI.h>
#include <AutoDeleter.h>
#include <device_manager.h>
#include <kernel.h>
#include <team.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include <graphics/v3d/v3d_haiku.h>

#include "acpi.h"

#include "v3d_board.h"
#include "v3d_job_checks.h"
#include "v3d_mmu.h"
#include "v3d_private.h"


#define V3D_DRIVER_MODULE_NAME	"drivers/gpu/bcm2711_v3d/driver_v1"
#define V3D_DEVICE_MODULE_NAME	"drivers/gpu/bcm2711_v3d/device_v1"
#define V3D_DEVICE_NAME			"gpu/bcm2711_v3d"

// Where the BCM2711 has the blocks (the firmware's device tree), and what
// of them is used.
static const phys_addr_t kHubPhysical = 0xfec00000;
static const size_t kHubCoreSize = 0x8000;
	// the hub, then core 0 at +0x4000
static const size_t kCoreOffset = 0x4000;
static const phys_addr_t kPmPhysical = 0xfe100000;
static const phys_addr_t kBridgePhysical = 0xfec11000;
static const uint32 kInterrupt = 106;
	// GIC SPI 74

// See find_resources().
static const char* const kPftfOemId = "RPIFDN";
static const size_t kPftfWrongLength = 0x1000;
static const uint32 kPftfWrongInterrupt = 42;
static const uint32 kTagGetBoardRevision = 0x00010002;

// A sync object holds the sequence number + 1 of the job it stands for,
// and is signalled once that job is done; "job 0" is always done. One that
// waits for a job or to be signalled by hand holds kSyncUnsignaled.
static const uint64 kSyncUnsignaled = UINT64_MAX;
static const uint64 kSyncSignaled = 1;
static const uint32 kMaxSyncs = 65536;
	// per file

static device_manager_info* sDeviceManager;
bcm2711_mailbox_module_info* gMailbox;


static inline status_t
v3d_copy_from_user(void* to, uint64 address, size_t size)
{
	if (!IS_USER_ADDRESS(address))
		return B_BAD_ADDRESS;
	return user_memcpy(to, (void*)(addr_t)address, size);
}

#include "v3d_out_syncs.h"
	// read_out_syncs(), MAX_OUT_SYNCS


// #pragma mark - ACPI resources


struct v3d_resources {
	struct {
		phys_addr_t	base;
		size_t		length;
	}				ranges[16];
	uint32			rangeCount;
	uint32			interrupts[8];
	uint32			interruptCount;
};


static acpi_status
collect_resource(ACPI_RESOURCE* resource, void* context)
{
	v3d_resources* resources = (v3d_resources*)context;
	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32
		&& resources->rangeCount < B_COUNT_OF(resources->ranges)) {
		resources->ranges[resources->rangeCount].base
			= resource->Data.FixedMemory32.Address;
		resources->ranges[resources->rangeCount].length
			= resource->Data.FixedMemory32.AddressLength;
		resources->rangeCount++;
	} else if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
		for (uint32 i = 0; i < resource->Data.ExtendedIrq.InterruptCount
				&& resources->interruptCount
					< B_COUNT_OF(resources->interrupts); i++) {
			resources->interrupts[resources->interruptCount++]
				= resource->Data.ExtendedIrq.Interrupts[i];
		}
	}
	return AE_OK;
}


static bool
is_described(const v3d_resources& resources, phys_addr_t base, size_t size)
{
	for (uint32 i = 0; i < resources.rangeCount; i++) {
		if (base >= resources.ranges[i].base
			&& base + size <= resources.ranges[i].base
				+ resources.ranges[i].length) {
			return true;
		}
	}
	return false;
}


static void
log_described(const v3d_resources& resources)
{
	for (uint32 i = 0; i < resources.rangeCount; i++) {
		V3D_TRACE("  ACPI GPU0: %#" B_PRIxPHYSADDR " + %#" B_PRIxSIZE "\n",
			resources.ranges[i].base, resources.ranges[i].length);
	}
	for (uint32 i = 0; i < resources.interruptCount; i++) {
		V3D_TRACE("  ACPI GPU0: interrupt %" B_PRIu32 "\n",
			resources.interrupts[i]);
	}
}


static bool
has_interrupt(const v3d_resources& resources, uint32 interrupt)
{
	for (uint32 i = 0; i < resources.interruptCount; i++) {
		if (resources.interrupts[i] == interrupt)
			return true;
	}
	return false;
}


/*!	Whether the DSDT was made by the Raspberry Pi UEFI firmware (pftf). */
static bool
is_pftf()
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return false;

	ACPI_TABLE_HEADER* header;
	bool pftf = acpi->get_table(ACPI_SIG_DSDT, 0, (void**)&header) == B_OK
		&& strncmp(header->OemId, kPftfOemId, 6) == 0;
	put_module(B_ACPI_MODULE_NAME);
	return pftf;
}


/*!	Decides where the registers and the interrupt come from, before anything
	is mapped.

	The ACPI tables come first: if the GPU device (BCM2850, GPU0) describes
	the V3D registers, the power manager's graphics register, the V3D bridge
	registers and the V3D interrupt, they are used.

	pftf (the Raspberry Pi 4 UEFI firmware, up to v1.53 at least) does not:
	its GPU0 still has the VideoCore IV values of the Pi 3, 0xfec00000 +
	0x1000 and interrupt 42, and describes no power manager or bridge
	registers. The BCM2711 has the V3D hub at 0xfec00000 + 0x4000, core 0 at
	0xfec04000 + 0x4000, the interrupt GIC SPI 74 = GSIV 106, the reset bit
	in the power manager's register 0xfe10010c and the bridges at
	0xfec11008 (the firmware's device tree). Exactly when the tables are
	pftf's (DSDT OEM ID RPIFDN), the board revision says BCM2711, and GPU0
	describes those known-wrong values, the fixed BCM2711 ranges are used
	instead; a pftf that describes V3D correctly takes precedence by itself.
	A pftf that corrects only some of it (the length, say, but not the
	power manager) leaves the driver inert: deliberately, as such tables
	are untested.
	The bug is reported to pftf with the driver's pull request.
*/
static status_t
find_resources(device_node* node)
{
	device_node* acpiNode = sDeviceManager->get_parent_node(node);
	acpi_device_module_info* acpi;
	acpi_device device;
	status_t status = sDeviceManager->get_driver(acpiNode,
		(driver_module_info**)&acpi, (void**)&device);
	sDeviceManager->put_node(acpiNode);
	if (status != B_OK)
		return status;

	v3d_resources resources = {};
	if (acpi->walk_resources(device, (ACPI_STRING)"_CRS", collect_resource,
			&resources) != B_OK) {
		return B_DEVICE_NOT_FOUND;
	}

	bool registers = is_described(resources, kHubPhysical, kHubCoreSize);
	bool pm = is_described(resources, kPmPhysical + kPmGraphics, 4);
	bool bridges = is_described(resources, kBridgePhysical + kBridgeV3dSlave,
		8);
	bool interrupt = has_interrupt(resources, kInterrupt);
	if (registers && pm && bridges && interrupt) {
		V3D_TRACE("registers and interrupt from the ACPI tables\n");
		return B_OK;
	}

	uint32 revision = 0;
	bool bcm2711 = gMailbox->property(kTagGetBoardRevision, &revision, 1)
			== B_OK
		&& v3d_board_is_bcm2711(revision);
	bool pftf = is_pftf();
	bool wrongLength = false;
	for (uint32 i = 0; i < resources.rangeCount; i++) {
		wrongLength |= resources.ranges[i].base == kHubPhysical
			&& resources.ranges[i].length == kPftfWrongLength;
	}
	bool pi3Values = wrongLength
		&& has_interrupt(resources, kPftfWrongInterrupt);

	if (pftf && bcm2711 && pi3Values) {
		V3D_TRACE("pftf's ACPI GPU0 has the Pi 3's V3D values (0xfec00000 + "
			"0x1000, interrupt 42) on a BCM2711 board (revision %#" B_PRIx32
			"): using the fixed BCM2711 ranges 0xfec00000 + 0x8000, "
			"0xfe10010c, 0xfec11008 + 0x8 and interrupt 106\n", revision);
		log_described(resources);
		return B_OK;
	}

	V3D_TRACE("V3D is not described, staying away (ACPI:%s%s%s%s; pftf %d, "
		"board revision %#" B_PRIx32 ")\n",
		registers ? "" : " no registers 0xfec00000 + 0x8000,",
		pm ? "" : " no power manager 0xfe10010c,",
		bridges ? "" : " no bridges 0xfec11008 + 0x8,",
		interrupt ? "" : " no interrupt 106", pftf, revision);
	log_described(resources);
	return B_DEVICE_NOT_FOUND;
}


// #pragma mark - device set-up


static status_t
map_registers(const char* name, phys_addr_t base, size_t size, area_id& area,
	volatile uint8*& address)
{
	phys_addr_t offset = base & (B_PAGE_SIZE - 1);
	void* mapped;
	area = map_physical_memory(name, base - offset,
		ROUNDUP(size + offset, B_PAGE_SIZE), B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &mapped);
	if (area < 0)
		return area;
	address = (volatile uint8*)mapped + offset;
	return B_OK;
}


static status_t
create_contiguous(const char* name, size_t size, area_id& area,
	void*& address, phys_addr_t& physical, phys_addr_t alignment = 0)
{
	virtual_address_restrictions virtualRestrictions = {};
	physical_address_restrictions physicalRestrictions = {};
	physicalRestrictions.alignment = alignment;
	area = create_area_etc(B_SYSTEM_TEAM, name, size, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0, &virtualRestrictions,
		&physicalRestrictions, &address);
	if (area < 0)
		return area;

	physical_entry entry;
	status_t status = get_memory_map(address, size, &entry, 1);
	if (status != B_OK)
		return status;
	physical = entry.address;
	return v3d_make_uncached(area, address, size);
}


static status_t
initialize_device(v3d_info* info)
{
	status_t status = map_registers("v3d registers", kHubPhysical,
		kHubCoreSize, info->hubArea, info->hub);
	// Of the power manager (shared with the firmware and the watchdog) only
	// the graphics register, of the bridges only V3D's two; the areas are the
	// pages that hold them, and the block offsets of v3d_registers.h are
	// applied to the start of these pages.
	if (status == B_OK) {
		status = map_registers("v3d power manager",
			kPmPhysical + kPmGraphics, 4, info->pmArea, info->pm);
	}
	if (status == B_OK) {
		status = map_registers("v3d bridges",
			kBridgePhysical + kBridgeV3dSlave, 8, info->bridgeArea,
			info->bridge);
	}
	if (status != B_OK)
		return status;
	info->pm -= kPmGraphics;
	info->bridge -= kBridgeV3dSlave;
	info->core = info->hub + kCoreOffset;

	status = v3d_power_up(info);
	if (status != B_OK) {
		V3D_TRACE("power up failed: %s\n", strerror(status));
		return status;
	}
	status = v3d_identify(info);
	if (status != B_OK)
		return status;

	// how much memory buffer objects may lock (see v3d_haiku.h)
	system_info system;
	get_system_info(&system);
	info->maxLockedBytes = (uint64)system.max_pages * B_PAGE_SIZE / 2;
	info->maxTeamBytes = info->maxLockedBytes / 2;

	// the page table: one entry per page of the 4 GB, and the area that
	// faulting accesses go to (v3d_mmu.h)
	void* address;
	status = create_contiguous("v3d page table",
		kV3dPageCount * sizeof(uint32), info->pageTableArea, address,
		info->pageTableAddress);
	if (status != B_OK)
		return status;
	info->pageTable = (uint32*)address;
	status = create_contiguous("v3d scratch area", kV3dScratchSize,
		info->scratchArea, address, info->scratchAddress, kV3dScratchSize);
	if (status != B_OK)
		return status;
	if ((info->pageTableAddress + kV3dPageCount * sizeof(uint32) - 1)
			>> info->physicalWidth != 0
		|| (info->scratchAddress + kV3dScratchSize - 1)
			>> info->physicalWidth != 0) {
		V3D_TRACE("the page table is out of the MMU's reach\n");
		return B_NO_MEMORY;
	}

	info->jobSemaphore = create_sem(0, "v3d jobs");
	if (info->jobSemaphore < 0)
		return info->jobSemaphore;

	v3d_mask_interrupts(info);
	status = install_io_interrupt_handler(info->interrupt, v3d_interrupt,
		info, 0);
	if (status != B_OK)
		return status;
	info->interruptInstalled = true;

	// V3D's MMU is on before V3D can reach memory (spec 2.2, 3.2)
	v3d_mmu_enable(info);
	v3d_setup_interrupts(info);
	status = v3d_open_memory(info);
	if (status != B_OK)
		return status;
	v3d_mmu_flush(info);

	info->executor = spawn_kernel_thread(v3d_executor_thread, "v3d executor",
		B_DISPLAY_PRIORITY, info);
	if (info->executor < 0)
		return info->executor;
	resume_thread(info->executor);

	V3D_TRACE("page table at %#" B_PRIxPHYSADDR ", interrupt %" B_PRIu32 "\n",
		info->pageTableAddress, info->interrupt);
	V3D_TRACE("faulting accesses go to %#" B_PRIxPHYSADDR " - %#"
		B_PRIxPHYSADDR "\n", info->scratchAddress,
		info->scratchAddress + kV3dScratchSize - 1);
	return B_OK;
}


static void
uninitialize_device(v3d_info* info)
{
	// Only called with no file open, so no job is queued any more.
	info->stopping = true;
	if (info->jobSemaphore >= 0)
		delete_sem(info->jobSemaphore);
	if (info->executor >= 0) {
		status_t result;
		wait_for_thread(info->executor, &result);
	}

	if (info->powered)
		v3d_mask_interrupts(info);
	if (info->interruptInstalled)
		remove_io_interrupt_handler(info->interrupt, v3d_interrupt, info);
	if (info->powered)
		v3d_power_down(info);
	v3d_free_quarantine(info);
	if (info->binnerPool != NULL)
		v3d_put_buffer(info, info->binnerPool);

	// a wedged core may still read the page table and write the scratch
	// page: they are kept
	if (info->wedged) {
		V3D_TRACE("keeping the page table and the scratch page\n");
		info->pageTableArea = info->scratchArea = -1;
	}
	const area_id areas[] = { info->pageTableArea, info->scratchArea,
		info->hubArea, info->pmArea, info->bridgeArea };
	for (area_id area : areas) {
		if (area >= 0)
			delete_area(area);
	}
	while (info->teams != NULL) {
		v3d_team_usage* usage = info->teams;
		info->teams = usage->next;
		free(usage);
	}
	mutex_destroy(&info->lock);
}


// #pragma mark - device hooks


static status_t
v3d_init_device(void* cookie, void** _cookie)
{
	*_cookie = cookie;
	return B_OK;
}


static status_t
v3d_open(void* _info, const char* path, int openMode, void** _cookie)
{
	v3d_file* file = (v3d_file*)calloc(1, sizeof(v3d_file));
	if (file == NULL)
		return B_NO_MEMORY;

	file->device = (v3d_info*)_info;
	file->team = team_get_current_team_id();
	*_cookie = file;
	return B_OK;
}


static status_t
v3d_close(void* cookie)
{
	return B_OK;
}


static status_t
v3d_free(void* cookie)
{
	v3d_file* file = (v3d_file*)cookie;
	v3d_info* info = file->device;

	// Jobs still queued or running hold references of their own to their
	// buffers; they only forget the file (for its counters), so closing
	// never waits for them.
	MutexLocker locker(info->lock);
	for (v3d_job* job = info->firstJob; job != NULL; job = job->next) {
		if (job->file == file)
			job->file = NULL;
	}
	if (info->runningJob != NULL && info->runningJob->file == file)
		info->runningJob->file = NULL;
	for (uint32 i = 0; i < file->bufferCount; i++) {
		if (file->buffers[i] != NULL)
			v3d_put_buffer(info, file->buffers[i]);
	}
	locker.Unlock();

	free(file->buffers);
	free(file->syncs);
	free(file);
	return B_OK;
}


template<typename Type>
static status_t
copy_in(Type& request, void* buffer, size_t length)
{
	if (length != sizeof(Type))
		return B_BAD_VALUE;
	if (buffer == NULL || !IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;
	return user_memcpy(&request, buffer, sizeof(Type));
}


static status_t
get_param(v3d_file* file, drm_v3d_get_param& request)
{
	v3d_info* info = file->device;
	if (request.pad != 0)
		return B_BAD_VALUE;

	uint32 offset = 0;
	volatile uint8* base = info->hub;
	switch (request.param) {
		case DRM_V3D_PARAM_V3D_UIFCFG:
			offset = kHubUifConfig;
			break;
		case DRM_V3D_PARAM_V3D_HUB_IDENT1:
			offset = kHubIdent1;
			break;
		case DRM_V3D_PARAM_V3D_HUB_IDENT2:
			offset = kHubIdent2;
			break;
		case DRM_V3D_PARAM_V3D_HUB_IDENT3:
			offset = kHubIdent3;
			break;
		case DRM_V3D_PARAM_V3D_CORE0_IDENT0:
			base = info->core;
			offset = kCoreIdent0;
			break;
		case DRM_V3D_PARAM_V3D_CORE0_IDENT1:
			base = info->core;
			offset = kCoreIdent1;
			break;
		case DRM_V3D_PARAM_V3D_CORE0_IDENT2:
			base = info->core;
			offset = kCoreIdent2;
			break;
		case DRM_V3D_PARAM_SUPPORTS_TFU:
		case DRM_V3D_PARAM_SUPPORTS_CSD:
		case DRM_V3D_PARAM_SUPPORTS_CACHE_FLUSH:
		case DRM_V3D_PARAM_SUPPORTS_MULTISYNC_EXT:
			request.value = 1;
			return B_OK;
		case V3D_HAIKU_PARAM_CACHEABLE_BO:
			request.value = 2;
			return B_OK;
		case V3D_HAIKU_PARAM_IMPORT_BO:
		case DRM_V3D_PARAM_SUPPORTS_PERFMON:
		case DRM_V3D_PARAM_SUPPORTS_CPU_QUEUE:
		case DRM_V3D_PARAM_MAX_PERF_COUNTERS:
		case DRM_V3D_PARAM_SUPPORTS_SUPER_PAGES:
			request.value = 0;
			return B_OK;
		case DRM_V3D_PARAM_GLOBAL_RESET_COUNTER:
			request.value = info->resets;
			return B_OK;
		case DRM_V3D_PARAM_CONTEXT_RESET_COUNTER:
		{
			// the resets this file's jobs caused
			MutexLocker locker(info->lock);
			request.value = file->resets;
			return B_OK;
		}
		default:
			return B_BAD_VALUE;
	}

	// a reset may have the core powered down
	MutexLocker locker(info->lock);
	if (!info->powered)
		return B_DEVICE_NOT_FOUND;
	request.value = v3d_read(base, offset);
	return B_OK;
}


static status_t
sync_index(v3d_file* file, uint32 handle, uint32& _index)
{
	if (handle == 0 || handle > file->syncCount
		|| file->syncs[handle - 1] == 0) {
		return B_BAD_VALUE;
	}
	_index = handle - 1;
	return B_OK;
}


// #pragma mark - requests: buffers


static status_t
create_bo(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	drm_v3d_create_bo request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if ((request.flags & ~V3D_HAIKU_BO_CACHEABLE) != 0)
		return B_BAD_VALUE;

	// charged to the team: the limit covers all its files, and buffers
	// that only its queued jobs still hold
	MutexLocker locker(info->lock);
	v3d_bo* bo;
	status = v3d_create_buffer(info, request.size, file->team, bo,
		(request.flags & V3D_HAIKU_BO_CACHEABLE) != 0);
	if (status != B_OK)
		return status;
	status = v3d_add_handle(file, bo, request.handle);
	if (status != B_OK) {
		v3d_put_buffer(info, bo);
		return status;
	}

	request.offset = bo->page << kV3dPageShift;
	status = user_memcpy(buffer, &request, sizeof(request));
	if (status != B_OK) {
		file->buffers[request.handle - 1] = NULL;
		v3d_put_buffer(info, bo);
	}
	return status;
}


static status_t
mmap_bo(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	drm_v3d_mmap_bo request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if (request.flags != 0)
		return B_BAD_VALUE;

	MutexLocker locker(info->lock);
	if (!info->powered)
		return B_DEVICE_NOT_FOUND;
	v3d_bo* bo = v3d_lookup_buffer(file, request.handle);
	if (bo == NULL)
		return B_BAD_VALUE;
	area_id source = bo->area;
	bool cacheable = bo->cacheable;
	locker.Unlock();

	void* address = NULL;
	area_id area = vm_clone_area(file->team, "v3d buffer mapping", &address,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, REGION_NO_PRIVATE_MAP,
		source, true);
	if (area < 0)
		return area;

	// A clone of an area of RAM gets the default (cached) memory type, not
	// the source's (vm_clone_area() copies it for device memory only): the
	// CPU's cache would hide what the GPU reads and writes. (Until the type
	// is changed, other threads of the team could already store through the
	// clone, cached; that affects only the caller's own buffer.)
	status = cacheable ? B_OK
		: vm_set_area_memory_type(area, 0, B_WRITE_COMBINING_MEMORY);
	if (status == B_OK) {
		request.offset = (addr_t)address;
		status = user_memcpy(buffer, &request, sizeof(request));
	}
	if (status != B_OK)
		vm_delete_area(file->team, area, true);
	return status;
}


static status_t
get_bo_offset(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	drm_v3d_get_bo_offset request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;

	MutexLocker locker(info->lock);
	v3d_bo* bo = v3d_lookup_buffer(file, request.handle);
	if (bo == NULL)
		return B_BAD_VALUE;
	request.offset = bo->page << kV3dPageShift;
	locker.Unlock();
	return user_memcpy(buffer, &request, sizeof(request));
}


static status_t
wait_bo(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	drm_v3d_wait_bo request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if (request.pad != 0)
		return B_BAD_VALUE;

	MutexLocker locker(info->lock);
	v3d_bo* bo = v3d_lookup_buffer(file, request.handle);
	if (bo == NULL)
		return B_BAD_VALUE;
	uint64 seqno = bo->lastJob;
	locker.Unlock();

	status = v3d_wait_for_job(info, seqno, request.timeout_ns);
	return status == B_WOULD_BLOCK ? B_TIMED_OUT : status;
}


static status_t
close_bo(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	v3d_haiku_handle request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if (request.pad != 0)
		return B_BAD_VALUE;

	MutexLocker locker(info->lock);
	v3d_bo* bo = v3d_lookup_buffer(file, request.handle);
	if (bo == NULL)
		return B_BAD_VALUE;
	file->buffers[request.handle - 1] = NULL;
	v3d_put_buffer(info, bo);
	return B_OK;
}


/*!	Waits until no job uses \a bo any more. Device locked; the lock is
	dropped while waiting, and the caller holds a reference to \a bo.
*/
static status_t
wait_for_gpu(v3d_info* info, v3d_bo* bo, MutexLocker& locker)
{
	while (bo->lastJob > info->completed) {
		uint64 seqno = bo->lastJob;
		locker.Unlock();
		status_t status = v3d_wait_for_job(info, seqno, -1);
		locker.Lock();
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


static status_t
cpu_prepare(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	v3d_haiku_handle request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if ((request.pad & ~V3D_HAIKU_CPU_READ_ONLY) != 0)
		return B_BAD_VALUE;

	MutexLocker locker(info->lock);
	v3d_bo* bo = v3d_lookup_buffer(file, request.handle);
	if (bo == NULL || !bo->cacheable)
		return B_BAD_VALUE;

	// the handle may be closed while the lock is dropped
	bo->references++;
	status = wait_for_gpu(info, bo, locker);
	if (status == B_OK && !bo->cpuOwned) {
		// Never invalidate twice in one CPU interval: the first caller may
		// have written data the next job needs already, and so may the
		// ranges CPU_PREPARE_RANGES gave out for writing.
		v3d_sync_cache_range(bo, 0, bo->size, !bo->cpuDirty);
		bo->cpuOwned = true;
	}
	if (status == B_OK && (request.pad & V3D_HAIKU_CPU_READ_ONLY) == 0)
		v3d_mark_dirty(bo, 0, bo->size);
	v3d_put_buffer(info, bo);
	return status;
}


static status_t
cpu_prepare_ranges(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	v3d_haiku_cpu_ranges request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if ((request.flags & ~V3D_HAIKU_CPU_READ_ONLY) != 0 || request.pad != 0
		|| request.count == 0 || request.count > V3D_HAIKU_MAX_RANGES) {
		return B_BAD_VALUE;
	}

	v3d_haiku_range* ranges = (v3d_haiku_range*)malloc(
		request.count * sizeof(v3d_haiku_range));
	if (ranges == NULL)
		return B_NO_MEMORY;
	MemoryDeleter rangesDeleter(ranges);
	if (v3d_copy_from_user(ranges, request.ranges,
			request.count * sizeof(v3d_haiku_range)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	MutexLocker locker(info->lock);
	v3d_bo* bo = v3d_lookup_buffer(file, request.handle);
	if (bo == NULL)
		return B_BAD_VALUE;

	// the bytes the ranges cover, checked against the buffer
	uint64 first = UINT64_MAX, end = 0;
	for (uint32 i = 0; i < request.count; i++) {
		const v3d_haiku_range& range = ranges[i];
		uint64 rows = std::max(range.rows, (uint32)1);
		uint64 last = range.offset + (rows - 1) * range.stride + range.bytes;
		if (range.bytes == 0 || range.pad != 0 || range.offset >= bo->size
			|| (rows > 1 && range.stride < range.bytes) || last > bo->size) {
			return B_BAD_VALUE;
		}
		first = std::min(first, range.offset);
		end = std::max(end, last);
	}

	bo->references++;
	status = wait_for_gpu(info, bo, locker);

	// Lines are cleaned and invalidated: a second prepare in the same
	// interval then loses nothing the CPU wrote after the first.
	bool maintain = bo->cacheable && !bo->cpuOwned;
	if (status == B_OK && bo->cacheable
		&& (request.flags & V3D_HAIKU_CPU_READ_ONLY) == 0) {
		v3d_mark_dirty(bo, first, end);
	}
	if (status == B_OK && maintain) {
		// unlocked: the reference keeps the buffer
		locker.Unlock();
		addr_t base = (addr_t)bo->address;
		for (uint32 i = 0; i < request.count; i++) {
			const v3d_haiku_range& range = ranges[i];
			uint32 rows = std::max(range.rows, (uint32)1);
			addr_t start = base + range.offset;
			if (rows == 1 || range.stride == range.bytes) {
				v3d_sync_cache_lines(start,
					start + (size_t)rows * range.bytes, false);
				continue;
			}
			for (uint32 row = 0; row < rows; row++) {
				addr_t from = start + (size_t)row * range.stride;
				v3d_sync_cache_lines(from, from + range.bytes, false);
			}
		}
		memory_full_barrier();
		locker.Lock();
	}
	v3d_put_buffer(info, bo);
	return status;
}


// #pragma mark - requests: jobs


/*!	Copies the \a count buffer handles of a job from \a address. */
static status_t
copy_handles(uint64 address, uint32 count, uint32*& _handles)
{
	_handles = NULL;
	if (count == 0)
		return B_OK;
	_handles = (uint32*)malloc(count * sizeof(uint32));
	if (_handles == NULL)
		return B_NO_MEMORY;
	return v3d_copy_from_user(_handles, address, count * sizeof(uint32));
}


static status_t
submit_cl(v3d_file* file, void* buffer, size_t length)
{
	v3d_job* job = (v3d_job*)calloc(1, sizeof(v3d_job));
	if (job == NULL)
		return B_NO_MEMORY;
	MemoryDeleter jobDeleter(job);
	job->type = kJobControlList;

	status_t status = copy_in(job->cl, buffer, length);
	if (status == B_OK)
		status = v3d_check_cl(job->cl);

	uint32 outSyncs[MAX_OUT_SYNCS];
	uint32 outSyncCount = 0;
	if (status == B_OK) {
		status = read_out_syncs(job->cl.flags, job->cl.extensions,
			job->cl.out_sync, outSyncs, outSyncCount);
	}

	uint32* handles = NULL;
	if (status == B_OK) {
		status = copy_handles(job->cl.bo_handles, job->cl.bo_handle_count,
			handles);
	}
	MemoryDeleter handlesDeleter(handles);
	if (status != B_OK)
		return status;

	return v3d_submit_job(file, (v3d_job*)jobDeleter.Detach(), handles,
		job->cl.bo_handle_count, outSyncs, outSyncCount);
}


static status_t
submit_tfu(v3d_file* file, void* buffer, size_t length)
{
	v3d_job* job = (v3d_job*)calloc(1, sizeof(v3d_job));
	if (job == NULL)
		return B_NO_MEMORY;
	MemoryDeleter jobDeleter(job);
	job->type = kJobTfu;

	status_t status = copy_in(job->tfu, buffer, length);
	if (status == B_OK)
		status = v3d_check_tfu(job->tfu);

	uint32 outSyncs[MAX_OUT_SYNCS];
	uint32 outSyncCount = 0;
	if (status == B_OK) {
		status = read_out_syncs(job->tfu.flags, job->tfu.extensions,
			job->tfu.out_sync, outSyncs, outSyncCount);
	}
	if (status != B_OK)
		return status;

	uint32 handles[4];
	memcpy(handles, job->tfu.bo_handles, sizeof(handles));
	return v3d_submit_job(file, (v3d_job*)jobDeleter.Detach(), handles, 4,
		outSyncs, outSyncCount);
}


static status_t
submit_csd(v3d_file* file, void* buffer, size_t length)
{
	v3d_job* job = (v3d_job*)calloc(1, sizeof(v3d_job));
	if (job == NULL)
		return B_NO_MEMORY;
	MemoryDeleter jobDeleter(job);
	job->type = kJobCompute;

	status_t status = copy_in(job->csd, buffer, length);
	if (status == B_OK)
		status = v3d_check_csd(job->csd);

	uint32 outSyncs[MAX_OUT_SYNCS];
	uint32 outSyncCount = 0;
	if (status == B_OK) {
		status = read_out_syncs(job->csd.flags, job->csd.extensions,
			job->csd.out_sync, outSyncs, outSyncCount);
	}

	uint32* handles = NULL;
	if (status == B_OK) {
		status = copy_handles(job->csd.bo_handles, job->csd.bo_handle_count,
			handles);
	}
	MemoryDeleter handlesDeleter(handles);
	if (status != B_OK)
		return status;

	return v3d_submit_job(file, (v3d_job*)jobDeleter.Detach(), handles,
		job->csd.bo_handle_count, outSyncs, outSyncCount);
}


// #pragma mark - requests: sync objects


static status_t
sync_create(v3d_file* file, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	v3d_haiku_handle request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if (request.handle != 0
		|| (request.pad & ~(uint32)V3D_HAIKU_SYNC_UNSIGNALED) != 0) {
		return B_BAD_VALUE;
	}

	MutexLocker locker(info->lock);
	uint32 index = 0;
	while (index < file->syncCount && file->syncs[index] != 0)
		index++;
	if (index == file->syncCount) {
		if (file->syncCount >= kMaxSyncs)
			return B_NO_MEMORY;
		uint32 count = std::min(std::max(file->syncCount * 2, (uint32)16),
			kMaxSyncs);
		uint64* table = (uint64*)realloc(file->syncs, count * sizeof(uint64));
		if (table == NULL)
			return B_NO_MEMORY;
		memset(table + file->syncCount, 0,
			(count - file->syncCount) * sizeof(uint64));
		file->syncs = table;
		file->syncCount = count;
	}

	// in use; signalled unless asked otherwise
	file->syncs[index] = (request.pad & V3D_HAIKU_SYNC_UNSIGNALED) != 0
		? kSyncUnsignaled : kSyncSignaled;
	locker.Unlock();

	v3d_haiku_handle reply = { index + 1, 0 };
	status = user_memcpy(buffer, &reply, sizeof(reply));
	if (status != B_OK) {
		locker.Lock();
		file->syncs[index] = 0;
	}
	return status;
}


/*!	SYNC_WAIT, SYNC_GET, SEQNO_WAIT. */
static status_t
sync_wait(v3d_file* file, uint32 op, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	v3d_haiku_sync request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	// Only SYNC_WAIT has a flag (wait for the sync object to get a job);
	// seqno is an input to SEQNO_WAIT only, and SYNC_GET has no timeout.
	uint32 flags = op == V3D_HAIKU_SYNC_WAIT
		? (uint32)V3D_HAIKU_SYNC_WAIT_FOR_SUBMIT : 0;
	if ((request.pad & ~flags) != 0
		|| (op != V3D_HAIKU_SEQNO_WAIT && request.seqno != 0)
		|| (op == V3D_HAIKU_SYNC_GET && request.timeout_ns != 0)
		|| (op == V3D_HAIKU_SEQNO_WAIT && request.handle != 0
			&& request.handle != V3D_HAIKU_TOKEN)) {
		return B_BAD_VALUE;
	}

	if (op == V3D_HAIKU_SEQNO_WAIT && request.handle == 0) {
		// one of the caller's own jobs
		MutexLocker locker(info->lock);
		if (request.seqno > file->lastJob)
			return B_BAD_VALUE;
	} else if (op == V3D_HAIKU_SEQNO_WAIT) {
		// a fence token: the low 31 bits of the sequence number of a job
		// that has been submitted
		MutexLocker locker(info->lock);
		uint64 seqno = (info->submitted & ~(uint64)0x7fffffff)
			| (request.seqno & 0x7fffffff);
		if (seqno > info->submitted)
			seqno -= (uint64)1 << 31;
		request.seqno = seqno;
	} else if (op != V3D_HAIKU_SEQNO_WAIT) {
		// A sync object without a job yet: wait for it to get one (or to
		// be signalled) if asked to, in small steps.
		bigtime_t end = request.timeout_ns < 0 ? B_INFINITE_TIMEOUT
			: system_time() + request.timeout_ns / 1000;
		while (true) {
			MutexLocker locker(info->lock);
			uint32 index;
			if (sync_index(file, request.handle, index) != B_OK)
				return B_BAD_VALUE;
			uint64 state = file->syncs[index];
			if (state != kSyncUnsignaled) {
				request.seqno = state - 1;
				break;
			}
			locker.Unlock();

			if (op == V3D_HAIKU_SYNC_GET
				|| (request.pad & V3D_HAIKU_SYNC_WAIT_FOR_SUBMIT) == 0) {
				return B_BAD_VALUE;
			}
			if (system_time() >= end)
				return B_TIMED_OUT;
			status = snooze_etc(500, B_SYSTEM_TIMEBASE, B_CAN_INTERRUPT);
			if (status == B_INTERRUPTED)
				return status;
		}
		if (request.timeout_ns >= 0) {
			bigtime_t now = system_time();
			request.timeout_ns = now >= end ? 0 : (end - now) * 1000;
		}
	}

	if (op == V3D_HAIKU_SYNC_GET)
		return user_memcpy(buffer, &request, sizeof(request));

	status = v3d_wait_for_job(info, request.seqno, request.timeout_ns);
	return status == B_WOULD_BLOCK ? B_TIMED_OUT : status;
}


/*!	SYNC_DESTROY (a v3d_haiku_handle), SYNC_RESET, SYNC_SIGNAL and
	SYNC_TRANSFER (a v3d_haiku_sync).
*/
static status_t
sync_set(v3d_file* file, uint32 op, void* buffer, size_t length)
{
	v3d_info* info = file->device;
	v3d_haiku_sync request = {};
	status_t status;
	if (op == V3D_HAIKU_SYNC_DESTROY) {
		v3d_haiku_handle handle;
		status = copy_in(handle, buffer, length);
		request.handle = handle.handle;
		request.pad = handle.pad;
	} else
		status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	// only TRANSFER uses seqno (the source sync object), none the timeout
	if (request.pad != 0 || request.timeout_ns != 0
		|| (op != V3D_HAIKU_SYNC_TRANSFER && request.seqno != 0)) {
		return B_BAD_VALUE;
	}

	MutexLocker locker(info->lock);
	uint32 index;
	if (sync_index(file, request.handle, index) != B_OK)
		return B_BAD_VALUE;

	switch (op) {
		case V3D_HAIKU_SYNC_DESTROY:
			file->syncs[index] = 0;
			break;
		case V3D_HAIKU_SYNC_RESET:
			file->syncs[index] = kSyncUnsignaled;
			break;
		case V3D_HAIKU_SYNC_SIGNAL:
			file->syncs[index] = kSyncSignaled;
			break;
		default:
		{
			// "seqno" names the sync object whose state is taken over
			uint32 source;
			if (request.seqno > UINT32_MAX
				|| sync_index(file, (uint32)request.seqno, source) != B_OK) {
				return B_BAD_VALUE;
			}
			file->syncs[index] = file->syncs[source];
			break;
		}
	}
	return B_OK;
}


// #pragma mark - requests


static status_t
v3d_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	v3d_file* file = (v3d_file*)cookie;

	// one client per open file, used by the team that opened it
	if (team_get_current_team_id() != file->team)
		return B_NOT_ALLOWED;

	switch (op) {
		case V3D_HAIKU_GET_PARAM:
		{
			drm_v3d_get_param request;
			status_t status = copy_in(request, buffer, length);
			if (status == B_OK)
				status = get_param(file, request);
			if (status != B_OK)
				return status;
			return user_memcpy(buffer, &request, sizeof(request));
		}

		case V3D_HAIKU_CREATE_BO:
			return create_bo(file, buffer, length);
		case V3D_HAIKU_IMPORT_BO:
			return B_NOT_SUPPORTED;
		case V3D_HAIKU_MMAP_BO:
			return mmap_bo(file, buffer, length);
		case V3D_HAIKU_GET_BO_OFFSET:
			return get_bo_offset(file, buffer, length);
		case V3D_HAIKU_WAIT_BO:
			return wait_bo(file, buffer, length);
		case V3D_HAIKU_CLOSE_BO:
			return close_bo(file, buffer, length);
		case V3D_HAIKU_CPU_PREPARE:
			return cpu_prepare(file, buffer, length);
		case V3D_HAIKU_CPU_PREPARE_RANGES:
			return cpu_prepare_ranges(file, buffer, length);

		case V3D_HAIKU_SUBMIT_CL:
			return submit_cl(file, buffer, length);
		case V3D_HAIKU_SUBMIT_TFU:
			return submit_tfu(file, buffer, length);
		case V3D_HAIKU_SUBMIT_CSD:
			return submit_csd(file, buffer, length);

		case V3D_HAIKU_SYNC_CREATE:
			return sync_create(file, buffer, length);
		case V3D_HAIKU_SYNC_WAIT:
		case V3D_HAIKU_SYNC_GET:
		case V3D_HAIKU_SEQNO_WAIT:
			return sync_wait(file, op, buffer, length);
		case V3D_HAIKU_SYNC_DESTROY:
		case V3D_HAIKU_SYNC_RESET:
		case V3D_HAIKU_SYNC_SIGNAL:
		case V3D_HAIKU_SYNC_TRANSFER:
			return sync_set(file, op, buffer, length);
	}

	return B_DEV_INVALID_IOCTL;
}


// #pragma mark - driver


static float
v3d_supports_device(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "acpi") != 0) {
		return 0.0f;
	}

	const char* hid;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
			false) != B_OK || strcmp(hid, "BCM2850") != 0) {
		return 0.0f;
	}

	return 0.8f;
}


static status_t
v3d_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "Broadcom V3D" }},
		{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_KEEP_DRIVER_LOADED }},
		{}
	};

	return sDeviceManager->register_node(parent, V3D_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
v3d_init_driver(device_node* node, void** _cookie)
{
	// nothing is mapped before this
	status_t status = find_resources(node);
	if (status != B_OK)
		return status;

	v3d_info* info = new(std::nothrow) v3d_info;
	if (info == NULL)
		return B_NO_MEMORY;
	memset((void*)info, 0, sizeof(*info));
	new(&info->completedCondition) ConditionVariable;
	new(&info->eventCondition) ConditionVariable;
	info->node = node;
	info->interrupt = kInterrupt;
	info->hubArea = info->pmArea = info->bridgeArea = -1;
	info->pageTableArea = info->scratchArea = -1;
	info->jobSemaphore = -1;
	info->executor = -1;
	B_INITIALIZE_SPINLOCK(&info->powerLock);
	mutex_init(&info->lock, "v3d");
	info->completedCondition.Init(info, "v3d job done");
	info->eventCondition.Init(info, "v3d event");

	status = initialize_device(info);
	if (status != B_OK) {
		uninitialize_device(info);
		delete info;
		return status;
	}

	*_cookie = info;
	return B_OK;
}


static void
v3d_uninit_driver(void* cookie)
{
	v3d_info* info = (v3d_info*)cookie;
	uninitialize_device(info);
	delete info;
}


static status_t
v3d_register_child_devices(void* cookie)
{
	v3d_info* info = (v3d_info*)cookie;
	return sDeviceManager->publish_device(info->node, V3D_DEVICE_NAME,
		V3D_DEVICE_MODULE_NAME);
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ BCM2711_MAILBOX_MODULE_NAME, (module_info**)&gMailbox },
	{}
};

static device_module_info sV3dDevice = {
	{
		V3D_DEVICE_MODULE_NAME,
		0,
		NULL
	},
	v3d_init_device,
	NULL,	// uninit_device: the hardware stays with the driver node
	NULL,	// removed
	v3d_open,
	v3d_close,
	v3d_free,
	NULL,	// read
	NULL,	// write
	NULL,	// io
	v3d_control,
	NULL,	// select
	NULL,	// deselect
};

static driver_module_info sV3dDriver = {
	{
		V3D_DRIVER_MODULE_NAME,
		0,
		NULL
	},
	v3d_supports_device,
	v3d_register_device,
	v3d_init_driver,
	v3d_uninit_driver,
	v3d_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};

module_info* modules[] = {
	(module_info*)&sV3dDriver,
	(module_info*)&sV3dDevice,
	NULL
};
