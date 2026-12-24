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


/*!	The eDP panel bring-up sequence for display version 30, computed from a
	mode description (xe_bringup_input) into a plan of register values. Pure
	computation: no hardware access, no OS calls, usable in the kernel
	driver and in user space (xe_rehearse compares it with the running
	hardware). Nothing here writes; a writer does not exist yet.

	The order follows the Linux enable path for eDP on Meteor Lake and later
	(intel_ddi.c mtl_ddi_pre_enable_dp(), mtl_ddi_prepare_link_retrain(),
	intel_cx0_phy.c intel_cx0pll_enable(), intel_pps.c), and the values are
	derived as there, ported from Linux v7.4 (MIT):
	- CDCLK: xe3lpd_cdclk_table, bxt_cdclk_ctl(), dg2_cdclk_squash_program(),
	  icl_cdclk_pll_enable(), _intel_pixel_rate_to_cdclk() (intel_cdclk.c)
	- PMDEMAND: intel_pmdemand_atomic_check() / _update_params()
	- PPS: pps_init_delays(), pps_init_registers(), intel_pps_on_unlocked()
	- C10 PLL: mtl_c10_dp_hbr2 and the other mtl_c10_edp_tables entries,
	  intel_c10pll_calc_port_clock(), intel_c10pll_update_pll(),
	  intel_program_port_clock_ctl(), intel_c10_pll_program()
	- M/N: intel_link_compute_m_n(), compute_m_n() (intel_display.c),
	  intel_dp_effective_data_rate(); the DP data rate uses the 8b/10b
	  channel coding efficiency of the DisplayPort specification (80 %)
	- transcoder/pipe: intel_set_transcoder_timings(),
	  intel_set_pipe_src_size(), bdw_set_pipe_misc(), hsw_set_transconf(),
	  intel_ddi_transcoder_func_reg_val_get(), intel_ddi_set_dp_msa()
	- plane: skl_plane_ctl() (skl_universal_plane.c)
	- backlight: cnp_hz_to_pwm(), cnp_enable_backlight() (intel_backlight.c)

	Checked against Linux on the test machine (xe, kernel 7.0.14, live USB):
	with the panel's EDID timing the plan reproduces the values Linux
	programs for M/N, TRANS_DDI_FUNC_CTL, DP_TP_CTL, PIPE_MISC, PLANE_CTL
	and the PPS delays. Not modelled yet: on display >= 30 Linux always runs
	the transcoder from the VRR timing generator with fixed refresh timings
	(intel_vrr_always_use_vrr_tg(), intel_vrr_set_fixed_rr_timings(),
	intel_vrr_tg_enable(): TRANS_VRR_CTL/VMIN/VMAX/FLIPLINE, TRANS_PUSH); a
	writer must add those steps.
*/


#include "intel_xe_bringup.h"

#include <string.h>

#include "intel_xe_regs.h"


#define ALL			0xffffffffu
#define PPS_UNITS_PER_100MS	1000


//	#pragma mark - C10 PLL tables (intel_cx0_phy.c, mtl_c10_edp_tables)


struct c10_state {
	uint32	clock;		//!< kHz port clock (link rate)
	uint8	tx;
	uint8	cmn;
	uint8	pll[20];
};

