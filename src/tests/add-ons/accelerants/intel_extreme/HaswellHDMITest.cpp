/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

#include "HaswellHDMI.h"
#include "haswell_hpd.h"
#include "intel_extreme.h"
#include <Accelerant.h>
#include <stdio.h>
#include <string.h>

// pll.cpp references gInfo and spin() for legacy paths; keep stubs for linking.
struct accelerant_info* gInfo = NULL;
extern "C" void spin(long long int) {}

static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)

struct mock_reg { addr_t reg; uint32 value; };
struct mock_mmio {
	mock_reg	regs[64];
	size_t		regCount;
	mock_reg	writeLog[128];
	size_t		writeCount;
	int			pwPollsUntilOn;
	bool		pwNeverOn;
	bool		bufNeverActive;
	uint32		totalDelayUs;
};

static uint32&
reg_slot(mock_mmio& mmio, addr_t reg)
{
	for (size_t i = 0; i < mmio.regCount; i++) {
		if (mmio.regs[i].reg == reg)
			return mmio.regs[i].value;
	}
	mock_reg& entry = mmio.regs[mmio.regCount < 64 ? mmio.regCount++ : 63];
	entry.reg = reg;
	entry.value = 0;
	return entry.value;
}

static uint32
mock_read32(void* ctx, addr_t reg)
{
	mock_mmio& mmio = *(mock_mmio*)ctx;
	uint32& val = reg_slot(mmio, reg);
	if (reg == HSW_PWR_WELL_CTL2_REG && (val & HSW_PWR_WELL_ENABLE_REQ) != 0
		&& !mmio.pwNeverOn) {
		if (mmio.pwPollsUntilOn > 0)
			mmio.pwPollsUntilOn--;
		else
			val |= HSW_PWR_WELL_STATE_ON;
	}
	return val;
}

static void
mock_write32(void* ctx, addr_t reg, uint32 value)
{
	mock_mmio& mmio = *(mock_mmio*)ctx;
	uint32& slot = reg_slot(mmio, reg);
	slot = value;
	if ((reg & ~0x700u) == HSW_DDI_BUF_CTL_BASE) {
		if ((value & DDI_BUF_CTL_ENABLE) != 0 && !mmio.bufNeverActive)
			slot &= ~DDI_BUF_IS_IDLE;
		else
			slot |= DDI_BUF_IS_IDLE;
	}
	if ((reg & ~0x3000u) == HSW_PIPE_CONF_A_REG || reg == HSW_TRANS_EDP_CONF_REG) {
		if ((value & INTEL_PIPE_ENABLED) != 0)
			slot |= INTEL_PIPE_STATE;
		else
			slot &= ~INTEL_PIPE_STATE;
	}
	if (mmio.writeCount < 128) {
		mmio.writeLog[mmio.writeCount].reg = reg;
		mmio.writeLog[mmio.writeCount].value = value;
		mmio.writeCount++;
	}
}

static void
mock_delay_us(void* ctx, uint32 us)
{
	((mock_mmio*)ctx)->totalDelayUs += us;
}

static void
init_mock_mmio(mock_mmio& mmio, hsw_mmio_ops& ops)
{
	memset(&mmio, 0, sizeof(mmio));
	ops.read32 = mock_read32;
	ops.write32 = mock_write32;
	ops.delay_us = mock_delay_us;
	ops.ctx = &mmio;
}

static int
find_write(const mock_mmio& mmio, addr_t reg, uint32 mask = 0,
	uint32 expected = 0, size_t start = 0)
{
	for (size_t i = start; i < mmio.writeCount; i++) {
		if (mmio.writeLog[i].reg == reg
			&& (mmio.writeLog[i].value & mask) == expected) {
			return (int)i;
		}
	}
	return -1;
}

