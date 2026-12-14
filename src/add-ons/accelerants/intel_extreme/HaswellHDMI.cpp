/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure register encoding and bring-up sequencing for Haswell (Gen 7.5)
 * DDI HDMI/DVI outputs and Pipe A eDP panel-fitter scaling. Register bit
 * layouts and programming sequences follow the Intel Haswell Programmer's
 * Reference Manual (Vol 2c & Vol 11) and were cross-checked against
 * MIT-licensed Linux i915; no code was taken from Linux.
 */

#include <string.h>

#include "HaswellHDMI.h"
#include "pll.h"

#include <Accelerant.h>


static const uint32 kWrpllEnableBit = (uint32)WRPLL_PLL_ENABLE;
static const uint32 kPfEnableBit = (uint32)PANEL_FITTER_ENABLED;
static const addr_t kPfWinPosA = PCH_PANEL_FITTER_BASE_REGISTER
	+ PCH_PANEL_FITTER_WINDOW_POS;
static const addr_t kPfWinSzA = PCH_PANEL_FITTER_BASE_REGISTER
	+ PCH_PANEL_FITTER_WINDOW_SIZE;
static const addr_t kPfCtlA = PCH_PANEL_FITTER_BASE_REGISTER
	+ PCH_PANEL_FITTER_CONTROL;


static void
hsw_write_posted(const hsw_mmio_ops* ops, addr_t reg, uint32 value)
{
	ops->write32(ops->ctx, reg, value);
	ops->read32(ops->ctx, reg);
}


static bool
hsw_poll_mask(const hsw_mmio_ops* ops, addr_t reg, uint32 mask, uint32 expected,
	uint32 maxSteps, uint32 stepUs)
{
	for (uint32 i = 0; i <= maxSteps; i++) {
		if ((ops->read32(ops->ctx, reg) & mask) == expected)
			return true;
		if (i < maxSteps && ops->delay_us != NULL)
			ops->delay_us(ops->ctx, stepUs);
	}
	return false;
}


static addr_t
hsw_wrpll_ctl_reg(uint32 wrpllIndex)
{
	return wrpllIndex == 0 ? INTEL_WRPLL_CTL_1_DPLL2 : INTEL_WRPLL_CTL_2_DPLL3;
}


static bool
hsw_wrpll_used_by_other_port(const hsw_mmio_ops* ops, uint32 excludeDdi,
	uint32 portClkSel)
{
	for (uint32 otherDdi = 1; otherDdi <= 4; otherDdi++) {
		if (otherDdi == excludeDdi)
			continue;
		uint32 sel = ops->read32(ops->ctx, hsw_port_clk_sel_reg(otherDdi))
			& HSW_PORT_CLK_SEL_MASK;
		if (sel == portClkSel)
			return true;
	}
	return false;
}


uint32
hsw_wrpll_ctl_value(uint32 pixelClockKHz, uint32* _r2, uint32* _n2, uint32* _p)
{
	if (pixelClockKHz < HSW_HDMI_MIN_PIXEL_CLOCK
		|| pixelClockKHz > HSW_HDMI_MAX_PIXEL_CLOCK) {
		return 0;
	}

	unsigned int r2 = 0, n2 = 0, p = 0;
	hsw_ddi_calculate_wrpll((int)(pixelClockKHz * 1000), &r2, &n2, &p);
	if (p == 0 || r2 == 0 || n2 == 0 || p > 0xff || r2 > 0xff || n2 > 0xff)
		return 0;

	if (_r2 != NULL)
		*_r2 = r2;
	if (_n2 != NULL)
		*_n2 = n2;
	if (_p != NULL)
		*_p = p;

	return kWrpllEnableBit | HSW_WRPLL_REF_LCPLL_2700
		| HSW_WRPLL_FEEDBACK(n2) | HSW_WRPLL_POST(p) | HSW_WRPLL_REFERENCE(r2);
}


addr_t
hsw_port_clk_sel_reg(uint32 ddi)
{
	return (ddi >= 1 && ddi <= 4) ? (HSW_PORT_CLK_SEL_BASE + 4 * ddi) : 0;
}


uint32
hsw_port_clk_sel_value(uint32 wrpllIndex)
{
	if (wrpllIndex == 0)
		return HSW_PORT_CLK_SEL_WRPLL1;
	return wrpllIndex == 1 ? HSW_PORT_CLK_SEL_WRPLL2 : HSW_PORT_CLK_SEL_NONE;
}


addr_t
hsw_trans_clk_sel_reg(uint32 transcoder)
{
	return transcoder <= 2 ? TGL_TRANS_CLK_SEL(transcoder) : 0;
}


uint32
hsw_trans_clk_sel_port(uint32 ddi)
{
	return (ddi >= 1 && ddi <= 4) ? ((ddi + 1) << 29) : 0;
}


addr_t
hsw_ddi_buf_trans_reg(uint32 ddi, uint32 entry)
{
	return (ddi <= 4 && entry <= HSW_DDI_HDMI_TRANS_ENTRY)
		? (HSW_DDI_BUF_TRANS_BASE + 0x60 * ddi + 8 * entry) : 0;
}


