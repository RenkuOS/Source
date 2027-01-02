/*
 * Copyright © 2020-2023 Intel Corporation
 * Copyright 2026, The RenkuOS authors.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Scaled modes for own mode: the panel keeps the firmware's timing, link
	and clocks (1920x1200 on the test machine); a smaller plane is fitted to
	it by pipe scaler 1, as Linux does for a panel fitter "fastset": pipe
	source size and scaler written together with the plane inside the vblank
	evasion window, so that they latch at the same vblank.

	Derived from Linux v7.4 (MIT): skl_scaler_calc_phase() and the register
	sequence of skl_pfit_enable() and skl_detach_scaler()
	(drivers/gpu/drm/i915/display/skl_scaler.c), intel_set_pipe_src_size()
	and intel_pipe_fastset() (intel_display.c), the vblank evasion of
	intel_vblank_evade() (intel_vblank.c) and the scaler limits of
	calculate_max_scale() and skl_scaler_max_src_size(). Only upscaling (and
	1:1 with borders) is offered, so CDCLK, watermarks and DBUF, which Linux
	recomputes only for downscaling, stay as the firmware set them.

	The combined mode (own mode, double-wide buffer, "hdmi" setting not off)
	is the panel's native mode with virtual_width twice h_display and
	B_SCROLL, as intel_extreme and the Screen preferences encode "combine
	horizontally": the panel shows the left half (pipe A's plane gets the
	double stride, nothing else of pipe A changes), the HDMI monitor the
	right half (clone.cpp: plane 1B one panel width further on, scaled like
	the clone).
*/


#include "driver.h"

#include <string.h>

#include <frame_buffer_console.h>

#include "intel_xe_regs.h"


#define EVASION_TIME		250		// us before vblank start (intel_crtc.h)
#define EVADE_TIMEOUT		100000	// us
#define UNDERRUN_WATCH		50000	// us, three frames at 60 Hz
#define SCALER_MAX_SRC_W	4096	// display >= 14, skl_scaler_max_src_size()
#define SCALER_MIN_SIZE		8


struct scaled_size {
	uint16	width;
	uint16	height;
};

//!	Offered besides the native mode, if they fit: same aspect as a 16:10
//!	panel first, then 4:3 and 5:4 shown with borders.
static const scaled_size kScaledSizes[] = {
	{ 1680, 1050 }, { 1440, 900 }, { 1280, 800 }, { 1024, 640 },
	{ 1600, 1200 }, { 1280, 1024 },
};


struct pipe_config {
	uint32	width;
	uint32	height;
	uint32	stride;
	bool	scale;
	uint32	windowX;
	uint32	windowY;
	uint32	windowWidth;
	uint32	windowHeight;
	uint32	hphase;
	uint32	vphase;
};


//!	skl_scaler.c skl_scaler_calc_phase() for RGB (sub = 1, not co-sited).
static uint32
scaler_phase(uint32 scale)
{
	int32 phase = -0x8000 + (int32)(scale / 2);
	uint32 trip = 0;
	if (phase < 0)
		phase += 0x10000;
	else
		trip = XE_PS_PHASE_TRIP;
	return (((uint32)phase >> 2) & XE_PS_PHASE_MASK) | trip;
}


