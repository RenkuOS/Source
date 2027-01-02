/*
 * Copyright © 2006-2025 Intel Corporation
 * Copyright 2026, RenkuOS contributors.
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
#ifndef INTEL_XE_REGS_H
#define INTEL_XE_REGS_H


/*!	Display register offsets and fields for Intel display version 30.02
	(Wildcat Lake), as far as the probe and the intel_xe driver need them.

	Offsets and bit fields are taken from Linux v7.4 (87b69755cf):
	drivers/gpu/drm/i915/display/intel_display_regs.h,
	skl_universal_plane_regs.h, intel_backlight_regs.h, intel_pps_regs.h,
	intel_fbc_regs.h, intel_psr_regs.h,
	intel_dmc_regs.h, intel_dp_aux_regs.h, intel_cx0_phy_regs.h,
	intel_vbt_defs.h, and drivers/gpu/drm/xe/regs/xe_regs.h, xe_gt_regs.h,
	xe_gtt_defs.h. Per-pipe/port instances are expanded to the absolute
	offsets that apply to display version 30 (xe2lpd port/AUX index remap,
	transcoder offsets A 0x60000, B 0x61000, C 0x62000, pipe offsets
	A 0x70000, B 0x71000, C 0x72000).
*/


// Identification (xe_gt_regs.h, intel_display_regs.h)
#define XE_GMD_ID_GRAPHICS			0x00d8c
#define XE_GMD_ID_DISPLAY			0x510a0
#define XE_GMD_ID_ARCH(v)			(((v) >> 22) & 0x3ff)
#define XE_GMD_ID_RELEASE(v)		(((v) >> 14) & 0xff)
#define XE_GMD_ID_STEP(v)			((v) & 0x3f)

// Stolen memory / GGTT (xe_regs.h, xe_gtt_defs.h)
#define XE_GGC						0x108040
#define XE_GGC_GMS(v)				(((v) >> 8) & 0xff)
#define XE_GGC_GGMS(v)				(((v) >> 6) & 0x3)
#define XE_DSMBASE_LO				0x1080c0
#define XE_DSMBASE_HI				0x1080c4
#define XE_BDSM_MASK				((uint64)0xfffffffffff00000)
#define XE_GSMBASE_LO				0x108100
#define XE_GSMBASE_HI				0x108104
#define XE_STOLEN_RESERVED_LO		0x1082c0
#define XE_STOLEN_RESERVED_HI		0x1082c4
#define XE_WOPCM_SIZE_FIELD(v)		(((v) >> 7) & 0x7)
#define XE_GGTT_OFFSET_IN_BAR0		(8 * 1024 * 1024)
#define XE_GGTT_SIZE				(8 * 1024 * 1024)
#define XE_GGTT_PTE_PRESENT			((uint64)1 << 0)
#define XE_GGTT_PTE_DM				((uint64)1 << 1)
#define XE_GGTT_PTE_PAT0			((uint64)1 << 52)
#define XE_GGTT_PTE_PAT1			((uint64)1 << 53)
#define XE_GGTT_PTE_ADDR_MASK		((uint64)0x000ffffffffff000)

/*!	The part of the GGTT that Linux xe manages as the driver's own on display
	20+ (xe_ggtt.c xe_ggtt_init_early()): from the WOPCM size (LNL_WOPCM_SIZE,
	xe_wopcm.c) up to GUC_GGTT_TOP (regs/xe_gtt_defs.h). xe overwrites all
	of it with its scratch entry on every boot (xe_ggtt_initial_clear()), so
	the firmware hands it over unused; the firmware's own scanout surface
	may still sit inside it, or above GUC_GGTT_TOP as on Wildcat Lake.
*/
#define XE_GGTT_DRIVER_START		(8 * 1024 * 1024)
#define XE_GGTT_DRIVER_END			0xfee00000u

/*!	GGTT windows (2 MiB of GGTT address space = 512 entries = one page of
	the entry array each) sampled to learn which value the firmware left in
	unused entries (0, or a scratch page entry as xe_ggtt_clear() writes).
*/
static const uint32 kXeGgttSampleWindows[] = {
	0x00000000, 0x01000000, 0x10000000, 0x40000000,
	0x80000000, 0xc0000000, 0xfec00000, 0xffe00000
};
#define XE_GGTT_SAMPLE_ENTRIES		512

// PCI config space (i915_pci.h / intel_opregion.c)
#define XE_PCI_MGGC0				0x50
#define XE_PCI_BDSM_LO				0xc0
#define XE_PCI_BDSM_HI				0xc4
#define XE_PCI_ASLS					0xfc

