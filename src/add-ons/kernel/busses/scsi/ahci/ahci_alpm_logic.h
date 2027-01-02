/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _AHCI_ALPM_LOGIC_H
#define _AHCI_ALPM_LOGIC_H


#ifndef __cplusplus
#include <stdbool.h>
#endif
#include <stdint.h>


enum {
	AHCI_CAP_PSC_BIT			= 1u << 13,
	AHCI_CAP_SSC_BIT			= 1u << 14,
	AHCI_CAP_SALP_BIT			= 1u << 26,

	AHCI_PORT_CMD_PMA_BIT		= 1u << 17,
	AHCI_PORT_CMD_HPCP_BIT		= 1u << 18,
	AHCI_PORT_CMD_MPSP_BIT		= 1u << 19,
	AHCI_PORT_CMD_CPD_BIT		= 1u << 20,
	AHCI_PORT_CMD_ESP_BIT		= 1u << 21,
	AHCI_PORT_CMD_ALPE_BIT		= 1u << 26,
	AHCI_PORT_CMD_ASP_BIT		= 1u << 27,

	AHCI_SCTL_IPM_NOPART_BIT	= 0x00000100u,
	AHCI_SCTL_IPM_NOSLUM_BIT	= 0x00000200u,
	AHCI_SCTL_IPM_NODEVSLP_BIT	= 0x00000400u,

	// ATA IDENTIFY word 76 bit 9 (HIPM) and word 78 bit 3 (DIPM)
	AHCI_ATA_SATA_HIPM_BIT		= 1u << 9,
	AHCI_ATA_SATA_DIPM_BIT		= 1u << 3
};


typedef struct ahci_alpm_config {
	bool		supported;
	bool		enable_dipm;
	bool		enable_alpe;
	uint32_t	sctl_ipm_restrictions;
} ahci_alpm_config;


bool	ahci_compute_alpm_config(uint32_t hbaCap, bool supportsDevSlp,
			uint32_t portCmd, bool isAtapi, uint16_t sataCapWord76,
			uint16_t sataFeatWord78, bool allowDipm, bool allowAlpe,
			ahci_alpm_config* out);

uint32_t ahci_interrupt_error_mask(bool alpmActive, uint32_t baseErrorMask,
			uint32_t linkChangeMask);


#endif // _AHCI_ALPM_LOGIC_H
