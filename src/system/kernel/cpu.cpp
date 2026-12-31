/*
 * Copyright 2013, Paweł Dziepak, pdziepak@quarnos.org.
 * Copyright 2002-2008, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 *
 * Copyright 2002, Travis Geiselbrecht. All rights reserved.
 * Distributed under the terms of the NewOS License.
 */

/* This file contains the cpu functions (init, etc). */


#include <cpu.h>
#include <arch/cpu.h>
#include <arch/generic/user_memory.h>
#include <arch/system_info.h>

#include <string.h>

#include <KernelExport.h>

#include <cpufreq.h>
#include <cpuidle.h>

#include <boot/kernel_args.h>
#include <kscheduler.h>
#include <team.h>
#include <thread_types.h>
#include <util/AutoLock.h>
#include <util/ThreadAutoLock.h>


/* global per-cpu structure */
cpu_ent gCPU[SMP_MAX_CPUS];
CPUSet gCPUEnabled;

uint32 gCPUCacheLevelCount;
static cpu_topology_node sCPUTopology;

static cpufreq_module_info* sCPUPerformanceModule;
static cpuidle_module_info* sCPUIdleModule;
static int32 sDeepIdleBlocks;

static spinlock sSetCpuLock;


status_t
cpu_init(kernel_args *args)
{
	return arch_cpu_init(args);
}


status_t
cpu_init_percpu(kernel_args *args, int curr_cpu)
{
	return arch_cpu_init_percpu(args, curr_cpu);
}


status_t
cpu_init_post_vm(kernel_args *args)
{
	return arch_cpu_init_post_vm(args);
}


static void
load_cpufreq_module()
{
	void* cookie = open_module_list(CPUFREQ_MODULES_PREFIX);

	while (true) {
		char name[B_FILE_NAME_LENGTH];
		size_t nameLength = sizeof(name);
		cpufreq_module_info* current = NULL;

		if (read_next_module_name(cookie, name, &nameLength) != B_OK)
			break;

		if (get_module(name, (module_info**)&current) == B_OK) {
			dprintf("found cpufreq module: %s\n", name);

			if (sCPUPerformanceModule != NULL) {
				if (sCPUPerformanceModule->rank < current->rank) {
					put_module(sCPUPerformanceModule->info.name);
					sCPUPerformanceModule = current;
				} else
					put_module(name);
			} else
				sCPUPerformanceModule = current;
		}
	}

	close_module_list(cookie);

	if (sCPUPerformanceModule == NULL)
		dprintf("no valid cpufreq module found\n");
	else
		scheduler_update_policy();
}


static void
load_cpuidle_module()
{
	void* cookie = open_module_list(CPUIDLE_MODULES_PREFIX);

	while (true) {
		char name[B_FILE_NAME_LENGTH];
		size_t nameLength = sizeof(name);
		cpuidle_module_info* current = NULL;

		if (read_next_module_name(cookie, name, &nameLength) != B_OK)
			break;

		if (get_module(name, (module_info**)&current) == B_OK) {
			dprintf("found cpuidle module: %s\n", name);

			if (sCPUIdleModule != NULL) {
				if (sCPUIdleModule->rank < current->rank) {
					put_module(sCPUIdleModule->info.name);
					sCPUIdleModule = current;
				} else
					put_module(name);
			} else
				sCPUIdleModule = current;
		}
	}

	close_module_list(cookie);

	if (sCPUIdleModule == NULL)
		dprintf("no valid cpuidle module found\n");
}


status_t
cpu_init_post_modules(kernel_args *args)
{
	status_t result = arch_cpu_init_post_modules(args);
	if (result != B_OK)
		return result;

	load_cpufreq_module();
	load_cpuidle_module();
	return B_OK;
}


status_t
cpu_preboot_init_percpu(kernel_args *args, int curr_cpu)
{
	// set the cpu number in the local cpu structure so that
	// we can use it for get_current_cpu
	memset((void*)&gCPU[curr_cpu], 0, sizeof(gCPU[curr_cpu]));
	gCPU[curr_cpu].cpu_num = curr_cpu;
	gCPUEnabled.SetBitAtomic(curr_cpu);

	B_INITIALIZE_SPINLOCK(&gCPU[curr_cpu].irqs_lock);

	return arch_cpu_preboot_init_percpu(args, curr_cpu);
}


bigtime_t
cpu_get_active_time(int32 cpu)
{
	if (cpu < 0 || cpu > smp_get_num_cpus())
		return 0;

	bigtime_t activeTime;
	uint32 count;

	do {
		count = acquire_read_seqlock(&gCPU[cpu].active_time_lock);
		activeTime = gCPU[cpu].active_time;
	} while (!release_read_seqlock(&gCPU[cpu].active_time_lock, count));

	return activeTime;
}


