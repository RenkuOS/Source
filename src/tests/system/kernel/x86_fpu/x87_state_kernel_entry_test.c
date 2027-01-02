/*
 * Copyright 2026, Errata contributors.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * x87_state_kernel_entry_test [-s seconds] [-t threads] [-m mode] [-u]
 *
 * 32-bit x86: the kernel does not save the x87 state when it is entered. It
 * swaps the state when it switches threads, so until then the registers of
 * the thread that was interrupted, took a page fault or made a system call
 * are the live ones, and kernel code that executes an x87 (or MMX)
 * instruction works on them. The classic case is a 64-bit load compiled to
 * fildll/fistpll: pushed onto a full register stack it overflows, the kernel
 * reads the "integer indefinite" 0x8000000000000000 instead of its variable
 * and the thread finds one register empty. The kernel and its add-ons are
 * therefore built without x87, MMX and SSE instructions (see
 * KernelArchitectureSetup in build/jam/ArchitectureRules).
 *
 * The test fills all eight x87 registers (and xmm0-xmm7 where the CPU has
 * SSE2), enters the kernel, and then takes an image of the whole x87 state
 * with fnsave: status word, tag word and every register must be as they were
 * loaded.
 *
 * Modes (-m, default "all"):
 *   syscall  enters the kernel with system calls. Deterministic: either a
 *            system call's path uses the x87 registers or it does not.
 *   preempt  threads take page faults and spin, more threads than CPUs, for
 *            -s seconds (default 20): page faults, interrupts, preemption.
 *            Which kernel paths run depends on what else the system is
 *            doing; run it next to a workload (programs being exec'd while
 *            memory is short made the original failure show within two
 *            minutes).
 *
 * -u unmasks the x87 invalid operation exception while the registers are
 * loaded. A kernel that pushes onto the full stack then takes the exception
 * (#MF) in kernel mode at its next x87 instruction, and panics there: the
 * stack trace names the kernel code at fault. For diagnosis only.
 */


#include <OS.h>

#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <fs_info.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>


#if !defined(__i386__)

int
main(void)
{
	printf("SKIP: this test is for 32-bit x86\n");
	return 0;
}

#else


#define PAGE_COUNT	16

/* the layout fnsave writes in 32-bit protected mode */
struct x87_image {
	uint16_t	control, reserved0;
	uint16_t	status, reserved1;
	uint16_t	tags, reserved2;
	uint32_t	ip;
	uint16_t	cs, opcode;
	uint32_t	dp;
	uint16_t	ds, reserved3;
	uint8_t		st[8][10];
} __attribute__((packed));

struct state {
	double				st[8];		/* st[0] is loaded first: ends in st(7) */
	uint8_t				xmm[8][16];
};

struct result {
	struct x87_image	x87;
	uint8_t				xmm[8][16];
};

typedef void (*entry_function)(void* argument);

static bool sHasSSE2;
static bool sUnmaskInvalid;
static volatile bool sStop;
static volatile bool sFailed;
static bigtime_t sStartTime;
static pthread_mutex_t sPrintLock = PTHREAD_MUTEX_INITIALIZER;


/*	Loads the eight x87 registers from in, writes to every page and spins,
	takes the x87 image. Nothing in between is a function call.
*/
__attribute__((noinline)) static void
x87_step_faults(const struct state* in, struct result* out,
	volatile char* pages, long spins, uint16_t control)
{
	long pageCount = PAGE_COUNT;
	uint16_t savedControl;
	__asm__ volatile(
		"fnstcw %[saved]\n"
		"fninit\n"
		"fldl 0x00(%[in])\n fldl 0x08(%[in])\n fldl 0x10(%[in])\n"
		"fldl 0x18(%[in])\n fldl 0x20(%[in])\n fldl 0x28(%[in])\n"
		"fldl 0x30(%[in])\n fldl 0x38(%[in])\n"
		"fldcw %[control]\n"
		"1: movb $1, (%[pages])\n"
		"addl $4096, %[pages]\n"
		"decl %[pageCount]\n"
		"jnz 1b\n"
		"2: decl %[spins]\n"
		"jnz 2b\n"
		"fnsave (%[out])\n"
		"fldcw %[saved]\n"
		: [pages] "+r" (pages), [pageCount] "+m" (pageCount),
			[spins] "+m" (spins), [saved] "+m" (savedControl)
		: [in] "r" (in), [out] "r" (out), [control] "m" (control)
		: "memory", "cc", "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)",
			"st(6)", "st(7)");
}


