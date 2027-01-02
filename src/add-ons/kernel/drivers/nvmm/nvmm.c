/*
 * Copyright (c) 2018-2026 Maxime Villard, m00nbsd.net
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "nvmm.h"
#include "nvmm_internal.h"
#include "nvmm_ioctl.h"
#include "nvmm_irqchip.h"
#include "nvmm_pt.h"
#include "nvmm_s3_logic.h"
#ifdef __HAIKU__
#include <unistd.h>
#endif

static struct nvmm_machine machines[NVMM_MAX_MACHINES];
volatile unsigned int nvmm_nmachines __cacheline_aligned;

static const struct nvmm_impl *nvmm_impl_list[] = {
#if defined(__x86_64__)
	&nvmm_x86_svm,	/* x86 AMD SVM */
	&nvmm_x86_vmx	/* x86 Intel VMX */
#endif
};

const struct nvmm_impl *nvmm_impl __read_mostly = NULL;
struct nvmm_owner nvmm_root_owner;

/* -------------------------------------------------------------------------- */

static void
nvmm_machine_wlock(struct nvmm_machine *mach)
{
#ifdef __HAIKU__
	size_t i;

	__atomic_add_fetch(&mach->wlock_waiters, 1, __ATOMIC_SEQ_CST);
	/*
	 * Wake any vCPU parked in haiku_vcpu_wait_hlt() so it drops its
	 * read lock on mach->lock instead of blocking this writer.
	 */
	for (i = 0; i < NVMM_MAX_VCPUS; i++) {
		if (__atomic_load_n(&mach->cpus[i].hlt_waiting,
		    __ATOMIC_SEQ_CST) != 0) {
			haiku_vcpu_wake_hlt(&mach->cpus[i]);
		}
	}
#endif
	os_rwl_wlock(&mach->lock);
#ifdef __HAIKU__
	__atomic_sub_fetch(&mach->wlock_waiters, 1, __ATOMIC_SEQ_CST);
#endif
}

static int
nvmm_machine_alloc(struct nvmm_owner *owner, struct nvmm_machine **ret)
{
	struct nvmm_machine *mach;
	size_t i;
	unsigned int owned = 0;

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		if (__atomic_load_n(&machines[i].present, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&machines[i].owner, __ATOMIC_ACQUIRE) == owner)
			owned++;
	}
	if (owned >= 32U)
		return ENOBUFS;

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		mach = &machines[i];

		if (__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE))
			continue;

		os_rwl_wlock(&mach->lock);
		if (mach->present) {
			os_rwl_unlock(&mach->lock);
			continue;
		}

		__atomic_store_n(&mach->owner, owner, __ATOMIC_RELAXED);
		__atomic_store_n(&mach->present, true, __ATOMIC_RELEASE);
		mach->time = os_time();
		*ret = mach;
		os_atomic_inc_uint(&nvmm_nmachines);
		return 0;
	}

	return ENOBUFS;
}

static void
nvmm_machine_free(struct nvmm_machine *mach)
{
	OS_ASSERT(os_rwl_wheld(&mach->lock));
	OS_ASSERT(mach->present);
	__atomic_store_n(&mach->present, false, __ATOMIC_RELEASE);
	__atomic_store_n(&mach->owner, NULL, __ATOMIC_RELEASE);
	os_atomic_dec_uint(&nvmm_nmachines);
}

static int
nvmm_machine_get_internal(struct nvmm_owner *owner, nvmm_machid_t machid,
    struct nvmm_machine **ret, bool writer, bool allow_quarantined)
{
	struct nvmm_machine *mach;

	if (__predict_false(machid >= NVMM_MAX_MACHINES)) {
		return EINVAL;
	}
	mach = &machines[machid];

	if (__predict_false(writer)) {
		if (!__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE))
			return ENOENT;
		if (__atomic_load_n(&mach->owner, __ATOMIC_ACQUIRE) != owner &&
		    owner != &nvmm_root_owner)
			return EPERM;
		nvmm_machine_wlock(mach);
	} else {
		os_rwl_rlock(&mach->lock);
	}
	if (__predict_false(!mach->present)) {
		os_rwl_unlock(&mach->lock);
		return ENOENT;
	}
	if (__predict_false(mach->owner == NULL || mach->owner != owner)) {
		os_rwl_unlock(&mach->lock);
		return EPERM;
	}
	if (!allow_quarantined && nvmm_pt_machine_is_quarantined(mach)) {
		os_rwl_unlock(&mach->lock);
		return EIO;
	}
	*ret = mach;

	return 0;
}

static int
nvmm_machine_get(struct nvmm_owner *owner, nvmm_machid_t machid,
    struct nvmm_machine **ret, bool writer)
{
	return nvmm_machine_get_internal(owner, machid, ret, writer, false);
}

static void
nvmm_machine_put(struct nvmm_machine *mach)
{
	os_rwl_unlock(&mach->lock);
}

/* -------------------------------------------------------------------------- */

static int
nvmm_vcpu_alloc(struct nvmm_machine *mach, nvmm_cpuid_t cpuid,
    struct nvmm_cpu **ret)
{
	struct nvmm_cpu *vcpu;

	if (cpuid >= NVMM_MAX_VCPUS) {
		return EINVAL;
	}
	vcpu = &mach->cpus[cpuid];

	os_mtx_lock(&vcpu->lock);
	if (vcpu->present) {
		os_mtx_unlock(&vcpu->lock);
		return EBUSY;
	}

	vcpu->present = true;
	vcpu->mach = mach;
	vcpu->comm = NULL;
	vcpu->hcpu_last = -1;
#ifdef __HAIKU__
	vcpu->hlt_waiting = 0;
	vcpu->hlt_sem = create_sem(0, "nvmm vcpu hlt");
	if (vcpu->hlt_sem < 0) {
		vcpu->present = false;
		os_mtx_unlock(&vcpu->lock);
		return ENOMEM;
	}
#endif
	*ret = vcpu;
	return 0;
}

static void
nvmm_vcpu_free(struct nvmm_machine *mach, struct nvmm_cpu *vcpu)
{
	OS_ASSERT_MTX_OWNED(&vcpu->lock);
	vcpu->present = false;
#ifdef __HAIKU__
	{
		sem_id sem = __atomic_exchange_n(&vcpu->hlt_sem, -1, __ATOMIC_ACQ_REL);
		if (sem >= 0)
			delete_sem(sem);
		__atomic_store_n(&vcpu->hlt_waiting, 0, __ATOMIC_RELEASE);
	}
#endif
	if (vcpu->comm != NULL) {
		os_vmobj_unmap(os_kernel_map, (vaddr_t)vcpu->comm,
		    (vaddr_t)vcpu->comm + NVMM_COMM_PAGE_SIZE, true);
		/*
		 * Require userland to unmap the comm page from its address
		 * space, because os_curproc_map at this point (fd close)
		 * is not guaranteed to be the correct address space.
		 */
	}
}

