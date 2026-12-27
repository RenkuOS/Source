/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

/*!	Regression test for NVMM rw_lock deadlocks against in-kernel HLT wait:
	1. Creating and destroying a second VM while VM 1 has a vCPU parked in
	   haiku_vcpu_wait_hlt() must not block on VM 1's mach->lock.
	2. Acquiring a write lock on VM 1 (nvmm_hva_map / nvmm_hva_unmap) while
	   VM 1's own vCPU is parked in haiku_vcpu_wait_hlt() must wake the vCPU
	   so it drops its read lock instead of deadlocking.
*/

#include <err.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <OS.h>

#include <nvmm.h>

#define PAGE_SIZE_4K	4096
#define GUEST_CODE_GPA	0x1000

static struct nvmm_machine sMach1;
static struct nvmm_vcpu sVcpu1;
static volatile bool sStop = false;
static volatile bool sEnteredRun = false;


static void
noop_sigusr1(int sig)
{
	(void)sig;
}


static status_t
vcpu_hlt_thread(void* data)
{
	(void)data;

	while (!sStop) {
		sEnteredRun = true;
		if (nvmm_vcpu_run(&sMach1, &sVcpu1) == -1) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "vcpu_hlt_thread: nvmm_vcpu_run failed: %s\n",
				strerror(errno));
			return B_ERROR;
		}
		if (sVcpu1.exit->reason == NVMM_VCPU_EXIT_NONE)
			continue;
		if (sVcpu1.exit->reason == NVMM_VCPU_EXIT_HALTED) {
			snooze(1000);
			continue;
		}
		fprintf(stderr, "vcpu_hlt_thread: unexpected exit reason 0x%llx\n",
			(unsigned long long)sVcpu1.exit->reason);
		return B_ERROR;
	}

	return B_OK;
}


int
main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = noop_sigusr1;
	sigaction(SIGUSR1, &sa, NULL);

	if (nvmm_init() == -1)
		err(1, "nvmm_init");

	if (nvmm_machine_create(&sMach1) == -1)
		err(1, "nvmm_machine_create(mach1)");

	uint8_t* code = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (code == MAP_FAILED)
		err(1, "mmap(code)");

	if (nvmm_hva_map(&sMach1, (uintptr_t)code, PAGE_SIZE_4K) == -1)
		err(1, "nvmm_hva_map(code)");
	if (nvmm_gpa_map(&sMach1, (uintptr_t)code, GUEST_CODE_GPA, PAGE_SIZE_4K,
		PROT_READ | PROT_WRITE | PROT_EXEC) == -1)
		err(1, "nvmm_gpa_map(code)");

	/* 16-bit real mode: sti; hlt; jmp -4 (write AFTER nvmm_hva_map replaces mapping) */
	code[0] = 0xFB;
	code[1] = 0xF4;
	code[2] = 0xEB;
	code[3] = 0xFC;

	if (nvmm_vcpu_create(&sMach1, 0, &sVcpu1) == -1)
		err(1, "nvmm_vcpu_create");
	if (nvmm_vcpu_getstate(&sMach1, &sVcpu1, NVMM_X64_STATE_ALL) == -1)
		err(1, "nvmm_vcpu_getstate");

	sVcpu1.state->segs[NVMM_X64_SEG_CS].selector = 0;
	sVcpu1.state->segs[NVMM_X64_SEG_CS].base = 0;
	sVcpu1.state->segs[NVMM_X64_SEG_CS].limit = 0xFFFF;
	sVcpu1.state->gprs[NVMM_X64_GPR_RIP] = GUEST_CODE_GPA;
	sVcpu1.state->gprs[NVMM_X64_GPR_RFLAGS] = 0x202; /* IF=1 */

	if (nvmm_vcpu_setstate(&sMach1, &sVcpu1,
		NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS) == -1)
		err(1, "nvmm_vcpu_setstate");

	thread_id vcpuThread = spawn_thread(vcpu_hlt_thread, "nvmm_hlt_vcpu",
		B_NORMAL_PRIORITY, NULL);
	if (vcpuThread < 0)
		errx(1, "spawn_thread failed");
	resume_thread(vcpuThread);

	/* Give vCPU 0 time to execute sti; hlt and park in haiku_vcpu_wait_hlt. */
	snooze(50000);
	if (!sEnteredRun)
		errx(1, "vCPU thread never entered nvmm_vcpu_run");

	/* Test 1: Cross-VM create/destroy while mach1 is parked in HLT. */
	bigtime_t t0 = system_time();
	for (int i = 0; i < 10; i++) {
		struct nvmm_machine mach2;
		if (nvmm_machine_create(&mach2) == -1)
			err(1, "nvmm_machine_create(mach2) iter %d", i);
		if (nvmm_machine_destroy(&mach2) == -1)
			err(1, "nvmm_machine_destroy(mach2) iter %d", i);
	}
	bigtime_t crossMs = (system_time() - t0) / 1000;
	printf("PASS: 10x cross-VM create/destroy while HLT-parked (%lld ms)\n",
		(long long)crossMs);

	/* Test 2: Same-VM write-lock (hva_map/unmap) while own vCPU is in HLT. */
	uint8_t* extra = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (extra == MAP_FAILED)
		err(1, "mmap(extra)");

	t0 = system_time();
	for (int i = 0; i < 10; i++) {
		if (nvmm_hva_map(&sMach1, (uintptr_t)extra, PAGE_SIZE_4K) == -1)
			err(1, "nvmm_hva_map(extra) iter %d", i);
		if (nvmm_hva_unmap(&sMach1, (uintptr_t)extra, PAGE_SIZE_4K) == -1)
			err(1, "nvmm_hva_unmap(extra) iter %d", i);
		snooze(10000);
	}
	bigtime_t sameMs = (system_time() - t0) / 1000;
	printf("PASS: 10x same-VM hva_map/unmap while HLT-parked (%lld ms)\n",
		(long long)sameMs);

	sStop = true;
	send_signal(vcpuThread, SIGUSR1);
	status_t threadRet = B_OK;
	wait_for_thread(vcpuThread, &threadRet);
	if (threadRet != B_OK)
		errx(1, "vCPU thread exited with error %d", (int)threadRet);

	munmap(extra, PAGE_SIZE_4K);
	nvmm_vcpu_destroy(&sMach1, &sVcpu1);
	nvmm_gpa_unmap(&sMach1, (uintptr_t)code, GUEST_CODE_GPA, PAGE_SIZE_4K);
	nvmm_hva_unmap(&sMach1, (uintptr_t)code, PAGE_SIZE_4K);
	nvmm_machine_destroy(&sMach1);
	munmap(code, PAGE_SIZE_4K);

	printf("ALL NVMM HLT/WLOCK TESTS PASSED\n");
	return 0;
}
