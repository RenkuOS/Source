/*
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYSTEM_SYSTEM_SUSPEND_DEFS_H
#define _SYSTEM_SYSTEM_SUSPEND_DEFS_H


/*!	Suspend to idle: what user land (systemsleep, power_daemon) asks the
	kernel for, the same on every architecture. User land stands still, the
	CPUs idle until a wake event (a driver's device_manager_wakeup_event():
	the power button, the lid) or the timeout. Nothing loses power, so nothing has to be saved.

	Based on air/OS's arm64 interface (arch/arm64/arch_suspend.h), with the
	architecture taken out of the names.
*/


#include <SupportDefs.h>


#define SYSTEM_SUSPEND_SYSCALLS			"system_suspend"
#define SYSTEM_SUSPEND_SYSCALLS_VERSION	1

enum {
	SYSTEM_SUSPEND_ENTER_S2IDLE	= 1,
		// struct system_suspend_s2idle_args
	SYSTEM_SUSPEND_GET_TRACE	= 2,
		// char buffer: the trace of the last suspend and resume
	SYSTEM_SUSPEND_GET_INFO		= 3,
		// struct system_suspend_info
	SYSTEM_SUSPEND_ENTER_S3		= 4,
		// struct system_suspend_s2idle_args (timeout_ms -> RTC alarm)
};

struct system_suspend_s2idle_args {
	uint32	flags;
	uint32	timeout_ms;
		// 0: until a wake event (refused while nothing could wake the
		// machine)

	// returned
	uint32	wake_reason;
	uint32	idle_rounds;
		// how often the boot CPU woke up
	uint32	wake_polls;
		// how often the platform's wake sources were looked at
	uint64	slept_us;
	uint64	entry_us;
		// from the call to the idle loop
	uint64	exit_us;
		// from the end of the idle loop to the return
	char	wake_source[32];
		// what the last wake event named ("power button")
};

// flags
enum {
	SYSTEM_SUSPEND_KEEP_CPUS			= 0x01,
		// test: the other CPUs stay enabled
	SYSTEM_SUSPEND_NO_POLL				= 0x02,
		// test: the platform's wake sources are looked at only after an
		// interrupt, never by the clock
};

// wake_reason
enum {
	SYSTEM_S2IDLE_WAKE_EVENT	= 1,
	SYSTEM_S2IDLE_WAKE_TIMEOUT	= 2,
};

struct system_suspend_info {
	uint32	can_sleep;
		// something can wake the machine: a sleep without a timeout ends
	char	platform[32];
		// the platform's wake sources, if any
};


// power_daemon authenticated sleep orchestration port IPC
#define POWER_DAEMON_SIGNATURE				"application/x-vnd.Haiku-powermanagement"
#define POWER_DAEMON_SLEEP_PORT_NAME		"power_daemon_sleep"
#define POWER_DAEMON_MSG_SLEEP				'pSLP'
#define POWER_DAEMON_MSG_SLEEP_REPLY		'pSLR'
#define POWER_DAEMON_MAX_SLEEP_TIMEOUT_MS	(24U * 3600U * 1000U)

enum {
	POWER_SLEEP_MODE_AUTO	= 0,
	POWER_SLEEP_MODE_S3		= 1,
	POWER_SLEEP_MODE_S2IDLE	= 2
};

struct power_daemon_sleep_request {
	port_id	reply_port;
	uint32	mode;
	uint32	timeout_ms;
};

struct power_daemon_sleep_reply {
	status_t	status;
	uint32		effective_mode;
	uint8		used_s3;
	uint8		fallback_s2idle;
	uint8		progress_shown;
	uint8		reserved;
};


#endif	/* _SYSTEM_SYSTEM_SUSPEND_DEFS_H */
