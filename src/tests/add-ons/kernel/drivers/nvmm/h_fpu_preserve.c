/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Verify that NVMM preserves guest XMM0..XMM15 registers across:
 *   1. Initial VMLAUNCH with FPU state loaded via nvmm_vcpu_setstate()
 *   2. In-kernel VM-exits (CPUID loop inside vmx_vcpu_run / svm_vcpu_run)
 *   3. Userland VM-exits (OUTB loop with host XMM clobber + EPT/NPT htlb_flush)
 */

#include <err.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <nvmm.h>

#include "h_os.h"

#define CR4_OSFXSR		__BIT(9)
#define CR4_OSXMMEXCPT	__BIT(10)

#define NUM_XMM			16
#define XMM_BYTES		16
#define XMM_TOTAL_BYTES	(NUM_XMM * XMM_BYTES)
#define SCRATCH_GPA		0x7000

extern uint8_t fpu_cpuid_begin, fpu_cpuid_end;
extern uint8_t fpu_io_begin, fpu_io_end;
extern uint8_t fpu_setstate_begin, fpu_setstate_end;

static struct nvmm_machine *g_mach;
static uint8_t *databuf;
static uint8_t *instbuf;
static uint8_t *scratchbuf;
static uint64_t io_exit_count;

static void
init_seg(struct nvmm_x64_state_seg *seg, int type, int sel)
{
	seg->selector = sel;
	seg->attrib.type = type;
	seg->attrib.s = (type & 0b10000) != 0;
	seg->attrib.dpl = 0;
	seg->attrib.p = 1;
	seg->attrib.avl = 1;
	seg->attrib.l = 1;
	seg->attrib.def = 0;
	seg->attrib.g = 1;
	seg->limit = 0x0000FFFF;
	seg->base = 0x00000000;
}

static void
fill_expected_xmm(uint8_t out[XMM_TOTAL_BYTES], uint8_t seed)
{
	size_t r, b;
	for (r = 0; r < NUM_XMM; r++) {
		for (b = 0; b < XMM_BYTES; b++) {
			uint8_t v = (uint8_t)(((r + 1) * 0x11) ^ (b + 1) ^ seed);
			if (v == 0)
				v = 0xa5;
			out[r * XMM_BYTES + b] = v;
		}
	}
}

static void
clobber_host_xmm(uint8_t poison_byte)
{
	uint8_t poison[XMM_BYTES];
	memset(poison, poison_byte, sizeof(poison));
	__asm__ __volatile__(
		"movdqu (%0), %%xmm0\n\t"
		"movdqu (%0), %%xmm1\n\t"
		"movdqu (%0), %%xmm2\n\t"
		"movdqu (%0), %%xmm3\n\t"
		"movdqu (%0), %%xmm4\n\t"
		"movdqu (%0), %%xmm5\n\t"
		"movdqu (%0), %%xmm6\n\t"
		"movdqu (%0), %%xmm7\n\t"
		"movdqu (%0), %%xmm8\n\t"
		"movdqu (%0), %%xmm9\n\t"
		"movdqu (%0), %%xmm10\n\t"
		"movdqu (%0), %%xmm11\n\t"
		"movdqu (%0), %%xmm12\n\t"
		"movdqu (%0), %%xmm13\n\t"
		"movdqu (%0), %%xmm14\n\t"
		"movdqu (%0), %%xmm15\n\t"
		:
		: "r"(poison)
		: "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
		  "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14",
		  "xmm15", "memory");
}

