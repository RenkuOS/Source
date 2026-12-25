/*
 * Copyright © 2008-2025 Intel Corporation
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


/*!	Read-only probe for the Intel Wildcat Lake display engine (8086:fd80).

	It shows what the firmware left running before any driver changes the
	display. The driver
	- does not reserve the PCI device (the framebuffer driver keeps it),
	- does not access the hardware when it is loaded or opened,
	- never writes PCI configuration space, and writes MMIO only in
	  INTEL_XE_PROBE_READ_DDC_EDID: GMBUS0 and GMBUS1 (gmbus.cpp), through
	  a mapping of the GMBUS page alone (read_ddc_edid()),
	- maps BAR0 read-only and uncached only for the duration of one ioctl,
	  and reads a fixed allow-list of registers. Display registers are read
	  only if the power well that feeds them reports "on" and DC5/DC6 are
	  not enabled, so that no read can hit an unpowered range.
	GGTT entries are read for the lit plane's surface and for fixed sample
	windows (kXeGgttSampleWindows).
	User space (xe_dump) cannot pass register offsets.
*/


#include <Drivers.h>
#include <KernelExport.h>
#include <OS.h>
#include <PCI.h>

#include <boot_item.h>
#include <frame_buffer_console.h>
#include <kernel.h>
#include <lock.h>

#include <stdlib.h>
#include <string.h>

#include "intel_xe_gmbus.h"
#include "intel_xe_probe.h"
#include "intel_xe_regs.h"


#define DRIVER_NAME	"intel_xe_probe"
#define TRACE(x...)	dprintf(DRIVER_NAME ": " x)

//! BAR0 bytes mapped for register reads; covers every allow-listed offset.
#define MMIO_MAP_SIZE	(2 * 1024 * 1024)


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = {
	INTEL_XE_PROBE_DEVICE_NAME,
	NULL
};

static pci_module_info* sPCI;
static pci_info sPCIInfo;
static mutex sLock = MUTEX_INITIALIZER("intel_xe_probe");


struct allowed_reg {
	uint32	offset;
	uint16	gate;
};

//! Stage 1: identification, stolen memory, fuses, power wells, DC state.
static const allowed_reg kBaseRegs[] = {
	{ XE_GMD_ID_DISPLAY, XE_GATE_NONE },
	{ XE_GMD_ID_GRAPHICS, XE_GATE_NONE },
	{ XE_GGC, XE_GATE_NONE },
	{ XE_DSMBASE_LO, XE_GATE_NONE },
	{ XE_DSMBASE_HI, XE_GATE_NONE },
	{ XE_GSMBASE_LO, XE_GATE_NONE },
	{ XE_GSMBASE_HI, XE_GATE_NONE },
	{ XE_STOLEN_RESERVED_LO, XE_GATE_NONE },
	{ XE_STOLEN_RESERVED_HI, XE_GATE_NONE },
	{ XE_SKL_DFSM, XE_GATE_NONE },
	{ XE_SKL_DSSM, XE_GATE_NONE },
	{ XE_FUSE_STATUS, XE_GATE_NONE },
	{ XE_PWR_WELL_CTL1, XE_GATE_NONE },
	{ XE_PWR_WELL_CTL2, XE_GATE_NONE },
	{ XE_PWR_WELL_CTL3, XE_GATE_NONE },
	{ XE_PWR_WELL_CTL4, XE_GATE_NONE },
	{ XE_DC_STATE_EN, XE_GATE_NONE },
	{ XE_DC_STATE_DEBUG, XE_GATE_NONE },
	{ XE_PICA_PW_CTL, XE_GATE_NONE },
};


//! Extra gate: the PICA (PHY/AUX) power well must report on as well.
#define XE_GATE_PICA_FLAG	0x100


