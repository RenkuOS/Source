/*
 * Copyright 2006 Dave Airlie <airlied@linux.ie>
 * Copyright © 2006-2025 Intel Corporation
 * Copyright 2010 Red Hat, Inc.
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


/*!	The eDP panel bring-up sequence for display version 30, and the HDMI
	bring-up on DDI B / pipe B (xe_bringup_compute_hdmi(), described there),
	computed from a mode description into a plan of register values. Pure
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

//! HDMI TMDS clocks (intel_c10pll_calc_state() takes these before computing
//! other clocks with intel_snps_hdmi_pll_compute_c10pll(), not ported).
static const c10_state kC10HdmiTables[] = {
	// generated by gen_c10_hdmi.py from the pinned Linux v7.4
	// intel_cx0_phy.c mtl_c10_hdmi_tables (45 entries)
	{ 25200, 0x10, 0x01, {
		0x04, 0x00, 0xB2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x01,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x0D, 0x06, 0x8F, 0x84, 0x23 } },
	{ 27000, 0x10, 0x01, {
		0x34, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x01,
		0x00, 0x00, 0x80, 0x00, 0x00, 0x0D, 0x06, 0xCF, 0x84, 0x23 } },
	{ 27027, 0x10, 0x01, {
		0x34, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0xCC, 0x9C, 0xCB, 0xCC, 0x0D, 0x08, 0x8F, 0x84, 0x23 } },
	{ 28320, 0x10, 0x01, {
		0x04, 0x00, 0xCC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x00, 0x00, 0x00, 0x0D, 0x08, 0x8F, 0x84, 0x23 } },
	{ 30240, 0x10, 0x01, {
		0x04, 0x00, 0xDC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x00, 0x00, 0x00, 0x0D, 0x08, 0xCF, 0x84, 0x23 } },
	{ 31500, 0x10, 0x01, {
		0xF4, 0x00, 0x62, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0xA0, 0x00, 0x00, 0x0C, 0x09, 0x8F, 0x84, 0x23 } },
	{ 36000, 0x10, 0x01, {
		0xC4, 0x00, 0x76, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x08, 0x8F, 0x84, 0x23 } },
	{ 40000, 0x10, 0x01, {
		0xB4, 0x00, 0x86, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0x55, 0x55, 0x55, 0x0C, 0x08, 0x8F, 0x84, 0x23 } },
	{ 49500, 0x10, 0x01, {
		0x74, 0x00, 0xAE, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x20, 0x00, 0x00, 0x0C, 0x08, 0xCF, 0x84, 0x23 } },
	{ 50000, 0x10, 0x01, {
		0x74, 0x00, 0xB0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0xAA, 0x2A, 0xA9, 0xAA, 0x0C, 0x08, 0xCF, 0x84, 0x23 } },
	{ 57284, 0x10, 0x01, {
		0x34, 0x00, 0xCE, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x77, 0x57, 0x77, 0x77, 0x0C, 0x08, 0x8F, 0x84, 0x23 } },
	{ 58000, 0x10, 0x01, {
		0x34, 0x00, 0xD0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0xD5, 0x55, 0x55, 0x0C, 0x08, 0xCF, 0x84, 0x23 } },
	{ 65000, 0x10, 0x01, {
		0xF4, 0x00, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0xB5, 0x55, 0x55, 0x0B, 0x09, 0xCF, 0x84, 0x23 } },
	{ 71000, 0x10, 0x01, {
		0xF4, 0x00, 0x72, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0xF5, 0x55, 0x55, 0x0B, 0x08, 0x8F, 0x84, 0x23 } },
	{ 74176, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x44, 0x44, 0x44, 0x44, 0x0B, 0x08, 0x8F, 0x84, 0x23 } },
	{ 74250, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x01,
		0x00, 0x00, 0x58, 0x00, 0x00, 0x0B, 0x06, 0x0F, 0x85, 0x23 } },
	{ 75000, 0x10, 0x01, {
		0xF4, 0x00, 0x7C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x20, 0x00, 0x00, 0x0B, 0x08, 0xCF, 0x84, 0x23 } },
	{ 78750, 0x10, 0x01, {
		0xB4, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x08, 0x00, 0x00, 0x0B, 0x08, 0x8F, 0x84, 0x23 } },
	{ 85500, 0x10, 0x01, {
		0xB4, 0x00, 0x92, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x10, 0x00, 0x00, 0x0B, 0x08, 0xCF, 0x84, 0x23 } },
	{ 88750, 0x10, 0x01, {
		0x74, 0x00, 0x98, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0xAA, 0x72, 0xA9, 0xAA, 0x0B, 0x09, 0xCF, 0x84, 0x23 } },
	{ 106500, 0x10, 0x01, {
		0x34, 0x00, 0xBC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0xF0, 0x00, 0x00, 0x0B, 0x08, 0x8F, 0x84, 0x23 } },
	{ 108000, 0x10, 0x01, {
		0x34, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x80, 0x00, 0x00, 0x0B, 0x08, 0x8F, 0x84, 0x23 } },
	{ 115500, 0x10, 0x01, {
		0x34, 0x00, 0xD0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x50, 0x00, 0x00, 0x0B, 0x08, 0xCF, 0x84, 0x23 } },
	{ 119000, 0x10, 0x01, {
		0x34, 0x00, 0xD6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0xF5, 0x55, 0x55, 0x0B, 0x08, 0xCF, 0x84, 0x23 } },
	{ 135000, 0x10, 0x01, {
		0xF4, 0x00, 0x6C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x50, 0x00, 0x00, 0x0A, 0x09, 0xCF, 0x84, 0x23 } },
	{ 138500, 0x10, 0x01, {
		0xF4, 0x00, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0xAA, 0x22, 0xA9, 0xAA, 0x0A, 0x08, 0x8F, 0x84, 0x23 } },
	{ 147160, 0x10, 0x01, {
		0xF4, 0x00, 0x78, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0xA5, 0x55, 0x55, 0x0A, 0x08, 0x8F, 0x84, 0x23 } },
	{ 148352, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x44, 0x44, 0x44, 0x44, 0x0A, 0x08, 0x8F, 0x84, 0x23 } },
	{ 148500, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x01,
		0x00, 0x00, 0x58, 0x00, 0x00, 0x0A, 0x06, 0x0F, 0x85, 0x23 } },
	{ 154000, 0x10, 0x01, {
		0xB4, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0x35, 0x55, 0x55, 0x0A, 0x08, 0x8F, 0x84, 0x23 } },
	{ 162000, 0x10, 0x01, {
		0xB4, 0x00, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x60, 0x00, 0x00, 0x0A, 0x08, 0x8F, 0x84, 0x23 } },
	{ 167000, 0x10, 0x01, {
		0xB4, 0x00, 0x8C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0xAA, 0xFA, 0xA9, 0xAA, 0x0A, 0x08, 0x8F, 0x84, 0x23 } },
	{ 197802, 0x10, 0x01, {
		0x74, 0x00, 0xAE, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x99, 0x05, 0x98, 0x99, 0x0A, 0x08, 0xCF, 0x84, 0x23 } },
	{ 198000, 0x10, 0x01, {
		0x74, 0x00, 0xAE, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x20, 0x00, 0x00, 0x0A, 0x08, 0xCF, 0x84, 0x23 } },
	{ 209800, 0x10, 0x01, {
		0x34, 0x00, 0xBA, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0x45, 0x55, 0x55, 0x0A, 0x08, 0x8F, 0x84, 0x23 } },
	{ 241500, 0x10, 0x01, {
		0x34, 0x00, 0xDA, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0xC8, 0x00, 0x00, 0x0A, 0x08, 0xCF, 0x84, 0x23 } },
	{ 262750, 0x10, 0x01, {
		0xF4, 0x00, 0x68, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0xAA, 0x6C, 0xA9, 0xAA, 0x09, 0x09, 0xCF, 0x84, 0x23 } },
	{ 268500, 0x10, 0x01, {
		0xF4, 0x00, 0x6A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0xEC, 0x00, 0x00, 0x09, 0x09, 0xCF, 0x84, 0x23 } },
	{ 296703, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x33, 0x44, 0x33, 0x33, 0x09, 0x08, 0x8F, 0x84, 0x23 } },
	{ 297000, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x00, 0x58, 0x00, 0x00, 0x09, 0x08, 0x8F, 0x84, 0x23 } },
	{ 319750, 0x10, 0x01, {
		0xB4, 0x00, 0x86, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0xAA, 0x44, 0xA9, 0xAA, 0x09, 0x08, 0x8F, 0x84, 0x23 } },
	{ 497750, 0x10, 0x01, {
		0x34, 0x00, 0xE2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0x9F, 0x55, 0x55, 0x09, 0x08, 0xCF, 0x84, 0x23 } },
	{ 592000, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x55, 0x15, 0x55, 0x55, 0x08, 0x08, 0x8F, 0x84, 0x23 } },
	{ 593407, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xFF,
		0xFF, 0x3B, 0x44, 0xBA, 0xBB, 0x08, 0x08, 0x8F, 0x84, 0x23 } },
	{ 594000, 0x10, 0x01, {
		0xF4, 0x00, 0x7A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x01,
		0x00, 0x00, 0x58, 0x00, 0x00, 0x08, 0x06, 0x0F, 0x85, 0x23 } },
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


//!	skl_scaler_calc_phase() for RGB (sub = 1, not co-sited).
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


/*!	The lowest CDCLK of the table that is at least plan.min_cdclk, and its
	CDCLK_CTL, squash waveform and PLL ratio (bxt_cdclk_ctl(),
	dg2_cdclk_squash_program(), icl_cdclk_pll_enable()).
*/
static bool
add_cdclk(xe_bringup_plan& plan, uint32 reference)
{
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
	plan.cdclk_vco = entry->ratio * reference;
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
	return true;
}