addr_t
hsw_wm_pipe_reg(uint32 transcoder)
{
	static const addr_t kRegs[3] = {
		HSW_WM_PIPE_A_REG, HSW_WM_PIPE_B_REG, HSW_WM_PIPE_C_REG
	};
	return transcoder < 3 ? kRegs[transcoder] : 0;
}


addr_t
hsw_wm_linetime_reg(uint32 transcoder)
{
	return transcoder <= 2 ? (HSW_WM_LINETIME_BASE + 4 * transcoder) : 0;
}


uint32
hsw_wm_linetime_value(uint32 hTotal, uint32 pixelClockKHz)
{
	if (hTotal == 0 || pixelClockKHz == 0)
		return 0;

	// Intel Haswell PRM: PIPE_WM_LINETIME bits 8:0 = round(8 * hTotal / MHz)
	uint64 value = ((uint64)hTotal * 8000u + pixelClockKHz / 2) / pixelClockKHz;
	return value > 0x1ffu ? 0x1ffu : (uint32)value;
}


uint32
hsw_trans_ddi_func_ctl(uint32 ddi, uint32 timingFlags, bool enable)
{
	uint32 value = PIPE_DDI_SELECT_PORT(ddi)
		| PIPE_DDI_MODESEL_MODE(PIPE_DDI_MODE_DVI)
		| PIPE_DDI_BPC(PIPE_DDI_8BPC);
	if ((timingFlags & B_POSITIVE_HSYNC) != 0)
		value |= PIPE_DDI_PHSYNC;
	if ((timingFlags & B_POSITIVE_VSYNC) != 0)
		value |= PIPE_DDI_PVSYNC;
	if (enable)
		value |= (uint32)PIPE_DDI_FUNC_CTL_ENABLE;
	return value;
}


uint32
hsw_ddi_buf_ctl(uint32 preservedBits, bool enable)
{
	uint32 value = preservedBits & DDI_BUF_PORT_REVERSAL;
	if (enable) {
		value |= (uint32)DDI_BUF_CTL_ENABLE
			| DDI_BUF_TRANS_SELECT(HSW_DDI_HDMI_TRANS_ENTRY);
	}
	return value;
}


void
hsw_panel_fitter_window(uint32 srcWidth, uint32 srcHeight, uint32 panelWidth,
	uint32 panelHeight, uint32* outX, uint32* outY, uint32* outWidth,
	uint32* outHeight)
{
	uint32 x = 0;
	uint32 y = 0;
	uint32 w = panelWidth;
	uint32 h = panelHeight;

	if (srcWidth > 0 && srcHeight > 0 && panelWidth > 0 && panelHeight > 0) {
		uint64 srcAspect = (uint64)srcWidth * (uint64)panelHeight;
		uint64 panelAspect = (uint64)panelWidth * (uint64)srcHeight;
		if (srcAspect > panelAspect) {
			// Wider source (e.g. 16:9 on 16:10 panel): letterbox top/bottom
			h = (uint32)(((uint64)panelWidth * (uint64)srcHeight) / srcWidth)
				& ~1u;
			if (h == 0 || h > panelHeight)
				h = panelHeight;
			y = (panelHeight - h) / 2;
		} else if (srcAspect < panelAspect) {
			// Narrower source (e.g. 4:3 on 16:10 panel): pillarbox left/right
			w = (uint32)(((uint64)panelHeight * (uint64)srcWidth) / srcHeight)
				& ~1u;
			if (w == 0 || w > panelWidth)
				w = panelWidth;
			x = (panelWidth - w) / 2;
		}
	}

	if (outX != NULL)
		*outX = x;
	if (outY != NULL)
		*outY = y;
	if (outWidth != NULL)
		*outWidth = w;
	if (outHeight != NULL)
		*outHeight = h;
}

uint32
hsw_hpd_enable_bit(uint32 ddi)
{
	switch (ddi) {
		case 1:
			return 1u << 4;
		case 2:
			return 1u << 12;
		case 3:
			return 1u << 20;
		default:
			return 0;
	}
}


uint32
hsw_hpd_live_bit(uint32 ddi)
{
	switch (ddi) {
		case 1:
			return 1u << 21;
		case 2:
			return 1u << 22;
		case 3:
			return 1u << 23;
		default:
			return 0;
	}
}


hsw_hpd_state
hsw_hdmi_hpd_state(const hsw_mmio_ops* ops, uint32 ddi)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL)
		return HSW_HPD_UNKNOWN;

	uint32 enableBit = hsw_hpd_enable_bit(ddi);
	uint32 liveBit = hsw_hpd_live_bit(ddi);
	if (enableBit == 0 || liveBit == 0)
		return HSW_HPD_UNKNOWN;

	uint32 ctl = ops->read32(ops->ctx, SHOTPLUG_CTL_DDI);
	if ((ctl & enableBit) == 0) {
		hsw_write_posted(ops, SHOTPLUG_CTL_DDI,
			(ctl & ~HSW_SHOTPLUG_STATUS_MASK) | enableBit);
		// Live state in SDEISR may not have settled immediately after
		// enabling HPD detection; let the caller fall back on this probe.
		return HSW_HPD_UNKNOWN;
	}
	return (ops->read32(ops->ctx, SDEISR) & liveBit) != 0
		? HSW_HPD_CONNECTED : HSW_HPD_DISCONNECTED;
}