static size_t
build_display_list(allowed_reg* list, size_t max)
{
	size_t count = 0;
#define ADD(_offset, _gate) \
	do { \
		if (count < max) { \
			list[count].offset = (_offset); \
			list[count].gate = (_gate); \
			count++; \
		} else \
			dropped++; \
	} while (false)
	size_t dropped = 0;

	// DMC and CDCLK
	ADD(XE_DMC_PROGRAM_START, XE_GATE_PW1);
	ADD(XE_DMC_HTP_SKL, XE_GATE_PW1);
	ADD(XE_DMC_SSP_BASE, XE_GATE_PW1);
	ADD(XE_PIPEDMC_CONTROL, XE_GATE_PW1);
	ADD(XE_CDCLK_CTL, XE_GATE_PW1);
	ADD(XE_CDCLK_SQUASH_CTL, XE_GATE_PW1);
	ADD(XE_CDCLK_PLL_ENABLE, XE_GATE_PW1);

	// Transcoders A and B live in PW_1, transcoder C in PW_2
	// (intel_display_power_map.c: XE3LPD_PW_2_POWER_DOMAINS).
	static const uint32 kTransRegs[] = {
		XE_TRANS_HTOTAL, XE_TRANS_HBLANK, XE_TRANS_HSYNC, XE_TRANS_VTOTAL,
		XE_TRANS_VBLANK, XE_TRANS_VSYNC, XE_PIPE_SRC, XE_TRANS_DATA_M1,
		XE_TRANS_DATA_N1, XE_TRANS_LINK_M1, XE_TRANS_LINK_N1,
		XE_TRANS_DDI_FUNC_CTL, XE_TRANS_DP_TP_CTL
	};
	static const uint16 kTransGate[] = { XE_GATE_PW1, XE_GATE_PW1, XE_GATE_PW2 };
	for (int t = 0; t < 3; t++) {
		for (size_t i = 0; i < B_COUNT_OF(kTransRegs); i++)
			ADD(kTransRegs[i] + t * XE_TRANS_STRIDE, kTransGate[t]);
	}

	// Pipe ranges (0x7x000): TRANSCONF, frame counter, plane 1; scalers.
	static const uint32 kPipeRegs[] = {
		XE_TRANSCONF, XE_PIPE_FRMCOUNT, XE_PLANE_CTL_1, XE_PLANE_STRIDE_1,
		XE_PLANE_POS_1, XE_PLANE_SIZE_1, XE_PLANE_SURF_1, XE_PLANE_OFFSET_1,
		XE_PLANE_SURFLIVE_1
	};
	static const uint16 kPipeGate[] = { XE_GATE_PW_A, XE_GATE_PW_B, XE_GATE_PW_C };
	for (int p = 0; p < 3; p++) {
		for (size_t i = 0; i < B_COUNT_OF(kPipeRegs); i++)
			ADD(kPipeRegs[i] + p * XE_PIPE_STRIDE, kPipeGate[p]);
	}
	static const uint32 kScalers[] = {
		XE_PS_1A_CTRL, XE_PS_2A_CTRL, XE_PS_1B_CTRL, XE_PS_2B_CTRL
	};
	for (size_t i = 0; i < B_COUNT_OF(kScalers); i++) {
		uint16 gate = i < 2 ? XE_GATE_PW_A : XE_GATE_PW_B;
		ADD(kScalers[i], gate);
		ADD(XE_PS_WIN_POS(kScalers[i]), gate);
		ADD(XE_PS_WIN_SZ(kScalers[i]), gate);
	}

	// DDI A/B (PW_1), TC1/TC2 (PW_2); PHY/AUX registers behind PICA.
	ADD(XE_DDI_BUF_CTL_A, XE_GATE_PW1);
	ADD(XE_DDI_BUF_CTL_B, XE_GATE_PW1);
	ADD(XE_DDI_CLK_VALFREQ_A, XE_GATE_PW1);
	ADD(XE_DDI_CLK_VALFREQ_B, XE_GATE_PW1);
	ADD(XE_DDI_BUF_CTL_TC1, XE_GATE_PW2);
	ADD(XE_DDI_BUF_CTL_TC2, XE_GATE_PW2);
	ADD(XE_PORT_BUF_CTL1_A, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_PORT_BUF_CTL1_B, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_PORT_CLOCK_CTL_A, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_PORT_CLOCK_CTL_B, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_AUX_CH_CTL_A, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_AUX_CH_CTL_B, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_AUX_CH_CTL_TC1, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_AUX_CH_CTL_TC2, XE_GATE_PW1 | XE_GATE_PICA_FLAG);

	// South display: panel power sequencers 0/1, backlight PWM 1/2.
	for (int pps = 0; pps < 2; pps++) {
		ADD(XE_PP_STATUS + pps * XE_PPS_STRIDE, XE_GATE_PW1);
		ADD(XE_PP_CONTROL + pps * XE_PPS_STRIDE, XE_GATE_PW1);
		ADD(XE_PP_ON_DELAYS + pps * XE_PPS_STRIDE, XE_GATE_PW1);
		ADD(XE_PP_OFF_DELAYS + pps * XE_PPS_STRIDE, XE_GATE_PW1);
	}
	ADD(XE_BLC_PWM_CTL1, XE_GATE_PW1);
	ADD(XE_BLC_PWM_FREQ1, XE_GATE_PW1);
	ADD(XE_BLC_PWM_DUTY1, XE_GATE_PW1);
	ADD(XE_BLC_PWM_CTL2, XE_GATE_PW1);
	ADD(XE_BLC_PWM_FREQ2, XE_GATE_PW1);
	ADD(XE_BLC_PWM_DUTY2, XE_GATE_PW1);

	// For xe_rehearse: the rest of the eDP bring-up state of pipe A.
	ADD(XE_TRANS_VSYNCSHIFT, XE_GATE_PW1);
	ADD(XE_TRANS_SET_CONTEXT_LATENCY, XE_GATE_PW1);
	ADD(XE_TRANS_DP_MIN_HBLANK_CTL, XE_GATE_PW1);
	ADD(XE_TRANS_MSA_MISC, XE_GATE_PW1);
	ADD(XE_PMDEMAND_REQUEST_0, XE_GATE_PW1);
	ADD(XE_PMDEMAND_REQUEST_1, XE_GATE_PW1);
	ADD(XE_PIPE_MISC_A, XE_GATE_PW_A);
	ADD(XE_PORT_BUF_CTL2_A, XE_GATE_PW1 | XE_GATE_PICA_FLAG);

	// For xe_hdmi_probe: hotplug state and the GMBUS controller. GMBUS2
	// (reading it may take the INUSE semaphore) and GMBUS3 (reading it
	// consumes data) are not read here.
	ADD(XE_SDEISR, XE_GATE_PW1);
	ADD(XE_SHOTPLUG_CTL_DDI, XE_GATE_PW1);
	ADD(XE_SHOTPLUG_CTL_TC, XE_GATE_PW1);
	ADD(XE_SHPD_FILTER_CNT, XE_GATE_PW1);
	ADD(XE_PICAINTERRUPT_ISR, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_GMBUS0, XE_GATE_PW1);
	ADD(XE_GMBUS1, XE_GATE_PW1);
	ADD(XE_GMBUS4, XE_GATE_PW1);
	ADD(XE_GMBUS5, XE_GATE_PW1);

	// For the HDMI rehearsal: the VRR timing generator of transcoders A and
	// B, transcoder B's DDI function 2 and AVI infoframe, pipe B's colour
	// conversion, the display buffer, the watermark latencies and the
	// plane 1 watermarks of pipes A and B, and port B's lane state.
	static const uint32 kVrrRegs[] = {
		XE_TRANS_VRR_CTL, XE_TRANS_VRR_VMAX, XE_TRANS_VRR_STATUS,
		XE_TRANS_VRR_VMIN, XE_TRANS_VRR_FLIPLINE, XE_TRANS_PUSH,
		XE_TRANS_VRR_VSYNC
	};
	for (int t = 0; t < 2; t++) {
		for (size_t i = 0; i < B_COUNT_OF(kVrrRegs); i++)
			ADD(kVrrRegs[i] + t * XE_TRANS_STRIDE, XE_GATE_PW1);
	}
	ADD(XE_TRANS_DDI_FUNC_CTL2 + XE_TRANS_STRIDE, XE_GATE_PW1);
	ADD(XE_TRANS_CLK_SEL_A, XE_GATE_PW1);
	ADD(XE_TRANS_CLK_SEL_A + 4, XE_GATE_PW1);
	ADD(XE_TRANS_SET_CONTEXT_LATENCY + XE_TRANS_STRIDE, XE_GATE_PW1);
	ADD(XE_TRANS_VSYNCSHIFT + XE_TRANS_STRIDE, XE_GATE_PW1);
	ADD(XE_TRANS_DP_MIN_HBLANK_CTL + XE_TRANS_STRIDE, XE_GATE_PW1);
	ADD(XE_VIDEO_DIP_CTL + XE_TRANS_STRIDE, XE_GATE_PW1);
	for (int i = 0; i < 8; i++)
		ADD(XE_VIDEO_DIP_AVI_DATA + XE_TRANS_STRIDE + i * 4, XE_GATE_PW1);
	ADD(XE_PIPE_MISC_A + XE_PIPE_STRIDE, XE_GATE_PW_B);
	static const uint32 kColorRegs[] = {
		XE_PIPE_CSC_MODE_A, XE_PIPE_CSC_COEFF_RY_GY_A, XE_PIPE_CSC_COEFF_BY_A,
		XE_PIPE_CSC_POSTOFF_HI_A, XE_PIPE_CSC_POSTOFF_ME_A,
		XE_PIPE_CSC_POSTOFF_LO_A
	};
	for (size_t i = 0; i < B_COUNT_OF(kColorRegs); i++)
		ADD(kColorRegs[i] + XE_PIPE_CSC_STRIDE, XE_GATE_PW_B);
	ADD(XE_GAMMA_MODE_A + XE_GAMMA_MODE_STRIDE, XE_GATE_PW_B);
	ADD(XE_DBUF_CTL_S1, XE_GATE_PW1);
	ADD(XE_DBUF_CTL_S2, XE_GATE_PW1);
	ADD(XE_DBUF_CTL_S3, XE_GATE_PW1);
	ADD(XE_DBUF_CTL_S4, XE_GATE_PW1);
	ADD(XE_MBUS_CTL, XE_GATE_PW1);
	ADD(XE_MTL_LATENCY_LP0_LP1, XE_GATE_PW1);
	ADD(XE_MTL_LATENCY_LP2_LP3, XE_GATE_PW1);
	ADD(XE_MTL_LATENCY_LP4_LP5, XE_GATE_PW1);
	ADD(XE_MTL_LATENCY_SAGV, XE_GATE_PW1);
	static const uint16 kPlanePipeGate[] = { XE_GATE_PW_A, XE_GATE_PW_B };
	for (int p = 0; p < 2; p++) {
		uint32 base = p * XE_PIPE_STRIDE;
		for (int level = 0; level < 6; level++)
			ADD(XE_PLANE_WM_1(level) + base, kPlanePipeGate[p]);
		ADD(XE_PLANE_WM_TRANS_1 + base, kPlanePipeGate[p]);
		ADD(XE_PLANE_WM_SAGV_1 + base, kPlanePipeGate[p]);
		ADD(XE_PLANE_WM_SAGV_TRANS_1 + base, kPlanePipeGate[p]);
		ADD(XE_PLANE_BUF_CFG_1 + base, kPlanePipeGate[p]);
		ADD(XE_PLANE_MIN_BUF_CFG_1 + base, kPlanePipeGate[p]);
		ADD(XE_CUR_BUF_CFG_A + base, kPlanePipeGate[p]);
	}
	ADD(XE_PORT_BUF_CTL2_B, XE_GATE_PW1 | XE_GATE_PICA_FLAG);
	ADD(XE_PORT_BUF_CTL3_B, XE_GATE_PW1 | XE_GATE_PICA_FLAG);

	// For the HDMI clone: pipe B's scaler phases, the transcoder and pipe
	// extras of the enable sequence, and plane 1B's colour and key registers
	// (plane 1A's colour and pipe A's MBUS credits for comparison).
	ADD(XE_PS_VPHASE(XE_PS_1B_CTRL), XE_GATE_PW_B);
	ADD(XE_PS_HPHASE(XE_PS_1B_CTRL), XE_GATE_PW_B);
	ADD(XE_TRANS_MULT + XE_TRANS_STRIDE, XE_GATE_PW1);
	ADD(XE_CHICKEN_TRANS_A + 4, XE_GATE_PW1);
	ADD(XE_WM_LINETIME_A, XE_GATE_PW1);
	ADD(XE_WM_LINETIME_A + 4, XE_GATE_PW1);
	ADD(XE_PIPE_CHICKEN_A + XE_PIPE_STRIDE, XE_GATE_PW_B);
	ADD(XE_PIPE_MBUS_DBOX_CTL_A, XE_GATE_PW_A);
	ADD(XE_PIPE_MBUS_DBOX_CTL_A + XE_PIPE_STRIDE, XE_GATE_PW_B);
	ADD(XE_PLANE_COLOR_CTL_1, XE_GATE_PW_A);
	ADD(XE_PLANE_COLOR_CTL_1 + XE_PIPE_STRIDE, XE_GATE_PW_B);
	ADD(XE_PLANE_KEYVAL_1 + XE_PIPE_STRIDE, XE_GATE_PW_B);
	ADD(XE_PLANE_KEYMSK_1 + XE_PIPE_STRIDE, XE_GATE_PW_B);
	ADD(XE_PLANE_KEYMAX_1 + XE_PIPE_STRIDE, XE_GATE_PW_B);
#undef ADD

	if (dropped > 0) {
		TRACE("BUG: %" B_PRIuSIZE " registers do not fit the read list\n",
			dropped);
	}
	return count;
}


