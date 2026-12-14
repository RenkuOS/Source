/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure register encoding and bring-up sequencing for Haswell (Gen 7.5)
 * DDI HDMI/DVI outputs and Pipe A eDP panel-fitter scaling.
 */
#ifndef HASWELL_HDMI_H
#define HASWELL_HDMI_H

#include <Accelerant.h>
#include <edid.h>
#include <SupportDefs.h>

// Haswell display MMIO register addresses (flat offsets)
enum {
	HSW_WM_PIPE_A_REG			= 0x45100,
	HSW_WM_PIPE_B_REG			= 0x45104,
	HSW_WM_PIPE_C_REG			= 0x45200,
	HSW_WM_LINETIME_BASE		= 0x45270,
	HSW_PWR_WELL_CTL2_REG		= 0x45404,
	HSW_WRPLL_CTL1_REG			= 0x46040,
	HSW_WRPLL_CTL2_REG			= 0x46060,
	HSW_PORT_CLK_SEL_BASE		= 0x46100,
	HSW_TRANS_CLK_SEL_BASE		= 0x46140,
	HSW_PIPE_SRC_A_REG			= 0x6001c,
	HSW_TRANS_DDI_FUNC_CTL_A	= 0x60400,
	HSW_TRANS_DDI_FUNC_CTL_EDP	= 0x6f400,
	HSW_DDI_BUF_CTL_BASE		= 0x64000,
	HSW_DDI_BUF_TRANS_BASE		= 0x64e00,
	HSW_PF_WIN_POS_A_REG		= 0x68070,
	HSW_PF_WIN_SZ_A_REG			= 0x68074,
	HSW_PF_CTL_A_REG			= 0x68080,
	HSW_PIPE_CONF_A_REG			= 0x70008,
	HSW_DSP_CNTR_A_REG			= 0x70180,
	HSW_DSP_SURF_A_REG			= 0x7019c,
	HSW_TRANS_EDP_CONF_REG		= 0x7f008,
	HSW_SDEISR_REG				= 0xc4000,
	HSW_SHOTPLUG_CTL_REG		= 0xc4030,
	HSW_PCH_PANEL_CONTROL_REG	= 0xc7204,
	HSW_BLC_PWM_CPU_CTL2_REG	= 0x48250,
	HSW_BLC_PWM_CPU_CTL_REG		= 0x48254,
	HSW_BLC_PWM_PCH_CTL1_REG	= 0xc8250,
	HSW_BLC_PWM_PCH_CTL2_REG	= 0xc8254,
};

// PCH panel control backlight enable bit (bit 2; never touch bit 0 VDD on eDP)
#define HSW_PANEL_CONTROL_BACKLIGHT	(1u << 2)
#define HSW_PANEL_REGISTER_UNLOCK	0xabcd0000u
#define HSW_BLM_PWM_ENABLE			(1u << 31)
#define HSW_BLM_PCH_OVERRIDE_ENABLE	(1u << 30)

// Haswell LPT PCH hot-plug status W1C bits in SHOTPLUG_CTL (do not clear on enable)
#define HSW_SHOTPLUG_STATUS_MASK	0x00030303u

// eDP input select in TRANS_DDI_FUNC_CTL_EDP (bits 14:12) and Panel Fitter A
#define HSW_EDP_INPUT_MASK			(7u << 12)
#define HSW_EDP_INPUT_A_ON			(0u << 12)
#define HSW_EDP_INPUT_A_ONOFF		(4u << 12)
#define HSW_PF_ENABLE				(1u << 31)
#define HSW_PF_FILTER_MED_3x3		(1u << 23)

// Power Well 2, WRPLL_CTL, PORT_CLK_SEL, HDMI clock limits, and DDI swing
#define HSW_PWR_WELL_ENABLE_REQ		(1u << 31)
#define HSW_PWR_WELL_STATE_ON		(1u << 30)
#define HSW_WRPLL_ENABLE			(1u << 31)
#define HSW_WRPLL_REF_LCPLL_2700	(3u << 28)
#define HSW_WRPLL_FEEDBACK(n2)		(((uint32)(n2) & 0xffu) << 16)
#define HSW_WRPLL_POST(p)			(((uint32)(p) & 0xffu) << 8)
#define HSW_WRPLL_REFERENCE(r2)		((uint32)(r2) & 0xffu)
#define HSW_PORT_CLK_SEL_WRPLL1		(4u << 29)
#define HSW_PORT_CLK_SEL_WRPLL2		(5u << 29)
#define HSW_PORT_CLK_SEL_NONE		(7u << 29)
#define HSW_HDMI_MIN_PIXEL_CLOCK	25000u
#define HSW_HDMI_MAX_PIXEL_CLOCK	297000u
#define HSW_DDI_HDMI_TRANS_ENTRY	9u
#define HSW_DDI_HDMI_TRANS_LO		0x80ffffffu
#define HSW_DDI_HDMI_TRANS_HI		0x00030002u

