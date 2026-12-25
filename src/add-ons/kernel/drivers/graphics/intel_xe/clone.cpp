/*
 * Copyright © 2006-2025 Intel Corporation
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


/*!	The HDMI monitor on DDI B as a clone of the panel: plane 1 of pipe B
	scans the very buffer plane 1 of pipe A scans, and pipe B's scaler fits
	it to the monitor's preferred mode, aspect kept (1920x1200 shown as
	1728x1080 with black columns on a 1920x1080 monitor).

	Every value written comes from the plans the rehearsal compares with
	Linux (xe_bringup_compute_hdmi(), xe_bringup_compute_watermarks()). Before
	the first write xe_clone_enable() checks that nothing shared has to
	change: CDCLK, PMDEMAND, power wells, display buffer slices and MBUS
	must already suit two pipes, and pipe B, transcoder B, DDI B and PLL B
	must be off. Pipe A, PHY A and the shared blocks are never written:
	write_register() admits only pipe B / transcoder B / DDI B / PHY B
	registers (xe_clone_register(), xe_phy_b_register()) and only while a
	clone operation runs. A failed step undoes the steps done before it, in
	reverse.

	The order of writes follows Linux v7.4 (MIT) hsw_crtc_enable() with
	intel_ddi_pre_enable_hdmi(), intel_ddi_enable_transcoder_clock(),
	hsw_write_infoframe(), intel_set_pipe_src_size(), bdw_set_pipe_misc(),
	hsw_configure_cpu_transcoder(), skl_pfit_enable(), the colour, linetime,
	pipe chicken and watermark updates, intel_ddi_enable() with
	intel_ddi_enable_transcoder_func(), intel_vrr_transcoder_enable() and
	intel_enable_transcoder(), intel_ddi_enable_hdmi() with
	mtl_ddi_enable_d2d() and intel_ddi_buf_enable(), and the plane update
	of skl_universal_plane.c; the disable follows hsw_crtc_disable() with
	intel_ddi_post_disable_hdmi_or_sst(), intel_disable_transcoder(),
	intel_vrr_transcoder_disable(), intel_ddi_buf_disable() and
	intel_cx0pll_disable() (drivers/gpu/drm/i915/display/).
*/


#include "driver.h"

#include <stdlib.h>
#include <string.h>

#include "intel_xe_bringup.h"
#include "intel_xe_regs.h"


#define TRANSCODER_TIMEOUT		100000	// us, intel_wait_for_pipe_off()
#define VRR_OFF_TIMEOUT			1000000	// us, intel_vrr_tg_disable()
#define D2D_TIMEOUT				100		// us, mtl_ddi_enable_d2d()
#define BUF_TIMEOUT				10000	// us, intel_wait_ddi_buf_active()
#define SURFACE_TIMEOUT			100000	// us, six frames
#define UNDERRUN_WATCH			50000	// us, three frames
#define TRANS_B					XE_TRANS_STRIDE
#define PIPE_B					XE_PIPE_STRIDE
#define DE_PIPE_STRIDE			0x10

//! How far an enable got; the disable undoes these in reverse.
enum {
	STAGE_NONE = 0,
	STAGE_PLL,
	STAGE_PORT_CLOCK,
	STAGE_TRANSCODER,
	STAGE_PIPE,
	STAGE_ENABLED,
	STAGE_DDI,
	STAGE_PLANE,
};


//! Pipe B, transcoder B and DDI B registers; nothing of pipe A or shared.
bool
xe_clone_register(uint32 offset)
{
	if (offset >= 0x61000 && offset < 0x62000)		// transcoder B
		return true;
	if (offset >= 0x71000 && offset < 0x72000)		// pipe B, its planes
		return true;
	if (offset >= XE_PS_WIN_POS(XE_PS_1B_CTRL)
		&& offset <= XE_PS_HPHASE(XE_PS_1B_CTRL))	// pipe B scaler 1
		return true;
	switch (offset) {
		case XE_DDI_BUF_CTL_B:
		case XE_TRANS_CLK_SEL_A + 4:
		case XE_CHICKEN_TRANS_A + 4:
		case XE_WM_LINETIME_A + 4:
		case XE_GAMMA_MODE_A + XE_GAMMA_MODE_STRIDE:
		case XE_PIPE_CSC_MODE_A + XE_PIPE_CSC_STRIDE:
			return true;
	}
	return false;
}


static void
rmw(intel_xe_info& info, uint32 offset, uint32 clear, uint32 set)
{
	write_register(info, offset, (read32(info, offset) & ~clear) | set);
}


//! The planned final value of a register; false if the plan has none.
static bool
planned(const xe_bringup_plan& plan, uint32 offset, uint32& _value)
{
	for (uint32 i = 0; i < plan.count; i++) {
		const xe_bringup_step& step = plan.steps[i];
		if (step.kind == XE_BRINGUP_FINAL && step.offset == offset) {
			_value = step.value;
			return true;
		}
	}
	return false;
}