//	#pragma mark - device access (all read-only)


static uint32
read_config(uint16 offset, uint8 size)
{
	return sPCI->read_pci_config(sPCIInfo.bus, sPCIInfo.device,
		sPCIInfo.function, offset, size);
}


static uint64
bar_base(int index, uint64* _size)
{
	uint64 base = sPCIInfo.u.h0.base_registers[index];
	uint64 size = sPCIInfo.u.h0.base_register_sizes[index];
	if ((sPCIInfo.u.h0.base_register_flags[index] & PCI_address_type)
			== PCI_address_type_64) {
		base |= (uint64)sPCIInfo.u.h0.base_registers[index + 1] << 32;
		size |= (uint64)sPCIInfo.u.h0.base_register_sizes[index + 1] << 32;
	}
	if (_size != NULL)
		*_size = size;
	return base;
}


/*!	Refuses MMIO unless the device answers in D0 with memory decoding on.
	Only reads configuration space.
*/
static status_t
check_device_accessible()
{
	uint16 vendor = read_config(PCI_vendor_id, 2);
	uint16 device = read_config(PCI_device_id, 2);
	if (vendor != sPCIInfo.vendor_id || device != sPCIInfo.device_id) {
		TRACE("config space id %04x:%04x does not match, refusing\n", vendor,
			device);
		return B_DEV_NOT_READY;
	}

	uint16 command = read_config(PCI_command, 2);
	if ((command & PCI_command_memory) == 0) {
		TRACE("memory decoding is off (command 0x%04x), refusing\n", command);
		return B_DEV_NOT_READY;
	}

	uint8 state = PCI_pm_state_d0;
	if (sPCI->get_powerstate(sPCIInfo.bus, sPCIInfo.device,
			sPCIInfo.function, &state) == B_OK && state != PCI_pm_state_d0) {
		TRACE("device is in D%u, refusing\n", state);
		return B_DEV_NOT_READY;
	}

	uint64 size;
	if (bar_base(0, &size) == 0 || size < 16 * 1024 * 1024) {
		TRACE("unexpected BAR0 size 0x%" B_PRIx64 ", refusing\n", size);
		return B_DEV_NOT_READY;
	}
	return B_OK;
}