// Fuses and power wells (intel_display_regs.h, intel_dp_aux_regs.h)
#define XE_SKL_DFSM					0x51000
#define XE_DFSM_PIPE_A_DISABLE		(1u << 30)
#define XE_DFSM_PIPE_B_DISABLE		(1u << 21)
#define XE_DFSM_PIPE_C_DISABLE		(1u << 28)
#define XE_DFSM_DMC_DISABLE			(1u << 23)
#define XE_SKL_DSSM					0x51004
#define XE_DSSM_REFCLK(v)			(((v) >> 29) & 0x7)
#define XE_FUSE_STATUS				0x42000
#define XE_FUSE_DOWNLOAD_STATUS		(1u << 31)
#define XE_FUSE_PG_DIST_STATUS(pg)	(1u << (27 - (pg)))
#define XE_PWR_WELL_CTL1			0x45400	// BIOS request
#define XE_PWR_WELL_CTL2			0x45404	// driver request
#define XE_PWR_WELL_CTL3			0x45408	// KVMR request
#define XE_PWR_WELL_CTL4			0x4540c	// debug request
#define XE_PWR_WELL_CTL_REQ(idx)	(0x2u << ((idx) * 2))
#define XE_PWR_WELL_CTL_STATE(idx)	(0x1u << ((idx) * 2))
#define XE_PW_IDX_PW_1				0
#define XE_PW_IDX_PW_2				1
#define XE_PW_IDX_PW_A				5
#define XE_PW_IDX_PW_B				6
#define XE_PW_IDX_PW_C				7
#define XE_PICA_PW_CTL				0x16fe04
#define XE_PICA_POWER_REQUEST		(1u << 31)
#define XE_PICA_POWER_STATUS		(1u << 30)
#define XE_DC_STATE_EN				0x45504
#define XE_DC_STATE_EN_DC9			(1u << 3)
#define XE_DC_STATE_EN_UPTO_MASK	0x3u	// 1 DC5, 2 DC6, 3 DC3CO
#define XE_DC_STATE_DEBUG			0x45520

// AUX channel control, display version >= 20 index remap
#define XE_AUX_CH_CTL_A				0x16fa10
#define XE_AUX_CH_CTL_B				0x16fc10
#define XE_AUX_CH_CTL_TC1			0x16f210
#define XE_AUX_CH_CTL_TC2			0x16f410
#define XE_AUX_CH_CTL_POWER_REQUEST	(1u << 19)
#define XE_AUX_CH_CTL_POWER_STATUS	(1u << 18)

// DMC (intel_dmc_regs.h)
#define XE_DMC_PROGRAM_START		0x80000
#define XE_DMC_HTP_SKL				0x8f004
#define XE_DMC_SSP_BASE				0x8f074
#define XE_PIPEDMC_CONTROL			0x45250		// MTL+: bit 4*pipe

// CDCLK (intel_display_regs.h)
#define XE_CDCLK_CTL				0x46000
#define XE_CDCLK_CD2X_DIV(v)		(((v) >> 22) & 0x3)
#define XE_CDCLK_SQUASH_CTL			0x46008
#define XE_CDCLK_PLL_ENABLE			0x46070
#define XE_CDCLK_PLL_ENABLE_BIT		(1u << 31)
#define XE_CDCLK_PLL_LOCK			(1u << 30)
#define XE_CDCLK_PLL_RATIO(v)		((v) & 0xff)

// Transcoder (offset of transcoder A; B +0x1000, C +0x2000)
#define XE_TRANS_HTOTAL				0x60000
#define XE_TRANS_HBLANK				0x60004
#define XE_TRANS_HSYNC				0x60008
#define XE_TRANS_VTOTAL				0x6000c
#define XE_TRANS_VBLANK				0x60010
#define XE_TRANS_VSYNC				0x60014
#define XE_PIPE_SRC					0x6001c
#define XE_TRANS_DATA_M1			0x60030
#define XE_TRANS_DATA_N1			0x60034
#define XE_TRANS_LINK_M1			0x60040
#define XE_TRANS_LINK_N1			0x60044
#define XE_TRANS_DDI_FUNC_CTL		0x60400
#define XE_TRANS_DP_TP_CTL			0x60540
#define XE_TRANS_STRIDE				0x1000