static bool
hsw_hotplug_probe(const hsw_hotplug_probe_ops* probeOps, bool* _edidOk,
	bool* _biosLit)
{
	bool edidOk = false;
	bool canLight = false;
	if (probeOps != NULL && probeOps->read_edid_and_can_light != NULL)
		canLight = probeOps->read_edid_and_can_light(probeOps->ctx, &edidOk);

	bool biosLit = !edidOk && probeOps != NULL
		&& probeOps->has_enabled_transcoder != NULL
		&& probeOps->has_enabled_transcoder(probeOps->ctx);
	if (_edidOk != NULL)
		*_edidOk = edidOk;
	if (_biosLit != NULL)
		*_biosLit = biosLit;
	return (edidOk && canLight) || biosLit;
}


void
hsw_hotplug_step(hsw_hotplug_state* state, hsw_hpd_state hpdState,
	bool otherConnectedDisplays, bool allowTeardown, bool hasPipe,
	const hsw_hotplug_probe_ops* probeOps, hsw_hotplug_result* result)
{
	if (result == NULL)
		return;
	result->changed = false;
	result->clearCachedEdid = false;
	result->teardownHardware = false;
	if (state == NULL)
		return;

	if (hpdState == HSW_HPD_DISCONNECTED) {
		if (!state->valid) {
			bool biosLit = probeOps != NULL
				&& probeOps->has_enabled_transcoder != NULL
				&& probeOps->has_enabled_transcoder(probeOps->ctx);
			state->connected = biosLit;
			state->sawHpdHigh = false;
			state->needsTeardown = false;
			state->lastHpd = (int8)hpdState;
			state->edidRetries = 0;
			state->valid = true;
			result->changed = biosLit;
			return;
		}

		state->lastHpd = (int8)hpdState;
		state->edidRetries = 0;

		if (state->connected) {
			// Keep the last connected display alive across standby/off HPD drops,
			// and keep monitors whose HPD was never seen high (EDID/BIOS fallback).
			if (!state->sawHpdHigh || !otherConnectedDisplays) {
				state->needsTeardown = false;
				return;
			}

			state->connected = false;
			state->sawHpdHigh = false;
			state->needsTeardown = hasPipe;
			result->clearCachedEdid = true;
			result->changed = true;
		}

		if (allowTeardown && state->needsTeardown) {
			state->needsTeardown = false;
			result->teardownHardware = hasPipe;
		}
		return;
	}

	if (hpdState == HSW_HPD_CONNECTED) {
		state->sawHpdHigh = true;
		if (state->valid && state->connected) {
			state->lastHpd = (int8)hpdState;
			state->needsTeardown = false;
			state->edidRetries = 0;
			return;
		}

		if (state->valid && state->lastHpd == (int8)hpdState
			&& state->edidRetries >= HSW_HOTPLUG_EDID_RETRIES) {
			return;
		}
	} else {
		if (state->valid && state->lastHpd == (int8)hpdState)
			return;
		state->edidRetries = 0;
	}

	const bool wasConnected = state->connected;
	const bool nowConnected = hsw_hotplug_probe(probeOps, NULL, NULL);

	state->connected = nowConnected;
	if (nowConnected)
		state->needsTeardown = false;
	state->lastHpd = (int8)hpdState;
	state->valid = true;
	if (hpdState == HSW_HPD_CONNECTED && !nowConnected) {
		if (state->edidRetries < HSW_HOTPLUG_EDID_RETRIES)
			state->edidRetries++;
	} else {
		state->edidRetries = 0;
	}

	result->changed = (wasConnected != nowConnected);
}


bool
hsw_mode_from_edid_timing(const edid1_detailed_timing* timing, uint32 space,
	display_mode* outMode)
{
	if (timing == NULL || outMode == NULL || timing->pixel_clock == 0
		|| timing->h_active < 640 || timing->v_active < 350
		|| timing->h_blank == 0 || timing->v_blank == 0) {
		return false;
	}

	uint32 hTotal = (uint32)timing->h_active + (uint32)timing->h_blank;
	uint32 vTotal = (uint32)timing->v_active + (uint32)timing->v_blank;
	if (hTotal > 0xffffu || vTotal > 0xffffu
		|| (uint32)timing->h_sync_off + (uint32)timing->h_sync_width
			> (uint32)timing->h_blank
		|| (uint32)timing->v_sync_off + (uint32)timing->v_sync_width
			> (uint32)timing->v_blank) {
		return false;
	}

	memset(outMode, 0, sizeof(*outMode));
	outMode->timing.pixel_clock = (uint32)timing->pixel_clock * 10u;
	outMode->timing.h_display = timing->h_active;
	outMode->timing.h_sync_start = timing->h_active + timing->h_sync_off;
	outMode->timing.h_sync_end = outMode->timing.h_sync_start
		+ timing->h_sync_width;
	outMode->timing.h_total = (uint16)hTotal;
	outMode->timing.v_display = timing->v_active;
	outMode->timing.v_sync_start = timing->v_active + timing->v_sync_off;
	outMode->timing.v_sync_end = outMode->timing.v_sync_start
		+ timing->v_sync_width;
	outMode->timing.v_total = (uint16)vTotal;
	if (timing->sync == 3) {
		if ((timing->misc & 1) != 0)
			outMode->timing.flags |= B_POSITIVE_HSYNC;
		if ((timing->misc & 2) != 0)
			outMode->timing.flags |= B_POSITIVE_VSYNC;
	}
	outMode->space = space;
	outMode->virtual_width = timing->h_active;
	outMode->virtual_height = timing->v_active;
	return true;
}

