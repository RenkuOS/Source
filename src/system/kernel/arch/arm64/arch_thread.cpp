/*
 * Copyright 2019-2022 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#include <thread.h>
#include <arch_thread.h>

#include <arch_cpu.h>
#include <arch/thread.h>
#include <boot/stage2.h>
#include <commpage_defs.h>
#include <kernel.h>
#include <thread.h>
#include <tls.h>
#include <vm/vm_types.h>
#include <vm/VMAddressSpace.h>
#include <arch_vm.h>
#include <arch/vm.h>
#include <arch/vm_translation_map.h>

#include <string.h>

//#define TRACE_ARCH_THREAD
#ifdef TRACE_ARCH_THREAD
#	define TRACE(x) dprintf x
#else
#	define TRACE(x) ;
#endif


void
arm64_push_iframe(struct iframe_stack *stack, struct iframe *frame)
{
	ASSERT(stack->index < IFRAME_TRACE_DEPTH);
	stack->frames[stack->index++] = frame;
}


void
arm64_pop_iframe(struct iframe_stack *stack)
{
	ASSERT(stack->index > 0);
	stack->index--;
}


status_t
arch_thread_init(struct kernel_args *args)
{
	return B_OK;
}


status_t
arch_team_init_team_struct(Team *team, bool kernel)
{
	return B_OK;
}


status_t
arch_thread_init_thread_struct(Thread *thread)
{
	return B_OK;
}


void
arch_thread_init_kthread_stack(Thread* thread, void* _stack, void* _stackTop,
	void (*function)(void*), const void* data)
{
	memset(&thread->arch_info, 0, sizeof(arch_thread));
	thread->arch_info.regs[10] = (uint64_t)data;
	thread->arch_info.regs[11] = (uint64_t)function;
	thread->arch_info.regs[12] = (uint64_t)_stackTop;
}


status_t
arch_thread_init_tls(Thread *thread)
{
	thread->user_local_storage =
		thread->user_stack_base + thread->user_stack_size;
	return B_OK;
}

extern "C" void _arch_context_swap(arch_thread *from, arch_thread *to);


void
arch_thread_context_switch(Thread *from, Thread *to)
{
	arch_vm_aspace_swap(from->team->address_space, to->team->address_space);
	_arch_context_swap(&from->arch_info, &to->arch_info);
}


void
arch_thread_dump_info(void *info)
{
}


extern "C" void _eret_with_iframe(iframe *frame, uint64 kernelStackTop);


/*!	Arms EL0 software step on this CPU only for a thread the debugger is
	single-stepping, since MDSCR_EL1 is per CPU. Call it with interrupts
	disabled on every return to EL0, so the thread cannot move to another
	CPU before the eret.
*/
void
arm64_sync_user_single_step(Thread* thread)
{
	bool singleStep = (atomic_get(&thread->debug_info.flags)
		& B_THREAD_DEBUG_SINGLE_STEP) != 0;
	arch_cpu_info& cpu = thread->cpu->arch;
	if (cpu.user_single_step != singleStep) {
		// only SS is ours; leave the other bits as the firmware set them
		uint64 mdscr = READ_SPECIALREG(MDSCR_EL1) & ~DBG_MDSCR_SS;
		WRITE_SPECIALREG(MDSCR_EL1, singleStep ? mdscr | DBG_MDSCR_SS : mdscr);
		cpu.user_single_step = singleStep;
	}
}


status_t
arch_thread_enter_userspace(Thread *thread, addr_t entry,
	void *arg1, void *arg2)
{
	addr_t threadExitAddr;
	{
		addr_t commpageAdr = (addr_t)thread->team->commpage_address;
		status_t ret = user_memcpy(&threadExitAddr,
			&((addr_t*)commpageAdr)[COMMPAGE_ENTRY_ARM64_THREAD_EXIT],
			sizeof(threadExitAddr));
		ASSERT(ret == B_OK);
		threadExitAddr += commpageAdr;
	}

	iframe frame;
	memset(&frame, 0, sizeof(frame));

	frame.spsr = 0;
	frame.elr = entry;
	frame.x[0] = (uint64_t)arg1;
	frame.x[1] = (uint64_t)arg2;
	frame.lr = threadExitAddr;
	frame.sp = thread->user_stack_base + thread->user_stack_size;
	frame.tpidr = thread->user_local_storage;

	thread->arch_info.iframes.index = 0;

	// interrupts stay disabled until the eret
	disable_interrupts();
	arm64_sync_user_single_step(thread);
	_eret_with_iframe(&frame, thread->kernel_stack_top - 1);
	return B_ERROR;
}


bool
arch_on_signal_stack(Thread *thread)
{
	iframe_stack* iframes = &thread->arch_info.iframes;
	iframe* frame = iframes->frames[iframes->index - 1];

	return frame->sp >= thread->signal_stack_base
		&& frame->sp < thread->signal_stack_base
			+ thread->signal_stack_size;
}


static uint8*
get_signal_stack(Thread* thread, struct iframe* frame,
	struct sigaction* action, size_t spaceNeeded)
{
	// use the alternate signal stack if we should and can
	if (
		thread->signal_stack_enabled &&
		(action->sa_flags & SA_ONSTACK) != 0 && (
			frame->sp < thread->signal_stack_base ||
			frame->sp >= thread->signal_stack_base + thread->signal_stack_size
		)
	) {
		addr_t stackTop = thread->signal_stack_base
			+ thread->signal_stack_size;
		return (uint8*)ROUNDDOWN(stackTop - spaceNeeded, 16);
	}
	return (uint8*)ROUNDDOWN(frame->sp - spaceNeeded, 16);
}