#define XE_TRANS_DDI_FUNC_ENABLE	(1u << 31)
#define XE_TRANS_DDI_PORT(v)		(((v) >> 27) & 0xf)	// port + 1
#define XE_TRANS_DDI_MODE(v)		(((v) >> 24) & 0x7)
#define XE_TRANS_DDI_BPC(v)			(((v) >> 20) & 0x7)
#define XE_TRANS_DDI_PORT_WIDTH(v)	((((v) >> 1) & 0x7) + 1)
#define XE_TRANS_DDI_PVSYNC			(1u << 17)
#define XE_TRANS_DDI_PHSYNC			(1u << 16)
#define XE_DP_TP_CTL_ENABLE			(1u << 31)
#define XE_DP_TP_CTL_MST			(1u << 27)
#define XE_DP_TP_CTL_TRAIN(v)		(((v) >> 8) & 0x7)
#define XE_DATA_LINK_M_N_MASK		0x00ffffffu
#define XE_TU_SIZE(v)				((((v) >> 25) & 0x3f) + 1)

// Pipe (offset of pipe A; B +0x1000, C +0x2000)
#define XE_TRANSCONF				0x70008
#define XE_TRANSCONF_ENABLE			(1u << 31)
#define XE_TRANSCONF_STATE_ENABLE	(1u << 30)
#define XE_PIPE_FRMCOUNT			0x70040
#define XE_PLANE_CTL_1				0x70180
#define XE_PLANE_STRIDE_1			0x70188
#define XE_PLANE_POS_1				0x7018c
#define XE_PLANE_SIZE_1				0x70190
#define XE_PLANE_SURF_1				0x7019c
#define XE_PLANE_OFFSET_1			0x701a4
#define XE_PLANE_SURFLIVE_1			0x701ac
#define XE_PLANE_STRIDE_N			0x100	// plane n+1 = plane n + 0x100
#define XE_PIPE_PLANES				5		// plane 1 + 4 sprites (ver >= 13)
#define XE_CUR_CTL_A				0x70080	// intel_cursor_regs.h
#define XE_CUR_MODE_MASK			0x27
#define XE_PIPE_STRIDE				0x1000

#define XE_PLANE_CTL_ENABLE			(1u << 31)
#define XE_PLANE_CTL_FORMAT(v)		(((v) >> 23) & 0x1f)	// icl+ field
#define XE_PLANE_CTL_ORDER_RGBX		(1u << 20)
#define XE_PLANE_CTL_DECOMPRESSION	(1u << 15)
#define XE_PLANE_CTL_TILED(v)		(((v) >> 10) & 0x7)
#define XE_PLANE_CTL_ROTATE(v)		((v) & 0x3)
#define XE_PLANE_SURF_ADDR_MASK		0xfffff000u
#define XE_PLANE_LINEAR_ALIGNMENT	(256 * 1024)	// skl_universal_plane.c

// Pipe scalers (pipe A; pipe B scalers at +0x800)
#define XE_PS_1A_CTRL				0x68180
#define XE_PS_2A_CTRL				0x68280
#define XE_PS_1B_CTRL				0x68980
#define XE_PS_2B_CTRL				0x68a80
#define XE_PS_WIN_POS(ctrl)			((ctrl) - 0x10)
#define XE_PS_WIN_SZ(ctrl)			((ctrl) - 0x0c)
#define XE_PS_SCALER_EN				(1u << 31)
#define XE_PS_1A_VPHASE				0x68188
#define XE_PS_1A_HPHASE				0x68194
#define XE_PS_PHASE_MASK			(0x7fffu << 1)	// u2.13
#define XE_PS_PHASE_TRIP			(1u << 0)

// Scanline counter, underrun interrupt bits (intel_display_regs.h)
#define XE_PIPEDSL					0x70000
#define XE_PIPEDSL_LINE_MASK		0x000fffffu
#define XE_DE_PIPE_ISR_A			0x44400
#define XE_DE_PIPE_IMR_A			0x44404
#define XE_DE_PIPE_IIR_A			0x44408
#define XE_DE_PIPE_FIFO_UNDERRUN	(1u << 31)
#define XE_BOTTOM_COLOR_A			0x70034	// intel_color_regs.h

// FBC and PSR, transcoder/FBC instance A (intel_fbc_regs.h, intel_psr_regs.h)
#define XE_FBC_A_CONTROL			0x43208
#define XE_FBC_CTL_EN				(1u << 31)
#define XE_PSR_CTL_A				0x60800
#define XE_PSR_ENABLE				(1u << 31)
#define XE_PSR2_CTL_A				0x60900
#define XE_PSR2_ENABLE				(1u << 31)

