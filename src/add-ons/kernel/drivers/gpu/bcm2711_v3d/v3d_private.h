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
};

struct v3d_file {
	v3d_info*		device;
	team_id			team;
};


extern bcm2711_mailbox_module_info* gMailbox;


#endif	// V3D_PRIVATE_H
