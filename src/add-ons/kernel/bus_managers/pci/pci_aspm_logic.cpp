/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure PCIe ASPM L1 and Clock Power Management (CLKPM) link negotiation
 * per PCIe Base Specification §5.4.1.2. Safe in kernel context and
 * unit-testable on the host.
 */


#include "pci_aspm_logic.h"

#include <stddef.h>


uint16_t
pci_aspm_apply_parent_ctl(uint16_t parentLnkCtl, bool enableL1, bool allowL0s)
{
	if (!enableL1)
		return parentLnkCtl;
	uint16_t preserveL0s = (allowL0s
		&& (parentLnkCtl & PCIE_LNKCTL_ASPM_L0S) != 0)
		? (uint16_t)PCIE_LNKCTL_ASPM_L0S : (uint16_t)0u;
	return (uint16_t)((parentLnkCtl & ~PCIE_LNKCTL_ASPM_MASK)
		| preserveL0s | PCIE_LNKCTL_ASPM_L1_BIT);
}


uint16_t
pci_aspm_apply_child_ctl(uint16_t childLnkCtl, bool enableL1, bool allowL0s,
	bool enableClkpm)
{
	uint16_t result = childLnkCtl;
	if (enableL1) {
		uint16_t preserveL0s = (allowL0s
			&& (childLnkCtl & PCIE_LNKCTL_ASPM_L0S) != 0)
			? (uint16_t)PCIE_LNKCTL_ASPM_L0S : (uint16_t)0u;
		result = (uint16_t)((result & ~PCIE_LNKCTL_ASPM_MASK)
			| preserveL0s | PCIE_LNKCTL_ASPM_L1_BIT);
	}
	if (enableClkpm)
		result = (uint16_t)(result | PCIE_LNKCTL_CLKPM_BIT);
	return result;
}


bool
pci_aspm_device_has_quirk(uint16_t vendorId, uint16_t deviceId)
{
	// Known devices that fail or lose completions with ASPM active.
	static const struct {
		uint16_t vendor;
		uint16_t device;
	} kNoAspmQuirks[] = {
		{ 0x1c5cu, 0x1285u },	// SK hynix PC300 NVMe (matches nvme_quirks.c)
	};

	for (size_t i = 0; i < sizeof(kNoAspmQuirks) / sizeof(kNoAspmQuirks[0]);
		i++) {
		if (kNoAspmQuirks[i].vendor == vendorId
			&& kNoAspmQuirks[i].device == deviceId) {
			return true;
		}
	}
	return false;
}


bool
pci_aspm_compute_link(uint16_t parentPcieCaps, uint32_t parentLnkCap,
	uint16_t parentLnkCtl, uint16_t childPcieCaps, uint32_t childDevCap,
	uint32_t childLnkCap, uint16_t childLnkCtl, bool allowL1,
	pci_aspm_link_plan* out)
{
	if (out == NULL)
		return false;

	out->enable_l1 = false;
	out->enable_clkpm = false;
	out->supports_l0s = false;
	out->parent_lnkctl = parentLnkCtl;
	out->child_lnkctl = childLnkCtl;

	// Guard against all-1s reads from hot-unplugged or broken devices.
	if (parentPcieCaps == 0xFFFFu || childPcieCaps == 0xFFFFu
		|| parentLnkCap == 0xFFFFFFFFu || childLnkCap == 0xFFFFFFFFu
		|| childDevCap == 0xFFFFFFFFu
		|| parentLnkCtl == 0xFFFFu || childLnkCtl == 0xFFFFu) {
		return false;
	}

	// Restrict to single-hop Root Port -> Endpoint links so multi-hop switch
	// exit latencies cannot violate downstream endpoint tolerances.
	uint8_t parentType = (uint8_t)((parentPcieCaps >> 4) & 0x0Fu);
	uint8_t childType = (uint8_t)((childPcieCaps >> 4) & 0x0Fu);
	if (parentType != PCIE_PORT_ROOT
		|| (childType != PCIE_PORT_ENDPOINT
			&& childType != PCIE_PORT_LEGACY_EP)) {
		return false;
	}

	uint8_t parentAspm = (uint8_t)((parentLnkCap >> 10) & 0x3u);
	uint8_t childAspm = (uint8_t)((childLnkCap >> 10) & 0x3u);
	bool bothSupportL0s = (parentAspm & PCIE_ASPM_L0S_BIT) != 0
		&& (childAspm & PCIE_ASPM_L0S_BIT) != 0;
	bool bothSupportL1 = (parentAspm & PCIE_ASPM_L1_BIT) != 0
		&& (childAspm & PCIE_ASPM_L1_BIT) != 0;

	// Require Common Clock Configuration on both sides so advertised L1 exit
	// latencies apply cleanly, and Role-Based Error Reporting (DEVCAP bit 15)
	// on the endpoint so pre-PCIe 1.1 devices (often broken under ASPM) are
	// left untouched.
	bool commonClock = (parentLnkCtl & PCIE_LNKCTL_CCC_BIT) != 0
		&& (childLnkCtl & PCIE_LNKCTL_CCC_BIT) != 0;
	bool hasRber = (childDevCap & PCIE_DEVCAP_RBER_BIT) != 0;

	bool enableL1 = allowL1 && bothSupportL1 && commonClock && hasRber;
	if (enableL1) {
		uint8_t parentL1Exit = (uint8_t)((parentLnkCap >> 15) & 0x7u);
		uint8_t childL1Exit = (uint8_t)((childLnkCap >> 15) & 0x7u);
		uint8_t linkL1Exit = parentL1Exit > childL1Exit
			? parentL1Exit : childL1Exit;
		uint8_t acceptLat = (uint8_t)((childDevCap >> 9) & 0x7u);
		if (linkL1Exit > acceptLat)
			enableL1 = false;
	}

	bool enableClkpm = (childLnkCap & PCIE_LNKCAP_CLKPM_BIT) != 0;

	if (!enableL1 && !enableClkpm)
		return false;

	out->enable_l1 = enableL1;
	out->enable_clkpm = enableClkpm;
	out->supports_l0s = bothSupportL0s;
	out->parent_lnkctl = pci_aspm_apply_parent_ctl(parentLnkCtl, enableL1,
		bothSupportL0s);
	out->child_lnkctl = pci_aspm_apply_child_ctl(childLnkCtl, enableL1,
		bothSupportL0s, enableClkpm);

	return true;
}