//	#pragma mark - public


const char*
xe_bringup_stage_name(uint32 stage)
{
	static const char* const kNames[XE_STAGE_COUNT] = {
		"CDCLK", "PMDEMAND", "PPS", "PLL/PHY", "transcoder", "link",
		"panel power", "pipe", "plane", "backlight", "power", "VRR",
		"infoframe", "DBUF", "watermarks"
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
	if (!add_cdclk(plan, in.cdclk_reference))
		return false;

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
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_CLK_SEL_A,
		XE_TRANS_CLK_SEL_PORT(0), "TRANS_CLK_SEL (PHY A)");
		// intel_ddi_enable_transcoder_clock()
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


//	#pragma mark - EDID


/*!	A detailed timing descriptor (EDID layout; the VBT uses the same 18
	bytes). VBT polarity bits follow Linux's struct bdb_edid_dtd (bits 5/6
	of byte 17); EDID files use the EDID definition (bits 2/1).
*/
extern "C" bool
xe_bringup_parse_dtd(const uint8* d, bool vbtLayout, xe_bringup_timing* _t)
{
	xe_bringup_timing& t = *_t;
	uint32 clock = d[0] | (d[1] << 8);
	if (clock == 0)
		return false;
	uint32 hActive = d[2] | ((d[4] >> 4) << 8);
	uint32 hBlank = d[3] | ((d[4] & 0xf) << 8);
	uint32 vActive = d[5] | ((d[7] >> 4) << 8);
	uint32 vBlank = d[6] | ((d[7] & 0xf) << 8);
	uint32 hSyncOffset = d[8] | (((d[11] >> 6) & 3) << 8);
	uint32 hSyncWidth = d[9] | (((d[11] >> 4) & 3) << 8);
	uint32 vSyncOffset = (d[10] >> 4) | (((d[11] >> 2) & 3) << 4);
	uint32 vSyncWidth = (d[10] & 0xf) | ((d[11] & 3) << 4);

	t.pixel_clock = clock * 10;
	t.h_display = hActive;
	t.h_sync_start = hActive + hSyncOffset;
	t.h_sync_end = hActive + hSyncOffset + hSyncWidth;
	t.h_total = hActive + hBlank;
	t.v_display = vActive;
	t.v_sync_start = vActive + vSyncOffset;
	t.v_sync_end = vActive + vSyncOffset + vSyncWidth;
	t.v_total = vActive + vBlank;
	if (vbtLayout) {
		t.positive_vsync = (d[17] & 0x20) != 0;
		t.positive_hsync = (d[17] & 0x40) != 0;
	} else {
		t.positive_vsync = (d[17] & 0x04) != 0;
		t.positive_hsync = (d[17] & 0x02) != 0;
	}
	return true;
}


struct vic_timing {
	uint8	vic;
	uint32	clock;
	uint16	h_display, h_sync_start, h_sync_end, h_total;
	uint16	v_display, v_sync_start, v_sync_end, v_total;
	bool	positive_hsync, positive_vsync;
	uint8	aspect;		//!< 1 4:3, 2 16:9
};

static const vic_timing kVics[] = {
	// generated by gen_vic.py from the pinned Linux v7.4 drm_edid.c
	// edid_cea_modes_1: progressive VICs 1-64 with a 4:3 or 16:9 aspect
	{ 1, 25175, 640, 656, 752, 800, 480, 490, 492, 525, false, false, 1 },
	{ 2, 27000, 720, 736, 798, 858, 480, 489, 495, 525, false, false, 1 },
	{ 3, 27000, 720, 736, 798, 858, 480, 489, 495, 525, false, false, 2 },
	{ 4, 74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, true, true, 2 },
	{ 12, 54000, 2880, 2956, 3204, 3432, 240, 244, 247, 262, false, false, 1 },
	{ 13, 54000, 2880, 2956, 3204, 3432, 240, 244, 247, 262, false, false, 2 },
	{ 14, 54000, 1440, 1472, 1596, 1716, 480, 489, 495, 525, false, false, 1 },
	{ 15, 54000, 1440, 1472, 1596, 1716, 480, 489, 495, 525, false, false, 2 },
	{ 16, 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, true, true, 2 },
	{ 17, 27000, 720, 732, 796, 864, 576, 581, 586, 625, false, false, 1 },
	{ 18, 27000, 720, 732, 796, 864, 576, 581, 586, 625, false, false, 2 },
	{ 19, 74250, 1280, 1720, 1760, 1980, 720, 725, 730, 750, true, true, 2 },
	{ 27, 54000, 2880, 2928, 3180, 3456, 288, 290, 293, 312, false, false, 1 },
	{ 28, 54000, 2880, 2928, 3180, 3456, 288, 290, 293, 312, false, false, 2 },
	{ 29, 54000, 1440, 1464, 1592, 1728, 576, 581, 586, 625, false, false, 1 },
	{ 30, 54000, 1440, 1464, 1592, 1728, 576, 581, 586, 625, false, false, 2 },
	{ 31, 148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, true, true, 2 },
	{ 32, 74250, 1920, 2558, 2602, 2750, 1080, 1084, 1089, 1125, true, true, 2 },
	{ 33, 74250, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, true, true, 2 },
	{ 34, 74250, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, true, true, 2 },
	{ 35, 108000, 2880, 2944, 3192, 3432, 480, 489, 495, 525, false, false, 1 },
	{ 36, 108000, 2880, 2944, 3192, 3432, 480, 489, 495, 525, false, false, 2 },
	{ 37, 108000, 2880, 2928, 3184, 3456, 576, 581, 586, 625, false, false, 1 },
	{ 38, 108000, 2880, 2928, 3184, 3456, 576, 581, 586, 625, false, false, 2 },
	{ 41, 148500, 1280, 1720, 1760, 1980, 720, 725, 730, 750, true, true, 2 },
	{ 42, 54000, 720, 732, 796, 864, 576, 581, 586, 625, false, false, 1 },
	{ 43, 54000, 720, 732, 796, 864, 576, 581, 586, 625, false, false, 2 },
	{ 47, 148500, 1280, 1390, 1430, 1650, 720, 725, 730, 750, true, true, 2 },
	{ 48, 54000, 720, 736, 798, 858, 480, 489, 495, 525, false, false, 1 },
	{ 49, 54000, 720, 736, 798, 858, 480, 489, 495, 525, false, false, 2 },
	{ 52, 108000, 720, 732, 796, 864, 576, 581, 586, 625, false, false, 1 },
	{ 53, 108000, 720, 732, 796, 864, 576, 581, 586, 625, false, false, 2 },
	{ 56, 108000, 720, 736, 798, 858, 480, 489, 495, 525, false, false, 1 },
	{ 57, 108000, 720, 736, 798, 858, 480, 489, 495, 525, false, false, 2 },
	{ 60, 59400, 1280, 3040, 3080, 3300, 720, 725, 730, 750, true, true, 2 },
	{ 61, 74250, 1280, 3700, 3740, 3960, 720, 725, 730, 750, true, true, 2 },
	{ 62, 74250, 1280, 3040, 3080, 3300, 720, 725, 730, 750, true, true, 2 },
	{ 63, 297000, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, true, true, 2 },
	{ 64, 297000, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, true, true, 2 },
};

/*!	The CTA-861 VIC of a timing (drm_match_cea_mode(): the same timing,
	at the VIC's clock or its 1000/1001 variant), the lowest one first.
*/
static const vic_timing*
find_vic(const xe_bringup_timing& t)
{
	for (size_t i = 0; i < B_COUNT_OF(kVics); i++) {
		const vic_timing& v = kVics[i];
		uint32 slow = (uint32)((uint64)v.clock * 1000 / 1001);
		bool clockMatches = t.pixel_clock == v.clock
			|| (t.pixel_clock + 1 >= slow && t.pixel_clock <= slow + 1);
		if (clockMatches && t.h_display == v.h_display
			&& t.h_sync_start == v.h_sync_start
			&& t.h_sync_end == v.h_sync_end && t.h_total == v.h_total
			&& t.v_display == v.v_display && t.v_sync_start == v.v_sync_start
			&& t.v_sync_end == v.v_sync_end && t.v_total == v.v_total
			&& t.positive_hsync == v.positive_hsync
			&& t.positive_vsync == v.positive_vsync)
			return &v;
	}
	return NULL;
}


//! The CTA-861 extension's HDMI vendor block, maximum TMDS clock (HDMI and
//! HDMI Forum vendor blocks) and basic audio flag.
extern "C" void
xe_bringup_parse_cta(const uint8* edid, uint32 length, bool* _hdmi,
	bool* _audio, uint32* _maxTmds)
{
	*_hdmi = *_audio = false;
	*_maxTmds = 0;
	if (length < 256 || edid[126] == 0 || edid[128] != 0x02)
		return;
	const uint8* cta = edid + 128;
	*_audio = (cta[3] & 0x40) != 0;
	uint32 end = cta[2] >= 4 && cta[2] <= 127 ? cta[2] : 4;
	for (uint32 i = 4; i < end;) {
		uint32 tag = cta[i] >> 5, size = cta[i] & 0x1f;
		if (i + 1 + size > end)
			break;
		if (tag == 3 && size >= 3 && cta[i + 1] == 0x03 && cta[i + 2] == 0x0c
			&& cta[i + 3] == 0x00) {
			*_hdmi = true;
			if (size >= 7 && cta[i + 7] != 0 && *_maxTmds == 0)
				*_maxTmds = cta[i + 7] * 5000;
		} else if (tag == 3 && size >= 5 && cta[i + 1] == 0xd8
			&& cta[i + 2] == 0x5d && cta[i + 3] == 0xc4 && cta[i + 5] != 0)
			*_maxTmds = cta[i + 5] * 5000;
		i += 1 + size;
	}
}


extern "C" void
xe_bringup_match_vic(const xe_bringup_timing* timing, uint8* _vic,
	uint8* _aspect)
{
	const vic_timing* vic = find_vic(*timing);
	*_vic = vic != NULL ? vic->vic : 0;
	*_aspect = vic != NULL ? vic->aspect : 0;
}


//	#pragma mark - HDMI on DDI B / pipe B


//!	AVI infoframe (drm_hdmi_avi_infoframe_from_display_mode(),
//!	hdmi_avi_infoframe_pack()): RGB; full range is sent as Q = default,
//!	limited range as Q = 1.
static void
compute_avi(const xe_hdmi_input& in, uint8* avi)
{
	memset(avi, 0, 17);
	avi[0] = 0x82;		// type AVI
	avi[1] = 2;			// version
	avi[2] = 13;		// length
	uint8* pb = avi + 3;
	pb[1] = (0 << 5)	// Y: RGB
		| 0x10			// A0: active format (the picture) present
		| 2;			// S: underscan
	pb[2] = (uint8)(in.picture_aspect << 4) | 8;
		// M: picture aspect from the VIC; R: same as the picture
	pb[3] = in.limited_range ? 1 << 2 : 0;
		// ITC 0, EC 0, Q: Linux sends the default (0) when full range is
		// not the VIC's default and the sink has no QS bit, and limited (1)
		// when it is (drm_hdmi_avi_infoframe_quant_range())
	pb[4] = in.vic;
	uint8 sum = 0;
	for (int i = 0; i < 17; i++)
		sum += avi[i];
	pb[0] = (uint8)(0x100 - sum);
}


/*!	The HDMI enable sequence for DDI B on pipe B and transcoder B, after
	Linux v7.4 (MIT): intel_ddi_pre_enable_hdmi(), intel_ddi_enable_hdmi(),
	intel_cx0pll_enable() with the mtl_c10_hdmi_tables entry,
	intel_ddi_enable_transcoder_func(), intel_set_transcoder_timings(),
	intel_vrr_transcoder_enable() with fixed refresh timings
	(intel_vrr_compute_config(), intel_vrr_compute_guardband() for HDMI,
	trans_vrr_ctl(), trans_vrr_push()), hsw_write_infoframe() (AVI only) and
	the display buffer slices of adlp_allowed_dbufs for pipes A and B.
	Watermarks and the per-plane DDB allocation are not computed (they need
	the latency registers and skl_watermark.c).
*/
bool
xe_bringup_compute_hdmi(const xe_hdmi_input* input, xe_bringup_plan* _plan)
{
	xe_bringup_plan& plan = *_plan;
	memset(&plan, 0, sizeof(plan));
	const xe_hdmi_input& in = *input;
	const xe_bringup_timing& t = in.timing;
	const uint32 trans = XE_TRANS_STRIDE;		// transcoder B
	const uint32 pipe = XE_PIPE_STRIDE;			// pipe B

	if (in.bpc != 8) {
		plan.error = "only 8 bpc is handled";
		return false;
	}
	if (t.h_total == 0 || t.v_total <= t.v_display || t.pixel_clock == 0) {
		plan.error = "incomplete timing";
		return false;
	}
	uint32 tmdsClock = t.pixel_clock;	// 8 bpc RGB
	if (tmdsClock > 340000) {
		plan.error = "TMDS above 340 MHz needs scrambling: not handled";
		return false;
	}
	if (in.cdclk_reference != 38400) {
		plan.error = "CDCLK table needs a 38.4 MHz reference";
		return false;
	}

	// --- pipe B scaler: a source (plane) other than the mode is fitted,
	// aspect kept, centred (clone of the panel); downscaling raises the
	// pipe's pixel rate by the area ratio (ilk_pipe_pixel_rate())
	bool scale = in.plane_width != t.h_display || in.plane_height != t.v_display;
	uint32 windowX = 0, windowY = 0, windowWidth = t.h_display,
		windowHeight = t.v_display;
	plan.pipe_pixel_rate = t.pixel_clock;
	if (scale) {
		uint64 wide = (uint64)in.plane_width * t.v_display;
		uint64 tall = (uint64)in.plane_height * t.h_display;
		if (wide > tall)
			windowHeight = (uint32)(tall / in.plane_width);
		else if (wide < tall)
			windowWidth = (uint32)(wide / in.plane_height);
		windowWidth &= ~1u;
		windowHeight &= ~1u;
		windowX = (t.h_display - windowWidth) / 2;
		windowY = (t.v_display - windowHeight) / 2;
		uint32 hscale = (uint32)(((uint64)in.plane_width << 16) / windowWidth);
		uint32 vscale = (uint32)(((uint64)in.plane_height << 16)
			/ windowHeight);
		if (windowWidth < 8 || windowHeight < 8 || hscale >= 3 << 16
			|| vscale >= 3 << 16 || in.plane_width > 4096) {
			plan.error = "the source cannot be scaled to the mode";
			return false;
		}
		plan.scaler_window_x = windowX;
		plan.scaler_window_y = windowY;
		plan.scaler_window_width = windowWidth;
		plan.scaler_window_height = windowHeight;
		plan.scaler_hphase = scaler_phase(hscale);
		plan.scaler_vphase = scaler_phase(vscale);
		if (in.plane_width > windowWidth || in.plane_height > windowHeight) {
			plan.pipe_pixel_rate = (uint32)((uint64)t.pixel_clock
				* in.plane_width * in.plane_height
				/ ((uint64)windowWidth * windowHeight));
		}
	}

	// --- CDCLK: both pipes' pixel rates at 2 pixels per clock; HDMI audio
	// needs at least twice the 96 MHz BCLK (intel_audio_min_cdclk())
	uint32 pixelRate = plan.pipe_pixel_rate > in.other_pixel_clock
		? plan.pipe_pixel_rate : in.other_pixel_clock;
	plan.min_cdclk = (pixelRate + 1) / 2;
	if (in.audio && plan.min_cdclk < 2 * 96000)
		plan.min_cdclk = 2 * 96000;
	if (!add_cdclk(plan, in.cdclk_reference))
		return false;
	plan.steps[0].note = in.audio ? NULL
		: "CDCLK without HDMI audio; with audio Linux needs 2 x 96 MHz BCLK "
			"= 192 MHz (intel_audio_min_cdclk()), as on the test machine";
	plan.steps[1].note = plan.steps[0].note;

	// --- PMDEMAND: both pipes, both PHYs, PLLs = PHYs + CDCLK PLL
	uint32 pipes = in.other_pixel_clock != 0 ? 2 : 1;
	uint32 ddiClock = tmdsClock > in.other_port_clock
		? tmdsClock : in.other_port_clock;
	uint32 request0 = (pipes << XE3_PMDEMAND_PIPES_SHIFT)
		| (pipes << XE_PMDEMAND_PHYS_SHIFT);
	uint32 request1 = (((plan.cdclk + 999) / 1000) << XE_PMDEMAND_CDCLK_SHIFT)
		| (((ddiClock + 999) / 1000) << XE_PMDEMAND_DDICLK_SHIFT)
		| ((pipes + 1) << XE_PMDEMAND_PLLS_SHIFT);
	add_final(plan, XE_STAGE_PMDEMAND, XE_PMDEMAND_REQUEST_0, request0,
		"PMDEMAND_REQUEST_0", ~XE_PMDEMAND_QCLK_GV_BW_MASK, 0,
		"at least as high as needed is enough (pipes 7:4, PHYs 2:0); "
		"QCLK_GV_BW (31:16) needs the QGV table from PCODE, not compared");
	plan.steps[plan.count - 1].at_least = 0x000070f7;
	add_final(plan, XE_STAGE_PMDEMAND, XE_PMDEMAND_REQUEST_1, request1,
		"PMDEMAND_REQUEST_1", ~(XE_PMDEMAND_REQ_ENABLE | (7u << 4)), 0,
		"at least as high as needed is enough (CDCLK MHz 30:20, DDI clock "
		"MHz 18:8, PLLs 2:0)");
	plan.steps[plan.count - 1].at_least = 0x7ff7ff07;

	// --- power: PW_B for pipe B. The PHY's message bus needs DC states
	// off only (intel_cx0_phy_transaction_begin()); DDI B's I/O has no
	// power well on WCL (wcl_power_wells) and PICA power is for the TC ports
	uint32 wellB = XE_PWR_WELL_CTL_REQ(XE_PW_IDX_PW_B)
		| XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_B);
	add_sequence(plan, XE_STAGE_POWER, XE_PWR_WELL_CTL2,
		XE_PWR_WELL_CTL_REQ(XE_PW_IDX_PW_B),
		"PWR_WELL_CTL2: request PW_B (read-modify-write), wait for state");
	add_final(plan, XE_STAGE_POWER, XE_PWR_WELL_CTL2, wellB,
		"PWR_WELL_CTL2 PW_B request/state", wellB);

	// --- C10 PLL for the TMDS clock (HDMI table)
	const c10_state* c10 = NULL;
	for (size_t i = 0; i < B_COUNT_OF(kC10HdmiTables); i++) {
		if (kC10HdmiTables[i].clock == tmdsClock)
			c10 = &kC10HdmiTables[i];
	}
	if (c10 == NULL) {
		plan.error = "no C10 HDMI table entry for this TMDS clock (Linux "
			"computes it; intel_snps_hdmi_pll.c is not ported)";
		return false;
	}
	plan.c10_port_clock = c10_port_clock(*c10);
	plan.symbol_clock = tmdsClock;

	uint32 portClock = XE_PORT_FORWARD_CLOCK_UNGATE
		| XE_PORT_CLOCK_SELECT_MAXPCLK;
		// HDMI TMDS: no SSC, MAXPCLK (intel_program_port_clock_ctl())
	add_sequence(plan, XE_STAGE_PLL, XE_PORT_CLOCK_CTL_B, portClock,
		"PORT_CLOCK_CTL_B: clock select (intel_program_port_clock_ctl)");
	add_sequence(plan, XE_STAGE_PLL, XE_PORT_BUF_CTL2_B, 0,
		"PORT_BUF_CTL2_B: lane reset, refclk request, power-down state");
	for (int i = 0; i < 20; i++) {
		add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_PLL(i), c10->pll[i],
			"C10 B VDR_PLL");
	}
	add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_CMN(0), c10->cmn,
		"C10 B VDR_CMN0");
	add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_TX(0), c10->tx,
		"C10 B VDR_TX0");
	add(plan, XE_BRINGUP_PHY, XE_STAGE_PLL, XE_C10_VDR_CUSTOM_WIDTH, 0,
		"C10 B custom width 8b/10b (both lanes)");
	add_final(plan, XE_STAGE_PLL, XE_DDI_CLK_VALFREQ_B, tmdsClock,
		"DDI_CLK_VALFREQ_B");
	add_final(plan, XE_STAGE_PLL, XE_PORT_CLOCK_CTL_B,
		portClock | XE_PORT_CLOCK_REFCLK_REQUEST(0)
			| XE_PORT_CLOCK_PLL_REQUEST(0),
		"PORT_CLOCK_CTL_B", ALL,
		XE_PORT_CLOCK_PLL_ACK(0) | XE_PORT_CLOCK_REFCLK_ACK(0),
		"bits 30/28 are the PLL/refclk acknowledge status");

	// --- DDI B: 4 lanes, 10 bit; TX levels: display >= 14 ignores the VBT's
	// HDMI level shifter and takes the last mtl_c10_trans_dp14 entry
	uint32 portBuffer = 3u << 1;	// XELPDP_PORT_WIDTH(4)
	add_sequence(plan, XE_STAGE_LINK, XE_PORT_BUF_CTL1_B, portBuffer,
		"PORT_BUF_CTL1_B: width x4, 10 bit (mtl_port_buf_ctl_program)");
	add(plan, XE_BRINGUP_PHY, XE_STAGE_LINK, 0, 62,
		"C10 B TX levels: vswing 62, pre 0, post 0 (dp14 preset 9)");
	add_final(plan, XE_STAGE_LINK, XE_DDI_BUF_CTL_B,
		XE_DDI_BUF_CTL_ENABLE | XE_DDI_BUF_D2D_LINK_ENABLE | (3u << 1),
		"DDI_BUF_CTL_B", ALL, XE_DDI_BUF_D2D_LINK_STATE | XE_DDI_BUF_IS_IDLE,
		"bit 28 is the D2D link state, bit 7 the idle status");
	add_final(plan, XE_STAGE_LINK, XE_PORT_BUF_CTL1_B,
		portBuffer | XE_PORT_BUF_SOC_PHY_READY, "PORT_BUF_CTL1_B",
		XE_PORT_WIDTH_MASK | XE_PORT_DATA_WIDTH_MASK | XE_PORT_REVERSAL
			| XE_PORT_BUF_SOC_PHY_READY, 0,
		"compared: width, data width, reversal, PHY ready; other bits are "
		"PHY status");

	// --- transcoder B timings (display >= 13: VBLANK start unused, written
	// as 0; set context latency at least 1 on display >= 30)
	uint32 setContextLatency = 1;
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_SET_CONTEXT_LATENCY + trans,
		setContextLatency, "TRANS_SET_CONTEXT_LATENCY_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VSYNCSHIFT + trans, 0,
		"TRANS_VSYNCSHIFT_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_HTOTAL + trans,
		((uint32)(t.h_total - 1) << 16) | (t.h_display - 1), "TRANS_HTOTAL_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_HBLANK + trans,
		((uint32)(t.h_total - 1) << 16) | (t.h_display - 1), "TRANS_HBLANK_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_HSYNC + trans,
		((uint32)(t.h_sync_end - 1) << 16) | (t.h_sync_start - 1),
		"TRANS_HSYNC_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VTOTAL + trans,
		((uint32)(t.v_total - 1) << 16) | (t.v_display - 1), "TRANS_VTOTAL_B",
		ALL, 0,
		"Linux 7.0 wrote vtotal 1 (field 0); v7.4 writes the real vtotal. "
		"The VRR timing generator sets the frame length either way");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VBLANK + trans,
		((uint32)(t.v_total - 1) << 16), "TRANS_VBLANK_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_VSYNC + trans,
		((uint32)(t.v_sync_end - 1) << 16) | (t.v_sync_start - 1),
		"TRANS_VSYNC_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_PIPE_SRC + trans,
		((uint32)(in.plane_width - 1) << 16) | (in.plane_height - 1),
		"PIPESRC_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_DP_MIN_HBLANK_CTL + trans, 0,
		"DP_MIN_HBLANK_CTL_B (0 for HDMI)");
	uint32 ddiFunction = XE_TRANS_DDI_FUNC_ENABLE | XE_TRANS_DDI_SELECT_PORT(1)
		| (in.hdmi_sink ? XE_TRANS_DDI_MODE_HDMI : (1u << 24))
		| XE_TRANS_DDI_BPC_8
		| (t.positive_vsync ? XE_TRANS_DDI_PVSYNC : 0)
		| (t.positive_hsync ? XE_TRANS_DDI_PHSYNC : 0)
		| (3u << 1);
		// HDMI (or DVI without an HDMI VSDB), 4 lanes, no scrambling
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_CLK_SEL_A + 4,
		XE_TRANS_CLK_SEL_PORT(1), "TRANS_CLK_SEL_B (PHY B)");
		// intel_ddi_enable_transcoder_clock()
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_DDI_FUNC_CTL + trans,
		ddiFunction, "TRANS_DDI_FUNC_CTL_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_DDI_FUNC_CTL2 + trans, 0,
		"TRANS_DDI_FUNC_CTL2_B");
	add_final(plan, XE_STAGE_TRANSCODER, XE_TRANS_MULT + trans, 0,
		"TRANS_MULT_B (pixel multiplier 1)");
	add_final(plan, XE_STAGE_TRANSCODER, XE_CHICKEN_TRANS_A + 4, 0,
		"CHICKEN_TRANS_B (frame start delay 1, no DSC EOL workaround)",
		XE_CHICKEN_FRAME_START_DELAY_MASK | XE_CHICKEN_DSC_INSERT_SF_AT_EOL);
		// hsw_set_frame_start_delay(), intel_enable_transcoder()

	// --- VRR timing generator, fixed refresh: vmin = vmax = flipline =
	// vtotal; HDMI guardband = vtotal - vdisplay, capped by the set context
	// latency (intel_vrr_max_vblank_guardband())
	plan.vrr_guardband = t.v_total - t.v_display - setContextLatency;
	add_final(plan, XE_STAGE_VRR, XE_TRANS_VRR_VMIN + trans, t.v_total - 1u,
		"TRANS_VRR_VMIN_B");
	add_final(plan, XE_STAGE_VRR, XE_TRANS_VRR_VMAX + trans, t.v_total - 1u,
		"TRANS_VRR_VMAX_B");
	add_final(plan, XE_STAGE_VRR, XE_TRANS_VRR_FLIPLINE + trans,
		t.v_total - 1u, "TRANS_VRR_FLIPLINE_B");
	add_final(plan, XE_STAGE_VRR, XE_TRANS_VRR_VSYNC + trans,
		((uint32)(t.v_total - t.v_sync_end) << XE_VRR_VSYNC_END_SHIFT)
			| (uint32)(t.v_total - t.v_sync_start),
		"TRANS_VRR_VSYNC_B (adaptive-sync SDP position)");
	add_final(plan, XE_STAGE_VRR, XE_TRANS_PUSH + trans,
		XE_TRANS_PUSH_EN | XE_TRANS_PUSH_PSR_PR_EN, "TRANS_PUSH_B");
	add_final(plan, XE_STAGE_VRR, XE_TRANS_VRR_CTL + trans,
		XE_VRR_CTL_ENABLE | XE_VRR_CTL_FLIP_LINE_EN | plan.vrr_guardband,
		"TRANS_VRR_CTL_B", ALL, 1u << 26,
		"bit 26 is not defined in Linux v7.4 (reserved in Intel's DG1 "
		"reference); written as 0, as Linux writes it, it reads back 1 "
		"while the timing generator runs (seen on the test machine)");

	// --- infoframes: AVI only (Linux also sends GCP and SPD)
	if (in.hdmi_sink) {
		compute_avi(in, plan.avi);
		const uint8* avi = plan.avi;
		uint32 data[XE_VIDEO_DIP_DATA_DWORDS];
		memset(data, 0, sizeof(data));
		// hsw_write_infoframe(): header, a zero byte, then PB0..PB13
		data[0] = avi[0] | (avi[1] << 8) | (avi[2] << 16);
		for (int i = 0; i < 14; i++)
			data[1 + i / 4] |= (uint32)avi[3 + i] << ((i % 4) * 8);
		for (uint32 i = 0; i < XE_VIDEO_DIP_DATA_DWORDS; i++) {
			add_final(plan, XE_STAGE_INFOFRAME,
				XE_VIDEO_DIP_AVI_DATA + trans + i * 4, data[i],
				"VIDEO_DIP_AVI_DATA_B", ALL, 0,
				i == 1 ? "PB3 bits 3:2 = Q: Linux sends limited range (Q = 1, "
					"with the pipe CSC compressing to 16-235) for CE modes; "
					"full range is sent as Q = 0 (default) without CSC; PB0 is "
					"the checksum" : NULL);
		}
	}
	add_final(plan, XE_STAGE_INFOFRAME, XE_VIDEO_DIP_CTL + trans,
		in.hdmi_sink ? XE_VIDEO_DIP_ENABLE_AVI : 0, "VIDEO_DIP_CTL_B", ALL,
		XE_VIDEO_DIP_ENABLE_GCP | XE_VIDEO_DIP_ENABLE_SPD,
		"Linux also sends GCP (bit 16) and SPD (bit 0)");

	// --- pipe B and plane 1 B; no CSC (full range)
	add_final(plan, XE_STAGE_PIPE, XE_PIPE_MISC_A + pipe,
		XE_PIPE_MISC_BPC_8 | XE_PIPE_MISC_HDR_PRECISION
			| XE_PIPE_MISC_ROUNDING_TRUNC, "PIPE_MISC_B");
	if (scale) {
		// skl_pfit_enable(): enabled, bound to the pipe, normal mode,
		// medium filter; the window is written last
		add_final(plan, XE_STAGE_PIPE, XE_PS_1B_CTRL, XE_PS_SCALER_EN,
			"PS_1B_CTRL (scaler on)");
		add_final(plan, XE_STAGE_PIPE, XE_PS_VPHASE(XE_PS_1B_CTRL),
			plan.scaler_vphase, "PS_1B_VPHASE");
		add_final(plan, XE_STAGE_PIPE, XE_PS_HPHASE(XE_PS_1B_CTRL),
			plan.scaler_hphase, "PS_1B_HPHASE");
		add_final(plan, XE_STAGE_PIPE, XE_PS_WIN_POS(XE_PS_1B_CTRL),
			(windowX << 16) | windowY, "PS_1B_WIN_POS");
		add_final(plan, XE_STAGE_PIPE, XE_PS_WIN_SZ(XE_PS_1B_CTRL),
			(windowWidth << 16) | windowHeight, "PS_1B_WIN_SZ");
	} else {
		add_final(plan, XE_STAGE_PIPE, XE_PS_1B_CTRL, 0,
			"PS_1B_CTRL (scaler off)");
	}
	add_final(plan, XE_STAGE_PIPE, XE_GAMMA_MODE_A + XE_GAMMA_MODE_STRIDE, 0,
		"GAMMA_MODE_B (no pipe gamma)");
		// icl_gamma_mode() without LUTs
	// skl_linetime_wm(): line time in 1/8 us at the pipe pixel rate
	uint32 linetime = (uint32)(((uint64)t.h_total * 1000 * 8
		+ plan.pipe_pixel_rate - 1) / plan.pipe_pixel_rate);
	if (linetime > 0x1ff)
		linetime = 0x1ff;
	add_final(plan, XE_STAGE_PIPE, XE_WM_LINETIME_A + 4, linetime,
		"WM_LINETIME_B (1/8 us)");
	add_final(plan, XE_STAGE_PIPE, XE_PIPE_CHICKEN_A + pipe,
		XE_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU | XE_PER_PIXEL_ALPHA_BYPASS_EN,
		"PIPE_CHICKEN_B (bits set by read-modify-write)",
		XE_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU | XE_PER_PIXEL_ALPHA_BYPASS_EN);
		// icl_set_pipe_chicken(); no underrun-recovery bit on display 30
	add_final(plan, XE_STAGE_PIPE, XE_PIPE_MBUS_DBOX_CTL_A + pipe,
		XE_MBUS_DBOX_I_CREDIT(2) | XE_MBUS_DBOX_B2B_MAX(16)
			| XE_MBUS_DBOX_B2B_DELAY(1) | XE_MBUS_DBOX_REGULATE_B2B
			| XE_MBUS_DBOX_A_CREDIT(8) | XE_MBUS_DBOX_B_CREDIT(0xa),
		"PIPE_MBUS_DBOX_CTL_B", ALL, 0xb0000000u,
		"bits 31, 29 and 28 are not defined in Linux v7.4; written as 0, as "
		"Linux writes them, they read back 1 (seen on the test machine)");
		// pipe_mbus_dbox_ctl() for display >= 14, MBUS not joined
	if (in.limited_range) {
		add(plan, XE_BRINGUP_SEQUENCE, XE_STAGE_PIPE,
			XE_PIPE_CSC_MODE_A + XE_PIPE_CSC_STRIDE, 0,
			"PIPE_CSC_B: limited range needs the pipe CSC (intel_color.c), "
			"not planned");
	} else {
		add_final(plan, XE_STAGE_PIPE, XE_PIPE_CSC_MODE_A + XE_PIPE_CSC_STRIDE,
			0, "PIPE_CSC_MODE_B (no CSC: full range)");
	}
	add_final(plan, XE_STAGE_PIPE, XE_TRANSCONF + pipe, XE_TRANSCONF_ENABLE,
		"TRANSCONF_B", ALL, XE_TRANSCONF_STATE_ENABLE,
		"bit 30 is the transcoder state");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_STRIDE_1 + pipe,
		in.plane_stride / 64, "PLANE_STRIDE_B (64 byte units)");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_SIZE_1 + pipe,
		((uint32)(in.plane_height - 1) << 16) | (in.plane_width - 1),
		"PLANE_SIZE_B");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_POS_1 + pipe, 0, "PLANE_POS_B");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_OFFSET_1 + pipe, in.plane_x,
		"PLANE_OFFSET_B (first column)", ALL, ALL,
		"Linux moves PLANE_SURF up by whole 4 KiB pages and keeps the rest "
		"of the column offset here; the plan keeps the surface and puts the "
		"whole column offset here");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_KEYVAL_1 + pipe, 0,
		"PLANE_KEYVAL_B");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_KEYMSK_1 + pipe, 0,
		"PLANE_KEYMSK_B");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_KEYMAX_1 + pipe, 0,
		"PLANE_KEYMAX_B");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_COLOR_CTL_1 + pipe,
		XE_PLANE_COLOR_GAMMA_DISABLE, "PLANE_COLOR_CTL_B");
		// glk_plane_color_ctl(): RGB, no plane gamma, CSC or alpha
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_CTL_1 + pipe,
		XE_PLANE_CTL_ENABLE | XE_PLANE_CTL_FORMAT_XRGB8888, "PLANE_CTL_B");
	add_final(plan, XE_STAGE_PLANE, XE_PLANE_SURF_1 + pipe, in.plane_surface,
		"PLANE_SURF_B", ALL, ALL,
		"the buffer's GGTT address is policy (and Linux's includes the "
		"column offset)");

	// --- display buffer: pipe A on slices 1+2, pipe B on 3+4, MBUS not
	// joined (adlp_allowed_dbufs, mbus 2x2 hashing); tracker service 8
	static const uint32 kSlices[] = {
		XE_DBUF_CTL_S1, XE_DBUF_CTL_S2, XE_DBUF_CTL_S3, XE_DBUF_CTL_S4
	};
	for (size_t i = 0; i < B_COUNT_OF(kSlices); i++) {
		add_final(plan, XE_STAGE_DBUF, kSlices[i],
			XE_DBUF_POWER_REQUEST | XE_DBUF_POWER_STATE | (8u << 19),
			"DBUF_CTL (power, tracker state service 8)", 0xc0f80000u);
	}
	add_final(plan, XE_STAGE_DBUF, XE_MBUS_CTL, 0,
		"MBUS_CTL (not joined, 2x2 hashing)",
		XE_MBUS_JOIN | XE_MBUS_HASHING_MODE_1x4);

	return !plan.overflow;
}


