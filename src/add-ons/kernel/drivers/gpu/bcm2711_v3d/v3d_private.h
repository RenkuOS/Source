/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef V3D_PRIVATE_H
#define V3D_PRIVATE_H


#include <KernelExport.h>
#include <device_manager.h>
#include <lock.h>

#include <bcm2711_mailbox.h>
#include <graphics/v3d/v3d_drm.h>

#include "v3d_registers.h"


#define V3D_TRACE(x...)	dprintf("bcm2711_v3d: " x)


struct v3d_info {
	device_node*	node;

	area_id			hubArea;
	area_id			pmArea;
	area_id			bridgeArea;
	volatile uint8*	hub;
	volatile uint8*	core;
	volatile uint8*	pm;
	volatile uint8*	bridge;
	bool			powered;
		// may the registers be accessed
	bool			wedged;
		// a bridge did not stop (spec 2.3): V3D may still be on the bus, so
		// nothing of it is touched, and nothing it can reach is freed

	uint32			version;	// 42 for V3D 4.2
	uint32			virtualWidth;
	uint32			physicalWidth;
	uint32			clockRate;

	mutex			lock;
};

struct v3d_file {
	v3d_info*		device;
	team_id			team;
};


extern bcm2711_mailbox_module_info* gMailbox;


static inline uint32
v3d_read(volatile uint8* base, uint32 offset)
{
	return *(volatile uint32*)(base + offset);
}


static inline void
v3d_write(volatile uint8* base, uint32 offset, uint32 value)
{
	*(volatile uint32*)(base + offset) = value;
}


// hardware.cpp
status_t	v3d_power_up(v3d_info* info);
status_t	v3d_power_down(v3d_info* info);
status_t	v3d_identify(v3d_info* info);


#endif	// V3D_PRIVATE_H
