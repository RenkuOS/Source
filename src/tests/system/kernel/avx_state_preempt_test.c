/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * avx_state_preempt_test [seconds [threads]]: a thread must keep all of its
 * YMM registers (and ZMM and opmask registers, where the CPU and the kernel
 * support AVX-512) while it is preempted and while it takes page faults.
 *
 * An interrupt or exception in kernel mode saves only the x87 and SSE state
 * on the kernel stack. The other states belong to userland only, and the
 * kernel has to keep them elsewhere whenever another thread may run or
 * kernel code may change them: this test checks that it does.
 *
 * Each thread loads a pattern of its own into every register, touches the
 * pages of a new mapping (page faults, with interrupts and preemption nested
 * in their handling) and spins (timer interrupts, preemption) using general
 * purpose registers only, then compares the registers with the pattern. More
 * threads than CPUs run, so that they preempt each other.
 */


#include <OS.h>

#include <cpuid.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>


#define PAGE_COUNT	16

static bool sHasAVX512;
static volatile bool sStop;
static volatile bool sFailed;


/*	Loads ymm0-ymm15 from in, writes to every page and spins, stores the
	registers to out. Nothing in between is a function call.
*/
__attribute__((target("avx"), noinline)) static void
ymm_step(const uint8_t* in, uint8_t* out, volatile char* pages, long spins)
{
	long pageCount = PAGE_COUNT;
	__asm__ volatile(
		"vmovdqu 0x000(%[in]), %%ymm0\n"
		"vmovdqu 0x020(%[in]), %%ymm1\n"
		"vmovdqu 0x040(%[in]), %%ymm2\n"
		"vmovdqu 0x060(%[in]), %%ymm3\n"
		"vmovdqu 0x080(%[in]), %%ymm4\n"
		"vmovdqu 0x0a0(%[in]), %%ymm5\n"
		"vmovdqu 0x0c0(%[in]), %%ymm6\n"
		"vmovdqu 0x0e0(%[in]), %%ymm7\n"
		"vmovdqu 0x100(%[in]), %%ymm8\n"
		"vmovdqu 0x120(%[in]), %%ymm9\n"
		"vmovdqu 0x140(%[in]), %%ymm10\n"
		"vmovdqu 0x160(%[in]), %%ymm11\n"
		"vmovdqu 0x180(%[in]), %%ymm12\n"
		"vmovdqu 0x1a0(%[in]), %%ymm13\n"
		"vmovdqu 0x1c0(%[in]), %%ymm14\n"
		"vmovdqu 0x1e0(%[in]), %%ymm15\n"
		"1:\n"
		"movb $1, (%[pages])\n"
		"addq $4096, %[pages]\n"
		"decq %[pageCount]\n"
		"jnz 1b\n"
		"2:\n"
		"decq %[spins]\n"
		"jnz 2b\n"
		"vmovdqu %%ymm0, 0x000(%[out])\n"
		"vmovdqu %%ymm1, 0x020(%[out])\n"
		"vmovdqu %%ymm2, 0x040(%[out])\n"
		"vmovdqu %%ymm3, 0x060(%[out])\n"
		"vmovdqu %%ymm4, 0x080(%[out])\n"
		"vmovdqu %%ymm5, 0x0a0(%[out])\n"
		"vmovdqu %%ymm6, 0x0c0(%[out])\n"
		"vmovdqu %%ymm7, 0x0e0(%[out])\n"
		"vmovdqu %%ymm8, 0x100(%[out])\n"
		"vmovdqu %%ymm9, 0x120(%[out])\n"
		"vmovdqu %%ymm10, 0x140(%[out])\n"
		"vmovdqu %%ymm11, 0x160(%[out])\n"
		"vmovdqu %%ymm12, 0x180(%[out])\n"
		"vmovdqu %%ymm13, 0x1a0(%[out])\n"
		"vmovdqu %%ymm14, 0x1c0(%[out])\n"
		"vmovdqu %%ymm15, 0x1e0(%[out])\n"
		"vzeroupper\n"
		: [pages] "+r" (pages), [pageCount] "+r" (pageCount),
			[spins] "+r" (spins)
		: [in] "r" (in), [out] "r" (out)
		: "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
			"xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
			"xmm13", "xmm14", "xmm15");
}


