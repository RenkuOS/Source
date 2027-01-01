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

#ifndef _LIBNVMM_H_
#define _LIBNVMM_H_

#include <stdint.h>
#include <stdbool.h>

#if defined(__NetBSD__)
#include <dev/nvmm/nvmm.h>
#include <dev/nvmm/nvmm_ioctl.h>
#elif defined(__DragonFly__)
#include <dev/virtual/nvmm/nvmm.h>
#include <dev/virtual/nvmm/nvmm_ioctl.h>
#elif defined(__HAIKU__)
#include <driver/nvmm.h>
#include <driver/nvmm_ioctl.h>
#include <driver/nvmm_bitops.h>
#else
#error "Unsupported OS."
#endif

#define NVMM_USER_VERSION	1

struct nvmm_io;
struct nvmm_mem;

struct nvmm_assist_callbacks {
	void (*io)(struct nvmm_io *);
	void (*mem)(struct nvmm_mem *);
};

struct nvmm_machine {
	nvmm_machid_t machid;
	struct nvmm_comm_page **pages;
	void *areas; /* opaque */
};

struct nvmm_vcpu {
	nvmm_cpuid_t cpuid;
	struct nvmm_assist_callbacks cbs;
	struct nvmm_vcpu_state *state;
	struct nvmm_vcpu_event *event;
	struct nvmm_vcpu_exit *exit;
};

struct nvmm_io {
	struct nvmm_machine *mach;
	struct nvmm_vcpu *vcpu;
	uint16_t port;
	bool in;
	size_t size;
	uint8_t *data;
};

struct nvmm_mem {
	struct nvmm_machine *mach;
	struct nvmm_vcpu *vcpu;
	gpaddr_t gpa;
	bool write;
	size_t size;
	uint8_t *data;
};

#define NVMM_VCPU_CONF_CALLBACKS	NVMM_VCPU_CONF_LIBNVMM_BEGIN

#define NVMM_PROT_READ		0x01
#define NVMM_PROT_WRITE		0x02
#define NVMM_PROT_EXEC		0x04
#define NVMM_PROT_USER		0x08
#define NVMM_PROT_ALL		0x0F
typedef uint64_t nvmm_prot_t;

int nvmm_init(void);
int nvmm_root_init(void);

int nvmm_capability(struct nvmm_capability *);

int nvmm_machine_create(struct nvmm_machine *);
int nvmm_machine_destroy(struct nvmm_machine *);
int nvmm_machine_configure(struct nvmm_machine *, uint64_t, void *);
int nvmm_machine_set_s3_state(struct nvmm_machine *, bool);

int nvmm_vcpu_create(struct nvmm_machine *, nvmm_cpuid_t, struct nvmm_vcpu *);
int nvmm_vcpu_destroy(struct nvmm_machine *, struct nvmm_vcpu *);
int nvmm_vcpu_configure(struct nvmm_machine *, struct nvmm_vcpu *, uint64_t,
    void *);
int nvmm_vcpu_setstate(struct nvmm_machine *, struct nvmm_vcpu *, uint64_t);
int nvmm_vcpu_getstate(struct nvmm_machine *, struct nvmm_vcpu *, uint64_t);
int nvmm_vcpu_inject(struct nvmm_machine *, struct nvmm_vcpu *);
#define NVMM_INTWIN_INT		0x01U
#define NVMM_INTWIN_NMI		0x02U

int nvmm_vcpu_intwin(struct nvmm_machine *, struct nvmm_vcpu *, uint32_t);
int nvmm_vcpu_run(struct nvmm_machine *, struct nvmm_vcpu *);

/* Aborts on kernel mapping failure (e.g. if the attached backing area was
 * unmapped, split, or had its protection changed via mprotect()). */
int nvmm_gpa_map(struct nvmm_machine *, uintptr_t, gpaddr_t, size_t, int);
int nvmm_gpa_unmap(struct nvmm_machine *, uintptr_t, gpaddr_t, size_t);
int nvmm_hva_map(struct nvmm_machine *, uintptr_t, size_t);
int nvmm_hva_attach(struct nvmm_machine *, uintptr_t, size_t);
/* Note: nvmm_hva_unmap() on an attached slice drops host HVA tracking;
 * call nvmm_gpa_unmap() first to revoke existing guest GPA access. */
