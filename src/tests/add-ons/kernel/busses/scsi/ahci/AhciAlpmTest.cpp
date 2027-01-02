/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "ahci_alpm_logic.h"

#include <stdio.h>
#include <string.h>


static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)

#define RUN_TEST(fn) \
	do { \
		sTests++; \
		fn(); \
	} while (0)


static void
test_alpm_full_support_and_devslp_gating()
{
	const uint32_t cap = AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT
		| AHCI_CAP_SSC_BIT;
	ahci_alpm_config cfg;

	// Default (allowDipm=false, allowAlpe=false): both off until opted in
	CHECK(!ahci_compute_alpm_config(cap, true, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, false, false, &cfg));
	CHECK(!cfg.supported);
	CHECK(!cfg.enable_dipm);
	CHECK(!cfg.enable_alpe);

	// Opt-in DIPM only (allowDipm=true, allowAlpe=false): DIPM on, ALPE off
	CHECK(ahci_compute_alpm_config(cap, true, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, false, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.enable_dipm);
	CHECK(!cfg.enable_alpe);
	CHECK(cfg.sctl_ipm_restrictions == AHCI_SCTL_IPM_NODEVSLP_BIT);

	// Opt-in DIPM + ALPE (true, true) + AHCI >= 1.3.1 CAP2.SDS: DevSleep
	// restricted, Partial & Slumber allowed, DIPM + ALPE enabled
	CHECK(ahci_compute_alpm_config(cap, true, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.enable_dipm);
	CHECK(cfg.enable_alpe);
	CHECK(cfg.sctl_ipm_restrictions == AHCI_SCTL_IPM_NODEVSLP_BIT);

	// Pre-1.3.1 HBA (no DevSleep): must NOT set reserved NODEVSLP bit
	CHECK(ahci_compute_alpm_config(cap, false, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true, &cfg));
	CHECK(cfg.supported);
	CHECK(cfg.sctl_ipm_restrictions == 0u);
}


static void
test_alpm_partial_slumber_hipm_dipm_combinations()
{
	ahci_alpm_config cfg;

	// AHCI 1.3.1 §8.3.1.4: PSC only (no SSC) -> DIPM must stay off;
	// without HIPM, nothing is enabled
	CHECK(!ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT, true,
		0, false, 0x0002, AHCI_ATA_SATA_DIPM_BIT, true, true, &cfg));

	// PSC only (no SSC) + HIPM + DIPM with allowAlpe=true -> ALPE only
	CHECK(ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT, true,
		0, false, AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true,
		&cfg));
	CHECK(cfg.supported);
	CHECK(!cfg.enable_dipm);
	CHECK(cfg.enable_alpe);
	CHECK((cfg.sctl_ipm_restrictions & AHCI_SCTL_IPM_NOSLUM_BIT) != 0);
	CHECK((cfg.sctl_ipm_restrictions & AHCI_SCTL_IPM_NOPART_BIT) == 0);

	// AHCI 1.3.1 §8.3.1.4: SSC only (no PSC) -> DIPM off and ALPE off
	CHECK(!ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_SSC_BIT, false,
		0, false, AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true,
		&cfg));

	// HIPM only (no DIPM) with SALP + PSC: skipped when allowAlpe=false,
	// ALPE enabled when allowAlpe=true
	CHECK(!ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT, false,
		0, false, AHCI_ATA_SATA_HIPM_BIT, 0x0000, true, false, &cfg));
	CHECK(ahci_compute_alpm_config(AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT, false,
		0, false, AHCI_ATA_SATA_HIPM_BIT, 0x0000, true, true, &cfg));
	CHECK(cfg.supported);
	CHECK(!cfg.enable_dipm);
	CHECK(cfg.enable_alpe);

	// Missing SALP + PSC + SSC + HIPM + DIPM: DIPM enabled, ALPE disabled
	CHECK(ahci_compute_alpm_config(AHCI_CAP_PSC_BIT | AHCI_CAP_SSC_BIT, false,
		0, false, AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true,
		&cfg));
	CHECK(cfg.supported);
	CHECK(cfg.enable_dipm);
	CHECK(!cfg.enable_alpe);
}