static void
reset_machine(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu,
	const uint8_t *initial_xmm)
{
	struct nvmm_x64_state *state = vcpu->state;

	memset(state, 0, sizeof(*state));

	state->gprs[NVMM_X64_GPR_RFLAGS] = RFLAGS_MBO;
	init_seg(&state->segs[NVMM_X64_SEG_CS], SDT_MEMERA,
		GSEL(GCODE_SEL, SEL_RING0));
	init_seg(&state->segs[NVMM_X64_SEG_SS], SDT_MEMRWA,
		GSEL(GDATA_SEL, SEL_RING0));
	init_seg(&state->segs[NVMM_X64_SEG_DS], SDT_MEMRWA,
		GSEL(GDATA_SEL, SEL_RING0));
	init_seg(&state->segs[NVMM_X64_SEG_ES], SDT_MEMRWA,
		GSEL(GDATA_SEL, SEL_RING0));
	init_seg(&state->segs[NVMM_X64_SEG_FS], SDT_MEMRWA,
		GSEL(GDATA_SEL, SEL_RING0));
	init_seg(&state->segs[NVMM_X64_SEG_GS], SDT_MEMRWA,
		GSEL(GDATA_SEL, SEL_RING0));

	init_seg(&state->segs[NVMM_X64_SEG_GDT], 0, 0);
	init_seg(&state->segs[NVMM_X64_SEG_IDT], 0, 0);
	init_seg(&state->segs[NVMM_X64_SEG_LDT], SDT_SYSLDT, 0);
	init_seg(&state->segs[NVMM_X64_SEG_TR], SDT_SYS386BSY, 0);

	/* Protected mode + SSE enabled (CR0.TS and CR0.EM clear). */
	state->crs[NVMM_X64_CR_CR0] = CR0_PG | CR0_PE | CR0_NE | CR0_MP
		| CR0_WP | CR0_AM;
	state->crs[NVMM_X64_CR_CR4] = CR4_PAE | CR4_OSFXSR | CR4_OSXMMEXCPT;
	state->msrs[NVMM_X64_MSR_EFER] = EFER_LME | EFER_SCE | EFER_LMA;
	state->msrs[NVMM_X64_MSR_PAT] = MSR_PAT_VALUE;

	state->crs[NVMM_X64_CR_CR3] = 0x3000;
	state->gprs[NVMM_X64_GPR_RIP] = 0x2000;

	state->fpu.fx_cw = 0x037f;
	state->fpu.fx_mxcsr = 0x1f80;
	state->fpu.fx_mxcsr_mask = 0xffff;
	if (initial_xmm != NULL)
		memcpy(state->fpu.fx_xmm, initial_xmm, XMM_TOTAL_BYTES);

	if (nvmm_vcpu_setstate(mach, vcpu, NVMM_X64_STATE_ALL) == -1)
		err(1, "nvmm_vcpu_setstate");
}

static void
map_pages(struct nvmm_machine *mach)
{
	pt_entry_t *L4, *L3, *L2, *L1;

	instbuf = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	databuf = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	scratchbuf = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	L4 = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	L3 = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	L2 = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	L1 = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (instbuf == MAP_FAILED || databuf == MAP_FAILED
		|| scratchbuf == MAP_FAILED || L4 == MAP_FAILED || L3 == MAP_FAILED
		|| L2 == MAP_FAILED || L1 == MAP_FAILED) {
		err(1, "mmap");
	}

	if (nvmm_hva_map(mach, (uintptr_t)instbuf, PAGE_SIZE) == -1
		|| nvmm_hva_map(mach, (uintptr_t)databuf, PAGE_SIZE) == -1
		|| nvmm_hva_map(mach, (uintptr_t)scratchbuf, PAGE_SIZE) == -1
		|| nvmm_hva_map(mach, (uintptr_t)L4, PAGE_SIZE) == -1
		|| nvmm_hva_map(mach, (uintptr_t)L3, PAGE_SIZE) == -1
		|| nvmm_hva_map(mach, (uintptr_t)L2, PAGE_SIZE) == -1
		|| nvmm_hva_map(mach, (uintptr_t)L1, PAGE_SIZE) == -1) {
		err(1, "nvmm_hva_map");
	}

	if (nvmm_gpa_map(mach, (uintptr_t)instbuf, 0x2000, PAGE_SIZE,
			PROT_READ | PROT_EXEC) == -1
		|| nvmm_gpa_map(mach, (uintptr_t)databuf, 0x1000, PAGE_SIZE,
			PROT_READ | PROT_WRITE) == -1
		|| nvmm_gpa_map(mach, (uintptr_t)scratchbuf, SCRATCH_GPA, PAGE_SIZE,
			PROT_READ | PROT_WRITE) == -1
		|| nvmm_gpa_map(mach, (uintptr_t)L4, 0x3000, PAGE_SIZE,
			PROT_READ | PROT_WRITE) == -1
		|| nvmm_gpa_map(mach, (uintptr_t)L3, 0x4000, PAGE_SIZE,
			PROT_READ | PROT_WRITE) == -1
		|| nvmm_gpa_map(mach, (uintptr_t)L2, 0x5000, PAGE_SIZE,
			PROT_READ | PROT_WRITE) == -1
		|| nvmm_gpa_map(mach, (uintptr_t)L1, 0x6000, PAGE_SIZE,
			PROT_READ | PROT_WRITE) == -1) {
		err(1, "nvmm_gpa_map");
	}

	memset(L4, 0, PAGE_SIZE);
	memset(L3, 0, PAGE_SIZE);
	memset(L2, 0, PAGE_SIZE);
	memset(L1, 0, PAGE_SIZE);

	L4[0] = PTE_P | PTE_W | 0x4000;
	L3[0] = PTE_P | PTE_W | 0x5000;
	L2[0] = PTE_P | PTE_W | 0x6000;
	L1[0x2000 / PAGE_SIZE] = PTE_P | PTE_W | 0x2000;
	L1[0x1000 / PAGE_SIZE] = PTE_P | PTE_W | 0x1000;
	L1[SCRATCH_GPA / PAGE_SIZE] = PTE_P | PTE_W | SCRATCH_GPA;
}

