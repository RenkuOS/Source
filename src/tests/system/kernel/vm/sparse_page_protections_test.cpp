/* Copyright 2026, Haiku, Inc. SPDX-License-Identifier: MIT */
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <OS.h>
extern "C" status_t get_memory_properties(team_id, const void*, uint32*, uint32*);
static sigjmp_buf sJump; static volatile sig_atomic_t sExpectFault; static system_info sBefore;
static void segv(int) { if (sExpectFault) { sExpectFault = 0; siglongjmp(sJump, 1); } _exit(128 + SIGSEGV); }
static bool probe(uint8_t* a, bool wr, uint8_t* v) {
	if (sigsetjmp(sJump, 1) != 0)
		return false;
	sExpectFault = 1;
	if (wr) *static_cast<volatile uint8_t*>(a) = *v; else *v = *static_cast<const volatile uint8_t*>(a);
	sExpectFault = 0; return true;
}
struct Case { uint16 page; uint8 prot; uint8 val; };
// Checks read/write access and the stored byte of every case page.
static bool check(uint8_t* b, Case* c, size_t n, const char* tag) {
	for (size_t i = 0; i < n; i++) {
		uint8_t* a = b + c[i].page * B_PAGE_SIZE, got = 0, v = c[i].val; bool r = probe(a, false, &got);
		if (r != ((c[i].prot & 1) != 0) || (r && got != v) || probe(a, true, &v) != ((c[i].prot & 2) != 0))
			{ fprintf(stderr, "FAIL [%s] p=%u\n", tag, c[i].page); return false; }
	}
	return true;
}
// needed_memory must not grow after a cut; slack for other processes.
static bool commitment_grew(const char* tag) {
	system_info a; get_system_info(&a);
	if (a.needed_memory <= sBefore.needed_memory + 64 * B_PAGE_SIZE) return false;
	fprintf(stderr, "FAIL [%s] needed_memory %" B_PRIu64 " -> %" B_PRIu64 "\n", tag, sBefore.needed_memory, a.needed_memory);
	return true;
}
#define FAIL_IF(c) do { if (c) return fprintf(stderr, "FAIL at line %d\n", __LINE__), 1; } while (0)
#define PAGE(b, p) ((b) + (p) * B_PAGE_SIZE)
#define RW (PROT_READ | PROT_WRITE)
#define MAP(n, p) static_cast<uint8_t*>(mmap(NULL, (n) * B_PAGE_SIZE, p, MAP_PRIVATE | MAP_ANON, -1, 0))
#define MP(b, p, n, pr) mprotect(PAGE(b, p), (n) * B_PAGE_SIZE, pr)
#define MU(b, p, n) munmap(PAGE(b, p), (n) * B_PAGE_SIZE)
int main() {
	struct sigaction sa = {}; sa.sa_handler = segv; sigaction(SIGSEGV, &sa, NULL); area_info info;
	// 1. split + fork across 3 chunks
	uint8_t* b = MAP(3 * 512, RW); Case c[] = { {0, 3, 0x10}, {510, 1, 0x21}, {511, 0, 0x22}, {512, 1, 0x23}, {513, 3, 0x24}, {514, 0, 0x25},
		{520, 1, 0x30}, {700, 1, 0x40}, {701, 0, 0x41}, {1023, 1, 0x50}, {1024, 0, 0x51} };
	const size_t n = sizeof(c) / sizeof(c[0]); FAIL_IF(b == MAP_FAILED);
	for (size_t i = 0; i < n; i++) { *PAGE(b, c[i].page) = c[i].val; FAIL_IF(MP(b, c[i].page, 1, c[i].prot)); }
	FAIL_IF(MU(b, 600, 16) || !check(b, c, n, "post-split") || MP(b, 520, 1, PROT_NONE) || MP(b, 700, 1, RW));
	c[6].prot = PROT_NONE; c[7].prot = RW; FAIL_IF(!check(b, c, n, "independent-mprotect"));
	pid_t pid = fork(); int st = 0; if (pid == 0) _exit(!check(b, c, n, "fork-child") || MP(b, 512, 1, PROT_NONE));
	FAIL_IF(pid < 0 || waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) || !check(b, c, n, "fork-parent"));
	MU(b, 0, 600); MU(b, 616, 3 * 512 - 616);
	// 2. mixed commitment without MAP_NORESERVE
	uint8_t* m = MAP(2 * 512, PROT_NONE); FAIL_IF(m == MAP_FAILED || MP(m, 504, 16, RW));
	for (size_t p = 504; p < 520; p++) *PAGE(m, p) = p;
	FAIL_IF(MP(m, 504, 4, PROT_NONE) || MP(m, 516, 4, PROT_NONE)); get_system_info(&sBefore);
	FAIL_IF(MU(m, 600, 4) || get_area_info(area_for(PAGE(m, 512)), &info) != B_OK || info.ram_size < 16 * B_PAGE_SIZE || commitment_grew("mixed commitment"));
	MU(m, 0, 600); MU(m, 604, 2 * 512 - 604);
	// 3. whole-area PROT_NONE cut
	uint8_t* w = MAP(64, RW); FAIL_IF(w == MAP_FAILED);
	for (size_t p = 0; p < 64; p++) *PAGE(w, p) = 1;
	FAIL_IF(MP(w, 0, 64, PROT_NONE)); get_system_info(&sBefore);
	FAIL_IF(MU(w, 63, 1) || commitment_grew("whole-area PROT_NONE commitment"));
	MU(w, 0, 63);
	// 4. unaligned get_memory_properties at base, base+1, last byte
	uint8_t* g = MAP(2, RW); FAIL_IF(g == MAP_FAILED || MP(g, 1, 1, PROT_READ));
	for (size_t i = 0; i < 2; i++) {
		uint32 prot[3] = {}, lock = 0; uint8_t* page = PAGE(g, i);
		const uint8_t* at[] = { page, page + 1, page + B_PAGE_SIZE - 1 }; bool bad = false;
		for (int k = 0; k < 3; k++) bad |= get_memory_properties(getpid(), at[k], &prot[k], &lock) != B_OK;
		if (bad || prot[0] != prot[1] || prot[0] != prot[2] || (prot[0] & (B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA)) != (i == 0 ? uint32(B_READ_AREA | B_WRITE_AREA) : uint32(B_READ_AREA)))
			{ fprintf(stderr, "FAIL [get_memory_properties] page %zu: %#" B_PRIx32 "\n", i, prot[0]); return 1; }
	}
	MU(g, 0, 2); printf("ALL sparse_page_protections_test PASSED (ram_size=%" B_PRIu32 ")\n", info.ram_size); return 0;
}