static const c10_state kC10EdpTables[] = {
	// generated from the pinned Linux v7.4 intel_cx0_phy.c mtl_c10_edp_tables
	// mtl_c10_dp_rbr
	{ 162000, 0x10, 0x21, {
		0xB4, 0x00, 0x30, 0x01, 0x26, 0x0C, 0x98, 0x46, 0x01, 0x01,
		0x00, 0x00, 0xC0, 0x00, 0x00, 0x02, 0x84, 0x4F, 0xE5, 0x23 } },
	// mtl_c10_edp_r216
	{ 216000, 0x10, 0x21, {
		0x04, 0x00, 0xA2, 0x01, 0x33, 0x10, 0x75, 0xB3, 0x01, 0x01,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x85, 0x0F, 0xE6, 0x23 } },
	// mtl_c10_edp_r243
	{ 243000, 0x10, 0x21, {
		0x34, 0x00, 0xDA, 0x01, 0x39, 0x12, 0xE3, 0xE9, 0x01, 0x01,
		0x00, 0x00, 0x20, 0x00, 0x00, 0x02, 0x85, 0x8F, 0xE6, 0x23 } },
	// mtl_c10_dp_hbr1
	{ 270000, 0x10, 0x21, {
		0xF4, 0x00, 0xF8, 0x00, 0x20, 0x0A, 0x29, 0x10, 0x01, 0x01,
		0x00, 0x00, 0xA0, 0x00, 0x00, 0x01, 0x84, 0x4F, 0xE5, 0x23 } },
	// mtl_c10_edp_r324
	{ 324000, 0x10, 0x21, {
		0xB4, 0x00, 0x30, 0x01, 0x26, 0x0C, 0x98, 0x46, 0x01, 0x01,
		0x00, 0x00, 0xC0, 0x00, 0x00, 0x01, 0x85, 0x4F, 0xE6, 0x23 } },
	// mtl_c10_edp_r432
	{ 432000, 0x10, 0x21, {
		0x04, 0x00, 0xA2, 0x01, 0x33, 0x10, 0x75, 0xB3, 0x01, 0x01,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x85, 0x0F, 0xE6, 0x23 } },
	// mtl_c10_dp_hbr2
	{ 540000, 0x10, 0x21, {
		0xF4, 0x00, 0xF8, 0x00, 0x20, 0x0A, 0x29, 0x10, 0x01, 0x01,
		0x00, 0x00, 0xA0, 0x00, 0x00, 0x00, 0x84, 0x4F, 0xE5, 0x23 } },
	// mtl_c10_edp_r675
	{ 675000, 0x10, 0x21, {
		0xB4, 0x00, 0x3E, 0x01, 0xA8, 0x0C, 0x33, 0x54, 0x01, 0x01,
		0x00, 0x00, 0xC8, 0x00, 0x00, 0x00, 0x85, 0x8F, 0xE6, 0x23 } },
	// mtl_c10_dp_hbr3
	{ 810000, 0x10, 0x21, {
		0x34, 0x00, 0x84, 0x01, 0x30, 0x0F, 0x3D, 0x98, 0x01, 0x01,
		0x00, 0x00, 0xF0, 0x00, 0x00, 0x00, 0x84, 0x0F, 0xE5, 0x23 } },
};

#define C10_PLL0_FRACEN			0x10
#define C10_PLL_SSC_FIRST		4		// C10_PLL_SSC_REG_START_IDX
#define C10_PLL_SSC_COUNT		5


//!	intel_c10pll_calc_port_clock(), refclk 38.4 MHz
static uint32
c10_port_clock(const c10_state& state)
{
	uint64 fracQuot = 0, fracRem = 0, fracDen = 1;
	if ((state.pll[0] & C10_PLL0_FRACEN) != 0) {
		fracQuot = (uint64)state.pll[12] << 8 | state.pll[11];
		fracRem = (uint64)state.pll[14] << 8 | state.pll[13];
		fracDen = (uint64)state.pll[10] << 8 | state.pll[9];
	}
	uint64 refclk = 38400;
	uint64 multiplier = (((uint64)(state.pll[3] & 0xf) << 8) | state.pll[2]) / 2
		+ 16;
	uint32 txClockDiv = state.pll[15] & 0x7;
	uint32 hdmiDiv = (state.pll[15] >> 3) & 0x7;

	uint64 remainder = (refclk * fracRem + fracDen / 2) / fracDen;
	uint64 numerator = refclk * ((multiplier << 16) + fracQuot) + remainder;
	uint64 denominator = (uint64)10 << (txClockDiv + 16);
	uint64 clock = (numerator + denominator / 2) / denominator;
	return (uint32)(clock * (hdmiDiv != 0 ? 2 : 1));
}


//	#pragma mark - CDCLK table (intel_cdclk.c, xe3lpd_cdclk_table, 38.4 MHz)


struct cdclk_entry {
	uint32	cdclk;
	uint8	ratio;
	uint16	waveform;
};