static void
io_callback(struct nvmm_io *io)
{
	if (io->port != 123 || io->in)
		errx(1, "unexpected IO exit: port=%u in=%d", io->port, io->in);
	io_exit_count++;

	/*
	 * Force EPT/NPT htlb_flush slow path (os_cpuset_setrunning + invept) on
	 * the next VM-entry while guest XMM0..15 are live, and clobber host
	 * XMM0..15 so guest FPU restore from gxsave is genuinely exercised.
	 */
	if (nvmm_gpa_unmap(g_mach, (uintptr_t)scratchbuf, SCRATCH_GPA,
			PAGE_SIZE) == -1) {
		err(1, "nvmm_gpa_unmap");
	}
	if (nvmm_gpa_map(g_mach, (uintptr_t)scratchbuf, SCRATCH_GPA,
			PAGE_SIZE, PROT_READ | PROT_WRITE) == -1) {
		err(1, "nvmm_gpa_map");
	}
	clobber_host_xmm((uint8_t)(0xc0 ^ (io_exit_count & 0x3f)));
}

static struct nvmm_assist_callbacks callbacks = {
	.io = io_callback,
	.mem = NULL
};

static int
run_guest(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu)
{
	struct nvmm_vcpu_exit *exit = vcpu->exit;

	while (1) {
		if (nvmm_vcpu_run(mach, vcpu) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "nvmm_vcpu_run");
		}

		switch (exit->reason) {
		case NVMM_VCPU_EXIT_NONE:
			break;
		case NVMM_VCPU_EXIT_IO:
			if (nvmm_assist_io(mach, vcpu) == -1) {
				warn("nvmm_assist_io");
				return -1;
			}
			break;
		case NVMM_VCPU_EXIT_RDMSR:
			return 0;
		default:
			fprintf(stderr, "unexpected VMEXIT: 0x%llx\n",
				(unsigned long long)exit->reason);
			return -1;
		}
	}
}

static int
check_xmm_array(const char *name, const char *source,
	const uint8_t expected[XMM_TOTAL_BYTES], const uint8_t got_all[XMM_TOTAL_BYTES])
{
	int mismatches = 0;
	size_t r;

	for (r = 0; r < NUM_XMM; r++) {
		const uint8_t *exp = expected + r * XMM_BYTES;
		const uint8_t *got = got_all + r * XMM_BYTES;
		if (memcmp(exp, got, XMM_BYTES) != 0) {
			uint64_t exp_lo, exp_hi, got_lo, got_hi;
			memcpy(&exp_lo, exp, 8);
			memcpy(&exp_hi, exp + 8, 8);
			memcpy(&got_lo, got, 8);
			memcpy(&got_hi, got + 8, 8);
			printf("FAIL %s (%s): xmm%zu corrupted! "
				"expected=%016llx:%016llx got=%016llx:%016llx\n",
				name, source, r,
				(unsigned long long)exp_hi, (unsigned long long)exp_lo,
				(unsigned long long)got_hi, (unsigned long long)got_lo);
			mismatches++;
		}
	}
	return mismatches;
}