// DDI / PHY ports A and B (Cx0, display version >= 20 remap)
#define XE_DDI_BUF_CTL_A			0x64000
#define XE_DDI_BUF_CTL_B			0x64100
#define XE_DDI_BUF_CTL_TC1			0x64300
#define XE_DDI_BUF_CTL_TC2			0x64400
#define XE_DDI_BUF_CTL_ENABLE		(1u << 31)
#define XE_DDI_BUF_IS_IDLE			(1u << 7)
#define XE_DDI_PORT_WIDTH(v)		((((v) >> 1) & 0x7) == 4 ? 3 \
										: (((v) >> 1) & 0x7) + 1)
#define XE_DDI_CLK_VALFREQ_A		0x64030
#define XE_DDI_CLK_VALFREQ_B		0x64130
#define XE_PORT_BUF_CTL1_A			0x16fa00
#define XE_PORT_BUF_CTL1_B			0x16fc00
#define XE_PORT_CLOCK_CTL_A			0x16fa60
#define XE_PORT_CLOCK_CTL_B			0x16fc60
#define XE_PORT_BUF_SOC_PHY_READY	(1u << 24)
#define XE_PORT_REVERSAL			(1u << 16)
#define XE_PORT_BUF_WIDTH(v)		((((v) >> 1) & 0x7) == 4 ? 3 \
										: (((v) >> 1) & 0x7) + 1)
#define XE_DDI_CLOCK_SELECT(v)		(((v) >> 12) & 0x1f)	// ver >= 30

// Panel power sequencer, south display at PCH_PPS_BASE (intel_pps_regs.h)
#define XE_PP_STATUS				0xc7200
#define XE_PP_CONTROL				0xc7204
#define XE_PP_ON_DELAYS				0xc7208
#define XE_PP_OFF_DELAYS			0xc720c
#define XE_PPS_STRIDE				0x100
#define XE_PP_ON					(1u << 31)
#define XE_PP_SEQUENCE_STATE(v)		((v) & 0xf)
#define XE_PP_CONTROL_FORCE_VDD		(1u << 3)
#define XE_PP_CONTROL_BLC_ENABLE	(1u << 2)
#define XE_PP_CONTROL_POWER_ON		(1u << 0)

// Backlight PWM (intel_backlight_regs.h)
#define XE_BLC_PWM_CTL1				0xc8250
#define XE_BLC_PWM_FREQ1			0xc8254
#define XE_BLC_PWM_DUTY1			0xc8258
#define XE_BLC_PWM_CTL2				0xc8350
#define XE_BLC_PWM_FREQ2			0xc8354
#define XE_BLC_PWM_DUTY2			0xc8358
#define XE_BLC_PWM_ENABLE			(1u << 31)
#define XE_BLC_PWM_POLARITY			(1u << 29)

// OpRegion / VBT (intel_opregion.c, intel_vbt_defs.h)
#define XE_OPREGION_SIGNATURE		"IntelGraphicsMem"
#define XE_OPREGION_ASLE_OFFSET		0x300
#define XE_OPREGION_VBT_OFFSET		0x400
#define XE_OPREGION_ASLE_EXT_OFFSET	0x1c00
#define XE_OPREGION_MBOX_ASLE		(1u << 2)
#define XE_OPREGION_MBOX_ASLE_EXT	(1u << 4)
#define XE_OPREGION_HDR_SIZE		0x10	// u32, KiB
#define XE_OPREGION_HDR_OVER		0x14	// rsvd, revision, minor, major
#define XE_OPREGION_HDR_MBOXES		0x58
#define XE_ASLE_RVDA				0xba	// u64, within the ASLE mailbox
#define XE_ASLE_RVDS				0xc2	// u32

#define XE_BDB_GENERAL_DEFINITIONS	2
#define XE_BDB_LFP_OPTIONS			40
#define XE_BDB_LFP_BACKLIGHT		43
#define XE_BDB_BACKLIGHT_TYPE_PWM	2


