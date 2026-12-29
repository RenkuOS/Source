/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _PCI_ASPM_LOGIC_H
#define _PCI_ASPM_LOGIC_H


#ifndef __cplusplus
#include <stdbool.h>
#endif
#include <stdint.h>


enum {
	PCIE_CAP_REG_FLAGS		= 0x02,
	PCIE_CAP_REG_DEVCAP		= 0x04,
	PCIE_CAP_REG_LNKCAP		= 0x0C,
	PCIE_CAP_REG_LNKCTL		= 0x10,
	PCIE_CAP_MAX_OFFSET		= 0xEC,

	PCIE_PORT_ENDPOINT		= 0x0,
	PCIE_PORT_LEGACY_EP		= 0x1,
	PCIE_PORT_ROOT			= 0x4,
	PCIE_PORT_UPSTREAM		= 0x5,
	PCIE_PORT_DOWNSTREAM	= 0x6,
	PCIE_PORT_PCI_BRIDGE	= 0x7,

	PCIE_ASPM_L0S_BIT		= 0x1u,
	PCIE_ASPM_L1_BIT		= 0x2u,

	PCIE_DEVCAP_RBER_BIT	= 1u << 15,
	PCIE_LNKCAP_CLKPM_BIT	= 1u << 18,
	PCIE_LNKCTL_ASPM_MASK	= 0x0003u,
	PCIE_LNKCTL_ASPM_L0S	= 0x0001u,
	PCIE_LNKCTL_ASPM_L1_BIT	= 0x0002u,
	PCIE_LNKCTL_CCC_BIT		= 0x0040u,
	PCIE_LNKCTL_CLKPM_BIT	= 0x0100u
};


typedef struct pci_aspm_link_plan {
	bool		enable_l1;
	bool		enable_clkpm;
	bool		supports_l0s;
	uint16_t	parent_lnkctl;
	uint16_t	child_lnkctl;
} pci_aspm_link_plan;


bool		pci_aspm_device_has_quirk(uint16_t vendorId, uint16_t deviceId);

uint16_t	pci_aspm_apply_parent_ctl(uint16_t parentLnkCtl, bool enableL1,
				bool allowL0s);
uint16_t	pci_aspm_apply_child_ctl(uint16_t childLnkCtl, bool enableL1,
				bool allowL0s, bool enableClkpm);

bool		pci_aspm_compute_link(uint16_t parentPcieCaps,
				uint32_t parentLnkCap, uint16_t parentLnkCtl,
				uint16_t childPcieCaps, uint32_t childDevCap,
				uint32_t childLnkCap, uint16_t childLnkCtl, bool allowL1,
				pci_aspm_link_plan* out);


#endif // _PCI_ASPM_LOGIC_H