/*	The same with zmm0-zmm31 (64 bytes each) followed by k1-k7 (8 bytes
	each; k0 cannot be loaded with kmovq from memory as a mask, but it can be
	saved and restored like the others, so it is left alone).
*/
__attribute__((target("avx512f,avx512bw"), noinline)) static void
zmm_step(const uint8_t* in, uint8_t* out, volatile char* pages, long spins)
{
	long pageCount = PAGE_COUNT;
	__asm__ volatile(
		"xorl %%eax, %%eax\n"
		".irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,"
			"23,24,25,26,27,28,29,30,31\n"
		"vmovdqu64 (%[in],%%rax), %%zmm\\n\n"
		"addq $64, %%rax\n"
		".endr\n"
		".irp n,1,2,3,4,5,6,7\n"
		"kmovq (%[in],%%rax), %%k\\n\n"
		"addq $8, %%rax\n"
		".endr\n"
		"1:\n"
		"movb $1, (%[pages])\n"
		"addq $4096, %[pages]\n"
		"decq %[pageCount]\n"
		"jnz 1b\n"
		"2:\n"
		"decq %[spins]\n"
		"jnz 2b\n"
		"xorl %%eax, %%eax\n"
		".irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,"
			"23,24,25,26,27,28,29,30,31\n"
		"vmovdqu64 %%zmm\\n, (%[out],%%rax)\n"
		"addq $64, %%rax\n"
		".endr\n"
		".irp n,1,2,3,4,5,6,7\n"
		"kmovq %%k\\n, (%[out],%%rax)\n"
		"addq $8, %%rax\n"
		".endr\n"
		"vzeroupper\n"
		: [pages] "+r" (pages), [pageCount] "+r" (pageCount),
			[spins] "+r" (spins)
		: [in] "r" (in), [out] "r" (out)
		: "memory", "cc", "rax", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4",
			"xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
			"xmm13", "xmm14", "xmm15", "xmm16", "xmm17", "xmm18", "xmm19",
			"xmm20", "xmm21", "xmm22", "xmm23", "xmm24", "xmm25", "xmm26",
			"xmm27", "xmm28", "xmm29", "xmm30", "xmm31", "k1", "k2", "k3",
			"k4", "k5", "k6", "k7");
}


static uint64_t
xgetbv0(void)
{
	uint32_t eax, edx;
	__asm__ volatile("xgetbv" : "=a" (eax), "=d" (edx) : "c" (0));
	return ((uint64_t)edx << 32) | eax;
}


static void*
worker(void* data)
{
	long thread = (long)data;
	const size_t size = sHasAVX512 ? 32 * 64 + 7 * 8 : 16 * 32;
	uint8_t in[32 * 64 + 7 * 8];
	uint8_t out[32 * 64 + 7 * 8];
	uint64_t steps = 0;

	while (!sStop) {
		for (size_t i = 0; i < size; i++)
			in[i] = (uint8_t)(thread * 31 + steps * 7 + i * 13 + 1);
		memset(out, 0, sizeof(out));

		char* pages = mmap(NULL, PAGE_COUNT * 4096, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (pages == MAP_FAILED) {
			perror("mmap");
			sFailed = true;
			break;
		}

		long spins = 1000 + (steps % 7) * 300000;
		if (sHasAVX512)
			zmm_step(in, out, pages, spins);
		else
			ymm_step(in, out, pages, spins);

		munmap(pages, PAGE_COUNT * 4096);

		if (memcmp(in, out, size) != 0) {
			size_t at = 0;
			while (in[at] == out[at])
				at++;
			printf("thread %ld step %llu: register state changed at byte "
				"%zu (%s%zu), expected %#x, found %#x\n", thread,
				(unsigned long long)steps, at,
				sHasAVX512 ? (at < 32 * 64 ? "zmm" : "k") : "ymm",
				sHasAVX512 ? (at < 32 * 64 ? at / 64 : (at - 32 * 64) / 8 + 1)
					: at / 32, in[at], out[at]);
			sFailed = true;
			break;
		}
		steps++;
	}

	return (void*)(addr_t)steps;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 20;
	system_info info;
	get_system_info(&info);
	int threads = argc > 2 ? atoi(argv[2]) : (int)info.cpu_count * 2;
	if (threads < 1 || threads > 1024)
		threads = 1024;

	unsigned int eax, ebx, ecx, edx;
	if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || (ecx & bit_OSXSAVE) == 0
		|| (ecx & bit_AVX) == 0 || (xgetbv0() & 0x6) != 0x6) {
		printf("SKIP: no AVX\n");
		return 0;
	}
	if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)
		&& (ebx & bit_AVX512F) != 0 && (ebx & bit_AVX512BW) != 0
		&& (xgetbv0() & 0xe6) == 0xe6) {
		sHasAVX512 = true;
	}

	pthread_t ids[threads];
	for (long i = 0; i < threads; i++) {
		if (pthread_create(&ids[i], NULL, worker, (void*)i) != 0) {
			perror("pthread_create");
			return 1;
		}
	}

	for (int i = 0; i < seconds * 10 && !sFailed; i++)
		snooze(100000);
	sStop = true;

	uint64_t steps = 0;
	for (int i = 0; i < threads; i++) {
		void* result;
		pthread_join(ids[i], &result);
		steps += (addr_t)result;
	}

	if (sFailed) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS: %d threads kept their %s registers over %llu steps in "
		"%d s\n", threads, sHasAVX512 ? "ZMM and opmask" : "YMM",
		(unsigned long long)steps, seconds);
	return 0;
}
