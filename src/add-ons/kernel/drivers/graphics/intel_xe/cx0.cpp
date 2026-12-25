/*
 * Copyright © 2023-2025 Intel Corporation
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


/*!	The C10 PHY of port B (the HDMI connector on Wildcat Lake), driven over
	its message bus: the PLL for a TMDS clock, the lanes and the HDMI signal
	levels. Port A (the panel) is never addressed: every register written
	here is port B's (xe_phy_b_register()), and write_register() admits
	them only while a port B operation runs.

	Ported from Linux v7.4 (MIT) drivers/gpu/drm/i915/display/
	intel_cx0_phy.c: intel_cx0_bus_reset(), intel_cx0_wait_for_ack(),
	__intel_cx0_read_once(), __intel_cx0_write_once() (with their three
	tries), intel_cx0_rmw(), intel_c10_msgbus_access_begin()/_commit(),
	intel_c10_pll_program(), intel_program_port_clock_ctl(),
	intel_cx0_powerdown_change_sequence(), intel_cx0_setup_powerdown(),
	intel_cx0_phy_lane_reset(), intel_cx0_program_phy_lane(),
	intel_cx0pll_enable(), intel_cx0pll_disable() and
	intel_cx0_phy_set_signal_levels(); the timeouts are Linux's
	(intel_cx0_phy_regs.h). Unlike Linux, a failed step stops the sequence
	and is reported, so that the caller can roll back.
*/


#include "driver.h"

#include <string.h>

#include "intel_xe_regs.h"


#define MSGBUS_TIMEOUT			1000	// us, XELPDP_MSGBUS_TIMEOUT_MS
#define PLL_ENABLE_TIMEOUT		3200	// us
#define PLL_DISABLE_TIMEOUT		20		// us; Linux only warns
#define SOC_READY_TIMEOUT		100		// us
#define RESET_START_TIMEOUT		10		// us
#define RESET_END_TIMEOUT		15000	// us
#define REFCLK_TIMEOUT			10		// us
#define POWERDOWN_TIMEOUT		2000	// us
#define BOTH_LANES				3		// lane mask
#define MSGBUS_TRIES			3


#define PHY_TRACE(x...) \
	do { \
		if (info.clone_debug) \
			TRACE("phy b: " x); \
	} while (false)


//! The MMIO registers of port B's PHY; nothing of port A.
bool
xe_phy_b_register(uint32 offset)
{
	switch (offset) {
		case XE_PORT_M2P_MSGBUS_CTL_B(0):
		case XE_PORT_M2P_MSGBUS_CTL_B(1):
		case XE_PORT_P2M_MSGBUS_STATUS_B(0):
		case XE_PORT_P2M_MSGBUS_STATUS_B(1):
		case XE_PORT_MSGBUS_TIMER_B(0):
		case XE_PORT_MSGBUS_TIMER_B(1):
		case XE_PORT_BUF_CTL1_B:
		case XE_PORT_BUF_CTL2_B:
		case XE_PORT_BUF_CTL3_B:
		case XE_PORT_CLOCK_CTL_B:
		case XE_DDI_CLK_VALFREQ_B:
			return true;
	}
	return false;
}


//	#pragma mark - MMIO helpers


static void
rmw(intel_xe_info& info, uint32 offset, uint32 clear, uint32 set)
{
	write_register(info, offset, (read32(info, offset) & ~clear) | set);
}


/*!	Polls until (register & mask) == value, for at most \a timeout us
	(intel_de_wait_us()); short waits spin, longer ones sleep.
*/
status_t
xe_wait_register(const intel_xe_info& info, uint32 offset, uint32 mask,
	uint32 value, bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	while (true) {
		if ((read32(info, offset) & mask) == value)
			return B_OK;
		if (system_time() > end) {
			// one last look, the thread may have been preempted
			return (read32(info, offset) & mask) == value ? B_OK
				: B_TIMED_OUT;
		}
		if (timeout > 1000)
			snooze(20);
		else
			spin(1);
	}
}


