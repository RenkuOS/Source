/*
 * Copyright 2024 Daniel Martin, dalmemail@gmail.com
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <Drivers.h>
#include <arch/x86/arch_cpu.h>

extern "C" {
#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_os.h"
#include "nvmm_pt.h"
#include "x86/nvmm_x86_internal.h"
}

#include <drivers/KernelExport.h>
#include <OS.h>
#include <StackOrHeapArray.h>

#include <arch/x86/arch_system_info.h>
#include <kernel/heap.h>
#include <kernel/kdevice_manager.h>
#include <kernel/smp.h>
#include <kernel/team.h>
#include <kernel/thread.h>

#include <fcntl.h>
#include <sys/ioccom.h>
#include <syscalls.h>

#include <vm/VMCache.h>
#include <vm/VMAddressSpace.h>
#include <vm/vm_page.h>
#include "vm/VMAnonymousCache.h"
#include "VMVirtualAddressSpace.h"

#include <paging/nested/X86VMTranslationMapEPT.h>
#include <paging/nested/X86VMTranslationMapRVI.h>


extern "C" time_t
os_time()
{
	return time(NULL);
}


extern "C" void
x86_get_cpuid2(uint32_t eax, uint32_t ecx, cpuid_desc_t *descriptors)
{
	cpuid_info info;
	if (get_current_cpuid(&info, eax, ecx) != B_OK) {
		*descriptors = {};
		return;
	}

	descriptors->eax = info.regs.eax;
	descriptors->ebx = info.regs.ebx;
	descriptors->ecx = info.regs.ecx;
	descriptors->edx = info.regs.edx;
}


static uint8 sHostFpuState[SMP_MAX_CPUS][512] __attribute__((aligned(64)));
static uint64 sHostDbRegs[SMP_MAX_CPUS][8] __attribute__((aligned(64)));


extern "C" int
haiku_get_xsave_mask()
{
	cpuid_info info;
	if (get_current_cpuid(&info, 1, 0) != B_OK)
		return 0;
	if ((info.regs.ecx & IA32_FEATURE_EXT_OSXSAVE) == 0)
		return 0;
	if ((x86_get_cr4() & CR4_OSXSAVE) == 0)
		return 0;

	// NVMM doesn't support any registers beyond SSE (yet).
	return IA32_XCR0_X87 | IA32_XCR0_SSE;
}


extern "C" void
haiku_curthread_save_fpu()
{
	int32 cpu = smp_get_current_cpu();
	ASSERT(cpu >= 0 && cpu < SMP_MAX_CPUS);
	asm volatile("fxsaveq %0" : "=m" (sHostFpuState[cpu][0]) :: "memory");
}


extern "C" void
haiku_curthread_restore_fpu()
{
	int32 cpu = smp_get_current_cpu();
	ASSERT(cpu >= 0 && cpu < SMP_MAX_CPUS);
	asm volatile("fxrstorq %0" :: "m" (sHostFpuState[cpu][0]) : "memory");
}


extern "C" void
haiku_save_fpu(void* area, uint64_t xsave_features)
{
	switch (xsave_features) {
		case IA32_XCR0_X87:
			asm volatile("fnsave %0" : "=m" (*(char*)area));
			break;

		case 0:
			// The CPU has no XSAVE (see haiku_get_xsave_mask()). The guest
			// still has x87 and SSE, which FXSAVE covers.
		case IA32_XCR0_X87 | IA32_XCR0_SSE:
			asm volatile("fxsaveq %0" : "=m" (*(char*)area));
			break;

		default:
			panic("nvmm save_fpu: unimplemented xsave_features state");
	}
}


extern "C" void
haiku_restore_fpu(const void* area, uint64_t xsave_features)
{
	switch (xsave_features) {
		case IA32_XCR0_X87:
			asm volatile("frstor %0" :: "m" (*(const char*)area));
			break;

		case 0:
			// no XSAVE, see haiku_save_fpu()
		case IA32_XCR0_X87 | IA32_XCR0_SSE:
			asm volatile("fxrstorq %0" :: "m" (*(const char*)area));
			break;

		default:
			panic("nvmm restore_fpu: unimplemented xsave_features state");
	}
}


extern "C" int32
haiku_smp_get_current_cpu()
{
	return smp_get_current_cpu();
}


extern "C" int32
haiku_smp_get_num_cpus()
{
	return smp_get_num_cpus();
}


extern "C" os_cpu_t*
haiku_get_cpu_struct(uint32 cpu_number)
{
	return &gCPU[cpu_number];
}


extern "C" int
os_cpu_number(os_cpu_t *cpu)
{
	return cpu->cpu_num;
}


extern "C" thread_id
haiku_get_current_thread_id()
{
	return thread_get_current_thread_id();
}


extern "C" void
os_ipi_unicast(os_cpu_t *cpu, void (*func)(void *, int), void *arg)
{
	OS_ASSERT(os_cpu_number(cpu) >= 0 && os_cpu_number(cpu) < haiku_smp_get_num_cpus());
	call_single_cpu_sync((uint32)os_cpu_number(cpu), func, arg);
}


extern "C" void
haiku_vcpu_kick(int hcpu)
{
	if (hcpu < 0 || hcpu >= smp_get_num_cpus())
		return;

	/*
	 * Disable interrupts across the current-CPU check and smp_send_ici()
	 * so this thread cannot migrate onto hcpu in between (which triggers
	 * ASSERT(targetCPU != currentCPU) in smp_send_ici).
	 */
	cpu_status state = disable_interrupts();
	if (hcpu != smp_get_current_cpu()) {
		smp_send_ici((int32)hcpu, SMP_MSG_CALL_FUNCTION, 0, 0, 0, NULL,
			SMP_MSG_FLAG_ASYNC);
	}
	restore_interrupts(state);
}