/*	The same with xmm0-xmm7 loaded as well. */
__attribute__((noinline, target("sse2"))) static void
x87_xmm_step_faults(const struct state* in, struct result* out,
	volatile char* pages, long spins, uint16_t control)
{
	long pageCount = PAGE_COUNT;
	uint16_t savedControl;
	__asm__ volatile(
		"fnstcw %[saved]\n"
		"fninit\n"
		"movdqu 0x40(%[in]), %%xmm0\n movdqu 0x50(%[in]), %%xmm1\n"
		"movdqu 0x60(%[in]), %%xmm2\n movdqu 0x70(%[in]), %%xmm3\n"
		"movdqu 0x80(%[in]), %%xmm4\n movdqu 0x90(%[in]), %%xmm5\n"
		"movdqu 0xa0(%[in]), %%xmm6\n movdqu 0xb0(%[in]), %%xmm7\n"
		"fldl 0x00(%[in])\n fldl 0x08(%[in])\n fldl 0x10(%[in])\n"
		"fldl 0x18(%[in])\n fldl 0x20(%[in])\n fldl 0x28(%[in])\n"
		"fldl 0x30(%[in])\n fldl 0x38(%[in])\n"
		"fldcw %[control]\n"
		"1: movb $1, (%[pages])\n"
		"addl $4096, %[pages]\n"
		"decl %[pageCount]\n"
		"jnz 1b\n"
		"2: decl %[spins]\n"
		"jnz 2b\n"
		"fnsave (%[out])\n"
		"fldcw %[saved]\n"
		"movdqu %%xmm0, 0x6c(%[out])\n movdqu %%xmm1, 0x7c(%[out])\n"
		"movdqu %%xmm2, 0x8c(%[out])\n movdqu %%xmm3, 0x9c(%[out])\n"
		"movdqu %%xmm4, 0xac(%[out])\n movdqu %%xmm5, 0xbc(%[out])\n"
		"movdqu %%xmm6, 0xcc(%[out])\n movdqu %%xmm7, 0xdc(%[out])\n"
		: [pages] "+r" (pages), [pageCount] "+m" (pageCount),
			[spins] "+m" (spins), [saved] "+m" (savedControl)
		: [in] "r" (in), [out] "r" (out), [control] "m" (control)
		: "memory", "cc", "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)",
			"st(6)", "st(7)", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
			"xmm6", "xmm7");
}


/*	Loads the eight x87 registers from in, calls function(argument), takes
	the x87 image. The function must not use the x87 registers itself.
*/
__attribute__((noinline)) static void
x87_step_call(const struct state* in, struct result* out,
	entry_function function, void* argument, uint16_t control)
{
	uint16_t savedControl;
	__asm__ volatile(
		"fnstcw %[saved]\n"
		"fninit\n"
		"fldl 0x00(%[in])\n fldl 0x08(%[in])\n fldl 0x10(%[in])\n"
		"fldl 0x18(%[in])\n fldl 0x20(%[in])\n fldl 0x28(%[in])\n"
		"fldl 0x30(%[in])\n fldl 0x38(%[in])\n"
		"fldcw %[control]\n"
		"pushl %[argument]\n"
		"call *%[function]\n"
		"addl $4, %%esp\n"
		"fnsave (%[out])\n"
		"fldcw %[saved]\n"
		: [saved] "+m" (savedControl)
		: [in] "S" (in), [out] "D" (out), [function] "b" (function),
			[argument] "m" (argument), [control] "m" (control)
		: "memory", "cc", "eax", "ecx", "edx", "st", "st(1)", "st(2)",
			"st(3)", "st(4)", "st(5)", "st(6)", "st(7)");
}


static void
fill_state(struct state* state, long thread, unsigned long step)
{
	for (int i = 0; i < 8; i++) {
		state->st[i] = thread * 1000.0 + step * 0.5 + i + 0.25;
		for (int j = 0; j < 16; j++) {
			state->xmm[i][j]
				= (uint8_t)(thread * 31 + step * 7 + i * 16 + j + 1);
		}
	}
}


/*	The image the registers have when nothing happened in between. It is
	taken twice, to rule out that the reference itself was disturbed.
*/
static void
reference_image(const struct state* in, struct x87_image* image)
{
	/* all threads write to these pages; what they hold does not matter */
	static char sPages[PAGE_COUNT * 4096];
	struct result first, second;
	do {
		x87_step_faults(in, &first, sPages, 1, 0x037f);
		x87_step_faults(in, &second, sPages, 1, 0x037f);
	} while (memcmp(first.x87.st, second.x87.st, sizeof(first.x87.st)) != 0
		|| first.x87.status != second.x87.status
		|| first.x87.tags != second.x87.tags);
	*image = first.x87;
}