//	#pragma mark - watermarks and display buffer (pipes A and B)


#define WM_BLOCK_SIZE		512		// bytes per DDB block (not Yf, cpp 4)
#define WM_CPP				4		// XRGB8888
#define WM_CURSOR_WIDTH		256		// mode_config.cursor_width
#define WM_MAX_LINES		255		// display >= 13
#define WM_REJECTED			0xffff
#define DBUF_SIZE			4096	// XE_LPDP_FEATURES: 4 slices
#define DBUF_SLICE_SIZE		(DBUF_SIZE / 4)
#define PLANE_WM_ENABLE		(1u << 31)
#define PLANE_WM_AUTO_MIN	(1u << 29)
#define PLANE_AUTO_MIN_DBUF	(1u << 31)


struct wm_level {
	bool	enable;
	bool	auto_min;
	uint32	blocks;
	uint32	lines;
	uint32	min_ddb;	//!< WM_REJECTED if the level cannot be used
};

struct wm_params {
	uint32	pixel_rate;		//!< kHz
	uint32	h_total;
	uint32	bytes_per_line;
	uint32	blocks_per_line;	//!< linear: whole blocks, + 1
	uint32	linetime_us;
};


static uint64
div_round_up(uint64 value, uint64 divisor)
{
	return (value + divisor - 1) / divisor;
}