extern "C" bool
haiku_signal_pending(void)
{
	Thread* thread = thread_get_current_thread();
	return (thread->flags & THREAD_FLAGS_SIGNALS_PENDING) != 0;
}


extern "C" void
haiku_vcpu_wake_hlt(struct nvmm_cpu *vcpu)
{
	if (vcpu == NULL)
		return;
	sem_id sem = __atomic_load_n(&vcpu->hlt_sem, __ATOMIC_ACQUIRE);
	if (sem < 0)
		return;
	if (__atomic_exchange_n(&vcpu->hlt_waiting, 0, __ATOMIC_ACQ_REL) != 0)
		release_sem_etc(sem, 1, B_DO_NOT_RESCHEDULE);
}


extern "C" int
haiku_vcpu_wait_hlt(struct nvmm_cpu *vcpu,
	bool (*has_work)(struct nvmm_cpu *, void *), void *arg)
{
	if (vcpu == NULL)
		return 0;

	sem_id sem = __atomic_load_n(&vcpu->hlt_sem, __ATOMIC_ACQUIRE);
	if (sem < 0)
		return 0;

	for (;;) {
		__atomic_store_n(&vcpu->hlt_waiting, 1, __ATOMIC_SEQ_CST);
		bool wlock_pending = vcpu->mach != NULL
			&& __atomic_load_n(&vcpu->mach->wlock_waiters, __ATOMIC_SEQ_CST) > 0;
		if ((has_work != NULL && has_work(vcpu, arg))
			|| wlock_pending || haiku_signal_pending()) {
			if (__atomic_exchange_n(&vcpu->hlt_waiting, 0, __ATOMIC_ACQ_REL)
				== 0) {
				acquire_sem_etc(sem, 1, B_RELATIVE_TIMEOUT, 0);
			}
			if (haiku_signal_pending())
				return EINTR;
			if (wlock_pending)
				return EAGAIN;
			return 0;
		}

		status_t st = acquire_sem_etc(sem, 1,
			B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT, 250000);
		if (__atomic_exchange_n(&vcpu->hlt_waiting, 0, __ATOMIC_ACQ_REL) == 0
			&& st != B_OK) {
			acquire_sem_etc(sem, 1, B_RELATIVE_TIMEOUT, 0);
		}
		if (st == B_INTERRUPTED || haiku_signal_pending())
			return EINTR;
		if (st == B_BAD_SEM_ID)
			return EINTR;
		if (vcpu->mach != NULL
			&& __atomic_load_n(&vcpu->mach->wlock_waiters, __ATOMIC_SEQ_CST) > 0)
			return EAGAIN;
		if (has_work != NULL && has_work(vcpu, arg))
			return 0;
	}
}

extern "C" bool
haiku_is_privileged(void)
{
	return geteuid() == 0 && !team_current_is_jailed();
}



extern "C" int
haiku_thread_pin()
{
	thread_pin_to_current_cpu(thread_get_current_thread());
	return 0;
}


extern "C" void
haiku_thread_unpin()
{
	thread_unpin_from_current_cpu(thread_get_current_thread());
}


extern "C" void
os_preempt_disable()
{
	// The count is the thread's own: only it changes it, so neither an
	// interrupt nor a move to another CPU in the middle can make it count
	// somewhere else (with a per-CPU count, a thread moved between looking
	// up its CPU and counting stopped a CPU it had left from ever switching
	// threads again, #148). Once it is counted, the thread is not preempted
	// and stays on this CPU.
	thread_get_current_thread()->preemption_disabled++;
	memory_full_barrier();
}


extern "C" void
os_preempt_enable()
{
	Thread* thread = thread_get_current_thread();
	ASSERT(thread->preemption_disabled > 0);
	memory_full_barrier();
	if (--thread->preemption_disabled == 0) {
		// a reschedule asked for meanwhile was put off
		scheduler_reschedule_if_necessary();
	}
}


extern "C" bool
os_preempt_disabled()
{
	return thread_get_current_thread()->preemption_disabled > 0;
}


extern "C" bool
os_return_needed()
{
	Thread* thread = thread_get_current_thread();
	return gKernelShutdown
		|| thread->cpu->invoke_scheduler
		|| (thread->flags & THREAD_FLAGS_SIGNALS_PENDING) != 0;
}


extern "C" status_t
os_mtx_lock(os_mtx_t *lock)
{
	if (os_preempt_disabled()) {
		// This happens under the VMX backend during ASID allocation, at least.
		int32 spins = 0;
		while (mutex_trylock(lock) != B_OK) {
			cpu_pause();
			spins++;
			if (spins > 1000000)
				panic("os_mtx_lock: failed to acquire mutex for a long time");
		}
		return B_OK;
	}

	return mutex_lock(lock);
}


extern "C" void
x86_curthread_save_dbregs()
{
	int32 cpu = smp_get_current_cpu();
	ASSERT(cpu >= 0 && cpu < SMP_MAX_CPUS);
	sHostDbRegs[cpu][0] = x86_get_dr0();
	sHostDbRegs[cpu][1] = x86_get_dr1();
	sHostDbRegs[cpu][2] = x86_get_dr2();
	sHostDbRegs[cpu][3] = x86_get_dr3();
	sHostDbRegs[cpu][4] = x86_get_dr6();
	sHostDbRegs[cpu][5] = x86_get_dr7();
}


extern "C" void
x86_curthread_restore_dbregs()
{
	int32 cpu = smp_get_current_cpu();
	ASSERT(cpu >= 0 && cpu < SMP_MAX_CPUS);
	x86_set_dr7(0);
	x86_set_dr0(sHostDbRegs[cpu][0]);
	x86_set_dr1(sHostDbRegs[cpu][1]);
	x86_set_dr2(sHostDbRegs[cpu][2]);
	x86_set_dr3(sHostDbRegs[cpu][3]);
	x86_set_dr6(sHostDbRegs[cpu][4]);
	x86_set_dr7(sHostDbRegs[cpu][5]);
}