//! Writes the planned value; a missing one is a bug and stops the enable.
static status_t
write_planned(intel_xe_info& info, const xe_bringup_plan& plan,
	uint32 offset)
{
	uint32 value;
	if (!planned(plan, offset, value)) {
		TRACE("clone: BUG: no planned value for 0x%06" B_PRIx32 "\n", offset);
		return B_ERROR;
	}
	return write_register(info, offset, value);
}


//! The panel's native mode (clone) or the combined desktop (extend).
bool
xe_clone_mode_allowed(const intel_xe_info& info)
{
	if (info.blanked)
		return false;
	if (info.clone_extend)
		return info.combined_index != 0
			&& info.mode_index == info.combined_index;
	return info.mode_index == 0;
}


/*!	Where plane 1B starts in plane 1A's buffer: at the start for the clone,
	one panel width further on for the combined desktop's right half, split
	as Linux does (intel_plane_compute_aligned_offset()) into whole 4 KiB
	pages added to the surface and the rest as the column offset. Linux's
	3840x1200 desktop on the test machine had PLANE_SURF_B 4 KiB above the
	buffer, so 1920 columns become 4096 bytes and 896 columns.
*/
static void
plane_b_start(const intel_xe_info& info, uint32& _page, uint32& _x)
{
	_page = 0;
	_x = 0;
	if (!info.clone_extend)
		return;
	uint32 bytes = info.clone_source_width * 4;
	_page = bytes & ~(uint32)(B_PAGE_SIZE - 1);
	_x = (bytes - _page) / 4;
}


//	#pragma mark - inputs and refusal


static uint32
read_register(void* cookie, uint32 offset)
{
	return read32(*(intel_xe_info*)cookie, offset);
}


//! CDCLK from the PLL ratio and the squash waveform (CD2X divider 1).
static uint32
live_cdclk(const intel_xe_info& info)
{
	uint32 ratio = XE_CDCLK_PLL_RATIO(read32(info, XE_CDCLK_PLL_ENABLE));
	uint32 squash = read32(info, XE_CDCLK_SQUASH_CTL);
	uint32 pulses = 16;
	if ((squash & XE_CDCLK_SQUASH_ENABLE) != 0) {
		pulses = 0;
		for (uint32 wave = squash & 0xffff; wave != 0; wave &= wave - 1)
			pulses++;
	}
	return ratio * 38400 * pulses / 16 / 2;
}


//! "Live >= planned" for every bit field in \a fields (PMDEMAND).
static bool
at_least(uint32 live, uint32 planned, uint32 fields)
{
	for (uint32 bit = 0; bit < 32;) {
		if ((fields & (1u << bit)) == 0) {
			bit++;
			continue;
		}
		uint32 first = bit;
		while (bit < 32 && (fields & (1u << bit)) != 0)
			bit++;
		uint32 mask = (bit - first == 32 ? ~0u
			: ((1u << (bit - first)) - 1)) << first;
		if ((live & mask) < (planned & mask))
			return false;
	}
	return true;
}


#define REFUSE(message...) \
	do { \
		TRACE("clone: refused: " message); \
		return B_NOT_ALLOWED; \
	} while (false)


