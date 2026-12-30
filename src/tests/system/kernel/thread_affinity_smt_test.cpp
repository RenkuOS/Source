/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that a thread whose CPU mask has a single CPU runs on that CPU
	and on no other, in particular not on another hardware thread of the
	same core (SMT, hyper-threading): the CPUs of a core share a run queue,
	and a mask used to select the core only.

	The thread finds out where it runs with the CPUID instruction (the
	initial APIC ID of the CPU that executes it), so this is for x86 only.

	1. The main thread binds itself to each CPU in turn, on an idle system.
	2. The same while unbound threads keep all CPUs busy, so that the bound
	   thread is preempted and put back into the run queue.
	3. Running threads are bound to each CPU in turn by another thread; they
	   have to be there after kGracePeriod.

	Run it with several hardware threads per core, in QEMU for instance with
	"-smp 8,sockets=1,cores=4,threads=2". With one CPU per core it checks
	the choice of the core only, and says so.

	Usage: thread_affinity_smt_test [rounds]
	Exit status: 0 PASS (or SKIP), 1 FAIL.
*/


#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>


extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);
#if defined(__i386__) || defined(__x86_64__)
extern "C" status_t _kern_get_cpuid(cpuid_info* info, uint32 eax, uint32 cpu);
#endif


#if defined(__i386__) || defined(__x86_64__)


static const int32 kMaxCPUs = 64;
static const int32 kMaxAPICIDs = 256;
static const bigtime_t kBoundTime = 30000;
static const bigtime_t kGracePeriod = 100000;
static const int32 kRunners = 4;

static int32 sCPUCount;
static int32 sCPUForAPICID[kMaxAPICIDs];
static int32 sCoreOfCPU[kMaxCPUs];
static volatile bool sStop;

struct Runner {
	thread_id		thread;
	int32			target;
		// CPU the thread has to run on, -1 while it is being changed
	bigtime_t		since;
	int32			samples;
	int32			elsewhere;
	int32			lastWrongCPU;
};

static Runner sRunners[kRunners];


static inline uint32
current_apic_id()
{
	uint32 eax, ebx, ecx, edx;
#ifdef __x86_64__
	__asm__ __volatile__("cpuid"
		: "=a" (eax), "=b" (ebx), "=c" (ecx), "=d" (edx)
		: "a" (1), "c" (0));
#else
	// %ebx is the PIC register
	__asm__ __volatile__("xchgl %%ebx, %%esi; cpuid; xchgl %%ebx, %%esi"
		: "=a" (eax), "=S" (ebx), "=c" (ecx), "=d" (edx)
		: "a" (1), "c" (0));
#endif
	(void)eax;
	(void)ecx;
	(void)edx;
	return ebx >> 24;
}


static inline int32
current_cpu()
{
	return sCPUForAPICID[current_apic_id()];
}


static status_t
set_affinity(thread_id thread, int32 cpu)
{
	// more than any CPUSet: the kernel takes its size from the front
	uint32 mask[64];
	if (cpu < 0) {
		memset(mask, 0xff, sizeof(mask));
	} else {
		memset(mask, 0, sizeof(mask));
		mask[cpu / 32] |= 1u << (cpu % 32);
	}
	return _kern_set_thread_affinity(thread, mask, sizeof(mask));
}


static status_t
spinner(void*)
{
	volatile uint64 count = 0;
	while (!sStop)
		count++;
	return B_OK;
}


static status_t
runner(void* data)
{
	Runner* self = (Runner*)data;
	while (!sStop) {
		int32 target = atomic_get(&self->target);
		bigtime_t since = self->since;
		int32 cpu = current_cpu();
		bigtime_t now = system_time();
		if (target < 0 || atomic_get(&self->target) != target
			|| self->since != since || now - since < kGracePeriod) {
			continue;
		}
		atomic_add(&self->samples, 1);
		if (cpu != target) {
			atomic_add(&self->elsewhere, 1);
			self->lastWrongCPU = cpu;
		}
	}
	return B_OK;
}


