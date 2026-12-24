/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that code freshly written to a file is what the CPU runs once the
	file is mapped executable.

	Each round, a writer thread writes pages of tiny functions to a new file
	(through the file cache, so the CPU writes them), then the main thread maps
	the file executable and calls some functions of every page, each of which
	must return a value that is new in this round. Data left in a data cache,
	or old instructions left in an instruction cache, show up as a value of an
	earlier round, a crash or an illegal instruction.

	Then the same check, JIT style, in anonymous memory: one thread on each
	CPU, pinned to it, runs the code each time it changed. A different thread
	changes it every round, once through mprotect() (writable, then
	executable), and once in place in writable and executable memory, made
	visible with clear_caches() or __builtin___clear_cache() as a JIT does.

	exec_coherency_test [rounds] [pages] [directory]
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <OS.h>
#include <image.h>


static const int kPageSize = B_PAGE_SIZE;

#if defined(__arm__) || defined(__aarch64__) || defined(__i386__) \
	|| defined(__x86_64__)
#	define SUPPORTED_ARCHITECTURE
#endif


#ifdef SUPPORTED_ARCHITECTURE


// ARM: movw r0, #value; bx lr - ARM64: movz w0, #value; ret
// x86: mov eax, value; ret; padding
static const int kFunctionSize = 8;
static const int kFunctionsPerPage = kPageSize / kFunctionSize;
static const int kCalledEvery = 17;

static __thread sigjmp_buf sJump;
static __thread volatile int sSignal;
static volatile bool sStop;

extern "C" int _kern_get_cpu();
extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static void
on_signal(int signal)
{
	sSignal = signal;
	siglongjmp(sJump, 1);
}


static uint32_t
value_for(int round, int page, int function)
{
	return (uint32_t)((round * 131 + page * 7 + function) & 0xffff);
}


static void
write_function(uint8_t* code, uint32_t value)
{
#if defined(__arm__)
	uint32_t instructions[2] = {
		0xe3000000 | ((value & 0xf000) << 4) | (value & 0x0fff),
		0xe12fff1e
	};
	memcpy(code, instructions, sizeof(instructions));
#elif defined(__aarch64__)
	uint32_t instructions[2] = {
		0x52800000 | (value << 5),
		0xd65f03c0
	};
	memcpy(code, instructions, sizeof(instructions));
#else
	code[0] = 0xb8;
	memcpy(code + 1, &value, 4);
	code[5] = 0xc3;
	code[6] = 0xcc;
	code[7] = 0xcc;
#endif
}


struct WriteJob {
	const char*	path;
	int			round;
	int			pages;
	int			result;
};


static void*
write_file(void* data)
{
	WriteJob* job = (WriteJob*)data;
	job->result = -1;

	int fd = open(job->path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0)
		return NULL;

	uint8_t* page = (uint8_t*)malloc(kPageSize);
	for (int p = 0; p < job->pages; p++) {
		for (int f = 0; f < kFunctionsPerPage; f++)
			write_function(page + f * kFunctionSize, value_for(job->round, p, f));
		if (write(fd, page, kPageSize) != kPageSize) {
			free(page);
			close(fd);
			return NULL;
		}
	}
	free(page);
	close(fd);
	job->result = 0;
	return NULL;
}


/*!	Keeps another CPU busy, so that the writer and the caller do not always
	run on the same one.
*/
static void*
spin(void*)
{
	volatile uint32_t sum = 0;
	while (!sStop) {
		for (int i = 0; i < 100000; i++)
			sum += i;
		snooze(500);
	}
	return NULL;
}


//	#pragma mark - JIT style


struct JitTest {
	uint8_t*			protectCode;
		// changed between mprotect() to writable and back to executable
	uint8_t*			flushCode;
		// writable and executable, changed in place
	int					rounds;
	int					threads;
	int32				cpus;
	pthread_barrier_t	barrier;
	int32				calls;
	int32				wrong;
	int32				crashes;
};