int
nvmm_vcpu_get(struct nvmm_machine *mach, nvmm_cpuid_t cpuid,
    struct nvmm_cpu **ret)
{
	struct nvmm_cpu *vcpu;

	if (__predict_false(cpuid >= NVMM_MAX_VCPUS)) {
		return EINVAL;
	}
	vcpu = &mach->cpus[cpuid];

	os_mtx_lock(&vcpu->lock);
	if (__predict_false(!vcpu->present)) {
		os_mtx_unlock(&vcpu->lock);
		return ENOENT;
	}
	*ret = vcpu;

	return 0;
}

void
nvmm_vcpu_put(struct nvmm_cpu *vcpu)
{
	os_mtx_unlock(&vcpu->lock);
}

/* -------------------------------------------------------------------------- */

static int
nvmm_capability(struct nvmm_owner *owner, struct nvmm_ioc_capability *args)
{
	args->cap.version = NVMM_KERN_VERSION;
	args->cap.state_size = nvmm_impl->state_size;
	args->cap.comm_size = NVMM_COMM_PAGE_SIZE;
	args->cap.max_machines = NVMM_MAX_MACHINES;
	args->cap.max_vcpus = NVMM_MAX_VCPUS;
	args->cap.max_ram = NVMM_MAX_RAM;

	(*nvmm_impl->capability)(&args->cap);

	return 0;
}

static bool sNvmmS3InProgress;

static int
nvmm_machine_create(struct nvmm_owner *owner,
    struct nvmm_ioc_machine_create *args)
{
	struct nvmm_machine *mach;
	int error;

	if (__atomic_load_n(&sNvmmS3InProgress, __ATOMIC_ACQUIRE))
		return EBUSY;

	error = nvmm_machine_alloc(owner, &mach);
	if (error)
		return error;

	/* Zero out the host mappings. */
	memset(&mach->hmap, 0, sizeof(mach->hmap));
	__atomic_store_n(&mach->s3_quiesced, false, __ATOMIC_RELEASE);
	__atomic_store_n(&mach->running_vcpus, 0U, __ATOMIC_RELEASE);

	/* Create the machine vmspace. */
	mach->gpa_begin = 0;
	mach->gpa_end = NVMM_MAX_RAM;
	mach->vm = os_vmspace_create(mach->gpa_begin, mach->gpa_end);
	if (mach->vm == NULL) {
		error = ENOMEM;
		goto fail_vm;
	}

	/* Create the comm vmobj. */
	mach->commvmobj = os_vmobj_create(
	    NVMM_MAX_VCPUS * NVMM_COMM_PAGE_SIZE);
	if (mach->commvmobj == NULL) {
		error = ENOMEM;
		goto fail_comm;
	}

	/* Allocate IRQ chips */
	mach->vioapic = nvmm_vioapic_create(mach);
	if (mach->vioapic == NULL) {
		error = ENOMEM;
		goto fail_vioapic;
	}

	mach->vpic = nvmm_vpic_create(mach);
	if (mach->vpic == NULL) {
		error = ENOMEM;
		goto fail_vpic;
	}

	mach->vpit = nvmm_vpit_create(mach);
	if (mach->vpit == NULL) {
		error = ENOMEM;
		goto fail_vpit;
	}

	error = (*nvmm_impl->machine_create)(mach);
	if (error != 0)
		goto fail_impl;
	(*nvmm_impl->machine_create)(mach);
	nvmm_pt_machine_init(mach);

	args->machid = mach->machid;
	nvmm_machine_put(mach);

	return 0;

fail_impl:
	nvmm_vpit_destroy(mach->vpit);
	mach->vpit = NULL;
fail_vpit:
	nvmm_vpic_destroy(mach->vpic);
	mach->vpic = NULL;
fail_vpic:
	nvmm_vioapic_destroy(mach->vioapic);
	mach->vioapic = NULL;
fail_vioapic:
	os_vmobj_rel(mach->commvmobj);
	mach->commvmobj = NULL;
fail_comm:
	os_vmspace_destroy(mach->vm);
	mach->vm = NULL;
fail_vm:
	mach->owner = NULL;
	nvmm_machine_free(mach);
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_do_machine_destroy(struct nvmm_machine *mach)
{
	struct nvmm_cpu *vcpu;
	int error;
	size_t i;

	/*
	 * Quiesce passthrough PCI devices, hardware MSI ISRs, and IOMMU domain
	 * FIRST so no real hardware can DMA or fire ISRs during teardown.
	 */
	error = nvmm_pt_machine_destroy(mach);
	if (error != 0) {
		__atomic_store_n(&mach->owner, NULL, __ATOMIC_RELEASE);
		return error;
	}

	/*
	 * Stop timer-driven IRQ sources next so no asynchronous timer or
	 * worker thread can touch vpic/vioapic/vcpus while they tear down.
	 */
	if (mach->vpit != NULL) {
		nvmm_vpit_destroy(mach->vpit);
		mach->vpit = NULL;
	}

	for (i = 0; i < NVMM_MAX_VCPUS; i++) {
		error = nvmm_vcpu_get(mach, i, &vcpu);
		if (error)
			continue;

		(*nvmm_impl->vcpu_destroy)(mach, vcpu);
		nvmm_vlapic_destroy(mach, vcpu);
		nvmm_vcpu_free(mach, vcpu);
		nvmm_vcpu_put(vcpu);
		os_atomic_dec_uint(&mach->ncpus);
	}

	/* Free remaining IRQ chips */
	if (mach->vpic != NULL) {
		nvmm_vpic_destroy(mach->vpic);
		mach->vpic = NULL;
	}
	if (mach->vioapic != NULL) {
		nvmm_vioapic_destroy(mach->vioapic);
		mach->vioapic = NULL;
	}

	/* Destroy the machine vmspace before freeing machdata so any page-daemon
	 * flush callbacks see valid machdata until torn down. */
	os_vmspace_destroy(mach->vm);

	(*nvmm_impl->machine_destroy)(mach);

	/* Free the comm vmobj. */
	os_vmobj_rel(mach->commvmobj);

	/* Drop the kernel vmobj refs. */
	for (i = 0; i < NVMM_MAX_HMAPPINGS; i++) {
		if (!mach->hmap[i].present)
			continue;
		os_vmobj_rel(mach->hmap[i].vmobj);
	}

	nvmm_machine_free(mach);
	return 0;
}

static int
nvmm_machine_destroy(struct nvmm_owner *owner,
    struct nvmm_ioc_machine_destroy *args)
{
	struct nvmm_machine *mach;
	int error;