class MmioWindow {
public:
	MmioWindow()
		:
		fArea(-1),
		fBase(NULL)
	{
	}

	~MmioWindow()
	{
		if (fArea >= 0)
			delete_area(fArea);
	}

	//! Maps BAR0 bytes [offset, offset + size); read-only unless writable.
	status_t Map(uint64 offset, size_t size, bool writable = false)
	{
		phys_addr_t physical = bar_base(0, NULL) + offset;
		fArea = map_physical_memory("intel_xe_probe mmio", physical, size,
			B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
			B_KERNEL_READ_AREA | (writable ? B_KERNEL_WRITE_AREA : 0),
			(void**)&fBase);
		return fArea < 0 ? fArea : B_OK;
	}

	//! Only for a writable mapping; \a offset is relative to its start.
	void Write32(uint32 offset, uint32 value)
	{
		*(volatile uint32*)(fBase + offset) = value;
	}

	uint32 Read32(uint32 offset) const
	{
		return *(volatile uint32*)(fBase + offset);
	}

	uint64 Read64(uint32 offset) const
	{
		// Two 32 bit reads, low dword first, as xe_ggtt does for PTEs.
		uint64 low = Read32(offset);
		uint64 high = Read32(offset + 4);
		return low | (high << 32);
	}

private:
	area_id		fArea;
	uint8*		fBase;
};