static uint32
hsw_mode_refresh_mhz(const display_mode& mode)
{
	uint64 total = (uint64)mode.timing.h_total * (uint64)mode.timing.v_total;
	if (total == 0)
		return 0;
	return (uint32)(((uint64)mode.timing.pixel_clock * 1000000ULL) / total);
}

bool
hsw_select_preferred_mode(const display_mode* modes, uint32 modeCount,
	uint32 targetSpace, uint32 maxPixelClock, uint16 maxWidth,
	uint16 maxHeight, uint16 targetWidth, uint16 targetHeight,
	display_mode* outMode)
{
	if (modes == NULL || modeCount == 0 || outMode == NULL)
		return false;

	int32 bestIndex = -1;
	int32 bestTier = -1;
	uint64 bestArea = 0;
	uint32 bestRefreshDiff = 0xffffffffu;

	for (uint32 i = 0; i < modeCount; i++) {
		const display_mode& m = modes[i];
		if (m.space != targetSpace)
			continue;
		if (m.timing.h_display == 0 || m.timing.v_display == 0
			|| m.timing.h_total == 0 || m.timing.v_total == 0) {
			continue;
		}
		if (m.virtual_width != m.timing.h_display
			|| m.virtual_height != m.timing.v_display) {
			continue;
		}
		if (maxPixelClock != 0 && m.timing.pixel_clock > maxPixelClock)
			continue;
		if (maxWidth != 0 && m.timing.h_display > maxWidth)
			continue;
		if (maxHeight != 0 && m.timing.v_display > maxHeight)
			continue;

		uint32 refreshMHz = hsw_mode_refresh_mhz(m);
		uint32 refreshDiff = refreshMHz >= 60000u
			? (refreshMHz - 60000u) : (60000u - refreshMHz);
		bool is60Hz = refreshDiff <= 2000u;

		int32 tier = 0;
		if (m.timing.h_display == targetWidth
			&& m.timing.v_display == targetHeight && is60Hz) {
			tier = 3;
		} else if (is60Hz
			&& (targetWidth == 0 || m.timing.h_display <= targetWidth)
			&& (targetHeight == 0 || m.timing.v_display <= targetHeight)) {
			tier = 2;
		} else if (is60Hz) {
			tier = 1;
		}

		uint64 area = (uint64)m.timing.h_display * (uint64)m.timing.v_display;
		bool better = bestIndex < 0
			|| tier > bestTier
			|| (tier == bestTier && area > bestArea)
			|| (tier == bestTier && area == bestArea
				&& refreshDiff < bestRefreshDiff);
		if (better) {
			bestIndex = (int32)i;
			bestTier = tier;
			bestArea = area;
			bestRefreshDiff = refreshDiff;
		}
	}

	if (bestIndex < 0)
		return false;

	*outMode = modes[bestIndex];
	return true;
}

status_t
hsw_select_wrpll(const hsw_mmio_ops* ops, uint32 ddi, uint32* _wrpllIndex)
{
	if (ops == NULL || ops->read32 == NULL || ddi < 1 || ddi > 3
		|| _wrpllIndex == NULL) {
		return B_BAD_VALUE;
	}

	bool usedByOther[2];
	usedByOther[0] = hsw_wrpll_used_by_other_port(ops, ddi,
		HSW_PORT_CLK_SEL_WRPLL1);
	usedByOther[1] = hsw_wrpll_used_by_other_port(ops, ddi,
		HSW_PORT_CLK_SEL_WRPLL2);

	// Reuse this port's own WRPLL when it is not shared with another DDI port.
	uint32 ownSel = ops->read32(ops->ctx, hsw_port_clk_sel_reg(ddi))
		& HSW_PORT_CLK_SEL_MASK;
	if (ownSel == HSW_PORT_CLK_SEL_WRPLL1 && !usedByOther[0]) {
		*_wrpllIndex = 0;
		return B_OK;
	}
	if (ownSel == HSW_PORT_CLK_SEL_WRPLL2 && !usedByOther[1]) {
		*_wrpllIndex = 1;
		return B_OK;
	}

	// Otherwise pick a disabled WRPLL not referenced by any other DDI port.
	for (uint32 i = 0; i < 2; i++) {
		if (usedByOther[i])
			continue;
		uint32 ctl = ops->read32(ops->ctx, hsw_wrpll_ctl_reg(i));
		if ((ctl & kWrpllEnableBit) == 0) {
			*_wrpllIndex = i;
			return B_OK;
		}
	}

	return B_BUSY;
}


