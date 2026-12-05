/*
 * Copyright 2007, François Revol, revol@free.fr.
 * Distributed under the terms of the MIT License.
 *
 * Copyright 2005, Axel Dörfler, axeld@pinc-softare.de
 * Distributed under the terms of the MIT License.
 */


#include <debugger.h>
#include <interrupts.h>
#include <thread.h>
#include <arch/user_debugger.h>

#include <string.h>

#include <arch_cpu_defs.h>


#warning ARM: WRITEME


void
arch_clear_team_debug_info(struct arch_team_debug_info *info)
{
}


void
arch_destroy_team_debug_info(struct arch_team_debug_info *info)
{
	arch_clear_team_debug_info(info);
}


void
arch_clear_thread_debug_info(struct arch_thread_debug_info *info)
{
}


void
arch_destroy_thread_debug_info(struct arch_thread_debug_info *info)
{
	arch_clear_thread_debug_info(info);
}


void
arch_update_thread_single_step()
{
}


/*!	Returns the frame the thread entered the kernel with from userland: the
	innermost frame on its stack of exception frames whose saved mode is user
	mode, or the frame of its last syscall.
*/
static struct iframe*
get_user_iframe(Thread* thread)
{
	struct iframe_stack& frames = thread->arch_info.iframes;
	for (int32 i = frames.index - 1; i >= 0; i--) {
		struct iframe* frame = frames.frames[i];
		if (frame != NULL && (frame->spsr & CPSR_MODE_MASK) == CPSR_MODE_USR)
			return frame;
	}

	return thread->arch_info.userFrame;
}


static void
get_cpu_state(const struct iframe* frame, debug_cpu_state* cpuState)
{
	memset(cpuState, 0, sizeof(*cpuState));
	cpuState->r0 = frame->r0;
	cpuState->r1 = frame->r1;
	cpuState->r2 = frame->r2;
	cpuState->r3 = frame->r3;
	cpuState->r4 = frame->r4;
	cpuState->r5 = frame->r5;
	cpuState->r6 = frame->r6;
	cpuState->r7 = frame->r7;
	cpuState->r8 = frame->r8;
	cpuState->r9 = frame->r9;
	cpuState->r10 = frame->r10;
	cpuState->r11 = frame->r11;
	cpuState->r12 = frame->r12;
	cpuState->r13 = frame->usr_sp;
	cpuState->r14 = frame->usr_lr;
	cpuState->r15 = frame->pc;
	cpuState->cpsr = frame->spsr;
}


void
arch_set_debug_cpu_state(const debug_cpu_state *cpuState)
{
}


void
arch_get_debug_cpu_state(debug_cpu_state *cpuState)
{
	struct iframe* frame = get_user_iframe(thread_get_current_thread());
	if (frame != NULL)
		get_cpu_state(frame, cpuState);
	else
		memset(cpuState, 0, sizeof(*cpuState));
}


status_t
arch_get_thread_debug_cpu_state(Thread *thread, debug_cpu_state *cpuState)
{
	struct iframe* frame = get_user_iframe(thread);
	if (frame == NULL)
		return B_BAD_VALUE;

	get_cpu_state(frame, cpuState);
	return B_OK;
}


status_t
arch_set_breakpoint(void *address)
{
	return B_ERROR;
}


status_t
arch_clear_breakpoint(void *address)
{
	return B_ERROR;
}


status_t
arch_set_watchpoint(void *address, uint32 type, int32 length)
{
	return B_ERROR;
}


status_t
arch_clear_watchpoint(void *address)
{
	return B_ERROR;
}


bool
arch_has_breakpoints(struct arch_team_debug_info *info)
{
	return false;
}