/*	Compares what was found after the kernel entry with what was loaded and
	describes every difference. Returns whether there was none.
*/
static bool
check_result(const char* what, long thread, unsigned long step,
	const struct state* in, const struct x87_image* expected,
	const struct result* out)
{
	const struct x87_image* found = &out->x87;
	bool x87Intact = found->tags == expected->tags
		&& (found->status & 0x7fff) == (expected->status & 0x7fff)
		&& memcmp(found->st, expected->st, sizeof(found->st)) == 0;
	bool xmmIntact = !sHasSSE2
		|| memcmp(in->xmm, out->xmm, sizeof(in->xmm)) == 0;
	if (x87Intact && xmmIntact)
		return true;

	pthread_mutex_lock(&sPrintLock);
	printf("%s: thread %ld, step %lu, %lld ms after the start:\n", what,
		thread, step, (long long)((system_time() - sStartTime) / 1000));
	if (!x87Intact) {
		uint16_t status = found->status;
		printf("  x87 status word 0x%04x (expected 0x%04x): top %d%s%s%s\n",
			status, expected->status, (status >> 11) & 7,
			(status & 0x01) != 0 ? ", invalid operation (IE)" : "",
			(status & 0x40) != 0
				? ", stack fault (SF): a push onto a full register stack or "
					"a pop from an empty one"
				: "",
			(status & 0x3e) != 0 ? ", other exception flags" : "");
		printf("  x87 tag word 0x%04x (expected 0x%04x)\n", found->tags,
			expected->tags);
		int top = (status >> 11) & 7;
		for (int i = 0; i < 8; i++) {
			int physical = (top + i) & 7;
			int tag = (found->tags >> (physical * 2)) & 3;
			if (memcmp(found->st[i], expected->st[i], 10) == 0 && tag == 0)
				continue;
			const uint8_t* f = found->st[i];
			const uint8_t* e = expected->st[i];
			printf("  st(%d) (register %d, tag %s): found %02x%02x "
				"%02x%02x%02x%02x%02x%02x%02x%02x, expected %02x%02x "
				"%02x%02x%02x%02x%02x%02x%02x%02x (%g)%s\n", i, physical,
				tag == 0 ? "valid" : tag == 1 ? "zero" : tag == 2 ? "special"
					: "empty",
				f[9], f[8], f[7], f[6], f[5], f[4], f[3], f[2], f[1], f[0],
				e[9], e[8], e[7], e[6], e[5], e[4], e[3], e[2], e[1], e[0],
				in->st[7 - i],
				f[9] == 0xff && f[8] == 0xff && f[7] == 0xc0 && f[6] == 0
					&& f[0] == 0 ? ": the real indefinite QNaN" : "");
		}
	}
	for (int i = 0; sHasSSE2 && i < 8; i++) {
		if (memcmp(in->xmm[i], out->xmm[i], 16) == 0)
			continue;
		printf("  xmm%d: found %02x %02x %02x %02x ... %02x, expected %02x "
			"%02x %02x %02x ... %02x\n", i, out->xmm[i][0], out->xmm[i][1],
			out->xmm[i][2], out->xmm[i][3], out->xmm[i][15], in->xmm[i][0],
			in->xmm[i][1], in->xmm[i][2], in->xmm[i][3], in->xmm[i][15]);
	}
	fflush(stdout);
	pthread_mutex_unlock(&sPrintLock);
	return false;
}


// #pragma mark - system calls


/*	These run with the x87 registers loaded and so must not use them: they
	are built for the general registers only.
*/
#define NO_X87	__attribute__((noinline, target("general-regs-only")))

static system_info sLoadedInfo;


NO_X87 static void
enter_get_system_info(void* argument)
{
	get_system_info((system_info*)argument);
}


NO_X87 static void
enter_system_time(void* argument)
{
	/* the commpage's, no kernel entry: the control */
	*(volatile bigtime_t*)argument = system_time();
}


NO_X87 static void
enter_real_time_clock(void* argument)
{
	*(volatile uint32*)argument = real_time_clock();
}


NO_X87 static void
enter_thread_info(void* argument)
{
	get_thread_info(find_thread(NULL), (thread_info*)argument);
}


NO_X87 static void
enter_team_usage(void* argument)
{
	get_team_usage_info(B_CURRENT_TEAM, B_TEAM_USAGE_SELF,
		(team_usage_info*)argument);
}