//	#pragma mark - message bus


static void
clear_response(intel_xe_info& info, int lane)
{
	rmw(info, XE_PORT_P2M_MSGBUS_STATUS_B(lane), 0,
		XE_P2M_RESPONSE_READY | XE_P2M_ERROR_SET);
}


static void
bus_reset(intel_xe_info& info, int lane)
{
	write_register(info, XE_PORT_M2P_MSGBUS_CTL_B(lane),
		XE_M2P_TRANSACTION_RESET);
	if (xe_wait_register(info, XE_PORT_M2P_MSGBUS_CTL_B(lane),
			XE_M2P_TRANSACTION_RESET, 0, MSGBUS_TIMEOUT) != B_OK) {
		TRACE("phy b: lane %d: message bus does not come out of reset\n",
			lane);
		return;
	}
	clear_response(info, lane);
}


static status_t
wait_for_ack(intel_xe_info& info, uint32 command, int lane, uint32& _value)
{
	uint32 offset = XE_PORT_P2M_MSGBUS_STATUS_B(lane);
	if (xe_wait_register(info, offset, XE_P2M_RESPONSE_READY,
			XE_P2M_RESPONSE_READY, MSGBUS_TIMEOUT) != B_OK) {
		_value = read32(info, offset);
		PHY_TRACE("lane %d: no ack, status 0x%08" B_PRIx32 "\n", lane, _value);
		bus_reset(info, lane);
		return B_TIMED_OUT;
	}
	_value = read32(info, offset);
	if ((_value & XE_P2M_ERROR_SET) != 0
		|| XE_P2M_COMMAND_TYPE(_value) != command) {
		PHY_TRACE("lane %d: bad ack 0x%08" B_PRIx32 "\n", lane, _value);
		bus_reset(info, lane);
		return B_IO_ERROR;
	}
	return B_OK;
}


static status_t
wait_idle(intel_xe_info& info, int lane)
{
	if (xe_wait_register(info, XE_PORT_M2P_MSGBUS_CTL_B(lane),
			XE_M2P_TRANSACTION_PENDING, 0, MSGBUS_TIMEOUT) != B_OK) {
		bus_reset(info, lane);
		return B_TIMED_OUT;
	}
	return B_OK;
}


static status_t
read_once(intel_xe_info& info, int lane, uint16 address, uint8& _data)
{
	status_t status = wait_idle(info, lane);
	if (status != B_OK)
		return status;
	clear_response(info, lane);
	write_register(info, XE_PORT_M2P_MSGBUS_CTL_B(lane),
		XE_M2P_TRANSACTION_PENDING | XE_M2P_COMMAND_READ
			| XE_M2P_ADDRESS(address));
	uint32 value;
	status = wait_for_ack(info, XE_P2M_COMMAND_READ_ACK, lane, value);
	if (status != B_OK)
		return status;
	clear_response(info, lane);
	_data = XE_P2M_DATA(value);
	return B_OK;
}


static status_t
write_once(intel_xe_info& info, int lane, uint16 address, uint8 data,
	bool committed)
{
	status_t status = wait_idle(info, lane);
	if (status != B_OK)
		return status;
	clear_response(info, lane);
	write_register(info, XE_PORT_M2P_MSGBUS_CTL_B(lane),
		XE_M2P_TRANSACTION_PENDING
			| (committed ? XE_M2P_COMMAND_WRITE_COMMITTED
				: XE_M2P_COMMAND_WRITE_UNCOMMITTED)
			| XE_M2P_DATA(data) | XE_M2P_ADDRESS(address));
	status = wait_idle(info, lane);
	if (status != B_OK)
		return status;
	if (committed) {
		uint32 value;
		status = wait_for_ack(info, XE_P2M_COMMAND_WRITE_ACK, lane, value);
		if (status != B_OK)
			return status;
	} else if ((read32(info, XE_PORT_P2M_MSGBUS_STATUS_B(lane))
			& XE_P2M_ERROR_SET) != 0) {
		bus_reset(info, lane);
		return B_IO_ERROR;
	}
	clear_response(info, lane);
	return B_OK;
}


