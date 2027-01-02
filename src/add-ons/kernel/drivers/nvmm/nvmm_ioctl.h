/*
 * Copyright (c) 2018-2021 Maxime Villard, m00nbsd.net
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#ifndef _NVMM_IOCTL_H_
#define _NVMM_IOCTL_H_

#include <sys/ioccom.h>

#if defined(__NetBSD__)
#include <dev/nvmm/nvmm.h>
#elif defined(__DragonFly__)
#include <dev/virtual/nvmm/nvmm.h>
#elif defined(__HAIKU__)
#include "nvmm.h"
#else
#error "Unsupported OS."
#endif

struct nvmm_ioc_capability {
	struct nvmm_capability cap;
};

struct nvmm_ioc_machine_create {
	nvmm_machid_t machid;
};

struct nvmm_ioc_machine_destroy {
	nvmm_machid_t machid;
};

struct nvmm_ioc_machine_configure {
	nvmm_machid_t machid;
	uint64_t op;
	void *conf;
};

struct nvmm_ioc_vcpu_create {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
	struct nvmm_comm_page *comm;
};

struct nvmm_ioc_vcpu_destroy {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

struct nvmm_ioc_vcpu_configure {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
	uint64_t op;
	void *conf;
};

struct nvmm_ioc_vcpu_setstate {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

struct nvmm_ioc_vcpu_getstate {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

/* Lightweight interrupt window enable - avoids full get/set state cycle */
struct nvmm_ioc_vcpu_intwin {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
	uint32_t flags;
#define NVMM_INTWIN_INT		0x01	/* Enable INT window exiting */
#define NVMM_INTWIN_NMI		0x02	/* Enable NMI window exiting */
};

struct nvmm_ioc_vcpu_run {
	/* input */
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
	/* output */
	struct nvmm_vcpu_exit exit;
};

struct nvmm_ioc_hva_map {
	nvmm_machid_t machid;
	uintptr_t hva;
	size_t size;
	int flags;
};

struct nvmm_ioc_hva_unmap {
	nvmm_machid_t machid;
	uintptr_t hva;
	size_t size;
	int flags;
};

struct nvmm_ioc_gpa_map {
	nvmm_machid_t machid;
	uintptr_t hva;
	gpaddr_t gpa;
	size_t size;
	int prot;
};

struct nvmm_ioc_gpa_unmap {
	nvmm_machid_t machid;
	gpaddr_t gpa;
	size_t size;
};

struct nvmm_ctl_mach_info {
	/* input */
	nvmm_machid_t machid;
	/* output */
	uint32_t nvcpus;
	uint64_t nram;
	pid_t pid;
	time_t time;
};

struct nvmm_ioc_ctl {
	int op;
#define NVMM_CTL_MACH_INFO	0

	void *data;
	size_t size;
};

#define NVMM_IOC_CAPABILITY		_IOR ('N',  0, struct nvmm_ioc_capability)
#define NVMM_IOC_MACHINE_CREATE		_IOWR('N',  1, struct nvmm_ioc_machine_create)
#define NVMM_IOC_MACHINE_DESTROY	_IOW ('N',  2, struct nvmm_ioc_machine_destroy)
#define NVMM_IOC_MACHINE_CONFIGURE	_IOW ('N',  3, struct nvmm_ioc_machine_configure)
#define NVMM_IOC_VCPU_CREATE		_IOWR('N',  4, struct nvmm_ioc_vcpu_create)
#define NVMM_IOC_VCPU_DESTROY		_IOW ('N',  5, struct nvmm_ioc_vcpu_destroy)
#define NVMM_IOC_VCPU_CONFIGURE		_IOW ('N',  6, struct nvmm_ioc_vcpu_configure)
#define NVMM_IOC_VCPU_SETSTATE		_IOW ('N',  7, struct nvmm_ioc_vcpu_setstate)
#define NVMM_IOC_VCPU_GETSTATE		_IOW ('N',  8, struct nvmm_ioc_vcpu_getstate)
					/* 9: was NVMM_IOC_VCPU_INJECT */
