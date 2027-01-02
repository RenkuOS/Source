/*
 * Copyright 2007-2019, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <Drivers.h>
#include <KernelExport.h>

#include <string.h>
#include <unistd.h>
#include <sys/types.h>


#define DRIVER_NAME "mem"
#define DEVICE_NAME "misc/mem"

#define DEVMNT "/dev/"

/* size of the bounce buffer used between the target and the caller */
#define BOUNCE_SIZE 256

/* also publish /dev/mem */
#define PUBLISH_DEV_MEM

static status_t mem_open(const char*, uint32, void**);
static status_t mem_close(void*);
static status_t mem_free(void*);
static status_t mem_read(void*, off_t, void*, size_t*);
static status_t mem_write(void*, off_t, const void*, size_t*);

static area_id mem_map_target(off_t position, size_t length, uint32 protection,
	void **virtualAddress);
static status_t mem_copy(uint8* target, uint8* buffer, size_t length,
	bool write);

static const char* mem_name[] = {
	DEVICE_NAME,
#ifdef PUBLISH_DEV_MEM
	DRIVER_NAME,
#endif
	NULL
};


device_hooks mem_hooks = {
	mem_open,
	mem_close,
	mem_free,
	NULL, /*mem_control,*/
	mem_read,
	mem_write,
};

int32 api_version = B_CUR_DRIVER_API_VERSION;


status_t
init_hardware(void)
{
	return B_OK;
}


status_t
init_driver(void)
{
	return B_OK;
}


void
uninit_driver(void)
{
}


const char**
publish_devices(void)
{
	return mem_name;
}


device_hooks*
find_device(const char* name)
{
	return &mem_hooks;
}


status_t
mem_open(const char* name, uint32 flags, void** cookie)
{
	// not really needed.
	*cookie = NULL;
	return B_OK;
}


status_t
mem_close(void* cookie)
{
	return B_OK;
}


status_t
mem_free(void* cookie)
{
	return B_OK;
}


status_t
mem_read(void* cookie, off_t position, void* buffer, size_t* numBytes)
{
	void *virtualAddress;
	area_id area;
	status_t status = B_OK;

	/* check permissions */
	if (getuid() != 0 && geteuid() != 0) {
		*numBytes = 0;
		return EPERM;
	}

	area = mem_map_target(position, *numBytes, B_KERNEL_READ_AREA,
		&virtualAddress);
	if (area < 0) {
		*numBytes = 0;
		return area;
	}

	if (mem_copy(virtualAddress, buffer, *numBytes, false) != B_OK)
		status = B_BAD_ADDRESS;

	delete_area(area);
	return status;
}


status_t
mem_write(void* cookie, off_t position, const void* buffer, size_t* numBytes)
{
	void *virtualAddress;
	area_id area;
	status_t status = B_OK;

	/* check permissions */
	if (getuid() != 0 && geteuid() != 0) {
		*numBytes = 0;
		return EPERM;
	}

	area = mem_map_target(position, *numBytes,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virtualAddress);
	if (area < 0) {
		*numBytes = 0;
		return area;
	}

	if (mem_copy(virtualAddress, (uint8*)buffer, *numBytes, true) != B_OK)
		status = B_BAD_ADDRESS;

	delete_area(area);
	return status;
}


area_id
mem_map_target(off_t position, size_t length, uint32 protection,
	void **virtualAddress)
{
	area_id area;
	phys_addr_t physicalAddress;
	size_t offset;
	size_t size;

	/* SIZE_MAX actually but 2G should be enough anyway */
	if (length > SSIZE_MAX - B_PAGE_SIZE)
		return EINVAL;

	/* the first page address */
	physicalAddress = (phys_addr_t)position & ~((off_t)B_PAGE_SIZE - 1);

	/* offset of target into it */
	offset = position - (off_t)physicalAddress;

	/* size of the whole mapping (page rounded) */
	size = (offset + length + B_PAGE_SIZE - 1) & ~((size_t)B_PAGE_SIZE - 1);
	area = map_physical_memory("mem_driver_temp", physicalAddress, size,
		B_ANY_KERNEL_ADDRESS, protection, virtualAddress);
	if (area < 0)
		return area;

	*virtualAddress = (void*)((addr_t)(*virtualAddress) + offset);
	return area;
}


/*!	Copies with naturally aligned 8 byte accesses where \a to and \a from
	allow it, and with single byte accesses otherwise.
*/
static void
mem_copy_aligned(volatile uint8* to, volatile const uint8* from, size_t length)
{
	while (length > 0) {
		if ((((addr_t)to | (addr_t)from) % sizeof(uint64)) == 0
			&& length >= sizeof(uint64)) {
			*(volatile uint64*)to = *(volatile const uint64*)from;
			to += sizeof(uint64);
			from += sizeof(uint64);
			length -= sizeof(uint64);
		} else {
			*to++ = *from++;
			length--;
		}
	}
}


/*!	Copies \a length bytes between the mapped \a target and the caller's
	\a buffer. The target is mapped with the default memory type, which is
	Device memory on arm64. Unaligned accesses fault there, and user_memcpy()
	may make them, so the target is only accessed through mem_copy_aligned()
	and a bounce buffer with the same alignment.
*/
status_t
mem_copy(uint8* target, uint8* buffer, size_t length, bool write)
{
	uint64 bounceBuffer[BOUNCE_SIZE / sizeof(uint64) + 1];

	/* give the bounce buffer the target's alignment */
	uint8* bounce = (uint8*)bounceBuffer + (addr_t)target % sizeof(uint64);

	while (length > 0) {
		size_t chunk = min_c(length, BOUNCE_SIZE);

		if (write) {
			if (user_memcpy(bounce, buffer, chunk) != B_OK)
				return B_BAD_ADDRESS;
			mem_copy_aligned(target, bounce, chunk);
		} else {
			mem_copy_aligned(bounce, target, chunk);
			if (user_memcpy(buffer, bounce, chunk) != B_OK)
				return B_BAD_ADDRESS;
		}

		target += chunk;
		buffer += chunk;
		length -= chunk;
	}

	return B_OK;
}
