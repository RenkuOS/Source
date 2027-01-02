/*
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Suspend to idle, the sleep of machines without a firmware sleep state
	(or whose firmware sleep is not supported yet). Nothing loses power, so
	nothing has to be saved: the machine sleeps because nothing runs.

	- All CPUs but the boot CPU are disabled; their threads and interrupts
	  move to the boot CPU, where the sleeping thread runs at real-time
	  priority and never lets go of it: user land and the kernel's threads
	  stand still.
	- The boot CPU waits for an interrupt (arch_cpu_wait_for_interrupt()),
	  and so do the disabled CPUs in their idle threads. No timer is armed
	  but the sleep's own: the end of a timeout, and the platform's next
	  look at its wake sources if it wants one.
	- Any interrupt wakes the boot CPU. The sleep ends only when a driver
	  reported a wake event meanwhile (device_manager_wakeup_event(): the
	  power button, the lid) or the timeout is over; otherwise it waits
	  again.

	Based on air/OS's arm64 suspend to idle (arch/arm64/arch_s2idle.cpp,
	commits e393191b57 and 98b54c2ec5), made architecture neutral.
*/


#include <s2idle.h>

#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arch/cpu.h>
#include <arch/real_time_clock.h>
#include <arch/system_suspend.h>
#include <arch/timer.h>
#include <cpu.h>
#include <debug.h>
#include <drivers/smbios.h>
#include <generic_syscall.h>
#include <kdevice_manager.h>
#include <kernel.h>
#include <kscheduler.h>
#include <smp.h>
#include <syscalls.h>
#include <system_suspend_defs.h>
#include <team.h>
#include <thread.h>
#include <timer.h>
#include <util/AutoLock.h>

#include <AutoDeleter.h>
#ifdef __x86_64__
#include "arch/x86/64/s3_context.h"
#endif


#define INFO(x...) do { dprintf("s2idle: " x); \
	device_manager_suspend_trace(x); } while (false)


// what the platform's sleep_prepare() or sleep_end() that hangs gets before
// the machine restarts
static const bigtime_t kResumeWatchdogTimeout = 90000000;

static mutex sLock = MUTEX_INITIALIZER("s2idle");
static const s2idle_platform_hooks* sPlatformHooks;
static int32 sWakeSources;

// the device interrupts in the sleep, by vector (the interrupt dispatcher
// reports them while sCountInterrupts is set)
struct interrupt_count {
	int32	vector;
	int32	count;
};
static const int32 kCountedVectors = 8;
static interrupt_count sInterruptCounts[kCountedVectors];
static int32 sOtherInterrupts;
static volatile bool sCountInterrupts;
static spinlock sCountLock = B_SPINLOCK_INITIALIZER;
static timer sResumeWatchdog;
static const char* sWatchdogPhase;


static int32
resume_watchdog(timer* /*timer*/)
{
	device_manager_suspend_trace("the %s did not finish in %" B_PRIdBIGTIME
		" s: restarting", sWatchdogPhase, kResumeWatchdogTimeout / 1000000);
	dprintf("s2idle: the %s did not finish in %" B_PRIdBIGTIME " s: "
		"restarting\n", sWatchdogPhase, kResumeWatchdogTimeout / 1000000);
	arch_cpu_shutdown(true);
	return B_HANDLED_INTERRUPT;
}


void
s2idle_note_interrupt(int32 vector)
{
	if (!sCountInterrupts)
		return;
	SpinLocker _(sCountLock);
	for (int32 i = 0; i < kCountedVectors; i++) {
		if (sInterruptCounts[i].vector == vector) {
			sInterruptCounts[i].count++;
			return;
		}
		if (sInterruptCounts[i].count == 0) {
			sInterruptCounts[i].vector = vector;
			sInterruptCounts[i].count = 1;
			return;
		}
	}
	sOtherInterrupts++;
}


