/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INTEL_XE_ACCELERANT_H
#define INTEL_XE_ACCELERANT_H


#include <Accelerant.h>

#include "intel_xe.h"


typedef struct accelerant_info {
	int						device;
	bool					is_clone;

	area_id					shared_info_area;
	intel_xe_shared_info*	shared_info;

	area_id					mode_list_area;
	display_mode*			mode_list;

	area_id					frame_buffer_area;
	void*					frame_buffer;
} accelerant_info;

extern accelerant_info* gInfo;


// accelerant.cpp
status_t	intel_xe_init_accelerant(int device);
ssize_t		intel_xe_accelerant_clone_info_size(void);
void		intel_xe_get_accelerant_clone_info(void* data);
status_t	intel_xe_clone_accelerant(void* data);
void		intel_xe_uninit_accelerant(void);
status_t	intel_xe_get_accelerant_device_info(accelerant_device_info* info);
sem_id		intel_xe_accelerant_retrace_semaphore(void);

// mode.cpp
status_t	intel_xe_create_mode_list(void);
uint32		intel_xe_accelerant_mode_count(void);
status_t	intel_xe_get_mode_list(display_mode* modeList);
status_t	intel_xe_propose_display_mode(display_mode* target,
				const display_mode* low, const display_mode* high);
status_t	intel_xe_set_display_mode(display_mode* mode);
status_t	intel_xe_get_display_mode(display_mode* currentMode);
status_t	intel_xe_get_preferred_display_mode(display_mode* preferredMode);
status_t	intel_xe_get_frame_buffer_config(frame_buffer_config* config);
status_t	intel_xe_get_pixel_clock_limits(display_mode* mode, uint32* low,
				uint32* high);
uint32		intel_xe_dpms_capabilities(void);
uint32		intel_xe_dpms_mode(void);
status_t	intel_xe_set_dpms_mode(uint32 dpmsFlags);
status_t	intel_xe_set_brightness(float brightness);
status_t	intel_xe_get_brightness(float* brightness);
bool		intel_xe_update_connected_displays(bool* internalPanelOn);


#endif	/* INTEL_XE_ACCELERANT_H */
