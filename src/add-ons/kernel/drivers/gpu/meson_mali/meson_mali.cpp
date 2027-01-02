/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Ported-from: RenkuOS/Source pull request 2179, commit c08f9aeb2867,
//	src/add-ons/kernel/drivers/gpu/bcm2711_v3d/driver.cpp
//	Changed: the requests are those of lima, and the device comes from the device
//	tree
// Ported-from-license: MIT


/*!	The render node of the Amlogic S905X's GPU, an ARM Mali-450 with one
	geometry processor (GP) and three pixel processors (PP), for Mesa's lima
	driver; see <graphics/lima/lima_haiku.h> for the interface. Scan-out is the
	display driver's business.

	The first open powers the GPU up, the last close powers it down. No register
	of the GPU is touched before the first open, as an access without clock or
	power can hang the bus.

	Jobs are not checked for the addresses they use. Each open file has its own
	address space, so a job reaches the buffers of its own file only.

	Sources: the S905X datasheet 0.2 for clock, reset, power, addresses and
	interrupts; the GPU's own registers see mali_registers.h.
*/


#include "mali_private.h"

#include <new>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <Drivers.h>

#include <AutoDeleter.h>
#include <kernel.h>
#include <team.h>
#include <util/AutoLock.h>
#include <vm/vm.h>


#define MALI_DRIVER_MODULE_NAME	"drivers/gpu/meson_mali/driver_v1"
#define MALI_DEVICE_MODULE_NAME	"drivers/gpu/meson_mali/device_v1"

static const uint32 kMaxJobBuffers = 16384;


static device_manager_info* sDeviceManager;


//	#pragma mark - requests