struct JitThread {
	JitTest*			test;
	int					index;
};


static void
write_jit_code(uint8_t* code, int round, int step)
{
	for (int f = 0; f < kFunctionsPerPage; f++)
		write_function(code + f * kFunctionSize, value_for(round, step, f));
}


static void
run_jit_code(JitTest* test, const uint8_t* code, int round, int step)
{
	atomic_add(&test->calls, kFunctionsPerPage);
	for (int f = 0; f < kFunctionsPerPage; f++) {
		uint32_t (*function)() = (uint32_t (*)())(code + f * kFunctionSize);
		uint32_t expected = value_for(round, step, f);
		if (sigsetjmp(sJump, 1) != 0) {
			if (atomic_add(&test->crashes, 1) < 10) {
				printf("JIT round %d, step %d, function %d, CPU %" B_PRId32
					": signal %d\n", round, step, f, (int32)_kern_get_cpu(),
					sSignal);
			}
			continue;
		}
		uint32_t value = function();
		if (value != expected && atomic_add(&test->wrong, 1) < 10) {
			printf("JIT round %d, step %d, function %d, CPU %" B_PRId32 ": %#"
				B_PRIx32 " instead of %#" B_PRIx32 "\n", round, step, f,
				(int32)_kern_get_cpu(), value, expected);
		}
	}
}


/*!	Waits until every thread got here. After it, the code changed by another
	CPU can be run: the barrier's syscalls, and on ARM64 the ISB, are the
	context synchronization the architecture requires on this CPU.
*/
static void
jit_sync(JitTest* test)
{
	pthread_barrier_wait(&test->barrier);
#if defined(__aarch64__)
	asm volatile("isb" : : : "memory");
#endif
}


static void*
jit_thread(void* data)
{
	JitThread* self = (JitThread*)data;
	JitTest* test = self->test;

	uint32 mask[64];
		// more than any CPUSet: the kernel takes its size from the front
	memset(mask, 0, sizeof(mask));
	int32 cpu = self->index % test->cpus;
	mask[cpu / 32] |= 1u << (cpu % 32);
	if (_kern_set_thread_affinity(find_thread(NULL), mask, sizeof(mask))
			!= B_OK) {
		fprintf(stderr, "could not pin a thread to CPU %" B_PRId32 "\n", cpu);
	}

	for (int round = 0; round < test->rounds; round++) {
		bool writer = round % test->threads == self->index;
		if (writer) {
			if (mprotect(test->protectCode, kPageSize, PROT_READ | PROT_WRITE)
					!= 0) {
				fprintf(stderr, "mprotect(): %s\n", strerror(errno));
				exit(1);
			}
			write_jit_code(test->protectCode, round, 0);
			if (mprotect(test->protectCode, kPageSize, PROT_READ | PROT_EXEC)
					!= 0) {
				fprintf(stderr, "mprotect(): %s\n", strerror(errno));
				exit(1);
			}
		}
		jit_sync(test);
		run_jit_code(test, test->protectCode, round, 0);

		if (writer) {
			write_jit_code(test->flushCode, round, 1);
			if (round % 2 == 0) {
				clear_caches(test->flushCode, kPageSize,
					B_FLUSH_DCACHE | B_INVALIDATE_ICACHE);
			} else {
				__builtin___clear_cache((char*)test->flushCode,
					(char*)test->flushCode + kPageSize);
			}
		}
		jit_sync(test);
		run_jit_code(test, test->flushCode, round, 1);
	}
	return NULL;
}


