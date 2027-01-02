/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	x86_64_fault_address_test: the fault address in a SIGSEGV context is
	the one of the fault that raised the signal.

	The kernel used to read CR2 when it built the signal frame. The page
	fault handler runs with interrupts enabled and may be preempted, and
	every page fault on that CPU in the meantime, another thread's or the
	kernel's, changes CR2. Here threads fault on addresses of their own
	while others keep the CPUs busy with page faults, and every signal
	context is compared with the address that faulted.

	Run without arguments.
*/


#include <OS.h>

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>


#define FAULTING_THREADS	8
#define BUSY_THREADS		4
#define ROUNDS				20000
#define BUSY_BYTES			(1024 * 1024)


// Loads from the address in RDI; the handler resumes at fault_load_end.
extern int fault_load(const volatile void* address);
extern char fault_load_end[];

__asm__(
	".text\n"
	".globl fault_load, fault_load_end\n"
	"fault_load:\n"
	"	movl (%rdi), %eax\n"
	"fault_load_end:\n"
	"	ret\n"
);


static char* sReserved;
static volatile int sStop;
static __thread unsigned long tFaultAddress;
static __thread int tFaults;


static void
segv_handler(int signal, siginfo_t* info, void* _context)
{
	ucontext_t* context = (ucontext_t*)_context;
	tFaultAddress = context->uc_mcontext.fpu.fp_fxsave.fault_address;
	tFaults++;
	context->uc_mcontext.rip = (unsigned long)fault_load_end;
}


static void*
faulting_thread(void* _index)
{
	long index = (long)_index;
	long wrong = 0;
	for (int i = 0; i < ROUNDS; i++) {
		char* address = sReserved
			+ (index * 16 + i % 16) * B_PAGE_SIZE + (i % 61) * 64;
		tFaultAddress = 0;
		int faults = tFaults;
		fault_load(address);
		if (tFaults != faults + 1) {
			printf("  thread %ld: no fault at %p\n", index, address);
			return (void*)(long)ROUNDS;
		}
		if (tFaultAddress != (unsigned long)address) {
			if (wrong < 3) {
				printf("  thread %ld: context has %#lx, the fault was at %p\n",
					index, tFaultAddress, address);
			}
			wrong++;
		}
	}
	return (void*)wrong;
}


static void*
busy_thread(void* _unused)
{
	// Fresh anonymous pages: each first touch is a page fault.
	while (!sStop) {
		char* memory = mmap(NULL, BUSY_BYTES, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (memory == MAP_FAILED)
			continue;
		for (int offset = 0; offset < BUSY_BYTES; offset += B_PAGE_SIZE)
			memory[offset] = 1;
		munmap(memory, BUSY_BYTES);
	}
	return NULL;
}


int
main()
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = segv_handler;
	action.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &action, NULL);

	size_t reservedBytes = FAULTING_THREADS * 16 * B_PAGE_SIZE;
	sReserved = mmap(NULL, reservedBytes, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sReserved == MAP_FAILED) {
		printf("FAIL: mmap\n");
		return 1;
	}

	pthread_t busy[BUSY_THREADS], faulting[FAULTING_THREADS];
	for (long i = 0; i < BUSY_THREADS; i++)
		pthread_create(&busy[i], NULL, busy_thread, NULL);
	for (long i = 0; i < FAULTING_THREADS; i++)
		pthread_create(&faulting[i], NULL, faulting_thread, (void*)i);

	long wrong = 0;
	for (int i = 0; i < FAULTING_THREADS; i++) {
		void* result;
		pthread_join(faulting[i], &result);
		wrong += (long)result;
	}
	sStop = 1;
	for (int i = 0; i < BUSY_THREADS; i++)
		pthread_join(busy[i], NULL);

	printf("%d faults, %ld with the wrong address in the context\n",
		FAULTING_THREADS * ROUNDS, wrong);
	if (wrong != 0) {
		printf("FAIL\n");
		return 1;
	}
	printf("all passed\n");
	return 0;
}
