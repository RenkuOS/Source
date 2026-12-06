/*
 * Copyright 2019 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */


#include <KernelExport.h>

#include <arch/cpu.h>
#include <arm64_isa_level.h>
#include <boot/kernel_args.h>
#include <commpage.h>
#include <elf.h>


extern "C" void _exception_vectors(void);


static uint32 sPsciConduit = 0;


// CTR_EL0, read once: reading it traps to the hypervisor on some hosts.
// Bit 31 is RES1, so 0 means "not read yet".
static uint64 sCtrEl0 = 0;


static uint64
read_ctr_el0()
{
	if (sCtrEl0 == 0)
		sCtrEl0 = READ_SPECIALREG(CTR_EL0);
	return sCtrEl0;
}


status_t
arch_cpu_preboot_init_percpu(kernel_args *args, int curr_cpu)
{
	WRITE_SPECIALREG(VBAR_EL1, _exception_vectors);
	return B_OK;
}


status_t
arch_cpu_init_percpu(kernel_args *args, int curr_cpu)
{
	uint64_t tcr = READ_SPECIALREG(TCR_EL1);
	uint64_t mmfr1 = READ_SPECIALREG(ID_AA64MMFR1_EL1);

	uint64_t hafdbs = ID_AA64MMFR1_HAFDBS(mmfr1);
	if (hafdbs == ID_AA64MMFR1_HAFDBS_AF) {
		tcr |= (1UL << 39);
	}
	if (hafdbs == ID_AA64MMFR1_HAFDBS_AF_DBS) {
		tcr |= (1UL << 40) | (1UL << 39);
	}

	WRITE_SPECIALREG(TCR_EL1, tcr);

	gCPU[curr_cpu].arch.mpidr = READ_SPECIALREG(MPIDR_EL1);
	gCPU[curr_cpu].arch.midr = READ_SPECIALREG(MIDR_EL1);

	// Generic names, as older assemblers lack ISAR2 and ZFR0; unallocated
	// ID registers read as zero.
	arm64_id_regs idRegs;
	idRegs.isar0 = READ_SPECIALREG(S3_0_C0_C6_0);
	idRegs.isar1 = READ_SPECIALREG(S3_0_C0_C6_1);
	idRegs.isar2 = READ_SPECIALREG(S3_0_C0_C6_2);
	idRegs.mmfr2 = READ_SPECIALREG(S3_0_C0_C7_2);
	idRegs.pfr0 = READ_SPECIALREG(S3_0_C0_C4_0);
	idRegs.pfr1 = READ_SPECIALREG(S3_0_C0_C4_1);
	idRegs.zfr0 = READ_SPECIALREG(S3_0_C0_C4_4);
	gCPU[curr_cpu].arch.isa_level = arm64_isa_level(&idRegs);
	if (curr_cpu == 0) {
		dprintf("arm64: MIDR %#" B_PRIx32 " ISAR0 %#" B_PRIx64 " ISAR1 %#"
			B_PRIx64 " ISAR2 %#" B_PRIx64 " MMFR2 %#" B_PRIx64 " PFR0 %#"
			B_PRIx64 " PFR1 %#" B_PRIx64 " ZFR0 %#" B_PRIx64 " -> ARMv%"
			B_PRIu32 ".%" B_PRIu32 "-A\n", gCPU[curr_cpu].arch.midr,
			idRegs.isar0, idRegs.isar1, idRegs.isar2, idRegs.mmfr2, idRegs.pfr0,
			idRegs.pfr1, idRegs.zfr0, gCPU[curr_cpu].arch.isa_level >> 8,
			gCPU[curr_cpu].arch.isa_level & 0xff);
	}

	// The OS lock is set on cold reset and blocks the software step
	// exceptions used to single-step userland threads. Of MDSCR_EL1, only
	// SS is ours; leave what the firmware set.
	WRITE_SPECIALREG(OSLAR_EL1, 0);
	WRITE_SPECIALREG(MDSCR_EL1, READ_SPECIALREG(MDSCR_EL1) & ~DBG_MDSCR_SS);
	arm64_isb();
	gCPU[curr_cpu].arch.user_single_step = false;

	return 0;
}


status_t
arch_cpu_init(kernel_args *args)
{
	sPsciConduit = args->arch_args.psci_conduit;
	dprintf("arm64: CTR_EL0 %#" B_PRIx64 "\n", read_ctr_el0());

	for (uint32 i = 0; i < args->num_cpus; i++) {
		cpu_ent* cpu = &gCPU[i];

		cpu->topology_id[CPU_TOPOLOGY_PACKAGE] = 0;
		cpu->topology_id[CPU_TOPOLOGY_CORE] = i;
		cpu->topology_id[CPU_TOPOLOGY_SMT] = 0;
	}
	return B_OK;
}


status_t
arch_cpu_init_post_vm(kernel_args *args)
{
	return B_OK;
}


status_t
arch_cpu_init_post_modules(kernel_args *args)
{
	return B_OK;
}


status_t
arch_cpu_shutdown(bool reboot)
{
	// PSCI 0.2+: SYSTEM_RESET / SYSTEM_OFF. These don't return on success.
	uint64 function = reboot ? 0x84000009UL : 0x84000008UL;
	register uint64 x0 asm("x0") = function;
	switch (sPsciConduit) {
		case 1:
			asm volatile("smc #0" : "+r" (x0) : : "memory");
			break;
		case 2:
			asm volatile("hvc #0" : "+r" (x0) : : "memory");
			break;
		default:
			break;
	}
	return B_ERROR;
}


void
arch_cpu_sync_icache(void *address, size_t len)
{
	uint64_t ctr_el0 = read_ctr_el0();

	uint64_t dcache_line_size = 4 << ((ctr_el0 >> 16) & 0xF);
	uint64_t addr = (uint64_t)address;
	uint64_t end = addr + len;

	// CTR_EL0.IDC: D-cache clean to PoU is not needed for I/D coherence
	if ((ctr_el0 & (1UL << 28)) == 0) {
		for (uint64_t address_dcache = ROUNDDOWN(addr, dcache_line_size);
			 address_dcache < end; address_dcache += dcache_line_size) {
			asm volatile ("dc cvau, %0" : : "r"(address_dcache) : "memory");
		}
	}

	asm("dsb ish");

	// CTR_EL0.DIC: I-cache invalidation to PoU is not needed
	if ((ctr_el0 & (1UL << 29)) == 0) {
		// Executable mappings are synchronized through the physical map, whose
		// virtual address can have a different I-cache index from the execution
		// address. Invalidate every alias in the inner-shareable domain. Another
		// CPU can have an aliasing VIPT I-cache even when this CPU uses PIPT.
		asm volatile("ic ialluis" : : : "memory");
		asm volatile("dsb ish" : : : "memory");
	}
	asm volatile("isb" : : : "memory");
}


void
arch_cpu_invalidate_tlb_range(intptr_t, addr_t start, addr_t end)
{
	arch_cpu_global_tlb_invalidate();
}


void
arch_cpu_invalidate_tlb_list(intptr_t, addr_t pages[], int num_pages)
{
	arch_cpu_global_tlb_invalidate();
}


void
arch_cpu_global_tlb_invalidate()
{
	asm(
		"dsb ishst\n"
		"tlbi vmalle1\n"
		"dsb ish\n"
		"isb\n"
	);
}


void
arch_cpu_user_tlb_invalidate(intptr_t)
{
	arch_cpu_global_tlb_invalidate();
}