/*!	Runs the JIT style rounds with one thread per CPU (at least two), and
	adds the calls and failures to the counts.
*/
static int
jit_test(int rounds, long& calls, long& wrong, long& crashes)
{
	JitTest test;
	memset(&test, 0, sizeof(test));
	system_info info;
	get_system_info(&info);
	test.cpus = info.cpu_count;
	test.threads = test.cpus < 2 ? 2 : test.cpus;
	test.rounds = rounds;

	void* protectCode = mmap(NULL, kPageSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void* flushCode = mmap(NULL, kPageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (protectCode == MAP_FAILED || flushCode == MAP_FAILED) {
		fprintf(stderr, "could not map the JIT code: %s\n", strerror(errno));
		return 1;
	}
	test.protectCode = (uint8_t*)protectCode;
	test.flushCode = (uint8_t*)flushCode;
	pthread_barrier_init(&test.barrier, NULL, test.threads);

	pthread_t* threads = new pthread_t[test.threads];
	JitThread* data = new JitThread[test.threads];
	for (int i = 0; i < test.threads; i++) {
		data[i].test = &test;
		data[i].index = i;
		pthread_create(&threads[i], NULL, jit_thread, &data[i]);
	}
	for (int i = 0; i < test.threads; i++)
		pthread_join(threads[i], NULL);

	delete[] threads;
	delete[] data;
	pthread_barrier_destroy(&test.barrier);
	munmap(protectCode, kPageSize);
	munmap(flushCode, kPageSize);

	printf("JIT: %d rounds on %d threads, %" B_PRId32 " calls: %" B_PRId32
		" wrong values, %" B_PRId32 " crashes\n", rounds, test.threads,
		test.calls, test.wrong, test.crashes);
	calls += test.calls;
	wrong += test.wrong;
	crashes += test.crashes;
	return 0;
}


//	#pragma mark -


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 1000;
	int pages = argc > 2 ? atoi(argv[2]) : 16;
	const char* directory = argc > 3 ? argv[3] : "/tmp";

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = on_signal;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGBUS, &action, NULL);

	pthread_t spinner;
	pthread_create(&spinner, NULL, spin, NULL);

	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/exec_coherency_test-%d.code", directory,
		(int)getpid());

	long wrong = 0;
	long crashes = 0;
	long calls = 0;
	for (int round = 0; round < rounds; round++) {
		unlink(path);

		WriteJob job = { path, round, pages, -1 };
		pthread_t writer;
		pthread_create(&writer, NULL, write_file, &job);
		pthread_join(writer, NULL);
		if (job.result != 0) {
			fprintf(stderr, "could not write %s: %s\n", path, strerror(errno));
			return 1;
		}

		int fd = open(path, O_RDONLY);
		void* code = mmap(NULL, pages * kPageSize, PROT_READ | PROT_EXEC,
			MAP_PRIVATE, fd, 0);
		close(fd);
		if (code == MAP_FAILED) {
			fprintf(stderr, "could not map %s: %s\n", path, strerror(errno));
			return 1;
		}

		for (int p = 0; p < pages; p++) {
			for (int f = 0; f < kFunctionsPerPage; f += kCalledEvery) {
				uint32_t (*function)() = (uint32_t (*)())((uint8_t*)code
					+ p * kPageSize + f * kFunctionSize);
				uint32_t expected = value_for(round, p, f);
				calls++;
				if (sigsetjmp(sJump, 1) != 0) {
					if (++crashes <= 10) {
						printf("round %d, page %d, function %d: signal %d\n",
							round, p, f, sSignal);
					}
					continue;
				}
				uint32_t value = function();
				if (value != expected && ++wrong <= 10) {
					printf("round %d, page %d, function %d: %#" B_PRIx32
						" instead of %#" B_PRIx32 "\n", round, p, f, value,
						expected);
				}
			}
		}
		munmap(code, pages * kPageSize);
	}

	sStop = true;
	pthread_join(spinner, NULL);
	unlink(path);

	printf("%d rounds of %d pages, %ld calls: %ld wrong values, %ld crashes\n",
		rounds, pages, calls, wrong, crashes);

	if (jit_test(rounds, calls, wrong, crashes) != 0)
		return 1;
	return wrong + crashes > 0 ? 1 : 0;
}


#else	// !SUPPORTED_ARCHITECTURE


int
main()
{
	printf("exec_coherency_test: no code to write for this architecture\n");
	return 0;
}


#endif