struct well_state {
	bool	pw1;
	bool	pw2;
	bool	pwA;
	bool	pwB;
	bool	pwC;
	bool	pica;
	bool	dcEnabled;
	uint32	gmdId;
};


static void
read_well_state(const MmioWindow& mmio, well_state& state)
{
	// The STATE bit reflects the hardware state whoever requested the well;
	// Linux reads it from the driver register (hsw_power_well_enabled()).
	uint32 status = mmio.Read32(XE_PWR_WELL_CTL1)
		| mmio.Read32(XE_PWR_WELL_CTL2);
	state.pw1 = (status & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_1)) != 0;
	state.pw2 = (status & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_2)) != 0;
	state.pwA = (status & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_A)) != 0;
	state.pwB = (status & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_B)) != 0;
	state.pwC = (status & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_C)) != 0;
	state.pica = (mmio.Read32(XE_PICA_PW_CTL) & XE_PICA_POWER_STATUS) != 0;
	state.dcEnabled
		= (mmio.Read32(XE_DC_STATE_EN) & XE_DC_STATE_EN_UPTO_MASK) != 0;
	state.gmdId = mmio.Read32(XE_GMD_ID_DISPLAY);
}


static bool
gate_open(const well_state& state, uint16 gate)
{
	if ((gate & XE_GATE_PICA_FLAG) != 0 && !state.pica)
		return false;

	switch (gate & ~XE_GATE_PICA_FLAG) {
		case XE_GATE_NONE:
			return true;
		case XE_GATE_PW1:
			return state.pw1;
		case XE_GATE_PW2:
			return state.pw1 && state.pw2;
		case XE_GATE_PW_A:
			return state.pw1 && state.pwA;
		case XE_GATE_PW_B:
			return state.pw1 && state.pwB;
		case XE_GATE_PW_C:
			return state.pw1 && state.pw2 && state.pwC;
	}
	return false;
}


static bool
display_ip_supported(uint32 gmdId)
{
	// Only display version 30 (Xe3-LPD, WCL is 30.02) is allow-listed.
	return XE_GMD_ID_ARCH(gmdId) == 30;
}


//	#pragma mark - ioctls


static status_t
get_info(intel_xe_probe_info& info)
{
	memset(&info, 0, sizeof(info));
	info.abi_version = INTEL_XE_PROBE_ABI_VERSION;
	info.vendor_id = sPCIInfo.vendor_id;
	info.device_id = sPCIInfo.device_id;
	info.subsystem_vendor_id = sPCIInfo.u.h0.subsystem_vendor_id;
	info.subsystem_id = sPCIInfo.u.h0.subsystem_id;
	info.revision = sPCIInfo.revision;
	info.bus = sPCIInfo.bus;
	info.device = sPCIInfo.device;
	info.function = sPCIInfo.function;
	info.bar0_base = bar_base(0, &info.bar0_size);
	info.bar2_base = bar_base(2, &info.bar2_size);

	info.pci_command = read_config(PCI_command, 2);
	info.pci_mggc = read_config(XE_PCI_MGGC0, 4);
	info.pci_bdsm = read_config(XE_PCI_BDSM_LO, 4)
		| ((uint64)read_config(XE_PCI_BDSM_HI, 4) << 32);
	info.pci_asls = read_config(XE_PCI_ASLS, 4);

	frame_buffer_boot_info* bootInfo = (frame_buffer_boot_info*)
		get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	if (bootInfo != NULL) {
		info.boot_fb_valid = 1;
		info.boot_fb_physical = bootInfo->physical_frame_buffer;
		info.boot_fb_width = bootInfo->width;
		info.boot_fb_height = bootInfo->height;
		info.boot_fb_depth = bootInfo->depth;
		info.boot_fb_bytes_per_row = bootInfo->bytes_per_row;
	}
	return B_OK;
}


static status_t
read_base(intel_xe_probe_regs& regs)
{
	status_t status = check_device_accessible();
	if (status != B_OK)
		return status;

	MmioWindow mmio;
	status = mmio.Map(0, MMIO_MAP_SIZE);
	if (status != B_OK)
		return status;

	regs.count = 0;
	for (size_t i = 0; i < B_COUNT_OF(kBaseRegs); i++) {
		intel_xe_probe_reg& reg = regs.regs[regs.count++];
		reg.offset = kBaseRegs[i].offset;
		reg.gate = kBaseRegs[i].gate;
		reg.value = mmio.Read32(reg.offset);
		reg.flags = XE_REG_READ;
	}
	TRACE("base: GMD_ID_DISPLAY 0x%08" B_PRIx32 "\n", regs.regs[0].value);
	return B_OK;
}