// Panel bring-up (intel_display_regs.h, intel_pps_regs.h, intel_cx0_phy_regs.h,
// skl_universal_plane_regs.h, intel_backlight_regs.h); used by bringup.cpp
#define XE_TRANS_VSYNCSHIFT			0x60028
#define XE_TRANS_SET_CONTEXT_LATENCY	0x6007c
#define XE_TRANS_DP_MIN_HBLANK_CTL	0x600ac
#define XE_TRANS_MSA_MISC			0x60410
#define XE_PIPE_MISC_A				0x70030
#define XE_PIPE_MISC_ALLOW_DB_DISABLE	(1u << 24)	// Intel PRM DG1
#define XE_PIPE_MISC_HDR_PRECISION	(1u << 23)
#define XE_PIPE_MISC_ROUNDING_TRUNC	(1u << 8)
#define XE_PIPE_MISC_BPC_8			(0u << 5)
#define XE_PIPE_MISC_BPC_10			(1u << 5)
#define XE_PIPE_MISC_BPC_6			(2u << 5)
#define XE_PIPE_MISC_DITHER			((1u << 4) | (0u << 2))
#define XE_PLANE_CTL_FORMAT_XRGB8888	(4u << 24)
#define XE_PLANE_CTL_ALLOW_DB_DISABLE	(1u << 3)	// Intel PRM DG1
#define XE_TRANS_DDI_SELECT_PORT(port)	(((port) + 1u) << 27)
#define XE_TRANS_DDI_MODE_DP_SST	(2u << 24)
#define XE_TRANS_DDI_BPC_8			(0u << 20)
#define XE_TRANS_DDI_BPC_10			(1u << 20)
#define XE_TRANS_DDI_BPC_6			(2u << 20)
#define XE_DDI_BUF_D2D_LINK_ENABLE	(1u << 29)	// display >= 20
#define XE_DDI_BUF_D2D_LINK_STATE	(1u << 28)
#define XE_DP_TP_CTL_ENHANCED_FRAME	(1u << 18)
#define XE_DP_TP_CTL_ALTERNATE_SR	(1u << 6)	// eDP ASSR (Intel PRM DG1)
#define XE_DP_TP_CTL_TRAIN_PAT1		(0u << 8)
#define XE_DP_TP_CTL_TRAIN_PAT2		(1u << 8)
#define XE_DP_TP_CTL_TRAIN_PAT3		(4u << 8)
#define XE_DP_TP_CTL_TRAIN_NORMAL	(3u << 8)
#define XE_PORT_BUF_CTL2_A			0x16fa04
#define XE_PORT_BUF_CTL2_B			0x16fc04
#define XE_PORT_BUF_CTL3_B			0x16fc08
#define XE_PORT_WIDTH_MASK			(7u << 1)
#define XE_PORT_DATA_WIDTH_MASK		(3u << 18)	// 0 = 10 bit
#define XE_PORT_CLOCK_PLL_REQUEST(l)	(1u << (31 - (l) * 4))
#define XE_PORT_CLOCK_PLL_ACK(l)	(1u << (30 - (l) * 4))
#define XE_PORT_CLOCK_REFCLK_REQUEST(l)	(1u << (29 - (l) * 4))
#define XE_PORT_CLOCK_REFCLK_ACK(l)	(1u << (28 - (l) * 4))
#define XE_PORT_CLOCK_SELECT_MASK	(0x1fu << 12)	// display >= 30
#define XE_PORT_CLOCK_SELECT_MAXPCLK	(0x8u << 12)
#define XE_PORT_FORWARD_CLOCK_UNGATE	(1u << 10)
#define XE_PORT_LANE1_CLOCK_SELECT	(1u << 8)
#define XE_PORT_SSC_ENABLE_PLLA		(1u << 1)
#define XE_PORT_SSC_ENABLE_PLLB		(1u << 0)
#define XE_PP_CONTROL_RESET			(1u << 1)
#define XE_PP_CYCLE_DELAY_SHIFT		4
#define XE_PP_CYCLE_DELAY_MASK		(0x1fu << 4)
#define XE_CDCLK_SQUASH_ENABLE		(1u << 31)
#define XE_CDCLK_SQUASH_WINDOW(x)	((uint32)(x) << 24)
#define XE_CDCLK_MDCLK_CDCLK_PLL	(1u << 25)	// display >= 20
#define XE_CDCLK_CD2X_DIV_1			(0u << 22)
#define XE_CDCLK_CD2X_DIV_1_5		(1u << 22)
#define XE_CDCLK_CD2X_DIV_2			(2u << 22)
#define XE_CDCLK_CD2X_DIV_4			(3u << 22)
#define XE_PMDEMAND_REQUEST_0		0x45230
#define XE_PMDEMAND_REQUEST_1		0x45234
#define XE_PMDEMAND_QCLK_GV_BW_MASK	(0xffffu << 16)
#define XE_PMDEMAND_VOLTAGE_SHIFT	12
#define XE_PMDEMAND_QCLK_INDEX_SHIFT	8
#define XE3_PMDEMAND_PIPES_SHIFT	4		// bits 7:4 on display 30
#define XE_PMDEMAND_PHYS_SHIFT		0
#define XE_PMDEMAND_REQ_ENABLE		(1u << 31)
#define XE_PMDEMAND_CDCLK_SHIFT		20
#define XE_PMDEMAND_DDICLK_SHIFT	8
#define XE_PMDEMAND_PLLS_SHIFT		0