//! skl_compute_wm_params() for a linear plane of \a width pixels.
static wm_params
compute_wm_params(uint32 pixelRate, uint32 hTotal, uint32 width)
{
	wm_params p;
	p.pixel_rate = pixelRate;
	p.h_total = hTotal;
	p.bytes_per_line = width * WM_CPP;
	p.blocks_per_line
		= (uint32)div_round_up(p.bytes_per_line, WM_BLOCK_SIZE) + 1;
	p.linetime_us = (uint32)div_round_up((uint64)hTotal * 1000, pixelRate);
	return p;
}


/*!	skl_compute_plane_wm() for display version 30 (16.16 fixed point as
	there: method 1 bytes over the latency, method 2 whole lines).
*/
static void
compute_wm_level(const wm_params& p, uint32 latency, bool autoMin,
	const wm_level& previous, wm_level& result)
{
	memset(&result, 0, sizeof(result));
	if (latency == 0) {
		result.min_ddb = WM_REJECTED;
		return;
	}
	uint64 method1 = div_round_up((uint64)latency * p.pixel_rate * WM_CPP
		<< 16, 1000 * WM_BLOCK_SIZE) + (1 << 16);
	uint64 method2 = div_round_up((uint64)latency * p.pixel_rate,
		(uint64)p.h_total * 1000) * ((uint64)p.blocks_per_line << 16);
	uint64 selected;
	if (WM_CPP * p.h_total / WM_BLOCK_SIZE < 1
		&& p.bytes_per_line / WM_BLOCK_SIZE < 1)
		selected = method2;
	else if (latency >= p.linetime_us)
		selected = method2;
	else
		selected = method1;

	uint32 blocks = (uint32)div_round_up(selected, 1 << 16);
	if (blocks < p.blocks_per_line)
		blocks = p.blocks_per_line;
	uint32 lines = (uint32)div_round_up(selected,
		(uint64)p.blocks_per_line << 16);
	if (blocks < previous.blocks)
		blocks = previous.blocks;
	if (lines < previous.lines)
		lines = previous.lines;
	uint32 minDdb = blocks + (blocks + 9) / 10;
	if (lines > WM_MAX_LINES) {
		result.min_ddb = WM_REJECTED;
		return;
	}
	result.enable = true;
	result.auto_min = autoMin;
	result.blocks = blocks;
	result.lines = lines;
	result.min_ddb = (minDdb > blocks ? minDdb : blocks) + 1;
}


