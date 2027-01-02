// SPDX-License-Identifier: MIT
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "managed_pages.h"

static efi_boot_services services;
static std::vector<efi_memory_descriptor> map;
static efi_status anyStatus, maxStatus, addressStatus, poolStatus, pageFreeStatus;
static uint64_t anyResult, maxResult, freed, requestedCeiling, explicitAddress;
static int allocations, frees, mapCalls, poolAllocations, poolFrees;
static int mapGrow, rejectExplicit;
static bool wrongExplicit, invalidDescriptor, invalidSize;

static efi_status EFIAPI
Allocate(efi_allocate_type type, efi_memory_type memoryType, size_t pages,
	efi_physical_addr* address)
{
	assert(memoryType == EfiLoaderData && pages > 0);
	++allocations;
	if (type == AllocateAnyPages) {
		if (anyStatus == EFI_SUCCESS)
			*address = anyResult;
		return anyStatus;
	}
	if (type == AllocateMaxAddress) {
		requestedCeiling = *address;
		if (maxStatus == EFI_SUCCESS)
			*address = maxResult;
		return maxStatus;
	}
	assert(type == AllocateAddress);
	assert(*address >= kEfiManagedMemoryLow);
	explicitAddress = *address;
	if (rejectExplicit-- > 0)
		return EFI_NOT_FOUND;
	if (wrongExplicit)
		*address = 0x7000;
	return addressStatus;
}

static efi_status EFIAPI
Free(efi_physical_addr address, size_t)
{
	++frees;
	freed = address;
	return pageFreeStatus;
}

static efi_status EFIAPI
MemoryMap(size_t* size, efi_memory_descriptor* out, size_t*,
	size_t* descSize, uint32_t* version)
{
	++mapCalls;
	*descSize = invalidDescriptor ? 1 : 48; // EFI stride can differ from sizeof
	*version = EFI_MEMORY_DESCRIPTOR_VERSION;
	size_t required = map.size() * 48;
	if (*size == 0 || mapGrow-- > 0 || *size < required) {
		*size = required;
		return EFI_BUFFER_TOO_SMALL;
	}
	for (size_t i=0; i<map.size(); i++) {
		std::memcpy((char*)out+i*48, &map[i], sizeof(map[i]));
	}
	*size = invalidSize ? *size + 48 : required;
	return EFI_SUCCESS;
}

static efi_status EFIAPI
PoolAllocate(efi_memory_type memoryType, size_t size, void** out)
{
	assert(memoryType == EfiBootServicesData);
	if (poolStatus != EFI_SUCCESS)
		return poolStatus;
	++poolAllocations;
	*out = std::malloc(size);
	return *out ? EFI_SUCCESS : EFI_OUT_OF_RESOURCES;
}

static efi_status EFIAPI
PoolFree(void* buffer)
{
	++poolFrees;
	std::free(buffer);
	return EFI_SUCCESS;
}

static void
Reset()
{
	services = {};
	services.AllocatePages = Allocate;
	services.FreePages = Free;
	services.GetMemoryMap = MemoryMap;
	services.AllocatePool = PoolAllocate;
	services.FreePool = PoolFree;
	map.clear();
	anyStatus = maxStatus = addressStatus = poolStatus = pageFreeStatus = EFI_SUCCESS;
	anyResult = 0x1000;
	maxResult = 0x1000;
	freed = requestedCeiling = explicitAddress = 0;
	allocations = frees = mapCalls = poolAllocations = poolFrees = 0;
	mapGrow = rejectExplicit = 0;
	wrongExplicit = invalidDescriptor = invalidSize = false;
}

static efi_memory_descriptor
Range(uint64_t start, uint64_t pages, efi_memory_type type=EfiConventionalMemory)
{
	return {(uint32_t)type, 0, start, 0, pages, 0};
}