static int
run_case(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu,
	const char *name, const uint8_t *code_begin, const uint8_t *code_end,
	uint8_t seed, bool via_setstate, uint64_t expected_io_exits)
{
	uint8_t expected[XMM_TOTAL_BYTES];
	uint8_t getstate_xmm[XMM_TOTAL_BYTES];
	size_t code_size;
	int mismatches = 0;

	if ((uintptr_t)code_end < (uintptr_t)code_begin)
		errx(1, "%s: invalid code range", name);
	code_size = (size_t)((uintptr_t)code_end - (uintptr_t)code_begin);
	if (code_size > PAGE_SIZE)
		errx(1, "%s: code size %zu exceeds PAGE_SIZE", name, code_size);

	fill_expected_xmm(expected, seed);
	memset(databuf, 0, PAGE_SIZE);
	memcpy(databuf, expected, XMM_TOTAL_BYTES);
	memset(instbuf, 0, PAGE_SIZE);
	memcpy(instbuf, code_begin, code_size);

	io_exit_count = 0;
	reset_machine(mach, vcpu, via_setstate ? expected : NULL);
	clobber_host_xmm((uint8_t)(0xe0 ^ seed));

	if (run_guest(mach, vcpu) != 0) {
		printf("FAIL %s: guest execution error\n", name);
		return 1;
	}

	if (io_exit_count != expected_io_exits) {
		printf("FAIL %s: expected %llu IO exits, got %llu\n", name,
			(unsigned long long)expected_io_exits,
			(unsigned long long)io_exit_count);
		return 1;
	}

	mismatches += check_xmm_array(name, "guest-mem", expected,
		databuf + 0x100);

	if (nvmm_vcpu_getstate(mach, vcpu, NVMM_X64_STATE_FPU) == -1)
		err(1, "nvmm_vcpu_getstate(FPU)");
	memcpy(getstate_xmm, vcpu->state->fpu.fx_xmm, XMM_TOTAL_BYTES);
	mismatches += check_xmm_array(name, "getstate", expected, getstate_xmm);

	if (mismatches == 0) {
		printf("PASS %s\n", name);
		return 0;
	}
	return 1;
}

int
main(int argc __unused, char *argv[] __unused)
{
	struct nvmm_machine mach;
	struct nvmm_vcpu vcpu;
	int nfail = 0;

	if (nvmm_init() == -1)
		err(1, "nvmm_init");
	if (nvmm_machine_create(&mach) == -1)
		err(1, "nvmm_machine_create");
	g_mach = &mach;
	if (nvmm_vcpu_create(&mach, 0, &vcpu) == -1)
		err(1, "nvmm_vcpu_create");
	if (nvmm_vcpu_configure(&mach, &vcpu, NVMM_VCPU_CONF_CALLBACKS,
			&callbacks) == -1) {
		err(1, "nvmm_vcpu_configure");
	}
	map_pages(&mach);

	/*
	 * Run initial_fpu_setstate FIRST on the freshly created vCPU so it
	 * exercises VMLAUNCH + initial htlb_flush with live XMM state.
	 */
	nfail += run_case(&mach, &vcpu, "xmm_initial_fpu_setstate",
		&fpu_setstate_begin, &fpu_setstate_end, 0x91, true, 0);
	nfail += run_case(&mach, &vcpu, "xmm_across_cpuid_exits",
		&fpu_cpuid_begin, &fpu_cpuid_end, 0x37, false, 0);
	nfail += run_case(&mach, &vcpu, "xmm_across_io_exits",
		&fpu_io_begin, &fpu_io_end, 0x5d, false, 64);

	nvmm_vcpu_destroy(&mach, &vcpu);
	nvmm_machine_destroy(&mach);

	if (nfail != 0) {
		printf("FAILED: %d case(s)\n", nfail);
		return 1;
	}
	printf("ALL PASS\n");
	return 0;
}