static status_t
msgbus_read(intel_xe_info& info, int lane, uint16 address, uint8& _data)
{
	status_t status = B_ERROR;
	for (int i = 0; i < MSGBUS_TRIES && status != B_OK; i++)
		status = read_once(info, lane, address, _data);
	if (status != B_OK) {
		TRACE("phy b: lane %d: read 0x%03x failed: %s\n", lane, address,
			strerror(status));
	}
	return status;
}


static status_t
msgbus_write(intel_xe_info& info, uint8 laneMask, uint16 address, uint8 data,
	bool committed)
{
	for (int lane = 0; lane < 2; lane++) {
		if ((laneMask & (1 << lane)) == 0)
			continue;
		PHY_TRACE("lane %d: 0x%03x = 0x%02x%s\n", lane, address, data,
			committed ? "" : " (uncommitted)");
		status_t status = B_ERROR;
		for (int i = 0; i < MSGBUS_TRIES && status != B_OK; i++)
			status = write_once(info, lane, address, data, committed);
		if (status != B_OK) {
			TRACE("phy b: lane %d: write 0x%03x = 0x%02x failed: %s\n", lane,
				address, data, strerror(status));
			return status;
		}
	}
	return B_OK;
}


static status_t
msgbus_rmw(intel_xe_info& info, uint8 laneMask, uint16 address, uint8 clear,
	uint8 set, bool committed)
{
	for (int lane = 0; lane < 2; lane++) {
		if ((laneMask & (1 << lane)) == 0)
			continue;
		uint8 old;
		status_t status = msgbus_read(info, lane, address, old);
		if (status != B_OK)
			return status;
		uint8 value = (old & ~clear) | set;
		if (value != old) {
			status = msgbus_write(info, 1 << lane, address, value, committed);
			if (status != B_OK)
				return status;
		}
	}
	return B_OK;
}


static status_t
access_begin(intel_xe_info& info, uint8 laneMask)
{
	return msgbus_rmw(info, laneMask, XE_C10_VDR_CONTROL1, 0,
		XE_C10_VDR_CTRL_MSGBUS_ACCESS, true);
}


static status_t
access_commit(intel_xe_info& info, uint8 laneMask, bool masterLane)
{
	return msgbus_rmw(info, laneMask, XE_C10_VDR_CONTROL1, 0,
		XE_C10_VDR_CTRL_UPDATE_CFG
			| (masterLane ? XE_C10_VDR_CTRL_MASTER_LANE : 0), true);
}


//	#pragma mark - lanes and power states


static uint32
powerdown_state(uint8 laneMask, uint32 state)
{
	uint32 value = 0;
	for (int lane = 0; lane < 2; lane++) {
		if ((laneMask & (1 << lane)) != 0)
			value |= XE_LANE_POWERDOWN_NEW_STATE(lane, state);
	}
	return value;
}


static uint32
powerdown_update(uint8 laneMask)
{
	uint32 value = 0;
	for (int lane = 0; lane < 2; lane++) {
		if ((laneMask & (1 << lane)) != 0)
			value |= XE_LANE_POWERDOWN_UPDATE(lane);
	}
	return value;
}


