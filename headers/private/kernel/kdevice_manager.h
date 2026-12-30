/*
 * Copyright 2004-2008, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _KERNEL_DEVICE_MANAGER_H
#define _KERNEL_DEVICE_MANAGER_H


#include <device_manager.h>
#include <lock.h>

struct kernel_args;


#ifdef __cplusplus
extern "C" {
#endif

void legacy_driver_add_preloaded(struct kernel_args *args);

status_t device_manager_probe(const char *path, uint32 updateCycle);
status_t device_manager_init(struct kernel_args *args);
status_t device_manager_init_post_modules(struct kernel_args *args);

recursive_lock* device_manager_get_lock();

// The trace of the last sleep and resume, kept in memory.
void device_manager_suspend_trace(const char* format, ...)
	__attribute__((format(__printf__, 1, 2)));
void device_manager_clear_suspend_trace(void);
size_t device_manager_get_suspend_trace(char* buffer, size_t size);

// What wakes the system from a sleep (see s2idle.cpp): drivers report it.
void device_manager_wakeup_event(const char* source);
int32 device_manager_wakeup_events(void);

/*!	Suspend to RAM cuts the power of every device; it comes back in its
	power-on state, and its driver must set it up again.

	A driver in the node tree does that in the suspend() and resume() hooks
	of its driver_module_info (<device_manager.h>):
	- suspend(driverCookie, state) is called before the sleep, after the
	  drivers of the node's children; state is the ACPI sleep state (3 for
	  suspend to RAM). It stops the device: requests in flight complete or
	  wait, new ones wait until resume(). An error aborts the sleep, and
	  whatever was suspended is resumed again.
	- resume(driverCookie) is called after the wake (or after an aborted
	  sleep, when the device may still be set up), before the drivers of
	  the node's children. Bus managers restore their bus first: the PCI
	  config space of every function is back by then.
	Either hook may be NULL. Interrupts are enabled during both, and other
	threads, userland included, may still run and must wait for the device.

	device_manager_suspend() calls the hooks and, on success, keeps the
	device manager locked until device_manager_resume().

	A device that isn't a node with a driver (a legacy driver, the PS/2
	controller) registers the same two hooks with
	device_manager_register_sleep_device() instead, with a unique cookie
	that identifies it. These devices are suspended before the node tree,
	the last one registered first, and resumed after it.  name must stay
	valid until device_manager_unregister_sleep_device().

	Platform state that every driver relies on, such as the routing of PCI
	interrupts, registers a resume hook with
	device_manager_register_sleep_platform(). It runs before any driver
	resumes, also after an aborted sleep, when nothing may have been lost;
	it must be harmless then. As the disks aren't back yet, it must not wait
	for anything that disk I/O can hold, such as the module lock that
	get_module() takes. */
status_t device_manager_suspend(int32 state);
void device_manager_resume(void);

status_t device_manager_register_sleep_device(const char* name,
	status_t (*suspend)(void* cookie, int32 state),
	status_t (*resume)(void* cookie), void* cookie);
status_t device_manager_register_sleep_platform(const char* name,
	status_t (*resume)(void* cookie), void* cookie);
void device_manager_unregister_sleep_device(void* cookie);

#ifdef __cplusplus
}
#endif

#endif	/* _KERNEL_DEVICE_MANAGER_H */