// this should be called with preemption disabled
// otherwise we might return a GDT not of the
// current CPU..
extern "C" void*
os_curcpu_gdt()
{
	struct gdtr {
		uint16 limit;
		uint64 base;
	} _PACKED;
	struct gdtr gdtr;
	__asm __volatile("sgdt %0" : "=m" (gdtr));

	return (void*)gdtr.base;
}


extern "C" uint64
os_curcpu_idt()
{
	struct idtr {
		uint16 limit;
		uint64 base;
	} _PACKED;
	struct idtr idtr;
	__asm __volatile("sidt %0" : "=m" (idtr));

	return idtr.base;
}


extern "C" void*
os_curcpu_tss()
{
	return &gCPU[os_curcpu_number()].arch.tss;
}


extern "C" uint16
os_curcpu_tss_sel()
{
	uint16 selector;
	__asm __volatile("str %0" : "=m" (selector));

	return selector;
}


// #pragma mark - os_* APIs


// aka os_vmobj_t
struct haiku_vmobj {
	VMCache *cache;
	int32	ref_count;
	bool	borrowed;
	vaddr_t	attached_hva;
	vsize_t	attached_size;
	voff_t	attached_cache_offset;
	voff_t	attached_virtual_base;
};


// aka os_vmspace_t
struct haiku_vmspace {
	VMAddressSpace *address_space;
	struct pmap pmap;
	CPUSet guest_cpus;
		// CPUs that may be running one of the machine's vCPUs
};


// aka os_cpuset_t
struct haiku_cpuset {
	CPUSet set;
};


static os_vmmap_t sDummyKernelMap;
static os_vmmap_t sDummyCurrentProcessMap;
os_vmmap_t *os_kernel_map = &sDummyKernelMap;
os_vmmap_t *os_curproc_map = &sDummyCurrentProcessMap;


extern "C" void *
os_pagemem_zalloc(size_t size)
{
	void *ptr;
	size_t alloc_size = roundup(size, PAGE_SIZE);
	area_id area = create_area("os_pagemem_zalloc_area", &ptr, B_ANY_KERNEL_ADDRESS,
		alloc_size, B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);

	if (area < 0)
		return NULL;

	memset(ptr, 0, alloc_size);

	return ptr;
}


extern "C" void
os_pagemem_free(void *ptr, size_t size __unused)
{
	delete_area(area_for(ptr));
}


extern "C" int
os_contigpa_zalloc(paddr_t *pa, vaddr_t *va, size_t npages)
{
	area_id area = create_area("os_contigpa_zalloc_area", (void **)va, B_ANY_KERNEL_ADDRESS,
		npages * PAGE_SIZE, B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);

	if (area < 0)
		return area;

	memset((void *)*va, 0, npages * PAGE_SIZE);

	physical_entry entry;
	status_t status = get_memory_map((void *)*va, 1, &entry, 1);
	if (status < B_OK) {
		delete_area(area);
		return status;
	}
	*pa = entry.address;

	return 0;
}


extern "C" void
os_contigpa_free(paddr_t pa __unused, vaddr_t va, size_t npages __unused)
{
	delete_area(area_for((void *)va));
}


extern "C" os_vmspace_t *
os_vmspace_create(vaddr_t vmin, vaddr_t vmax)
{
	if (vmax < vmin)
		return NULL;

	os_vmspace_t *ret = (os_vmspace_t *)os_mem_zalloc(sizeof(os_vmspace_t));
	if (ret == NULL)
		return NULL;

	X86VMTranslationMap *translationMap = NULL;
	status_t status = B_ERROR;
	typedef void (**callback_type)(void*);
	if (nvmm_impl == &nvmm_x86_vmx) {
		X86VMTranslationMapEPT *map = new(std::nothrow) X86VMTranslationMapEPT();
		if (map == NULL) {
			os_mem_free(ret, sizeof(os_vmspace_t));
			return NULL;
		}
		map->SetFlushCallback((callback_type)&ret->pmap.pm_tlb_flush, &ret->pmap);
		status = map->Init();
		translationMap = map;
	} else if (nvmm_impl == &nvmm_x86_svm) {
		X86VMTranslationMapRVI *map = new(std::nothrow) X86VMTranslationMapRVI();
		if (map == NULL) {
			os_mem_free(ret, sizeof(os_vmspace_t));
			return NULL;
		}
		map->SetFlushCallback((callback_type)&ret->pmap.pm_tlb_flush, &ret->pmap);
		status = map->Init();
		translationMap = map;
	}

	if (status != B_OK) {
		delete translationMap;
		os_mem_free(ret, sizeof(os_vmspace_t));
		return NULL;
	}

	size_t size = vmax - vmin + 1;
	ret->address_space = new(std::nothrow) VMVirtualAddressSpace(translationMap, vmin, size);
	if (ret->address_space == NULL) {
		delete translationMap;
		os_mem_free(ret, sizeof(os_vmspace_t));
		return NULL;
	}

	return ret;
}


extern "C" void
os_vmspace_destroy(os_vmspace_t *vm)
{
	if (nvmm_impl == &nvmm_x86_vmx) {
		X86VMTranslationMapEPT *map = (X86VMTranslationMapEPT *)vm->address_space->TranslationMap();
		map->Lock();
		map->SetFlushCallback(NULL, NULL);
		map->Unlock();
	} else if (nvmm_impl == &nvmm_x86_svm) {
		X86VMTranslationMapRVI *map = (X86VMTranslationMapRVI *)vm->address_space->TranslationMap();
		map->Lock();
		map->SetFlushCallback(NULL, NULL);
		map->Unlock();
	}

	// RemoveAndPut() deletes the areas and drops the last reference; for an
	// NVMM address space (ID -1), Put() deletes the address space directly
	// once fRefCount reaches 0 (and frees its translation map).
	vm->address_space->RemoveAndPut();
	os_mem_free(vm, sizeof(os_vmspace_t));
}