static const cdclk_entry kXe3lpdCdclk[] = {
	{ 153600, 16, 0xaaaa }, { 172800, 16, 0xad5a }, { 192000, 16, 0xb6b6 },
	{ 211200, 16, 0xdbb6 }, { 230400, 16, 0xeeee }, { 249600, 16, 0xf7de },
	{ 268800, 16, 0xfefe }, { 288000, 16, 0xfffe }, { 307200, 16, 0xffff },
	{ 326400, 17, 0xffff }, { 345600, 18, 0xffff }, { 364800, 19, 0xffff },
	{ 384000, 20, 0xffff }, { 403200, 21, 0xffff }, { 422400, 22, 0xffff },
	{ 441600, 23, 0xffff }, { 460800, 24, 0xffff }, { 480000, 25, 0xffff },
	{ 499200, 26, 0xffff }, { 518400, 27, 0xffff }, { 537600, 28, 0xffff },
	{ 556800, 29, 0xffff }, { 576000, 30, 0xffff }, { 595200, 31, 0xffff },
	{ 614400, 32, 0xffff }, { 633600, 33, 0xffff }, { 652800, 34, 0xffff },
	{ 672000, 35, 0xffff }, { 691200, 36, 0xffff },
};


static uint32
popcount16(uint16 value)
{
	uint32 count = 0;
	for (; value != 0; value &= value - 1)
		count++;
	return count;
}


//	#pragma mark - plan building


static void
add(xe_bringup_plan& plan, uint8 kind, uint8 stage, uint32 offset,
	uint32 value, const char* name, uint32 compareMask = ALL,
	uint32 expectedDiff = 0, const char* note = NULL)
{
	if (plan.count >= XE_BRINGUP_MAX_STEPS) {
		plan.overflow = true;
		return;
	}
	xe_bringup_step& step = plan.steps[plan.count++];
	step.kind = kind;
	step.stage = stage;
	step.tolerance = 0;
	step.offset = offset;
	step.value = value;
	step.compare_mask = kind == XE_BRINGUP_FINAL ? compareMask : 0;
	step.expected_diff = expectedDiff;
	step.at_least = 0;
	step.name = name;
	step.note = note;
}


static void
add_final(xe_bringup_plan& plan, uint8 stage, uint32 offset, uint32 value,
	const char* name, uint32 compareMask = ALL, uint32 expectedDiff = 0,
	const char* note = NULL)
{
	add(plan, XE_BRINGUP_FINAL, stage, offset, value, name, compareMask,
		expectedDiff, note);
}


static void
add_sequence(xe_bringup_plan& plan, uint8 stage, uint32 offset, uint32 value,
	const char* name)
{
	add(plan, XE_BRINGUP_SEQUENCE, stage, offset, value, name);
}


//!	compute_m_n() with intel_reduce_m_n_ratio()
static void
compute_m_n(uint64 m, uint64 n, uint32 constantN, uint32& retM, uint32& retN)
{
	uint64 resultN = constantN;
	uint64 resultM = m * resultN / n;
	while (resultM > XE_DATA_LINK_M_N_MASK || resultN > XE_DATA_LINK_M_N_MASK) {
		resultM >>= 1;
		resultN >>= 1;
	}
	retM = (uint32)resultM;
	retN = (uint32)resultN;
}


static uint16
max_u16(uint16 a, uint16 b)
{
	return a > b ? a : b;
}


//	#pragma mark - public


const char*
xe_bringup_stage_name(uint32 stage)
{
	static const char* const kNames[XE_STAGE_COUNT] = {
		"CDCLK", "PMDEMAND", "PPS", "PLL/PHY", "transcoder", "link",
		"panel power", "pipe", "plane", "backlight"
	};
	return stage < XE_STAGE_COUNT ? kNames[stage] : "?";
}


