/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure AHCI Aggressive Link Power Management (ALPM) and SATA DIPM policy
 * evaluation (med_power_with_dipm: DIPM + Partial, without aggressive
 * host-initiated Slumber). Safe in kernel context and unit-testable on host.
 */


#include "ahci_alpm_logic.h"

#include <stddef.h>


bool
ahci_compute_alpm_config(uint32_t hbaCap, bool supportsDevSlp,
	uint32_t portCmd, bool isAtapi, uint16_t sataCapWord76,
	uint16_t sataFeatWord78, bool allowDipm, bool allowAlpe,
	ahci_alpm_config* out)
{
	if (out == NULL)
		return false;

	uint32_t devSlpBit = supportsDevSlp
		? (uint32_t)AHCI_SCTL_IPM_NODEVSLP_BIT : 0u;
	out->supported = false;
	out->enable_dipm = false;
	out->enable_alpe = false;
	out->sctl_ipm_restrictions = AHCI_SCTL_IPM_NOPART_BIT
		| AHCI_SCTL_IPM_NOSLUM_BIT | devSlpBit;

	if ((!allowDipm && !allowAlpe) || isAtapi)
		return false;

	// Never enable ALPM on hot-plug, external SATA, cold-presence,
	// mechanical-presence, or port-multiplier ports.
	const uint32_t kExcludedPortMask = AHCI_PORT_CMD_PMA_BIT
		| AHCI_PORT_CMD_HPCP_BIT | AHCI_PORT_CMD_MPSP_BIT
		| AHCI_PORT_CMD_CPD_BIT | AHCI_PORT_CMD_ESP_BIT;
	if ((portCmd & kExcludedPortMask) != 0)
		return false;

	bool hasPartial = (hbaCap & AHCI_CAP_PSC_BIT) != 0;
	bool hasSlumber = (hbaCap & AHCI_CAP_SSC_BIT) != 0;
	if (!hasPartial && !hasSlumber)
		return false;

	bool word76Valid = sataCapWord76 != 0x0000u && sataCapWord76 != 0xFFFFu;
	bool word78Valid = sataFeatWord78 != 0x0000u && sataFeatWord78 != 0xFFFFu;

	bool driveHipm = word76Valid
		&& (sataCapWord76 & AHCI_ATA_SATA_HIPM_BIT) != 0;
	bool driveDipm = word78Valid
		&& (sataFeatWord78 & AHCI_ATA_SATA_DIPM_BIT) != 0;

	// Keep both DIPM and HBA-initiated ALPE (Partial, ASP=0) opt-in until
	// drive/controller quirks are tracked. Per AHCI 1.3.1 §8.3.1.4, keep
	// DIPM off unless both CAP.PSC and CAP.SSC are supported by the HBA.
	bool enableDipm = allowDipm && driveDipm && hasPartial && hasSlumber;
	bool enableAlpe = allowAlpe && driveHipm && hasPartial
		&& (hbaCap & AHCI_CAP_SALP_BIT) != 0;

	if (!enableDipm && !enableAlpe)
		return false;

	uint32_t restrictions = devSlpBit;
	if (!hasPartial)
		restrictions |= AHCI_SCTL_IPM_NOPART_BIT;
	if (!hasSlumber)
		restrictions |= AHCI_SCTL_IPM_NOSLUM_BIT;

	out->supported = true;
	out->enable_dipm = enableDipm;
	out->enable_alpe = enableAlpe;
	out->sctl_ipm_restrictions = restrictions;
	return true;
}


uint32_t
ahci_interrupt_error_mask(bool alpmActive, uint32_t baseErrorMask,
	uint32_t linkChangeMask)
{
	if (!alpmActive)
		return baseErrorMask;
	return baseErrorMask & ~linkChangeMask;
}