extern "C" int
os_vmspace_fault(os_vmspace_t *vm, vaddr_t va, vm_prot_t prot)
{
	// if va isn't present on any area vm_soft_fault() will return
	// error and print to syslog, which can heavily affect performance
	vm->address_space->ReadLock();
	if (!vm->address_space->LookupArea(va)) {
		vm->address_space->ReadUnlock();
		return 1;
	}
	vm->address_space->ReadUnlock();

	status_t status = vm_soft_fault(vm->address_space, va,
		(prot & PROT_WRITE) != 0, (prot & PROT_EXEC) != 0, true, NULL);

	return status != B_OK;
}


extern "C" void
os_vmspace_guest_enter(os_vmspace_t *vm, int cpu)
{
	// atomic_or() is a full barrier: os_ipi_kick() either sees this CPU, or
	// the vCPU loop sees the new hTLB generation it reads after this.
	vm->guest_cpus.SetBitAtomic(cpu);
}


extern "C" void
os_vmspace_guest_leave(os_vmspace_t *vm, int cpu)
{
	vm->guest_cpus.ClearBitAtomic(cpu);
}


extern "C" void
os_ipi_kick(os_vmspace_t *vm)
{
	// Interrupt the CPUs running the machine's guest, so that they exit and
	// see the new hTLB generation. Waiting for them, like the
	// call_all_cpus_sync() this replaces, means no CPU still uses the old
	// mappings when we return. The current CPU runs no guest, and CPUs that
	// don't run it pick up the new generation when they enter it.
	Thread* thread = thread_get_current_thread();
	thread_pin_to_current_cpu(thread);

	CPUSet cpus;
	int32 currentCPU = smp_get_current_cpu();
	int32 cpuCount = smp_get_num_cpus();
	bool any = false;
	for (int32 i = 0; i < cpuCount; i++) {
		if (i != currentCPU && vm->guest_cpus.GetBitAtomic(i)) {
			cpus.SetBit(i);
			any = true;
		}
	}

	if (any) {
		smp_multicast_ici(cpus, SMP_MSG_CALL_FUNCTION, 0, 0, 0, NULL,
			SMP_MSG_FLAG_SYNC);
	}

	thread_unpin_from_current_cpu(thread);
}


extern "C" struct pmap*
os_vmspace_pmap(os_vmspace_t *vm)
{
	return &vm->pmap;
}


extern "C" paddr_t
os_vmspace_pdirpa(os_vmspace_t *vm)
{
	X86VMTranslationMap *map
		= (X86VMTranslationMap*)vm->address_space->TranslationMap();

	return map->PagingStructures()->pgdir_phys;
}


extern "C" os_vmmap_t *
os_vmspace_get_vmmap(os_vmspace_t *vm)
{
	return vm;
}


extern "C" os_vmobj_t *
os_vmobj_create(voff_t size)
{
	if (size <= 0)
		return NULL;

	uint64 pages = ((uint64)size + PAGE_SIZE - 1) / PAGE_SIZE;
	if (pages == 0 || pages > (uint64)INT32_MAX)
		return NULL;

	os_vmobj_t *ret = (os_vmobj_t *)os_mem_alloc(sizeof(os_vmobj_t));
	if (ret == NULL)
		return NULL;

	int32 numPages = (int32)pages;

	// TODO: We can't enable swapping unless we know A/D bits are supported.
	status_t status = VMCacheFactory::CreateAnonymousCache(ret->cache, false,
		numPages, 0, false, 0);
	if (status != B_OK) {
		os_mem_free(ret, sizeof(os_vmobj_t));
		return NULL;
	}
	ret->ref_count = 0;
	ret->borrowed = false;
	ret->cache->temporary = 1;
	ret->cache->virtual_base = 0;
	ret->cache->virtual_end = size;

	return ret;
}


extern "C" void
os_vmobj_ref(os_vmobj_t *vmobj)
{
	atomic_add(&vmobj->ref_count, 1);
}


extern "C" void
os_vmobj_rel(os_vmobj_t *vmobj)
{
	int32 previous = atomic_add(&vmobj->ref_count, -1);
	if (previous != 0)
		return;

	if (!vmobj->borrowed) {
		while (true) {
			vmobj->cache->Lock();
			VMArea *area = vmobj->cache->areas.First();
			if (area == NULL) {
				vmobj->cache->Unlock();
				break;
			}
			vaddr_t start = area->Base();
			VMAddressSpace *address_space = area->address_space;
			address_space->Get();
			vmobj->cache->Unlock();

			address_space->WriteLock();
			if (address_space->LookupArea(start) != area
					|| area->cache != vmobj->cache) {
				// Something changed; restart.
				address_space->WriteUnlock();
				address_space->Put();
				continue;
			}

			vm_unmap_address_range(address_space, start, area->Size(), true);

			address_space->WriteUnlock();
			address_space->Put();
		}
	}

	vmobj->cache->ReleaseRef();
	os_mem_free(vmobj, sizeof(os_vmobj_t));
}


static VMAddressSpace*
address_space_for(os_vmmap_t *map)
{
	if (map == &sDummyCurrentProcessMap)
		return thread_get_current_thread()->team->address_space;
	else if (map == &sDummyKernelMap)
		return VMAddressSpace::GetKernel();

	ASSERT(map->address_space != NULL);
	return map->address_space;
}