static status_t
powerdown_change(intel_xe_info& info, uint8 laneMask, uint32 state)
{
	PHY_TRACE("lanes to power state %" B_PRIu32 "\n", state);
	rmw(info, XE_PORT_BUF_CTL2_B, powerdown_state(BOTH_LANES, 0xf),
		powerdown_state(laneMask, state));
	for (int lane = 0; lane < 2; lane++) {
		if ((laneMask & (1 << lane)) != 0)
			wait_idle(info, lane);
	}
	rmw(info, XE_PORT_BUF_CTL2_B, powerdown_update(BOTH_LANES),
		powerdown_update(laneMask));
	if (xe_wait_register(info, XE_PORT_BUF_CTL2_B, powerdown_update(laneMask),
			0, POWERDOWN_TIMEOUT) != B_OK) {
		TRACE("phy b: power state %" B_PRIu32 " not taken\n", state);
		return B_TIMED_OUT;
	}
	return B_OK;
}


static status_t
lane_reset(intel_xe_info& info)
{
	uint32 pipeReset = XE_LANE_PIPE_RESET(0) | XE_LANE_PIPE_RESET(1);
	uint32 current = XE_LANE_PHY_CURRENT_STATUS(0)
		| XE_LANE_PHY_CURRENT_STATUS(1);

	if (xe_wait_register(info, XE_PORT_BUF_CTL1_B, XE_PORT_BUF_SOC_PHY_READY,
			XE_PORT_BUF_SOC_PHY_READY, SOC_READY_TIMEOUT) != B_OK) {
		TRACE("phy b: not out of SOC reset\n");
		return B_TIMED_OUT;
	}
	rmw(info, XE_PORT_BUF_CTL2_B, pipeReset, pipeReset);
	if (xe_wait_register(info, XE_PORT_BUF_CTL2_B, current, current,
			RESET_START_TIMEOUT) != B_OK) {
		TRACE("phy b: lanes not in reset\n");
		return B_TIMED_OUT;
	}
	rmw(info, XE_PORT_CLOCK_CTL_B,
		XE_PORT_CLOCK_REFCLK_REQUEST(0) | XE_PORT_CLOCK_REFCLK_REQUEST(1),
		XE_PORT_CLOCK_REFCLK_REQUEST(0));
	if (xe_wait_register(info, XE_PORT_CLOCK_CTL_B,
			XE_PORT_CLOCK_REFCLK_ACK(0) | XE_PORT_CLOCK_REFCLK_ACK(1),
			XE_PORT_CLOCK_REFCLK_ACK(0), REFCLK_TIMEOUT) != B_OK) {
		TRACE("phy b: no refclk ack\n");
		return B_TIMED_OUT;
	}
	status_t status = powerdown_change(info, BOTH_LANES, XE_P2_STATE_RESET);
	if (status != B_OK)
		return status;
	// intel_cx0_setup_powerdown()
	rmw(info, XE_PORT_BUF_CTL2_B, XE_POWER_STATE_READY_MASK,
		XE_P2_STATE_READY << 4);
	rmw(info, XE_PORT_BUF_CTL3_B,
		XE_POWER_STATE_ACTIVE_MASK | XE_PLL_LANE_STAGGERING_MASK,
		XE_P0_STATE_ACTIVE);
	rmw(info, XE_PORT_BUF_CTL2_B, pipeReset, 0);
	if (xe_wait_register(info, XE_PORT_BUF_CTL2_B, current, 0,
			RESET_END_TIMEOUT) != B_OK) {
		TRACE("phy b: lanes not out of reset\n");
		return B_TIMED_OUT;
	}
	return B_OK;
}


//	#pragma mark - public