static void
test_wrpll_encoding_and_bounds()
{
	uint32 r2 = 0, n2 = 0, p = 0;
	uint32 ctl = hsw_wrpll_ctl_value(148500, &r2, &n2, &p);
	CHECK(ctl != 0 && (ctl & HSW_WRPLL_ENABLE) != 0);
	CHECK((ctl & (3u << 28)) == HSW_WRPLL_REF_LCPLL_2700);
	CHECK(((ctl >> 16) & 0xff) == n2 && ((ctl >> 8) & 0xff) == p
		&& (ctl & 0xff) == r2);
	CHECK(p >= 2 && (p % 2) == 0 && r2 > 0 && n2 > 0);
	if (p > 0 && r2 > 0) {
		uint64 freqKHz = (uint64)2700000 * n2 / ((uint64)5 * p * r2);
		CHECK(freqKHz >= 148400 && freqKHz <= 148600);
	}
	CHECK(hsw_wrpll_ctl_value(74250, NULL, NULL, NULL) != 0);
	CHECK(hsw_wrpll_ctl_value(297000, NULL, NULL, NULL) != 0);
	CHECK(hsw_wrpll_ctl_value(0, NULL, NULL, NULL) == 0);
	CHECK(hsw_wrpll_ctl_value(24999, NULL, NULL, NULL) == 0);
	CHECK(hsw_wrpll_ctl_value(297001, NULL, NULL, NULL) == 0);
	CHECK(hsw_wrpll_ctl_value(338750, NULL, NULL, NULL) == 0);
}

static void
test_register_addresses_and_bitfields()
{
	CHECK(hsw_port_clk_sel_reg(0) == 0 && hsw_port_clk_sel_reg(1) == 0x46104
		&& hsw_port_clk_sel_reg(3) == 0x4610c && hsw_port_clk_sel_reg(5) == 0);
	CHECK(hsw_port_clk_sel_value(0) == HSW_PORT_CLK_SEL_WRPLL1
		&& hsw_port_clk_sel_value(1) == HSW_PORT_CLK_SEL_WRPLL2
		&& hsw_port_clk_sel_value(2) == HSW_PORT_CLK_SEL_NONE);
	CHECK(hsw_trans_clk_sel_reg(0) == 0x46140 && hsw_trans_clk_sel_reg(1) == 0x46144
		&& hsw_trans_clk_sel_reg(2) == 0x46148 && hsw_trans_clk_sel_reg(3) == 0);
	CHECK(hsw_trans_clk_sel_port(0) == 0 && hsw_trans_clk_sel_port(1) == (2u << 29)
		&& hsw_trans_clk_sel_port(2) == (3u << 29)
		&& hsw_trans_clk_sel_port(3) == (4u << 29));
	CHECK(hsw_ddi_buf_trans_reg(3, 9) == 0x64f68
		&& hsw_ddi_buf_trans_reg(3, 10) == 0);
	CHECK(hsw_wm_pipe_reg(0) == 0x45100 && hsw_wm_pipe_reg(1) == 0x45104
		&& hsw_wm_pipe_reg(2) == 0x45200 && hsw_wm_pipe_reg(3) == 0);
	CHECK(hsw_wm_linetime_reg(0) == 0x45270 && hsw_wm_linetime_reg(1) == 0x45274
		&& hsw_wm_linetime_reg(2) == 0x45278 && hsw_wm_linetime_reg(3) == 0);
	CHECK(hsw_wm_linetime_value(3040, 337750) == 0x48u
		&& hsw_wm_linetime_value(2200, 148500) == 0x77u
		&& hsw_wm_linetime_value(0, 148500) == 0
		&& hsw_wm_linetime_value(2200, 0) == 0
		&& hsw_wm_linetime_value(8000, 25000) == 0x1ffu);

	uint32 func = hsw_trans_ddi_func_ctl(3, B_POSITIVE_HSYNC | B_POSITIVE_VSYNC, true);
	CHECK((func & PIPE_DDI_FUNC_CTL_ENABLE) != 0);
	CHECK(((func & PIPE_DDI_SELECT_MASK) >> PIPE_DDI_SELECT_SHIFT) == 3);
	CHECK(((func & PIPE_DDI_MODESEL_MASK) >> PIPE_DDI_MODESEL_SHIFT) == PIPE_DDI_MODE_DVI);
	CHECK((func & PIPE_DDI_PHSYNC) != 0 && (func & PIPE_DDI_PVSYNC) != 0);
	CHECK(hsw_ddi_buf_ctl(DDI_BUF_PORT_REVERSAL | 0xdead, true)
		== ((uint32)DDI_BUF_CTL_ENABLE | DDI_BUF_TRANS_SELECT(9) | DDI_BUF_PORT_REVERSAL));
	CHECK(hsw_select_wrpll(0, 0) == 0
		&& hsw_select_wrpll(HSW_WRPLL_ENABLE, 0) == 1
		&& hsw_select_wrpll(HSW_WRPLL_ENABLE, HSW_WRPLL_ENABLE) == 0);
}

