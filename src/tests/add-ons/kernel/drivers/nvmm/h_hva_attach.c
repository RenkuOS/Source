/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	End-to-end test for nvmm_hva_attach() / NVMM_IOC_HVA_ATTACH:
	- Attach a 2-page slice of a 4-page B_SHARED_AREA at a non-zero page offset
	- Verify bidirectional zero-copy host <-> guest visibility and untouched
	  guard pages
	- Verify fork() after attach preserves shared host <-> guest coherence
	- Verify nvmm_hva_unmap() leaves the host area mapped and intact
	- Verify error cases: overlap (exact, interior, partial), partial
	  containment, read-only shared area, private (non-B_SHARED_AREA) area,
	  and area with per-page page_protections
	- Verify nvmm_machine_destroy() while still attached leaves the host area
	  mapped and intact
*/

#include <err.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <nvmm.h>

#include "h_os.h"


static int sPassed = 0;
static int sFailed = 0;


#define CHECK(cond, msg) \
	do { \
		if (cond) { \
			sPassed++; \
			printf("PASS: %s\n", msg); \
		} else { \
			sFailed++; \
			fprintf(stderr, "FAIL: %s (%s:%d, errno=%d)\n", \
				msg, __FILE__, __LINE__, errno); \
		} \
	} while (0)


static void
init_seg(struct nvmm_x64_state_seg *seg, int type, int sel)
{
	seg->selector = sel;
	seg->attrib.type = type;
	seg->attrib.s = (type & 0x10) != 0;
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
reset_vcpu(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu, uint64_t rip)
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

	state->crs[NVMM_X64_CR_CR0] = CR0_PG | CR0_PE | CR0_NE | CR0_TS
		| CR0_MP | CR0_WP | CR0_AM;
	state->crs[NVMM_X64_CR_CR4] = CR4_PAE;
	state->msrs[NVMM_X64_MSR_EFER] = EFER_LME | EFER_SCE | EFER_LMA;
	state->msrs[NVMM_X64_MSR_PAT] = MSR_PAT_VALUE;
	state->crs[NVMM_X64_CR_CR3] = 0x3000;
	state->gprs[NVMM_X64_GPR_RIP] = rip;

	if (nvmm_vcpu_setstate(mach, vcpu, NVMM_X64_STATE_ALL) == -1)
		err(1, "nvmm_vcpu_setstate");
}


static uint8_t *
map_guest_page(struct nvmm_machine *mach, gpaddr_t gpa, int prot)
{
	uint8_t *buf = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (buf == MAP_FAILED)
		err(1, "mmap");
	if (nvmm_hva_map(mach, (uintptr_t)buf, PAGE_SIZE) == -1)
		err(1, "nvmm_hva_map");
	if (nvmm_gpa_map(mach, (uintptr_t)buf, gpa, PAGE_SIZE, prot) == -1)
		err(1, "nvmm_gpa_map");
	memset(buf, 0, PAGE_SIZE);
	return buf;
}


static void
run_until_halt(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu)
{
	int tries;
	for (tries = 0; tries < 64; tries++) {
		if (nvmm_vcpu_run(mach, vcpu) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "nvmm_vcpu_run");
		}
		if (vcpu->exit->reason == NVMM_VCPU_EXIT_NONE)
			continue;
		break;
	}
}