/*!	Builds both plans from the monitor's EDID and the panel's running pipe
	and checks everything §13.8 of the design requires before the first
	write. Reads only.
*/
static status_t
prepare(intel_xe_info& info, xe_bringup_plan& plan, xe_bringup_plan& wmPlan,
	uint32& _surface)
{
	const intel_xe_shared_info& shared = *info.shared;
	if (shared.external_hpd != INTEL_XE_HPD_CONNECTED
		|| shared.external_edid_blocks == 0)
		REFUSE("no monitor with an EDID on DDI B\n");
	if (!xe_clone_mode_allowed(info))
		REFUSE("the panel is blanked or not in its native or combined mode\n");

	// pipe A: running, linear XRGB8888 plane 1, its buffer the source
	uint32 planeA = read32(info, XE_PLANE_CTL_1);
	if ((read32(info, XE_TRANSCONF) & XE_TRANSCONF_ENABLE) == 0
		|| (planeA & XE_PLANE_CTL_ENABLE) == 0
		|| XE_PLANE_CTL_TILED(planeA) != 0
		|| XE_PLANE_CTL_ROTATE(planeA) != 0
		|| XE_PLANE_CTL_FORMAT(planeA) != (XE_PLANE_CTL_FORMAT_XRGB8888 >> 23))
		REFUSE("pipe A does not scan a linear XRGB8888 plane\n");
	uint32 source = read32(info, XE_PIPE_SRC);
	uint32 sourceWidth = (source >> 16) + 1, sourceHeight = (source & 0xffff)
		+ 1;
	uint32 stride = (read32(info, XE_PLANE_STRIDE_1) & 0xfff) * 64;
	_surface = read32(info, XE_PLANE_SURF_1) & XE_PLANE_SURF_ADDR_MASK;

	// HDMI input from the EDID
	xe_hdmi_input in;
	memset(&in, 0, sizeof(in));
	const uint8* edid = shared.external_edid;
	uint32 length = shared.external_edid_blocks * 128;
	if (!xe_bringup_parse_dtd(edid + 54, false, &in.timing))
		REFUSE("the EDID has no preferred timing\n");
	bool audio;
	uint32 sinkMaxTmds;
	xe_bringup_parse_cta(edid, length, &in.hdmi_sink, &audio, &sinkMaxTmds);
	xe_bringup_match_vic(&in.timing, &in.vic, &in.picture_aspect);
	if (sinkMaxTmds != 0 && in.timing.pixel_clock > sinkMaxTmds) {
		REFUSE("%" B_PRIu32 " kHz is above the monitor's TMDS limit %" B_PRIu32
			" kHz\n", in.timing.pixel_clock, sinkMaxTmds);
	}
	in.bpc = 8;
	in.audio = false;
	in.limited_range = false;
	in.other_pixel_clock = info.shared->current_mode.timing.pixel_clock;
	in.other_port_clock = read32(info, XE_DDI_CLK_VALFREQ_A);
	in.cdclk_reference = 38400;
	if (XE_DSSM_REFCLK(read32(info, XE_SKL_DSSM)) != 2)
		REFUSE("the display reference clock is not 38.4 MHz\n");
	in.plane_width = sourceWidth;
	in.plane_height = sourceHeight;
	in.plane_stride = stride;
	info.clone_source_width = sourceWidth;
	in.plane_x = info.clone_extend ? sourceWidth : 0;
	in.plane_surface = _surface;
	if (!xe_bringup_compute_hdmi(&in, &plan))
		REFUSE("no plan: %s\n", plan.error != NULL ? plan.error : "too long");

	// watermarks for pipe B at its scaled pixel rate
	xe_wm_input wm;
	memset(&wm, 0, sizeof(wm));
	const display_timing& panel = info.shared->current_mode.timing;
	wm.pipes[0].active = true;
	wm.pipes[0].pixel_clock = panel.pixel_clock;
	wm.pipes[0].h_total = panel.h_total;
	wm.pipes[0].plane_width = sourceWidth;
	wm.pipes[1].active = true;
	wm.pipes[1].pixel_clock = plan.pipe_pixel_rate;
	wm.pipes[1].h_total = in.timing.h_total;
	wm.pipes[1].plane_width = sourceWidth;
	static const uint32 kLatency[] = { XE_MTL_LATENCY_LP0_LP1,
		XE_MTL_LATENCY_LP2_LP3, XE_MTL_LATENCY_LP4_LP5 };
	for (int i = 0; i < 3; i++) {
		uint32 value = read32(info, kLatency[i]);
		wm.latency[i * 2] = value & 0x1fff;
		wm.latency[i * 2 + 1] = (value >> 16) & 0x1fff;
	}
	wm.sagv_block_time = read32(info, XE_MTL_LATENCY_SAGV) & 0x1fff;
	if (!xe_bringup_compute_watermarks(&wm, &wmPlan)) {
		REFUSE("no watermarks: %s\n", wmPlan.error != NULL ? wmPlan.error
			: "too long");
	}

	// pipe A keeps the firmware's watermarks and buffer: they must be safe
	// next to pipe B (the planned ones are what Linux would program)
	const char* reason;
	if (!xe_bringup_check_kept_watermarks(&wmPlan, 0, read_register, &info,
			&reason))
		REFUSE("pipe A's watermarks: %s\n", reason);
	if ((read32(info, XE_CUR_CTL_A) & XE_CUR_MODE_MASK) != 0)
		REFUSE("pipe A's cursor is on (it has no display buffer)\n");
	for (uint32 plane = 1; plane < XE_PIPE_PLANES; plane++) {
		if ((read32(info, XE_PLANE_CTL_1 + plane * XE_PLANE_STRIDE_N)
				& XE_PLANE_CTL_ENABLE) != 0)
			REFUSE("pipe A has more than plane 1 on\n");
	}

	// power, DC states, display buffer, MBUS
	uint32 wells = read32(info, XE_PWR_WELL_CTL1) | read32(info, XE_PWR_WELL_CTL2);
	if ((wells & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_1)) == 0
		|| (wells & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_B)) == 0)
		REFUSE("power well 1 or B is off\n");
	if ((read32(info, XE_DC_STATE_EN) & XE_DC_STATE_EN_UPTO_MASK) != 0)
		REFUSE("DC states are enabled\n");
	if ((read32(info, XE_DBUF_CTL_S3) & XE_DBUF_POWER_STATE) == 0
		|| (read32(info, XE_DBUF_CTL_S4) & XE_DBUF_POWER_STATE) == 0)
		REFUSE("display buffer slices 3 and 4 are not powered\n");
	if ((read32(info, XE_MBUS_CTL) & XE_MBUS_JOIN) != 0)
		REFUSE("MBUS is joined (pipe A owns all slices)\n");

	// CDCLK and the power controller's demand must already suffice
	if (XE_CDCLK_CD2X_DIV(read32(info, XE_CDCLK_CTL)) != 0)
		REFUSE("CDCLK uses a CD2X divider\n");
	uint32 cdclk = live_cdclk(info);
	if (cdclk < plan.min_cdclk) {
		REFUSE("CDCLK %" B_PRIu32 " kHz, two pipes need %" B_PRIu32 " kHz\n",
			cdclk, plan.min_cdclk);
	}
	for (uint32 i = 0; i < plan.count; i++) {
		const xe_bringup_step& step = plan.steps[i];
		if (step.stage != XE_STAGE_PMDEMAND || step.kind != XE_BRINGUP_FINAL)
			continue;
		uint32 live = read32(info, step.offset);
		if (!at_least(live, step.value, step.at_least)) {
			REFUSE("%s 0x%08" B_PRIx32 " is below the 0x%08" B_PRIx32
				" two pipes need\n", step.name, live, step.value);
		}
	}

	// pipe B, transcoder B, DDI B, PLL B and the scaler unused
	if ((read32(info, XE_TRANSCONF + PIPE_B) & XE_TRANSCONF_ENABLE) != 0
		|| (read32(info, XE_TRANS_DDI_FUNC_CTL + TRANS_B)
			& XE_TRANS_DDI_FUNC_ENABLE) != 0
		|| (read32(info, XE_DDI_BUF_CTL_B) & XE_DDI_BUF_CTL_ENABLE) != 0
		|| (read32(info, XE_PORT_CLOCK_CTL_B)
			& (XE_PORT_CLOCK_PLL_REQUEST(0) | XE_PORT_CLOCK_PLL_REQUEST(1)))
			!= 0
		|| (read32(info, XE_PLANE_CTL_1 + PIPE_B) & XE_PLANE_CTL_ENABLE) != 0
		|| (read32(info, XE_PS_1B_CTRL) & XE_PS_SCALER_EN) != 0)
		REFUSE("pipe B, transcoder B, DDI B or PLL B is in use\n");

	TRACE("clone: %" B_PRIu32 "x%" B_PRIu32 " source on %ux%u at %" B_PRIu32
		" kHz (%s, VIC %u), window %" B_PRIu32 ",%" B_PRIu32 " %" B_PRIu32 "x%"
		B_PRIu32 ", pipe rate %" B_PRIu32 " kHz, CDCLK %" B_PRIu32 " kHz\n",
		sourceWidth, sourceHeight, in.timing.h_display, in.timing.v_display,
		in.timing.pixel_clock, in.hdmi_sink ? "HDMI" : "DVI", in.vic,
		plan.scaler_window_x, plan.scaler_window_y, plan.scaler_window_width,
		plan.scaler_window_height, plan.pipe_pixel_rate, cdclk);
	return B_OK;
}