	error = nvmm_machine_get_internal(owner, args->machid, &mach, true, true);
	if (error)
		return error;

	error = nvmm_do_machine_destroy(mach);

	nvmm_machine_put(mach);

	return error;
}

static int
nvmm_machine_configure(struct nvmm_owner *owner,
    struct nvmm_ioc_machine_configure *args)
{
	struct nvmm_machine *mach;
	size_t allocsz;
	uint64_t op;
	void *data;
	int error;

	op = NVMM_MACH_CONF_MD(args->op);
	if (__predict_false(op >= nvmm_impl->mach_conf_max)) {
		return EINVAL;
	}

	allocsz = nvmm_impl->mach_conf_sizes[op];
	data = os_mem_alloc(allocsz);
	if (data == NULL)
		return ENOMEM;

	error = nvmm_machine_get(owner, args->machid, &mach, true);
	if (error) {
		os_mem_free(data, allocsz);
		return error;
	}

	error = os_copy_from_user(args->conf, data, allocsz);
	if (error) {
		goto out;
	}

	error = (*nvmm_impl->machine_configure)(mach, op, data);

out:
	nvmm_machine_put(mach);
	os_mem_free(data, allocsz);
	return error;
}

static int
nvmm_vcpu_create(struct nvmm_owner *owner, struct nvmm_ioc_vcpu_create *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vcpu_alloc(mach, args->cpuid, &vcpu);
	if (error)
		goto out;

	/* Map the comm page on the kernel side, as wired. */
	error = os_vmobj_map_kern(os_kernel_map, (vaddr_t *)&vcpu->comm,
	    NVMM_COMM_PAGE_SIZE, mach->commvmobj,
	    args->cpuid * NVMM_COMM_PAGE_SIZE, true /* wired */,
	    false /* !fixed */, true /* shared */, PROT_READ | PROT_WRITE,
	    PROT_READ | PROT_WRITE);
	if (error) {
		nvmm_vcpu_free(mach, vcpu);
		nvmm_vcpu_put(vcpu);
		goto out;
	}

	memset(vcpu->comm, 0, NVMM_COMM_PAGE_SIZE);

	/* Map the comm page on the user side, as pageable. */
	error = os_vmobj_map_user(os_curproc_map, (vaddr_t *)&args->comm,
	    NVMM_COMM_PAGE_SIZE, mach->commvmobj,
	    args->cpuid * NVMM_COMM_PAGE_SIZE, false /* !wired */,
	    false /* !fixed */, true /* shared */, PROT_READ | PROT_WRITE,
	    PROT_READ | PROT_WRITE);
	if (error) {
		nvmm_vcpu_free(mach, vcpu);
		nvmm_vcpu_put(vcpu);
		goto out;
	}

	/* Allocate and attach vLAPIC */
	error = nvmm_vlapic_create(mach, vcpu);
	if (error) {
		os_vmobj_unmap(os_curproc_map, (vaddr_t)args->comm,
		    (vaddr_t)args->comm + NVMM_COMM_PAGE_SIZE, false);
		args->comm = NULL;
		nvmm_vcpu_free(mach, vcpu);
		nvmm_vcpu_put(vcpu);
		goto out;
	}

	error = (*nvmm_impl->vcpu_create)(mach, vcpu);
	if (error) {
		nvmm_vlapic_destroy(mach, vcpu);
		os_vmobj_unmap(os_curproc_map, (vaddr_t)args->comm,
		    (vaddr_t)args->comm + NVMM_COMM_PAGE_SIZE, false);
		args->comm = NULL;
		nvmm_vcpu_free(mach, vcpu);
		nvmm_vcpu_put(vcpu);
		goto out;
	}

	nvmm_vcpu_put(vcpu);
	os_atomic_inc_uint(&mach->ncpus);

out:
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_vcpu_destroy(struct nvmm_owner *owner, struct nvmm_ioc_vcpu_destroy *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vcpu_get(mach, args->cpuid, &vcpu);
	if (error)
		goto out;

	(*nvmm_impl->vcpu_destroy)(mach, vcpu);
	nvmm_vlapic_destroy(mach, vcpu);
	nvmm_vcpu_free(mach, vcpu);
	nvmm_vcpu_put(vcpu);
	os_atomic_dec_uint(&mach->ncpus);

out:
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_vcpu_configure(struct nvmm_owner *owner,
    struct nvmm_ioc_vcpu_configure *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	size_t allocsz;
	uint64_t op;
	void *data;
	int error;

	op = NVMM_VCPU_CONF_MD(args->op);
	if (__predict_false(op >= nvmm_impl->vcpu_conf_max))
		return EINVAL;

	allocsz = nvmm_impl->vcpu_conf_sizes[op];
	data = os_mem_alloc(allocsz);
	if (data == NULL)
		return ENOMEM;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error) {
		os_mem_free(data, allocsz);
		return error;
	}

	error = nvmm_vcpu_get(mach, args->cpuid, &vcpu);
	if (error) {
		nvmm_machine_put(mach);
		os_mem_free(data, allocsz);
		return error;
	}

	error = os_copy_from_user(args->conf, data, allocsz);
	if (error) {
		goto out;
	}

	error = (*nvmm_impl->vcpu_configure)(vcpu, op, data);

out:
	nvmm_vcpu_put(vcpu);
	nvmm_machine_put(mach);
	os_mem_free(data, allocsz);
	return error;
}

static int
nvmm_vcpu_setstate(struct nvmm_owner *owner,
    struct nvmm_ioc_vcpu_setstate *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vcpu_get(mach, args->cpuid, &vcpu);
	if (error)
		goto out;

	(*nvmm_impl->vcpu_setstate)(vcpu);
	nvmm_vcpu_put(vcpu);

out:
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_vcpu_getstate(struct nvmm_owner *owner,
    struct nvmm_ioc_vcpu_getstate *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vcpu_get(mach, args->cpuid, &vcpu);
	if (error)
		goto out;

	(*nvmm_impl->vcpu_getstate)(vcpu);
	nvmm_vcpu_put(vcpu);

out:
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_vcpu_intwin(struct nvmm_owner *owner, struct nvmm_ioc_vcpu_intwin *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	int error;

	if ((args->flags & ~(NVMM_INTWIN_INT | NVMM_INTWIN_NMI)) != 0)
		return EINVAL;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vcpu_get(mach, args->cpuid, &vcpu);
	if (error)
		goto out;

	/* Lightweight call - just enable interrupt window exiting directly */
	if (nvmm_impl->vcpu_intwin == NULL) {
		error = EOPNOTSUPP;
	} else {
		(*nvmm_impl->vcpu_intwin)(vcpu, args->flags);
	}
	nvmm_vcpu_put(vcpu);

out:
	nvmm_machine_put(mach);
	return error;
}

#ifdef __HAIKU__
static bool
nvmm_vcpu_hlt_has_work(struct nvmm_cpu *vcpu, void *arg)
{
	(void)arg;
	return nvmm_vlapic_has_pending_work(vcpu);
}
#endif

static int
nvmm_do_vcpu_run(struct nvmm_machine *mach, struct nvmm_cpu *vcpu,
    struct nvmm_vcpu_exit *exit)
{
	os_vmspace_t *vm = mach->vm;
	int ret;

	memset(exit, 0, sizeof(*exit));
	exit->reason = NVMM_VCPU_EXIT_NONE;

	while (1) {
		/* Got a signal? Or pending resched? Leave. */
		if (__predict_false(os_return_needed())) {
			exit->reason = NVMM_VCPU_EXIT_NONE;
			return 0;
		}
#ifdef __HAIKU__
		if (__predict_false(__atomic_load_n(&mach->wlock_waiters,
		    __ATOMIC_ACQUIRE) > 0)) {
			exit->reason = NVMM_VCPU_EXIT_NONE;
			return 0;
		}
#endif

		/* Run the VCPU. */
		ret = (*nvmm_impl->vcpu_run)(mach, vcpu, exit);
		if (__predict_false(ret != 0)) {
			return ret;
		}

#ifdef __HAIKU__
		/*
		 * Park HLTed vCPUs in-kernel when IF=1 and in-kernel vLAPIC is
		 * active so vLAPIC timers, IPIs, MSIs, vIOAPIC, and vPIC wake
		 * the vCPU directly without userspace polling overhead.
		 * Permanent halt (IF=0, `cli; hlt`) always exits to userland.
		 */
		if (exit->reason == NVMM_VCPU_EXIT_HALTED &&
		    nvmm_hlt_should_park_inkernel(
		        (exit->exitstate.rflags & 0x200ULL) != 0,
		        vcpu->vlapic != NULL && vcpu->vlapic->present)) {
			int wret = haiku_vcpu_wait_hlt(vcpu,
			    nvmm_vcpu_hlt_has_work, mach);
			if (wret == EINTR || wret == EAGAIN) {
				exit->reason = NVMM_VCPU_EXIT_NONE;
				return 0;
			}
			exit->reason = NVMM_VCPU_EXIT_NONE;
			continue;
		}
#endif

		/* Process nested page faults. */
		if (__predict_true(exit->reason != NVMM_VCPU_EXIT_MEMORY)) {
			break;
		}
		if (exit->u.mem.gpa >= mach->gpa_end) {
			break;
		}
		if (os_vmspace_fault(vm, exit->u.mem.gpa, exit->u.mem.prot)) {
			break;
		}

		/* Got a signal? Or pending resched? Leave. */
		if (__predict_false(os_return_needed())) {
			exit->reason = NVMM_VCPU_EXIT_NONE;
			return 0;
		}
	}

	return 0;
}

static int
nvmm_machine_set_s3_state(struct nvmm_owner *owner,
    const struct nvmm_ioc_machine_s3_state *args)
{
	struct nvmm_machine *mach;
	bool want_quiesced;
	int error;

#ifdef __HAIKU__
	if (!haiku_is_privileged())
		return EPERM;
#endif
	if (__atomic_load_n(&sNvmmS3InProgress, __ATOMIC_ACQUIRE))
		return EBUSY;
	if (args->reserved != 0 || args->quiesced > 1U)
		return EINVAL;

	want_quiesced = (args->quiesced != 0);
	error = nvmm_machine_get(owner, args->machid, &mach, true);
	if (error)
		return error;

	error = nvmm_s3_can_quiesce(
	    __atomic_load_n(&mach->running_vcpus, __ATOMIC_ACQUIRE),
	    want_quiesced);
	if (error == 0)
		__atomic_store_n(&mach->s3_quiesced, want_quiesced, __ATOMIC_RELEASE);

	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_vcpu_run(struct nvmm_owner *owner, struct nvmm_ioc_vcpu_run *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	if (__atomic_load_n(&sNvmmS3InProgress, __ATOMIC_ACQUIRE)
	    || !nvmm_s3_vcpu_run_allowed(
	    __atomic_load_n(&mach->s3_quiesced, __ATOMIC_ACQUIRE))) {
		nvmm_machine_put(mach);
		return EBUSY;
	}

	__atomic_add_fetch(&mach->running_vcpus, 1U, __ATOMIC_ACQ_REL);
	error = nvmm_vcpu_get(mach, args->cpuid, &vcpu);
	if (error) {
		__atomic_sub_fetch(&mach->running_vcpus, 1U, __ATOMIC_ACQ_REL);
		goto out;
	}

	error = nvmm_do_vcpu_run(mach, vcpu, &args->exit);
	nvmm_vcpu_put(vcpu);
	__atomic_sub_fetch(&mach->running_vcpus, 1U, __ATOMIC_ACQ_REL);

out:
	nvmm_machine_put(mach);
	return error;
}

/* -------------------------------------------------------------------------- */

static os_vmobj_t *
nvmm_hmapping_getvmobj(struct nvmm_machine *mach, uintptr_t hva, size_t size,
   size_t *off)
{
	struct nvmm_hmapping *hmapping;
	size_t i;

	for (i = 0; i < NVMM_MAX_HMAPPINGS; i++) {
		hmapping = &mach->hmap[i];
		if (!hmapping->present) {
			continue;
		}
		if (hva >= hmapping->hva &&
		    size <= hmapping->size &&
		    (hva - hmapping->hva) <= hmapping->size - size) {
			size_t delta = hva - hmapping->hva;
			if ((size_t)hmapping->cache_offset > SIZE_MAX - delta)
				return NULL;
			*off = (size_t)hmapping->cache_offset + delta;
			return hmapping->vmobj;
		}
	}

	return NULL;
}

static int
nvmm_hmapping_validate(struct nvmm_machine *mach, uintptr_t hva, size_t size)
{
	struct nvmm_hmapping *hmapping;
	size_t i;
	uintptr_t hva_end;
	uintptr_t hmap_end;

	if ((hva % PAGE_SIZE) != 0 || (size % PAGE_SIZE) != 0) {
		return EINVAL;
	}
	if (hva == 0 || size == 0 || size > NVMM_MAX_RAM) {
		return EINVAL;
	}

	/*
	 * Overflow tests MUST be done very carefully to avoid compiler
	 * optimizations from effectively deleting the test.
	 */
	hva_end = hva + size;
	if (hva_end <= hva)
		return EINVAL;
#ifdef __HAIKU__
	if (!IS_USER_ADDRESS(hva) || !IS_USER_ADDRESS(hva_end - 1))
		return EINVAL;
#endif

	/*
	 * Overlap tests
	 */
	for (i = 0; i < NVMM_MAX_HMAPPINGS; i++) {
		hmapping = &mach->hmap[i];

		if (!hmapping->present) {
			continue;
		}
		hmap_end = hmapping->hva + hmapping->size;

		if (hva >= hmapping->hva && hva_end <= hmap_end)
			return EEXIST;
		if (hva >= hmapping->hva && hva < hmap_end)
			return EEXIST;
		if (hva_end > hmapping->hva && hva_end <= hmap_end)
			return EEXIST;
		if (hva <= hmapping->hva && hva_end >= hmap_end)
			return EEXIST;
	}

	return 0;
}

static struct nvmm_hmapping *
nvmm_hmapping_alloc(struct nvmm_machine *mach)
{
	struct nvmm_hmapping *hmapping;
	size_t i;

	for (i = 0; i < NVMM_MAX_HMAPPINGS; i++) {
		hmapping = &mach->hmap[i];
		if (!hmapping->present) {
			hmapping->present = true;
			return hmapping;
		}
	}

	return NULL;
}

static void
nvmm_hmapping_free(struct nvmm_hmapping *hmapping)
{
	if (hmapping->vmobj != NULL)
		os_vmobj_rel(hmapping->vmobj);

	hmapping->present = false;
	hmapping->attached = false;
	hmapping->cache_offset = 0;
	hmapping->vmobj = NULL;
}

static int
nvmm_hmapping_unmap(struct nvmm_machine *mach, uintptr_t hva, size_t size)
{
	struct nvmm_hmapping *hmapping;
	size_t i;

	for (i = 0; i < NVMM_MAX_HMAPPINGS; i++) {
		hmapping = &mach->hmap[i];
		if (!hmapping->present || hmapping->hva != hva ||
		    hmapping->size != size) {
			continue;
		}

		if (!hmapping->attached) {
			os_vmobj_unmap(os_curproc_map, hmapping->hva,
			    hmapping->hva + hmapping->size, false);
		}

		nvmm_hmapping_free(hmapping);
		return 0;
	}

	return ENOENT;
}

static int
nvmm_hva_map(struct nvmm_owner *owner, struct nvmm_ioc_hva_map *args)
{
	struct nvmm_machine *mach;
	struct nvmm_hmapping *hmapping;
	vaddr_t uva;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, true);
	if (error)
		return error;

	error = nvmm_hmapping_validate(mach, args->hva, args->size);
	if (error)
		goto out;

	hmapping = nvmm_hmapping_alloc(mach);
	if (hmapping == NULL) {
		error = ENOBUFS;
		goto out;
	}

	hmapping->attached = false;
	hmapping->cache_offset = 0;
	hmapping->hva = args->hva;
	hmapping->size = args->size;
	hmapping->vmobj = os_vmobj_create(hmapping->size);
	if (hmapping->vmobj == NULL) {
		hmapping->present = false;
		error = ENOMEM;
		goto out;
	}
	uva = hmapping->hva;

	/* Map the vmobj into the user address space, as pageable. */
	error = os_vmobj_map_user(os_curproc_map, &uva, hmapping->size,
	    hmapping->vmobj, 0, false /* !wired */, true /* fixed */,
	    true /* shared */, PROT_READ | PROT_WRITE, PROT_READ | PROT_WRITE);
	if (error) {
		nvmm_hmapping_free(hmapping);
	}

out:
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_hva_attach(struct nvmm_owner *owner, struct nvmm_ioc_hva_map *args)
{
#if defined(__HAIKU__)
	struct nvmm_machine *mach;
	struct nvmm_hmapping *hmapping;
	voff_t cache_off = 0;
	size_t i;
	uintptr_t hva_end;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, true);
	if (error)
		return error;

	error = nvmm_hmapping_validate(mach, args->hva, args->size);
	if (error)
		goto out;

	/* Reject any overlap (including exact containment) for attached areas. */
	hva_end = args->hva + args->size;
	for (i = 0; i < NVMM_MAX_HMAPPINGS; i++) {
		if (!mach->hmap[i].present)
			continue;
		if (args->hva < mach->hmap[i].hva + mach->hmap[i].size &&
		    hva_end > mach->hmap[i].hva) {
			error = EEXIST;
			goto out;
		}
	}

	hmapping = nvmm_hmapping_alloc(mach);
	if (hmapping == NULL) {
		error = ENOBUFS;
		goto out;
	}

	hmapping->hva = args->hva;
	hmapping->size = args->size;
	hmapping->attached = true;
	hmapping->vmobj = os_vmobj_attach_user(os_curproc_map, args->hva,
	    args->size, &cache_off);
	if (hmapping->vmobj == NULL) {
		nvmm_hmapping_free(hmapping);
		error = EACCES;
		goto out;
	}
	hmapping->cache_offset = cache_off;

out:
	nvmm_machine_put(mach);
	return error;
#else
	(void)owner;
	(void)args;
	return EOPNOTSUPP;
#endif
}

static int
nvmm_hva_unmap(struct nvmm_owner *owner, struct nvmm_ioc_hva_unmap *args)
{
	struct nvmm_machine *mach;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, true);
	if (error)
		return error;

	if (nvmm_pt_hva_is_pinned(mach, args->hva, args->size)) {
		nvmm_machine_put(mach);
		return EBUSY;
	}

	error = nvmm_hmapping_unmap(mach, args->hva, args->size);

	nvmm_machine_put(mach);
	return error;
}

/* -------------------------------------------------------------------------- */

static int
nvmm_gpa_map(struct nvmm_owner *owner, struct nvmm_ioc_gpa_map *args)
{
	struct nvmm_machine *mach;
	os_vmobj_t *vmobj;
	os_vmmap_t *vmmap;
	gpaddr_t gpa;
	gpaddr_t gpa_end;
	size_t off;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	if ((args->prot & ~(PROT_READ|PROT_WRITE|PROT_EXEC)) != 0) {
		error = EINVAL;
		goto out;
	}

	/*
	 * Overflow tests MUST be done very carefully to avoid compiler
	 * optimizations from effectively deleting the test.
	 */
	gpa = args->gpa;
	gpa_end = gpa + args->size;
	if (gpa_end <= gpa) {
		error = EINVAL;
		goto out;
	}

	if ((gpa % PAGE_SIZE) != 0 || (args->size % PAGE_SIZE) != 0 ||
	    (args->hva % PAGE_SIZE) != 0) {
		error = EINVAL;
		goto out;
	}
	if (args->hva == 0) {
		error = EINVAL;
		goto out;
	}

	if (gpa < mach->gpa_begin || gpa >= mach->gpa_end) {
		error = EINVAL;
		goto out;
	}
	if (gpa_end  > mach->gpa_end) {
		error = EINVAL;
		goto out;
	}

	if (nvmm_pt_gpa_is_pinned(mach, gpa, args->size) ||
	    nvmm_pt_gpa_is_mmio(mach, gpa, args->size)) {
		error = EBUSY;
		goto out;
	}

	vmobj = nvmm_hmapping_getvmobj(mach, args->hva, args->size, &off);
	if (vmobj == NULL) {
		error = EINVAL;
		goto out;
	}

	/* Map the vmobj into the machine address space, as pageable. */
	vmmap = os_vmspace_get_vmmap(mach->vm);
	error = os_vmobj_map_user(vmmap, &gpa, args->size, vmobj, off,
	    false /* !wired */, true /* fixed */, false /* !shared */,
	    args->prot, PROT_READ | PROT_WRITE | PROT_EXEC);

out:
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_gpa_unmap(struct nvmm_owner *owner, struct nvmm_ioc_gpa_unmap *args)
{
	struct nvmm_machine *mach;
	os_vmmap_t *vmmap;
	gpaddr_t gpa;
	gpaddr_t gpa_end;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	/*
	 * Overflow tests MUST be done very carefully to avoid compiler
	 * optimizations from effectively deleting the test.
	 */
	gpa = args->gpa;
	gpa_end = gpa + args->size;
	if (gpa_end <= gpa) {
		error = EINVAL;
		goto out;
	}

	if ((gpa % PAGE_SIZE) != 0 || (args->size % PAGE_SIZE) != 0) {
		error = EINVAL;
		goto out;
	}
	if (gpa < mach->gpa_begin || gpa >= mach->gpa_end) {
		error = EINVAL;
		goto out;
	}
	if (gpa_end > mach->gpa_end) {
		error = EINVAL;
		goto out;
	}

	if (nvmm_pt_gpa_is_pinned(mach, gpa, args->size) ||
	    nvmm_pt_gpa_is_mmio(mach, gpa, args->size)) {
		error = EBUSY;
		goto out;
	}

	/* Unmap the memory from the machine. */
	vmmap = os_vmspace_get_vmmap(mach->vm);
	os_vmobj_unmap(vmmap, gpa, gpa + args->size, false);

out:
	nvmm_machine_put(mach);
	return error;
}

/* -------------------------------------------------------------------------- */

static int
nvmm_ctl(struct nvmm_owner *owner, struct nvmm_ioc_ctl *args)
{
	(void)owner;
	(void)args;
	return EPERM;
}

/* -------------------------------------------------------------------------- */

const struct nvmm_impl *
nvmm_ident(void)
{
	size_t i;

	for (i = 0; i < __arraycount(nvmm_impl_list); i++) {
		if ((*nvmm_impl_list[i]->ident)())
			return nvmm_impl_list[i];
	}

	return NULL;
}

int
nvmm_init(void)
{
	size_t i, n;

	nvmm_impl = nvmm_ident();
	if (nvmm_impl == NULL)
		return ENOTSUP;

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		machines[i].machid = i;
#ifdef __HAIKU__
		machines[i].wlock_waiters = 0;
#endif
		os_rwl_init(&machines[i].lock);
		os_spinlock_init(&machines[i].irq_lock);
		for (n = 0; n < NVMM_MAX_VCPUS; n++) {
			machines[i].cpus[n].present = false;
			machines[i].cpus[n].cpuid = n;
#ifdef __HAIKU__
			machines[i].cpus[n].hlt_sem = -1;
			machines[i].cpus[n].hlt_waiting = 0;
#endif
			os_mtx_init(&machines[i].cpus[n].lock);
		}
	}

	(*nvmm_impl->init)();

	return 0;
}

void
nvmm_fini(void)
{
	size_t i, n;

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		os_spinlock_destroy(&machines[i].irq_lock);
		os_rwl_destroy(&machines[i].lock);
		for (n = 0; n < NVMM_MAX_VCPUS; n++) {
			os_mtx_destroy(&machines[i].cpus[n].lock);
		}
	}

	(*nvmm_impl->fini)();
	nvmm_impl = NULL;
}

void
nvmm_suspend(void)
{
	if (nvmm_impl != NULL && nvmm_impl->vcpu_suspend != NULL) {
		size_t i, n;
		for (i = 0; i < NVMM_MAX_MACHINES; i++) {
			struct nvmm_machine *mach = &machines[i];
			if (!__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE))
				continue;
#ifdef __HAIKU__
			if (rw_lock_read_lock_with_timeout(&mach->lock,
			    B_RELATIVE_TIMEOUT, 200000) != B_OK) {
				continue;
			}
#else
			os_rwl_rlock(&mach->lock);
#endif
			if (mach->present) {
				for (n = 0; n < NVMM_MAX_VCPUS; n++) {
					struct nvmm_cpu *vcpu = &mach->cpus[n];
					if (vcpu->present)
						(*nvmm_impl->vcpu_suspend)(vcpu);
				}
			}
			os_rwl_unlock(&mach->lock);
		}
	}
	if (nvmm_impl != NULL && nvmm_impl->suspend != NULL)
		(*nvmm_impl->suspend)();
}

void
nvmm_resume(void)
{
	if (nvmm_impl != NULL && nvmm_impl->resume != NULL)
		(*nvmm_impl->resume)();
}

void
nvmm_vcpu_kick_hcpu(int hcpu)
{
#ifdef __HAIKU__
	if (hcpu != -1) {
		haiku_vcpu_kick(hcpu);
	}
#else
	if (hcpu != -1 && hcpu != os_curcpu_number()) {
		os_ipi_kickall();
	}
#endif
}

void
nvmm_vcpu_wake_hlt(struct nvmm_cpu *vcpu)
{
#ifdef __HAIKU__
	haiku_vcpu_wake_hlt(vcpu);
#else
	(void)vcpu;
#endif
}

void
nvmm_vcpu_kick(struct nvmm_cpu *vcpu)
{
	int hcpu = __atomic_load_n(&vcpu->hcpu_last, __ATOMIC_ACQUIRE);
	nvmm_vcpu_wake_hlt(vcpu);
	nvmm_vcpu_kick_hcpu(hcpu);
}

static int
nvmm_lapic_ctrl(struct nvmm_owner *owner, struct nvmm_ioc_lapic_ctrl *args)
{
	struct nvmm_machine *mach;
	struct nvmm_cpu *vcpu;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vcpu_get(mach, args->cpuid, &vcpu);
	if (error) {
		nvmm_machine_put(mach);
		return error;
	}

	error = nvmm_vlapic_ioctl(vcpu, NVMM_IOC_LAPIC_CTRL, args);

	nvmm_vcpu_put(vcpu);
	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_ioapic_ctrl(struct nvmm_owner *owner, struct nvmm_ioc_ioapic_ctrl *args)
{
	struct nvmm_machine *mach;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vioapic_ioctl(mach, NVMM_IOC_IOAPIC_CTRL, args);

	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_ioapic_set_irq(struct nvmm_owner *owner, struct nvmm_ioc_irq_line *args)
{
	struct nvmm_machine *mach;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vioapic_set_irq(mach, args->irq, args->level != 0);

	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_pic_ctrl(struct nvmm_owner *owner, struct nvmm_ioc_pic_ctrl *args)
{
	struct nvmm_machine *mach;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vpic_ioctl(mach, NVMM_IOC_PIC_CTRL, args);

	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_pic_set_irq(struct nvmm_owner *owner, struct nvmm_ioc_irq_line *args)
{
	struct nvmm_machine *mach;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vpic_set_irq(mach, args->irq, args->level != 0);

	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_vlapic_msi_ioctl(struct nvmm_owner *owner,
    struct nvmm_ioc_vlapic_msi *args)
{
	struct nvmm_machine *mach;
	int error;

	error = nvmm_machine_get(owner, args->machid, &mach, false);
	if (error)
		return error;

	error = nvmm_vlapic_msi_inject(mach, args->addr, args->data);

	nvmm_machine_put(mach);
	return error;
}

static int
nvmm_iommu_info_ioctl(struct nvmm_ioc_iommu_info *args)
{
#ifdef __HAIKU__
	if (!haiku_is_privileged())
		return EPERM;
#endif
	if (__atomic_load_n(&sNvmmS3InProgress, __ATOMIC_ACQUIRE))
		return EBUSY;
	nvmm_vtd_get_info(args);
	return 0;
}

static int
nvmm_pt_dispatch_mach(struct nvmm_owner *owner, nvmm_machid_t machid,
    unsigned long cmd, void *data)
{
	struct nvmm_machine *mach;
	int error;

#ifdef __HAIKU__
	if (!haiku_is_privileged())
		return EPERM;
#endif
	if (__atomic_load_n(&sNvmmS3InProgress, __ATOMIC_ACQUIRE))
		return EBUSY;

	/* Operations that can quarantine a VM must run with all vCPUs out. */
	bool writer = cmd == NVMM_IOC_PCI_ATTACH || cmd == NVMM_IOC_PCI_DETACH
	    || cmd == NVMM_IOC_PCI_MSI_UNMAP || cmd == NVMM_IOC_IOMMU_MAP
	    || cmd == NVMM_IOC_IOMMU_UNMAP;
	error = nvmm_machine_get(owner, machid, &mach, writer);
	if (error)
		return error;

	switch (cmd) {
	case NVMM_IOC_PCI_ATTACH:
		error = nvmm_pt_pci_attach(mach, data);
		break;
	case NVMM_IOC_PCI_DETACH:
		error = nvmm_pt_pci_detach(mach, data);
		break;
	case NVMM_IOC_PCI_CONFIG:
		error = nvmm_pt_pci_config(mach, data);
		break;
	case NVMM_IOC_PCI_RESET:
		error = nvmm_pt_pci_reset(mach, data);
		break;
	case NVMM_IOC_PCI_MSI_MAP:
		error = nvmm_pt_pci_msi_map(mach, data);
		break;
	case NVMM_IOC_PCI_MSI_UNMAP:
		error = nvmm_pt_pci_msi_unmap(mach, data);
		break;
	case NVMM_IOC_GPA_MAP_MMIO:
		error = nvmm_pt_gpa_map_mmio(mach, data);
		break;
	case NVMM_IOC_GPA_UNMAP_MMIO:
		error = nvmm_pt_gpa_unmap_mmio(mach, data);
		break;
	case NVMM_IOC_IOMMU_MAP:
		error = nvmm_pt_iommu_map(mach, data);
		break;
	case NVMM_IOC_IOMMU_UNMAP:
		error = nvmm_pt_iommu_unmap(mach, data);
		break;
	case NVMM_IOC_PCI_KDL_FB:
		error = nvmm_pt_pci_kdl_fb(mach, data);
		break;
	default:
		error = EINVAL;
		break;
	}

	nvmm_machine_put(mach);
	return error;
}
/* -------------------------------------------------------------------------- */

int
nvmm_ioctl(struct nvmm_owner *owner, unsigned long cmd, void *data)
{
	switch (cmd) {
	case NVMM_IOC_CAPABILITY:
		return nvmm_capability(owner, data);
	case NVMM_IOC_MACHINE_CREATE:
		return nvmm_machine_create(owner, data);
	case NVMM_IOC_MACHINE_DESTROY:
		return nvmm_machine_destroy(owner, data);
	case NVMM_IOC_MACHINE_CONFIGURE:
		return nvmm_machine_configure(owner, data);
	case NVMM_IOC_MACHINE_S3_STATE:
		return nvmm_machine_set_s3_state(owner, data);
	case NVMM_IOC_VCPU_CREATE:
		return nvmm_vcpu_create(owner, data);
	case NVMM_IOC_VCPU_DESTROY:
		return nvmm_vcpu_destroy(owner, data);
	case NVMM_IOC_VCPU_CONFIGURE:
		return nvmm_vcpu_configure(owner, data);
	case NVMM_IOC_VCPU_SETSTATE:
		return nvmm_vcpu_setstate(owner, data);
	case NVMM_IOC_VCPU_GETSTATE:
		return nvmm_vcpu_getstate(owner, data);
	case NVMM_IOC_VCPU_RUN:
		return nvmm_vcpu_run(owner, data);
	case NVMM_IOC_VCPU_INTWIN:
		return nvmm_vcpu_intwin(owner, data);
	case NVMM_IOC_GPA_MAP:
		return nvmm_gpa_map(owner, data);
	case NVMM_IOC_GPA_UNMAP:
		return nvmm_gpa_unmap(owner, data);
	case NVMM_IOC_HVA_MAP:
		return nvmm_hva_map(owner, data);
	case NVMM_IOC_HVA_ATTACH:
		return nvmm_hva_attach(owner, data);
	case NVMM_IOC_HVA_UNMAP:
		return nvmm_hva_unmap(owner, data);
	case NVMM_IOC_CTL:
		return nvmm_ctl(owner, data);
	case NVMM_IOC_LAPIC_CTRL:
		return nvmm_lapic_ctrl(owner, data);
	case NVMM_IOC_IOAPIC_CTRL:
		return nvmm_ioapic_ctrl(owner, data);
	case NVMM_IOC_PIC_CTRL:
		return nvmm_pic_ctrl(owner, data);
	case NVMM_IOC_IOAPIC_SET_IRQ:
		return nvmm_ioapic_set_irq(owner, data);
	case NVMM_IOC_PIC_SET_IRQ:
		return nvmm_pic_set_irq(owner, data);
	case NVMM_IOC_VLAPIC_MSI:
		return nvmm_vlapic_msi_ioctl(owner, data);
	case NVMM_IOC_IOMMU_INFO:
		return nvmm_iommu_info_ioctl(data);
	case NVMM_IOC_IOMMU_CAPABILITY:
		*(uint32_t *)data = nvmm_vtd_get_kind();
		return 0;
	case NVMM_IOC_PCI_CHECK:
#ifdef __HAIKU__
		if (!haiku_is_privileged())
			return EPERM;
#endif
		return nvmm_pt_pci_check(data);
	case NVMM_IOC_PCI_ATTACH:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_pci_attach *)data)->machid, cmd, data);
	case NVMM_IOC_PCI_DETACH:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_pci_detach *)data)->machid, cmd, data);
	case NVMM_IOC_PCI_CONFIG:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_pci_config *)data)->machid, cmd, data);
	case NVMM_IOC_PCI_RESET:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_pci_reset *)data)->machid, cmd, data);
	case NVMM_IOC_PCI_MSI_MAP:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_pci_msi_map *)data)->machid, cmd, data);
	case NVMM_IOC_PCI_MSI_UNMAP:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_pci_msi_unmap *)data)->machid, cmd, data);
	case NVMM_IOC_GPA_MAP_MMIO:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_gpa_map_mmio *)data)->machid, cmd, data);
	case NVMM_IOC_GPA_UNMAP_MMIO:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_gpa_unmap_mmio *)data)->machid, cmd, data);
	case NVMM_IOC_IOMMU_MAP:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_iommu_map *)data)->machid, cmd, data);
	case NVMM_IOC_IOMMU_UNMAP:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_iommu_unmap *)data)->machid, cmd, data);
	case NVMM_IOC_PCI_KDL_FB:
		return nvmm_pt_dispatch_mach(owner,
		    ((struct nvmm_ioc_pci_kdl_fb *)data)->machid, cmd, data);
	default:
		return EINVAL;
	}
}