int
main(void)
{
	struct nvmm_machine mach;
	struct nvmm_vcpu vcpu;
	uint8_t *code;
	pt_entry_t *L4, *L3, *L2, *L1;
	void *shmBase = NULL;
	area_id shmArea;
	uint8_t *shm;
	uint8_t *slice;
	area_info info;

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (nvmm_init() == -1)
		err(1, "nvmm_init");
	if (nvmm_machine_create(&mach) == -1)
		err(1, "nvmm_machine_create");
	if (nvmm_vcpu_create(&mach, 0, &vcpu) == -1)
		err(1, "nvmm_vcpu_create");

	/* Set up code page + 4-level identity page tables covering 0x2000 and
	   the attached 2-page GPA window at 0x10000..0x11fff. */
	code = map_guest_page(&mach, 0x2000, PROT_READ | PROT_EXEC);
	L4 = (pt_entry_t *)map_guest_page(&mach, 0x3000, PROT_READ | PROT_WRITE);
	L3 = (pt_entry_t *)map_guest_page(&mach, 0x4000, PROT_READ | PROT_WRITE);
	L2 = (pt_entry_t *)map_guest_page(&mach, 0x5000, PROT_READ | PROT_WRITE);
	L1 = (pt_entry_t *)map_guest_page(&mach, 0x6000, PROT_READ | PROT_WRITE);

	L4[0] = PTE_P | PTE_W | 0x4000;
	L3[0] = PTE_P | PTE_W | 0x5000;
	L2[0] = PTE_P | PTE_W | 0x6000;
	L1[0x2000 / PAGE_SIZE] = PTE_P | PTE_W | 0x2000;
	L1[0x10000 / PAGE_SIZE] = PTE_P | PTE_W | 0x10000;
	L1[0x11000 / PAGE_SIZE] = PTE_P | PTE_W | 0x11000;

	/* Guest 1 at 0x2000:
	     mov esi, 0x10000
	     mov edi, 0x11000
	     mov rax, [rsi]
	     mov rbx, [rdi]
	     movabs rcx, 0xcafebabe11223344
	     mov [rsi + 8], rcx
	     movabs rdx, 0xdeadbeef55667788
	     mov [rdi + 8], rdx
	     hlt
	*/
	{
		static const uint8_t prog1[] = {
			0xbe, 0x00, 0x00, 0x01, 0x00,
			0xbf, 0x00, 0x10, 0x01, 0x00,
			0x48, 0x8b, 0x06,
			0x48, 0x8b, 0x1f,
			0x48, 0xb9, 0x44, 0x33, 0x22, 0x11, 0xbe, 0xba, 0xfe, 0xca,
			0x48, 0x89, 0x4e, 0x08,
			0x48, 0xba, 0x88, 0x77, 0x66, 0x55, 0xef, 0xbe, 0xad, 0xde,
			0x48, 0x89, 0x57, 0x08,
			0xf4
		};
		memcpy(code, prog1, sizeof(prog1));
	}

	/* Guest 2 at 0x2100 (used after fork()):
	     mov esi, 0x10000
	     mov rcx, [rsi + 0x10]
	     movabs rdx, 0x123456789abcdef0
	     mov [rsi + 0x18], rdx
	     hlt
	*/
	{
		static const uint8_t prog2[] = {
			0xbe, 0x00, 0x00, 0x01, 0x00,
			0x48, 0x8b, 0x4e, 0x10,
			0x48, 0xba, 0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
			0x48, 0x89, 0x56, 0x18,
			0xf4
		};
		memcpy(code + 0x100, prog2, sizeof(prog2));
	}

	/* 1. Create a 4-page MAP_SHARED anonymous area (B_SHARED_AREA) and
	   attach a 2-page slice at non-zero page offset +4K */
	shmBase = mmap(NULL, 4 * PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANON, -1, 0);
	if (shmBase == MAP_FAILED)
		err(1, "mmap(MAP_SHARED)");
	shmArea = area_for(shmBase);
	if (shmArea < 0)
		err(1, "area_for(shm)");
	shm = (uint8_t *)shmBase;
	memset(shm, 0, 4 * PAGE_SIZE);

	*(volatile uint64_t *)(shm + 0 * PAGE_SIZE) = 0x1111111111111111ULL;
	*(volatile uint64_t *)(shm + 1 * PAGE_SIZE) = 0x2222222222222222ULL;
	*(volatile uint64_t *)(shm + 2 * PAGE_SIZE) = 0x3333333333333333ULL;
	*(volatile uint64_t *)(shm + 3 * PAGE_SIZE) = 0x4444444444444444ULL;

	slice = shm + PAGE_SIZE;
	CHECK(nvmm_hva_attach(&mach, (uintptr_t)slice, 2 * PAGE_SIZE) == 0,
		"attach 2-page slice at non-zero offset +4K");
	CHECK(nvmm_gpa_map(&mach, (uintptr_t)slice, 0x10000, 2 * PAGE_SIZE,
			PROT_READ | PROT_WRITE) == 0,
		"gpa_map attached slice at 0x10000");

	/* 2. Run guest and verify bidirectional host <-> guest visibility */
	reset_vcpu(&mach, &vcpu, 0x2000);
	run_until_halt(&mach, &vcpu);
	CHECK(vcpu.exit->reason == NVMM_VCPU_EXIT_HALTED,
		"guest 1 halted cleanly");
	if (nvmm_vcpu_getstate(&mach, &vcpu, NVMM_X64_STATE_GPRS) == -1)
		err(1, "nvmm_vcpu_getstate");
	CHECK(vcpu.state->gprs[NVMM_X64_GPR_RAX] == 0x2222222222222222ULL
			&& vcpu.state->gprs[NVMM_X64_GPR_RBX] == 0x3333333333333333ULL,
		"guest observed host writes at non-zero offset pages 1 and 2");
	CHECK(*(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 8)
				== 0xcafebabe11223344ULL
			&& *(volatile uint64_t *)(shm + 2 * PAGE_SIZE + 8)
				== 0xdeadbeef55667788ULL,
		"host observed guest writes in attached slice");
	CHECK(*(volatile uint64_t *)(shm + 0 * PAGE_SIZE)
				== 0x1111111111111111ULL
			&& *(volatile uint64_t *)(shm + 3 * PAGE_SIZE)
				== 0x4444444444444444ULL,
		"unattached guard pages 0 and 3 untouched");

	/* 3. Fork after attach: B_SHARED_AREA must stay coherent without COW split */
	{
		pid_t pid = fork();
		if (pid == 0) {
			uint64_t seen = *(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 8);
			*(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 0x10)
				= (seen == 0xcafebabe11223344ULL)
					? 0xa5a5a5a55a5a5a5aULL : 0xbadULL;
			_exit(0);
		}
		int status = 0;
		CHECK(pid > 0 && waitpid(pid, &status, 0) == pid
				&& WIFEXITED(status) && WEXITSTATUS(status) == 0,
			"fork after attach child completed");

		reset_vcpu(&mach, &vcpu, 0x2100);
		run_until_halt(&mach, &vcpu);
		if (nvmm_vcpu_getstate(&mach, &vcpu, NVMM_X64_STATE_GPRS) == -1)
			err(1, "nvmm_vcpu_getstate(fork)");
		CHECK(vcpu.exit->reason == NVMM_VCPU_EXIT_HALTED
				&& vcpu.state->gprs[NVMM_X64_GPR_RCX]
					== 0xa5a5a5a55a5a5a5aULL
				&& *(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 0x18)
					== 0x123456789abcdef0ULL,
			"host/child/guest remain coherent across fork() after attach");
	}

	/* 4. Error cases */
	errno = 0;
	CHECK(nvmm_hva_attach(&mach, (uintptr_t)slice, 2 * PAGE_SIZE) == -1
			&& errno == EEXIST,
		"reject exact overlap (EEXIST)");
	errno = 0;
	CHECK(nvmm_hva_attach(&mach, (uintptr_t)slice, PAGE_SIZE) == -1
			&& errno == EEXIST,
		"reject interior overlap (EEXIST)");
	errno = 0;
	CHECK(nvmm_hva_attach(&mach, (uintptr_t)(shm + 2 * PAGE_SIZE),
			2 * PAGE_SIZE) == -1 && errno == EEXIST,
		"reject partial overlap (EEXIST)");

	/* Partial containment (extends past end of 4-page shmArea) */
	errno = 0;
	CHECK(nvmm_hva_attach(&mach, (uintptr_t)(shm + 3 * PAGE_SIZE),
			2 * PAGE_SIZE) == -1 && errno == EACCES,
		"reject partial containment past end of area (EACCES)");

	/* Read-only shared area */
	{
		void *roBase = mmap(NULL, PAGE_SIZE, PROT_READ,
			MAP_SHARED | MAP_ANON, -1, 0);
		if (roBase == MAP_FAILED)
			err(1, "mmap(ro)");
		errno = 0;
		CHECK(nvmm_hva_attach(&mach, (uintptr_t)roBase, PAGE_SIZE) == -1
				&& errno == EACCES,
			"reject read-only shared area (EACCES)");
		munmap(roBase, PAGE_SIZE);
	}

	/* Private (non-B_SHARED_AREA) RW area */
	{
		void *privBase = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANON, -1, 0);
		if (privBase == MAP_FAILED)
			err(1, "mmap(priv)");
		errno = 0;
		CHECK(nvmm_hva_attach(&mach, (uintptr_t)privBase, PAGE_SIZE) == -1
				&& errno == EACCES,
			"reject private non-B_SHARED_AREA area (EACCES)");
		munmap(privBase, PAGE_SIZE);
	}

	/* Shared area with per-page page_protections */
	{
		void *ppBase = mmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE,
			MAP_SHARED | MAP_ANON, -1, 0);
		if (ppBase == MAP_FAILED)
			err(1, "mmap(pp)");
		if (mprotect(ppBase, PAGE_SIZE, PROT_READ) != 0)
			err(1, "mprotect(pp)");
		errno = 0;
		CHECK(nvmm_hva_attach(&mach, (uintptr_t)((uint8_t *)ppBase + PAGE_SIZE),
				PAGE_SIZE) == -1 && errno == EACCES,
			"reject area with per-page page_protections (EACCES)");
		munmap(ppBase, 2 * PAGE_SIZE);
	}

	/* 5. Unmap attached slice and verify host area remains mapped & intact */
	CHECK(nvmm_gpa_unmap(&mach, (uintptr_t)slice, 0x10000,
			2 * PAGE_SIZE) == 0,
		"gpa_unmap attached slice");
	CHECK(nvmm_hva_unmap(&mach, (uintptr_t)slice, 2 * PAGE_SIZE) == 0,
		"hva_unmap attached slice");
	CHECK(get_area_info(shmArea, &info) == B_OK
			&& *(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 8)
				== 0xcafebabe11223344ULL,
		"host area intact after hva_unmap");
	*(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 0x20) = 0x55aa55aa55aa55aaULL;
	CHECK(*(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 0x20)
			== 0x55aa55aa55aa55aaULL,
		"host area remains writable after hva_unmap");

	/* 6. Re-attach + map into GPA and destroy machine while still attached */
	CHECK(nvmm_hva_attach(&mach, (uintptr_t)slice, 2 * PAGE_SIZE) == 0,
		"re-attach slice before destroy");
	CHECK(nvmm_gpa_map(&mach, (uintptr_t)slice, 0x10000, 2 * PAGE_SIZE,
			PROT_READ | PROT_WRITE) == 0,
		"re-map slice into GPA before destroy");
	CHECK(nvmm_vcpu_destroy(&mach, &vcpu) == 0,
		"nvmm_vcpu_destroy while attached");
	CHECK(nvmm_machine_destroy(&mach) == 0,
		"nvmm_machine_destroy while attached");

	CHECK(get_area_info(shmArea, &info) == B_OK
			&& *(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 8)
				== 0xcafebabe11223344ULL
			&& *(volatile uint64_t *)(shm + 1 * PAGE_SIZE + 0x20)
				== 0x55aa55aa55aa55aaULL,
		"host area intact after nvmm_machine_destroy while attached");
	*(volatile uint64_t *)(shm + 2 * PAGE_SIZE + 0x20) = 0x7777777777777777ULL;
	CHECK(*(volatile uint64_t *)(shm + 2 * PAGE_SIZE + 0x20)
			== 0x7777777777777777ULL,
		"host area remains writable after nvmm_machine_destroy");

	/* 7. resize_area() on host area while guest mapped must fail */
	CHECK(nvmm_machine_create(&mach) == 0, "create machine for resize/cut tests");
	CHECK(nvmm_hva_attach(&mach, (uintptr_t)slice, 2 * PAGE_SIZE) == 0,
		"attach slice for resize test");
	CHECK(nvmm_gpa_map(&mach, (uintptr_t)slice, 0x10000, 2 * PAGE_SIZE,
			PROT_READ | PROT_WRITE) == 0,
		"gpa_map slice for resize test");
	CHECK(resize_area(shmArea, 8 * PAGE_SIZE) != B_OK,
		"resize_area refused while host cache mapped into guest");
	CHECK(nvmm_gpa_unmap(&mach, (uintptr_t)slice, 0x10000,
			2 * PAGE_SIZE) == 0,
		"gpa_unmap after resize refusal");
	CHECK(nvmm_hva_unmap(&mach, (uintptr_t)slice, 2 * PAGE_SIZE) == 0,
		"hva_unmap after resize refusal");

	/* 8. munmap() of unrelated head page preserves the attached slice */
	{
		void *cutBase = mmap(NULL, 4 * PAGE_SIZE, PROT_READ | PROT_WRITE,
			MAP_SHARED | MAP_ANON, -1, 0);
		if (cutBase == MAP_FAILED)
			err(1, "mmap(cutBase)");
		uint8_t *cutSlice = (uint8_t *)cutBase + PAGE_SIZE;
		*(volatile uint64_t *)cutSlice = 0x1122334455667788ULL;
		CHECK(nvmm_hva_attach(&mach, (uintptr_t)cutSlice, 2 * PAGE_SIZE) == 0,
			"attach slice before head munmap");
		if (munmap(cutBase, PAGE_SIZE) != 0)
			err(1, "munmap(cut head)");
		CHECK(nvmm_gpa_map(&mach, (uintptr_t)cutSlice, 0x10000, 2 * PAGE_SIZE,
				PROT_READ | PROT_WRITE) == 0,
			"gpa_map succeeds after head cut shifted cache virtual_base");
		CHECK(*(volatile uint64_t *)cutSlice == 0x1122334455667788ULL,
			"attached slice data intact after head cut");
		CHECK(nvmm_gpa_unmap(&mach, (uintptr_t)cutSlice, 0x10000,
				2 * PAGE_SIZE) == 0,
			"gpa_unmap after head cut");
		CHECK(nvmm_hva_unmap(&mach, (uintptr_t)cutSlice, 2 * PAGE_SIZE) == 0,
			"hva_unmap after head cut");
		munmap(cutSlice, 3 * PAGE_SIZE);
	}

	/* 9. munmap() of middle page between attach and gpa_map must be refused */
	{
		void *midBase = mmap(NULL, 4 * PAGE_SIZE, PROT_READ | PROT_WRITE,
			MAP_SHARED | MAP_ANON, -1, 0);
		if (midBase == MAP_FAILED)
			err(1, "mmap(midBase)");
		uint8_t *mid = (uint8_t *)midBase;
		CHECK(nvmm_hva_attach(&mach, (uintptr_t)(mid + 2 * PAGE_SIZE),
				2 * PAGE_SIZE) == 0,
			"attach tail slice before middle munmap");
		if (munmap(mid + PAGE_SIZE, PAGE_SIZE) != 0)
			err(1, "munmap(cut mid)");
		pid_t cpid = fork();
		if (cpid < 0)
			err(1, "fork(cut mid)");
		if (cpid == 0) {
			disable_debugger(1);
			if (nvmm_gpa_map(&mach, (uintptr_t)(mid + 2 * PAGE_SIZE),
					0x10000, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE) == 0)
				_exit(0);
			_exit(2);
		}
		int st = 0;
		CHECK(waitpid(cpid, &st, 0) == cpid
				&& (!WIFEXITED(st) || WEXITSTATUS(st) != 0),
			"gpa_map refused after middle cut split cache");
		CHECK(nvmm_hva_unmap(&mach, (uintptr_t)(mid + 2 * PAGE_SIZE),
				2 * PAGE_SIZE) == 0,
			"hva_unmap after middle cut refusal");
		munmap(mid, PAGE_SIZE);
		munmap(mid + 2 * PAGE_SIZE, 2 * PAGE_SIZE);
	}

	CHECK(nvmm_machine_destroy(&mach) == 0, "destroy machine after VM edge tests");

	munmap(shmBase, 4 * PAGE_SIZE);

	printf("RESULT: %d passed, %d failed\n", sPassed, sFailed);
	return sFailed == 0 ? 0 : 1;
}