/*!	intel_cx0pll_enable() for a C10 TMDS clock on port B (no lane reversal,
	both lanes owned, four lanes). Stops at the first failed step and
	returns its error; the caller then runs xe_phy_b_pll_disable().
*/
status_t
xe_phy_b_pll_enable(intel_xe_info& info, const xe_c10_state& pll)
{
	TRACE("phy b: PLL for %" B_PRIu32 " kHz\n", pll.port_clock);

	// intel_cx0_phy_transaction_begin(): message bus timer
	for (int lane = 0; lane < 2; lane++) {
		rmw(info, XE_PORT_MSGBUS_TIMER_B(lane), XE_MSGBUS_TIMER_VAL_MASK,
			XE_MSGBUS_TIMER_VAL);
	}

	// 1. clock muxes: no reversal, forward clock ungated, MAXPCLK, no SSC
	rmw(info, XE_PORT_BUF_CTL1_B, XE_PORT_REVERSAL, 0);
	rmw(info, XE_PORT_CLOCK_CTL_B, XE_PORT_LANE1_CLOCK_SELECT
			| XE_PORT_FORWARD_CLOCK_UNGATE | XE_PORT_CLOCK_SELECT_MASK_ALL
			| XE_PORT_SSC_ENABLE_PLLA | XE_PORT_SSC_ENABLE_PLLB,
		XE_PORT_FORWARD_CLOCK_UNGATE | XE_PORT_CLOCK_SELECT_MAXPCLK);

	// 2. PHY out of reset, 3. lanes to "ready"
	status_t status = lane_reset(info);
	if (status == B_OK)
		status = powerdown_change(info, BOTH_LANES, XE_P2_STATE_READY);

	// 5. PLL registers (lane 0), custom width on both lanes, commit
	if (status == B_OK)
		status = access_begin(info, BOTH_LANES);
	for (int i = 0; i < 20 && status == B_OK; i++) {
		status = msgbus_write(info, 1, XE_C10_VDR_PLL(i), pll.pll[i],
			(i % 4) == 0);
	}
	if (status == B_OK)
		status = msgbus_write(info, 1, XE_C10_VDR_CMN(0), pll.cmn, true);
	if (status == B_OK)
		status = msgbus_write(info, 1, XE_C10_VDR_TX(0), pll.tx, true);
	if (status == B_OK) {
		status = msgbus_rmw(info, BOTH_LANES, XE_C10_VDR_CUSTOM_WIDTH, 0x3, 0,
			true);
	}
	if (status == B_OK)
		status = access_commit(info, 1, true);

	// 6. all four transmitters enabled
	if (status == B_OK)
		status = access_begin(info, BOTH_LANES);
	for (int i = 0; i < 4 && status == B_OK; i++) {
		status = msgbus_rmw(info, i < 2 ? 1 : 2,
			XE_CX0_TX_CONTROL(i % 2 + 1, 2), XE_CX0_DISABLE_SINGLE_TX, 0,
			true);
	}
	if (status == B_OK)
		status = access_commit(info, BOTH_LANES, false);
	if (status != B_OK)
		return status;

	// 8. DDI clock, 9./10. PLL request on lane 0, wait for the lock
	write_register(info, XE_DDI_CLK_VALFREQ_B, pll.port_clock);
	rmw(info, XE_PORT_CLOCK_CTL_B,
		XE_PORT_CLOCK_PLL_REQUEST(0) | XE_PORT_CLOCK_PLL_REQUEST(1),
		XE_PORT_CLOCK_PLL_REQUEST(0));
	if (xe_wait_register(info, XE_PORT_CLOCK_CTL_B,
			XE_PORT_CLOCK_PLL_ACK(0) | XE_PORT_CLOCK_PLL_ACK(1),
			XE_PORT_CLOCK_PLL_ACK(0), PLL_ENABLE_TIMEOUT) != B_OK) {
		TRACE("phy b: PLL not locked (PORT_CLOCK_CTL 0x%08" B_PRIx32 ")\n",
			read32(info, XE_PORT_CLOCK_CTL_B));
		return B_TIMED_OUT;
	}

	// 12. Wa_13013502646: HDMI on C10, toggle P0 -> P2 against lane skew
	status = powerdown_change(info, BOTH_LANES, XE_P0_STATE_ACTIVE);
	if (status == B_OK)
		status = powerdown_change(info, BOTH_LANES, XE_P2_STATE_READY);
	if (status == B_OK)
		TRACE("phy b: PLL locked\n");
	return status;
}