void
s2idle_set_platform_hooks(const s2idle_platform_hooks* hooks)
{
	MutexLocker _(sLock);
	sPlatformHooks = hooks;
}


void
s2idle_add_wake_source(void)
{
	atomic_add(&sWakeSources, 1);
}


void
s2idle_remove_wake_source(void)
{
	atomic_add(&sWakeSources, -1);
}


static bool
can_wake()
{
	if (atomic_get(&sWakeSources) > 0)
		return true;
	const s2idle_platform_hooks* hooks = sPlatformHooks;
	return hooks != NULL && hooks->sleep_can_wake != NULL
		&& hooks->sleep_can_wake();
}


/*!	The source of the last wake event, from the suspend trace. */
static void
last_wake_source(char* buffer, size_t size)
{
	buffer[0] = '\0';
	const size_t traceSize = 16384;
	char* trace = (char*)malloc(traceSize);
	if (trace == NULL)
		return;
	MemoryDeleter traceDeleter(trace);
	device_manager_get_suspend_trace(trace, traceSize);

	static const char* const kPrefix = "wakeup event: ";
	const char* last = NULL;
	for (const char* found = strstr(trace, kPrefix); found != NULL;
			found = strstr(found + 1, kPrefix)) {
		last = found + strlen(kPrefix);
	}
	if (last == NULL)
		return;
	size_t length = strcspn(last, "\n");
	length = std::min(length, size - 1);
	memcpy(buffer, last, length);
	buffer[length] = '\0';
}


static void
restore_cpus_and_scheduler(Thread* thread, int32 oldMode, bool keepCPUs,
	int32 cpuCount, const bool* wasEnabled, const bool* apOnline)
{
	scheduler_set_operation_mode((scheduler_mode)oldMode);
	thread_unpin_from_current_cpu(thread);
	if (!keepCPUs) {
		for (int32 cpu = 1; cpu < cpuCount; cpu++) {
			if (wasEnabled[cpu] && (apOnline == NULL || apOnline[cpu]))
				cpu_set_enabled(cpu, true);
		}
	}
	if (!wasEnabled[0])
		cpu_set_enabled(0, false);
}


static const uint32 kValidS3Flags = SYSTEM_SUSPEND_S3_TEST_DEVICES
	| SYSTEM_SUSPEND_S3_TEST_PLATFORM | SYSTEM_SUSPEND_S3_FORCE;


#ifdef __x86_64__
static bool
is_apple_s3_quirked_hardware()
{
	static const char* const kQuirkedProducts[] = {
		"MacBookPro11,1",
		"MacBookPro11,2",
		"MacBookPro11,3",
		"MacBookPro11,4",
		"MacBookPro11,5",
	};
	smbios_module_info* smbios = NULL;
	status_t status = get_module(SMBIOS_MODULE_NAME, (module_info**)&smbios);
	if (status != B_OK) {
		dprintf("s2idle: SMBIOS unavailable for S3 quirk check: %s\n",
			strerror(status));
		return false;
	}
	bool matched = false;
	for (size_t i = 0; i < B_COUNT_OF(kQuirkedProducts); i++) {
		if (smbios->match_vendor_product("Apple Inc.", kQuirkedProducts[i])
			|| smbios->match_vendor_product("Apple Computer, Inc.",
				kQuirkedProducts[i])) {
			matched = true;
			break;
		}
	}
	put_module(SMBIOS_MODULE_NAME);
	return matched;
}
#endif