//	#pragma mark - enable steps


static status_t
enable_pll(intel_xe_info& info, const xe_bringup_plan& plan)
{
	xe_c10_state pll;
	memset(&pll, 0, sizeof(pll));
	uint32 found = 0;
	for (uint32 i = 0; i < plan.count; i++) {
		const xe_bringup_step& step = plan.steps[i];
		if (step.kind != XE_BRINGUP_PHY)
			continue;
		if (step.offset >= XE_C10_VDR_PLL(0) && step.offset <= XE_C10_VDR_PLL(19)) {
			pll.pll[step.offset - XE_C10_VDR_PLL(0)] = (uint8)step.value;
			found++;
		} else if (step.offset == XE_C10_VDR_CMN(0)) {
			pll.cmn = (uint8)step.value;
			found++;
		} else if (step.offset == XE_C10_VDR_TX(0)) {
			pll.tx = (uint8)step.value;
			found++;
		}
	}
	pll.port_clock = plan.c10_port_clock;
	if (found != 22) {
		TRACE("clone: BUG: %" B_PRIu32 " C10 values in the plan\n", found);
		return B_ERROR;
	}
	return xe_phy_b_pll_enable(info, pll);
}


//! TRANS_CLK_SEL and the AVI infoframe (hsw_write_infoframe()).
static status_t
enable_port_clock(intel_xe_info& info, const xe_bringup_plan& plan)
{
	status_t status = write_planned(info, plan, XE_TRANS_CLK_SEL_A + 4);
	uint32 dipControl;
	if (status == B_OK && !planned(plan, XE_VIDEO_DIP_CTL + TRANS_B, dipControl))
		status = B_ERROR;
	if (status == B_OK && dipControl != 0) {
		write_register(info, XE_VIDEO_DIP_CTL + TRANS_B, 0);
		for (uint32 i = 0; i < XE_VIDEO_DIP_DATA_DWORDS && status == B_OK; i++)
			status = write_planned(info, plan, XE_VIDEO_DIP_AVI_DATA + TRANS_B
				+ i * 4);
	}
	if (status == B_OK)
		status = write_register(info, XE_VIDEO_DIP_CTL + TRANS_B, dipControl);
	return status;
}


