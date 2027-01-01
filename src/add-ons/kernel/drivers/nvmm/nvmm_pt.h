/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _NVMM_PT_H_
#define _NVMM_PT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nvmm.h"
#include "nvmm_ioctl.h"
#include "nvmm_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct nvmm_vtd_domain;
struct nvmm_amdvi_domain;
struct nvmm_pt_state;

/* Intel VT-d / unified IOMMU subsystem hooks (nvmm_vtd.cpp) */
int nvmm_vtd_init(void);
void nvmm_vtd_fini(void);
int nvmm_vtd_suspend(void);
int nvmm_vtd_resume(void);
void nvmm_vtd_quiesce_all(void);
void nvmm_vtd_get_info(struct nvmm_ioc_iommu_info *info);
uint32_t nvmm_vtd_get_kind(void);

struct nvmm_vtd_domain *nvmm_vtd_domain_create(uint16_t domain_id);
void nvmm_vtd_domain_destroy(struct nvmm_vtd_domain *domain);

int nvmm_vtd_domain_map_page(struct nvmm_vtd_domain *domain,
	gpaddr_t gpa, paddr_t hpa, bool read_ok, bool write_ok);
int nvmm_vtd_domain_unmap_page(struct nvmm_vtd_domain *domain, gpaddr_t gpa);
int nvmm_vtd_domain_flush(struct nvmm_vtd_domain *domain);

#define NVMM_VTD_ATTACH_IGD_RMRR_OK	(1U << 0)

/* Called under the IOMMU lock only after validating the requester and
 * preparing translation resources. A failed callback must not change the
 * endpoint. On success it must stop host DMA before we install translation. */
typedef int (*nvmm_iommu_quiesce_func)(void *cookie);

int nvmm_vtd_check_device(uint16_t segment, uint8_t bus, uint8_t dev,
	uint8_t func, uint32_t flags);
int nvmm_vtd_attach_device(struct nvmm_vtd_domain *domain,
	uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func, uint32_t flags,
	nvmm_iommu_quiesce_func quiesce, void *cookie, bool *uncertain);
int nvmm_vtd_detach_device(struct nvmm_vtd_domain *domain,
	uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func);

/* AMD-Vi (IVRS) IOMMU subsystem hooks (nvmm_amdvi.cpp) */
int nvmm_amdvi_init(void);
void nvmm_amdvi_fini(void);
void nvmm_amdvi_quiesce_all(void);
bool nvmm_amdvi_is_available(void);
void nvmm_amdvi_get_info(struct nvmm_ioc_iommu_info *info);

struct nvmm_amdvi_domain *nvmm_amdvi_domain_create(uint16_t domain_id);
void nvmm_amdvi_domain_destroy(struct nvmm_amdvi_domain *domain);

int nvmm_amdvi_domain_map_page(struct nvmm_amdvi_domain *domain,
	gpaddr_t gpa, paddr_t hpa, bool read_ok, bool write_ok);
int nvmm_amdvi_domain_unmap_page(struct nvmm_amdvi_domain *domain, gpaddr_t gpa);
int nvmm_amdvi_domain_flush(struct nvmm_amdvi_domain *domain);

int nvmm_amdvi_check_device(uint16_t segment, uint8_t bus, uint8_t dev,
	uint8_t func);
int nvmm_amdvi_attach_device(struct nvmm_amdvi_domain *domain,
	uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func,
	nvmm_iommu_quiesce_func quiesce, void *cookie, bool *uncertain);
int nvmm_amdvi_detach_device(struct nvmm_amdvi_domain *domain,
	uint16_t segment, uint8_t bus, uint8_t dev, uint8_t func);

/* Direct physical MMIO BAR mapping & crash-safe page pinning (nvmm_haiku.cpp) */
int os_vmspace_map_mmio(os_vmspace_t *vm, gpaddr_t gpa, paddr_t hpa,
	size_t size, uint32_t memtype);
void os_vmspace_unmap_mmio(os_vmspace_t *vm, gpaddr_t gpa, size_t size);
int os_vmspace_pin_pages(os_vmspace_t *vm, gpaddr_t gpa, size_t size,
	bool write_ok, void ***pages_out, paddr_t **hpas_out, size_t *count_out);
void os_vmspace_unpin_pages(void **pages, size_t page_count);
bool os_vmspace_verify_gpa_backing(os_vmspace_t *vm, gpaddr_t gpa, size_t size,
	os_vmobj_t *vmobj, size_t expected_off);

/* VFIO-lite PCIe passthrough hooks (nvmm_vfio.cpp) */
void nvmm_pt_machine_init(struct nvmm_machine *mach);
int nvmm_pt_machine_destroy(struct nvmm_machine *mach);
void nvmm_pt_begin_shutdown(void);
void nvmm_pt_machine_quiesce(struct nvmm_machine *mach);
int nvmm_pt_machine_suspend(struct nvmm_machine *mach);
void nvmm_pt_machine_resume(struct nvmm_machine *mach, bool vtd_ok);
bool nvmm_pt_machine_is_quarantined(struct nvmm_machine *mach);
bool nvmm_pt_dma_uncertain(void);
int os_nvmm_hold_driver(void);
void os_nvmm_release_driver(int fd);
bool nvmm_pt_hva_is_pinned(struct nvmm_machine *mach, uintptr_t hva, size_t size);
bool nvmm_pt_gpa_is_pinned(struct nvmm_machine *mach, gpaddr_t gpa, size_t size);
bool nvmm_pt_gpa_is_mmio(struct nvmm_machine *mach, gpaddr_t gpa, size_t size);

int nvmm_pt_pci_check(const struct nvmm_ioc_pci_check *args);
int nvmm_pt_pci_attach(struct nvmm_machine *mach,
	struct nvmm_ioc_pci_attach *args);
int nvmm_pt_pci_detach(struct nvmm_machine *mach,
	struct nvmm_ioc_pci_detach *args);
int nvmm_pt_pci_config(struct nvmm_machine *mach,
	struct nvmm_ioc_pci_config *args);
int nvmm_pt_pci_reset(struct nvmm_machine *mach,
	struct nvmm_ioc_pci_reset *args);
int nvmm_pt_pci_msi_map(struct nvmm_machine *mach,
	struct nvmm_ioc_pci_msi_map *args);
int nvmm_pt_pci_msi_unmap(struct nvmm_machine *mach,
	struct nvmm_ioc_pci_msi_unmap *args);
int nvmm_pt_gpa_map_mmio(struct nvmm_machine *mach,
	struct nvmm_ioc_gpa_map_mmio *args);
int nvmm_pt_gpa_unmap_mmio(struct nvmm_machine *mach,
	struct nvmm_ioc_gpa_unmap_mmio *args);
int nvmm_pt_iommu_map(struct nvmm_machine *mach,
	struct nvmm_ioc_iommu_map *args);
int nvmm_pt_iommu_unmap(struct nvmm_machine *mach,
	struct nvmm_ioc_iommu_unmap *args);
int nvmm_pt_pci_kdl_fb(struct nvmm_machine *mach,
	const struct nvmm_ioc_pci_kdl_fb *args);

#ifdef __cplusplus
}
#endif

#endif /* _NVMM_PT_H_ */