/* -------------------------------------------------------------------------- */

void
nvmm_kill_machines(struct nvmm_owner *owner)
{
	struct nvmm_machine *mach;
	size_t i;

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		mach = &machines[i];

		if (!__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&mach->owner, __ATOMIC_ACQUIRE) != owner)
			continue;

		nvmm_machine_wlock(mach);

		if (!mach->present || mach->owner != owner) {
			os_rwl_unlock(&mach->lock);
			continue;
		}

		nvmm_do_machine_destroy(mach);

		os_rwl_unlock(&mach->lock);
	}
}

bool
nvmm_all_machines_s3_quiesced(void)
{
#ifdef __HAIKU__
	size_t i;
	uint64_t present[(NVMM_MAX_MACHINES + 63U) / 64U];
	uint64_t quiesced[(NVMM_MAX_MACHINES + 63U) / 64U];
	memset(present, 0, sizeof(present));
	memset(quiesced, 0, sizeof(quiesced));

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		struct nvmm_machine *mach = &machines[i];
		if (!__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE))
			continue;
		if (rw_lock_read_lock_with_timeout(&mach->lock,
		    B_RELATIVE_TIMEOUT, 200000) != B_OK) {
			return false;
		}
		if (mach->present) {
			size_t word = i / 64U;
			uint64_t bit = 1ULL << (i & 63U);
			present[word] |= bit;
			if (__atomic_load_n(&mach->s3_quiesced, __ATOMIC_ACQUIRE))
				quiesced[word] |= bit;
		}
		rw_lock_read_unlock(&mach->lock);
	}
	return nvmm_s3_all_quiesced_words(present, quiesced,
	    (NVMM_MAX_MACHINES + 63U) / 64U);