/*!	Binds the calling thread to each CPU in turn and counts how often it
	finds itself on another one.
*/
static int32
bind_self(const char* phase, int32 rounds)
{
	int32 failures = 0;
	int32 samples = 0;
	int32 sameCore = 0;
	for (int32 round = 0; round < rounds; round++) {
		for (int32 i = 0; i < sCPUCount; i++) {
			// not in order, so that the next CPU is not always the sibling
			int32 cpu = (i * 3 + round) % sCPUCount;
			status_t status = set_affinity(0, cpu);
			if (status != B_OK) {
				printf("%s: set_thread_affinity(CPU %" B_PRId32 "): %s\n",
					phase, cpu, strerror(status));
				failures++;
				continue;
			}

			int32 elsewhere = 0;
			int32 wrongCPU = -1;
			int32 count = 0;
			bigtime_t end = system_time() + kBoundTime;
			while (system_time() < end) {
				int32 current = current_cpu();
				count++;
				if (current != cpu) {
					elsewhere++;
					wrongCPU = current;
				}
				// be rescheduled in every way now and then
				if (count % 512 == 0)
					snooze(200);
				else if (count % 128 == 0)
					sched_yield();
			}
			samples += count;
			if (elsewhere > 0) {
				bool sibling = wrongCPU >= 0
					&& sCoreOfCPU[wrongCPU] == sCoreOfCPU[cpu];
				if (sibling)
					sameCore++;
				if (failures < 8) {
					printf("%s: bound to CPU %" B_PRId32 ", but ran on CPU %"
						B_PRId32 " (%s core) in %" B_PRId32 " of %" B_PRId32
						" samples\n", phase, cpu, wrongCPU,
						sibling ? "same" : "another", elsewhere, count);
				}
				failures++;
			}
		}
	}
	printf("%s: %" B_PRId32 " bindings, %" B_PRId32 " samples, %" B_PRId32
		" bindings not honoured (%" B_PRId32 " of them within the core)\n",
		phase, rounds * sCPUCount, samples, failures, sameCore);
	set_affinity(0, -1);
	return failures;
}


static int32
bind_others(int32 rounds)
{
	for (int32 i = 0; i < kRunners; i++) {
		sRunners[i].target = -1;
		sRunners[i].thread = spawn_thread(runner, "bound runner",
			B_NORMAL_PRIORITY, &sRunners[i]);
		if (sRunners[i].thread < 0) {
			printf("others: spawn_thread(): %s\n",
				strerror(sRunners[i].thread));
			return 1;
		}
		resume_thread(sRunners[i].thread);
	}

	int32 failures = 0;
	for (int32 round = 0; round < rounds * sCPUCount; round++) {
		for (int32 i = 0; i < kRunners; i++) {
			Runner& runner = sRunners[i];
			int32 cpu = (round + i * 3) % sCPUCount;
			atomic_set(&runner.target, -1);
			status_t status = set_affinity(runner.thread, cpu);
			if (status != B_OK) {
				printf("others: set_thread_affinity(%" B_PRId32 ", CPU %"
					B_PRId32 "): %s\n", runner.thread, cpu, strerror(status));
				failures++;
				continue;
			}
			runner.since = system_time();
			atomic_set(&runner.target, cpu);
		}
		snooze(kGracePeriod + 2 * kBoundTime);
	}

	sStop = true;
	int32 samples = 0;
	int32 elsewhere = 0;
	for (int32 i = 0; i < kRunners; i++) {
		status_t result;
		wait_for_thread(sRunners[i].thread, &result);
		samples += sRunners[i].samples;
		elsewhere += sRunners[i].elsewhere;
		if (sRunners[i].elsewhere > 0) {
			printf("others: thread %" B_PRId32 " ran outside its mask in %"
				B_PRId32 " of %" B_PRId32 " samples, last on CPU %" B_PRId32
				"\n", sRunners[i].thread, sRunners[i].elsewhere,
				sRunners[i].samples, sRunners[i].lastWrongCPU);
			failures++;
		}
	}
	printf("others: %" B_PRId32 " threads, %" B_PRId32 " samples, %" B_PRId32
		" outside the mask\n", kRunners, samples, elsewhere);
	if (samples == 0) {
		printf("others: no samples\n");
		failures++;
	}
	sStop = false;
	return failures;
}