static status_t
enter_s3(system_suspend_s2idle_args* args)
{
	MutexLocker locker(sLock);

#ifdef __x86_64__
	uint32 timeoutSeconds = s3_timeout_ms_to_rtc_seconds(args->timeout_ms);
#else
	uint32 timeoutSeconds = args->timeout_ms == 0
		? 0 : (uint32)(((uint64)args->timeout_ms + 999ULL) / 1000ULL);
#endif
	if (timeoutSeconds >= 24 * 60 * 60)
		return B_BAD_VALUE;
	if (timeoutSeconds == 0 && !can_wake())
		return B_NOT_SUPPORTED;
#ifdef __x86_64__
	if ((args->flags & kValidS3Flags) == 0
		&& s3_should_block_quirked_hardware(is_apple_s3_quirked_hardware(),
			args->flags, kValidS3Flags)) {
		INFO("S3 blocked by Apple MacBookPro11 EFI S3 quirk\n");
		return B_NOT_SUPPORTED;
	}
#endif

	bigtime_t callStart = system_time();
	uint64 wallStart = arch_rtc_get_hw_time();

	device_manager_clear_suspend_trace();
	INFO("entering S3, timeout %" B_PRIu32 " s\n", timeoutSeconds);

	snooze(100000);
	_kern_sync();

	int32 cpuCount = smp_get_num_cpus();
	bool wasEnabled[SMP_MAX_CPUS] = {};
	bool apOnline[SMP_MAX_CPUS] = {};
	for (int32 cpu = 0; cpu < cpuCount; cpu++) {
		wasEnabled[cpu] = !gCPU[cpu].disabled;
		apOnline[cpu] = true;
	}
	if (!wasEnabled[0])
		cpu_set_enabled(0, true);
	for (int32 cpu = 1; cpu < cpuCount; cpu++) {
		if (wasEnabled[cpu])
			cpu_set_enabled(cpu, false);
	}
	while (smp_get_current_cpu() != 0)
		thread_yield();
	Thread* thread = thread_get_current_thread();
	thread_pin_to_current_cpu(thread);

	int32 oldMode = _user_get_scheduler_mode();
	scheduler_set_operation_mode(SCHEDULER_MODE_POWER_SAVING);

	sWatchdogPhase = "s3 suspend";
	add_timer(&sResumeWatchdog, &resume_watchdog, kResumeWatchdogTimeout,
		B_ONE_SHOT_RELATIVE_TIMER);
	status_t status = device_manager_suspend(3);
	cancel_timer(&sResumeWatchdog);
	if (status != B_OK) {
		INFO("S3 device_manager_suspend failed: %s\n", strerror(status));
		restore_cpus_and_scheduler(thread, oldMode, false, cpuCount,
			wasEnabled, apOnline);
		return status;
	}

	bigtime_t beforeSleep = system_time();
	bool rtcWoke = false;
	if ((args->flags & SYSTEM_SUSPEND_S3_TEST_DEVICES) != 0) {
		INFO("S3 test-devices: skipping ACPI S3 entry\n");
		snooze(1000000);
		status = B_OK;
		rtcWoke = true;
	} else {
		status = arch_system_suspend_s3(timeoutSeconds, args->flags, &rtcWoke,
			apOnline);
	}
	bigtime_t afterSleep = system_time();

	sWatchdogPhase = "s3 resume";
	add_timer(&sResumeWatchdog, &resume_watchdog, kResumeWatchdogTimeout,
		B_ONE_SHOT_RELATIVE_TIMER);
	device_manager_resume();
	cancel_timer(&sResumeWatchdog);

	restore_cpus_and_scheduler(thread, oldMode, false, cpuCount, wasEnabled,
		apOnline);
	if (status != B_OK) {
		INFO("S3 failed: %s\n", strerror(status));
		return status;
	}

	uint64 wallEnd = arch_rtc_get_hw_time();
	uint64 wallSlept = wallEnd >= wallStart ? wallEnd - wallStart : 0;
	bigtime_t entryUs = beforeSleep >= callStart ? beforeSleep - callStart : 0;
	bigtime_t now = system_time();
	bigtime_t exitUs = now >= afterSleep ? now - afterSleep : 0;
	args->wake_reason = rtcWoke
		? SYSTEM_S2IDLE_WAKE_TIMEOUT : SYSTEM_S2IDLE_WAKE_EVENT;
	args->idle_rounds = 1;
	args->wake_polls = 0;
	args->slept_us = wallSlept * 1000000ULL;
	args->entry_us = entryUs;
	args->exit_us = exitUs;
	strlcpy(args->wake_source, rtcWoke ? "rtc alarm" : "platform",
		sizeof(args->wake_source));
	INFO("woke from S3 (%s), wall %" B_PRIu64 " s\n",
		args->wake_source, wallSlept);
	return B_OK;
}