/*!	Copies a request in; its length and \a pad say if it is the right one. */
template<typename Type>
static status_t
copy_in(Type& request, void* buffer, size_t length)
{
	if (length != sizeof(Type))
		return B_BAD_VALUE;
	if (!IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;
	return user_memcpy(&request, buffer, sizeof(Type));
}


static status_t
copy_array_in(void* to, uint64 address, size_t size)
{
	if (!IS_USER_ADDRESS(address))
		return B_BAD_ADDRESS;
	return user_memcpy(to, (void*)(addr_t)address, size);
}


static mali_buffer*
lookup_buffer(mali_file* file, uint32 handle)
{
	if (handle == 0 || handle > file->handleCount)
		return NULL;
	return file->handles[handle - 1];
}


/*!	The index of a free handle. */
static status_t
find_free_handle(mali_file* file, uint32& _index)
{
	uint32 index = 0;
	while (index < file->handleCount && file->handles[index] != NULL)
		index++;
	if (index == file->handleCount) {
		uint32 count = std::max(file->handleCount * 2, (uint32)64);
		mali_buffer** handles = (mali_buffer**)realloc(file->handles,
			count * sizeof(mali_buffer*));
		if (handles == NULL)
			return B_NO_MEMORY;
		memset(handles + file->handleCount, 0,
			(count - file->handleCount) * sizeof(mali_buffer*));
		file->handles = handles;
		file->handleCount = count;
	}
	_index = index;
	return B_OK;
}


static status_t
get_param(mali_file* file, void* buffer, size_t length)
{
	drm_lima_get_param request;
	status_t status = copy_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if (request.pad != 0)
		return B_BAD_VALUE;

	switch (request.param) {
		case DRM_LIMA_PARAM_GPU_ID:
			request.value = DRM_LIMA_PARAM_GPU_ID_MALI450;
			break;
		case DRM_LIMA_PARAM_NUM_PP:
			request.value = kPixelProcessors;
			break;
		case DRM_LIMA_PARAM_GP_VERSION:
			request.value = file->info->gpVersion;
			break;
		case DRM_LIMA_PARAM_PP_VERSION:
			request.value = file->info->ppVersion;
			break;
		default:
			return B_BAD_VALUE;
	}
	return user_memcpy(buffer, &request, sizeof(request));
}


static status_t
gem_create(mali_file* file, void* userBuffer, size_t length)
{
	drm_lima_gem_create request;
	status_t status = copy_in(request, userBuffer, length);
	if (status != B_OK)
		return status;
	if ((request.flags != 0 && request.flags != LIMA_BO_FLAG_HEAP
			&& request.flags != LIMA_HAIKU_BO_CACHED)
		|| request.pad != 0) {
		return B_BAD_VALUE;
	}

	MutexLocker locker(file->info->lock);
	uint32 index;
	status = find_free_handle(file, index);
	if (status != B_OK)
		return status;
	mali_buffer* buffer;
	status = create_buffer(file, request.size, request.flags, buffer);
	if (status != B_OK)
		return status;

	request.handle = index + 1;
	status = user_memcpy(userBuffer, &request, sizeof(request));
	if (status != B_OK) {
		put_buffer(file, buffer);
		return status;
	}
	file->handles[index] = buffer;
	return B_OK;
}


static status_t
gem_info(mali_file* file, void* userBuffer, size_t length, bool map)
{
	drm_lima_gem_info request;
	status_t status = copy_in(request, userBuffer, length);
	if (status != B_OK)
		return status;

	MutexLocker locker(file->info->lock);
	mali_buffer* buffer = lookup_buffer(file, request.handle);
	if (buffer == NULL || (map && buffer->heap))
		return B_BAD_VALUE;
	request.va = buffer->address;
	request.offset = 0;
	area_id source = buffer->chunks[0];
	bool cached = buffer->cached;
	locker.Unlock();
	if (!map)
		return user_memcpy(userBuffer, &request, sizeof(request));

	void* address = NULL;
	team_id team = team_get_current_team_id();
	area_id area = vm_clone_area(team, "mali buffer", &address, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, REGION_NO_PRIVATE_MAP, source, true);
	if (area < 0)
		return area;
	// a clone does not get the memory type of the original by itself
	if (!cached)
		status = vm_set_area_memory_type(area, 0, B_WRITE_COMBINING_MEMORY);
	if (status == B_OK) {
		request.offset = (addr_t)address;
		status = user_memcpy(userBuffer, &request, sizeof(request));
	}
	if (status != B_OK)
		vm_delete_area(team, area, true);
	return status;
}


static status_t
gem_close(mali_file* file, void* userBuffer, size_t length)
{
	lima_haiku_gem_close request;
	status_t status = copy_in(request, userBuffer, length);
	if (status != B_OK)
		return status;
	if (request.pad != 0)
		return B_BAD_VALUE;

	MutexLocker locker(file->info->lock);
	mali_buffer* buffer = lookup_buffer(file, request.handle);
	if (buffer == NULL)
		return B_BAD_VALUE;
	file->handles[request.handle - 1] = NULL;
	put_buffer(file, buffer);
	return B_OK;
}


static status_t
gem_wait(mali_file* file, void* userBuffer, size_t length)
{
	drm_lima_gem_wait request;
	status_t status = copy_in(request, userBuffer, length);
	if (status != B_OK)
		return status;
	if (request.op == 0
		|| (request.op & ~(LIMA_GEM_WAIT_READ | LIMA_GEM_WAIT_WRITE)) != 0) {
		return B_BAD_VALUE;
	}

	MutexLocker locker(file->info->lock);
	mali_buffer* buffer = lookup_buffer(file, request.handle);
	if (buffer == NULL)
		return B_BAD_VALUE;
	uint64 job = buffer->lastJob;
	locker.Unlock();
	return wait_for_job(file->info, job, request.timeout_ns);
}


static status_t
gem_sync(mali_file* file, void* userBuffer, size_t length)
{
	lima_haiku_gem_sync request;
	status_t status = copy_in(request, userBuffer, length);
	if (status != B_OK)
		return status;
	if (request.op == 0
		|| (request.op & ~(LIMA_GEM_WAIT_READ | LIMA_GEM_WAIT_WRITE)) != 0) {
		return B_BAD_VALUE;
	}

	MutexLocker locker(file->info->lock);
	mali_buffer* buffer = lookup_buffer(file, request.handle);
	if (buffer == NULL)
		return B_BAD_VALUE;
	buffer->references++;
	locker.Unlock();
	sync_buffer(buffer);
	locker.Lock();
	put_buffer(file, buffer);
	return B_OK;
}


static status_t
fence_wait(mali_file* file, void* userBuffer, size_t length)
{
	lima_haiku_fence_wait request;
	status_t status = copy_in(request, userBuffer, length);
	if (status != B_OK)
		return status;

	MutexLocker locker(file->info->lock);
	if (request.pad != 0 || request.fence > file->info->submitted)
		return B_BAD_VALUE;
	locker.Unlock();

	status = wait_for_job(file->info, request.fence, request.timeout_ns);
	if (status != B_OK)
		return status;
	locker.Lock();
	request.failed_jobs = file->failedJobs;
	locker.Unlock();
	return user_memcpy(userBuffer, &request, sizeof(request));
}


static status_t
check_frame(const mali_job* job)
{
	if (job->pipe == LIMA_PIPE_GP) {
		const uint32* frame = job->gp.frame;
		if (frame[0] > frame[1] || frame[2] > frame[3] || frame[4] > frame[5]
			|| (frame[0] == frame[1] && frame[2] == frame[3])) {
			return B_BAD_VALUE;
		}
		return B_OK;
	}
	if (job->pp.num_pp == 0 || job->pp.num_pp > kPixelProcessors
		|| job->pp._pad != 0) {
		return B_BAD_VALUE;
	}
	return B_OK;
}


static status_t
gem_submit(mali_file* file, void* userBuffer, size_t length)
{
	lima_haiku_gem_submit request;
	status_t status = copy_in(request, userBuffer, length);
	if (status != B_OK)
		return status;
	const drm_lima_gem_submit& submit = request.submit;
	if (submit.ctx != 0 || submit.flags != 0 || submit.out_sync != 0
		|| submit.in_sync[0] != 0 || submit.in_sync[1] != 0
		|| submit.pipe > LIMA_PIPE_PP || submit.nr_bos > kMaxJobBuffers
		|| submit.frame_size != (submit.pipe == LIMA_PIPE_GP
			? sizeof(drm_lima_gp_frame) : sizeof(drm_lima_m450_pp_frame))) {
		return B_BAD_VALUE;
	}

	size_t namesSize = submit.nr_bos * sizeof(drm_lima_gem_submit_bo);
	drm_lima_gem_submit_bo* names
		= (drm_lima_gem_submit_bo*)malloc(std::max(namesSize, (size_t)1));
	MemoryDeleter namesDeleter(names);
	mali_job* job = (mali_job*)calloc(1,
		sizeof(mali_job) + submit.nr_bos * sizeof(mali_buffer*));
	MemoryDeleter jobDeleter(job);
	if (names == NULL || job == NULL)
		return B_NO_MEMORY;

	job->file = file;
	job->pipe = submit.pipe;
	if (namesSize != 0)
		status = copy_array_in(names, submit.bos, namesSize);
	if (status == B_OK)
		status = copy_array_in(&job->gp, submit.frame, submit.frame_size);
	if (status == B_OK)
		status = check_frame(job);
	if (status != B_OK)
		return status;

	MutexLocker locker(file->info->lock);
	for (uint32 i = 0; status == B_OK && i < submit.nr_bos; i++) {
		mali_buffer* buffer = lookup_buffer(file, names[i].handle);
		if (buffer != NULL) {
			buffer->references++;
			job->buffers[job->bufferCount++] = buffer;
		} else
			status = B_BAD_VALUE;
	}
	if (status == B_OK)
		status = submit_job(job);
	if (status != B_OK) {
		for (uint32 i = 0; i < job->bufferCount; i++)
			put_buffer(file, job->buffers[i]);
		return status;
	}
	request.fence = job->number;
	jobDeleter.Detach();
	locker.Unlock();
	return user_memcpy(userBuffer, &request, sizeof(request));
}


//	#pragma mark - device module API


static status_t
mali_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
mali_uninit_device(void* deviceCookie)
{
}


/*!	Device locked. */
static void
delete_file(mali_file* file)
{
	mali_info* info = file->info;
	cancel_jobs(file);
	for (uint32 i = 0; i < file->handleCount; i++) {
		if (file->handles[i] != NULL)
			put_buffer(file, file->handles[i]);
	}
	delete_address_space(file);
	free(file->handles);
	free(file);

	if (--info->openCount == 0) {
		stop_gpu(info);
		INFO("powered down\n");
	}
}


static status_t
mali_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	mali_info* info = (mali_info*)deviceCookie;
	mali_file* file = (mali_file*)calloc(1, sizeof(mali_file));
	if (file == NULL)
		return B_NO_MEMORY;
	file->info = info;

	MutexLocker locker(info->lock);
	if (info->openCount == 0) {
		status_t status = start_gpu(info);
		if (status != B_OK) {
			free(file);
			return status;
		}
	}
	info->openCount++;
	status_t status = create_address_space(file);
	if (status != B_OK) {
		delete_file(file);
		return status;
	}
	*_cookie = file;
	return B_OK;
}


