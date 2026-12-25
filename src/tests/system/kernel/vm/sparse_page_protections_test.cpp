/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <OS.h>

static const size_t kChunkPages = 512;
static sigjmp_buf sJump;
static volatile sig_atomic_t sExpectFault = 0;

static void segv(int) {
	if (sExpectFault) { sExpectFault = 0; siglongjmp(sJump, 1); }
	_exit(128 + SIGSEGV);
}

static bool probe(uint8_t* addr, bool write, uint8_t* val) {
	if (sigsetjmp(sJump, 1) != 0) return false;
	sExpectFault = 1;
	if (write) *static_cast<volatile uint8_t*>(addr) = *val;
	else *val = *static_cast<const volatile uint8_t*>(addr);
	sExpectFault = 0;
	return true;
}

struct Case { size_t page; int prot; uint8_t val; };

static bool check(uint8_t* base, const Case* cases, size_t n, const char* tag) {
	for (size_t i = 0; i < n; i++) {
		uint8_t* a = base + cases[i].page * B_PAGE_SIZE;
		uint8_t got = 0, v = cases[i].val;
		bool r = probe(a, false, &got);
		if (r != ((cases[i].prot & PROT_READ) != 0) || (r && got != v)
			|| probe(a, true, &v) != ((cases[i].prot & PROT_WRITE) != 0)) {
			fprintf(stderr, "FAIL [%s] p=%zu\n", tag, cases[i].page);
			return false;
		}
	}
	return true;
}

int main() {
	struct sigaction sa = {};
	sa.sa_handler = segv;
	sigaction(SIGSEGV, &sa, NULL);

	// 1. >2 MiB (6 MiB = 3 chunks): protections straddling chunk boundaries,
	//    mid-chunk munmap split (PrepareSplit/Split duplication), independent
	//    post-split mprotect, and fork() (vm_copy_area Clone()+Relocate()).
	const size_t total = 3 * kChunkPages;
	uint8_t* base = static_cast<uint8_t*>(mmap(NULL, total * B_PAGE_SIZE,
		PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
	if (base == MAP_FAILED) return 1;
	Case cases[] = {
		{0, PROT_READ | PROT_WRITE, 0x10}, {510, PROT_READ, 0x21},
		{511, PROT_NONE, 0x22}, {512, PROT_READ, 0x23},
		{513, PROT_READ | PROT_WRITE, 0x24}, {514, PROT_NONE, 0x25},
		{520, PROT_READ, 0x30}, {700, PROT_READ, 0x40},
		{701, PROT_NONE, 0x41}, {1023, PROT_READ, 0x50}, {1024, PROT_NONE, 0x51},
	};
	const size_t n = sizeof(cases) / sizeof(cases[0]);
	for (size_t i = 0; i < n; i++) {
		base[cases[i].page * B_PAGE_SIZE] = cases[i].val;
		if (mprotect(base + cases[i].page * B_PAGE_SIZE, B_PAGE_SIZE, cases[i].prot) != 0)
			return 1;
	}
	if (munmap(base + 600 * B_PAGE_SIZE, 16 * B_PAGE_SIZE) != 0) return 1;
	if (!check(base, cases, n, "post-split")) return 1;
	if (mprotect(base + 520 * B_PAGE_SIZE, B_PAGE_SIZE, PROT_NONE) != 0
		|| mprotect(base + 700 * B_PAGE_SIZE, B_PAGE_SIZE, PROT_READ | PROT_WRITE) != 0)
		return 1;
	cases[6].prot = PROT_NONE;
	cases[7].prot = PROT_READ | PROT_WRITE;
	if (!check(base, cases, n, "independent-mprotect")) return 1;
	pid_t pid = fork();
	if (pid < 0) return 1;
	if (pid == 0) {
		if (!check(base, cases, n, "fork-child")) _exit(1);
		if (mprotect(base + 512 * B_PAGE_SIZE, B_PAGE_SIZE, PROT_NONE) != 0) _exit(2);
		_exit(0);
	}
	int st = 0;
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 1;
	if (!check(base, cases, n, "fork-parent")) return 1;
	munmap(base, 600 * B_PAGE_SIZE);
	munmap(base + 616 * B_PAGE_SIZE, (total - 616) * B_PAGE_SIZE);

	// 2. compute_area_page_commitment(): mixed committed + cache-resident
	//    PROT_NONE pages straddling chunk 0/1 boundary across cut_area().
	uint8_t* m = static_cast<uint8_t*>(mmap(NULL, 2 * kChunkPages * B_PAGE_SIZE,
		PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0));
	if (m == MAP_FAILED) return 1;
	if (mprotect(m + 504 * B_PAGE_SIZE, 16 * B_PAGE_SIZE, PROT_READ | PROT_WRITE) != 0) return 1;
	for (size_t p = 504; p < 520; p++) m[p * B_PAGE_SIZE] = static_cast<uint8_t>(p);
	if (mprotect(m + 504 * B_PAGE_SIZE, 4 * B_PAGE_SIZE, PROT_NONE) != 0
		|| mprotect(m + 516 * B_PAGE_SIZE, 4 * B_PAGE_SIZE, PROT_NONE) != 0) return 1;
	if (munmap(m + 600 * B_PAGE_SIZE, 4 * B_PAGE_SIZE) != 0) return 1;
	area_info info;
	if (get_area_info(area_for(m + 512 * B_PAGE_SIZE), &info) != B_OK
		|| info.ram_size < 16 * B_PAGE_SIZE) return 1;
	munmap(m, 600 * B_PAGE_SIZE);
	munmap(m + 604 * B_PAGE_SIZE, (2 * kChunkPages - 604) * B_PAGE_SIZE);
	printf("ALL sparse_page_protections_test PASSED (ram_size=%" B_PRIu32 ")\n", info.ram_size);
	return 0;
}