static status_t
enter_s2idle(system_suspend_s2idle_args* args)
{
	MutexLocker locker(sLock);

	const s2idle_platform_hooks* hooks = sPlatformHooks;
	uint32 flags = args->flags;
	if (args->timeout_ms == 0 && !can_wake()) {
		dprintf("s2idle: nothing could wake the machine: no sleep without a "
			"timeout\n");
		return B_NOT_SUPPORTED;
	}

	bigtime_t callStart = system_time();
	device_manager_clear_suspend_trace();
	INFO("entering s2idle, flags %#" B_PRIx32 ", timeout %" B_PRIu32 " ms, "
		"platform %s, %" B_PRId32 " wake sources\n", flags, args->timeout_ms,
		hooks != NULL && hooks->name != NULL ? hooks->name : "none",
		atomic_get(&sWakeSources));
	// a press of the button from here on wakes the machine at once
	int32 wakeupEvents = device_manager_wakeup_events();

	// (the syslog daemon gets to write that first: a sleep that never ends
	// leaves it behind)
	snooze(300000);
	_kern_sync();

	// Everything moves to the boot CPU: the others idle (their interrupts
	// go to the boot CPU), the boot CPU runs the loop below.
	int32 cpuCount = smp_get_num_cpus();
	bool wasEnabled[SMP_MAX_CPUS] = {};
	for (int32 cpu = 0; cpu < cpuCount; cpu++)
		wasEnabled[cpu] = !gCPU[cpu].disabled;
	bool keepCPUs = (flags & SYSTEM_SUSPEND_KEEP_CPUS) != 0;
	if (!wasEnabled[0])
		cpu_set_enabled(0, true);
	if (!keepCPUs) {
		for (int32 cpu = 1; cpu < cpuCount; cpu++) {
			if (wasEnabled[cpu])
				cpu_set_enabled(cpu, false);
		}
	}
	// (with the other CPUs kept, the sleep stays on the CPU it started on:
	// nothing would move it)
	while (!keepCPUs && smp_get_current_cpu() != 0)
		thread_yield();
	Thread* thread = thread_get_current_thread();
	thread_pin_to_current_cpu(thread);

	int32 oldMode = _user_get_scheduler_mode();
	scheduler_set_operation_mode(SCHEDULER_MODE_POWER_SAVING);

	sWatchdogPhase = "suspend";
	add_timer(&sResumeWatchdog, &resume_watchdog, kResumeWatchdogTimeout,
		B_ONE_SHOT_RELATIVE_TIMER);
	if (hooks != NULL && hooks->sleep_prepare != NULL)
		hooks->sleep_prepare();

	status_t platformStatus = B_NOT_SUPPORTED;
	if (hooks != NULL && hooks->sleep_begin != NULL)
		platformStatus = hooks->sleep_begin();
	device_manager_suspend_trace("platform's wake sources: %s",
		strerror(platformStatus));

	// Nothing else runs on the boot CPU while it sleeps.
	int32 oldPriority = thread->priority;
	set_thread_priority(thread->id, B_REAL_TIME_PRIORITY);
	cancel_timer(&sResumeWatchdog);

	bool poll = hooks != NULL && hooks->sleep_poll != NULL;
	bool pollByClock = poll && (flags & SYSTEM_SUSPEND_NO_POLL) == 0;

	bigtime_t start = system_time();
	bigtime_t entryTime = start - callStart;
	bigtime_t deadline = args->timeout_ms != 0
		? start + (bigtime_t)args->timeout_ms * 1000 : 0;
	bigtime_t nextPoll = 0;
	uint32 rounds = 0;
	uint32 polls = 0;
	uint32 pendingSkips = 0;
	uint32 wakeReason = 0;
	{
		InterruptsSpinLocker _(sCountLock);
		memset(sInterruptCounts, 0, sizeof(sInterruptCounts));
		sOtherInterrupts = 0;
		sCountInterrupts = true;
	}
	device_manager_suspend_trace("idling");

	bool lookNow = poll;
	while (true) {
		if (lookNow) {
			bigtime_t next = hooks->sleep_poll();
			polls++;
			nextPoll = pollByClock && next != B_INFINITE_TIMEOUT
				? system_time() + std::max(next, (bigtime_t)1000) : 0;
		}
		if (device_manager_wakeup_events() != wakeupEvents) {
			wakeReason = SYSTEM_S2IDLE_WAKE_EVENT;
			break;
		}
		if (deadline != 0 && system_time() >= deadline) {
			wakeReason = SYSTEM_S2IDLE_WAKE_TIMEOUT;
			break;
		}

		// the next wake-up by the clock: the timeout, or the platform's
		// next look
		bigtime_t wakeAt = deadline;
		if (nextPoll != 0 && (wakeAt == 0 || nextPoll < wakeAt))
			wakeAt = nextPoll;

		{
			InterruptsLocker _;
			if (hooks != NULL && hooks->sleep_pending != NULL
				&& hooks->sleep_pending()) {
				// something came in since the last look
				pendingSkips++;
				lookNow = poll;
				continue;
			}
			if (device_manager_wakeup_events() != wakeupEvents) {
				// reported by an interrupt handled since the last look
				lookNow = false;
				continue;
			}
			if (wakeAt != 0) {
				arch_timer_set_hardware_timer(
					std::max(wakeAt - system_time(), (bigtime_t)1));
			} else
				arch_timer_clear_hardware_timer();
			arch_cpu_wait_for_interrupt();
		}
		// (the interrupt that ended the wait was handled just now)
		rounds++;
		lookNow = poll;
	}
	bigtime_t loopEnd = system_time();
	bigtime_t slept = loopEnd - start;
	sCountInterrupts = false;

	{
		// the timers that came due get handled now
		InterruptsLocker _;
		arch_timer_set_hardware_timer(1000);
	}

	sWatchdogPhase = "resume";
	add_timer(&sResumeWatchdog, &resume_watchdog, kResumeWatchdogTimeout,
		B_ONE_SHOT_RELATIVE_TIMER);
	device_manager_suspend_trace("awake after %" B_PRIdBIGTIME " ms",
		slept / 1000);

	set_thread_priority(thread->id, oldPriority);
	if (hooks != NULL && hooks->sleep_end != NULL)
		hooks->sleep_end();
	cancel_timer(&sResumeWatchdog);

	scheduler_set_operation_mode((scheduler_mode)oldMode);
	thread_unpin_from_current_cpu(thread);
	if (!keepCPUs) {
		for (int32 cpu = 1; cpu < cpuCount; cpu++) {
			if (wasEnabled[cpu])
				cpu_set_enabled(cpu, true);
		}
	}
	if (!wasEnabled[0])
		cpu_set_enabled(0, false);

	args->wake_reason = wakeReason;
	args->idle_rounds = rounds;
	args->wake_polls = polls;
	args->slept_us = slept;
	args->entry_us = entryTime;
	args->exit_us = system_time() - loopEnd;
	last_wake_source(args->wake_source, sizeof(args->wake_source));

	INFO("woke up (%s%s) after %" B_PRIdBIGTIME " ms: %" B_PRIu32
		" wake-ups of the boot CPU, %" B_PRIu32 " looks at the wake sources"
		" (%" B_PRIu32 " before waiting); entry %" B_PRIdBIGTIME " ms, exit %"
		B_PRIu64 " ms\n",
		wakeReason == SYSTEM_S2IDLE_WAKE_EVENT ? "wake event: " : "timeout",
		wakeReason == SYSTEM_S2IDLE_WAKE_EVENT ? args->wake_source : "",
		slept / 1000, rounds, polls, pendingSkips, entryTime / 1000,
		args->exit_us / 1000);
	{
		char counts[160];
		size_t length = 0;
		counts[0] = '\0';
		for (int32 i = 0; i < kCountedVectors
				&& sInterruptCounts[i].count != 0; i++) {
			length += snprintf(counts + length, sizeof(counts) - length,
				" %" B_PRId32 ": %" B_PRId32, sInterruptCounts[i].vector,
				sInterruptCounts[i].count);
			if (length >= sizeof(counts))
				break;
		}
		INFO("device interrupts in the sleep (vector: count):%s, %" B_PRId32
			" others\n", counts[0] != '\0' ? counts : " none",
			sOtherInterrupts);
	}
	return B_OK;
}