extern "C" os_vmobj_t *
os_vmobj_attach_user(os_vmmap_t *map, vaddr_t addr, vsize_t size,
	voff_t *offset_out)
{
	if (map != &sDummyCurrentProcessMap || size == 0 || offset_out == NULL)
		return NULL;

	VMAddressSpace *addressSpace = address_space_for(map);
	if (addressSpace == NULL || addressSpace == VMAddressSpace::GetKernel())
		return NULL;

	if (addressSpace->ReadLock() != B_OK)
		return NULL;

	// Require B_SHARED_AREA so fork() takes REGION_NO_PRIVATE_MAP and cannot
	// split the host area onto a new upper cache via vm_copy_on_write_area(),
	// and refuse kernel areas.
	const uint32 kRequiredProtection
		= B_READ_AREA | B_WRITE_AREA | B_SHARED_AREA;
	VMArea *area = addressSpace->LookupArea(addr);
	if (area == NULL
			|| addr < area->Base()
			|| size > area->Size()
			|| (addr - area->Base()) > area->Size() - size
			|| (area->protection & kRequiredProtection) != kRequiredProtection
			|| (area->protection & B_KERNEL_AREA) != 0
			|| area->cache == NULL) {
		addressSpace->ReadUnlock();
		return NULL;
	}

	VMCache *cache = area->cache;
	if (!cache->Lock()) {
		addressSpace->ReadUnlock();
		return NULL;
	}
	if (cache->type != CACHE_TYPE_RAM
			|| cache->source != NULL
			|| !cache->consumers.IsEmpty()
			|| area->page_protections != NULL
			|| area->cache_offset < cache->virtual_base) {
		cache->Unlock();
		addressSpace->ReadUnlock();
		return NULL;
	}

	voff_t delta = (voff_t)(addr - area->Base());
	voff_t relBase = area->cache_offset - cache->virtual_base;
	voff_t cacheOff = relBase + delta;
	voff_t absOff = area->cache_offset + delta;
	voff_t span = (voff_t)size;
	if (delta < 0 || relBase < 0 || cacheOff < relBase || absOff < 0
			|| span <= 0
			|| cache->virtual_end < cache->virtual_base
			|| span > (cache->virtual_end - cache->virtual_base)
			|| cacheOff > (cache->virtual_end - cache->virtual_base) - span) {
		cache->Unlock();
		addressSpace->ReadUnlock();
		return NULL;
	}

	voff_t virtualBase = cache->virtual_base;
	cache->AcquireRefLocked();
	cache->Unlock();
	addressSpace->ReadUnlock();

	os_vmobj_t *ret = (os_vmobj_t *)os_mem_alloc(sizeof(os_vmobj_t));
	if (ret == NULL) {
		cache->ReleaseRef();
		return NULL;
	}
	ret->cache = cache;
	ret->ref_count = 0;
	ret->borrowed = true;
	ret->attached_hva = addr;
	ret->attached_size = size;
	ret->attached_cache_offset = absOff;
	ret->attached_virtual_base = virtualBase;
	*offset_out = cacheOff;
	return ret;
}


//! shared indicates whether the mapping is inherit on fork calls or not
static int
os_vmobj_map(os_vmmap_t *map, vaddr_t *addr, vsize_t size, os_vmobj_t *vmobj,
	voff_t offset, bool wired, bool fixed, bool shared __unused, int prot, int maxprot)
{
	if (vmobj == NULL || vmobj->cache == NULL)
		return B_BAD_VALUE;

	// The address space first, then the cache, like the rest of the VM: a
	// fault (vm_soft_fault()) holds the address space and waits for the
	// cache, so the other way round a guest or host fault on this cache
	// deadlocks with us.
	VMAddressSpace* addressSpace = address_space_for(map);
	VMAddressSpace* hostSpace = NULL;
	vaddr_t sliceHva = 0;
	voff_t sliceDelta = 0;
	if (vmobj->borrowed) {
		voff_t attachedRel = vmobj->attached_cache_offset
			- vmobj->attached_virtual_base;
		if (offset < attachedRel)
			return B_BAD_VALUE;
		sliceDelta = offset - attachedRel;
		if (size > vmobj->attached_size
			|| (vsize_t)sliceDelta > vmobj->attached_size - size) {
			return B_BAD_VALUE;
		}
		sliceHva = vmobj->attached_hva + (vsize_t)sliceDelta;
		hostSpace = address_space_for(&sDummyCurrentProcessMap);
		if (hostSpace == NULL || hostSpace == VMAddressSpace::GetKernel()
			|| hostSpace == addressSpace) {
			return B_BAD_VALUE;
		}
		// Match Haiku VM lock order (MultiAddressSpaceLocker::_CompareItems):
		// address spaces are ordered by ID descending, and NVMM guest spaces
		// have ID -1 while process spaces have positive IDs, so lock the
		// host space first and the guest space second.
		status_t status = hostSpace->ReadLock();
		if (status != B_OK)
			return status;
		status = addressSpace->WriteLock();
		if (status != B_OK) {
			hostSpace->ReadUnlock();
			return status;
		}
	} else {
		status_t status = addressSpace->WriteLock();
		if (status != B_OK)
			return status;
	}

	if (!vmobj->cache->Lock()) {
		if (hostSpace != NULL)
			hostSpace->ReadUnlock();
		addressSpace->WriteUnlock();
		return B_ERROR;
	}

	voff_t mapOffset = vmobj->cache->virtual_base + offset;
	if (vmobj->borrowed) {
		const uint32 kRequiredProtection
			= B_READ_AREA | B_WRITE_AREA | B_SHARED_AREA;
		VMArea* hostArea = hostSpace->LookupArea(sliceHva);
		if (hostArea == NULL
			|| sliceHva < hostArea->Base()
			|| size > hostArea->Size()
			|| (sliceHva - hostArea->Base()) > hostArea->Size() - size
			|| (hostArea->protection & kRequiredProtection) != kRequiredProtection
			|| (hostArea->protection & B_KERNEL_AREA) != 0
			|| hostArea->page_protections != NULL
			|| hostArea->cache != vmobj->cache
			|| vmobj->cache->type != CACHE_TYPE_RAM
			|| vmobj->cache->source != NULL) {
			vmobj->cache->Unlock();
			hostSpace->ReadUnlock();
			addressSpace->WriteUnlock();
			return B_BAD_VALUE;
		}
		voff_t curOff = hostArea->cache_offset + (voff_t)(sliceHva - hostArea->Base());
		if (curOff != vmobj->attached_cache_offset + sliceDelta
			|| vmobj->cache->virtual_end < curOff
			|| (voff_t)size > vmobj->cache->virtual_end - curOff) {
			vmobj->cache->Unlock();
			hostSpace->ReadUnlock();
			addressSpace->WriteUnlock();
			return B_BAD_VALUE;
		}
		mapOffset = curOff;
	}

	uint32 wiring = B_LAZY_LOCK;
	if (!wired && dynamic_cast<VMAnonymousCache*>(vmobj->cache) != NULL)
		wiring = B_NO_LOCK;

	uint32 flags = fixed ? CREATE_AREA_UNMAP_ADDRESS_RANGE : 0;
	bool kernel = false;
	if (addressSpace == VMAddressSpace::Kernel())
		kernel = true;

	virtual_address_restrictions addressRestrictions = {
		.address = (void *)*addr,
		.address_specification = fixed ? B_EXACT_ADDRESS : B_ANY_ADDRESS,
		.alignment = B_PAGE_SIZE,
	};
	VMArea *area;
	status_t status = vm_map_cache(addressSpace, vmobj->cache,
		mapOffset, "nvmm_vmobj_area",
		size, wiring, prot, maxprot, REGION_NO_PRIVATE_MAP, flags,
		&addressRestrictions, kernel, &area, (void **)addr);

	// RefCount() must always be number of areas + 1
	if (status == B_OK)
		vmobj->cache->AcquireRefLocked();

	vmobj->cache->Unlock();
	if (hostSpace != NULL)
		hostSpace->ReadUnlock();
	addressSpace->WriteUnlock();

	return status;
}