//!	Plane, pipe source and scaler window for a mode on the native panel.
static bool
compute_config(const display_mode& native, uint32 width, uint32 height,
	pipe_config& config)
{
	uint32 nativeWidth = native.timing.h_display;
	uint32 nativeHeight = native.timing.v_display;

	memset(&config, 0, sizeof(config));
	config.width = width;
	config.height = height;
	config.stride = (width * 4 + 63) & ~63u;
	if (width == nativeWidth && height == nativeHeight)
		return true;

	if (width < SCALER_MIN_SIZE || height < SCALER_MIN_SIZE
		|| width > SCALER_MAX_SRC_W || width > nativeWidth
		|| height > nativeHeight)
		return false;

	// Fit, keeping the aspect ratio; the rest shows the pipe's background.
	uint64 wide = (uint64)width * nativeHeight;
	uint64 tall = (uint64)height * nativeWidth;
	config.windowWidth = nativeWidth;
	config.windowHeight = nativeHeight;
	if (wide > tall)
		config.windowHeight = (uint32)(tall / width);
	else if (wide < tall)
		config.windowWidth = (uint32)(wide / height);
	config.windowWidth &= ~1u;
	config.windowHeight &= ~1u;
	config.windowX = (nativeWidth - config.windowWidth) / 2;
	config.windowY = (nativeHeight - config.windowHeight) / 2;

	// drm_rect_calc_hscale(): source / destination in 16.16; upscaling or
	// 1:1 only (scaler 1 allows up to 3.0 downscaling on display >= 14,
	// which we do not use).
	uint32 hscale = (uint32)(((uint64)width << 16) / config.windowWidth);
	uint32 vscale = (uint32)(((uint64)height << 16) / config.windowHeight);
	if (hscale > 0x10000 || vscale > 0x10000)
		return false;

	config.scale = true;
	config.hphase = scaler_phase(hscale);
	config.vphase = scaler_phase(vscale);
	return true;
}


static uint32
scanline(const intel_xe_info& info, uint32 vtotal)
{
	// intel_vblank.c __intel_get_crtc_scanline(): offset 1 on display >= 20
	uint32 position = read32(info, XE_PIPEDSL) & XE_PIPEDSL_LINE_MASK;
	return (position + vtotal + 1) % vtotal;
}


//!	The writes of one mode, in the order of intel_pipe_fastset() followed by
//!	the plane update; the PLANE_SURF write arms the plane.
static void
write_config(intel_xe_info& info, const pipe_config& config)
{
	write_register(info, XE_PIPE_SRC,
		((config.width - 1) << 16) | (config.height - 1));
	if (config.scale) {
		// skl_pfit_enable(): enabled, bound to the pipe, normal mode,
		// medium (default) filter; PS_WIN_SZ last
		write_register(info, XE_PS_1A_CTRL, XE_PS_SCALER_EN);
		write_register(info, XE_PS_1A_VPHASE, config.vphase);
		write_register(info, XE_PS_1A_HPHASE, config.hphase);
		write_register(info, XE_PS_WIN_POS(XE_PS_1A_CTRL),
			(config.windowX << 16) | config.windowY);
		write_register(info, XE_PS_WIN_SZ(XE_PS_1A_CTRL),
			(config.windowWidth << 16) | config.windowHeight);
	} else {
		// skl_detach_scaler()
		write_register(info, XE_PS_1A_CTRL, 0);
		write_register(info, XE_PS_WIN_POS(XE_PS_1A_CTRL), 0);
		write_register(info, XE_PS_WIN_SZ(XE_PS_1A_CTRL), 0);
	}
	write_register(info, XE_PLANE_STRIDE_1, config.stride / 64);
	write_register(info, XE_PLANE_SIZE_1,
		((config.height - 1) << 16) | (config.width - 1));
	write_register(info, XE_PLANE_SURF_1, read32(info, XE_PLANE_SURF_1));
}


/*!	intel_vblank_evade(): waits until the scanline is outside the last
	EVASION_TIME before vblank start, then writes the whole configuration
	with interrupts off, so that everything latches at the same vblank.
*/
static status_t
apply_config(intel_xe_info& info, const pipe_config& config)
{
	const display_timing& timing = info.modes[0].timing;
	uint32 vtotal = timing.v_total;
	uint32 vblankStart = (read32(info, XE_TRANS_VBLANK) & 0xffff) + 1;
	// intel_usecs_to_scanlines()
	uint32 evadeLines = (uint32)(((uint64)EVASION_TIME * timing.pixel_clock
		+ 1000 * timing.h_total - 1) / (1000 * timing.h_total));
	uint32 evadeMin = vblankStart > evadeLines ? vblankStart - evadeLines : 0;
	uint32 evadeMax = vblankStart - 1;

	bigtime_t timeout = system_time() + EVADE_TIMEOUT;
	while (system_time() < timeout) {
		uint32 line = scanline(info, vtotal);
		if (line >= evadeMin && line <= evadeMax) {
			spin(20);
			continue;
		}

		cpu_status state = disable_interrupts();
		line = scanline(info, vtotal);
		if (line >= evadeMin && line <= evadeMax) {
			restore_interrupts(state);
			continue;
		}
		write_config(info, config);
		uint32 after = scanline(info, vtotal);
		restore_interrupts(state);

		if (line < vblankStart && after >= vblankStart)
			TRACE("mode: update crossed vblank (lines %" B_PRIu32 "-%" B_PRIu32
				"), one frame may have been mixed\n", line, after);
		return B_OK;
	}
	TRACE("mode: could not evade vblank\n");
	return B_TIMED_OUT;
}