static status_t
suspend_syscall(const char* subsystem, uint32 function, void* buffer,
	size_t bufferSize)
{
	if (geteuid() != 0 || team_current_is_jailed())
		return B_PERMISSION_DENIED;
	if (buffer == NULL || !IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;

	switch (function) {
		case SYSTEM_SUSPEND_ENTER_S2IDLE:
		{
			system_suspend_s2idle_args args = {};
			if (bufferSize != sizeof(args)
				|| user_memcpy(&args, buffer, sizeof(args)) != B_OK) {
				return B_BAD_VALUE;
			}
			static const uint32 kValidFlags = SYSTEM_SUSPEND_KEEP_CPUS
				| SYSTEM_SUSPEND_NO_POLL;
#ifdef __x86_64__
			if (!s3_validate_flags(args.flags, kValidFlags))
#else
			if ((args.flags & ~kValidFlags) != 0)
#endif
				return B_BAD_VALUE;
			status_t status = enter_s2idle(&args);
			if (status == B_OK
				&& user_memcpy(buffer, &args, sizeof(args)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			return status;
		}

		case SYSTEM_SUSPEND_ENTER_S3:
		{
			system_suspend_s2idle_args args = {};
			if (bufferSize != sizeof(args)
				|| user_memcpy(&args, buffer, sizeof(args)) != B_OK) {
				return B_BAD_VALUE;
			}
#ifdef __x86_64__
			if (!s3_validate_flags(args.flags, kValidS3Flags))
#else
			if ((args.flags & ~kValidS3Flags) != 0)
#endif
				return B_BAD_VALUE;
			status_t status = enter_s3(&args);
			if (status == B_OK
				&& user_memcpy(buffer, &args, sizeof(args)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			return status;
		}

		case SYSTEM_SUSPEND_GET_TRACE:
		{
			const size_t size = 16384;
			char* trace = (char*)malloc(size);
			if (trace == NULL)
				return B_NO_MEMORY;
			MemoryDeleter traceDeleter(trace);
			size_t length = device_manager_get_suspend_trace(trace, size);
			if (bufferSize < length + 1)
				return B_BUFFER_OVERFLOW;
			return user_memcpy(buffer, trace, length + 1);
		}

		case SYSTEM_SUSPEND_GET_INFO:
		{
			system_suspend_info info = {};
			const s2idle_platform_hooks* hooks = sPlatformHooks;
			info.can_sleep = can_wake() ? 1 : 0;
			if (hooks != NULL && hooks->name != NULL)
				strlcpy(info.platform, hooks->name, sizeof(info.platform));
			if (bufferSize != sizeof(info))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &info, sizeof(info));
		}
	}

	return B_BAD_VALUE;
}


void
s2idle_init(void)
{
	register_generic_syscall(SYSTEM_SUSPEND_SYSCALLS, &suspend_syscall,
		SYSTEM_SUSPEND_SYSCALLS_VERSION, 0);
}