/*!	Turns a syscall frame (IFRAME_FPU_MODE_SYSCALL), whose fpu holds only
	d8-d15 and FPSR, into a full frame with what userland would get on return:
	the other vector registers and the upper halves of v8-v15 are zero.
	Code that reads frame->fpu must call this first, since the other slots of
	a syscall frame hold stale kernel stack data.
*/
static void
complete_syscall_fpu_frame(iframe* frame)
{
	if (frame->fpu_mode == IFRAME_FPU_MODE_FULL)
		return;

	for (int i = 0; i < 32; i++) {
		if (i < 8 || i > 15)
			frame->fpu.regs[i * 2] = 0;
		frame->fpu.regs[i * 2 + 1] = 0;
	}
	frame->fpu_mode = IFRAME_FPU_MODE_FULL;
}


status_t
arch_setup_signal_frame(Thread *thread, struct sigaction *sa,
	struct signal_frame_data *signalFrameData)
{
	iframe_stack* iframes = &thread->arch_info.iframes;
	iframe *frame = iframes->frames[iframes->index - 1];

	complete_syscall_fpu_frame(frame);

	memcpy(signalFrameData->context.uc_mcontext.x, frame->x, sizeof(frame->x));
	signalFrameData->context.uc_mcontext.x[29] = frame->fp;
	signalFrameData->context.uc_mcontext.lr = frame->lr;
	signalFrameData->context.uc_mcontext.elr = frame->elr;
	signalFrameData->context.uc_mcontext.spsr = frame->spsr;
	signalFrameData->context.uc_mcontext.sp = frame->sp;
	memcpy(signalFrameData->context.uc_mcontext.fp_q, frame->fpu.regs,
		sizeof(signalFrameData->context.uc_mcontext.fp_q));
	signalFrameData->context.uc_mcontext.fpsr = frame->fpu.fpsr;
	signalFrameData->context.uc_mcontext.fpcr = frame->fpu.fpcr;
	signalFrameData->syscall_restart_return_value = thread->arch_info.old_x0;

	signal_get_user_stack(frame->sp, &signalFrameData->context.uc_stack);

	uint8* userStack = get_signal_stack(thread, frame, sa,
		sizeof(*signalFrameData));
	// The stack pointer comes from userland, and user_memcpy() also copies
	// to kernel addresses, so the frame must be checked to be in userland.
	if (!is_user_address_range(userStack, sizeof(*signalFrameData)))
		return B_BAD_ADDRESS;

	status_t res = user_memcpy(userStack, signalFrameData,
		sizeof(*signalFrameData));
	if (res < B_OK)
		return res;

	addr_t commpageAddr = (addr_t)thread->team->commpage_address;
	addr_t signalHandlerAddr;
	res = user_memcpy(&signalHandlerAddr,
		&((addr_t*)commpageAddr)[COMMPAGE_ENTRY_ARM64_SIGNAL_HANDLER],
		sizeof(signalHandlerAddr));
	if (res < B_OK)
		return res;
	signalHandlerAddr += commpageAddr;

	frame->lr = frame->elr;
	frame->sp = (addr_t)userStack;
	frame->elr = signalHandlerAddr;
	frame->x[0] = frame->sp;

	return B_OK;
}


int64
arch_restore_signal_frame(struct signal_frame_data* signalFrameData)
{
	iframe_stack* iframes = &thread_get_current_thread()->arch_info.iframes;
	iframe *frame = iframes->frames[iframes->index - 1];

	thread_get_current_thread()->arch_info.old_x0
		= signalFrameData->syscall_restart_return_value;

	memcpy(frame->x, signalFrameData->context.uc_mcontext.x, sizeof(frame->x));
	frame->fp = signalFrameData->context.uc_mcontext.x[29];
	frame->lr = signalFrameData->context.uc_mcontext.lr;
	frame->elr = signalFrameData->context.uc_mcontext.elr;
	// Only the condition flags are taken from userland. ERET restores PSTATE
	// from SPSR_EL1, including the Exception level and the interrupt masks
	// (Arm ARM DDI 0487D.a, D1-2179), so a user value could return to EL1 or
	// run EL0 with interrupts masked. The rest keeps the EL0 state this
	// syscall was entered with.
	const uint64 userFlags = PSR_N | PSR_Z | PSR_C | PSR_V;
	frame->spsr = (frame->spsr & ~userFlags)
		| (signalFrameData->context.uc_mcontext.spsr & userFlags);
	frame->sp = signalFrameData->context.uc_mcontext.sp;
	memcpy(frame->fpu.regs, signalFrameData->context.uc_mcontext.fp_q,
		sizeof(signalFrameData->context.uc_mcontext.fp_q));
	frame->fpu.fpsr = signalFrameData->context.uc_mcontext.fpsr;
	frame->fpu.fpcr = signalFrameData->context.uc_mcontext.fpcr;
	// This syscall's frame may be a syscall one, which would restore only
	// d8-d15: the interrupted code needs all of the registers back.
	frame->fpu_mode = IFRAME_FPU_MODE_FULL;

	return frame->x[0];
}


void
arch_store_fork_frame(struct arch_fork_arg *arg)
{
	iframe_stack* iframes = &thread_get_current_thread()->arch_info.iframes;
	// A syscall frame's fpu_mode is copied too: the child returns from fork()
	// with the parent's d8-d15 and FPSR, and the other registers zeroed.
	memcpy(&arg->frame, iframes->frames[iframes->index - 1], sizeof(iframe));
	arg->frame.x[0] = 0;
}


void
arch_restore_fork_frame(struct arch_fork_arg *arg)
{
	Thread* thread = thread_get_current_thread();

	// interrupts stay disabled until the eret
	disable_interrupts();
	arm64_sync_user_single_step(thread);
	_eret_with_iframe(&arg->frame, thread->kernel_stack_top - 1);
}