#define NVMM_IOC_VCPU_RUN		_IOWR('N', 10, struct nvmm_ioc_vcpu_run)
#define NVMM_IOC_GPA_MAP		_IOW ('N', 11, struct nvmm_ioc_gpa_map)
#define NVMM_IOC_GPA_UNMAP		_IOW ('N', 12, struct nvmm_ioc_gpa_unmap)
#define NVMM_IOC_HVA_MAP		_IOW ('N', 13, struct nvmm_ioc_hva_map)
#define NVMM_IOC_HVA_UNMAP		_IOW ('N', 14, struct nvmm_ioc_hva_unmap)
#define NVMM_IOC_VCPU_INTWIN		_IOW ('N', 15, struct nvmm_ioc_vcpu_intwin)
#define NVMM_IOC_CTL			_IOW ('N', 20, struct nvmm_ioc_ctl)
#define NVMM_IOC_HVA_ATTACH		_IOW ('N', 41, struct nvmm_ioc_hva_map)

struct nvmm_ioc_ioapic_ctrl {
	nvmm_machid_t machid;
	uint32_t reg;
	uint64_t val;
	bool write;
};

struct nvmm_ioc_lapic_ctrl {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
	uint32_t reg;
	uint64_t val;
	bool write;
};

struct nvmm_ioc_pic_ctrl {
	nvmm_machid_t machid;
	uint32_t port;
	uint8_t val;
	bool write;
};

struct nvmm_ioc_irq_line {
	nvmm_machid_t machid;
	int irq;
	int level;
};

struct nvmm_ioc_vlapic_msi {
	nvmm_machid_t machid;
	uint64_t addr;
	uint32_t data;
};

#define NVMM_IOC_IOAPIC_CTRL		_IOWR('N', 21, struct nvmm_ioc_ioapic_ctrl)
#define NVMM_IOC_LAPIC_CTRL		_IOWR('N', 22, struct nvmm_ioc_lapic_ctrl)
#define NVMM_IOC_PIC_CTRL		_IOWR('N', 23, struct nvmm_ioc_pic_ctrl)
#define NVMM_IOC_IOAPIC_SET_IRQ		_IOW ('N', 24, struct nvmm_ioc_irq_line)
#define NVMM_IOC_PIC_SET_IRQ		_IOW ('N', 25, struct nvmm_ioc_irq_line)
#define NVMM_IOC_VLAPIC_MSI		_IOW ('N', 26, struct nvmm_ioc_vlapic_msi)
/* -------------------------------------------------------------------------- */
/* Milestone 2: Intel VT-d IOMMU & VFIO-lite PCIe Passthrough                 */
/* -------------------------------------------------------------------------- */

#define NVMM_MMIO_UC			0U	/* Uncacheable (register BARs) */
#define NVMM_MMIO_WC			1U	/* Write-Combining (VRAM BARs) */

#define NVMM_PCI_BAR_IO			(1U << 0)
#define NVMM_PCI_BAR_64BIT		(1U << 1)
#define NVMM_PCI_BAR_PREFETCH		(1U << 2)

struct nvmm_pci_bar {
	uint64_t hpa;
	uint64_t size;
	uint32_t flags;
	uint32_t reserved;
};

#define NVMM_IOMMU_NONE			0U
#define NVMM_IOMMU_INTEL_VTD		1U	/* Intel VT-d (ACPI DMAR) */
#define NVMM_IOMMU_AMD_VI		2U	/* AMD-Vi (ACPI IVRS) */

struct nvmm_ioc_iommu_info {
	uint32_t available;		/* NVMM_IOMMU_NONE / INTEL_VTD / AMD_VI */
	uint32_t enabled;		/* 1 if translation is active */
	uint32_t drhd_count;		/* DRHD (VT-d) or IVHD (AMD-Vi) units */
	uint32_t host_addr_width;
	uint32_t agaw_bits;		/* 39 or 48 */
	uint32_t snoop_coherent;
	uint32_t passthrough_supported;
	uint32_t fault_count;
};

struct nvmm_ioc_pci_check {
	uint16_t segment;
	uint8_t bus;
	uint8_t dev;
	uint8_t func;
	uint8_t reserved[3];
};

struct nvmm_ioc_pci_attach {
	/* input */
	nvmm_machid_t machid;
	uint16_t segment;
	uint8_t bus;
	uint8_t dev;
	uint8_t func;
	uint8_t reserved[3];
	/* output */
	uint32_t pt_handle;
	uint16_t vendor_id;
	uint16_t device_id;
	uint16_t subsys_vendor_id;
	uint16_t subsys_id;
	uint32_t class_code;
	uint8_t revision;
	uint8_t irq_line;
	uint8_t irq_pin;
	uint8_t has_flr;
	uint32_t msi_count;
	uint32_t msix_count;
	struct nvmm_pci_bar bars[6];
};

struct nvmm_ioc_pci_detach {
	nvmm_machid_t machid;
	uint32_t pt_handle;
};