static void
test_power_well_enable_and_timeout()
{
	mock_mmio mmio;
	hsw_mmio_ops ops;
	init_mock_mmio(mmio, ops);
	mmio.pwPollsUntilOn = 3;
	CHECK(hsw_enable_power_well(&ops) == B_OK);
	CHECK((reg_slot(mmio, HSW_PWR_WELL_CTL2_REG)
		& (HSW_PWR_WELL_ENABLE_REQ | HSW_PWR_WELL_STATE_ON))
		== (HSW_PWR_WELL_ENABLE_REQ | HSW_PWR_WELL_STATE_ON));
	CHECK(mmio.totalDelayUs >= 300);

	init_mock_mmio(mmio, ops);
	mmio.pwNeverOn = true;
	CHECK(hsw_enable_power_well(&ops) == B_TIMED_OUT);
}

static void
test_full_hdmi_bringup_and_teardown_sequence()
{
	mock_mmio mmio;
	hsw_mmio_ops ops;
	init_mock_mmio(mmio, ops);
	reg_slot(mmio, HSW_WM_PIPE_A_REG) = 0x00100208;
	reg_slot(mmio, HSW_DDI_BUF_CTL_BASE + 0x300) = DDI_BUF_IS_IDLE;

	CHECK(hsw_pre_enable_hdmi(&ops, 3, 1, 2200, 148500,
		B_POSITIVE_HSYNC | B_POSITIVE_VSYNC, 0) == B_OK);
	int wPw = find_write(mmio, HSW_PWR_WELL_CTL2_REG);
	int wPll = find_write(mmio, HSW_WRPLL_CTL1_REG);
	int wPortClk = find_write(mmio, 0x4610c);
	int wTransClk = find_write(mmio, 0x46144);
	int wFunc = find_write(mmio, 0x61400);
	CHECK(wPw >= 0 && wPll > wPw && wPortClk > wPll && wTransClk > wPortClk
		&& wFunc > wTransClk);
	CHECK(reg_slot(mmio, HSW_WM_PIPE_B_REG) == 0x00100208
		&& reg_slot(mmio, 0x45274) == 0x77u);
	CHECK((reg_slot(mmio, 0x61400) & PIPE_DDI_FUNC_CTL_ENABLE) == 0
		&& (reg_slot(mmio, 0x64300) & DDI_BUF_CTL_ENABLE) == 0);

	CHECK(hsw_finish_enable_hdmi(&ops, 3, 1, 0) == B_OK);
	CHECK((reg_slot(mmio, 0x61400) & PIPE_DDI_FUNC_CTL_ENABLE) != 0
		&& (reg_slot(mmio, 0x71008) & INTEL_PIPE_ENABLED) != 0);
	CHECK(reg_slot(mmio, 0x64f68) == HSW_DDI_HDMI_TRANS_LO
		&& reg_slot(mmio, 0x64f6c) == HSW_DDI_HDMI_TRANS_HI);
	CHECK((reg_slot(mmio, 0x64300) & DDI_BUF_CTL_ENABLE) != 0
		&& (reg_slot(mmio, 0x64300) & DDI_BUF_IS_IDLE) == 0);

	hsw_disable_hdmi(&ops, 3, 1);
	CHECK((reg_slot(mmio, 0x71008) & INTEL_PIPE_ENABLED) == 0
		&& (reg_slot(mmio, 0x61400) & PIPE_DDI_FUNC_CTL_ENABLE) == 0
		&& (reg_slot(mmio, 0x64300) & DDI_BUF_CTL_ENABLE) == 0
		&& reg_slot(mmio, 0x46144) == 0
		&& reg_slot(mmio, 0x4610c) == HSW_PORT_CLK_SEL_NONE);
}

