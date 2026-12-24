/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef TEGRA_DC_ACCELERANT_H
#define TEGRA_DC_ACCELERANT_H


#include "tegra_dc_info.h"


struct accelerant_info {
	int					device;
	bool				is_clone;

	area_id				shared_info_area;
	tegra_dc_shared_info* shared_info;

	area_id				mode_list_area;
	display_mode*		mode_list;

	area_id				frame_buffer_area;
		// clone of the scanout memory
	void*				frame_buffer;
};

extern accelerant_info* gInfo;

status_t create_mode_list();


#endif	// TEGRA_DC_ACCELERANT_H