bool
hsw_edp_uses_pipe_a(uint32 currentFuncCtl)
{
	uint32 input = currentFuncCtl & HSW_EDP_INPUT_MASK;
	return input == HSW_EDP_INPUT_A_ON || input == HSW_EDP_INPUT_A_ONOFF;
}


uint32
hsw_edp_func_ctl_input(uint32 currentFuncCtl, bool usePanelFitter)
{
	return (currentFuncCtl & ~HSW_EDP_INPUT_MASK)
		| (usePanelFitter ? HSW_EDP_INPUT_A_ONOFF : HSW_EDP_INPUT_A_ON);
}


status_t
hsw_configure_edp_panel_fitter(const hsw_mmio_ops* ops, bool usePanelFitter,
	uint32 srcWidth, uint32 srcHeight, uint32 panelWidth, uint32 panelHeight,
	uint32 panelHTotal, uint32 panelPixelClockKHz)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL
		|| srcWidth == 0 || srcHeight == 0
		|| srcWidth > 0x10000u || srcHeight > 0x10000u) {
		return B_BAD_VALUE;
	}
	if (usePanelFitter && (panelWidth == 0 || panelHeight == 0
			|| panelWidth > 0xffffu || panelHeight > 0xffffu)) {
		return B_BAD_VALUE;
	}

	uint32 currentFunc = ops->read32(ops->ctx, PIPE_DDI_FUNC_CTL_EDP);
	if (!hsw_edp_uses_pipe_a(currentFunc))
		return B_NOT_SUPPORTED;

	uint32 linetime = hsw_wm_linetime_value(panelHTotal, panelPixelClockKHz);
	uint32 desiredFunc = hsw_edp_func_ctl_input(currentFunc, usePanelFitter);
	uint32 desiredPipeSrc = ((srcWidth - 1) << 16) | (srcHeight - 1);
	uint32 desiredPfCtl = usePanelFitter
		? (kPfEnableBit | HSW_PF_FILTER_MED_3x3) : 0;
	uint32 winX = 0;
	uint32 winY = 0;
	uint32 winW = 0;
	uint32 winH = 0;
	if (usePanelFitter) {
		hsw_panel_fitter_window(srcWidth, srcHeight, panelWidth, panelHeight,
			&winX, &winY, &winW, &winH);
	}
	uint32 desiredPfWinPos = (winX << 16) | winY;
	uint32 desiredPfWinSz = (winW << 16) | winH;

	if (desiredFunc == currentFunc
		&& ops->read32(ops->ctx, INTEL_DISPLAY_A_PIPE_SIZE) == desiredPipeSrc
		&& ops->read32(ops->ctx, kPfCtlA) == desiredPfCtl
		&& ops->read32(ops->ctx, kPfWinPosA) == desiredPfWinPos
		&& ops->read32(ops->ctx, kPfWinSzA) == desiredPfWinSz) {
		if (linetime != 0
			&& ops->read32(ops->ctx, HSW_WM_LINETIME_BASE) != linetime) {
			hsw_write_posted(ops, HSW_WM_LINETIME_BASE, linetime);
		}
		return B_OK;
	}

	if (usePanelFitter) {
		status_t status = hsw_enable_power_well(ops);
		if (status != B_OK)
			return status;
	}

	// Drain Plane A before stopping Transcoder eDP so Pipe A -> Panel Fitter A
	// latches the new source/window state cleanly without FIFO underruns.
	uint32 planeCtl = ops->read32(ops->ctx, INTEL_DISPLAY_A_CONTROL);
	bool planeWasEnabled = (planeCtl & (uint32)DISPLAY_CONTROL_ENABLED) != 0;
	if (planeWasEnabled) {
		uint32 surface = ops->read32(ops->ctx, INTEL_DISPLAY_A_SURFACE);
		ops->write32(ops->ctx, INTEL_DISPLAY_A_CONTROL,
			planeCtl & ~(uint32)DISPLAY_CONTROL_ENABLED);
		hsw_write_posted(ops, INTEL_DISPLAY_A_SURFACE, surface);
		if (ops->delay_us != NULL)
			ops->delay_us(ops->ctx, 20000);
	}

	uint32 edpConf = ops->read32(ops->ctx, DDI_SKL_TRANS_CONF_EDP);
	bool transWasEnabled = (edpConf & (uint32)INTEL_PIPE_ENABLED) != 0;
	if (transWasEnabled) {
		ops->write32(ops->ctx, DDI_SKL_TRANS_CONF_EDP,
			edpConf & ~(uint32)INTEL_PIPE_ENABLED);
		if (!hsw_poll_mask(ops, DDI_SKL_TRANS_CONF_EDP,
				(uint32)INTEL_PIPE_STATE, 0, 100, 1000)) {
			// Restore Plane A and Transcoder eDP instead of mutating
			// PIPESRC/PF registers while the transcoder is still running.
			ops->write32(ops->ctx, DDI_SKL_TRANS_CONF_EDP,
				edpConf | (uint32)INTEL_PIPE_ENABLED);
			if (planeWasEnabled) {
				uint32 surface = ops->read32(ops->ctx,
					INTEL_DISPLAY_A_SURFACE);
				ops->write32(ops->ctx, INTEL_DISPLAY_A_CONTROL,
					planeCtl | (uint32)DISPLAY_CONTROL_ENABLED);
				hsw_write_posted(ops, INTEL_DISPLAY_A_SURFACE, surface);
			}
			return B_TIMED_OUT;
		}
	}

	hsw_write_posted(ops, PIPE_DDI_FUNC_CTL_EDP,
		desiredFunc & ~(uint32)PIPE_DDI_FUNC_CTL_ENABLE);

	// Program PIPESRC_A and Panel Fitter A while Transcoder eDP is off;
	// writing PF_WIN_SZ_A last arms the panel fitter double-buffered state.
	ops->write32(ops->ctx, INTEL_DISPLAY_A_PIPE_SIZE, desiredPipeSrc);
	ops->write32(ops->ctx, kPfCtlA, desiredPfCtl);
	ops->write32(ops->ctx, kPfWinPosA, desiredPfWinPos);
	hsw_write_posted(ops, kPfWinSzA, desiredPfWinSz);
	hsw_write_posted(ops, PIPE_DDI_FUNC_CTL_EDP, desiredFunc);

	status_t result = B_OK;
	if (transWasEnabled) {
		ops->write32(ops->ctx, DDI_SKL_TRANS_CONF_EDP,
			edpConf | (uint32)INTEL_PIPE_ENABLED);
		if (!hsw_poll_mask(ops, DDI_SKL_TRANS_CONF_EDP,
				(uint32)INTEL_PIPE_STATE, (uint32)INTEL_PIPE_STATE,
				100, 1000)) {
			result = B_TIMED_OUT;
		}
	}

	if (linetime != 0)
		hsw_write_posted(ops, HSW_WM_LINETIME_BASE, linetime);

	if (planeWasEnabled) {
		uint32 surface = ops->read32(ops->ctx, INTEL_DISPLAY_A_SURFACE);
		ops->write32(ops->ctx, INTEL_DISPLAY_A_CONTROL,
			planeCtl | (uint32)DISPLAY_CONTROL_ENABLED);
		hsw_write_posted(ops, INTEL_DISPLAY_A_SURFACE, surface);
	}

	return result;
}