//! skl_compute_transition_wm() with IPC enabled, display >= 11.
static void
compute_transition_wm(const wm_level& wm0, wm_level& result)
{
	memset(&result, 0, sizeof(result));
	if (!wm0.enable)
		return;
	uint32 blocks = (wm0.blocks - 1) + 4 + 10 + 1;
		// trans_min 4, trans_amount 10
	result.enable = true;
	result.blocks = blocks;
	result.min_ddb = wm0.min_ddb > blocks + 1 ? wm0.min_ddb : blocks + 1;
}


static uint32
wm_register(const wm_level& level)
{
	if (!level.enable && level.blocks == 0 && level.lines == 0)
		return 0;
	return (level.enable ? PLANE_WM_ENABLE : 0)
		| (level.auto_min ? PLANE_WM_AUTO_MIN : 0)
		| ((level.lines & 0x1fff) << 14) | (level.blocks & 0x1fff);
}


//! skl_check_wm_level(): a level whose blocks do not fit is cleared.
static void
check_wm_level(wm_level& level, uint32 ddbSize)
{
	if (level.min_ddb > ddbSize)
		memset(&level, 0, sizeof(level));
}


/*!	Watermarks and DDB allocation for plane 1 (and the cursor's reserved
	blocks) of pipes A and B, after Linux v7.4 skl_watermark.c:
	skl_setup_wm_latency() (WaWmMemoryReadLatency: +6 us when level 0
	reads 0), skl_compute_wm_params(), skl_compute_plane_wm(),
	skl_compute_transition_wm(), tgl_compute_sagv_wm(),
	skl_cursor_allocation(), the slice choice of adlp_allowed_dbufs,
	skl_crtc_allocate_ddb() and skl_crtc_allocate_plane_ddb(); register
	values as skl_write_plane_wm() and xe3_plane_min_ddb_reg_val(). Not
	ported: skl_wm_check_vblank() (it disables levels whose prefill does
	not fit the vblank) and MBUS joining for a single pipe.
*/
bool
xe_bringup_compute_watermarks(const xe_wm_input* input, xe_bringup_plan* _plan)
{
	xe_bringup_plan& plan = *_plan;
	memset(&plan, 0, sizeof(plan));
	const xe_wm_input& in = *input;

	if (!in.pipes[0].active || !in.pipes[1].active) {
		plan.error = "watermarks are planned for pipes A and B together";
		return false;
	}

	// skl_setup_wm_latency(): sanitize, monotonic, read latency
	uint16* latency = plan.wm_latency;
	memcpy(latency, in.latency, sizeof(plan.wm_latency));
	int level = 1;
	while (level < XE_WM_LEVELS && latency[level] != 0)
		level++;
	for (level++; level < XE_WM_LEVELS; level++)
		latency[level] = 0;
	for (level = 1; level < XE_WM_LEVELS && latency[level] != 0; level++) {
		if (latency[level] < latency[level - 1])
			latency[level] = latency[level - 1];
	}
	if (latency[0] == 0) {
		latency[0] += 6;
		for (level = 1; level < XE_WM_LEVELS && latency[level] != 0; level++)
			latency[level] += 6;
	}

	for (int pipe = 0; pipe < 2; pipe++) {
		const xe_wm_pipe& p = in.pipes[pipe];
		uint32 base = pipe * XE_PIPE_STRIDE;
		if (p.pixel_clock == 0 || p.h_total == 0 || p.plane_width == 0) {
			plan.error = "incomplete pipe description";
			return false;
		}

		// plane 1 levels, transition and SAGV watermarks
		wm_params params = compute_wm_params(p.pixel_clock, p.h_total,
			p.plane_width);
		wm_level levels[XE_WM_LEVELS];
		memset(levels, 0, sizeof(levels));
		for (level = 0; level < XE_WM_LEVELS; level++) {
			wm_level previous = levels[level > 0 ? level - 1 : 0];
			compute_wm_level(params, latency[level], level == 0, previous,
				levels[level]);
		}
		wm_level trans, sagv, sagvTrans;
		compute_transition_wm(levels[0], trans);
		compute_wm_level(params, in.sagv_block_time != 0
			? in.sagv_block_time + latency[0] : 0, true, levels[0], sagv);
		compute_transition_wm(sagv, sagvTrans);

		// cursor: fixed reservation from a 256 pixel ARGB cursor
		wm_params cursorParams = compute_wm_params(p.pixel_clock, p.h_total,
			WM_CURSOR_WIDTH);
		wm_level cursor;
		memset(&cursor, 0, sizeof(cursor));
		uint32 cursorBlocks = 0;
		for (level = 0; level < XE_WM_LEVELS; level++) {
			wm_level previous = cursor;
			compute_wm_level(cursorParams, latency[level], false, previous,
				cursor);
			if (cursor.min_ddb == WM_REJECTED)
				break;
			cursorBlocks = cursor.min_ddb;
		}
		if (cursorBlocks < 8)
			cursorBlocks = 8;		// two active pipes
		plan.cursor_blocks[pipe] = cursorBlocks;

		// pipe A on slices 1+2, pipe B on 3+4: each pipe has its two
		// slices to itself, offsets relative to its first slice (MBUS)
		uint32 start = 0, end = 2 * DBUF_SLICE_SIZE;
		uint32 size = end - start - cursorBlocks;

		// the highest level whose blocks fit, the rest to plane 1
		for (level = XE_WM_LEVELS - 1; level >= 0; level--) {
			if (levels[level].min_ddb != WM_REJECTED
				&& levels[level].min_ddb <= size)
				break;
		}
		if (level < 0) {
			plan.error = "the mode exceeds the display buffer";
			return false;
		}
		plan.wm_level[pipe] = level;
		uint32 planeEnd = end - cursorBlocks;
		uint32 planeSize = planeEnd - start;
		for (int l = level + 1; l < XE_WM_LEVELS; l++) {
			check_wm_level(levels[l], planeSize);
			if (!levels[l].enable) {
				// skl_need_wm_copy_wa(): keep disabled levels sane
				levels[l].blocks = levels[l - 1].blocks;
				levels[l].lines = levels[l - 1].lines;
			}
		}
		check_wm_level(trans, planeSize);
		check_wm_level(sagv, planeSize);
		check_wm_level(sagvTrans, planeSize);

		static const char* const kLevelNames[XE_WM_LEVELS] = {
			"PLANE_WM_1 level 0", "PLANE_WM_1 level 1", "PLANE_WM_1 level 2",
			"PLANE_WM_1 level 3", "PLANE_WM_1 level 4", "PLANE_WM_1 level 5"
		};
		for (level = 0; level < XE_WM_LEVELS; level++) {
			add_final(plan, XE_STAGE_WATERMARKS, XE_PLANE_WM_1(level) + base,
				wm_register(levels[level]), kLevelNames[level]);
		}
		add_final(plan, XE_STAGE_WATERMARKS, XE_PLANE_WM_TRANS_1 + base,
			wm_register(trans), "PLANE_WM_TRANS_1");
		const char* sagvNote = in.sagv_block_time == 0
			? "the SAGV block time (MTL_LATENCY_SAGV) was not known" : NULL;
		add_final(plan, XE_STAGE_WATERMARKS, XE_PLANE_WM_SAGV_1 + base,
			wm_register(sagv), "PLANE_WM_SAGV_1", ALL, 0, sagvNote);
		add_final(plan, XE_STAGE_WATERMARKS, XE_PLANE_WM_SAGV_TRANS_1 + base,
			wm_register(sagvTrans), "PLANE_WM_SAGV_TRANS_1", ALL, 0, sagvNote);
		add_final(plan, XE_STAGE_DBUF, XE_PLANE_BUF_CFG_1 + base,
			((planeEnd - 1) << 16) | start, "PLANE_BUF_CFG_1 (end-1 << 16 | "
			"start)");
		uint32 minDdb = levels[0].min_ddb, interim = sagv.min_ddb;
		add_final(plan, XE_STAGE_DBUF, XE_PLANE_MIN_BUF_CFG_1 + base,
			(minDdb != 0 || interim != 0 ? PLANE_AUTO_MIN_DBUF : 0)
				| (minDdb << 16) | interim,
			"PLANE_MIN_BUF_CFG_1 (minimum, interim blocks)", ALL, 0, sagvNote);
		add_final(plan, XE_STAGE_DBUF, XE_CUR_BUF_CFG_A + base,
			((end - 1) << 16) | planeEnd, "CUR_BUF_CFG (reserved blocks)");
	}
	return !plan.overflow;
}