extern "C" int
os_vmobj_map_user(os_vmmap_t *map, vaddr_t *addr, vsize_t size,
	os_vmobj_t *vmobj, voff_t offset, bool wired, bool fixed, bool shared,
	int prot, int maxprot)
{
	return os_vmobj_map(map, addr, size, vmobj, offset, wired, fixed,
		shared, prot, maxprot);
}


extern "C" int
os_vmobj_map_kern(os_vmmap_t *map, vaddr_t *addr, vsize_t size,
	os_vmobj_t *vmobj, voff_t offset, bool wired, bool fixed, bool shared,
	int _prot, int _maxprot)
{
	int prot = 0;
	if ((_prot & PROT_READ) != 0)
		prot |= B_KERNEL_READ_AREA;
	if ((_prot & PROT_WRITE) != 0)
		prot |= B_KERNEL_WRITE_AREA;

	int maxprot = 0;
	if ((_maxprot & PROT_READ) != 0)
		maxprot |= B_KERNEL_READ_AREA;
	if ((_maxprot & PROT_WRITE) != 0)
		maxprot |= B_KERNEL_WRITE_AREA;

	return os_vmobj_map(map, addr, size, vmobj, offset, wired, fixed,
		shared, prot, maxprot);
}


//! the range [start, end-1] will be unmapped
extern "C" void
os_vmobj_unmap(os_vmmap_t *map, vaddr_t start, vaddr_t end, bool wired __unused)
{
	VMAddressSpace* addressSpace = address_space_for(map);
	addressSpace->WriteLock();
	vm_unmap_address_range(addressSpace, start, end - start - 1, true);
	addressSpace->WriteUnlock();
}


extern "C" int
os_vmspace_map_mmio(os_vmspace_t *vm, gpaddr_t gpa, paddr_t hpa,
	size_t size, uint32_t memtype)
{
	if (vm == NULL || vm->address_space == NULL || size == 0 ||
	    size > (8ULL << 30) ||
	    gpa + size < gpa || hpa + size < hpa ||
	    (gpa % PAGE_SIZE) != 0 || (hpa % PAGE_SIZE) != 0 ||
	    (size % PAGE_SIZE) != 0)
		return EINVAL;

	uint32 haikuMemType = (memtype == NVMM_MMIO_WC)
		? B_WRITE_COMBINING_MEMORY : B_UNCACHED_MEMORY;

	VMCache *cache = NULL;
	status_t status = VMCacheFactory::CreateDeviceCache(cache, hpa);
	if (status != B_OK)
		return ENOMEM;

	cache->virtual_base = 0;
	cache->virtual_end = size;

	VMAddressSpace *addressSpace = vm->address_space;
	status = addressSpace->WriteLock();
	if (status != B_OK) {
		cache->ReleaseRef();
		return EINVAL;
	}

	cache->Lock();
	virtual_address_restrictions restrictions = {};
	restrictions.address = (void *)gpa;
	restrictions.address_specification = B_EXACT_ADDRESS;
	restrictions.alignment = B_PAGE_SIZE;

	VMArea *area = NULL;
	void *mappedAddr = (void *)gpa;
	status = vm_map_cache(addressSpace, cache, 0, "nvmm_pt_mmio",
		size, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA,
		B_READ_AREA | B_WRITE_AREA, REGION_NO_PRIVATE_MAP,
		CREATE_AREA_DONT_COMMIT_MEMORY,
		&restrictions, false, &area, &mappedAddr);
	if (status != B_OK) {
		cache->ReleaseRefLocked();
		cache->Unlock();
		addressSpace->WriteUnlock();
		return ENOMEM;
	}

	area->cache_type = CACHE_TYPE_DEVICE;
	area->SetMemoryType(haikuMemType);
	cache->Unlock();

	/* Pre-populate EPT/RVI entries directly in 64 MiB chunks with UC/WC memory type */
	VMTranslationMap *map = addressSpace->TranslationMap();
	const size_t kChunkSize = 64ULL << 20;
	status_t mapStatus = B_OK;
	for (size_t chunkOff = 0; chunkOff < size && mapStatus == B_OK;
	    chunkOff += kChunkSize) {
		if (haiku_signal_pending()) {
			mapStatus = B_INTERRUPTED;
			break;
		}
		size_t chunkLen = size - chunkOff;
		if (chunkLen > kChunkSize)
			chunkLen = kChunkSize;
		size_t reservePages = map->MaxPagesNeededToMap(
			gpa + chunkOff, gpa + chunkOff + chunkLen - 1);
		vm_page_reservation reservation;
		vm_page_reserve_pages(&reservation, reservePages, VM_PRIORITY_SYSTEM);

		map->Lock();
		for (size_t off = 0; off < chunkLen; off += B_PAGE_SIZE) {
			mapStatus = map->Map(gpa + chunkOff + off, hpa + chunkOff + off,
				B_READ_AREA | B_WRITE_AREA, haikuMemType, &reservation);
			if (mapStatus != B_OK)
				break;
		}
		map->Unlock();
		vm_page_unreserve_pages(&reservation);
	}

	if (mapStatus != B_OK) {
		vm_unmap_address_range(addressSpace, gpa, size, true);
		addressSpace->WriteUnlock();
		os_ipi_kick(vm);
		return ENOMEM;
	}

	addressSpace->WriteUnlock();
	os_ipi_kick(vm);
	return 0;
}