status_t
hsw_enable_power_well(const hsw_mmio_ops* ops)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL)
		return B_BAD_VALUE;

	uint32 ctl = ops->read32(ops->ctx, HSW_PWR_WELL_CTL2);
	if ((ctl & HSW_PWR_WELL_STATE_ON) != 0)
		return B_OK;

	ops->write32(ops->ctx, HSW_PWR_WELL_CTL2, ctl | HSW_PWR_WELL_ENABLE_REQ);
	return hsw_poll_mask(ops, HSW_PWR_WELL_CTL2, HSW_PWR_WELL_STATE_ON,
		HSW_PWR_WELL_STATE_ON, 200, 100) ? B_OK : B_TIMED_OUT;
}


status_t
hsw_pre_enable_hdmi(const hsw_mmio_ops* ops, uint32 ddi, uint32 transcoder,
	uint32 hTotal, uint32 pixelClockKHz, uint32 timingFlags, uint32 wrpllIndex)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL
		|| ddi < 1 || ddi > 3 || transcoder > 2 || wrpllIndex > 1) {
		return B_BAD_VALUE;
	}

	uint32 wrpllVal = hsw_wrpll_ctl_value(pixelClockKHz, NULL, NULL, NULL);
	if (wrpllVal == 0)
		return B_BAD_VALUE;

	status_t status = hsw_enable_power_well(ops);
	if (status != B_OK)
		return status;

	if (transcoder > 0) {
		addr_t wmReg = hsw_wm_pipe_reg(transcoder);
		if (ops->read32(ops->ctx, wmReg) == 0) {
			uint32 pipeAWm = ops->read32(ops->ctx, HSW_WM_PIPE_A_REG);
			if (pipeAWm != 0)
				ops->write32(ops->ctx, wmReg, pipeAWm);
		}
	}

	addr_t linetimeReg = hsw_wm_linetime_reg(transcoder);
	uint32 linetime = hsw_wm_linetime_value(hTotal, pixelClockKHz);
	if (linetimeReg != 0 && linetime != 0)
		hsw_write_posted(ops, linetimeReg, linetime);

	// Disable the WRPLL before writing new dividers so it is never
	// reprogrammed while running.
	addr_t wrpllReg = hsw_wrpll_ctl_reg(wrpllIndex);
	uint32 currentWrpll = ops->read32(ops->ctx, wrpllReg);
	if ((currentWrpll & kWrpllEnableBit) != 0) {
		hsw_write_posted(ops, wrpllReg, currentWrpll & ~kWrpllEnableBit);
		if (ops->delay_us != NULL)
			ops->delay_us(ops->ctx, 20);
	}

	hsw_write_posted(ops, wrpllReg, wrpllVal);
	if (ops->delay_us != NULL)
		ops->delay_us(ops->ctx, 20);

	hsw_write_posted(ops, hsw_port_clk_sel_reg(ddi),
		hsw_port_clk_sel_value(wrpllIndex));
	hsw_write_posted(ops, hsw_trans_clk_sel_reg(transcoder),
		hsw_trans_clk_sel_port(ddi));
	hsw_write_posted(ops, PIPE_DDI_FUNC_CTL_A + 0x1000 * transcoder,
		hsw_trans_ddi_func_ctl(ddi, timingFlags, false));
	return B_OK;
}


