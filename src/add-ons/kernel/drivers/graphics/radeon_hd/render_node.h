/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef RENDER_NODE_H
#define RENDER_NODE_H


#include <Drivers.h>


struct radeon_info;


// The render node, /dev/gpu/radeon_hd/<n> (see radeon_gpu.h).
extern device_hooks gRenderNodeHooks;

bool radeon_gpu_has_render_node(const radeon_info& info);

// Shuts the gfx engine down (if it was started) when the driver is
// unloaded; called before gLock goes.
void radeon_gpu_uninit_engine(radeon_info& info);


#endif	// RENDER_NODE_H
