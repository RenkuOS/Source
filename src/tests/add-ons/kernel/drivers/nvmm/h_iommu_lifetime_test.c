/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 *
 * Run as root on a disposable QEMU Haiku image with an IOMMU. The optional
 * --qemu-hda mode is only for an emulated ich9-intel-hda at 00:07.0.
 */

#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <nvmm.h>


static void
require_ok(int status, const char *what)
{
	if (status == -1)
		err(1, "%s", what);
}


int
main(int argc, char **argv)
{
	bool attach = argc == 2 && strcmp(argv[1], "--qemu-hda") == 0;
	if (argc != 1 && !attach)
		errx(2, "usage: %s [--qemu-hda]", argv[0]);

	require_ok(nvmm_init(), "nvmm_init");
	uint32_t iommu;
	require_ok(nvmm_iommu_capability(&iommu), "nvmm_iommu_capability");
	if (iommu == NVMM_IOMMU_NONE)
		errx(1, "an emulated IOMMU is required");

	struct nvmm_machine machine;
	require_ok(nvmm_machine_create(&machine), "nvmm_machine_create");
	size_t size = (size_t)getpagesize();
	void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (memory == MAP_FAILED)
		err(1, "mmap");

	require_ok(nvmm_hva_map(&machine, (uintptr_t)memory, size), "nvmm_hva_map");
	require_ok(nvmm_gpa_map(&machine, (uintptr_t)memory, 0, size,
		NVMM_PROT_READ | NVMM_PROT_WRITE), "nvmm_gpa_map");
	require_ok(nvmm_iommu_map(&machine, (uintptr_t)memory, 0, size,
		NVMM_PROT_READ | NVMM_PROT_WRITE), "nvmm_iommu_map");
	if (nvmm_gpa_unmap(&machine, (uintptr_t)memory, 0, size) != -1
		|| errno != EBUSY) {
		errx(1, "pinned guest backing was not protected from unmapping");
	}
	if (nvmm_gpa_map(&machine, (uintptr_t)memory, 0, size, NVMM_PROT_READ) != -1
		|| errno != EINVAL) {
		errx(1, "overlapping userspace GPA map was not rejected");
	}

	uintptr_t found;
	nvmm_prot_t prot;
	// This GPA is free, but the HVA is not registered with this VM.
	if (nvmm_gpa_map(&machine, (uintptr_t)memory + size, size, size,
	    NVMM_PROT_READ) != -1) {
		errx(1, "kernel unexpectedly accepted an unregistered HVA");
	}
	if (nvmm_gpa_to_hva(&machine, size, &found, &prot) != -1 || errno != ENOENT)
		errx(1, "a rejected kernel map left a userspace record");
	require_ok(nvmm_gpa_to_hva(&machine, 0, &found, &prot), "nvmm_gpa_to_hva");
	if (found != (uintptr_t)memory || (prot & NVMM_PROT_WRITE) == 0)
		errx(1, "rejection altered the original userspace mapping record");

	if (attach) {
		struct nvmm_ioc_pci_attach device;
		require_ok(nvmm_pci_check(0, 0, 7, 0), "emulated HDA requester check");
		require_ok(nvmm_pci_attach(&machine, 0, 0, 7, 0, &device), "emulated HDA attach");
		require_ok(nvmm_pci_detach(&machine, device.pt_handle), "emulated HDA detach");
		puts("PASS: emulated HDA attach and confirmed context revocation");
	}

	require_ok(nvmm_iommu_unmap(&machine, 0, size), "nvmm_iommu_unmap");
	require_ok(nvmm_gpa_unmap(&machine, (uintptr_t)memory, 0, size), "nvmm_gpa_unmap");
	require_ok(nvmm_hva_unmap(&machine, (uintptr_t)memory, size), "nvmm_hva_unmap");
	require_ok(nvmm_machine_destroy(&machine), "nvmm_machine_destroy");
	puts("PASS: confirmed IOMMU unmap releases the protected backing");
	return 0;
}
