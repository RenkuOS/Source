/*
 * Copyright 2007, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 * 		François Revol <revol@free.fr>
 *
 * Copyright 2004, Axel Dörfler, axeld@pinc-software.de
 * Distributed under the terms of the MIT License.
 */


#include <KernelExport.h>

#include <boot/stage2.h>
#include <arch/smp.h>
#include <debug.h>
#include <interrupts.h>

#include "soc.h"


status_t
arch_smp_init(kernel_args *args)
{
	return B_OK;
}


/*!	Called on each CPU but the boot one: the banked parts of the interrupt
	controller (its CPU interface, the inter-processor and the timer
	interrupts) and the private timer must be set up on it.
*/
status_t
arch_smp_per_cpu_init(kernel_args *args, int32 cpu)
{
	if (cpu == 0)
		return B_OK;

	InterruptController* controller = InterruptController::Get();
	if (controller != NULL)
		controller->PerCpuInit();

	HardwareTimer* timer = HardwareTimer::Get();
	if (timer != NULL)
		timer->PerCpuInit();

	return B_OK;
}


void
arch_smp_send_multicast_ici(CPUSet& cpuSet)
{
#if KDEBUG
	if (are_interrupts_enabled())
		panic("arch_smp_send_multicast_ici: called with interrupts enabled");
#endif

	InterruptController::Get()->SendMulticastIci(cpuSet);
}


void
arch_smp_send_ici(int32 target_cpu)
{
	InterruptController::Get()->SendUnicastIci(target_cpu);
}


void
arch_smp_send_broadcast_ici()
{
	InterruptController::Get()->SendBroadcastIci();
}