// South display hotplug, display version >= 20 (PCH_LNL: no HPD inversion
// in SOUTH_CHICKEN1). DDI index 0 = A, 1 = B (intel_display_regs.h).
#define XE_SDEISR					0xc4000
#define XE_SDE_DDI_HOTPLUG(ddi)		(1u << (16 + (ddi)))
#define XE_SDE_TC_HOTPLUG(tc)		(1u << (24 + (tc)))	// tc 0 = TC1
#define XE_SHOTPLUG_CTL_DDI			0xc4030
#define XE_SHOTPLUG_CTL_TC			0xc4034
#define XE_SHOTPLUG_HPD_ENABLE(i)	(0x8u << ((i) * 4))
#define XE_SHOTPLUG_HPD_STATUS(v, i)	(((v) >> ((i) * 4)) & 0x3)
	// sticky, write 1 to clear: 1 short pulse, 2 long pulse, 3 both
#define XE_SHPD_FILTER_CNT			0xc4038
#define XE_PICAINTERRUPT_ISR		0x16fe50

// GMBUS (I2C over the DDC pins), PCH_DISPLAY_BASE 0xc0000 (intel_gmbus_regs.h)
#define XE_GMBUS0					0xc5100	// pin select, rate
#define XE_GMBUS1					0xc5104	// command
#define XE_GMBUS2					0xc5108	// status; reading may set INUSE
#define XE_GMBUS3					0xc510c	// data; reading consumes it
#define XE_GMBUS4					0xc5110	// interrupt mask
#define XE_GMBUS5					0xc5120	// 2 byte index
#define XE_GMBUS_PAGE				0xc5000	// the 4 KiB page holding them
#define XE_GMBUS_RATE_100KHZ		(0u << 8)
#define XE_GMBUS_PIN_DDI_B			2		// gmbus_pins_mtp[GMBUS_PIN_2] "dpb"
#define XE_GMBUS_SW_CLR_INT			(1u << 31)
#define XE_GMBUS_SW_RDY				(1u << 30)
#define XE_GMBUS_CYCLE_WAIT			(1u << 25)
#define XE_GMBUS_CYCLE_INDEX		(2u << 25)
#define XE_GMBUS_CYCLE_STOP			(4u << 25)
#define XE_GMBUS_BYTE_COUNT_SHIFT	16
#define XE_GMBUS_INDEX_SHIFT		8
#define XE_GMBUS_ADDRESS_SHIFT		1
#define XE_GMBUS_READ				(1u << 0)
#define XE_GMBUS_HW_WAIT_PHASE		(1u << 14)
#define XE_GMBUS_HW_RDY				(1u << 11)
#define XE_GMBUS_SATOER				(1u << 10)	// NAK
#define XE_GMBUS_ACTIVE				(1u << 9)
#define XE_DDC_EDID_ADDRESS			0x50

// VRR timing generator, transcoder A (B +0x1000) (intel_vrr_regs.h). Display
// version >= 30 always runs transcoders from it (intel_vrr_always_use_vrr_tg).
#define XE_TRANS_VRR_CTL			0x60420
#define XE_VRR_CTL_ENABLE			(1u << 31)
#define XE_VRR_CTL_FLIP_LINE_EN		(1u << 29)
#define XE_TRANS_VRR_VMAX			0x60424
#define XE_TRANS_VRR_STATUS			0x6042c
#define XE_VRR_STATUS_EN_LIVE		(1u << 27)
#define XE_TRANS_VRR_VMIN			0x60434
#define XE_TRANS_VRR_FLIPLINE		0x60438
#define XE_TRANS_PUSH				0x60a70
#define XE_TRANS_PUSH_EN			(1u << 31)
#define XE_TRANS_PUSH_PSR_PR_EN		(1u << 16)	// display >= 20
#define XE_TRANS_VRR_VSYNC			0x60078
#define XE_VRR_VSYNC_END_SHIFT		16

// Transcoder clock source, transcoder A (B +4) (intel_display_regs.h)
#define XE_TRANS_CLK_SEL_A			0x46140
#define XE_TRANS_CLK_SEL_PORT(phy)	(((phy) + 1u) << 28)	// display >= 13