//	#pragma mark - kept watermarks


#define PLANE_WM_LINES(v)	(((v) >> 14) & 0x1fff)
#define PLANE_WM_BLOCKS(v)	((v) & 0x1fff)


/*!	Whether the watermarks and buffer that plane 1 of \a pipe has now (the
	firmware's, kept because intel_xe does not write pipe A) are safe next
	to the planned ones of \a wmPlan: every level enabled now must be
	enabled in the plan with at least the planned blocks and lines (a
	higher watermark is the more conservative one; a level the plan cannot
	fit must not be in use), the same for the SAGV watermark, and the
	plane's buffer must lie inside the pipe's two slices and hold the
	highest level in use with Linux's margin (blocks + 10 % + 1). Levels
	disabled now are safe: the hardware enters a level only when every
	enabled plane has it enabled. Only plane 1 is judged; the cursor and
	the other planes must be off.
*/
extern "C" bool
xe_bringup_check_kept_watermarks(const xe_bringup_plan* wmPlan, uint32 pipe,
	uint32 (*read)(void* cookie, uint32 offset), void* cookie,
	const char** _reason)
{
	uint32 base = pipe * XE_PIPE_STRIDE;
	uint32 highestBlocks = 0;
	for (int level = -1; level < XE_WM_LEVELS; level++) {
		// level -1: the SAGV watermark
		uint32 offset = level < 0 ? XE_PLANE_WM_SAGV_1 + base
			: XE_PLANE_WM_1(level) + base;
		uint32 live = read(cookie, offset);
		if ((live & PLANE_WM_ENABLE) == 0)
			continue;
		uint32 planned = 0;
		for (uint32 i = 0; i < wmPlan->count; i++) {
			if (wmPlan->steps[i].offset == offset)
				planned = wmPlan->steps[i].value;
		}
		if ((planned & PLANE_WM_ENABLE) == 0) {
			*_reason = "a watermark level in use does not fit the plan";
			return false;
		}
		if (PLANE_WM_BLOCKS(live) < PLANE_WM_BLOCKS(planned)
			|| PLANE_WM_LINES(live) < PLANE_WM_LINES(planned)) {
			*_reason = "a watermark in use is lower than planned";
			return false;
		}
		if (PLANE_WM_BLOCKS(live) > highestBlocks)
			highestBlocks = PLANE_WM_BLOCKS(live);
	}

	uint32 buffer = read(cookie, XE_PLANE_BUF_CFG_1 + base);
	uint32 start = buffer & 0x1fff, end = ((buffer >> 16) & 0x1fff) + 1;
	if (buffer == 0 || end <= start || end > 2 * DBUF_SLICE_SIZE) {
		*_reason = "the plane's buffer is not inside the pipe's slices";
		return false;
	}
	if (end - start < highestBlocks + (highestBlocks + 9) / 10 + 1) {
		*_reason = "the plane's buffer is too small for its watermarks";
		return false;
	}
	*_reason = NULL;
	return true;
}