struct nvmm_ioc_pci_config {
	nvmm_machid_t machid;
	uint32_t pt_handle;
	uint16_t offset;
	uint8_t size;			/* 1, 2, or 4 */
	uint8_t write;			/* 0=read, 1=write */
	uint32_t val;
};

struct nvmm_ioc_pci_reset {
	nvmm_machid_t machid;
	uint32_t pt_handle;
};

struct nvmm_ioc_pci_msi_map {
	nvmm_machid_t machid;
	uint32_t pt_handle;
	uint32_t vector_index;		/* 0..count-1 */
	uint32_t use_msix;		/* 0=MSI, 1=MSI-X */
	uint64_t guest_msi_addr;	/* 0xFEE00000... */
	uint32_t guest_msi_data;
	uint32_t reserved;
};

struct nvmm_ioc_pci_msi_unmap {
	nvmm_machid_t machid;
	uint32_t pt_handle;
};

struct nvmm_ioc_gpa_map_mmio {
	nvmm_machid_t machid;
	uint32_t pt_handle;
	gpaddr_t gpa;
	uint64_t hpa;
	uint64_t size;
	uint32_t memtype;		/* NVMM_MMIO_UC or NVMM_MMIO_WC */
	uint32_t reserved;
};

struct nvmm_ioc_gpa_unmap_mmio {
	nvmm_machid_t machid;
	gpaddr_t gpa;
	uint64_t size;
};

struct nvmm_ioc_iommu_map {
	nvmm_machid_t machid;
	uintptr_t hva;
	gpaddr_t gpa;
	size_t size;
	uint32_t flags;			/* NVMM_PROT_READ | NVMM_PROT_WRITE */
	uint32_t reserved;
};

struct nvmm_ioc_iommu_unmap {
	nvmm_machid_t machid;
	gpaddr_t gpa;
	size_t size;
};

struct nvmm_ioc_pci_kdl_fb {
	nvmm_machid_t machid;
	uint32_t pt_handle;
	uint32_t enable;		/* 1 = register live linear FB, 0 = clear */
	uint32_t bar_index;		/* PCI BAR index (0..5) of pt_handle */
	uint64_t bar_offset;		/* Page-aligned byte offset in BAR */
	uint32_t width;
	uint32_t height;
	uint32_t stride;		/* bytes_per_row */
	uint32_t depth;			/* 16, 24, 30, or 32 */
};

struct nvmm_ioc_machine_s3_state {
	nvmm_machid_t machid;
	uint32_t quiesced;
	uint32_t reserved;
};

#define NVMM_IOC_IOMMU_INFO		_IOR ('N', 27, struct nvmm_ioc_iommu_info)
#define NVMM_IOC_PCI_ATTACH		_IOWR('N', 28, struct nvmm_ioc_pci_attach)
#define NVMM_IOC_PCI_DETACH		_IOW ('N', 29, struct nvmm_ioc_pci_detach)
#define NVMM_IOC_PCI_CONFIG		_IOWR('N', 30, struct nvmm_ioc_pci_config)
#define NVMM_IOC_PCI_RESET		_IOW ('N', 31, struct nvmm_ioc_pci_reset)
#define NVMM_IOC_PCI_MSI_MAP		_IOW ('N', 32, struct nvmm_ioc_pci_msi_map)
#define NVMM_IOC_PCI_MSI_UNMAP		_IOW ('N', 33, struct nvmm_ioc_pci_msi_unmap)
#define NVMM_IOC_GPA_MAP_MMIO		_IOW ('N', 34, struct nvmm_ioc_gpa_map_mmio)
#define NVMM_IOC_GPA_UNMAP_MMIO		_IOW ('N', 35, struct nvmm_ioc_gpa_unmap_mmio)
#define NVMM_IOC_IOMMU_MAP		_IOW ('N', 36, struct nvmm_ioc_iommu_map)
#define NVMM_IOC_IOMMU_UNMAP		_IOW ('N', 37, struct nvmm_ioc_iommu_unmap)
#define NVMM_IOC_IOMMU_CAPABILITY	_IOR ('N', 38, uint32_t)
#define NVMM_IOC_PCI_CHECK		_IOW ('N', 39, struct nvmm_ioc_pci_check)
#define NVMM_IOC_PCI_KDL_FB		_IOW ('N', 40, struct nvmm_ioc_pci_kdl_fb)
#define NVMM_IOC_MACHINE_S3_STATE	_IOW ('N', 42, struct nvmm_ioc_machine_s3_state)

#endif /* _NVMM_IOCTL_H_ */
