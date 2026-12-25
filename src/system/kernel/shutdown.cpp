/*
 * Copyright 2009, Olivier Coursière. All rights reserved.
 * Copyright 2004, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <kernel.h>
#include <smp.h>
#include <syscalls.h>
#include <team.h>
#include <util/AutoLock.h>


#define MAX_SHUTDOWN_HOOKS	16

struct shutdown_hook_entry {
	kernel_shutdown_hook		hook;
	kernel_shutdown_abort_hook	abort_hook;
	void*						cookie;
};

static spinlock sShutdownHooksLock = B_SPINLOCK_INITIALIZER;
static shutdown_hook_entry sShutdownHooks[MAX_SHUTDOWN_HOOKS];
static int32 sShutdownHookCount = 0;
static int32 sShutdownInProgress = 0;
static int32 sShutdownHooksRunning = 0;
static int32 sShutdownHooksRan = 0;


status_t
register_kernel_shutdown_hook(kernel_shutdown_hook hook,
	kernel_shutdown_abort_hook abortHook, void* cookie)
{
	if (hook == NULL)
		return B_BAD_VALUE;

	InterruptsSpinLocker locker(sShutdownHooksLock);
	if (gKernelShutdown || atomic_get(&sShutdownHooksRunning) != 0
		|| atomic_get(&sShutdownHooksRan) != 0) {
		return B_BUSY;
	}
	for (int32 i = 0; i < sShutdownHookCount; i++) {
		if (sShutdownHooks[i].hook == hook
			&& sShutdownHooks[i].cookie == cookie) {
			sShutdownHooks[i].abort_hook = abortHook;
			return B_OK;
		}
	}
	if (sShutdownHookCount >= MAX_SHUTDOWN_HOOKS)
		return B_NO_MEMORY;

	sShutdownHooks[sShutdownHookCount].hook = hook;
	sShutdownHooks[sShutdownHookCount].abort_hook = abortHook;
	sShutdownHooks[sShutdownHookCount].cookie = cookie;
	sShutdownHookCount++;
	return B_OK;
}


/*!	Unregisters a previously registered shutdown hook and waits for any
	in-flight run_shutdown_hooks() or abort_shutdown_hooks() invocation to
	finish. Must not be called from within a shutdown hook or with interrupts
	disabled (uses snooze()).
*/
status_t
unregister_kernel_shutdown_hook(kernel_shutdown_hook hook, void* cookie)
{
	if (hook == NULL)
		return B_BAD_VALUE;

	status_t status = B_ENTRY_NOT_FOUND;
	{
		InterruptsSpinLocker locker(sShutdownHooksLock);
		for (int32 i = 0; i < sShutdownHookCount; i++) {
			if (sShutdownHooks[i].hook == hook
				&& sShutdownHooks[i].cookie == cookie) {
				for (int32 j = i + 1; j < sShutdownHookCount; j++)
					sShutdownHooks[j - 1] = sShutdownHooks[j];
				sShutdownHookCount--;
				status = B_OK;
				break;
			}
		}
	}

	// Ensure any in-flight shutdown or abort hook invocation finishes before
	// the caller unloads its driver image.
	while (atomic_get(&sShutdownHooksRunning) != 0)
		snooze(1000);

	return status;
}


static void
_execute_shutdown_hooks(bool reboot, bool abort)
{
	shutdown_hook_entry hooks[MAX_SHUTDOWN_HOOKS];
	int32 count = 0;

	{
		InterruptsSpinLocker locker(sShutdownHooksLock);
		atomic_set(&sShutdownHooksRunning, 1);
		count = sShutdownHookCount;
		for (int32 i = 0; i < count; i++)
			hooks[i] = sShutdownHooks[i];
	}

	if (!abort) {
		for (int32 i = count - 1; i >= 0; i--) {
			if (hooks[i].hook != NULL)
				hooks[i].hook(reboot, hooks[i].cookie);
		}
	} else {
		for (int32 i = 0; i < count; i++) {
			if (hooks[i].abort_hook != NULL)
				hooks[i].abort_hook(reboot, hooks[i].cookie);
		}
	}

	{
		InterruptsSpinLocker locker(sShutdownHooksLock);
		atomic_set(&sShutdownHooksRunning, 0);
		if (abort) {
			atomic_set(&sShutdownHooksRan, 0);
			gKernelShutdown = false;
			memory_write_barrier();
		}
	}
}


static void
run_shutdown_hooks(bool reboot)
{
	if (atomic_test_and_set(&sShutdownHooksRan, 1, 0) != 0)
		return;

	_execute_shutdown_hooks(reboot, false);
}


static void
abort_shutdown_hooks(bool reboot)
{
	if (atomic_get(&sShutdownHooksRan) == 0)
		return;

	_execute_shutdown_hooks(reboot, true);
}


status_t
system_shutdown(bool reboot)
{
	if (atomic_test_and_set(&sShutdownInProgress, 1, 0) != 0)
		return B_BUSY;

	int32 cookie = 0;
	team_info info;

	{
		InterruptsSpinLocker locker(sShutdownHooksLock);
		gKernelShutdown = true;
		memory_write_barrier();
	}

	// Now shutdown all system services!
	// TODO: Once we are sure we can shutdown the system on all hardware
	// checking reboot may not be necessary anymore.
	if (reboot) {
		while (get_next_team_info(&cookie, &info) == B_OK) {
			if (info.team == B_SYSTEM_TEAM)
				continue;
			kill_team(info.team);
		}
	}
	
	sync();

	// Give kernel drivers a chance to quiesce hardware DMA and device state
	// before ACPI/firmware reset or power-off.
	run_shutdown_hooks(reboot);

	status_t status = arch_cpu_shutdown(reboot);
	// If firmware shutdown returns (e.g. ACPI power-off unsupported), notify
	// hooks in reverse (FIFO) order to resume devices and re-arm the hook and
	// shutdown guards so registrar's fallback _kern_shutdown(true) succeeds.
	abort_shutdown_hooks(reboot);
	atomic_set(&sShutdownInProgress, 0);
	return status;
}


//	#pragma mark -


status_t
_user_shutdown(bool reboot)
{
	if (geteuid() != 0 || team_current_is_jailed())
		return B_NOT_ALLOWED;
	return system_shutdown(reboot);
}