//! Pipe source, pipe misc and the transcoder's timings, still disabled.
static status_t
configure_transcoder(intel_xe_info& info, const xe_bringup_plan& plan)
{
	static const uint32 kRegisters[] = {
		XE_PIPE_SRC + TRANS_B, XE_PIPE_MISC_A + PIPE_B,
		XE_TRANS_SET_CONTEXT_LATENCY + TRANS_B, XE_TRANS_VSYNCSHIFT + TRANS_B,
		XE_TRANS_HTOTAL + TRANS_B, XE_TRANS_HBLANK + TRANS_B,
		XE_TRANS_HSYNC + TRANS_B, XE_TRANS_VTOTAL + TRANS_B,
		XE_TRANS_VBLANK + TRANS_B, XE_TRANS_VSYNC + TRANS_B,
		XE_TRANS_DP_MIN_HBLANK_CTL + TRANS_B, XE_TRANS_MULT + TRANS_B,
	};
	status_t status = B_OK;
	for (size_t i = 0; i < B_COUNT_OF(kRegisters) && status == B_OK; i++)
		status = write_planned(info, plan, kRegisters[i]);
	if (status != B_OK)
		return status;
	// hsw_set_frame_start_delay() (delay 1), hsw_set_transconf() (disabled)
	rmw(info, XE_CHICKEN_TRANS_A + 4, XE_CHICKEN_FRAME_START_DELAY_MASK, 0);
	return write_register(info, XE_TRANSCONF + PIPE_B, 0);
}


//! Scaler, colour, linetime, pipe chicken, MBUS credits and watermarks.
static status_t
configure_pipe(intel_xe_info& info, const xe_bringup_plan& plan,
	const xe_bringup_plan& wmPlan)
{
	static const uint32 kScaler[] = {
		XE_PS_1B_CTRL, XE_PS_VPHASE(XE_PS_1B_CTRL),
		XE_PS_HPHASE(XE_PS_1B_CTRL), XE_PS_WIN_POS(XE_PS_1B_CTRL),
		XE_PS_WIN_SZ(XE_PS_1B_CTRL)
	};
	status_t status = B_OK;
	uint32 control;
	bool scale = planned(plan, XE_PS_1B_CTRL, control)
		&& (control & XE_PS_SCALER_EN) != 0;
	for (size_t i = 0; i < (scale ? B_COUNT_OF(kScaler) : 1) && status == B_OK;
			i++)
		status = write_planned(info, plan, kScaler[i]);

	static const uint32 kPipe[] = {
		XE_PIPE_CSC_MODE_A + XE_PIPE_CSC_STRIDE,
		XE_GAMMA_MODE_A + XE_GAMMA_MODE_STRIDE, XE_WM_LINETIME_A + 4,
		XE_PIPE_MBUS_DBOX_CTL_A + PIPE_B
	};
	for (size_t i = 0; i < B_COUNT_OF(kPipe) && status == B_OK; i++)
		status = write_planned(info, plan, kPipe[i]);
	uint32 chicken;
	if (status == B_OK && planned(plan, XE_PIPE_CHICKEN_A + PIPE_B, chicken))
		rmw(info, XE_PIPE_CHICKEN_A + PIPE_B, 0, chicken);

	// pipe B's half of the watermark plan (its offsets are pipe B's)
	for (uint32 i = 0; i < wmPlan.count && status == B_OK; i++) {
		const xe_bringup_step& step = wmPlan.steps[i];
		if (step.kind == XE_BRINGUP_FINAL && step.offset >= 0x71000
			&& step.offset < 0x72000)
			status = write_register(info, step.offset, step.value);
	}
	return status;
}


/*!	intel_ddi_enable(): transcoder DDI function, the VRR timing generator
	(fixed refresh), then the transcoder itself.
*/
static status_t
enable_transcoder(intel_xe_info& info, const xe_bringup_plan& plan)
{
	static const uint32 kRegisters[] = {
		XE_TRANS_DDI_FUNC_CTL2 + TRANS_B, XE_TRANS_DDI_FUNC_CTL + TRANS_B,
		XE_TRANS_VRR_VMIN + TRANS_B, XE_TRANS_VRR_VMAX + TRANS_B,
		XE_TRANS_VRR_FLIPLINE + TRANS_B, XE_TRANS_VRR_VSYNC + TRANS_B,
		XE_TRANS_PUSH + TRANS_B, XE_TRANS_VRR_CTL + TRANS_B,
	};
	status_t status = B_OK;
	for (size_t i = 0; i < B_COUNT_OF(kRegisters) && status == B_OK; i++)
		status = write_planned(info, plan, kRegisters[i]);
	if (status != B_OK)
		return status;

	rmw(info, XE_CHICKEN_TRANS_A + 4, XE_CHICKEN_DSC_INSERT_SF_AT_EOL, 0);
	write_register(info, XE_TRANSCONF + PIPE_B, XE_TRANSCONF_ENABLE);
	if (xe_wait_register(info, XE_TRANSCONF + PIPE_B, XE_TRANSCONF_STATE_ENABLE,
			XE_TRANSCONF_STATE_ENABLE, TRANSCODER_TIMEOUT) != B_OK) {
		TRACE("clone: transcoder B does not start\n");
		return B_TIMED_OUT;
	}
	return B_OK;
}