static void
test_edp_panel_fitter_input_routing()
{
	CHECK(hsw_edp_func_ctl_input(0x82010006u, true) == 0x82014006u
		&& hsw_edp_func_ctl_input(0x82014006u, false) == 0x82010006u);

	mock_mmio mmio;
	hsw_mmio_ops ops;
	init_mock_mmio(mmio, ops);
	reg_slot(mmio, HSW_TRANS_DDI_FUNC_CTL_EDP) = 0x82010006u;
	reg_slot(mmio, HSW_TRANS_EDP_CONF_REG) = 0xc0000008u;
	reg_slot(mmio, HSW_DSP_CNTR_A_REG) = 0x98000000u;
	reg_slot(mmio, HSW_DSP_SURF_A_REG) = 0x00010000u;
	reg_slot(mmio, HSW_PIPE_SRC_A_REG) = 0x0b3f0707u;

	CHECK(hsw_configure_edp_panel_fitter(&ops, true, 0, 1080, 2880, 1800, 3040, 337750) == B_BAD_VALUE);
	CHECK(hsw_configure_edp_panel_fitter(&ops, true, 1920, 1080, 0, 1800, 3040, 337750) == B_BAD_VALUE);

	CHECK(hsw_configure_edp_panel_fitter(&ops, true, 1920, 1080, 2880, 1800, 3040, 337750) == B_OK);
	CHECK((reg_slot(mmio, HSW_PWR_WELL_CTL2_REG) & HSW_PWR_WELL_STATE_ON) != 0);
	CHECK(reg_slot(mmio, HSW_WM_LINETIME_BASE) == 0x48u
		&& reg_slot(mmio, HSW_PIPE_SRC_A_REG) == 0x077f0437u
		&& reg_slot(mmio, HSW_PF_CTL_A_REG) == (HSW_PF_ENABLE | HSW_PF_FILTER_MED_3x3)
		&& reg_slot(mmio, HSW_PF_WIN_POS_A_REG) == 0x0000005au
		&& reg_slot(mmio, HSW_PF_WIN_SZ_A_REG) == 0x0b400654u
		&& reg_slot(mmio, HSW_TRANS_DDI_FUNC_CTL_EDP) == 0x82014006u
		&& (reg_slot(mmio, HSW_TRANS_EDP_CONF_REG) & (uint32)INTEL_PIPE_ENABLED) != 0
		&& (reg_slot(mmio, HSW_DSP_CNTR_A_REG) & (uint32)DISPLAY_CONTROL_ENABLED) != 0);

	// Aspect-preserving window geometry (16:9 letterbox, 16:10 full, 4:3 pillarbox)
	uint32 wx = 0, wy = 0, ww = 0, wh = 0;
	hsw_panel_fitter_window(2560, 1440, 2880, 1800, &wx, &wy, &ww, &wh);
	CHECK(wx == 0 && wy == 90 && ww == 2880 && wh == 1620);
	hsw_panel_fitter_window(1440, 900, 2880, 1800, &wx, &wy, &ww, &wh);
	CHECK(wx == 0 && wy == 0 && ww == 2880 && wh == 1800);
	hsw_panel_fitter_window(1024, 768, 2880, 1800, &wx, &wy, &ww, &wh);
	CHECK(wx == 240 && wy == 0 && ww == 2400 && wh == 1800);

	int wPlaneOff = find_write(mmio, HSW_DSP_CNTR_A_REG, (uint32)DISPLAY_CONTROL_ENABLED, 0);
	int wTransOff = find_write(mmio, HSW_TRANS_EDP_CONF_REG, (uint32)INTEL_PIPE_ENABLED, 0);
	int wFuncOff = find_write(mmio, HSW_TRANS_DDI_FUNC_CTL_EDP, (uint32)PIPE_DDI_FUNC_CTL_ENABLE, 0);
	int wPipeSrc = find_write(mmio, HSW_PIPE_SRC_A_REG);
	int wPfCtl = find_write(mmio, HSW_PF_CTL_A_REG);
	int wPfPos = find_write(mmio, HSW_PF_WIN_POS_A_REG);
	int wPfSz = find_write(mmio, HSW_PF_WIN_SZ_A_REG);
	int wFuncOn = find_write(mmio, HSW_TRANS_DDI_FUNC_CTL_EDP,
		(uint32)PIPE_DDI_FUNC_CTL_ENABLE, (uint32)PIPE_DDI_FUNC_CTL_ENABLE,
		wFuncOff >= 0 ? (size_t)(wFuncOff + 1) : 0);
	int wTransOn = find_write(mmio, HSW_TRANS_EDP_CONF_REG,
		(uint32)INTEL_PIPE_ENABLED, (uint32)INTEL_PIPE_ENABLED,
		wTransOff >= 0 ? (size_t)(wTransOff + 1) : 0);
	int wPlaneOn = find_write(mmio, HSW_DSP_CNTR_A_REG,
		(uint32)DISPLAY_CONTROL_ENABLED, (uint32)DISPLAY_CONTROL_ENABLED,
		wPlaneOff >= 0 ? (size_t)(wPlaneOff + 1) : 0);
	int wLinetime = find_write(mmio, HSW_WM_LINETIME_BASE);

	CHECK(wPlaneOff >= 0 && wTransOff > wPlaneOff && wFuncOff > wTransOff);
	CHECK(wPipeSrc > wTransOff && wPfCtl > wTransOff && wPfPos > wTransOff);
	CHECK(wPfSz > wPfCtl && wPfSz > wPfPos);
	CHECK(wFuncOn > wPfSz && wTransOn > wFuncOn && wLinetime > wTransOn && wPlaneOn > wTransOn);

	mmio.writeCount = 0;
	CHECK(hsw_configure_edp_panel_fitter(&ops, true, 1280, 800, 2880, 1800, 3040, 337750) == B_OK);
	CHECK(reg_slot(mmio, HSW_PIPE_SRC_A_REG) == 0x04ff031fu
		&& find_write(mmio, HSW_TRANS_EDP_CONF_REG, (uint32)INTEL_PIPE_ENABLED, 0) >= 0);

	mmio.writeCount = 0;
	CHECK(hsw_configure_edp_panel_fitter(&ops, false, 2880, 1800, 2880, 1800, 3040, 337750) == B_OK);
	CHECK(reg_slot(mmio, HSW_PIPE_SRC_A_REG) == 0x0b3f0707u
		&& reg_slot(mmio, HSW_PF_CTL_A_REG) == 0 && reg_slot(mmio, HSW_PF_WIN_SZ_A_REG) == 0
		&& reg_slot(mmio, HSW_TRANS_DDI_FUNC_CTL_EDP) == 0x82010006u);

	mmio.writeCount = 0;
	CHECK(hsw_configure_edp_panel_fitter(&ops, false, 2880, 1800, 2880, 1800, 3040, 337750) == B_OK);
	CHECK(mmio.writeCount == 0);

	reg_slot(mmio, HSW_DSP_CNTR_A_REG) = 0x18000000u;
	mmio.writeCount = 0;
	CHECK(hsw_configure_edp_panel_fitter(&ops, true, 1920, 1080, 2880, 1800, 3040, 337750) == B_OK);
	CHECK((reg_slot(mmio, HSW_DSP_CNTR_A_REG) & (uint32)DISPLAY_CONTROL_ENABLED) == 0);
}

