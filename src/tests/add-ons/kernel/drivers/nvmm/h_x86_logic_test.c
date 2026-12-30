/*
 * SPDX-License-Identifier: MIT
 *
 * Host-runnable unit tests for NVMM x86 CPUID and KVM hypercall pure logic.
 * Build & run with:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -Isrc/add-ons/kernel/drivers/nvmm/x86 \
 *       src/tests/add-ons/kernel/drivers/nvmm/h_x86_logic_test.c -o /tmp/h_x86_logic_test && /tmp/h_x86_logic_test
 */

#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "nvmm_x86_logic.h"

static void
test_vmx_cpl(void)
{
	assert(nvmm_x86_vmx_cpl(0ULL, 0ULL, 3ULL << 5) == 0U);
	assert(nvmm_x86_vmx_cpl(0ULL, 1ULL << 17, 3ULL << 5) == 0U);
	assert(nvmm_x86_vmx_cpl(1ULL, 1ULL << 17, 0ULL) == 3U);
	for (uint8_t dpl = 0; dpl < 4U; dpl++)
		assert(nvmm_x86_vmx_cpl(1ULL, 0ULL, (uint64_t)dpl << 5) == dpl);
}

static void
test_kvm_hypercall(void)
{
	assert(nvmm_x86_kvm_features(false) == 0U);
	assert(nvmm_x86_kvm_features(true) == 0U);

	/* Ring > 0 always gets -KVM_EPERM */
	assert(nvmm_x86_handle_hypercall(KVM_HC_VAPIC_POLL_IRQ, 1, true)
	    == (uint64_t)-(int64_t)KVM_EPERM);
	assert(nvmm_x86_handle_hypercall(KVM_HC_FEATURES, 3, true)
	    == (uint64_t)-(int64_t)KVM_EPERM);
	assert(nvmm_x86_handle_hypercall(KVM_HC_VAPIC_POLL_IRQ, 3, false)
	    == (uint64_t)-(int64_t)KVM_EPERM);

	/* Ring 0 supported hypercalls */
	assert(nvmm_x86_handle_hypercall(KVM_HC_VAPIC_POLL_IRQ, 0, true) == 0);
	assert(nvmm_x86_handle_hypercall(KVM_HC_FEATURES, 0, true) == 0);
	assert(nvmm_x86_handle_hypercall(99, 0, true)
	    == (uint64_t)-(int64_t)KVM_ENOSYS);

	/* Outside 64-bit mode, high 32 bits of RAX are ignored (EAX only) */
	assert(nvmm_x86_handle_hypercall(0xDEAD000000000000ULL | KVM_HC_VAPIC_POLL_IRQ,
	    0, false) == 0);
	assert(nvmm_x86_handle_hypercall(0xDEAD000000000000ULL | KVM_HC_VAPIC_POLL_IRQ,
	    0, true) == (uint64_t)-(int64_t)KVM_ENOSYS);
}

static void
test_cpuid_subleaf_mask_guard(void)
{
	/* Single-leaf CPUID entries apply regardless of ECX */
	assert(nvmm_cpuid_apply_mask(0x00000001U, 0));
	assert(nvmm_cpuid_apply_mask(0x00000001U, 1));
	assert(nvmm_cpuid_apply_mask(0x80000001U, 7));

	/* Multi-subleaf leaves apply masks on subleaf 0 only */
	static const uint32_t multi_leaves[] = {
		0x00000004U, 0x00000007U, 0x0000000BU,
		0x0000000DU, 0x0000001FU, 0x8000001DU
	};
	for (size_t i = 0; i < sizeof(multi_leaves) / sizeof(multi_leaves[0]); i++) {
		assert(nvmm_cpuid_apply_mask(multi_leaves[i], 0));
		assert(!nvmm_cpuid_apply_mask(multi_leaves[i], 1));
		assert(!nvmm_cpuid_apply_mask(multi_leaves[i], 4));
	}
}

static void
test_cpuid_topo_shift(void)
{
	assert(nvmm_cpuid_topo_shift(0) == 0);
	assert(nvmm_cpuid_topo_shift(1) == 0);
	assert(nvmm_cpuid_topo_shift(2) == 1);
	assert(nvmm_cpuid_topo_shift(3) == 2);
	assert(nvmm_cpuid_topo_shift(4) == 2);
	assert(nvmm_cpuid_topo_shift(5) == 3);
	assert(nvmm_cpuid_topo_shift(8) == 3);
	assert(nvmm_cpuid_topo_shift(9) == 4);
	assert(nvmm_cpuid_topo_shift(16) == 4);
}

int
main(void)
{
	test_vmx_cpl();
	test_kvm_hypercall();
	test_cpuid_subleaf_mask_guard();
	test_cpuid_topo_shift();
	printf("h_x86_logic_test: ALL TESTS PASSED\n");
	return 0;
}