//! intel_ddi_enable_hdmi(): D2D link, signal levels, port width, buffer.
static status_t
enable_ddi(intel_xe_info& info)
{
	rmw(info, XE_DDI_BUF_CTL_B, 0, XE_DDI_BUF_D2D_LINK_ENABLE);
	if (xe_wait_register(info, XE_DDI_BUF_CTL_B, XE_DDI_BUF_D2D_LINK_STATE,
			XE_DDI_BUF_D2D_LINK_STATE, D2D_TIMEOUT) != B_OK) {
		TRACE("clone: D2D link B does not come up\n");
		return B_TIMED_OUT;
	}
	status_t status = xe_phy_b_set_hdmi_levels(info);
	if (status != B_OK)
		return status;
	rmw(info, XE_PORT_BUF_CTL1_B, XE_PORT_WIDTH_MASK | XE_PORT_REVERSAL,
		3u << 1);
	write_register(info, XE_DDI_BUF_CTL_B, XE_DDI_BUF_CTL_ENABLE
		| XE_DDI_BUF_D2D_LINK_ENABLE | (3u << 1));
	if (xe_wait_register(info, XE_PORT_BUF_CTL1_B, XE_PORT_BUF_PHY_IDLE, 0,
			BUF_TIMEOUT) != B_OK) {
		TRACE("clone: DDI B buffer does not become active\n");
		return B_TIMED_OUT;
	}
	return B_OK;
}


//! The plane update: plane 1B scans plane 1A's surface.
static status_t
enable_plane(intel_xe_info& info, const xe_bringup_plan& plan,
	uint32 surface)
{
	static const uint32 kRegisters[] = {
		XE_PLANE_STRIDE_1 + PIPE_B, XE_PLANE_POS_1 + PIPE_B,
		XE_PLANE_SIZE_1 + PIPE_B, XE_PLANE_KEYVAL_1 + PIPE_B,
		XE_PLANE_KEYMSK_1 + PIPE_B, XE_PLANE_KEYMAX_1 + PIPE_B,
	};
	status_t status = B_OK;
	for (size_t i = 0; i < B_COUNT_OF(kRegisters) && status == B_OK; i++)
		status = write_planned(info, plan, kRegisters[i]);
	// the start (plane_b_start()), colour, control, and the surface arms it
	uint32 page, x;
	plane_b_start(info, page, x);
	if (status == B_OK)
		status = write_register(info, XE_PLANE_OFFSET_1 + PIPE_B, x);
	if (status == B_OK)
		status = write_planned(info, plan, XE_PLANE_COLOR_CTL_1 + PIPE_B);
	if (status == B_OK)
		status = write_planned(info, plan, XE_PLANE_CTL_1 + PIPE_B);
	if (status != B_OK)
		return status;
	write_register(info, XE_PLANE_SURF_1 + PIPE_B, surface + page);
	if (xe_wait_register(info, XE_PLANE_SURFLIVE_1 + PIPE_B,
			XE_PLANE_SURF_ADDR_MASK, surface + page, SURFACE_TIMEOUT) != B_OK) {
		TRACE("clone: plane 1B does not latch its surface\n");
		return B_TIMED_OUT;
	}
	info.clone_surface = surface;
	return B_OK;
}


/*!	Watches both pipes' FIFO underrun status for three frames (live ISR,
	and the latched IIR against its value before; neither is cleared) and
	checks that pipe B's frame counter moves.
*/
static status_t
check_running(intel_xe_info& info, uint32 iirBeforeA, uint32 iirBeforeB)
{
	uint32 framesBefore = read32(info, XE_PIPE_FRMCOUNT + PIPE_B);
	bigtime_t end = system_time() + UNDERRUN_WATCH;
	bool liveA = false, liveB = false;
	while (system_time() < end) {
		liveA |= (read32(info, XE_DE_PIPE_ISR_A) & XE_DE_PIPE_FIFO_UNDERRUN)
			!= 0;
		liveB |= (read32(info, XE_DE_PIPE_ISR_A + DE_PIPE_STRIDE)
			& XE_DE_PIPE_FIFO_UNDERRUN) != 0;
		snooze(1000);
	}
	bool latchedA = (read32(info, XE_DE_PIPE_IIR_A) & ~iirBeforeA
		& XE_DE_PIPE_FIFO_UNDERRUN) != 0;
	bool latchedB = (read32(info, XE_DE_PIPE_IIR_A + DE_PIPE_STRIDE)
		& ~iirBeforeB & XE_DE_PIPE_FIFO_UNDERRUN) != 0;
	uint32 frames = read32(info, XE_PIPE_FRMCOUNT + PIPE_B) - framesBefore;
	TRACE("clone: %" B_PRIu32 " frames on pipe B in %d ms; underruns: pipe A "
		"%s, pipe B %s\n", frames, UNDERRUN_WATCH / 1000,
		liveA || latchedA ? "YES" : "no", liveB || latchedB ? "YES" : "no");
	if (liveA || latchedA || liveB || latchedB || frames == 0)
		return B_IO_ERROR;
	return B_OK;
}