static status_t
mali_close(void* cookie)
{
	return B_OK;
}


static status_t
mali_free(void* cookie)
{
	mali_file* file = (mali_file*)cookie;
	MutexLocker locker(file->info->lock);
	delete_file(file);
	return B_OK;
}


static status_t
mali_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
mali_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
mali_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	mali_file* file = (mali_file*)cookie;
	switch (op) {
		case LIMA_HAIKU_GET_PARAM:
			return get_param(file, buffer, length);
		case LIMA_HAIKU_GEM_CREATE:
			return gem_create(file, buffer, length);
		case LIMA_HAIKU_GEM_INFO:
			return gem_info(file, buffer, length, false);
		case LIMA_HAIKU_GEM_MMAP:
			return gem_info(file, buffer, length, true);
		case LIMA_HAIKU_GEM_CLOSE:
			return gem_close(file, buffer, length);
		case LIMA_HAIKU_GEM_SUBMIT:
			return gem_submit(file, buffer, length);
		case LIMA_HAIKU_GEM_WAIT:
			return gem_wait(file, buffer, length);
		case LIMA_HAIKU_FENCE_WAIT:
			return fence_wait(file, buffer, length);
		case LIMA_HAIKU_GEM_SYNC:
			return gem_sync(file, buffer, length);
	}
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
mali_supports_device(device_node* parent)
{
	const char* bus;
	const char* compatible;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0
		|| sDeviceManager->get_attr_string(parent, "fdt/compatible",
			&compatible, false) != B_OK
		|| strcmp(compatible, "amlogic,meson-gxl-mali") != 0) {
		return 0.0f;
	}
	return 0.8f;
}