status_t
hsw_finish_enable_hdmi(const hsw_mmio_ops* ops, uint32 ddi, uint32 transcoder,
	uint32 preservedBufCtl)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL
		|| ddi < 1 || ddi > 3 || transcoder > 2) {
		return B_BAD_VALUE;
	}

	addr_t funcReg = PIPE_DDI_FUNC_CTL_A + 0x1000 * transcoder;
	hsw_write_posted(ops, funcReg,
		ops->read32(ops->ctx, funcReg) | (uint32)PIPE_DDI_FUNC_CTL_ENABLE);

	// Best-effort teardown: always proceed through disabling the transcoder,
	// DDI buffer, clock routing, and unshared WRPLL even if a status poll
	// times out.
	addr_t pipeConfReg = INTEL_DISPLAY_A_PIPE_CONTROL + 0x1000 * transcoder;
	uint32 pipeConf = ops->read32(ops->ctx, pipeConfReg);
	pipeConf &= ~(INTEL_PIPE_BPC_MASK | (0x7u << 21));
	pipeConf |= INTEL_PIPE_PROGRESSIVE | (uint32)INTEL_PIPE_ENABLED;
	hsw_write_posted(ops, pipeConfReg, pipeConf);

	addr_t transReg = hsw_ddi_buf_trans_reg(ddi, HSW_DDI_HDMI_TRANS_ENTRY);
	ops->write32(ops->ctx, transReg, HSW_DDI_HDMI_TRANS_LO);
	ops->write32(ops->ctx, transReg + 4, HSW_DDI_HDMI_TRANS_HI);

	addr_t bufCtlReg = DDI_BUF_CTL_A + 0x100 * ddi;
	hsw_write_posted(ops, bufCtlReg, hsw_ddi_buf_ctl(preservedBufCtl, true));
	return hsw_poll_mask(ops, bufCtlReg, DDI_BUF_IS_IDLE, 0, 100, 100)
		? B_OK : B_TIMED_OUT;
}


void
hsw_disable_hdmi(const hsw_mmio_ops* ops, uint32 ddi, uint32 transcoder)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL
		|| ddi < 1 || ddi > 3 || transcoder > 2) {
		return;
	}

	// Best-effort teardown: always proceed through disabling the transcoder,
	// DDI buffer, clock routing, and unshared WRPLL even if a status poll
	// times out.
	addr_t pipeConfReg = INTEL_DISPLAY_A_PIPE_CONTROL + 0x1000 * transcoder;
	ops->write32(ops->ctx, pipeConfReg,
		ops->read32(ops->ctx, pipeConfReg) & ~(uint32)INTEL_PIPE_ENABLED);
	hsw_poll_mask(ops, pipeConfReg, (uint32)INTEL_PIPE_STATE, 0, 100, 1000);

	addr_t funcReg = PIPE_DDI_FUNC_CTL_A + 0x1000 * transcoder;
	ops->write32(ops->ctx, funcReg, ops->read32(ops->ctx, funcReg)
		& ~((uint32)PIPE_DDI_FUNC_CTL_ENABLE | PIPE_DDI_SELECT_MASK
			| PIPE_DDI_MODESEL_MASK));

	addr_t bufCtlReg = DDI_BUF_CTL_A + 0x100 * ddi;
	ops->write32(ops->ctx, bufCtlReg,
		ops->read32(ops->ctx, bufCtlReg) & ~(uint32)DDI_BUF_CTL_ENABLE);
	hsw_poll_mask(ops, bufCtlReg, DDI_BUF_IS_IDLE, DDI_BUF_IS_IDLE, 100, 100);

	ops->write32(ops->ctx, hsw_trans_clk_sel_reg(transcoder), 0);

	addr_t portClkReg = hsw_port_clk_sel_reg(ddi);
	uint32 prevPortClk = ops->read32(ops->ctx, portClkReg)
		& HSW_PORT_CLK_SEL_MASK;
	hsw_write_posted(ops, portClkReg, HSW_PORT_CLK_SEL_NONE);

	// Release the WRPLL if this port was using one and no other DDI port
	// still selects it.
	if ((prevPortClk == HSW_PORT_CLK_SEL_WRPLL1
			|| prevPortClk == HSW_PORT_CLK_SEL_WRPLL2)
		&& !hsw_wrpll_used_by_other_port(ops, ddi, prevPortClk)) {
		uint32 wrpllIndex = prevPortClk == HSW_PORT_CLK_SEL_WRPLL1 ? 0 : 1;
		addr_t wrpllReg = hsw_wrpll_ctl_reg(wrpllIndex);
		uint32 wrpllCtl = ops->read32(ops->ctx, wrpllReg);
		if ((wrpllCtl & kWrpllEnableBit) != 0)
			hsw_write_posted(ops, wrpllReg, wrpllCtl & ~kWrpllEnableBit);
	}
}