/*!	Watches for FIFO underruns for about three frames: the live status
	(GEN8_DE_PIPE_ISR) is sampled, and the latched one (IIR) compared with
	its value before; neither is cleared or unmasked (no writes).
*/
static bool
underrun_seen(const intel_xe_info& info, uint32 iirBefore)
{
	bigtime_t end = system_time() + UNDERRUN_WATCH;
	while (system_time() < end) {
		if ((read32(info, XE_DE_PIPE_ISR_A) & XE_DE_PIPE_FIFO_UNDERRUN) != 0)
			return true;
		spin(5);
	}
	uint32 iir = read32(info, XE_DE_PIPE_IIR_A);
	return (iir & XE_DE_PIPE_FIFO_UNDERRUN) != 0
		&& (iirBefore & XE_DE_PIPE_FIFO_UNDERRUN) == 0;
}


//!	Applies a configuration and checks that it latched without underruns.
static status_t
switch_config(intel_xe_info& info, const pipe_config& config)
{
	uint32 iirBefore = read32(info, XE_DE_PIPE_IIR_A);
	status_t status = apply_config(info, config);
	if (status != B_OK)
		return status;

	wait_for_vblank(info);
	wait_for_vblank(info);

	uint32 source = read32(info, XE_PIPE_SRC);
	uint32 size = read32(info, XE_PLANE_SIZE_1);
	uint32 stride = (read32(info, XE_PLANE_STRIDE_1) & 0xfff) * 64;
	bool scaling = (read32(info, XE_PS_1A_CTRL) & XE_PS_SCALER_EN) != 0;
	if (source != (((config.width - 1) << 16) | (config.height - 1))
		|| size != (((config.height - 1) << 16) | (config.width - 1))
		|| stride != config.stride || scaling != config.scale) {
		TRACE("mode: read back PIPESRC 0x%08" B_PRIx32 " PLANE_SIZE 0x%08"
			B_PRIx32 " stride %" B_PRIu32 " scaler %d, not what was written\n",
			source, size, stride, scaling);
		return B_IO_ERROR;
	}
	if (underrun_seen(info, iirBefore)) {
		TRACE("mode: FIFO underrun on pipe A\n");
		return B_IO_ERROR;
	}
	return B_OK;
}


static void
publish_mode(intel_xe_info& info, uint32 index, const pipe_config& config)
{
	info.mode_index = index;
	info.shared->mode_index = index;
	info.shared->current_mode = info.modes[index];
	info.shared->bytes_per_row = config.stride;
	if (info.taken_over) {
		frame_buffer_update((addr_t)info.fb, config.width, config.height, 32,
			config.stride);
	}
}


/*!	The panel's plane with the native size: the combined desktop's double
	stride, or the single one.
*/
static pipe_config
native_config(const intel_xe_info& info, bool combined)
{
	const display_mode& native = info.modes[0];
	pipe_config config;
	compute_config(native, native.virtual_width, native.virtual_height,
		config);
	if (combined)
		config.stride = 2 * config.stride;
	return config;
}