static void
test_hdmi_hpd_live_detection()
{
	CHECK(hsw_hpd_enable_bit(0) == 0 && hsw_hpd_enable_bit(1) == (1u << 4)
		&& hsw_hpd_enable_bit(2) == (1u << 12)
		&& hsw_hpd_enable_bit(3) == (1u << 20) && hsw_hpd_enable_bit(4) == 0);
	CHECK(hsw_hpd_live_bit(0) == 0 && hsw_hpd_live_bit(1) == (1u << 21)
		&& hsw_hpd_live_bit(2) == (1u << 22)
		&& hsw_hpd_live_bit(3) == (1u << 23) && hsw_hpd_live_bit(4) == 0);

	mock_mmio mmio;
	hsw_mmio_ops ops;
	init_mock_mmio(mmio, ops);
	// Existing Port B enable bit + latched W1C status bits must be handled safely
	reg_slot(mmio, HSW_SHOTPLUG_CTL_REG) = (1u << 4) | 0x00010101u;
	reg_slot(mmio, HSW_SDEISR_REG) = (1u << 23);

	CHECK(hsw_hdmi_hpd_connected(NULL, 3) == false);
	CHECK(hsw_hdmi_hpd_connected(&ops, 0) == false);
	CHECK(hsw_hdmi_hpd_connected(&ops, 3) == true);
	// Must enable DDI D (1<<20), preserve DDI B (1<<4), and NOT write W1C status bits
	CHECK(reg_slot(mmio, HSW_SHOTPLUG_CTL_REG) == ((1u << 20) | (1u << 4)));
	CHECK(hsw_hdmi_hpd_connected(&ops, 2) == false);

	// Steady-state poll when enable bit is already set performs 0 MMIO writes
	mmio.writeCount = 0;
	CHECK(hsw_hdmi_hpd_connected(&ops, 3) == true);
	CHECK(mmio.writeCount == 0);

	// Unplug clears live bit -> returns false
	reg_slot(mmio, HSW_SDEISR_REG) = 0;
	CHECK(hsw_hdmi_hpd_connected(&ops, 3) == false);
}

static uint32
mock_hpd_read32(void* ctx, uint32 reg)
{
	return mock_read32(ctx, (addr_t)reg);
}

