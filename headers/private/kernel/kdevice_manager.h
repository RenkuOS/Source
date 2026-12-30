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

#ifdef __cplusplus
}
#endif

#endif	/* _KERNEL_DEVICE_MANAGER_H */