bool
xe_bringup_compute(const xe_bringup_input* input, xe_bringup_plan* _plan)
{
	xe_bringup_plan& plan = *_plan;
	memset(&plan, 0, sizeof(plan));
	const xe_bringup_input& in = *input;
	const xe_bringup_timing& t = in.timing;

	if (in.lanes != 1 && in.lanes != 2 && in.lanes != 4) {
		plan.error = "lane count must be 1, 2 or 4";
		return false;
	}
	if (in.bpp != 18 && in.bpp != 24 && in.bpp != 30) {
		plan.error = "pipe bpp must be 18, 24 or 30";
		return false;
	}
	if (in.link_rate > 810000 || t.h_total == 0 || t.v_total == 0
		|| t.pixel_clock == 0) {
		plan.error = "UHBR or incomplete timing: not handled";
		return false;
	}
	if (in.cdclk_reference != 38400) {
		plan.error = "CDCLK table needs a 38.4 MHz reference";
		return false;
	}

	// --- CDCLK: pixel rate / 2 pixels per clock, guardband 100 %
	plan.min_cdclk = (t.pixel_clock * 100 + 2 * 100 - 1) / (2 * 100);
	const cdclk_entry* entry = NULL;
	for (size_t i = 0; i < B_COUNT_OF(kXe3lpdCdclk); i++) {
		if (kXe3lpdCdclk[i].cdclk >= plan.min_cdclk) {
			entry = &kXe3lpdCdclk[i];
			break;
		}
	}
	if (entry == NULL) {
		plan.error = "pixel rate exceeds the CDCLK table";
		return false;
	}
	plan.cdclk = entry->cdclk;
	plan.cdclk_vco = entry->ratio * in.cdclk_reference;
	uint32 squashLength = 16;
	uint32 divider = (plan.cdclk_vco * popcount16(entry->waveform)
		+ plan.cdclk * squashLength / 2) / (plan.cdclk * squashLength);
	uint32 cd2x = divider == 3 ? XE_CDCLK_CD2X_DIV_1_5
		: divider == 4 ? XE_CDCLK_CD2X_DIV_2
		: divider == 8 ? XE_CDCLK_CD2X_DIV_4 : XE_CDCLK_CD2X_DIV_1;
	add_final(plan, XE_STAGE_CDCLK, XE_CDCLK_CTL, cd2x | XE_CDCLK_MDCLK_CDCLK_PLL,
		"CDCLK_CTL");
	add_final(plan, XE_STAGE_CDCLK, XE_CDCLK_SQUASH_CTL,
		entry->waveform == 0xffff ? 0 : XE_CDCLK_SQUASH_ENABLE
			| XE_CDCLK_SQUASH_WINDOW(0xf) | entry->waveform,
		"CDCLK_SQUASH_CTL");
	add_final(plan, XE_STAGE_CDCLK, XE_CDCLK_PLL_ENABLE,
		XE_CDCLK_PLL_ENABLE_BIT | entry->ratio, "CDCLK_PLL_ENABLE", ALL,
		XE_CDCLK_PLL_LOCK, "bit 30 is the PLL lock status");

	// --- PMDEMAND: one pipe, one combo PHY, PLLs = PHYs + CDCLK PLL
	uint32 request0 = (in.active_pipes << XE3_PMDEMAND_PIPES_SHIFT)
		| (1u << XE_PMDEMAND_PHYS_SHIFT);
	uint32 request1 = (((plan.cdclk + 999) / 1000) << XE_PMDEMAND_CDCLK_SHIFT)
		| (((in.link_rate + 999) / 1000) << XE_PMDEMAND_DDICLK_SHIFT)
		| (2u << XE_PMDEMAND_PLLS_SHIFT);
	add_final(plan, XE_STAGE_PMDEMAND, XE_PMDEMAND_REQUEST_0, request0,
		"PMDEMAND_REQUEST_0", ~XE_PMDEMAND_QCLK_GV_BW_MASK, 0,
		"a demand to the power controller: a request at least as high as "
		"this mode needs (pipes 7:4, PHYs 2:0, voltage 14:12) is enough; "
		"the firmware requests a static worst case. QCLK_GV_BW (31:16) needs "
		"the memory QGV table from PCODE and is not compared");
	plan.steps[plan.count - 1].at_least = 0x000070f7;
	add_final(plan, XE_STAGE_PMDEMAND, XE_PMDEMAND_REQUEST_1, request1,
		"PMDEMAND_REQUEST_1", ~(XE_PMDEMAND_REQ_ENABLE | (7u << 4)), 0,
		"at least as high as needed is enough (CDCLK MHz 30:20, DDI clock "
		"MHz 18:8, PLLs 2:0); bit 31 (request) clears when done; bits 6:4 "
		"(scalers) are not used on display 30");
	plan.steps[plan.count - 1].at_least = 0x7ff7ff07;

	// --- PPS: max(current, VBT), else the eDP 1.3 limits; manual
	// backlight delays; power cycle rounded up to 100 ms
	static const xe_pps_delays kSpec = { 2100, 500, 500, 5000, 5100 };
	xe_pps_delays bios;
	memset(&bios, 0, sizeof(bios));
	if (in.have_bios_pps)
		bios = in.bios_pps;
#define FINAL_DELAY(field) \
	(max_u16(bios.field, in.vbt_pps.field) != 0 \
		? max_u16(bios.field, in.vbt_pps.field) : kSpec.field)
	plan.pps.power_up = FINAL_DELAY(power_up);
	plan.pps.power_down = FINAL_DELAY(power_down);
	plan.pps.power_cycle = FINAL_DELAY(power_cycle);
	plan.pps.backlight_on = 1;
	plan.pps.backlight_off = 1;
#undef FINAL_DELAY
	plan.pps.power_cycle = (plan.pps.power_cycle + PPS_UNITS_PER_100MS - 1)
		/ PPS_UNITS_PER_100MS * PPS_UNITS_PER_100MS;
	uint32 cycleField = plan.pps.power_cycle / PPS_UNITS_PER_100MS + 1;
	add_final(plan, XE_STAGE_PPS, XE_PP_ON_DELAYS,
		((uint32)plan.pps.power_up << 16) | plan.pps.backlight_on,
		"PP_ON_DELAYS", ALL, 0x1fff0000,
		"Linux programs max(current, VBT); if the firmware's power-up delay "
		"is shorter than the VBT's, this differs on purpose");
	add_final(plan, XE_STAGE_PPS, XE_PP_OFF_DELAYS,
		((uint32)plan.pps.power_down << 16) | plan.pps.backlight_off,
		"PP_OFF_DELAYS");
	add_sequence(plan, XE_STAGE_PPS, XE_PP_CONTROL,
		(cycleField << XE_PP_CYCLE_DELAY_SHIFT) | XE_PP_CONTROL_FORCE_VDD,
		"PP_CONTROL: cycle delay, force VDD on for AUX");

	// --- C10 PLL / PHY for the link rate (eDP table)
	const c10_state* c10 = NULL;
	for (size_t i = 0; i < B_COUNT_OF(kC10EdpTables); i++) {
		if (kC10EdpTables[i].clock == in.link_rate)
			c10 = &kC10EdpTables[i];
	}
	if (c10 == NULL) {
		plan.error = "no C10 eDP PLL table entry for this link rate";
		return false;
	}
	c10_state pll = *c10;
	if (!in.ssc) {
		// intel_c10pll_update_pll(): SSC registers cleared
		memset(&pll.pll[C10_PLL_SSC_FIRST], 0, C10_PLL_SSC_COUNT);
	}
	plan.c10_port_clock = c10_port_clock(pll);

	uint32 portClock = XE_PORT_FORWARD_CLOCK_UNGATE
		| XE_PORT_CLOCK_SELECT_MAXPCLK
		| (in.ssc ? XE_PORT_SSC_ENABLE_PLLB : 0);
	add_sequence(plan, XE_STAGE_PLL, XE_PORT_CLOCK_CTL_A, portClock,
		"PORT_CLOCK_CTL: clock select, SSC (intel_program_port_clock_ctl)");
	add_sequence(plan, XE_STAGE_PLL, XE_PORT_BUF_CTL2_A, 0,
		"PORT_BUF_CTL2: lane reset, refclk request, power-down state "
		"(intel_cx0_phy_lane_reset, intel_cx0_powerdown_change_sequence)");
	for (int i = 0; i < 20; i++) {
		add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_PLL(i), pll.pll[i],
			"C10 VDR_PLL");
	}
	add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_CMN(0), pll.cmn,
		"C10 VDR_CMN0");
	add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_TX(0), pll.tx,
		"C10 VDR_TX0");
	add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_CUSTOM_WIDTH, 0,
		"C10 custom width 8b/10b (both lanes)");
	plan.symbol_clock = in.link_rate;
		// intel_dp_link_symbol_clock() for 8b/10b
	add_final(plan, XE_STAGE_PLL, XE_DDI_CLK_VALFREQ_A, plan.symbol_clock,
		"DDI_CLK_VALFREQ");
	add_final(plan, XE_STAGE_PLL, XE_PORT_CLOCK_CTL_A,
		portClock | XE_PORT_CLOCK_REFCLK_REQUEST(0)
			| XE_PORT_CLOCK_PLL_REQUEST(0),
		"PORT_CLOCK_CTL", ALL,
		XE_PORT_CLOCK_PLL_ACK(0) | XE_PORT_CLOCK_REFCLK_ACK(0),
		"bits 30/28 are the PLL/refclk acknowledge status; bit 0 is SSC on "
		"PLL B (the input's SSC choice: the firmware runs SSC, Linux follows "
		"the VBT and runs without, as seen on the test machine)");

	// --- transcoder: timings (display >= 13: VBLANK start 0, set context
	// latency 1 on display >= 30), M/N, DDI function, MSA
	uint32 setContextLatency = 1;
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_SET_CONTEXT_LATENCY,
		setContextLatency, "TRANS_SET_CONTEXT_LATENCY", ALL, 0,
		"v7.4 keeps at least 1 on display >= 30 (intel_crtc_set_context_"
		"latency()), as the firmware does; Linux 7.0 wrote 0");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VSYNCSHIFT, 0,
		"TRANS_VSYNCSHIFT");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_HTOTAL,
		((uint32)(t.h_total - 1) << 16) | (t.h_display - 1), "TRANS_HTOTAL");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_HBLANK,
		((uint32)(t.h_total - 1) << 16) | (t.h_display - 1), "TRANS_HBLANK");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_HSYNC,
		((uint32)(t.h_sync_end - 1) << 16) | (t.h_sync_start - 1),
		"TRANS_HSYNC");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VTOTAL,
		((uint32)(t.v_total - 1) << 16) | (t.v_display - 1), "TRANS_VTOTAL",
		ALL, 0,
		"Linux 7.0 wrote vtotal 1 (field 0) on display 30, where the VRR "
		"timing generator sets the frame length; v7.4 and the firmware "
		"write the real vtotal");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VBLANK,
		((uint32)(t.v_total - 1) << 16) | 0, "TRANS_VBLANK", ALL, 0xffff,
		"display >= 13: Linux writes VBLANK start as 0 (the delayed vblank "
		"comes from TRANS_SET_CONTEXT_LATENCY); the firmware writes "
		"vdisplay - 1");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VSYNC,
		((uint32)(t.v_sync_end - 1) << 16) | (t.v_sync_start - 1),
		"TRANS_VSYNC");
	add_final(plan, XE_STAGE_TRANSCODER, XE_PIPE_SRC,
		((uint32)(in.plane_width - 1) << 16) | (in.plane_height - 1),
		"PIPESRC");

	uint64 bppX16 = (uint64)in.bpp * 16;
	uint64 dataM = (t.pixel_clock * bppX16 * 1000000 + 1000000ULL * 16 * 8 - 1)
		/ (1000000ULL * 16 * 8);
	uint64 dataN = (uint64)in.link_rate * 10 * in.lanes * 800000
		/ (1000000ULL * 8);
	compute_m_n(dataM, dataN, 0x8000000, plan.data_m, plan.data_n);
	compute_m_n(t.pixel_clock, plan.symbol_clock, 0x80000, plan.link_m,
		plan.link_n);
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_DATA_M1,
		((64u - 1) << 25) | plan.data_m, "TRANS_DATA_M1 (TU 64)", ALL, 0,
		"the pixel clock is an integer kHz here; the firmware's is finer "
		"(its LINK M/N give 159147.6 kHz, 60.15 Hz, not the EDID's 158750 "
		"kHz, 60.00 Hz, which Linux uses), which moves DATA_M by about 23 "
		"per kHz; up to 32 (about 9 ppm) is accepted");
	plan.steps[plan.count - 1].tolerance = 32;
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_DATA_N1, plan.data_n,
		"TRANS_DATA_N1");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_LINK_M1, plan.link_m,
		"TRANS_LINK_M1");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_LINK_N1, plan.link_n,
		"TRANS_LINK_N1");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_DP_MIN_HBLANK_CTL, 0,
		"DP_MIN_HBLANK_CTL (0 for 8b/10b SST)");

	uint32 bpc = in.bpp == 18 ? XE_TRANS_DDI_BPC_6
		: in.bpp == 30 ? XE_TRANS_DDI_BPC_10 : XE_TRANS_DDI_BPC_8;
	uint32 ddiFunction = XE_TRANS_DDI_FUNC_ENABLE | XE_TRANS_DDI_SELECT_PORT(0)
		| XE_TRANS_DDI_MODE_DP_SST | bpc
		| (t.positive_vsync ? XE_TRANS_DDI_PVSYNC : 0)
		| (t.positive_hsync ? XE_TRANS_DDI_PHSYNC : 0)
		| ((in.lanes - 1) << 1);
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_DDI_FUNC_CTL, ddiFunction,
		"TRANS_DDI_FUNC_CTL");
	// MSA MISC0: synchronous clock, bpc in bits 7:5 (DP specification)
	uint32 msaBpc = in.bpp == 18 ? 0 : in.bpp == 30 ? 2 : 1;
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_MSA_MISC, 1u | (msaBpc << 5),
		"TRANS_MSA_MISC");

	// --- link: DPCD setup, training, DDI buffer (values only; the
	// training itself needs the sink's answers)
	add(plan, XE_BRINGUP_DPCD, XE_STAGE_LINK, 0x600, 1,
		"DPCD SET_POWER = D0");
	add(plan, XE_BRINGUP_DPCD, XE_STAGE_LINK, 0x100, in.link_rate / 27000,
		"DPCD LINK_BW_SET (rate / 0.27 GHz)");
	add(plan, XE_BRINGUP_DPCD, XE_STAGE_LINK, 0x101,
		in.lanes | (in.enhanced_framing ? 0x80 : 0),
		"DPCD LANE_COUNT_SET (bit 7: enhanced framing)");
	add(plan, XE_BRINGUP_DPCD, XE_STAGE_LINK, 0x107, in.ssc ? 0x10 : 0,
		"DPCD DOWNSPREAD_CTRL (bit 4: 0.5 % down-spread)");
	uint32 tpControl = XE_DP_TP_CTL_ENABLE
		| (in.enhanced_framing ? XE_DP_TP_CTL_ENHANCED_FRAME : 0);
	add_sequence(plan, XE_STAGE_LINK, XE_TRANS_DP_TP_CTL,
		tpControl | XE_DP_TP_CTL_TRAIN_PAT1,
		"DP_TP_CTL: training pattern 1 (clock recovery)");
	uint32 portBuffer = ((in.lanes - 1) << 1);
		// XELPDP_PORT_WIDTH(), 10 bit data, no reversal
	add_sequence(plan, XE_STAGE_LINK, XE_PORT_BUF_CTL1_A, portBuffer,
		"PORT_BUF_CTL1: width, 10 bit (mtl_port_buf_ctl_program)");
	add(plan, XE_BRINGUP_PHY, XE_STAGE_LINK, 0, 0,
		"C10 TX signal levels (voltage swing / pre-emphasis requested by "
		"the sink during training)");
	uint32 ddiBuffer = XE_DDI_BUF_CTL_ENABLE | XE_DDI_BUF_D2D_LINK_ENABLE
		| ((in.lanes == 4 ? 3u : in.lanes - 1) << 1);
	add(plan, XE_BRINGUP_DPCD, XE_STAGE_LINK, 0x102, 0x21,
		"DPCD TRAINING_PATTERN_SET TPS1, scrambling off");
	add_sequence(plan, XE_STAGE_LINK, XE_TRANS_DP_TP_CTL,
		tpControl | XE_DP_TP_CTL_TRAIN_PAT2,
		"DP_TP_CTL: training pattern 2/3 (channel equalisation)");
	add(plan, XE_BRINGUP_DPCD, XE_STAGE_LINK, 0x102, 0x00,
		"DPCD TRAINING_PATTERN_SET off");
	add_final(plan, XE_STAGE_LINK, XE_DDI_BUF_CTL_A, ddiBuffer, "DDI_BUF_CTL",
		ALL, XE_DDI_BUF_D2D_LINK_STATE | XE_DDI_BUF_IS_IDLE,
		"bit 28 is the D2D link state, bit 7 the idle status");
	add_final(plan, XE_STAGE_LINK, XE_PORT_BUF_CTL1_A,
		portBuffer | XE_PORT_BUF_SOC_PHY_READY,
		"PORT_BUF_CTL1", XE_PORT_WIDTH_MASK | XE_PORT_DATA_WIDTH_MASK
			| XE_PORT_REVERSAL | XE_PORT_BUF_SOC_PHY_READY, 0,
		"compared: width, data width, reversal, PHY ready; other bits are "
		"PHY status (D2D, power state)");
	add_final(plan, XE_STAGE_LINK, XE_TRANS_DP_TP_CTL,
		tpControl | XE_DP_TP_CTL_TRAIN_NORMAL, "DP_TP_CTL", ALL,
		XE_DP_TP_CTL_ALTERNATE_SR,
		"bit 6 is Alternate SR Enable (eDP alternate scrambler reset, Intel "
		"PRM); the firmware trains the panel with ASSR, Linux never does "
		"(0x80040300 on the test machine). A writer must pick one and set "
		"DPCD EDP_CONFIGURATION_SET (0x10a) bit 0 to match");

	// --- panel power on, VDD off
	uint32 panelControl = (cycleField << XE_PP_CYCLE_DELAY_SHIFT)
		| XE_PP_CONTROL_POWER_ON | XE_PP_CONTROL_RESET;
	add_sequence(plan, XE_STAGE_PANEL_POWER, XE_PP_CONTROL,
		panelControl | XE_PP_CONTROL_FORCE_VDD,
		"PP_CONTROL: panel power on (wait for PP_STATUS on, T1+T3)");
	add_sequence(plan, XE_STAGE_PANEL_POWER, XE_PP_CONTROL, panelControl,
		"PP_CONTROL: VDD force off");

	// --- pipe and plane
	uint32 pipeMisc = (in.bpp == 18 ? XE_PIPE_MISC_BPC_6 | XE_PIPE_MISC_DITHER
			: in.bpp == 30 ? XE_PIPE_MISC_BPC_10 : XE_PIPE_MISC_BPC_8)
		| XE_PIPE_MISC_HDR_PRECISION | XE_PIPE_MISC_ROUNDING_TRUNC;
	add_final(plan, XE_STAGE_PIPE, XE_PIPE_MISC_A, pipeMisc, "PIPE_MISC", ALL,
		XE_PIPE_MISC_HDR_PRECISION | XE_PIPE_MISC_ROUNDING_TRUNC
			| XE_PIPE_MISC_ALLOW_DB_DISABLE,
		"Linux sets bit 23 (HDR mode precision, only HDR-capable planes "
		"active) and bit 8 (pixel rounding truncate); the firmware leaves "
		"both 0. Bit 24 is Allow Double Buffer Update Disable (Intel PRM), "
		"reset default 1, which Linux clears; it only matters with "
		"DOUBLE_BUFFER_CTL, which neither uses. Linux wrote exactly this "
		"value on the test machine");
	add_final(plan, XE_STAGE_PIPE, XE_PS_1A_CTRL, 0, "PS_1A_CTRL (scaler off)");
	add_final(plan, XE_STAGE_PIPE, XE_TRANSCONF, XE_TRANSCONF_ENABLE, "TRANSCONF",
		ALL, XE_TRANSCONF_STATE_ENABLE, "bit 30 is the transcoder state");

	add_final(plan, XE_STAGE_PLANE, XE_PLANE_STRIDE_1, in.plane_stride / 64,
		"PLANE_STRIDE (64 byte units)");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_SIZE_1,
		((uint32)(in.plane_height - 1) << 16) | (in.plane_width - 1),
		"PLANE_SIZE");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_POS_1, 0, "PLANE_POS");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_OFFSET_1, 0, "PLANE_OFFSET");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_CTL_1,
		XE_PLANE_CTL_ENABLE | XE_PLANE_CTL_FORMAT_XRGB8888, "PLANE_CTL", ALL,
		XE_PLANE_CTL_ALLOW_DB_DISABLE,
		"bit 3 is Allow Double Buffer Update Disable (Intel PRM), reset "
		"default 1, which Linux's full write clears (seen on the test "
		"machine); it only matters with DOUBLE_BUFFER_CTL");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_SURF_1, in.plane_surface,
		"PLANE_SURF", ALL, 0xfffff000,
		"our own buffer (own mode, GGTT 0x00800000); in adopt mode the "
		"firmware's surface is scanned out instead");

	// --- backlight: Linux keeps a non-zero firmware PWM period
	uint32 frequency = in.pwm_bios_frequency != 0 ? in.pwm_bios_frequency
		: (in.raw_clock * 1000 + in.pwm_frequency_hz / 2)
			/ in.pwm_frequency_hz;
	add_final(plan, XE_STAGE_BACKLIGHT, XE_BLC_PWM_FREQ1, frequency,
		"BLC_PWM_FREQ1");
	add_final(plan, XE_STAGE_BACKLIGHT, XE_BLC_PWM_DUTY1, in.pwm_duty,
		"BLC_PWM_DUTY1");
	add_final(plan, XE_STAGE_BACKLIGHT, XE_BLC_PWM_CTL1,
		XE_BLC_PWM_ENABLE | (in.pwm_active_low ? XE_BLC_PWM_POLARITY : 0),
		"BLC_PWM_CTL1");
	add_final(plan, XE_STAGE_BACKLIGHT, XE_PP_CONTROL,
		panelControl | XE_PP_CONTROL_BLC_ENABLE, "PP_CONTROL");

	return !plan.overflow;
}