uint64
cpu_frequency(int32 cpu)
{
	if (cpu < 0 || cpu >= smp_get_num_cpus())
		return 0;
	uint64 frequency = 0;
	arch_get_frequency(&frequency, cpu);
	return frequency;
}


void
clear_caches(void *address, size_t length, uint32 flags)
{
	// TODO: data cache
	if ((B_INVALIDATE_ICACHE & flags) != 0) {
		arch_cpu_sync_icache(address, length);
	}
}


static status_t
cpu_create_topology_node(cpu_topology_node* node, int32* maxID, int32 id)
{
	cpu_topology_level level = static_cast<cpu_topology_level>(node->level - 1);
	ASSERT(level >= 0);

	cpu_topology_node* newNode = new(std::nothrow) cpu_topology_node;
	if (newNode == NULL)
		return B_NO_MEMORY;
	node->children[id] = newNode;

	newNode->level = level;
	if (level != CPU_TOPOLOGY_SMT) {
		newNode->children_count = maxID[level - 1];
		newNode->children
			= new(std::nothrow) cpu_topology_node*[maxID[level - 1]];
		if (newNode->children == NULL)
			return B_NO_MEMORY;

		memset(newNode->children, 0,
			maxID[level - 1] * sizeof(cpu_topology_node*));
	} else {
		newNode->children_count = 0;
		newNode->children = NULL;
	}

	return B_OK;
}


static void
cpu_rebuild_topology_tree(cpu_topology_node* node, int32* lastID)
{
	if (node->children == NULL)
		return;

	int32 count = 0;
	for (int32 i = 0; i < node->children_count; i++) {
		if (node->children[i] == NULL)
			continue;

		if (count != i)
			node->children[count] = node->children[i];

		if (node->children[count]->level != CPU_TOPOLOGY_SMT)
			node->children[count]->id = lastID[node->children[count]->level]++;

		cpu_rebuild_topology_tree(node->children[count], lastID);
		count++;
	}
	node->children_count = count;
}


status_t
cpu_build_topology_tree(void)
{
	sCPUTopology.level = CPU_TOPOLOGY_LEVELS;

	int32 maxID[CPU_TOPOLOGY_LEVELS];
	memset(&maxID, 0, sizeof(maxID));

	const int32 kCPUCount = smp_get_num_cpus();
	for (int32 i = 0; i < kCPUCount; i++) {
		for (int32 j = 0; j < CPU_TOPOLOGY_LEVELS; j++)
			maxID[j] = max_c(maxID[j], gCPU[i].topology_id[j]);
	}

	for (int32 j = 0; j < CPU_TOPOLOGY_LEVELS; j++)
		maxID[j]++;

	sCPUTopology.children_count = maxID[CPU_TOPOLOGY_LEVELS - 1];
	sCPUTopology.children
		= new(std::nothrow) cpu_topology_node*[maxID[CPU_TOPOLOGY_LEVELS - 1]];
	if (sCPUTopology.children == NULL)
		return B_NO_MEMORY;
	memset(sCPUTopology.children, 0,
		maxID[CPU_TOPOLOGY_LEVELS - 1] * sizeof(cpu_topology_node*));

	for (int32 i = 0; i < kCPUCount; i++) {
		cpu_topology_node* node = &sCPUTopology;
		for (int32 j = CPU_TOPOLOGY_LEVELS - 1; j >= 0; j--) {
			int32 id = gCPU[i].topology_id[j];
			if (node->children[id] == NULL) {
				status_t result = cpu_create_topology_node(node, maxID, id);
				if (result != B_OK)
					return result;
			}

			node = node->children[id];
		}

		ASSERT(node->level == CPU_TOPOLOGY_SMT);
		node->id = i;
	}

	int32 lastID[CPU_TOPOLOGY_LEVELS];
	memset(&lastID, 0, sizeof(lastID));
	cpu_rebuild_topology_tree(&sCPUTopology, lastID);

	return B_OK;
}


const cpu_topology_node*
get_cpu_topology(void)
{
	return &sCPUTopology;
}


void
cpu_set_scheduler_mode(enum scheduler_mode mode)
{
	if (sCPUPerformanceModule != NULL)
		sCPUPerformanceModule->cpufreq_set_scheduler_mode(mode);
	if (sCPUIdleModule != NULL)
		sCPUIdleModule->cpuidle_set_scheduler_mode(mode);
}


status_t
increase_cpu_performance(int delta)
{
	if (sCPUPerformanceModule != NULL)
		return sCPUPerformanceModule->cpufreq_increase_performance(delta);
	return B_NOT_SUPPORTED;
}


status_t
decrease_cpu_performance(int delta)
{
	if (sCPUPerformanceModule != NULL)
		return sCPUPerformanceModule->cpufreq_decrease_performance(delta);
	return B_NOT_SUPPORTED;
}