/*!	Into or out of the combined desktop. Into it: the HDMI monitor must be
	connected (with an EDID) and the panel in its native mode; the clone
	goes off, the buffer is cleared, pipe A's plane gets the double stride
	in one vblank-evaded burst (nothing else of pipe A is written), and
	plane 1B is lit on the right half. If that fails, the panel goes back
	to the single layout and nothing changed for app_server. Out of it:
	plane 1B off, the single stride back; the clone returns by itself
	(hotplug.cpp). The layout of pipe A changes only here, at app_server's
	request, so the stride app_server draws with always matches.
*/
static status_t
set_combined(intel_xe_info& info, uint32 index)
{
	bool combine = index == info.combined_index;
	if (combine && (info.shared->external_hpd != INTEL_XE_HPD_CONNECTED
			|| info.shared->external_edid_blocks == 0)) {
		TRACE("combined: refused, no HDMI monitor\n");
		return B_NOT_ALLOWED;
	}
	if (combine && info.mode_index != 0) {
		// through the native mode, as a scaled one uses the scaler
		status_t status = intel_xe_set_mode(info, 0);
		if (status != B_OK)
			return status;
	}

	mutex_lock(&info.clone_lock);
	xe_clone_disable(info);
	info.clone_extend = false;

	pipe_config next = native_config(info, combine);
	pipe_config previous = native_config(info, !combine);
	memset(info.fb, 0, (size_t)info.fb_pages * B_PAGE_SIZE);
	memory_write_barrier();
	status_t status = switch_config(info, next);
	if (status != B_OK) {
		TRACE("combined: pipe A layout failed (%s), restoring\n",
			strerror(status));
		if (switch_config(info, previous) == B_OK) {
			info.clone_extend = !combine;
				// the hotplug thread lights the monitor again
		} else
			TRACE("combined: restoring the previous layout failed as well\n");
		mutex_unlock(&info.clone_lock);
		return status;
	}
	publish_mode(info, combine ? index : 0, next);

	if (combine) {
		info.clone_extend = true;
		info.clone_blocked = false;
		status = xe_clone_start(info);
		if (status != B_OK) {
			TRACE("combined: the monitor could not be lit (%s), back to the "
				"panel alone\n", strerror(status));
			info.clone_extend = false;
			info.clone_blocked = true;
			pipe_config single = native_config(info, false);
			if (switch_config(info, single) == B_OK)
				publish_mode(info, 0, single);
			else
				TRACE("combined: restoring the single layout failed\n");
			mutex_unlock(&info.clone_lock);
			return status;
		}
	}
	mutex_unlock(&info.clone_lock);
	TRACE("combined: %s\n", combine ? "on (panel left, HDMI right)" : "off");
	return B_OK;
}


//	#pragma mark - public


/*!	Fills the mode list: the native mode, and in own mode, if pipe scaler 1
	is free, the scaled sizes that fit the panel and our buffer.
*/
void
intel_xe_build_modes(intel_xe_info& info)
{
	const display_mode& native = info.shared->current_mode;
	info.modes[0] = native;
	info.mode_count = 1;
	info.mode_index = 0;

	bool own = info.scanout_mode == INTEL_XE_SCANOUT_TAKEOVER
		&& info.policy_range;
	bool scaler = own
		&& (read32(info, XE_PS_1A_CTRL) & XE_PS_SCALER_EN) == 0;
	if (scaler) {
		uint64 buffer = (uint64)info.fb_pages * B_PAGE_SIZE;
		for (size_t i = 0; i < B_COUNT_OF(kScaledSizes)
				&& info.mode_count < INTEL_XE_MAX_MODES; i++) {
			pipe_config config;
			if (!compute_config(native, kScaledSizes[i].width,
					kScaledSizes[i].height, config)
				|| !config.scale
				|| (uint64)config.stride * config.height > buffer)
				continue;

			// The panel timing stays; only the visible size changes.
			display_mode& mode = info.modes[info.mode_count++];
			mode = native;
			mode.virtual_width = config.width;
			mode.virtual_height = config.height;
			mode.timing.h_display = config.width;
			mode.timing.v_display = config.height;
		}
	}

	// the combined desktop: native timing, twice as wide
	info.combined_index = 0;
	if (own && info.fb_wide && info.mode_count < INTEL_XE_MAX_MODES
		&& (uint64)native_config(info, true).stride * native.virtual_height
			<= (uint64)info.fb_pages * B_PAGE_SIZE) {
		info.combined_index = info.mode_count;
		display_mode& mode = info.modes[info.mode_count++];
		mode = native;
		mode.virtual_width = 2 * native.virtual_width;
		mode.flags |= B_SCROLL;
	}

	info.shared->hw_mode_count = info.mode_count;
	info.shared->mode_index = 0;
	memcpy(info.shared->modes, info.modes, sizeof(info.modes));
	TRACE("modes: %" B_PRIu32 " (%s%s, bottom colour 0x%08" B_PRIx32 ")\n",
		info.mode_count, scaler ? "pipe scaler 1 free" : "native only",
		info.combined_index != 0 ? ", combined with HDMI" : "",
		read32(info, XE_BOTTOM_COLOR_A));
}


