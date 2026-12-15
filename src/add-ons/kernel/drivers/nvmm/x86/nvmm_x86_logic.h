/*
 * SPDX-License-Identifier: MIT
 *
 * Pure x86 CPUID / RDTSCP helper logic for NVMM VMX and SVM backends.
 * Header-only with zero kernel dependencies so it can be unit-tested on host.
 */

#ifndef _NVMM_X86_LOGIC_H_
#define _NVMM_X86_LOGIC_H_

#include <stdbool.h>
#include <stdint.h>

static inline bool
nvmm_rdtscp_allowed(bool cr4_tsd, uint8_t cpl)
{
	return !cr4_tsd || (cpl == 0U);
}

/*
 * nvmm_vcpu_conf_cpuid entries match by EAX leaf only (no ECX subleaf filter).
 * Multi-subleaf CPUID leaves must only have userspace masks applied to subleaf
 * 0; applying subleaf-0 masks to non-zero subleaves corrupts terminating
 * subleaves (e.g., Intel leaf 0x04 cache enumeration EAX[4:0] == 0).
 */
static inline bool
nvmm_cpuid_apply_mask(uint32_t eax, uint32_t ecx)
{
	if (ecx == 0U)
		return true;

	switch (eax) {
	case 0x00000004U: /* Deterministic Cache Parameters */
	case 0x00000007U: /* Structured Extended Feature Flags */
	case 0x0000000BU: /* Extended Topology Enumeration */
	case 0x0000000DU: /* Processor Extended State Enumeration */
	case 0x0000001FU: /* V2 Extended Topology Enumeration */
	case 0x8000001DU: /* AMD Cache Topology Information */
		return false;
	default:
		return true;
	}
}

/*
 * Intel SDM CPUID Leaf 0x0B shift width: smallest integer s such that
 * (1U << s) >= count (i.e. ceil(log2(count)), or 0 when count <= 1).
 */
static inline uint32_t
nvmm_cpuid_topo_shift(uint32_t count)
{
	if (count <= 1U)
		return 0U;

	uint32_t v = count - 1U;
	uint32_t shift = 0U;
	while (v != 0U) {
		v >>= 1;
		shift++;
	}
	return shift;
}

#endif /* _NVMM_X86_LOGIC_H_ */