void
hsw_set_edp_backlight_power(const hsw_mmio_ops* ops, bool enable,
	hsw_backlight_state* state)
{
	if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL
		|| state == NULL) {
		return;
	}

	if (!enable) {
		if (state->saved)
			return;

		// On LPT PCH, firmware such as Apple EFI may leave backlight PWM
		// driven by the CPU registers before any brightness change. Hand off
		// the live CPU duty cycle to PCH override so we save and restore the
		// real brightness accurately.
		uint32 pchCtl1 = ops->read32(ops->ctx, HSW_BLC_PWM_PCH_CTL1_REG);
		uint32 cpuCtl2 = ops->read32(ops->ctx, HSW_BLC_PWM_CPU_CTL2_REG);
		if ((pchCtl1 & HSW_BLM_PWM_ENABLE) != 0
			&& (pchCtl1 & HSW_BLM_PCH_OVERRIDE_ENABLE) == 0
			&& (cpuCtl2 & HSW_BLM_PWM_ENABLE) != 0) {
			uint32 pchCtl2 = ops->read32(ops->ctx, HSW_BLC_PWM_PCH_CTL2_REG);
			uint32 pchPeriod = pchCtl2 >> 16;
			if (pchPeriod != 0) {
				uint32 cpuDuty = ops->read32(ops->ctx, HSW_BLC_PWM_CPU_CTL_REG)
					& 0xffffu;
				if (cpuDuty > pchPeriod)
					cpuDuty = pchPeriod;
				ops->write32(ops->ctx, HSW_BLC_PWM_PCH_CTL2_REG,
					(pchCtl2 & 0xffff0000u) | cpuDuty);
				ops->write32(ops->ctx, HSW_BLC_PWM_PCH_CTL1_REG,
					pchCtl1 | HSW_BLM_PCH_OVERRIDE_ENABLE);
				ops->write32(ops->ctx, HSW_BLC_PWM_CPU_CTL2_REG,
					cpuCtl2 & ~HSW_BLM_PWM_ENABLE);
			}
		}

		state->pchCtl1 = ops->read32(ops->ctx, HSW_BLC_PWM_PCH_CTL1_REG);
		state->pchCtl2 = ops->read32(ops->ctx, HSW_BLC_PWM_PCH_CTL2_REG);
		state->panelCtl = ops->read32(ops->ctx, HSW_PCH_PANEL_CONTROL_REG);
		state->saved = true;

		// Cut only the backlight enable pin (bit 2) and PWM, leaving panel
		// VDD (bit 0) untouched so eDP link training stays intact on wake.
		uint32 panelOff = (state->panelCtl & ~(0xffff0000u
			| HSW_PANEL_CONTROL_BACKLIGHT)) | HSW_PANEL_REGISTER_UNLOCK;
		hsw_write_posted(ops, HSW_PCH_PANEL_CONTROL_REG, panelOff);
		hsw_write_posted(ops, HSW_BLC_PWM_PCH_CTL1_REG,
			state->pchCtl1 & ~HSW_BLM_PWM_ENABLE);
		hsw_write_posted(ops, HSW_BLC_PWM_PCH_CTL2_REG,
			state->pchCtl2 & 0xffff0000u);
		return;
	}

	if (!state->saved)
		return;

	// Restore PWM duty/period and enable first, then re-assert BKLT_EN.
	hsw_write_posted(ops, HSW_BLC_PWM_PCH_CTL2_REG, state->pchCtl2);
	hsw_write_posted(ops, HSW_BLC_PWM_PCH_CTL1_REG, state->pchCtl1);
	uint32 curPanel = ops->read32(ops->ctx, HSW_PCH_PANEL_CONTROL_REG);
	uint32 panelOn = (curPanel & ~(0xffff0000u | HSW_PANEL_CONTROL_BACKLIGHT))
		| (state->panelCtl & HSW_PANEL_CONTROL_BACKLIGHT)
		| HSW_PANEL_REGISTER_UNLOCK;
	hsw_write_posted(ops, HSW_PCH_PANEL_CONTROL_REG, panelOn);
	state->saved = false;
}


bool
hsw_edp_backlight_should_be_on(bool dpmsOn, bool lidSuppressed)
{
	return dpmsOn && !lidSuppressed;
}
