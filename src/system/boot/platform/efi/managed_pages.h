// SPDX-License-Identifier: MIT
#ifndef EFI_MANAGED_PAGES_H
#define EFI_MANAGED_PAGES_H

#include <efi/boot-services.h>


// x86 excludes the first MiB from the kernel's managed physical memory.
// A 32-bit loader must also be able to address the allocated memory itself.
static const uint64_t kEfiManagedMemoryLow = 0x100000;
static const uint64_t kEfiManagedMemoryHigh64 = 512ull * 1024 * 1024 * 1024;
static const uint64_t kEfiManagedMemoryHigh32 = 1ull << 32;
static const uint64_t kEfiPageSize = 4096;


static inline bool
managed_pages_fit(efi_physical_addr base, uint64_t bytes,
	efi_physical_addr maxAddress)
{
	return base >= kEfiManagedMemoryLow && base % kEfiPageSize == 0
		&& base <= maxAddress && bytes - 1 <= maxAddress - base;
}


// Allocate pages to be handed to the kernel, not dedicated firmware or
// low-memory trampoline allocations. The ceiling is inclusive, like UEFI.
static inline efi_status
allocate_managed_pages(const efi_boot_services* services, size_t pages,
	efi_physical_addr maxAddress, efi_physical_addr* result, bool preferAny = false)
{
	if (pages == 0 || maxAddress >= kEfiManagedMemoryHigh64
		|| maxAddress < kEfiManagedMemoryLow
		|| pages > (maxAddress - kEfiManagedMemoryLow + 1) / kEfiPageSize) {
		return EFI_OUT_OF_RESOURCES;
	}
	const uint64_t bytes = (uint64_t)pages * kEfiPageSize;
	efi_physical_addr address;
	efi_status status;
	// Keep the firmware's normal placement on healthy systems. The explicit
	// below-ceiling allocator (e.g. PML4 below 4 GiB) starts at MaxAddress.
	for (int pass = preferAny ? 0 : 1; pass < 2; pass++) {
		address = pass == 0 ? 0 : maxAddress;
		status = services->AllocatePages(
			pass == 0 ? AllocateAnyPages : AllocateMaxAddress,
			EfiLoaderData, pages, &address);
		if (status == EFI_SUCCESS) {
			if (managed_pages_fit(address, bytes, maxAddress)) {
				*result = address;
				return EFI_SUCCESS;
			}
			status = services->FreePages(address, pages);
			if (status != EFI_SUCCESS)
				return status;
		} else if (status != EFI_OUT_OF_RESOURCES && status != EFI_NOT_FOUND)
			return status;
	}

	// AllocateMaxAddress does not promise a minimum. A valid range may still
	// exist even if firmware chose low pages. Request one explicitly from
	// a snapshot of conventional memory.
	size_t mapSize = 0;
	size_t mapKey = 0;
	size_t descriptorSize = 0;
	uint32_t descriptorVersion = 0;
	efi_memory_descriptor dummy;
	status = services->GetMemoryMap(&mapSize, &dummy, &mapKey,
		&descriptorSize, &descriptorVersion);
	if (status != EFI_BUFFER_TOO_SMALL)
		return status == EFI_SUCCESS ? EFI_DEVICE_ERROR : status;

	// Allocating the map itself can grow the map. Bound retries and provide
	// slack for descriptor splits.
	for (int attempt = 0; attempt < 3; attempt++) {
		if (descriptorSize < sizeof(efi_memory_descriptor)
			|| descriptorSize > (SIZE_MAX - mapSize) / 8) {
			return EFI_DEVICE_ERROR;
		}
		mapSize += descriptorSize * 8;
		const size_t capacity = mapSize;
		void* buffer = NULL;
		status = services->AllocatePool(EfiBootServicesData, mapSize, &buffer);
		if (status != EFI_SUCCESS)
			return status;

		status = services->GetMemoryMap(&mapSize,
			(efi_memory_descriptor*)buffer, &mapKey,
			&descriptorSize, &descriptorVersion);
		if (status == EFI_BUFFER_TOO_SMALL) {
			status = services->FreePool(buffer);
			if (status != EFI_SUCCESS)
				return status;
			continue;
		}
		if (status == EFI_SUCCESS
			&& descriptorSize >= sizeof(efi_memory_descriptor)
			&& descriptorSize % __alignof__(efi_memory_descriptor) == 0
			&& mapSize <= capacity && mapSize % descriptorSize == 0) {
			status = EFI_OUT_OF_RESOURCES;
			for (size_t offset = 0; offset < mapSize;
					offset += descriptorSize) {
				const efi_memory_descriptor* entry
					= (const efi_memory_descriptor*)((uint8_t*)buffer + offset);
				if (entry->Type != EfiConventionalMemory
					|| entry->PhysicalStart % kEfiPageSize != 0
					|| entry->PhysicalStart > maxAddress
					|| entry->NumberOfPages > (UINT64_MAX
						- entry->PhysicalStart) / kEfiPageSize) {
					continue;
				}
				uint64_t start = entry->PhysicalStart;
				uint64_t end = start + entry->NumberOfPages * kEfiPageSize;
				if (start < kEfiManagedMemoryLow)
					start = kEfiManagedMemoryLow;
				if (end > maxAddress + 1)
					end = maxAddress + 1;
				end -= end % kEfiPageSize;
				if (end <= start || bytes > end - start)
					continue;

				address = end - bytes;
				efi_status allocationStatus = services->AllocatePages(
					AllocateAddress, EfiLoaderData, pages, &address);
				if (allocationStatus == EFI_SUCCESS) {
					if (address == end - bytes) {
						status = EFI_SUCCESS;
						break;
					}
					// EFI must honour AllocateAddress exactly.
					allocationStatus = services->FreePages(address, pages);
					if (allocationStatus != EFI_SUCCESS) {
						status = allocationStatus;
						break;
					}
				} else if (allocationStatus != EFI_NOT_FOUND
					&& allocationStatus != EFI_OUT_OF_RESOURCES) {
					status = allocationStatus;
					break;
				}
			}
		} else if (status == EFI_SUCCESS)
			status = EFI_DEVICE_ERROR;

		efi_status freeStatus = services->FreePool(buffer);
		if (freeStatus != EFI_SUCCESS) {
			if (status == EFI_SUCCESS)
				services->FreePages(address, pages);
			return freeStatus;
		}
		if (status == EFI_SUCCESS)
			*result = address;
		return status;
	}
	return EFI_OUT_OF_RESOURCES;
}

#endif // EFI_MANAGED_PAGES_H
