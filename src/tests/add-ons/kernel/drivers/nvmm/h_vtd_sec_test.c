/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Defensive security regression tests for NVMM IOMMU pure-logic parsers:
 *   - SEC-14 (NVMM-06): Intel VT-d DMAR multi-hop / sub-hierarchy scope bypass
 *                       and silent DRHD/RMRR/scope truncation
 *
 * Uniform test protocol:
 *   --only SEC-XX           Run only the specified finding ID
 *   --strict                Exit non-zero if any finding is REPRODUCED
 *   --audit                 Report all findings and exit 0 (default)
 *   --include-panic-repro   Accepted for CLI uniformity (no panics here)
 *   --mode <A1|A2|A3|C>     Override MODE label in machine-readable output
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmm_vtd_logic.h"

enum sec_status {
	SEC_HARDENED = 0,
	SEC_REPRODUCED = 1,
	SEC_NOT_REPRODUCED = 2,
};

struct run_opts {
	const char *only;
	const char *mode;
	bool strict;
	bool include_panic_repro;
	int reproduced_count;
	int hardened_count;
	int not_reproduced_count;
};

static const char *
status_str(enum sec_status st)
{
	switch (st) {
	case SEC_REPRODUCED:
		return "REPRODUCED";
	case SEC_HARDENED:
		return "HARDENED";
	case SEC_NOT_REPRODUCED:
	default:
		return "NOT_REPRODUCED";
	}
}

static void
emit_result(struct run_opts *opts, const char *id, enum sec_status st,
	const char *detail)
{
	if (st == SEC_REPRODUCED)
		opts->reproduced_count++;
	else if (st == SEC_HARDENED)
		opts->hardened_count++;
	else
		opts->not_reproduced_count++;

	printf("%s | STATUS=%s | MODE=%s | DETAIL=%s\n",
		id, status_str(st), opts->mode, detail);
	fflush(stdout);
}

static bool
should_run(const struct run_opts *opts, const char *id)
{
	return opts->only == NULL || strcmp(opts->only, id) == 0;
}

static void
put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void
put64(uint8_t *p, uint64_t v)
{
	put32(p, (uint32_t)(v & 0xFFFFFFFFULL));
	put32(p + 4, (uint32_t)(v >> 32));
}

static void
finalize_acpi(uint8_t *tbl, size_t len)
{
	put32(tbl + 4, (uint32_t)len);
	tbl[9] = 0;
	uint8_t sum = 0;
	for (size_t i = 0; i < len; i++)
		sum = (uint8_t)(sum + tbl[i]);
	tbl[9] = (uint8_t)(0U - sum);
}

/* -------------------------------------------------------------------------- */
/* SEC-14 (NVMM-06): Intel VT-d DMAR Multi-Hop / Sub-Hierarchy & Truncation   */
/* -------------------------------------------------------------------------- */

