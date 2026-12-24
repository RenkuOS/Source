/*
 * Copyright 2006, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 */
#ifndef DEVICE_H
#define DEVICE_H


#include <Drivers.h>


struct radeon_info;


/* The published PCI bus interface device hooks */
extern device_hooks gDeviceHooks;

status_t radeon_hd_acquire_device(radeon_info& info);
void radeon_hd_release_device(radeon_info& info);


#endif	/* DEVICE_H */