NO_X87 static void
enter_area(void* argument)
{
	void* address;
	area_id area = create_area("x87 test", &address, B_ANY_ADDRESS,
		PAGE_COUNT * B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (area >= 0) {
		for (int i = 0; i < PAGE_COUNT; i++)
			((volatile char*)address)[i * B_PAGE_SIZE] = 1;
		delete_area(area);
	}
	(void)argument;
}


NO_X87 static void
enter_stat(void* argument)
{
	stat("/boot/system", (struct stat*)argument);
}


NO_X87 static void
enter_statvfs(void* argument)
{
	statvfs("/boot", (struct statvfs*)argument);
}


NO_X87 static void
enter_fs_info(void* argument)
{
	fs_stat_dev(dev_for_path("/boot"), (fs_info*)argument);
}


NO_X87 static void
enter_write(void* argument)
{
	int fd = *(int*)argument;
	char buffer[512];
	for (unsigned i = 0; i < sizeof(buffer); i++)
		buffer[i] = (char)i;
	pwrite(fd, buffer, sizeof(buffer), 0);
	fsync(fd);
}


NO_X87 static void
enter_read(void* argument)
{
	int fd = *(int*)argument;
	char buffer[512];
	pread(fd, buffer, sizeof(buffer), 0);
}


static int32
idle_thread(void* argument)
{
	(void)argument;
	return 0;
}


NO_X87 static void
enter_thread_spawn(void* argument)
{
	thread_id thread = spawn_thread(idle_thread, "x87 test", B_NORMAL_PRIORITY,
		NULL);
	if (thread >= 0) {
		status_t result;
		wait_for_thread(thread, &result);
	}
	(void)argument;
}


NO_X87 static void
enter_snooze(void* argument)
{
	snooze(2000);
	(void)argument;
}


NO_X87 static void
enter_sem(void* argument)
{
	sem_id sem = create_sem(1, "x87 test");
	if (sem >= 0) {
		acquire_sem(sem);
		release_sem(sem);
		delete_sem(sem);
	}
	(void)argument;
}


static bool
run_syscall_checks(void)
{
	static union {
		system_info		system;
		thread_info		thread;
		team_usage_info	usage;
		struct stat		stat;
		struct statvfs	statvfs;
		fs_info			fs;
		bigtime_t		time;
		char			space[1024];
	} buffer;
	char path[64];
	snprintf(path, sizeof(path), "/tmp/x87_state_kernel_entry_test.%d",
		(int)getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return false;
	}

	const struct {
		const char*		name;
		entry_function	function;
		void*			argument;
	} kEntries[] = {
		{ "system_time() (commpage, no kernel entry)", enter_system_time,
			&buffer },
		{ "get_system_info()", enter_get_system_info, &sLoadedInfo },
		{ "real_time_clock()", enter_real_time_clock, &buffer },
		{ "get_thread_info()", enter_thread_info, &buffer },
		{ "get_team_usage_info()", enter_team_usage, &buffer },
		{ "create_area(), page faults, delete_area()", enter_area, NULL },
		{ "stat()", enter_stat, &buffer },
		{ "statvfs()", enter_statvfs, &buffer },
		{ "fs_stat_dev()", enter_fs_info, &buffer },
		{ "pwrite(), fsync()", enter_write, &fd },
		{ "pread()", enter_read, &fd },
		{ "spawn_thread(), wait_for_thread()", enter_thread_spawn, NULL },
		{ "snooze()", enter_snooze, NULL },
		{ "create_sem() ... delete_sem()", enter_sem, NULL },
	};

	uint16_t control = sUnmaskInvalid ? 0x037e : 0x037f;
	struct state in;
	struct x87_image expected;
	struct result out;
	system_info info;
	bool passed = true;

	get_system_info(&info);
	for (size_t i = 0; i < sizeof(kEntries) / sizeof(kEntries[0]); i++) {
		int failures = 0;
		const int kRounds = 20;
		for (int round = 0; round < kRounds; round++) {
			fill_state(&in, i, round);
			reference_image(&in, &expected);
			memset(&out, 0, sizeof(out));
			x87_step_call(&in, &out, kEntries[i].function,
				kEntries[i].argument, control);
			/* xmm is not loaded here */
			memcpy(out.xmm, in.xmm, sizeof(in.xmm));
			if (failures == 0) {
				if (!check_result(kEntries[i].name, 0, round, &in, &expected,
						&out)) {
					failures++;
				}
			} else if (out.x87.tags != expected.tags
				|| memcmp(out.x87.st, expected.st, sizeof(out.x87.st)) != 0) {
				failures++;
			}
		}
		printf("%s %s: x87 state %s in %d of %d calls\n",
			failures == 0 ? "ok  " : "FAIL", kEntries[i].name,
			failures == 0 ? "intact" : "changed",
			failures == 0 ? kRounds : failures, kRounds);
		if (failures != 0 && kEntries[i].function == enter_get_system_info) {
			/* what the kernel itself read with the registers full */
			printf("  get_system_info() then returned used_pages %llu, "
				"cached_pages %llu, max_pages %llu, needed_memory %llu; "
				"with the registers empty: %llu, %llu, %llu, %llu\n",
				(unsigned long long)sLoadedInfo.used_pages,
				(unsigned long long)sLoadedInfo.cached_pages,
				(unsigned long long)sLoadedInfo.max_pages,
				(unsigned long long)sLoadedInfo.needed_memory,
				(unsigned long long)info.used_pages,
				(unsigned long long)info.cached_pages,
				(unsigned long long)info.max_pages,
				(unsigned long long)info.needed_memory);
		}
		if (failures != 0)
			passed = false;
	}

	close(fd);
	unlink(path);
	return passed;
}


// #pragma mark - preemption and page faults


static void*
preempt_thread(void* data)
{
	long thread = (long)data;
	unsigned long steps = 0;
	uint16_t control = sUnmaskInvalid ? 0x037e : 0x037f;
	struct state in;
	struct x87_image expected;
	struct result out;

	while (!sStop) {
		fill_state(&in, thread, steps);
		reference_image(&in, &expected);
		memset(&out, 0, sizeof(out));

		char* pages = mmap(NULL, PAGE_COUNT * 4096, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (pages == MAP_FAILED) {
			/* the workload next to us may have used up the memory */
			snooze(10000);
			continue;
		}
		long spins = 1000 + (steps % 7) * 300000;
		if (sHasSSE2)
			x87_xmm_step_faults(&in, &out, pages, spins, control);
		else
			x87_step_faults(&in, &out, pages, spins, control);
		munmap(pages, PAGE_COUNT * 4096);

		if (!check_result("preempt", thread, steps, &in, &expected, &out)) {
			sFailed = true;
			sStop = true;
			break;
		}
		steps++;
	}

	return (void*)steps;
}


static bool
run_preempt_checks(int seconds, int threadCount)
{
	pthread_t threads[256];
	if (threadCount > 256)
		threadCount = 256;

	int started = 0;
	for (long i = 0; i < threadCount; i++) {
		if (pthread_create(&threads[i], NULL, preempt_thread, (void*)i) != 0)
			break;
		started++;
	}

	bigtime_t end = system_time() + seconds * 1000000LL;
	while (!sStop && system_time() < end)
		snooze(50000);
	sStop = true;

	unsigned long steps = 0;
	for (int i = 0; i < started; i++) {
		void* result;
		pthread_join(threads[i], &result);
		steps += (unsigned long)result;
	}

	printf("%s preempt: %d threads, %lu steps with %d page faults each in "
		"%lld ms\n", sFailed ? "FAIL" : "ok  ", started, steps, PAGE_COUNT,
		(long long)((system_time() - sStartTime) / 1000));
	return !sFailed && started > 0;
}


int
main(int argc, char** argv)
{
	int seconds = 20;
	int threadCount = 0;
	const char* mode = "all";

	int option;
	while ((option = getopt(argc, argv, "s:t:m:u")) != -1) {
		switch (option) {
			case 's':
				seconds = atoi(optarg);
				break;
			case 't':
				threadCount = atoi(optarg);
				break;
			case 'm':
				mode = optarg;
				break;
			case 'u':
				sUnmaskInvalid = true;
				break;
			default:
				fprintf(stderr, "usage: %s [-s seconds] [-t threads] "
					"[-m all|syscall|preempt] [-u]\n", argv[0]);
				return 2;
		}
	}

	unsigned int eax, ebx, ecx, edx;
	if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) != 0)
		sHasSSE2 = (edx & bit_SSE2) != 0;
	if (threadCount <= 0) {
		system_info info;
		get_system_info(&info);
		threadCount = (int)info.cpu_count * 2;
	}

	setvbuf(stdout, NULL, _IOLBF, 0);
	sStartTime = system_time();

	bool passed = true;
	bool preempt = strcmp(mode, "all") == 0 || strcmp(mode, "preempt") == 0;
	if (strcmp(mode, "all") == 0 || strcmp(mode, "syscall") == 0)
		passed = run_syscall_checks() && passed;
	if (preempt)
		passed = run_preempt_checks(seconds, threadCount) && passed;

	if (!passed) {
		printf("FAIL: the kernel changed the x87 state of a thread\n");
		return 1;
	}

	printf("PASS: the x87 registers%s were kept across every kernel entry\n",
		preempt && sHasSSE2 ? " and xmm0-xmm7" : "");
	return 0;
}

#endif	/* __i386__ */