static void
mock_hpd_write32(void* ctx, uint32 reg, uint32 value)
{
	mock_write32(ctx, (addr_t)reg, value);
}

static void
test_hpd_irq_enable_handle_disable()
{
	mock_mmio mmio;
	hsw_mmio_ops dummyOps;
	init_mock_mmio(mmio, dummyOps);

	hsw_hpd_reg_ops ops;
	ops.read32 = mock_hpd_read32;
	ops.write32 = mock_hpd_write32;
	ops.ctx = &mmio;

	// Verify Haswell/IVB DE_PCH_EVENT_IVB is bit 28 (bit 27 is CPU DP A HPD)
	CHECK(HSW_DE_PCH_EVENT_BIT == (1u << 28));

	// Enable: enables B/C/D in SHOTPLUG_CTL, clears stale SDEIIR, sets SDEIER/SDEIMR
	reg_slot(mmio, HSW_SHOTPLUG_CTL_DDI_REG) = 0x00020000u;
	hsw_hpd_irq_enable(&ops);
	CHECK((reg_slot(mmio, HSW_SHOTPLUG_CTL_DDI_REG) & HSW_SHOTPLUG_CTL_ENABLE_MASK)
		== HSW_SHOTPLUG_CTL_ENABLE_MASK);
	CHECK(reg_slot(mmio, HSW_SDE_IER_REG) == HSW_SDE_HOTPLUG_MASK);
	CHECK(reg_slot(mmio, HSW_SDE_IMR_REG) == ~HSW_SDE_HOTPLUG_MASK);

	// Handle hotplug IRQ on DDI D (bit 23): must W1C SHOTPLUG_CTL, SDEIIR, DEIIR[27] in order
	mmio.writeCount = 0;
	reg_slot(mmio, HSW_SHOTPLUG_CTL_DDI_REG) = HSW_SHOTPLUG_CTL_ENABLE_MASK | 0x00020000u;
	reg_slot(mmio, HSW_SDE_IIR_REG) = (1u << 23);
	reg_slot(mmio, HSW_DE_IIR_REG) = HSW_DE_PCH_EVENT_BIT | (1u << 0);
	CHECK(hsw_hpd_irq_handle(&ops) == true);

	int idxCtl = find_write(mmio, HSW_SHOTPLUG_CTL_DDI_REG, 0);
	int idxSde = find_write(mmio, HSW_SDE_IIR_REG, 0);
	int idxDe = find_write(mmio, HSW_DE_IIR_REG, 0);
	CHECK(idxCtl >= 0 && idxSde > idxCtl && idxDe > idxSde);
	// DEIIR write must ONLY clear bit 27, never Pipe A vblank (bit 0)
	CHECK(idxDe >= 0 && mmio.writeLog[idxDe].value == HSW_DE_PCH_EVENT_BIT);
	CHECK(idxSde >= 0 && mmio.writeLog[idxSde].value == (1u << 23));
	CHECK(idxCtl >= 0 && mmio.writeLog[idxCtl].value
		== (HSW_SHOTPLUG_CTL_ENABLE_MASK | 0x00020000u));

	// Non-hotplug south event clears SDEIIR & DEIIR[27] but returns false
	mmio.writeCount = 0;
	reg_slot(mmio, HSW_SDE_IIR_REG) = (1u << 17);
	CHECK(hsw_hpd_irq_handle(&ops) == false);
	CHECK(find_write(mmio, HSW_SHOTPLUG_CTL_DDI_REG, 0) < 0);
	CHECK(find_write(mmio, HSW_SDE_IIR_REG, 0) >= 0);
	CHECK(find_write(mmio, HSW_DE_IIR_REG, 0) >= 0);

	// NULL safety
	CHECK(hsw_hpd_irq_handle(NULL) == false);

	// Disable masks and clears south interrupts
	hsw_hpd_irq_disable(&ops);
	CHECK(reg_slot(mmio, HSW_SDE_IER_REG) == 0);
	CHECK(reg_slot(mmio, HSW_SDE_IMR_REG) == ~0u);
}

static display_mode
make_mode(uint16 w, uint16 h, uint32 clockKHz, uint16 hTotal, uint16 vTotal,
	uint32 space, uint16 virtW = 0)
{
	display_mode m;
	memset(&m, 0, sizeof(m));
	m.timing.pixel_clock = clockKHz;
	m.timing.h_display = w;
	m.timing.h_total = hTotal;
	m.timing.v_display = h;
	m.timing.v_total = vTotal;
	m.space = space;
	m.virtual_width = virtW != 0 ? virtW : w;
	m.virtual_height = h;
	return m;
}