/*!	intel_cx0pll_disable(): lanes to the C10 disable state, PLL and refclk
	requests off, DDI clock 0, clock select and forward clock off. Every
	step runs even if one before it failed; returns the first error.
*/
status_t
xe_phy_b_pll_disable(intel_xe_info& info)
{
	TRACE("phy b: PLL off\n");
	status_t status = powerdown_change(info, BOTH_LANES,
		XE_P2PG_STATE_DISABLE);
	rmw(info, XE_PORT_CLOCK_CTL_B,
		XE_PORT_CLOCK_PLL_REQUEST(0) | XE_PORT_CLOCK_PLL_REQUEST(1)
			| XE_PORT_CLOCK_REFCLK_REQUEST(0) | XE_PORT_CLOCK_REFCLK_REQUEST(1),
		0);
	write_register(info, XE_DDI_CLK_VALFREQ_B, 0);
	if (xe_wait_register(info, XE_PORT_CLOCK_CTL_B,
			XE_PORT_CLOCK_PLL_ACK(0) | XE_PORT_CLOCK_PLL_ACK(1)
				| XE_PORT_CLOCK_REFCLK_ACK(0) | XE_PORT_CLOCK_REFCLK_ACK(1),
			0, PLL_DISABLE_TIMEOUT) != B_OK) {
		TRACE("phy b: PLL not unlocked (PORT_CLOCK_CTL 0x%08" B_PRIx32 ")\n",
			read32(info, XE_PORT_CLOCK_CTL_B));
		if (status == B_OK)
			status = B_TIMED_OUT;
	}
	rmw(info, XE_PORT_CLOCK_CTL_B, XE_PORT_CLOCK_SELECT_MASK_ALL, 0);
	rmw(info, XE_PORT_CLOCK_CTL_B, XE_PORT_FORWARD_CLOCK_UNGATE, 0);
	return status;
}


/*!	intel_cx0_phy_set_signal_levels() for HDMI on C10: TX vboost 5, term
	control 6, and on all four lanes the last mtl_c10_trans_dp14 entry
	(vswing 62, no pre- or post-cursor; display >= 14 ignores the VBT's
	HDMI level shifter), then the override enables.
*/
status_t
xe_phy_b_set_hdmi_levels(intel_xe_info& info)
{
	static const uint8 kVswing = 62, kPreCursor = 0, kPostCursor = 0;

	TRACE("phy b: HDMI signal levels\n");
	status_t status = access_begin(info, BOTH_LANES);
	if (status == B_OK) {
		status = msgbus_rmw(info, BOTH_LANES, XE_C10_VDR_CMN(3),
			XE_C10_CMN3_TXVBOOST_MASK, 5 << 5, false);
	}
	if (status == B_OK) {
		status = msgbus_rmw(info, BOTH_LANES, XE_C10_VDR_TX(1),
			XE_C10_TX1_TERMCTL_MASK, 6 << 5, true);
	}
	for (int ln = 0; ln < 4 && status == B_OK; ln++) {
		int lane = ln / 2, tx = ln % 2;
		uint8 mask = lane == 0 ? 1 : 2;
		const uint8 levels[3] = { kPreCursor, kVswing, kPostCursor };
		for (int control = 0; control < 3 && status == B_OK; control++) {
			status = msgbus_rmw(info, mask,
				XE_CX0_VDROVRD_CTL(lane, tx, control), XE_C10_OVRD_LEVEL_MASK,
				levels[control], true);
		}
	}
	if (status == B_OK) {
		status = msgbus_rmw(info, BOTH_LANES, XE_C10_VDR_OVRD, 0,
			XE_C10_VDR_OVRD_TX1 | XE_C10_VDR_OVRD_TX2, true);
	}
	if (status == B_OK)
		status = access_commit(info, BOTH_LANES, false);
	return status;
}