// Transcoder: DDI function 2, infoframes (intel_display_regs.h)
#define XE_TRANS_DDI_FUNC_CTL2		0x60404
#define XE_VIDEO_DIP_CTL			0x60200	// HSW_TVIDEO_DIP_CTL
#define XE_VIDEO_DIP_ENABLE_GCP		(1u << 16)
#define XE_VIDEO_DIP_ENABLE_AVI		(1u << 12)
#define XE_VIDEO_DIP_ENABLE_SPD		(1u << 0)
#define XE_VIDEO_DIP_AVI_DATA		0x60220	// + 4 * dword, 8 dwords
#define XE_VIDEO_DIP_DATA_DWORDS	8		// VIDEO_DIP_DATA_SIZE / 4
#define XE_TRANS_DDI_MODE_HDMI		(0u << 24)

// Pipe colour: CSC and gamma, pipe A (B +0x100 / +0x800) (intel_color_regs.h)
#define XE_PIPE_CSC_COEFF_RY_GY_A	0x49010
#define XE_PIPE_CSC_COEFF_BY_A		0x49014
#define XE_PIPE_CSC_MODE_A			0x49028
#define XE_PIPE_CSC_POSTOFF_HI_A	0x49040
#define XE_PIPE_CSC_POSTOFF_ME_A	0x49044
#define XE_PIPE_CSC_POSTOFF_LO_A	0x49048
#define XE_PIPE_CSC_STRIDE			0x100
#define XE_GAMMA_MODE_A				0x4a480
#define XE_GAMMA_MODE_STRIDE		0x800

// Display buffer, MBUS and watermarks (skl_watermark_regs.h,
// skl_universal_plane_regs.h). Slices are named as Linux's DBUF_S1..S4.
#define XE_DBUF_CTL_S1				0x45008
#define XE_DBUF_CTL_S2				0x44fe8
#define XE_DBUF_CTL_S3				0x44300
#define XE_DBUF_CTL_S4				0x44304
#define XE_DBUF_POWER_REQUEST		(1u << 31)
#define XE_DBUF_POWER_STATE			(1u << 30)
#define XE_MBUS_CTL					0x4438c
#define XE_MBUS_JOIN				(1u << 31)
#define XE_MBUS_HASHING_MODE_1x4	(1u << 30)
#define XE_MTL_LATENCY_LP0_LP1		0x45780
#define XE_MTL_LATENCY_LP2_LP3		0x45784
#define XE_MTL_LATENCY_LP4_LP5		0x45788
#define XE_MTL_LATENCY_SAGV			0x4578c
#define XE_PLANE_WM_1(level)		(0x70240 + (level) * 4)	// pipe A
#define XE_PLANE_WM_TRANS_1			0x70268
#define XE_PLANE_WM_SAGV_1			0x70258
#define XE_PLANE_WM_SAGV_TRANS_1	0x7025c
#define XE_PLANE_MIN_BUF_CFG_1		0x70274	// display >= 30
#define XE_PLANE_BUF_CFG_1			0x7027c
#define XE_CUR_BUF_CFG_A			0x7017c	// intel_cursor_regs.h

// Cx0 message bus and lane control of port B, display version >= 20 port
// index remap (port B = PORT_TC4 + 2: the USB-C register range + 5 * 0x200)
// (intel_cx0_phy_regs.h)
#define XE_PORT_M2P_MSGBUS_CTL_B(l)	(0x16fc40 + (l) * 4)
#define XE_PORT_P2M_MSGBUS_STATUS_B(l)	(0x16fc48 + (l) * 4)
#define XE_PORT_MSGBUS_TIMER_B(l)	(0x16fc58 + (l) * 4)
#define XE_M2P_TRANSACTION_PENDING	(1u << 31)
#define XE_M2P_COMMAND_WRITE_UNCOMMITTED	(1u << 27)
#define XE_M2P_COMMAND_WRITE_COMMITTED	(2u << 27)
#define XE_M2P_COMMAND_READ			(3u << 27)
#define XE_M2P_DATA(v)				(((uint32)(v) & 0xff) << 16)
#define XE_M2P_TRANSACTION_RESET	(1u << 15)
#define XE_M2P_ADDRESS(a)			((uint32)(a) & 0xfff)
#define XE_P2M_RESPONSE_READY		(1u << 31)
#define XE_P2M_COMMAND_TYPE(v)		(((v) >> 27) & 0xf)
#define XE_P2M_COMMAND_READ_ACK		0x4
#define XE_P2M_COMMAND_WRITE_ACK	0x5
#define XE_P2M_DATA(v)				(((v) >> 16) & 0xff)
#define XE_P2M_ERROR_SET			(1u << 15)
#define XE_MSGBUS_TIMER_VAL_MASK	0x00ffffffu
#define XE_MSGBUS_TIMER_VAL			0xa000u
#define XE_PORT_BUF_PHY_IDLE		(1u << 7)		// PORT_BUF_CTL1
#define XE_LANE_PIPE_RESET(l)		(1u << (31 - (l)))	// PORT_BUF_CTL2
#define XE_LANE_PHY_CURRENT_STATUS(l)	(1u << (29 - (l)))
#define XE_LANE_POWERDOWN_UPDATE(l)	(1u << (25 - (l)))
#define XE_LANE_POWERDOWN_NEW_STATE(l, s)	((uint32)(s) << (20 - (l) * 4))
#define XE_POWER_STATE_READY_MASK	(0xfu << 4)
#define XE_POWER_STATE_ACTIVE_MASK	0xfu				// PORT_BUF_CTL3
#define XE_PLL_LANE_STAGGERING_MASK	(0xffu << 8)
#define XE_P0_STATE_ACTIVE			0x0
#define XE_P2_STATE_READY			0x2
#define XE_P2_STATE_RESET			0x2
#define XE_P2PG_STATE_DISABLE		0x9
#define XE_PORT_CLOCK_SELECT_MASK_ALL	(0x1fu << 12)