#else
	return nvmm_nmachines == 0;
#endif
}

bool
nvmm_s3_begin_suspend(void)
{
	__atomic_store_n(&sNvmmS3InProgress, true, __ATOMIC_RELEASE);
	if (!nvmm_all_machines_s3_quiesced()) {
		__atomic_store_n(&sNvmmS3InProgress, false, __ATOMIC_RELEASE);
		return false;
	}
	return true;
}

void
nvmm_s3_end_suspend(void)
{
	__atomic_store_n(&sNvmmS3InProgress, false, __ATOMIC_RELEASE);
}

int
nvmm_pt_suspend_all(void)
{
#ifdef __HAIKU__
	size_t i;

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		struct nvmm_machine *mach = &machines[i];
		if (!__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE))
			continue;
		if (rw_lock_read_lock_with_timeout(&mach->lock,
		    B_RELATIVE_TIMEOUT, 200000) != B_OK) {
			return EBUSY;
		}
		int err = 0;
		if (mach->present)
			err = nvmm_pt_machine_suspend(mach);
		rw_lock_read_unlock(&mach->lock);
		if (err != 0)
			return err;
	}
#endif
	return 0;
}

void
nvmm_pt_resume_all(bool vtd_ok)
{
#ifdef __HAIKU__
	size_t i;

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		struct nvmm_machine *mach = &machines[i];
		if (!__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE))
			continue;
		if (rw_lock_read_lock_with_timeout(&mach->lock,
		    B_RELATIVE_TIMEOUT, 2000000) != B_OK) {
			continue;
		}
		if (mach->present)
			nvmm_pt_machine_resume(mach, vtd_ok);
		rw_lock_read_unlock(&mach->lock);
	}
#else
	(void)vtd_ok;
#endif
}

void
nvmm_shutdown_quiesce(void)
{
#ifdef __HAIKU__
	size_t i;

	nvmm_pt_begin_shutdown();

	for (i = 0; i < NVMM_MAX_MACHINES; i++) {
		struct nvmm_machine *mach = &machines[i];
		if (!__atomic_load_n(&mach->present, __ATOMIC_ACQUIRE)
		    || rw_lock_read_lock_with_timeout(&mach->lock,
		        B_RELATIVE_TIMEOUT, 200000) != B_OK) {
			continue;
		}
		if (mach->present)
			nvmm_pt_machine_quiesce(mach);
		rw_lock_read_unlock(&mach->lock);
	}
#endif
}