int main()
{
	const uint64_t ceiling = kEfiManagedMemoryHigh64 - 1;
	uint64_t result;
	// Normal firmware returns already suitable memory, with no map/pool calls.
	Reset(); maxResult = 0x200000;
	assert(allocate_managed_pages(&services, 2, ceiling, &result) == EFI_SUCCESS);
	assert(result == maxResult && mapCalls == 0 && frees == 0);
	// Healthy firmware retains AllocateAnyPages placement for unbounded calls.
	Reset(); anyResult = 0x400000;
	assert(allocate_managed_pages(&services, 2, ceiling, &result, true) == EFI_SUCCESS);
	assert(result == anyResult && allocations == 1 && mapCalls == 0);
	Reset(); anyResult = 0x1000; maxResult = 0x400000;
	assert(allocate_managed_pages(&services, 2, ceiling, &result, true) == EFI_SUCCESS);
	assert(result == maxResult && allocations == 2 && frees == 1);
	Reset(); anyResult = 0x1000; maxResult = 0x7000; map = {Range(0x200000, 2)};
	assert(allocate_managed_pages(&services, 2, ceiling, &result, true) == EFI_SUCCESS);
	assert(result == 0x200000 && allocations == 3 && frees == 2);
	// Reproduce SETZER 0x1000 and Haiku 0x7000 failures with valid high memory.
	for (uint64_t low : {0x1000ull, 0x7000ull}) {
		Reset(); maxResult = low;
		map = {Range(0x1000, 200), Range(0x200000, 16)};
		assert(allocate_managed_pages(&services, 2, ceiling, &result) == EFI_SUCCESS);
		assert(result == 0x20e000 && frees == 1 && freed == low);
		assert(poolAllocations == poolFrees && allocations == 2);
	}
	// Low-only memory: refuse rather than returning untracked pages.
	Reset(); map = {Range(0x1000, 255)};
	result = 0xdead;
	assert(allocate_managed_pages(&services, 1, ceiling, &result) == EFI_OUT_OF_RESOURCES);
	assert(result == 0xdead && allocations == 1 && frees == 1);
	// Crossing the 1 MiB boundary: choose only the fitting portion.
	Reset(); maxResult = 0xff000; map = {Range(0xff000, 3)};
	assert(allocate_managed_pages(&services, 2, ceiling, &result) == EFI_SUCCESS);
	assert(result == 0x100000);
	Reset(); map = {Range(0xff000, 2)};
	assert(allocate_managed_pages(&services, 2, ceiling, &result) == EFI_OUT_OF_RESOURCES);
	// 32-bit loader / x64 PML4 ceiling; reject allocation crossing 4 GiB.
	Reset(); maxResult = 0xfffff000; map = {Range(0xffffd000, 6)};
	assert(allocate_managed_pages(&services, 2, kEfiManagedMemoryHigh32-1, &result)==EFI_SUCCESS);
	assert(result == 0xffffe000 && requestedCeiling == 0xffffffff);
	// 512 GiB boundary and untrustworthy malformed descriptors.
	Reset(); maxResult = ceiling - 4095;
	map = {Range(0x200000, UINT64_MAX), Range(0x300000, 15, EfiReservedMemoryType),
		Range(kEfiManagedMemoryHigh64-8192, 4)};
	assert(allocate_managed_pages(&services, 2, ceiling, &result)==EFI_SUCCESS);
	assert(result == kEfiManagedMemoryHigh64-8192);
	// Firmware may deny an explicit range that changed since the snapshot.
	Reset(); map = {Range(0x200000, 3), Range(0x300000, 3)}; rejectExplicit = 1;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_SUCCESS);
	assert(result==0x302000);
	// Growing memory map is retried without leaking the pool.
	Reset(); map = {Range(0x200000, 1)}; mapGrow = 1;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_SUCCESS);
	assert(poolAllocations==2 && poolFrees==2);
	// Fail closed if firmware reports inconsistent allocation or map.
	Reset(); map={Range(0x200000, 1)}; wrongExplicit=true;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_OUT_OF_RESOURCES);
	assert(frees==2 && freed==0x7000);
	Reset(); map={Range(0x200000,1)}; invalidDescriptor=true;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_DEVICE_ERROR);
	assert(poolAllocations==0);
	Reset(); map={Range(0x200000,1)}; invalidSize=true;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_DEVICE_ERROR);
	assert(poolAllocations==poolFrees);
	Reset(); maxStatus=EFI_DEVICE_ERROR;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_DEVICE_ERROR);
	assert(frees==0 && mapCalls==0);
	Reset(); pageFreeStatus=EFI_DEVICE_ERROR;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_DEVICE_ERROR);
	assert(mapCalls==0);
	Reset(); poolStatus=EFI_OUT_OF_RESOURCES;
	assert(allocate_managed_pages(&services, 1, ceiling, &result)==EFI_OUT_OF_RESOURCES);
	Reset(); maxStatus=EFI_NOT_FOUND; map={Range(0x200000,1)};
	assert(allocate_managed_pages(&services,1,ceiling,&result)==EFI_SUCCESS);
	assert(result==0x200000 && frees==0);
	Reset(); assert(allocate_managed_pages(&services,0,ceiling,&result)==EFI_OUT_OF_RESOURCES);
	assert(allocate_managed_pages(&services,SIZE_MAX,ceiling,&result)==EFI_OUT_OF_RESOURCES);
	assert(allocate_managed_pages(&services,1,0xfffff,&result)==EFI_OUT_OF_RESOURCES);
	assert(allocations == 0);
	std::puts("PASS: fake EFI map, low/straddling/upper-bound pages, malformed map, retries, errors");
}