static void
test_select_preferred_hotplug_mode()
{
	display_mode modes[] = {
		make_mode(640, 350, 25175, 800, 449, B_RGB32),
		make_mode(1280, 720, 74250, 1650, 750, B_RGB32),
		make_mode(1680, 1050, 146250, 2240, 1089, B_RGB32),
		make_mode(1920, 1080, 148500, 2200, 1125, B_RGB16_LITTLE),
		make_mode(1920, 1080, 148500, 2200, 1125, B_RGB32),
		make_mode(1920, 1080, 148500, 2200, 1125, B_RGB32, 3840), // combine mode - skip
		make_mode(2560, 1440, 220000, 2720, 1470, B_RGB32), // ~55 Hz non-standard
		make_mode(2880, 1800, 337750, 3040, 1852, B_RGB32), // Retina native 60 Hz
	};

	display_mode out;
	// HDMI attached (2560x1440 monitor, 297 MHz limit) -> picks 1920x1080@60 B_RGB32
	CHECK(hsw_select_preferred_mode(modes, B_COUNT_OF(modes), B_RGB32,
		HSW_HDMI_MAX_PIXEL_CLOCK, 2560, 1440, 1920, 1080, &out) == true);
	CHECK(out.timing.h_display == 1920 && out.timing.v_display == 1080
		&& out.virtual_width == 1920 && out.space == B_RGB32);

	// 720p projector (max 1280x720) -> picks 1280x720@60
	CHECK(hsw_select_preferred_mode(modes, B_COUNT_OF(modes), B_RGB32,
		HSW_HDMI_MAX_PIXEL_CLOCK, 1280, 720, 1920, 1080, &out) == true);
	CHECK(out.timing.h_display == 1280 && out.timing.v_display == 720);

	// HDMI unplugged (no clock/size cap, target 2880x1800) -> restores Retina 2880x1800@60
	CHECK(hsw_select_preferred_mode(modes, B_COUNT_OF(modes), B_RGB32,
		0, 0, 0, 2880, 1800, &out) == true);
	CHECK(out.timing.h_display == 2880 && out.timing.v_display == 1800);

	// Impossible clock limit / NULL guards -> false
	CHECK(hsw_select_preferred_mode(modes, B_COUNT_OF(modes), B_RGB32,
		10000, 0, 0, 1920, 1080, &out) == false);
	CHECK(hsw_select_preferred_mode(NULL, 1, B_RGB32, 0, 0, 0, 1920, 1080, &out) == false);
	CHECK(hsw_select_preferred_mode(modes, B_COUNT_OF(modes), B_RGB32, 0, 0, 0, 1920, 1080, NULL) == false);

	// External QHD EDID detailed timing (2560x1440@60Hz, 241.500 MHz CVT-RB)
	edid1_detailed_timing qhd;
	memset(&qhd, 0, sizeof(qhd));
	qhd.pixel_clock = 24150;
	qhd.h_active = 2560;
	qhd.h_blank = 160;
	qhd.h_sync_off = 48;
	qhd.h_sync_width = 32;
	qhd.v_active = 1440;
	qhd.v_blank = 41;
	qhd.v_sync_off = 3;
	qhd.v_sync_width = 5;
	qhd.sync = 3;
	qhd.misc = 1; // +HSync, -VSync
	CHECK(hsw_mode_from_edid_timing(&qhd, B_RGB32, &out) == true);
	CHECK(out.timing.pixel_clock == 241500 && out.timing.h_display == 2560
		&& out.timing.h_total == 2720 && out.timing.v_display == 1440
		&& out.timing.v_total == 1481 && out.timing.flags == B_POSITIVE_HSYNC
		&& out.virtual_width == 2560 && out.virtual_height == 1440);
	CHECK(hsw_wrpll_ctl_value(out.timing.pixel_clock, NULL, NULL, NULL) != 0);
	CHECK(hsw_mode_from_edid_timing(NULL, B_RGB32, &out) == false);
	qhd.h_sync_width = 200; // exceeds h_blank (160) -> rejected
	CHECK(hsw_mode_from_edid_timing(&qhd, B_RGB32, &out) == false);
}

