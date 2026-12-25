/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef TEGRA_DC_ACCELERANT_PROTOS_H
#define TEGRA_DC_ACCELERANT_PROTOS_H


#include <Accelerant.h>
#include <video_overlay.h>


#ifdef __cplusplus
extern "C" {
#endif

// general
status_t tegra_dc_init_accelerant(int fd);
ssize_t tegra_dc_accelerant_clone_info_size(void);
void tegra_dc_get_accelerant_clone_info(void* data);
status_t tegra_dc_clone_accelerant(void* data);
void tegra_dc_uninit_accelerant(void);
status_t tegra_dc_get_accelerant_device_info(accelerant_device_info* info);
sem_id tegra_dc_accelerant_retrace_semaphore(void);

// modes
uint32 tegra_dc_accelerant_mode_count(void);
status_t tegra_dc_get_mode_list(display_mode* modes);
status_t tegra_dc_propose_display_mode(display_mode* target,
	const display_mode* low, const display_mode* high);
status_t tegra_dc_set_display_mode(display_mode* mode);
status_t tegra_dc_get_display_mode(display_mode* currentMode);
status_t tegra_dc_get_preferred_display_mode(display_mode* preferredMode);
status_t tegra_dc_get_edid_info(void* info, size_t size, uint32* _version);
status_t tegra_dc_get_frame_buffer_config(frame_buffer_config* config);
status_t tegra_dc_get_pixel_clock_limits(display_mode* mode, uint32* _low,
	uint32* _high);

// cursor
status_t tegra_dc_set_cursor_bitmap(uint16 width, uint16 height, uint16 hotX,
	uint16 hotY, color_space colorSpace, uint16 bytesPerRow,
	const uint8* bitmapData);
void tegra_dc_move_cursor(uint16 x, uint16 y);
void tegra_dc_show_cursor(bool isVisible);

// brightness and display power
status_t tegra_dc_set_brightness(float brightness);
status_t tegra_dc_get_brightness(float* brightness);
uint32 tegra_dc_dpms_capabilities(void);
uint32 tegra_dc_dpms_mode(void);
status_t tegra_dc_set_dpms_mode(uint32 mode);

// overlay
uint32 tegra_dc_overlay_count(const display_mode* mode);
const uint32* tegra_dc_overlay_supported_spaces(const display_mode* mode);
uint32 tegra_dc_overlay_supported_features(uint32 colorSpace);
const overlay_buffer* tegra_dc_allocate_overlay_buffer(color_space space,
	uint16 width, uint16 height);
status_t tegra_dc_release_overlay_buffer(const overlay_buffer* buffer);
status_t tegra_dc_get_overlay_constraints(const display_mode* mode,
	const overlay_buffer* buffer, overlay_constraints* constraints);
overlay_token tegra_dc_allocate_overlay(void);
status_t tegra_dc_release_overlay(overlay_token overlayToken);
status_t tegra_dc_configure_overlay(overlay_token overlayToken,
	const overlay_buffer* buffer, const overlay_window* window,
	const overlay_view* view);

#ifdef __cplusplus
}
#endif


#endif	// TEGRA_DC_ACCELERANT_PROTOS_H