int nvmm_hva_unmap(struct nvmm_machine *, uintptr_t, size_t);

int nvmm_gva_to_gpa(struct nvmm_machine *, struct nvmm_vcpu *, gvaddr_t,
    gpaddr_t *, nvmm_prot_t *);
int nvmm_gpa_to_hva(struct nvmm_machine *, gpaddr_t, uintptr_t *,
    nvmm_prot_t *);

int nvmm_assist_io(struct nvmm_machine *, struct nvmm_vcpu *);
int nvmm_assist_mem(struct nvmm_machine *, struct nvmm_vcpu *);

int nvmm_ctl(int, void *, size_t);

int nvmm_vcpu_dump(struct nvmm_machine *, struct nvmm_vcpu *);

int nvmm_vlapic_read(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu,
    uint64_t reg, uint64_t *val);
int nvmm_vlapic_write(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu,
    uint64_t reg, uint64_t val);
int nvmm_vlapic_msi(struct nvmm_machine *mach, uint64_t addr, uint32_t data);
int nvmm_vioapic_read(struct nvmm_machine *mach, uint32_t reg, uint64_t *val);
int nvmm_vioapic_write(struct nvmm_machine *mach, uint32_t reg, uint64_t val);
int nvmm_vpic_read(struct nvmm_machine *mach, uint32_t port, uint8_t *val);
int nvmm_vpic_write(struct nvmm_machine *mach, uint32_t port, uint8_t val);
int nvmm_vioapic_set_irq(struct nvmm_machine *mach, int irq, bool level);
int nvmm_vpic_set_irq(struct nvmm_machine *mach, int irq, bool level);
/* Intel VT-d IOMMU & VFIO-lite PCIe Passthrough */
int nvmm_iommu_info(struct nvmm_ioc_iommu_info *info);
/* Report the IOMMU kind without reading or acknowledging fault records. */
int nvmm_iommu_capability(uint32_t *kind);
/* Advisory eligibility check; does not reserve or program the endpoint. */
int nvmm_pci_check(uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func);
int nvmm_pci_attach(struct nvmm_machine *mach, uint16_t segment,
    uint8_t bus, uint8_t dev, uint8_t func,
    struct nvmm_ioc_pci_attach *out_info);
int nvmm_pci_detach(struct nvmm_machine *mach, uint32_t pt_handle);
int nvmm_pci_config_read(struct nvmm_machine *mach, uint32_t pt_handle,
    uint16_t offset, uint8_t size, uint32_t *val);
int nvmm_pci_config_write(struct nvmm_machine *mach, uint32_t pt_handle,
    uint16_t offset, uint8_t size, uint32_t val);
int nvmm_pci_reset(struct nvmm_machine *mach, uint32_t pt_handle);
int nvmm_pci_msi_map(struct nvmm_machine *mach, uint32_t pt_handle,
    uint32_t vector_index, bool use_msix, uint64_t guest_msi_addr,
    uint32_t guest_msi_data);
int nvmm_pci_msi_unmap(struct nvmm_machine *mach, uint32_t pt_handle);
int nvmm_pci_set_kdl_fb(struct nvmm_machine *mach, uint32_t pt_handle,
    bool enable, uint32_t bar_index, uint64_t bar_offset,
    uint32_t width, uint32_t height, uint32_t stride, uint32_t depth);
int nvmm_gpa_map_mmio(struct nvmm_machine *mach, uint32_t pt_handle,
    gpaddr_t gpa, uint64_t hpa, uint64_t size, uint32_t memtype);
int nvmm_gpa_unmap_mmio(struct nvmm_machine *mach, gpaddr_t gpa, uint64_t size);
int nvmm_iommu_map(struct nvmm_machine *mach, uintptr_t hva, gpaddr_t gpa,
    size_t size, uint32_t flags);
int nvmm_iommu_unmap(struct nvmm_machine *mach, gpaddr_t gpa, size_t size);

#endif /* _LIBNVMM_H_ */