static void
test_sec_14(struct run_opts *opts)
{
	/* Case A: 2-hop PCI endpoint scope on DRHD 0 + INCLUDE_PCI_ALL on DRHD 1,
	 * plus a 2-hop RMRR and a PCI_SUBHIER RMRR. */
	uint8_t dmar[512];
	memset(dmar, 0, sizeof(dmar));
	memcpy(dmar, "DMAR", 4);
	dmar[36] = 38; /* HAW = 39 bits */
	dmar[37] = 0;
	size_t off = 48;

	/* DRHD 0: 2-hop endpoint behind root port 00:01.0 -> 01:00.0 + SUBHIER 00:01.0 */
	put16(dmar + off + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar + off + 2, 16 + 10 + 8);
	dmar[off + 4] = 0;
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0xFED90000ULL);
	/* Scope 0: 2-hop endpoint (start_bus=0, hop0=01.0, hop1=00.0) */
	dmar[off + 16 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	dmar[off + 16 + 1] = 10;
	dmar[off + 16 + 5] = 0;
	dmar[off + 16 + 6] = 1;
	dmar[off + 16 + 7] = 0;
	dmar[off + 16 + 8] = 0;
	dmar[off + 16 + 9] = 0;
	/* Scope 1: PCI sub-hierarchy (start_bus=0, bridge=01.0) */
	dmar[off + 26 + 0] = VTD_SCOPE_PCI_SUBHIER;
	dmar[off + 26 + 1] = 8;
	dmar[off + 26 + 5] = 0;
	dmar[off + 26 + 6] = 1;
	dmar[off + 26 + 7] = 0;
	off += 34;

	/* DRHD 1: INCLUDE_PCI_ALL fallback */
	put16(dmar + off + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar + off + 2, 16);
	dmar[off + 4] = VTD_DRHD_INCLUDE_ALL;
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0xFED91000ULL);
	off += 16;

	/* RMRR 0: 2-hop endpoint scope (00:01.0 -> 01:00.0) */
	put16(dmar + off + 0, VTD_DMAR_TYPE_RMRR);
	put16(dmar + off + 2, 24 + 10);
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0x7B000000ULL);
	put64(dmar + off + 16, 0x7BFFFFFFULL);
	dmar[off + 24 + 0] = VTD_SCOPE_PCI_ENDPOINT;
	dmar[off + 24 + 1] = 10;
	dmar[off + 24 + 5] = 0;
	dmar[off + 24 + 6] = 1;
	dmar[off + 24 + 7] = 0;
	dmar[off + 24 + 8] = 0;
	dmar[off + 24 + 9] = 0;
	off += 34;

	/* RMRR 1: PCI sub-hierarchy scope (00:01.0) */
	put16(dmar + off + 0, VTD_DMAR_TYPE_RMRR);
	put16(dmar + off + 2, 24 + 8);
	put16(dmar + off + 6, 0);
	put64(dmar + off + 8, 0x7C000000ULL);
	put64(dmar + off + 16, 0x7CFFFFFFULL);
	dmar[off + 24 + 0] = VTD_SCOPE_PCI_SUBHIER;
	dmar[off + 24 + 1] = 8;
	dmar[off + 24 + 5] = 0;
	dmar[off + 24 + 6] = 1;
	dmar[off + 24 + 7] = 0;
	off += 32;

	finalize_acpi(dmar, off);

	struct vtd_dmar_info info;
	int rc_a = vtd_parse_dmar(dmar, off, &info);
	int drhd_for_gpu = (rc_a == 0)
		? vtd_find_drhd_for_device(&info, 0, 1, 0, 0) : -99;
	bool rmrr_for_gpu = (rc_a == 0)
		? vtd_device_has_rmrr(&info, 0, 1, 0, 0) : false;
	bool rmrr_for_rp = (rc_a == 0)
		? vtd_device_has_rmrr(&info, 0, 0, 1, 0) : false;

	/* Case B: RMRR table overflow (VTD_DMAR_MAX_RMRR + 1 = 17 entries) */
	uint8_t dmar_rmrr_ovf[1024];
	memset(dmar_rmrr_ovf, 0, sizeof(dmar_rmrr_ovf));
	memcpy(dmar_rmrr_ovf, "DMAR", 4);
	dmar_rmrr_ovf[36] = 38;
	size_t o2 = 48;
	put16(dmar_rmrr_ovf + o2 + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar_rmrr_ovf + o2 + 2, 16);
	dmar_rmrr_ovf[o2 + 4] = VTD_DRHD_INCLUDE_ALL;
	put64(dmar_rmrr_ovf + o2 + 8, 0xFED90000ULL);
	o2 += 16;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_RMRR + 1U; i++) {
		put16(dmar_rmrr_ovf + o2 + 0, VTD_DMAR_TYPE_RMRR);
		put16(dmar_rmrr_ovf + o2 + 2, 32);
		put16(dmar_rmrr_ovf + o2 + 6, 0);
		put64(dmar_rmrr_ovf + o2 + 8, 0x70000000ULL + (uint64_t)i * 0x100000ULL);
		put64(dmar_rmrr_ovf + o2 + 16, 0x7000FFFFULL + (uint64_t)i * 0x100000ULL);
		dmar_rmrr_ovf[o2 + 24 + 0] = VTD_SCOPE_PCI_ENDPOINT;
		dmar_rmrr_ovf[o2 + 24 + 1] = 8;
		dmar_rmrr_ovf[o2 + 24 + 5] = 0;
		dmar_rmrr_ovf[o2 + 24 + 6] = (uint8_t)(i + 1U);
		dmar_rmrr_ovf[o2 + 24 + 7] = 0;
		o2 += 32;
	}
	finalize_acpi(dmar_rmrr_ovf, o2);
	struct vtd_dmar_info info_rmrr;
	int rc_rmrr_ovf = vtd_parse_dmar(dmar_rmrr_ovf, o2, &info_rmrr);
	bool rmrr17_seen = (rc_rmrr_ovf == 0)
		? vtd_device_has_rmrr(&info_rmrr, 0, 0,
			(uint8_t)(VTD_DMAR_MAX_RMRR + 1U), 0)
		: false;

	/* Case C: Scope overflow (VTD_DMAR_MAX_SCOPES + 1 = 33 scopes on DRHD 0) */
	uint8_t dmar_sc_ovf[512];
	memset(dmar_sc_ovf, 0, sizeof(dmar_sc_ovf));
	memcpy(dmar_sc_ovf, "DMAR", 4);
	dmar_sc_ovf[36] = 38;
	size_t o3 = 48;
	uint16_t drhd_len = (uint16_t)(16U + (VTD_DMAR_MAX_SCOPES + 1U) * 8U);
	put16(dmar_sc_ovf + o3 + 0, VTD_DMAR_TYPE_DRHD);
	put16(dmar_sc_ovf + o3 + 2, drhd_len);
	dmar_sc_ovf[o3 + 4] = 0;
	put64(dmar_sc_ovf + o3 + 8, 0xFED90000ULL);
	size_t soff = o3 + 16;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_SCOPES + 1U; i++) {
		dmar_sc_ovf[soff + 0] = VTD_SCOPE_PCI_ENDPOINT;
		dmar_sc_ovf[soff + 1] = 8;
		dmar_sc_ovf[soff + 5] = (uint8_t)(i / 8U);
		dmar_sc_ovf[soff + 6] = (uint8_t)(i % 8U);
		dmar_sc_ovf[soff + 7] = 0;
		soff += 8;
	}
	o3 += drhd_len;
	finalize_acpi(dmar_sc_ovf, o3);
	struct vtd_dmar_info info_sc;
	int rc_sc_ovf = vtd_parse_dmar(dmar_sc_ovf, o3, &info_sc);

	/* Case D: DRHD overflow (VTD_DMAR_MAX_DRHD + 1 = 9 DRHDs) */
	uint8_t dmar_drhd_ovf[512];
	memset(dmar_drhd_ovf, 0, sizeof(dmar_drhd_ovf));
	memcpy(dmar_drhd_ovf, "DMAR", 4);
	dmar_drhd_ovf[36] = 38;
	size_t o4 = 48;
	for (uint32_t i = 0; i < VTD_DMAR_MAX_DRHD + 1U; i++) {
		put16(dmar_drhd_ovf + o4 + 0, VTD_DMAR_TYPE_DRHD);
		put16(dmar_drhd_ovf + o4 + 2, 16);
		dmar_drhd_ovf[o4 + 4] = (i == 0) ? VTD_DRHD_INCLUDE_ALL : 0;
		put64(dmar_drhd_ovf + o4 + 8, 0xFED90000ULL + (uint64_t)i * 0x1000ULL);
		o4 += 16;
	}
	finalize_acpi(dmar_drhd_ovf, o4);
	struct vtd_dmar_info info_drhd;
	int rc_drhd_ovf = vtd_parse_dmar(dmar_drhd_ovf, o4, &info_drhd);

	bool multi_hop_bypass = (rc_a == 0 && (drhd_for_gpu == 1 || !rmrr_for_gpu));
	bool trunc_rmrr = (rc_rmrr_ovf == 0 && !rmrr17_seen);
	bool trunc_scopes = (rc_sc_ovf == 0
		&& info_sc.drhds[0].scope_count == VTD_DMAR_MAX_SCOPES);
	bool trunc_drhd = (rc_drhd_ovf == 0
		&& info_drhd.drhd_count == VTD_DMAR_MAX_DRHD);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"2hop_parse=%d drhd_for_01:00.0=%d(expect_0_or_err) "
		"rmrr_01:00.0=%d rmrr_00:01.0=%d "
		"rmrr17_parse=%d(count=%u,seen17=%d) "
		"scope33_parse=%d(count=%u) drhd9_parse=%d(count=%u)",
		rc_a, drhd_for_gpu, (int)rmrr_for_gpu, (int)rmrr_for_rp,
		rc_rmrr_ovf, (rc_rmrr_ovf == 0) ? info_rmrr.rmrr_count : 0U,
		(int)rmrr17_seen,
		rc_sc_ovf, (rc_sc_ovf == 0) ? info_sc.drhds[0].scope_count : 0U,
		rc_drhd_ovf, (rc_drhd_ovf == 0) ? info_drhd.drhd_count : 0U);

	if (multi_hop_bypass || trunc_rmrr || trunc_scopes || trunc_drhd)
		emit_result(opts, "SEC-14", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-14", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */

int
main(int argc, char **argv)
{
	struct run_opts opts;
	memset(&opts, 0, sizeof(opts));
#ifdef __HAIKU__
	opts.mode = "A1";
#else
	opts.mode = "C";
#endif

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
			opts.only = argv[++i];
		} else if (strcmp(argv[i], "--strict") == 0) {
			opts.strict = true;
		} else if (strcmp(argv[i], "--audit") == 0) {
			opts.strict = false;
		} else if (strcmp(argv[i], "--include-panic-repro") == 0) {
			opts.include_panic_repro = true;
		} else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			opts.mode = argv[++i];
		} else {
			fprintf(stderr, "usage: %s [--only SEC-XX] [--strict|--audit] "
				"[--include-panic-repro] [--mode A1|A2|A3|C]\n", argv[0]);
			return 2;
		}
	}

	if (should_run(&opts, "SEC-14"))
		test_sec_14(&opts);

	if (opts.strict && opts.reproduced_count > 0)
		return 1;
	return 0;
}