static status_t
read_display(intel_xe_probe_regs& regs)
{
	status_t status = check_device_accessible();
	if (status != B_OK)
		return status;

	MmioWindow mmio;
	status = mmio.Map(0, MMIO_MAP_SIZE);
	if (status != B_OK)
		return status;

	well_state state;
	read_well_state(mmio, state);
	if (!display_ip_supported(state.gmdId)) {
		TRACE("display: GMD_ID 0x%08" B_PRIx32 " not allow-listed\n",
			state.gmdId);
		return B_NOT_SUPPORTED;
	}

	allowed_reg list[INTEL_XE_PROBE_MAX_REGS];
	size_t count = build_display_list(list, B_COUNT_OF(list));

	regs.count = 0;
	for (size_t i = 0; i < count; i++) {
		intel_xe_probe_reg& reg = regs.regs[regs.count++];
		reg.offset = list[i].offset;
		reg.gate = list[i].gate;
		reg.value = 0;
		if (state.dcEnabled) {
			reg.flags = XE_REG_SKIPPED_DC;
		} else if (!gate_open(state, list[i].gate)) {
			reg.flags = XE_REG_SKIPPED_POWER;
		} else {
			reg.value = mmio.Read32(reg.offset);
			reg.flags = XE_REG_READ;
		}
	}

	// Frame counters again 50 ms later, to show which pipes are running.
	if (!state.dcEnabled) {
		snooze(50000);
		static const uint16 kPipeGate[] = {
			XE_GATE_PW_A, XE_GATE_PW_B, XE_GATE_PW_C
		};
		for (int p = 0; p < 3; p++) {
			if (gate_open(state, kPipeGate[p])) {
				regs.frame_count_later[p]
					= mmio.Read32(XE_PIPE_FRMCOUNT + p * XE_PIPE_STRIDE);
			}
		}
	}

	TRACE("display: %" B_PRIu32 " registers, wells PW1 %d PW2 %d A %d B %d "
		"C %d PICA %d, DC %s\n", regs.count, state.pw1, state.pw2, state.pwA,
		state.pwB, state.pwC, state.pica, state.dcEnabled ? "on" : "off");
	return B_OK;
}


/*!	Reads the GGTT entries behind the surface of the first enabled, linear
	plane 1. The driver picks the range itself; at most 16 MiB of GGTT
	address space are covered.
*/
static status_t
read_ggtt(intel_xe_probe_ggtt& ggtt)
{
	status_t status = check_device_accessible();
	if (status != B_OK)
		return status;

	uint32 surface = 0;
	uint64 bytes = 0;
	{
		MmioWindow mmio;
		status = mmio.Map(0, MMIO_MAP_SIZE);
		if (status != B_OK)
			return status;

		well_state state;
		read_well_state(mmio, state);
		if (!display_ip_supported(state.gmdId) || state.dcEnabled)
			return B_NOT_ALLOWED;

		static const uint16 kPipeGate[] = {
			XE_GATE_PW_A, XE_GATE_PW_B, XE_GATE_PW_C
		};
		for (int p = 0; p < 3 && surface == 0; p++) {
			if (!gate_open(state, kPipeGate[p]))
				continue;
			uint32 base = p * XE_PIPE_STRIDE;
			uint32 control = mmio.Read32(XE_PLANE_CTL_1 + base);
			if ((control & XE_PLANE_CTL_ENABLE) == 0
				|| XE_PLANE_CTL_TILED(control) != 0)
				continue;
			// Linear: stride in 64 byte units, size is (h - 1) << 16 | (w - 1)
			uint32 stride = (mmio.Read32(XE_PLANE_STRIDE_1 + base) & 0xfff) * 64;
			uint32 height = (mmio.Read32(XE_PLANE_SIZE_1 + base) >> 16) + 1;
			surface = mmio.Read32(XE_PLANE_SURF_1 + base) & ~0xfffu;
			bytes = (uint64)stride * height;
		}
	}
	if (surface == 0 || bytes == 0)
		return B_ENTRY_NOT_FOUND;

	uint32 count = (bytes + B_PAGE_SIZE - 1) / B_PAGE_SIZE;
	if (count > INTEL_XE_PROBE_MAX_PTES)
		count = INTEL_XE_PROBE_MAX_PTES;
	uint64 first = surface / B_PAGE_SIZE;
	if ((first + count) * 8 > XE_GGTT_SIZE)
		return B_BAD_VALUE;

	// Map only the pages of the PTE array that hold these entries.
	uint64 pteOffset = first * 8;
	uint64 mapStart = pteOffset & ~(uint64)(B_PAGE_SIZE - 1);
	size_t mapSize = (pteOffset + count * 8 - mapStart + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);

	MmioWindow gtt;
	status = gtt.Map(XE_GGTT_OFFSET_IN_BAR0 + mapStart, mapSize);
	if (status != B_OK)
		return status;

	for (uint32 i = 0; i < count; i++)
		ggtt.ptes[i] = gtt.Read64(pteOffset - mapStart + i * 8);

	ggtt.ggtt_offset = surface;
	ggtt.count = count;
	TRACE("ggtt: %" B_PRIu32 " PTEs from GGTT 0x%08" B_PRIx32 ", first "
		"0x%016" B_PRIx64 "\n", count, surface, ggtt.ptes[0]);
	return B_OK;
}