// C10 PHY registers over the message bus (intel_cx0_phy_regs.h)
#define XE_C10_VDR_CONTROL1			0xc70
#define XE_C10_VDR_CTRL_MSGBUS_ACCESS	(1u << 2)
#define XE_C10_VDR_CTRL_MASTER_LANE	(1u << 1)
#define XE_C10_VDR_CTRL_UPDATE_CFG	(1u << 0)
#define XE_C10_CMN3_TXVBOOST_MASK	(7u << 5)
#define XE_C10_TX1_TERMCTL_MASK		(7u << 5)
#define XE_C10_VDR_OVRD				0xd71
#define XE_C10_VDR_OVRD_TX1			(1u << 0)
#define XE_C10_VDR_OVRD_TX2			(1u << 2)
#define XE_CX0_VDROVRD_CTL(lane, tx, c)	(0xd80 + (((lane) ^ (tx)) * 0x10) + (c))
#define XE_C10_OVRD_LEVEL_MASK		0x3fu
#define XE_CX0_TX_CONTROL(tx, c)	(0x400 + ((tx) - 1) * 0x200 + (c))
#define XE_CX0_DISABLE_SINGLE_TX	(1u << 6)

// Transcoder and pipe extras of the enable sequence (intel_display_regs.h,
// skl_watermark_regs.h, skl_universal_plane_regs.h)
#define XE_TRANS_MULT				0x6002c	// transcoder A
#define XE_CHICKEN_TRANS_A			0x420c0	// B +4
#define XE_CHICKEN_FRAME_START_DELAY_MASK	(3u << 27)
#define XE_CHICKEN_FECSTALL_DIS		(1u << 23)
#define XE_CHICKEN_DSC_INSERT_SF_AT_EOL	(1u << 4)
#define XE_PIPE_CHICKEN_A			0x70038
#define XE_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU	(1u << 15)
#define XE_PER_PIXEL_ALPHA_BYPASS_EN	(1u << 7)
#define XE_WM_LINETIME_A			0x45270	// B +4
#define XE_PIPE_MBUS_DBOX_CTL_A		0x7003c
#define XE_MBUS_DBOX_B2B_MAX(x)		((uint32)(x) << 20)
#define XE_MBUS_DBOX_B2B_DELAY(x)	((uint32)(x) << 17)
#define XE_MBUS_DBOX_REGULATE_B2B	(1u << 16)
#define XE_MBUS_DBOX_B_CREDIT(x)	((uint32)(x) << 8)
#define XE_MBUS_DBOX_I_CREDIT(x)	((uint32)(x) << 5)
#define XE_MBUS_DBOX_A_CREDIT(x)	((uint32)(x))
#define XE_PLANE_KEYVAL_1			0x70194
#define XE_PLANE_KEYMSK_1			0x70198
#define XE_PLANE_KEYMAX_1			0x701a0
#define XE_PLANE_COLOR_CTL_1		0x701cc
#define XE_PLANE_COLOR_GAMMA_DISABLE	(1u << 13)
#define XE_PS_VPHASE(ctrl)			((ctrl) + 0x08)
#define XE_PS_HPHASE(ctrl)			((ctrl) + 0x14)

// C10 PHY registers (message bus addresses, intel_cx0_phy_regs.h)
#define XE_C10_VDR_PLL(i)			(0xc00 + (i))
#define XE_C10_VDR_CMN(i)			(0xc20 + (i))
#define XE_C10_VDR_TX(i)			(0xc30 + (i))
#define XE_C10_VDR_CUSTOM_WIDTH		0xd02


#endif	/* INTEL_XE_REGS_H */