void
cpu_idle(void)
{
#if KDEBUG
	if (!are_interrupts_enabled())
		panic("cpu_idle() called with interrupts disabled.");
#endif

	if (sCPUIdleModule != NULL && !cpu_deep_idle_blocked())
		sCPUIdleModule->cpuidle_idle();
	else
		arch_cpu_idle();
}


static void
wake_up_cpu(void* /*cookie*/, int /*cpu*/)
{
	// Nothing to do: receiving the call is what takes the CPU out of its
	// idle state, or out of the preparation for it.
}


/*!	Keeps all CPUs out of the C-states that the cpuidle module offers, and
	only allows the shallow arch_cpu_idle() (HLT), until
	cpu_unblock_deep_idle() is called. Calls nest.

	Needed on Intel Bay Trail and Cherry Trail: the P-Unit talks to the PMIC
	over a shared I2C bus to enter C6 or C7. While a driver holds the P-Unit
	semaphore of that bus, a CPU entering such a state hangs the SoC.

	The check in cpu_idle() runs with interrupts enabled, so it only saves
	work. A CPU can pass it, take the interrupt of call_all_cpus_sync() and
	still enter a deep state; the cpuidle module therefore has to call
	cpu_deep_idle_blocked() again where nothing can interrupt it any more,
	right before it enters the state.

	Returns when every CPU has left any state it was in.
*/
void
cpu_block_deep_idle(void)
{
	atomic_add(&sDeepIdleBlocks, 1);
	call_all_cpus_sync(&wake_up_cpu, NULL);
}


void
cpu_unblock_deep_idle(void)
{
	atomic_add(&sDeepIdleBlocks, -1);
}


/*!	For the cpuidle modules: whether they must stay out of deep C-states.
	The count is incremented before cpu_block_deep_idle() interrupts the
	CPUs, so a module that calls this with interrupts disabled, or after it
	has made sure that an interrupt takes it out of its preparation, sees
	every block that cpu_block_deep_idle() waits for.
*/
bool
cpu_deep_idle_blocked(void)
{
	return atomic_get(&sDeepIdleBlocks) != 0;
}


void
cpu_wait(int32* variable, int32 test)
{
	if (sCPUIdleModule != NULL)
		sCPUIdleModule->cpuidle_wait(variable, test);
	else
		arch_cpu_pause();
}


//	#pragma mark -


void
_user_clear_caches(void *address, size_t length, uint32 flags)
{
	// The maintenance runs on the caller's virtual addresses (arm64 cleans
	// them line by line): the range must be user memory, and a fault on a
	// page that isn't mapped must end the call instead of panicking. Bad
	// ranges are ignored silently, as clear_caches() has no result.
	if (length == 0 || !is_user_address_range(address, length))
		return;

	user_access([=] { clear_caches(address, length, flags); });
}


bool
_user_cpu_enabled(int32 cpu)
{
	if (cpu < 0 || cpu >= smp_get_num_cpus())
		return false;

	return !gCPU[cpu].disabled;
}


status_t
_user_set_cpu_enabled(int32 cpu, bool enabled)
{
	if (geteuid() != 0 || team_current_is_jailed())
		return B_PERMISSION_DENIED;

	return cpu_set_enabled(cpu, enabled);
}


status_t
cpu_set_enabled(int32 cpu, bool enabled)
{
	int32 i, count;

	if (cpu < 0 || cpu >= smp_get_num_cpus())
		return B_BAD_VALUE;

	// We need to lock here to make sure that no one can disable
	// the last CPU

	InterruptsSpinLocker locker(sSetCpuLock);

	if (!enabled) {
		// check if this is the last CPU to be disabled
		for (i = 0, count = 0; i < smp_get_num_cpus(); i++) {
			if (!gCPU[i].disabled)
				count++;
		}

		if (count == 1)
			return B_NOT_ALLOWED;
	}

	bool oldState = gCPU[cpu].disabled;

	if (oldState != !enabled)
		scheduler_set_cpu_enabled(cpu, enabled);

	if (!enabled) {
		if (smp_get_current_cpu() == cpu) {
			locker.Unlock();
			thread_yield();
			locker.Lock();
		}

		// someone reenabled the CPU while we were rescheduling
		if (!gCPU[cpu].disabled)
			return B_OK;

		ASSERT(smp_get_current_cpu() != cpu);
		while (!thread_is_idle_thread(gCPU[cpu].running_thread)) {
			locker.Unlock();
			thread_yield();
			locker.Lock();

			if (!gCPU[cpu].disabled)
				return B_OK;
			ASSERT(smp_get_current_cpu() != cpu);
		}
	}

	return B_OK;
}