/*!	Reads the GGTT entries of the fixed sample windows, one page of the
	entry array each, so the value of unused entries can be checked.
*/
static status_t
read_ggtt_windows(intel_xe_probe_ggtt_windows& data)
{
	STATIC_ASSERT(B_COUNT_OF(kXeGgttSampleWindows)
		<= INTEL_XE_PROBE_MAX_WINDOWS);
	STATIC_ASSERT(XE_GGTT_SAMPLE_ENTRIES == INTEL_XE_PROBE_WINDOW_PTES);

	status_t status = check_device_accessible();
	if (status != B_OK)
		return status;

	for (size_t w = 0; w < B_COUNT_OF(kXeGgttSampleWindows); w++) {
		uint32 window = kXeGgttSampleWindows[w];
		uint64 pteOffset = (uint64)window / B_PAGE_SIZE * 8;
			// windows are 2 MiB aligned: one whole page of entries

		MmioWindow gtt;
		status = gtt.Map(XE_GGTT_OFFSET_IN_BAR0 + pteOffset, B_PAGE_SIZE);
		if (status != B_OK)
			return status;
		for (uint32 i = 0; i < INTEL_XE_PROBE_WINDOW_PTES; i++)
			data.ptes[w][i] = gtt.Read64(i * 8);
		data.windows[w] = window;
	}
	data.window_count = B_COUNT_OF(kXeGgttSampleWindows);
	TRACE("ggtt windows: %" B_PRIu32 " x %d entries\n", data.window_count,
		INTEL_XE_PROBE_WINDOW_PTES);
	return B_OK;
}


