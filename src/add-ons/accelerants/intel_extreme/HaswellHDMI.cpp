/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure register encoding and bring-up sequencing for Haswell (Gen 7.5)
 * DDI HDMI/DVI outputs. Register bit
 * layouts and programming sequences follow the Intel Haswell Programmer's
 * Reference Manual (Vol 2c & Vol 11) and were cross-checked against
 * MIT-licensed Linux i915; no code was taken from Linux.
 */


#include "HaswellHDMI.h"
#include "pll.h"

#include <Accelerant.h>


static const uint32 kWrpllEnableBit = (uint32)WRPLL_PLL_ENABLE;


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