extern "C" void
os_vmspace_unmap_mmio(os_vmspace_t *vm, gpaddr_t gpa, size_t size)
{
	if (vm == NULL || vm->address_space == NULL || size == 0)
		return;
	VMAddressSpace *addressSpace = vm->address_space;
	addressSpace->WriteLock();
	vm_unmap_address_range(addressSpace, gpa, size, true);
	addressSpace->WriteUnlock();
	os_ipi_kick(vm);
}


extern "C" void
os_vmspace_unpin_pages(void **pages, size_t page_count)
{
	if (pages == NULL)
		return;

	for (size_t i = 0; i < page_count; i++) {
		vm_page *page = (vm_page *)pages[i];
		if (page == NULL)
			continue;
		VMCache *cache = page->Cache();
		if (cache != NULL) {
			cache->Lock();
			page->DecrementWiredCount();
			cache->Unlock();
		}
	}
	free(pages);
}


extern "C" bool
os_vmspace_verify_gpa_backing(os_vmspace_t *vm, gpaddr_t gpa, size_t size,
	os_vmobj_t *vmobj, size_t expected_off)
{
	if (vm == NULL || vm->address_space == NULL || vmobj == NULL
		|| vmobj->cache == NULL || size == 0 || gpa + size < gpa)
		return false;

	VMAddressSpace *space = vm->address_space;
	space->ReadLock();
	VMArea *area = space->LookupArea(gpa);
	bool ok = false;
	if (area != NULL
		&& area->cache == vmobj->cache
		&& area->cache_type != CACHE_TYPE_DEVICE
		&& gpa >= area->Base()
		&& (gpa - area->Base()) <= area->Size()
		&& size <= area->Size() - (gpa - area->Base())
		&& (uint64)area->cache_offset + (gpa - area->Base())
			== (uint64)vmobj->cache->virtual_base + expected_off) {
		ok = true;
	}
	space->ReadUnlock();
	return ok;
}


extern "C" int
os_vmspace_pin_pages(os_vmspace_t *vm, gpaddr_t gpa, size_t size,
	bool write_ok, void ***pages_out, paddr_t **hpas_out, size_t *count_out)
{
	if (vm == NULL || vm->address_space == NULL || size == 0 ||
	    gpa + size < gpa ||
	    (gpa % B_PAGE_SIZE) != 0 || (size % B_PAGE_SIZE) != 0)
		return EINVAL;

	size_t count = size / B_PAGE_SIZE;
	void **pages = (void **)calloc(count, sizeof(void *));
	if (pages == NULL)
		return ENOMEM;

	paddr_t *hpas = (paddr_t *)calloc(count, sizeof(paddr_t));
	if (hpas == NULL) {
		free(pages);
		return ENOMEM;
	}

	/*
	 * Fault and wire each page directly in the VM's isolated VMAddressSpace
	 * (never attaching a VMAreaWiredRange to the caller's user VMArea, which
	 * would panic team_delete_team() if the VMM exits/crashes before unpin).
	 */
	for (size_t i = 0; i < count; i++) {
		vm_page *page = NULL;
		status_t st = vm_soft_fault(vm->address_space,
			(addr_t)(gpa + i * B_PAGE_SIZE), write_ok, false, true, &page);
		if (st != B_OK || page == NULL) {
			os_vmspace_unpin_pages(pages, i);
			free(hpas);
			return EFAULT;
		}
		pages[i] = page;
		hpas[i] = (paddr_t)page->physical_page_number * B_PAGE_SIZE;
	}

	*pages_out = pages;
	*hpas_out = hpas;
	*count_out = count;
	return 0;
}


extern "C" status_t
os_cpuset_init(os_cpuset_t **cpuset)
{
	*cpuset = new(std::nothrow) os_cpuset_t;
	if (*cpuset == NULL)
		return B_NO_MEMORY;

	return B_OK;
}


extern "C" void
os_cpuset_destroy(os_cpuset_t *cpuset)
{
	delete cpuset;
}


extern "C" bool
os_cpuset_isset(os_cpuset_t *cpuset, int32 cpu)
{
	return cpuset->set.GetBitAtomic(cpu);
}


extern "C" void
os_cpuset_clear(os_cpuset_t *cpuset, int32 cpu)
{
	cpuset->set.ClearBitAtomic(cpu);
}


extern "C" void
os_cpuset_setrunning(os_cpuset_t *cpuset)
{
	cpuset->set.SetAll();
}


// #pragma mark - driver API


int32 api_version = B_CUR_DRIVER_API_VERSION;
static const char *sDevices[] = { "misc/nvmm", NULL };