static void
test_edp_backlight_dpms_power()
{
	mock_mmio mmio;
	hsw_mmio_ops ops;
	init_mock_mmio(mmio, ops);

	// Simulate Apple EFI cold-boot state: CPU PWM active, PCH override off,
	// panel VDD (bit 0) and backlight enable (bit 2) both set.
	reg_slot(mmio, HSW_PCH_PANEL_CONTROL_REG) = 0xabcd0005u;
	reg_slot(mmio, HSW_BLC_PWM_PCH_CTL1_REG) = HSW_BLM_PWM_ENABLE;
	reg_slot(mmio, HSW_BLC_PWM_PCH_CTL2_REG) = 0x05620000u;
	reg_slot(mmio, HSW_BLC_PWM_CPU_CTL2_REG) = HSW_BLM_PWM_ENABLE;
	reg_slot(mmio, HSW_BLC_PWM_CPU_CTL_REG) = 0x00000280u;

	hsw_backlight_state state;
	memset(&state, 0, sizeof(state));

	// Enabling when never disabled must be a 0-write no-op
	hsw_set_edp_backlight_power(&ops, true, &state);
	CHECK(mmio.writeCount == 0 && !state.saved);

	// Disable backlight (DPMS off / clamshell)
	hsw_set_edp_backlight_power(&ops, false, &state);
	CHECK(state.saved);
	// Bit 0 (panel VDD) MUST remain 1; bit 2 (backlight) MUST be 0
	CHECK((reg_slot(mmio, HSW_PCH_PANEL_CONTROL_REG) & 0x00000005u) == 1u);
	// PWM enable cleared, override preserved, period preserved, duty zeroed
	CHECK((reg_slot(mmio, HSW_BLC_PWM_PCH_CTL1_REG) & HSW_BLM_PWM_ENABLE) == 0);
	CHECK((reg_slot(mmio, HSW_BLC_PWM_PCH_CTL1_REG)
		& HSW_BLM_PCH_OVERRIDE_ENABLE) != 0);
	CHECK(reg_slot(mmio, HSW_BLC_PWM_PCH_CTL2_REG) == 0x05620000u);
	CHECK((reg_slot(mmio, HSW_BLC_PWM_CPU_CTL2_REG) & HSW_BLM_PWM_ENABLE) == 0);
	// Saved state captured the original CPU duty cycle (0x0280) + period (0x0562)
	CHECK(state.pchCtl2 == 0x05620280u);

	// Second disable must be idempotent (0 writes, preserves saved state)
	mmio.writeCount = 0;
	hsw_set_edp_backlight_power(&ops, false, &state);
	CHECK(mmio.writeCount == 0 && state.pchCtl2 == 0x05620280u);

	// Re-enable restores PWM first, then PANEL_CONTROL backlight bit
	mmio.writeCount = 0;
	hsw_set_edp_backlight_power(&ops, true, &state);
	CHECK(!state.saved);
	CHECK(reg_slot(mmio, HSW_BLC_PWM_PCH_CTL2_REG) == 0x05620280u);
	CHECK((reg_slot(mmio, HSW_BLC_PWM_PCH_CTL1_REG) & HSW_BLM_PWM_ENABLE) != 0);
	CHECK((reg_slot(mmio, HSW_PCH_PANEL_CONTROL_REG) & 0x00000005u) == 5u);
	int wCtl2 = find_write(mmio, HSW_BLC_PWM_PCH_CTL2_REG, 0);
	int wCtl1 = find_write(mmio, HSW_BLC_PWM_PCH_CTL1_REG, 0);
	int wPanel = find_write(mmio, HSW_PCH_PANEL_CONTROL_REG, 0);
	CHECK(wCtl2 >= 0 && wCtl1 > wCtl2 && wPanel > wCtl1);

	// NULL safety
	hsw_set_edp_backlight_power(NULL, false, &state);
	hsw_set_edp_backlight_power(&ops, false, NULL);
}

#define RUN(test) do { sTests++; int b = sFailures; test(); \
	printf("%s %s\n", sFailures == b ? "ok    " : "FAILED", #test); } while (0)

int
main()
{
	RUN(test_wrpll_encoding_and_bounds);
	RUN(test_register_addresses_and_bitfields);
	RUN(test_power_well_enable_and_timeout);
	RUN(test_full_hdmi_bringup_and_teardown_sequence);
	RUN(test_edp_panel_fitter_input_routing);
	RUN(test_hdmi_hpd_live_detection);
	RUN(test_hpd_irq_enable_handle_disable);
	RUN(test_select_preferred_hotplug_mode);
	RUN(test_edp_backlight_dpms_power);
	printf("%d tests, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
