/*
 * SPDX-License-Identifier: MIT
 *
 * Pure x86 CPUID and KVM hypercall helper logic for NVMM VMX and SVM backends.
 * Header-only with zero kernel dependencies so it can be unit-tested on host.
 */

#ifndef _NVMM_X86_LOGIC_H_
#define _NVMM_X86_LOGIC_H_

#include <stdbool.h>
#include <stdint.h>

#define KVM_EPERM		1
#define KVM_ENOSYS		1000

#define KVM_HC_VAPIC_POLL_IRQ	1
#define KVM_HC_FEATURES		3

/*
 * Feature bitmap returned in CPUID 0x40000001 EAX when KVM PV is enabled.
 * Always 0 until kvmclock MSRs are implemented in kernel.
 */
static inline uint32_t
nvmm_x86_kvm_features(bool kvm_pv)
{
	(void)kvm_pv;
	return 0U;
}

/* Guest CPL from VMCS: real mode -> 0, VM86 -> 3, else SS.DPL. */
static inline uint8_t
nvmm_x86_vmx_cpl(uint64_t cr0, uint64_t rflags, uint64_t ss_ar)
{
	if ((cr0 & 1ULL) == 0ULL)
		return 0U;
	if ((rflags & (1ULL << 17)) != 0ULL)
		return 3U;
	return (uint8_t)((ss_ar >> 5) & 3ULL);
}

/*
 * Handle a KVM hypercall when NVMM_MACH_CONF_KVM_PV is enabled on the machine.
 * Matches KVM semantics: ring > 0 returns -KVM_EPERM, and outside 64-bit mode
 * only the low 32 bits of RAX (EAX) carry the hypercall number.
 */
static inline uint64_t
nvmm_x86_handle_hypercall(uint64_t nr, uint8_t cpl, bool is_64bit)
{
	if (cpl != 0U)
		return (uint64_t)-(int64_t)KVM_EPERM;

	if (!is_64bit)
		nr &= 0xFFFFFFFFULL;

	switch (nr) {
	case KVM_HC_VAPIC_POLL_IRQ:
	case KVM_HC_FEATURES:
		return 0;
	default:
		return (uint64_t)-(int64_t)KVM_ENOSYS;
	}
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