//	#pragma mark - disable


/*!	Undoes the enable from \a stage down, in reverse (hsw_crtc_disable()).
	Every step runs even if one before it fails.
*/
static void
disable_from(intel_xe_info& info, int stage)
{
	TRACE("clone: disabling from stage %d\n", stage);
	if (stage >= STAGE_PLANE) {
		write_register(info, XE_PLANE_CTL_1 + PIPE_B, 0);
		write_register(info, XE_PLANE_SURF_1 + PIPE_B, 0);
		snooze(20000);
			// a frame, for the plane to latch off
	}
	if (stage >= STAGE_ENABLED) {
		// intel_disable_transcoder()
		write_register(info, XE_TRANSCONF + PIPE_B, 0);
		if (xe_wait_register(info, XE_TRANSCONF + PIPE_B,
				XE_TRANSCONF_STATE_ENABLE, 0, TRANSCODER_TIMEOUT) != B_OK)
			TRACE("clone: transcoder B does not stop\n");
		rmw(info, XE_CHICKEN_TRANS_A + 4, XE_CHICKEN_FECSTALL_DIS, 0);
		// intel_vrr_tg_disable(): VRR_CTL without enable, wait, no push
		rmw(info, XE_TRANS_VRR_CTL + TRANS_B, XE_VRR_CTL_ENABLE, 0);
		if (xe_wait_register(info, XE_TRANS_VRR_STATUS + TRANS_B,
				XE_VRR_STATUS_EN_LIVE, 0, VRR_OFF_TIMEOUT) != B_OK)
			TRACE("clone: VRR timing generator B does not stop\n");
		rmw(info, XE_TRANS_PUSH + TRANS_B, XE_TRANS_PUSH_EN, 0);
		// intel_ddi_disable_transcoder_func()
		rmw(info, XE_TRANS_DDI_FUNC_CTL + TRANS_B,
			XE_TRANS_DDI_FUNC_ENABLE | (0xfu << 27), 0);
	}
	if (stage >= STAGE_PIPE) {
		// skl_scaler_disable(), the plane's watermarks and buffer
		write_register(info, XE_PS_1B_CTRL, 0);
		write_register(info, XE_PS_WIN_POS(XE_PS_1B_CTRL), 0);
		write_register(info, XE_PS_WIN_SZ(XE_PS_1B_CTRL), 0);
		for (int level = 0; level < 6; level++)
			write_register(info, XE_PLANE_WM_1(level) + PIPE_B, 0);
		write_register(info, XE_PLANE_WM_TRANS_1 + PIPE_B, 0);
		write_register(info, XE_PLANE_WM_SAGV_1 + PIPE_B, 0);
		write_register(info, XE_PLANE_WM_SAGV_TRANS_1 + PIPE_B, 0);
		write_register(info, XE_PLANE_BUF_CFG_1 + PIPE_B, 0);
		write_register(info, XE_PLANE_MIN_BUF_CFG_1 + PIPE_B, 0);
		write_register(info, XE_CUR_BUF_CFG_A + PIPE_B, 0);
	}
	if (stage >= STAGE_DDI) {
		// intel_ddi_buf_disable()
		rmw(info, XE_DDI_BUF_CTL_B, XE_DDI_BUF_CTL_ENABLE, 0);
		if (xe_wait_register(info, XE_PORT_BUF_CTL1_B, XE_PORT_BUF_PHY_IDLE,
				XE_PORT_BUF_PHY_IDLE, BUF_TIMEOUT) != B_OK)
			TRACE("clone: DDI B buffer does not become idle\n");
		rmw(info, XE_DDI_BUF_CTL_B, XE_DDI_BUF_D2D_LINK_ENABLE, 0);
		if (xe_wait_register(info, XE_DDI_BUF_CTL_B, XE_DDI_BUF_D2D_LINK_STATE,
				0, D2D_TIMEOUT) != B_OK)
			TRACE("clone: D2D link B does not go down\n");
	}
	if (stage >= STAGE_PORT_CLOCK) {
		write_register(info, XE_VIDEO_DIP_CTL + TRANS_B, 0);
		write_register(info, XE_TRANS_CLK_SEL_A + 4, 0);
	}
	if (stage >= STAGE_PLL)
		xe_phy_b_pll_disable(info);
}