int
main(int argc, char** argv)
{
	int32 rounds = argc > 1 ? atoi(argv[1]) : 4;
	if (rounds < 1)
		rounds = 1;

	system_info info;
	get_system_info(&info);
	sCPUCount = info.cpu_count;
	if (sCPUCount < 2 || sCPUCount > kMaxCPUs) {
		printf("SKIP: needs 2 to %" B_PRId32 " CPUs\n", kMaxCPUs);
		return 0;
	}

	// which CPU has which APIC ID
	for (int32 i = 0; i < kMaxAPICIDs; i++)
		sCPUForAPICID[i] = -1;
	for (int32 cpu = 0; cpu < sCPUCount; cpu++) {
		// (the syscall: libroot's get_cpuid() asks the CPU it happens to run
		// on, whatever CPU it is given)
		cpuid_info cpuid;
		if (_kern_get_cpuid(&cpuid, 1, cpu) != B_OK) {
			printf("SKIP: get_cpuid() failed for CPU %" B_PRId32 "\n", cpu);
			return 0;
		}
		uint32 apicID = cpuid.regs.ebx >> 24;
		if (sCPUForAPICID[apicID] >= 0) {
			printf("SKIP: CPUs %" B_PRId32 " and %" B_PRId32 " have the "
				"same initial APIC ID\n", sCPUForAPICID[apicID], cpu);
			return 0;
		}
		sCPUForAPICID[apicID] = cpu;
	}

	// which CPUs share a core
	static cpu_topology_node_info nodes[kMaxCPUs * 4];
	uint32 nodeCount = kMaxCPUs * 4;
	int32 core = -1;
	int32 sharedCores = 0;
	int32 cpusOfCore = 0;
	for (int32 cpu = 0; cpu < kMaxCPUs; cpu++)
		sCoreOfCPU[cpu] = -1 - cpu;
	if (get_cpu_topology_info(nodes, &nodeCount) == B_OK) {
		// a core's node is followed by the nodes of its hardware threads
		for (uint32 i = 0; i < nodeCount; i++) {
			if (nodes[i].type == B_TOPOLOGY_CORE) {
				core++;
				cpusOfCore = 0;
			} else if (nodes[i].type == B_TOPOLOGY_SMT && core >= 0
				&& nodes[i].id < (uint32)kMaxCPUs) {
				sCoreOfCPU[nodes[i].id] = core;
				if (++cpusOfCore == 2)
					sharedCores++;
			}
		}
	}

	printf("thread_affinity_smt_test: %" B_PRId32 " CPUs, %" B_PRId32
		" cores, %" B_PRId32 " of them with several CPUs\n", sCPUCount,
		core + 1, sharedCores);
	if (sharedCores == 0) {
		printf("note: one CPU per core, masks within a core are not "
			"tested\n");
	}
	fflush(stdout);

	int32 failures = bind_self("idle", rounds);
	fflush(stdout);

	// keep every CPU busy
	static thread_id spinners[kMaxCPUs * 2];
	int32 spinnerCount = sCPUCount * 2;
	for (int32 i = 0; i < spinnerCount; i++) {
		spinners[i] = spawn_thread(spinner, "spinner", B_NORMAL_PRIORITY,
			NULL);
		resume_thread(spinners[i]);
	}
	failures += bind_self("loaded", rounds);
	fflush(stdout);
	sStop = true;
	for (int32 i = 0; i < spinnerCount; i++) {
		status_t result;
		wait_for_thread(spinners[i], &result);
	}
	sStop = false;

	failures += bind_others(rounds);

	if (failures > 0) {
		printf("FAIL: %" B_PRId32 " failures\n", failures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}


#else	// !x86


int
main()
{
	printf("SKIP: the thread can't tell which CPU it runs on on this "
		"architecture\n");
	return 0;
}


#endif