static status_t
copy_physical(phys_addr_t physical, size_t size, uint8* target)
{
	phys_addr_t pageBase = physical & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	size_t mapSize = (physical - pageBase + size + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	uint8* address;
	area_id area = map_physical_memory("intel_xe_probe opregion", pageBase,
		mapSize, B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA, (void**)&address);
	if (area < 0)
		return area;
	memcpy(target, address + (physical - pageBase), size);
	delete_area(area);
	return B_OK;
}


static status_t
read_opregion(intel_xe_probe_opregion& data)
{
	uint32 asls = read_config(XE_PCI_ASLS, 4);
	if (asls == 0)
		return B_ENTRY_NOT_FOUND;

	status_t status = copy_physical(asls, INTEL_XE_OPREGION_SIZE,
		data.opregion);
	if (status != B_OK)
		return status;
	if (memcmp(data.opregion, XE_OPREGION_SIGNATURE, 16) != 0)
		return B_OK;
	data.opregion_valid = 1;

	uint32 mboxes;
	memcpy(&mboxes, data.opregion + XE_OPREGION_HDR_MBOXES, 4);
	uint8 minor = data.opregion[XE_OPREGION_HDR_OVER + 2];
	uint8 major = data.opregion[XE_OPREGION_HDR_OVER + 3];

	uint64 rvda = 0;
	uint32 rvds = 0;
	if ((mboxes & XE_OPREGION_MBOX_ASLE) != 0) {
		memcpy(&rvda, data.opregion + XE_OPREGION_ASLE_OFFSET + XE_ASLE_RVDA,
			8);
		memcpy(&rvds, data.opregion + XE_OPREGION_ASLE_OFFSET + XE_ASLE_RVDS,
			4);
	}

	if (major >= 2 && rvda != 0 && rvds != 0) {
		// OpRegion 2.1+: RVDA is relative to the OpRegion (intel_opregion.c)
		if (major > 2 || minor >= 1)
			rvda += asls;
		if (rvds > INTEL_XE_VBT_MAX_SIZE)
			rvds = INTEL_XE_VBT_MAX_SIZE;
		data.rvda_physical = rvda;
		status = copy_physical(rvda, rvds, data.vbt);
		if (status != B_OK)
			return status;
		data.vbt_source = 2;
		data.vbt_size = rvds;
		return B_OK;
	}

	uint32 end = (mboxes & XE_OPREGION_MBOX_ASLE_EXT) != 0
		? XE_OPREGION_ASLE_EXT_OFFSET : INTEL_XE_OPREGION_SIZE;
	data.vbt_size = end - XE_OPREGION_VBT_OFFSET;
	memcpy(data.vbt, data.opregion + XE_OPREGION_VBT_OFFSET, data.vbt_size);
	data.vbt_source = 1;
	return B_OK;
}


//	#pragma mark - DDC over GMBUS (the only writes of this driver)


//! Offsets are BAR0 offsets inside the mapped GMBUS page.
static uint32
gmbus_read_register(void* cookie, uint32 offset)
{
	return ((MmioWindow*)cookie)->Read32(offset - XE_GMBUS_PAGE);
}


static void
gmbus_write_register(void* cookie, uint32 offset, uint32 value)
{
	((MmioWindow*)cookie)->Write32(offset - XE_GMBUS_PAGE, value);
}


/*!	Reads the EDID base block, and the first extension block if the base
	block announces one, from the monitor on \a data.pin (gmbus.cpp).

	Writes: GMBUS0 and GMBUS1 only, through a writable mapping of the 4 KiB
	GMBUS page alone, so no other register can be written. Refuses unless
	the display IP is allow-listed, PW1 is on, DC states are off, the pin
	is DDI B's and the controller is idle.
*/
static status_t
read_ddc_edid(intel_xe_probe_edid& data)
{
	STATIC_ASSERT(INTEL_XE_EDID_BLOCK_SIZE == XE_EDID_BLOCK_SIZE
		&& INTEL_XE_EDID_MAX_BLOCKS == XE_EDID_MAX_BLOCKS);

	if (data.pin != XE_GMBUS_PIN_DDI_B)
		return B_NOT_ALLOWED;

	status_t status = check_device_accessible();
	if (status != B_OK)
		return status;

	{
		MmioWindow mmio;
		status = mmio.Map(0, MMIO_MAP_SIZE);
		if (status != B_OK)
			return status;
		well_state state;
		read_well_state(mmio, state);
		if (!display_ip_supported(state.gmdId) || state.dcEnabled
			|| !state.pw1)
			return B_NOT_ALLOWED;
	}

	MmioWindow gmbus;
	status = gmbus.Map(XE_GMBUS_PAGE, B_PAGE_SIZE, true);
	if (status != B_OK)
		return status;

	xe_gmbus_access access = { gmbus_read_register, gmbus_write_register,
		&gmbus };
	status = xe_gmbus_read_edid(&access, data.pin, data.edid, &data.blocks,
		&data.gmbus2);
	TRACE("edid: pin %" B_PRIu32 ", %" B_PRIu32 " blocks, %s (GMBUS2 0x%08"
		B_PRIx32 ")\n", data.pin, data.blocks, strerror(status), data.gmbus2);
	return status;
}


template<typename Type>
static status_t
run_ioctl(void* buffer, size_t length, status_t (*handler)(Type&),
	bool copyIn = false)
{
	if (buffer == NULL || length < sizeof(Type))
		return B_BAD_VALUE;
	if (!IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;

	Type* data = (Type*)calloc(1, sizeof(Type));
	if (data == NULL)
		return B_NO_MEMORY;
	if (copyIn && user_memcpy(data, buffer, sizeof(Type)) != B_OK) {
		free(data);
		return B_BAD_ADDRESS;
	}
	data->abi_version = INTEL_XE_PROBE_ABI_VERSION;

	mutex_lock(&sLock);
	status_t status = handler(*data);
	mutex_unlock(&sLock);

	if (status == B_OK && user_memcpy(buffer, data, sizeof(Type)) != B_OK)
		status = B_BAD_ADDRESS;
	free(data);
	return status;
}


//	#pragma mark - device hooks


static status_t
probe_open(const char* name, uint32 flags, void** _cookie)
{
	*_cookie = NULL;
	return B_OK;
}


static status_t
probe_close(void* cookie)
{
	return B_OK;
}


static status_t
probe_free(void* cookie)
{
	return B_OK;
}


static status_t
probe_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	switch (op) {
		case INTEL_XE_PROBE_GET_INFO:
			return run_ioctl<intel_xe_probe_info>(buffer, length, get_info);
		case INTEL_XE_PROBE_READ_BASE:
			return run_ioctl<intel_xe_probe_regs>(buffer, length, read_base);
		case INTEL_XE_PROBE_READ_DISPLAY:
			return run_ioctl<intel_xe_probe_regs>(buffer, length,
				read_display);
		case INTEL_XE_PROBE_READ_GGTT:
			return run_ioctl<intel_xe_probe_ggtt>(buffer, length, read_ggtt);
		case INTEL_XE_PROBE_READ_OPREGION:
			return run_ioctl<intel_xe_probe_opregion>(buffer, length,
				read_opregion);
		case INTEL_XE_PROBE_READ_GGTT_WINDOWS:
			return run_ioctl<intel_xe_probe_ggtt_windows>(buffer, length,
				read_ggtt_windows);
		case INTEL_XE_PROBE_READ_DDC_EDID:
			return run_ioctl<intel_xe_probe_edid>(buffer, length,
				read_ddc_edid, true);
	}
	return B_DEV_INVALID_IOCTL;
}


static status_t
probe_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
probe_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static device_hooks sHooks = {
	probe_open,
	probe_close,
	probe_free,
	probe_control,
	probe_read,
	probe_write,
};


//	#pragma mark - driver API


//! Looks the device up in the PCI bus manager's cached list; no device access.
static bool
find_xe_device(pci_module_info* pci, pci_info& info)
{
	for (long index = 0; pci->get_nth_pci_info(index, &info) == B_OK;
			index++) {
		if (info.vendor_id == 0x8086
			&& (info.device_id == 0xfd80 || info.device_id == 0xfd81)
			&& info.class_base == PCI_display
			&& (info.header_type & PCI_header_type_mask)
				== PCI_header_type_generic) {
			return true;
		}
	}
	return false;
}


status_t
init_hardware(void)
{
	pci_module_info* pci;
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&pci) != B_OK)
		return B_ERROR;

	pci_info info;
	bool found = find_xe_device(pci, info);
	put_module(B_PCI_MODULE_NAME);
	return found ? B_OK : B_ERROR;
}


status_t
init_driver(void)
{
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPCI) != B_OK)
		return B_ERROR;

	if (!find_xe_device(sPCI, sPCIInfo)) {
		put_module(B_PCI_MODULE_NAME);
		return B_ERROR;
	}

	TRACE("found %04x:%04x rev %02x at %u:%u:%u (not reserved, read-only)\n",
		sPCIInfo.vendor_id, sPCIInfo.device_id, sPCIInfo.revision,
		sPCIInfo.bus, sPCIInfo.device, sPCIInfo.function);
	return B_OK;
}


void
uninit_driver(void)
{
	put_module(B_PCI_MODULE_NAME);
}


const char**
publish_devices(void)
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	if (strcmp(name, INTEL_XE_PROBE_DEVICE_NAME) == 0)
		return &sHooks;
	return NULL;
}