static void
test_alpm_rejections()
{
	const uint32_t fullCap = AHCI_CAP_SALP_BIT | AHCI_CAP_PSC_BIT
		| AHCI_CAP_SSC_BIT;
	ahci_alpm_config cfg;

	// ATAPI optical drive -> skip ALPM
	CHECK(!ahci_compute_alpm_config(fullCap, true, 0, true,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true, &cfg));

	// Hot-plug / external / cold-presence / mechanical-presence / port-multiplier
	const uint32_t excludedFlags[] = {
		AHCI_PORT_CMD_HPCP_BIT,
		AHCI_PORT_CMD_ESP_BIT,
		AHCI_PORT_CMD_CPD_BIT,
		AHCI_PORT_CMD_MPSP_BIT,
		AHCI_PORT_CMD_PMA_BIT
	};
	for (size_t i = 0; i < sizeof(excludedFlags) / sizeof(excludedFlags[0]);
			i++) {
		CHECK(!ahci_compute_alpm_config(fullCap, true, excludedFlags[i], false,
			AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true, &cfg));
	}

	// HBA has neither PSC nor SSC -> skip ALPM
	CHECK(!ahci_compute_alpm_config(AHCI_CAP_SALP_BIT, false, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true, &cfg));

	// Invalid IDENTIFY words (0x0000 or 0xFFFF) -> skip ALPM
	CHECK(!ahci_compute_alpm_config(fullCap, false, 0, false, 0x0000, 0x0000,
		true, true, &cfg));
	CHECK(!ahci_compute_alpm_config(fullCap, false, 0, false, 0xFFFF, 0xFFFF,
		true, true, &cfg));

	// NULL output
	CHECK(!ahci_compute_alpm_config(fullCap, false, 0, false,
		AHCI_ATA_SATA_HIPM_BIT, AHCI_ATA_SATA_DIPM_BIT, true, true, NULL));
}


static void
test_alpm_interrupt_error_mask()
{
	const uint32_t kDhrs = 1u << 0;
	const uint32_t kPc = 1u << 6;
	const uint32_t kPrc = 1u << 22;
	const uint32_t kTfe = 1u << 30;
	const uint32_t kHbf = 1u << 29;
	const uint32_t kBaseError = kTfe | kHbf | kPrc | kPc;
	const uint32_t kPmChange = kPrc | kPc;

	// With ALPM off, PRC/PC remain in the error mask.
	uint32_t maskOff = ahci_interrupt_error_mask(false, kBaseError, kPmChange);
	CHECK((maskOff & kPrc) != 0);
	CHECK((maskOff & kPc) != 0);
	CHECK(((kDhrs | kPrc) & maskOff) != 0);

	// With ALPM active, a command completion accompanied by PRC/PC wake status
	// must NOT trip the error handler, while real errors (TFE/HBF) still do.
	uint32_t maskOn = ahci_interrupt_error_mask(true, kBaseError, kPmChange);
	CHECK((maskOn & kPrc) == 0);
	CHECK((maskOn & kPc) == 0);
	CHECK(((kDhrs | kPrc | kPc) & maskOn) == 0);
	CHECK(((kDhrs | kPrc | kTfe) & maskOn) == kTfe);
	CHECK(((kHbf) & maskOn) == kHbf);
}


int
main()
{
	RUN_TEST(test_alpm_full_support_and_devslp_gating);
	RUN_TEST(test_alpm_partial_slumber_hipm_dipm_combinations);
	RUN_TEST(test_alpm_rejections);
	RUN_TEST(test_alpm_interrupt_error_mask);

	printf("AhciAlpmTest: %d tests run, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