static status_t
mali_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Amlogic S905X Mali-450" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, MALI_DRIVER_MODULE_NAME, attrs,
		NULL, NULL);
}


static status_t
mali_init_driver(device_node* node, void** _driverCookie)
{
	mali_info* info = new(std::nothrow) mali_info();
	if (info == NULL)
		return B_NO_MEMORY;
	info->node = node;
	info->gpuArea = info->hiuArea = info->resetArea = info->aoArea = -1;
	mutex_init(&info->lock, "meson_mali");
	B_INITIALIZE_SPINLOCK(&info->interruptLock);
	info->completedCondition.Init(info, "mali job done");
	info->eventCondition.Init(info, "mali interrupt");

	// shortcut: one limit for all programs together, add one per team once
	// programs get in each other's way
	system_info system;
	get_system_info(&system);
	info->maxBytes = (uint64)system.max_pages * B_PAGE_SIZE / 2;

	info->jobSemaphore = create_sem(0, "mali jobs");
	info->jobThread = spawn_kernel_thread(job_thread, "mali jobs",
		B_DISPLAY_PRIORITY, info);
	if (info->jobSemaphore < 0 || info->jobThread < 0) {
		status_t status = info->jobSemaphore < 0
			? info->jobSemaphore : info->jobThread;
		delete_sem(info->jobSemaphore);
		kill_thread(info->jobThread);
		mutex_destroy(&info->lock);
		delete info;
		return status;
	}
	resume_thread(info->jobThread);

	*_driverCookie = info;
	return B_OK;
}


static void
mali_uninit_driver(void* driverCookie)
{
	mali_info* info = (mali_info*)driverCookie;
	delete_sem(info->jobSemaphore);
	status_t result;
	wait_for_thread(info->jobThread, &result);
	if (info->scpi != NULL)
		put_module(MESON_SCPI_MODULE_NAME);
	mutex_destroy(&info->lock);
	delete info;
}


static status_t
mali_register_child_devices(void* driverCookie)
{
	mali_info* info = (mali_info*)driverCookie;
	return sDeviceManager->publish_device(info->node, "gpu/meson_mali",
		MALI_DEVICE_MODULE_NAME);
}


static driver_module_info sDriverModule = {
	{
		MALI_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	mali_supports_device,
	mali_register_device,
	mali_init_driver,
	mali_uninit_driver,
	mali_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


static device_module_info sDeviceModule = {
	{
		MALI_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	mali_init_device,
	mali_uninit_device,
	NULL,	// removed

	mali_open,
	mali_close,
	mali_free,
	mali_read,
	mali_write,
	NULL,	// io
	mali_control,

	NULL,	// select
	NULL	// deselect
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{}
};


module_info* modules[] = {
	(module_info*)&sDriverModule,
	(module_info*)&sDeviceModule,
	NULL
};
