/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2027 RenkuOS Contributors
 * All rights reserved.
 *
 * Pure OS-independent S3 quiescing and PCI/MSI restore planning logic for NVMM.
 */

#ifndef _NVMM_S3_LOGIC_H_
#define _NVMM_S3_LOGIC_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NVMM_S3_PCI_MSI_CTRL_OFF	0x02U
#define NVMM_S3_PCI_MSI_ADDR_LO_OFF	0x04U
#define NVMM_S3_PCI_MSI_ADDR_HI_OFF	0x08U
#define NVMM_S3_PCI_MSI_DATA_32_OFF	0x08U
#define NVMM_S3_PCI_MSI_DATA_64_OFF	0x0CU
#define NVMM_S3_PCI_MSI_CTRL_ENABLE	0x0001U
#define NVMM_S3_PCI_MSI_CTRL_64BIT	0x0080U
#define NVMM_S3_PCI_CAP_MIN_OFF		0x40U
#define NVMM_S3_PCI_CFG_SPACE_SIZE	0x100U

struct nvmm_s3_msi_state {
	uint8_t cap_off;
	uint16_t ctrl;
	uint32_t addr_lo;
	uint32_t addr_hi;
	uint16_t data;
};

struct nvmm_s3_msi_write {
	uint8_t offset;
	uint8_t size;
	uint32_t value;
};

static inline int
nvmm_s3_can_quiesce(uint32_t running_vcpus, bool want_quiesced)
{
	if (want_quiesced && running_vcpus > 0)
		return EBUSY;
	return 0;
}

static inline bool
nvmm_s3_all_quiesced(uint64_t present_mask, uint64_t quiesced_mask)
{
	return (present_mask & ~quiesced_mask) == 0;
}

static inline bool
nvmm_s3_all_quiesced_words(const uint64_t *present, const uint64_t *quiesced,
	size_t nwords)
{
	if (nwords > 0 && (present == NULL || quiesced == NULL))
		return false;
	for (size_t i = 0; i < nwords; i++) {
		if (!nvmm_s3_all_quiesced(present[i], quiesced[i]))
			return false;
	}
	return true;
}

static inline bool
nvmm_s3_vcpu_run_allowed(bool s3_quiesced)
{
	return !s3_quiesced;
}

static inline bool
nvmm_s3_msi_cap_valid(uint8_t cap_off, bool is_64bit)
{
	size_t cap_len = is_64bit ? 14U : 10U;
	if (cap_off < NVMM_S3_PCI_CAP_MIN_OFF || (cap_off & 3U) != 0)
		return false;
	return (size_t)cap_off + cap_len <= NVMM_S3_PCI_CFG_SPACE_SIZE;
}

/*
 * Build ordered PCI MSI capability restore writes: disable MSI first (guards
 * against aborted suspend leaving MSI live), program Address (and high DWORD
 * for 64-bit MSI) and Data, then restore Control with the enable bit LAST.
 */
static inline size_t
nvmm_s3_build_msi_restore_ops(const struct nvmm_s3_msi_state *st,
	struct nvmm_s3_msi_write *ops, size_t max_ops)
{
	if (st == NULL || ops == NULL || st->ctrl == UINT16_MAX)
		return 0;

	bool is_64bit = (st->ctrl & NVMM_S3_PCI_MSI_CTRL_64BIT) != 0;
	if (!nvmm_s3_msi_cap_valid(st->cap_off, is_64bit))
		return 0;

	size_t needed = is_64bit ? 5U : 4U;
	if (max_ops < needed)
		return 0;

	size_t n = 0;
	ops[n].offset = (uint8_t)(st->cap_off + NVMM_S3_PCI_MSI_CTRL_OFF);
	ops[n].size = 2U;
	ops[n].value = (uint32_t)(st->ctrl & ~NVMM_S3_PCI_MSI_CTRL_ENABLE);
	n++;

	ops[n].offset = (uint8_t)(st->cap_off + NVMM_S3_PCI_MSI_ADDR_LO_OFF);
	ops[n].size = 4U;
	ops[n].value = st->addr_lo;
	n++;

	if (is_64bit) {
		ops[n].offset = (uint8_t)(st->cap_off + NVMM_S3_PCI_MSI_ADDR_HI_OFF);
		ops[n].size = 4U;
		ops[n].value = st->addr_hi;
		n++;
		ops[n].offset = (uint8_t)(st->cap_off + NVMM_S3_PCI_MSI_DATA_64_OFF);
		ops[n].size = 2U;
		ops[n].value = st->data;
		n++;
	} else {
		ops[n].offset = (uint8_t)(st->cap_off + NVMM_S3_PCI_MSI_DATA_32_OFF);
		ops[n].size = 2U;
		ops[n].value = st->data;
		n++;
	}

	ops[n].offset = (uint8_t)(st->cap_off + NVMM_S3_PCI_MSI_CTRL_OFF);
	ops[n].size = 2U;
	ops[n].value = st->ctrl;
	n++;

	return n;
}

#endif /* _NVMM_S3_LOGIC_H_ */