/*!	Switches to a mode of the list. The new configuration is written in one
	vblank-evaded burst; if it does not read back or causes an underrun, the
	previous one is restored the same way.
*/
status_t
intel_xe_set_mode(intel_xe_info& info, uint32 index)
{
	TRACE("mode: %" B_PRId64 " ms: mode %" B_PRIu32 " asked for, mode %"
		B_PRIu32 " set\n", system_time() / 1000, index, info.mode_index);
	if (index >= info.mode_count)
		return B_BAD_VALUE;
	if (index == info.mode_index)
		return B_OK;
	if (!info.taken_over || !info.policy_range) {
		TRACE("mode: not ours to set (adopt mode)\n");
		return B_NOT_ALLOWED;
	}

	if (info.combined_index != 0) {
		if (index == info.combined_index)
			return set_combined(info, index);
		if (info.mode_index == info.combined_index) {
			// out of the combined desktop first, through the native mode
			status_t status = set_combined(info, 0);
			if (status != B_OK || index == 0)
				return status;
		}
	}

	const display_mode& native = info.modes[0];
	const display_mode& current = info.modes[info.mode_index];
	const display_mode& wanted = info.modes[index];
	pipe_config previous;
	pipe_config next;
	if (!compute_config(native, current.virtual_width, current.virtual_height,
			previous)
		|| !compute_config(native, wanted.virtual_width,
			wanted.virtual_height, next))
		return B_BAD_VALUE;

	// The clone shows the native mode only; it comes back with it. The lock
	// is held until the new mode is published, so that the hotplug thread
	// does not light the clone again in between.
	mutex_lock(&info.clone_lock);
	xe_clone_disable(info);

	// Black first, so the new stride never shows the old picture.
	memset(info.fb, 0, (size_t)info.fb_pages * B_PAGE_SIZE);
	memory_write_barrier();

	status_t status = switch_config(info, next);
	if (status != B_OK) {
		TRACE("mode: %dx%d failed, back to %dx%d\n", wanted.virtual_width,
			wanted.virtual_height, current.virtual_width,
			current.virtual_height);
		if (switch_config(info, previous) != B_OK)
			TRACE("mode: restoring the previous mode failed as well\n");
		mutex_unlock(&info.clone_lock);
		return status;
	}

	publish_mode(info, index, next);
	mutex_unlock(&info.clone_lock);
	TRACE("mode: %dx%d (%s)\n", wanted.virtual_width, wanted.virtual_height,
		next.scale ? "scaled" : "native");
	return B_OK;
}


//!	Native mode again, scaler detached (used before giving the plane back).
status_t
intel_xe_restore_native_mode(intel_xe_info& info)
{
	if (info.mode_index == 0)
		return B_OK;

	const display_mode& native = info.modes[0];
	pipe_config config;
	compute_config(native, native.virtual_width, native.virtual_height,
		config);
	status_t status = apply_config(info, config);
	if (status == B_OK) {
		wait_for_vblank(info);
		wait_for_vblank(info);
		publish_mode(info, 0, config);
	}
	return status;
}