//	#pragma mark - public


/*!	Lights the monitor on DDI B as a scaled clone of the panel, or refuses
	without having written anything. A failure part way undoes what was
	done. Caller holds info.clone_lock.
*/
status_t
xe_clone_enable(intel_xe_info& info)
{
	if (info.clone_stage != STAGE_NONE)
		return B_OK;

	xe_bringup_plan* plan = (xe_bringup_plan*)malloc(sizeof(*plan));
	xe_bringup_plan* wmPlan = (xe_bringup_plan*)malloc(sizeof(*wmPlan));
	if (plan == NULL || wmPlan == NULL) {
		free(plan);
		free(wmPlan);
		return B_NO_MEMORY;
	}

	uint32 surface;
	status_t status = prepare(info, *plan, *wmPlan, surface);
	if (status != B_OK) {
		free(plan);
		free(wmPlan);
		return status;
	}

	uint32 iirA = read32(info, XE_DE_PIPE_IIR_A);
	uint32 iirB = read32(info, XE_DE_PIPE_IIR_A + DE_PIPE_STRIDE);
	info.port_b_writes = true;
	int stage = STAGE_NONE;
	TRACE("clone: 1/9 PLL B\n");
	status = enable_pll(info, *plan);
	stage = STAGE_PLL;
	if (status == B_OK) {
		TRACE("clone: 2/9 transcoder clock, AVI infoframe\n");
		status = enable_port_clock(info, *plan);
		stage = STAGE_PORT_CLOCK;
	}
	if (status == B_OK) {
		TRACE("clone: 3-4/9 pipe source, transcoder B timings\n");
		status = configure_transcoder(info, *plan);
		stage = STAGE_TRANSCODER;
	}
	if (status == B_OK) {
		TRACE("clone: 5-6/9 scaler, colour, linetime, credits, watermarks\n");
		status = configure_pipe(info, *plan, *wmPlan);
		stage = STAGE_PIPE;
	}
	if (status == B_OK) {
		TRACE("clone: 7/9 DDI function, VRR timing generator, transcoder\n");
		stage = STAGE_ENABLED;
		status = enable_transcoder(info, *plan);
	}
	if (status == B_OK) {
		TRACE("clone: 8/9 DDI B buffer\n");
		stage = STAGE_DDI;
		status = enable_ddi(info);
	}
	if (status == B_OK) {
		TRACE("clone: 9/9 plane 1B\n");
		stage = STAGE_PLANE;
		status = enable_plane(info, *plan, surface);
	}
	if (status == B_OK)
		status = check_running(info, iirA, iirB);

	free(plan);
	free(wmPlan);
	if (status != B_OK) {
		TRACE("clone: failed (%s), undoing\n", strerror(status));
		disable_from(info, stage);
		info.port_b_writes = false;
		return status;
	}
	info.clone_stage = STAGE_PLANE;
	info.port_b_writes = false;
	TRACE("clone: on\n");
	return B_OK;
}


//! Turns the clone off again; nothing if it is off. Caller holds clone_lock.
void
xe_clone_disable(intel_xe_info& info)
{
	if (info.clone_stage == STAGE_NONE)
		return;
	info.port_b_writes = true;
	disable_from(info, info.clone_stage);
	info.port_b_writes = false;
	info.clone_stage = STAGE_NONE;
	info.clone_surface = 0;
	TRACE("clone: off\n");
}


/*!	Keeps plane 1B on plane 1A's surface (it moves when the accelerant
	takes over the scanout or gives it back), and blanks plane 1B with the
	panel. Caller holds clone_lock.
*/
void
xe_clone_follow(intel_xe_info& info)
{
	if (info.clone_stage != STAGE_PLANE)
		return;
	uint32 surface = read32(info, XE_PLANE_SURF_1) & XE_PLANE_SURF_ADDR_MASK;
	bool panelOn = (read32(info, XE_PLANE_CTL_1) & XE_PLANE_CTL_ENABLE) != 0
		&& !info.blanked;
	bool cloneOn = (read32(info, XE_PLANE_CTL_1 + PIPE_B) & XE_PLANE_CTL_ENABLE)
		!= 0;
	if (surface == info.clone_surface && panelOn == cloneOn)
		return;

	uint32 page, x;
	plane_b_start(info, page, x);
	info.port_b_writes = true;
	if (panelOn) {
		write_register(info, XE_PLANE_CTL_1 + PIPE_B,
			XE_PLANE_CTL_ENABLE | XE_PLANE_CTL_FORMAT_XRGB8888);
	} else
		write_register(info, XE_PLANE_CTL_1 + PIPE_B, 0);
	write_register(info, XE_PLANE_SURF_1 + PIPE_B, surface + page);
	info.port_b_writes = false;
	if (surface != info.clone_surface) {
		TRACE("clone: plane 1B follows plane 1A to GGTT 0x%08" B_PRIx32 "\n",
			surface);
	}
	info.clone_surface = surface;
}