extern "C" int
os_nvmm_hold_driver(void)
{
	// _kern_open uses the kernel IO context. Hold the legacy device open so
	// the driver and its IOMMU tables cannot unload on last user close.
	return _kern_open(-1, "/dev/misc/nvmm", O_RDONLY | O_CLOEXEC, 0);
}


extern "C" void
os_nvmm_release_driver(int fd)
{
	(void)_kern_close(fd);
}


static status_t
nvmm_open_hook(const char *name, uint32 flags, void **cookie)
{
	if (!(flags & O_CLOEXEC))
		return B_BAD_VALUE;
	if (!haiku_is_privileged())
		return B_NOT_ALLOWED;
	if ((flags & O_ACCMODE) == O_WRONLY)
		return B_NOT_ALLOWED;

	struct nvmm_owner *owner = (struct nvmm_owner *)os_mem_alloc(sizeof(*owner));
	if (owner == NULL)
		return B_NO_MEMORY;

	owner->pid = getpid();
	*cookie = owner;
	return B_OK;
}


static status_t
nvmm_close_hook(void *cookie)
{
	if (cookie == NULL)
		return B_NO_INIT;

	struct nvmm_owner *owner = (struct nvmm_owner *)cookie;
	if (owner != &nvmm_root_owner)
		nvmm_kill_machines(owner);
	return B_OK;
}


static status_t
nvmm_free_hook(void* cookie)
{
	if (cookie == NULL)
		return B_NO_INIT;

	if (cookie != &nvmm_root_owner) {
		// A final in-flight ioctl may have published a VM after close().
		nvmm_kill_machines((struct nvmm_owner *)cookie);
		os_mem_free(cookie, sizeof(struct nvmm_owner));
	}

	return B_OK;
}


static status_t
nvmm_control_hook(void *cookie, uint32 op, void *data, size_t len)
{
	len = IOCPARM_LEN(op);
	BStackOrHeapArray<char, 128> kernel_data(len);
	if (!kernel_data.IsValid())
		return B_NO_MEMORY;

	if (len > 0) {
		if ((op & IOC_IN) != 0) {
			status_t status = os_copy_from_user(data, kernel_data, len);
			if (status < 0)
				return status;
		} else {
			memset(kernel_data, 0, len);
		}
	}

	status_t ioctl_status = nvmm_ioctl((struct nvmm_owner *)cookie, op,
		kernel_data);

	if (len > 0 && (op & IOC_OUT) != 0) {
		status_t status = os_copy_to_user(kernel_data, data, len);
		if (status < 0)
			return status;
	}

	return ioctl_status;
}


static device_hooks sHooks = {
	.open = nvmm_open_hook,
	.close = nvmm_close_hook,
	.free = nvmm_free_hook,
	.control = nvmm_control_hook,
};


status_t
init_hardware(void)
{
	if (nvmm_ident() == NULL) {
		TRACE_ALWAYS("nvmm: CPU not supported\n");
		return B_ERROR;
	}

	return B_OK;
}


const char**
publish_devices(void)
{
	return sDevices;
}


device_hooks*
find_device(const char* name)
{
	return &sHooks;
}


static bool sShutdownHookRegistered = false;
static bool sSleepHookRegistered = false;
static int sNvmmSleepCookie = 0;


static void
nvmm_kernel_shutdown_cb(bool reboot, void* cookie)
{
	(void)reboot;
	(void)cookie;
	nvmm_shutdown_quiesce();
}


static status_t
nvmm_sleep_suspend(void* cookie, int32 state)
{
	(void)cookie;
	(void)state;
	if (!nvmm_s3_begin_suspend()) {
		dprintf("nvmm: refusing S3 suspend while %u unquiesced VM(s) active\n",
			nvmm_nmachines);
		return B_BUSY;
	}
	if (nvmm_pt_suspend_all() != 0) {
		dprintf("nvmm: failed to suspend passthrough PCI devices\n");
		nvmm_pt_resume_all(true);
		nvmm_s3_end_suspend();
		return B_BUSY;
	}
	nvmm_suspend();
	if (nvmm_vtd_suspend() != 0) {
		dprintf("nvmm: VT-d suspend failed; aborting S3 and keeping BME off\n");
		bool vtd_ok = (nvmm_vtd_resume() == 0);
		nvmm_resume();
		nvmm_pt_resume_all(vtd_ok);
		nvmm_s3_end_suspend();
		return B_ERROR;
	}
	return B_OK;
}


static status_t
nvmm_sleep_resume(void* cookie)
{
	(void)cookie;
	bool vtd_ok = (nvmm_vtd_resume() == 0);
	nvmm_resume();
	nvmm_pt_resume_all(vtd_ok);
	nvmm_s3_end_suspend();
	return vtd_ok ? B_OK : B_ERROR;
}


status_t
init_driver(void)
{
	if (nvmm_init())
		return B_ERROR;

	(void)nvmm_vtd_init();
	if (register_kernel_shutdown_hook(nvmm_kernel_shutdown_cb, NULL, NULL)
		== B_OK) {
		sShutdownHookRegistered = true;
	}
	if (device_manager_register_sleep_device("nvmm", nvmm_sleep_suspend,
		nvmm_sleep_resume, &sNvmmSleepCookie) == B_OK) {
		sSleepHookRegistered = true;
	}
	TRACE_ALWAYS("nvmm: init_driver OK\n");
	return B_OK;
}


void
uninit_driver(void)
{
	TRACE_ALWAYS("nvmm: uninit_driver\n");
	if (sSleepHookRegistered) {
		device_manager_unregister_sleep_device(&sNvmmSleepCookie);
		sSleepHookRegistered = false;
	}
	if (sShutdownHookRegistered) {
		unregister_kernel_shutdown_hook(nvmm_kernel_shutdown_cb, NULL);
		sShutdownHookRegistered = false;
	}
	nvmm_vtd_fini();
	nvmm_fini();
}