// Hardware MMIO seam (mocked in unit tests)
typedef struct hsw_mmio_ops {
	uint32	(*read32)(void* ctx, addr_t reg);
	void	(*write32)(void* ctx, addr_t reg, uint32 value);
	void	(*delay_us)(void* ctx, uint32 us);
	void*	ctx;
} hsw_mmio_ops;

// Saved pre-DPMS Haswell LPT eDP backlight register state
typedef struct hsw_backlight_state {
	bool	saved;
	uint32	pchCtl1;
	uint32	pchCtl2;
	uint32	panelCtl;
} hsw_backlight_state;

uint32		hsw_wrpll_ctl_value(uint32 pixelClockKHz, uint32* _r2,
				uint32* _n2, uint32* _p);
addr_t		hsw_port_clk_sel_reg(uint32 ddi);
uint32		hsw_port_clk_sel_value(uint32 wrpllIndex);
addr_t		hsw_trans_clk_sel_reg(uint32 transcoder);
uint32		hsw_trans_clk_sel_port(uint32 ddi);
addr_t		hsw_ddi_buf_trans_reg(uint32 ddi, uint32 entry);
addr_t		hsw_wm_pipe_reg(uint32 transcoder);
addr_t		hsw_wm_linetime_reg(uint32 transcoder);
uint32		hsw_wm_linetime_value(uint32 hTotal, uint32 pixelClockKHz);
uint32		hsw_trans_ddi_func_ctl(uint32 ddi, uint32 timingFlags, bool enable);
uint32		hsw_ddi_buf_ctl(uint32 preservedBits, bool enable);
uint32		hsw_select_wrpll(uint32 wrpll1Ctl, uint32 wrpll2Ctl);
uint32		hsw_edp_func_ctl_input(uint32 currentFuncCtl, bool usePanelFitter);
void		hsw_panel_fitter_window(uint32 srcWidth, uint32 srcHeight,
				uint32 panelWidth, uint32 panelHeight, uint32* outX,
				uint32* outY, uint32* outWidth, uint32* outHeight);
uint32		hsw_hpd_enable_bit(uint32 ddi);
uint32		hsw_hpd_live_bit(uint32 ddi);
bool		hsw_hdmi_hpd_connected(const hsw_mmio_ops* ops, uint32 ddi);
bool		hsw_mode_from_edid_timing(const edid1_detailed_timing* timing,
				uint32 space, display_mode* outMode);
bool		hsw_select_preferred_mode(const display_mode* modes,
				uint32 modeCount, uint32 targetSpace, uint32 maxPixelClock,
				uint16 maxWidth, uint16 maxHeight, uint16 targetWidth,
				uint16 targetHeight, display_mode* outMode);

status_t	hsw_enable_power_well(const hsw_mmio_ops* ops);
status_t	hsw_configure_edp_panel_fitter(const hsw_mmio_ops* ops,
				bool usePanelFitter, uint32 srcWidth, uint32 srcHeight,
				uint32 panelWidth, uint32 panelHeight, uint32 panelHTotal,
				uint32 panelPixelClockKHz);
status_t	hsw_pre_enable_hdmi(const hsw_mmio_ops* ops, uint32 ddi,
				uint32 transcoder, uint32 hTotal, uint32 pixelClockKHz,
				uint32 timingFlags, uint32 wrpllIndex);
status_t	hsw_finish_enable_hdmi(const hsw_mmio_ops* ops, uint32 ddi,
				uint32 transcoder, uint32 preservedBufCtl);
void		hsw_disable_hdmi(const hsw_mmio_ops* ops, uint32 ddi,
				uint32 transcoder);
void		hsw_set_edp_backlight_power(const hsw_mmio_ops* ops, bool enable,
				hsw_backlight_state* state);

#endif	// HASWELL_HDMI_H
