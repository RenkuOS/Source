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


/*!	xe_dump: prints what the read-only intel_xe_probe driver reports about
	the Intel Wildcat Lake display engine, and ends with a summary of what a
	display driver needs to know: display IP version, where the firmware's
	frame buffer lives, the active output, DMC/DC state, backlight control
	and stolen memory. Never writes to the hardware.

	Usage: xe_dump [-v <vbt-output-file>]
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include "intel_xe_probe.h"
#include "intel_xe_regs.h"


static const char* kDevicePath = "/dev/" INTEL_XE_PROBE_DEVICE_NAME;

static intel_xe_probe_regs sBase;
static intel_xe_probe_regs sDisplay;
static bool sDisplayValid;


static const intel_xe_probe_reg*
find_reg(const intel_xe_probe_regs& regs, uint32 offset)
{
	for (uint32 i = 0; i < regs.count; i++) {
		if (regs.regs[i].offset == offset)
			return &regs.regs[i];
	}
	return NULL;
}


static uint32
base_reg(uint32 offset)
{
	const intel_xe_probe_reg* reg = find_reg(sBase, offset);
	return reg != NULL ? reg->value : 0;
}


//! Returns false (and the reason in \a _why) if the register was not read.
static bool
display_reg(uint32 offset, uint32& value, const char** _why = NULL)
{
	value = 0;
	const intel_xe_probe_reg* reg = sDisplayValid
		? find_reg(sDisplay, offset) : NULL;
	const char* why = "not read";
	if (reg != NULL) {
		if ((reg->flags & XE_REG_READ) != 0) {
			value = reg->value;
			return true;
		}
		if ((reg->flags & XE_REG_SKIPPED_DC) != 0)
			why = "skipped: DC5/DC6 enabled";
		else if ((reg->flags & XE_REG_SKIPPED_POWER) != 0)
			why = "skipped: power well off";
	}
	if (_why != NULL)
		*_why = why;
	return false;
}


static void
print_reg(const char* name, uint32 offset)
{
	uint32 value;
	const char* why;
	if (display_reg(offset, value, &why))
		printf("  %-22s [0x%06" B_PRIx32 "] = 0x%08" B_PRIx32 "\n", name,
			offset, value);
	else
		printf("  %-22s [0x%06" B_PRIx32 "]   (%s)\n", name, offset, why);
}


static const char*
yes_no(bool value)
{
	return value ? "yes" : "no";
}


//	#pragma mark - identification, stolen memory, power


static uint64
stolen_size_from_gms(uint32 gms)
{
	// xe_ttm_stolen_mgr.c, detect_lmembar_integrated()
	if (gms <= 0x04)
		return (uint64)gms * 32 * 1024 * 1024;
	if (gms >= 0xf0 && gms <= 0xfe)
		return (uint64)(gms - 0xf0 + 1) * 4 * 1024 * 1024;
	return 0;
}


static uint64
wopcm_size(uint32 field)
{
	// xe_ttm_stolen_mgr.c, get_wopcm_size()
	if (field == 5 || field == 6)
		return (uint64)(1u << (field - 1)) * 1024 * 1024;
	if (field <= 3)
		return (uint64)(1u << field) * 1024 * 1024;
	return 0;
}


static void
print_info(const intel_xe_probe_info& info)
{
	printf("== PCI\n");
	printf("  device %04x:%04x rev %02x subsystem %04x:%04x at %u:%u:%u\n",
		info.vendor_id, info.device_id, info.revision,
		info.subsystem_vendor_id, info.subsystem_id, info.bus, info.device,
		info.function);
	printf("  BAR0 0x%" B_PRIx64 " size 0x%" B_PRIx64 ", BAR2 0x%" B_PRIx64
		" size 0x%" B_PRIx64 "\n", info.bar0_base, info.bar0_size,
		info.bar2_base, info.bar2_size);
	printf("  command 0x%04x (memory decode %s, bus master %s)\n",
		info.pci_command, yes_no(info.pci_command & 0x2),
		yes_no(info.pci_command & 0x4));
	printf("  config MGGC0 0x%08" B_PRIx32 " BDSM 0x%016" B_PRIx64
		" ASLS 0x%08" B_PRIx32 "\n", info.pci_mggc, info.pci_bdsm,
		info.pci_asls);

	printf("== EFI frame buffer (FRAME_BUFFER_BOOT_INFO)\n");
	if (!info.boot_fb_valid) {
		printf("  not present\n");
		return;
	}
	printf("  physical 0x%" B_PRIx64 " %" B_PRId32 "x%" B_PRId32 " depth %"
		B_PRId32 " bytes_per_row %" B_PRId32 " (size 0x%" B_PRIx64 ")\n",
		info.boot_fb_physical, info.boot_fb_width, info.boot_fb_height,
		info.boot_fb_depth, info.boot_fb_bytes_per_row,
		(uint64)info.boot_fb_bytes_per_row * info.boot_fb_height);
	if (info.boot_fb_physical >= info.bar2_base
		&& info.boot_fb_physical < info.bar2_base + info.bar2_size) {
		printf("  -> inside BAR2 at offset 0x%" B_PRIx64 "\n",
			info.boot_fb_physical - info.bar2_base);
	} else
		printf("  -> not inside BAR2\n");
}


static bool
print_base(const intel_xe_probe_info& info)
{
	printf("== Identification\n");
	uint32 gmd = base_reg(XE_GMD_ID_DISPLAY);
	uint32 gmdGt = base_reg(XE_GMD_ID_GRAPHICS);
	printf("  GMD_ID_DISPLAY 0x%08" B_PRIx32 " -> display ver %" B_PRIu32
		".%02" B_PRIu32 " step %" B_PRIu32 "\n", gmd, XE_GMD_ID_ARCH(gmd),
		XE_GMD_ID_RELEASE(gmd), XE_GMD_ID_STEP(gmd));
	printf("  GMD_ID (graphics) 0x%08" B_PRIx32 " -> graphics ver %" B_PRIu32
		".%02" B_PRIu32 " step %" B_PRIu32 "\n", gmdGt, XE_GMD_ID_ARCH(gmdGt),
		XE_GMD_ID_RELEASE(gmdGt), XE_GMD_ID_STEP(gmdGt));

	uint32 dfsm = base_reg(XE_SKL_DFSM);
	uint32 dssm = base_reg(XE_SKL_DSSM);
	static const char* kRefclk[] = { "24", "19.2", "38.4", "?", "?", "?",
		"?", "?" };
	printf("  DFSM 0x%08" B_PRIx32 ": pipe A fused off %s, B %s, C %s, DMC "
		"disabled %s\n", dfsm, yes_no(dfsm & XE_DFSM_PIPE_A_DISABLE),
		yes_no(dfsm & XE_DFSM_PIPE_B_DISABLE),
		yes_no(dfsm & XE_DFSM_PIPE_C_DISABLE),
		yes_no(dfsm & XE_DFSM_DMC_DISABLE));
	printf("  DSSM 0x%08" B_PRIx32 ": CDCLK PLL reference %s MHz\n", dssm,
		kRefclk[XE_DSSM_REFCLK(dssm)]);

	printf("== Stolen memory / GGTT\n");
	uint32 ggc = base_reg(XE_GGC);
	uint64 dsm = base_reg(XE_DSMBASE_LO)
		| ((uint64)base_reg(XE_DSMBASE_HI) << 32);
	uint64 gsm = base_reg(XE_GSMBASE_LO)
		| ((uint64)base_reg(XE_GSMBASE_HI) << 32);
	uint64 reserved = base_reg(XE_STOLEN_RESERVED_LO)
		| ((uint64)base_reg(XE_STOLEN_RESERVED_HI) << 32);
	uint32 gms = XE_GGC_GMS(ggc);
	uint64 dsmSize = stolen_size_from_gms(gms);
	uint64 wopcm = wopcm_size(XE_WOPCM_SIZE_FIELD(reserved));
	printf("  GGC 0x%08" B_PRIx32 ": GGMS %" B_PRIu32 " (%s), GMS 0x%02"
		B_PRIx32 " -> DSM %" B_PRIu64 " MiB\n", ggc, XE_GGC_GGMS(ggc),
		XE_GGC_GGMS(ggc) == 3 ? "8 MiB GTT, as expected" : "UNEXPECTED",
		gms, dsmSize >> 20);
	printf("  DSMBASE 0x%016" B_PRIx64 " (base 0x%" B_PRIx64 ")\n", dsm,
		dsm & XE_BDSM_MASK);
	printf("  GSMBASE 0x%016" B_PRIx64 "\n", gsm);
	printf("  STOLEN_RESERVED 0x%016" B_PRIx64 " -> WOPCM %" B_PRIu64
		" MiB at the top of DSM\n", reserved, wopcm >> 20);
	if (dsmSize > wopcm) {
		printf("  usable stolen (DSM - WOPCM) %" B_PRIu64 " MiB; CPU window "
			"BAR2+8 MiB = 0x%" B_PRIx64 "..0x%" B_PRIx64 "\n",
			(dsmSize - wopcm) >> 20, info.bar2_base + 0x800000,
			info.bar2_base + 0x800000 + dsmSize - wopcm);
	}

	printf("== Power wells / DC state\n");
	uint32 fuse = base_reg(XE_FUSE_STATUS);
	printf("  FUSE_STATUS 0x%08" B_PRIx32 ": download done %s, PG0 dist %s, "
		"PG1 dist %s, PG2 dist %s\n", fuse,
		yes_no(fuse & XE_FUSE_DOWNLOAD_STATUS),
		yes_no(fuse & XE_FUSE_PG_DIST_STATUS(0)),
		yes_no(fuse & XE_FUSE_PG_DIST_STATUS(1)),
		yes_no(fuse & XE_FUSE_PG_DIST_STATUS(2)));
	uint32 ctl[4] = { base_reg(XE_PWR_WELL_CTL1), base_reg(XE_PWR_WELL_CTL2),
		base_reg(XE_PWR_WELL_CTL3), base_reg(XE_PWR_WELL_CTL4) };
	printf("  PWR_WELL_CTL bios 0x%08" B_PRIx32 " driver 0x%08" B_PRIx32
		" kvmr 0x%08" B_PRIx32 " debug 0x%08" B_PRIx32 "\n", ctl[0], ctl[1],
		ctl[2], ctl[3]);
	static const struct { const char* name; int index; } kWells[] = {
		{ "PW_1", XE_PW_IDX_PW_1 }, { "PW_2", XE_PW_IDX_PW_2 },
		{ "PW_A", XE_PW_IDX_PW_A }, { "PW_B", XE_PW_IDX_PW_B },
		{ "PW_C", XE_PW_IDX_PW_C },
	};
	for (size_t i = 0; i < B_COUNT_OF(kWells); i++) {
		int index = kWells[i].index;
		bool on = ((ctl[0] | ctl[1]) & XE_PWR_WELL_CTL_STATE(index)) != 0;
		printf("    %-5s %-3s requested by:%s%s%s%s\n", kWells[i].name,
			on ? "ON" : "off",
			(ctl[0] & XE_PWR_WELL_CTL_REQ(index)) ? " bios" : "",
			(ctl[1] & XE_PWR_WELL_CTL_REQ(index)) ? " driver" : "",
			(ctl[2] & XE_PWR_WELL_CTL_REQ(index)) ? " kvmr" : "",
			(ctl[3] & XE_PWR_WELL_CTL_REQ(index)) ? " debug" : "");
	}
	uint32 pica = base_reg(XE_PICA_PW_CTL);
	printf("  PICA_PW_CTL 0x%08" B_PRIx32 ": request %s, status %s\n", pica,
		yes_no(pica & XE_PICA_POWER_REQUEST),
		yes_no(pica & XE_PICA_POWER_STATUS));
	uint32 dc = base_reg(XE_DC_STATE_EN);
	static const char* kDc[] = { "disabled", "up to DC5", "up to DC6",
		"up to DC3CO" };
	printf("  DC_STATE_EN 0x%08" B_PRIx32 ": %s, DC9 %s; DC_STATE_DEBUG 0x%08"
		B_PRIx32 "\n", dc, kDc[dc & XE_DC_STATE_EN_UPTO_MASK],
		yes_no(dc & XE_DC_STATE_EN_DC9), base_reg(XE_DC_STATE_DEBUG));

	// Sanity checks before any display register is read.
	bool ok = true;
	if (XE_GMD_ID_ARCH(gmd) != 30) {
		printf("STOP: unexpected display IP (expected 30.x)\n");
		ok = false;
	}
	for (int i = 0; i < 4; i++) {
		if (ctl[i] == 0xffffffff) {
			printf("STOP: power well control registers read as all ones\n");
			ok = false;
			break;
		}
	}
	if (((ctl[0] | ctl[1]) & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_1)) == 0) {
		printf("STOP: PW_1 reported off\n");
		ok = false;
	}
	return ok;
}


//	#pragma mark - display engine


static uint32
cdclk_khz(uint32& refKhz, uint32& vcoKhz)
{
	static const uint32 kRef[] = { 24000, 19200, 38400 };
	uint32 dssmField = XE_DSSM_REFCLK(base_reg(XE_SKL_DSSM));
	refKhz = dssmField < 3 ? kRef[dssmField] : 0;
	vcoKhz = 0;

	uint32 pll, ctl, squash;
	if (!display_reg(XE_CDCLK_PLL_ENABLE, pll)
		|| !display_reg(XE_CDCLK_CTL, ctl)
		|| !display_reg(XE_CDCLK_SQUASH_CTL, squash))
		return 0;
	// intel_cdclk.c, bxt_de_pll_readout() / bxt_get_cdclk()
	if ((pll & XE_CDCLK_PLL_ENABLE_BIT) == 0 || (pll & XE_CDCLK_PLL_LOCK) == 0)
		return refKhz / 2;
	vcoKhz = XE_CDCLK_PLL_RATIO(pll) * refKhz;
	static const uint32 kDiv[] = { 2, 3, 4, 8 };
	uint32 div = kDiv[XE_CDCLK_CD2X_DIV(ctl)];
	if ((squash & (1u << 31)) != 0) {
		uint32 size = ((squash >> 24) & 0xf) + 1;
		uint32 waveform = (squash & 0xffff) >> (16 - size);
		uint32 ones = 0;
		for (; waveform != 0; waveform >>= 1)
			ones += waveform & 1;
		return (uint32)(((uint64)ones * vcoKhz + size * div / 2)
			/ (size * div));
	}
	return (vcoKhz + div / 2) / div;
}


struct pipe_summary {
	bool	transcoderEnabled;
	bool	ddiEnabled;
	int		port;		// -1 none, 0 A, 1 B, 3 TC1, 4 TC2
	int		mode;
	int		lanes;
	int		hActive, vActive, hTotal, vTotal;
	bool	planeEnabled;
	uint32	planeControl;
	uint32	planeSurface;
	uint32	strideBytes;
	int		planeWidth, planeHeight;
	uint32	linkM, linkN, dataM, dataN;
	bool	running;
};

static pipe_summary sPipes[3];


static const char*
port_name(int port)
{
	switch (port) {
		case 0: return "DDI A";
		case 1: return "DDI B";
		case 3: return "DDI TC1";
		case 4: return "DDI TC2";
		case -1: return "none";
	}
	return "unknown";
}


static const char*
plane_format_name(uint32 format)
{
	// skl_universal_plane_regs.h, icl+ 5 bit field (SKL values << 1)
	switch (format) {
		case 0x08: return "XRGB8888 (4:4:4 8 bpc)";
		case 0x04: return "XRGB2101010";
		case 0x0c: return "XRGB16161616F";
		case 0x1c: return "RGB565";
		case 0x18: return "indexed";
		case 0x00: return "YUV422";
		case 0x02: return "NV12";
	}
	return "other";
}


static const char*
tiling_name(uint32 tiling)
{
	switch (tiling) {
		case 0: return "linear";
		case 1: return "X";
		case 4: return "Y";
		case 5: return "Tile4";
	}
	return "other";
}


static void
print_transcoder(int t)
{
	static const char* kMode[] = { "HDMI", "DVI", "DP SST", "DP MST",
		"FDI/128b132b", "?", "?", "?" };
	static const char* kBpc[] = { "8", "10", "6", "12", "?", "?", "?", "?" };
	pipe_summary& pipe = sPipes[t];
	uint32 base = t * XE_TRANS_STRIDE;
	printf("-- transcoder %c\n", 'A' + t);

	uint32 ddi, value;
	const char* why;
	if (!display_reg(XE_TRANS_DDI_FUNC_CTL + base, ddi, &why)) {
		printf("  TRANS_DDI_FUNC_CTL (%s)\n", why);
		return;
	}
	pipe.ddiEnabled = (ddi & XE_TRANS_DDI_FUNC_ENABLE) != 0;
	pipe.port = (int)XE_TRANS_DDI_PORT(ddi) - 1;
	pipe.mode = XE_TRANS_DDI_MODE(ddi);
	pipe.lanes = XE_TRANS_DDI_PORT_WIDTH(ddi);
	printf("  TRANS_DDI_FUNC_CTL 0x%08" B_PRIx32 ": enabled %s, port %s, mode "
		"%s, %s bpc, x%d\n", ddi, yes_no(pipe.ddiEnabled),
		port_name(pipe.port), kMode[pipe.mode], kBpc[XE_TRANS_DDI_BPC(ddi)],
		pipe.lanes);

	uint32 h, hb, hs, v, vb, vs, src;
	if (display_reg(XE_TRANS_HTOTAL + base, h)
		&& display_reg(XE_TRANS_HBLANK + base, hb)
		&& display_reg(XE_TRANS_HSYNC + base, hs)
		&& display_reg(XE_TRANS_VTOTAL + base, v)
		&& display_reg(XE_TRANS_VBLANK + base, vb)
		&& display_reg(XE_TRANS_VSYNC + base, vs)
		&& display_reg(XE_PIPE_SRC + base, src)) {
		pipe.hActive = (h & 0xffff) + 1;
		pipe.hTotal = (h >> 16) + 1;
		pipe.vActive = (v & 0xffff) + 1;
		pipe.vTotal = (v >> 16) + 1;
		printf("  H active %d total %d blank %" B_PRIu32 "-%" B_PRIu32
			" sync %" B_PRIu32 "-%" B_PRIu32 "\n", pipe.hActive, pipe.hTotal,
			(hb & 0xffff) + 1, (hb >> 16) + 1, (hs & 0xffff) + 1,
			(hs >> 16) + 1);
		printf("  V active %d total %d blank %" B_PRIu32 "-%" B_PRIu32
			" sync %" B_PRIu32 "-%" B_PRIu32 "\n", pipe.vActive, pipe.vTotal,
			(vb & 0xffff) + 1, (vb >> 16) + 1, (vs & 0xffff) + 1,
			(vs >> 16) + 1);
		printf("  PIPESRC %" B_PRIu32 "x%" B_PRIu32 "\n", (src >> 16) + 1,
			(src & 0xffff) + 1);
	}
	if (display_reg(XE_TRANS_DATA_M1 + base, pipe.dataM)
		&& display_reg(XE_TRANS_DATA_N1 + base, pipe.dataN)
		&& display_reg(XE_TRANS_LINK_M1 + base, pipe.linkM)
		&& display_reg(XE_TRANS_LINK_N1 + base, pipe.linkN)) {
		printf("  DATA M/N 0x%06" B_PRIx32 "/0x%06" B_PRIx32 " TU %" B_PRIu32
			", LINK M/N 0x%06" B_PRIx32 "/0x%06" B_PRIx32 "\n",
			pipe.dataM & XE_DATA_LINK_M_N_MASK, pipe.dataN,
			XE_TU_SIZE(pipe.dataM), pipe.linkM, pipe.linkN);
	}
	if (display_reg(XE_TRANS_DP_TP_CTL + base, value)) {
		static const char* kTrain[] = { "pattern 1", "pattern 2", "idle",
			"normal", "pattern 3", "pattern 4", "?", "?" };
		printf("  DP_TP_CTL 0x%08" B_PRIx32 ": enabled %s, %s, training %s\n",
			value, yes_no(value & XE_DP_TP_CTL_ENABLE),
			(value & XE_DP_TP_CTL_MST) ? "MST" : "SST",
			kTrain[XE_DP_TP_CTL_TRAIN(value)]);
	}
}


static void
print_pipe(int p)
{
	pipe_summary& pipe = sPipes[p];
	uint32 base = p * XE_PIPE_STRIDE;
	printf("-- pipe %c\n", 'A' + p);

	uint32 conf, frames;
	const char* why;
	if (!display_reg(XE_TRANSCONF + base, conf, &why)) {
		printf("  TRANSCONF (%s)\n", why);
		return;
	}
	pipe.transcoderEnabled = (conf & XE_TRANSCONF_ENABLE) != 0;
	printf("  TRANSCONF 0x%08" B_PRIx32 ": enable %s, state %s\n", conf,
		yes_no(conf & XE_TRANSCONF_ENABLE),
		yes_no(conf & XE_TRANSCONF_STATE_ENABLE));
	if (display_reg(XE_PIPE_FRMCOUNT + base, frames)) {
		uint32 later = sDisplay.frame_count_later[p];
		pipe.running = later != frames;
		printf("  frame counter %" B_PRIu32 " -> %" B_PRIu32 " after 50 ms "
			"(%s)\n", frames, later, pipe.running ? "running" : "not moving");
	}

	uint32 control, stride, pos, size, surf, offset, live;
	if (display_reg(XE_PLANE_CTL_1 + base, control)
		&& display_reg(XE_PLANE_STRIDE_1 + base, stride)
		&& display_reg(XE_PLANE_POS_1 + base, pos)
		&& display_reg(XE_PLANE_SIZE_1 + base, size)
		&& display_reg(XE_PLANE_SURF_1 + base, surf)
		&& display_reg(XE_PLANE_OFFSET_1 + base, offset)
		&& display_reg(XE_PLANE_SURFLIVE_1 + base, live)) {
		pipe.planeEnabled = (control & XE_PLANE_CTL_ENABLE) != 0;
		pipe.planeControl = control;
		pipe.planeSurface = surf & ~0xfffu;
		uint32 tiling = XE_PLANE_CTL_TILED(control);
		// linear strides are in 64 byte units, tiled in tiles (not decoded)
		pipe.strideBytes = (stride & 0xfff) * (tiling == 0 ? 64 : 0);
		pipe.planeWidth = (size & 0xffff) + 1;
		pipe.planeHeight = (size >> 16) + 1;
		printf("  PLANE_CTL_1 0x%08" B_PRIx32 ": enabled %s, format 0x%02"
			B_PRIx32 " %s, %s, tiling %s, rotation %" B_PRIu32 ", render "
			"decompression %s\n", control, yes_no(pipe.planeEnabled),
			XE_PLANE_CTL_FORMAT(control),
			plane_format_name(XE_PLANE_CTL_FORMAT(control)),
			(control & XE_PLANE_CTL_ORDER_RGBX) ? "RGBX order" : "BGRX order",
			tiling_name(tiling), XE_PLANE_CTL_ROTATE(control) * 90,
			yes_no(control & XE_PLANE_CTL_DECOMPRESSION));
		printf("  PLANE_STRIDE 0x%08" B_PRIx32 " (%" B_PRIu32 " bytes), SIZE "
			"%dx%d, POS %" B_PRIu32 ",%" B_PRIu32 ", OFFSET %" B_PRIu32 ",%"
			B_PRIu32 "\n", stride, pipe.strideBytes, pipe.planeWidth,
			pipe.planeHeight, pos & 0xffff, pos >> 16, offset & 0xffff,
			offset >> 16);
		printf("  PLANE_SURF 0x%08" B_PRIx32 " (GGTT 0x%08" B_PRIx32 "), "
			"SURFLIVE 0x%08" B_PRIx32 "\n", surf, pipe.planeSurface, live);
	}

	if (p < 2) {
		uint32 scalers[2] = { XE_PS_1A_CTRL + p * 0x800u,
			XE_PS_2A_CTRL + p * 0x800u };
		for (int s = 0; s < 2; s++) {
			uint32 ctrl, winPos, winSize;
			if (display_reg(scalers[s], ctrl)
				&& display_reg(XE_PS_WIN_POS(scalers[s]), winPos)
				&& display_reg(XE_PS_WIN_SZ(scalers[s]), winSize)) {
				printf("  scaler %d: CTRL 0x%08" B_PRIx32 " (%s) window %"
					B_PRIu32 ",%" B_PRIu32 " %" B_PRIu32 "x%" B_PRIu32 "\n",
					s + 1, ctrl, (ctrl & XE_PS_SCALER_EN) ? "ENABLED"
						: "disabled", winPos >> 16, winPos & 0xffff,
					winSize >> 16, winSize & 0xffff);
			}
		}
	}
}


static void
print_display()
{
	printf("== CDCLK / DMC\n");
	uint32 refKhz, vcoKhz;
	uint32 cdclk = cdclk_khz(refKhz, vcoKhz);
	print_reg("CDCLK_CTL", XE_CDCLK_CTL);
	print_reg("CDCLK_SQUASH_CTL", XE_CDCLK_SQUASH_CTL);
	print_reg("CDCLK_PLL_ENABLE", XE_CDCLK_PLL_ENABLE);
	printf("  -> ref %" B_PRIu32 " kHz, VCO %" B_PRIu32 " kHz, CDCLK %" B_PRIu32
		" kHz\n", refKhz, vcoKhz, cdclk);
	print_reg("DMC_PROGRAM[0]", XE_DMC_PROGRAM_START);
	print_reg("DMC_HTP_SKL", XE_DMC_HTP_SKL);
	print_reg("DMC_SSP_BASE", XE_DMC_SSP_BASE);
	print_reg("PIPEDMC_CONTROL", XE_PIPEDMC_CONTROL);

	printf("== Transcoders / pipes / planes\n");
	for (int i = 0; i < 3; i++) {
		sPipes[i].port = -1;
		print_transcoder(i);
		print_pipe(i);
	}

	printf("== DDI / PHY / AUX\n");
	static const struct { const char* name; uint32 offset; } kDdi[] = {
		{ "DDI_BUF_CTL A", XE_DDI_BUF_CTL_A },
		{ "DDI_BUF_CTL B", XE_DDI_BUF_CTL_B },
		{ "DDI_BUF_CTL TC1", XE_DDI_BUF_CTL_TC1 },
		{ "DDI_BUF_CTL TC2", XE_DDI_BUF_CTL_TC2 },
	};
	for (size_t i = 0; i < B_COUNT_OF(kDdi); i++) {
		uint32 value;
		const char* why;
		if (display_reg(kDdi[i].offset, value, &why)) {
			printf("  %-16s 0x%08" B_PRIx32 ": enabled %s, idle %s, width x%u"
				"\n", kDdi[i].name, value,
				yes_no(value & XE_DDI_BUF_CTL_ENABLE),
				yes_no(value & XE_DDI_BUF_IS_IDLE), XE_DDI_PORT_WIDTH(value));
		} else
			printf("  %-16s (%s)\n", kDdi[i].name, why);
	}
	print_reg("DDI_CLK_VALFREQ A", XE_DDI_CLK_VALFREQ_A);
	print_reg("DDI_CLK_VALFREQ B", XE_DDI_CLK_VALFREQ_B);
	static const struct { const char* name; uint32 buf, clock; } kPorts[] = {
		{ "A", XE_PORT_BUF_CTL1_A, XE_PORT_CLOCK_CTL_A },
		{ "B", XE_PORT_BUF_CTL1_B, XE_PORT_CLOCK_CTL_B },
	};
	for (size_t i = 0; i < B_COUNT_OF(kPorts); i++) {
		uint32 buf, clock;
		if (display_reg(kPorts[i].buf, buf)
			&& display_reg(kPorts[i].clock, clock)) {
			printf("  PORT_BUF_CTL1 %s 0x%08" B_PRIx32 ": PHY ready %s, "
				"reversal %s, width x%u; PORT_CLOCK_CTL 0x%08" B_PRIx32
				" (clock select 0x%" B_PRIx32 ")\n", kPorts[i].name, buf,
				yes_no(buf & XE_PORT_BUF_SOC_PHY_READY),
				yes_no(buf & XE_PORT_REVERSAL), XE_PORT_BUF_WIDTH(buf), clock,
				XE_DDI_CLOCK_SELECT(clock));
		} else {
			print_reg("PORT_BUF_CTL1", kPorts[i].buf);
			print_reg("PORT_CLOCK_CTL", kPorts[i].clock);
		}
	}
	static const struct { const char* name; uint32 offset; } kAux[] = {
		{ "AUX_CH_CTL A", XE_AUX_CH_CTL_A },
		{ "AUX_CH_CTL B", XE_AUX_CH_CTL_B },
		{ "AUX_CH_CTL TC1", XE_AUX_CH_CTL_TC1 },
		{ "AUX_CH_CTL TC2", XE_AUX_CH_CTL_TC2 },
	};
	for (size_t i = 0; i < B_COUNT_OF(kAux); i++) {
		uint32 value;
		const char* why;
		if (display_reg(kAux[i].offset, value, &why)) {
			printf("  %-16s 0x%08" B_PRIx32 ": power request %s, power status "
				"%s\n", kAux[i].name, value,
				yes_no(value & XE_AUX_CH_CTL_POWER_REQUEST),
				yes_no(value & XE_AUX_CH_CTL_POWER_STATUS));
		} else
			printf("  %-16s (%s)\n", kAux[i].name, why);
	}

	printf("== Panel power sequencer\n");
	for (int pps = 0; pps < 2; pps++) {
		uint32 status, control, on, off;
		uint32 b = pps * XE_PPS_STRIDE;
		if (display_reg(XE_PP_STATUS + b, status)
			&& display_reg(XE_PP_CONTROL + b, control)
			&& display_reg(XE_PP_ON_DELAYS + b, on)
			&& display_reg(XE_PP_OFF_DELAYS + b, off)) {
			printf("  PPS%d: STATUS 0x%08" B_PRIx32 " (panel on %s, state 0x%"
				B_PRIx32 "), CONTROL 0x%08" B_PRIx32 " (power %s, VDD force "
				"%s, BLC enable %s)\n", pps, status,
				yes_no(status & XE_PP_ON), XE_PP_SEQUENCE_STATE(status),
				control, yes_no(control & XE_PP_CONTROL_POWER_ON),
				yes_no(control & XE_PP_CONTROL_FORCE_VDD),
				yes_no(control & XE_PP_CONTROL_BLC_ENABLE));
			printf("        ON_DELAYS 0x%08" B_PRIx32 " (port select %" B_PRIu32
				", T1+T2 %" B_PRIu32 " us, T5 %" B_PRIu32 " us), OFF_DELAYS "
				"0x%08" B_PRIx32 " (T3 %" B_PRIu32 " us, Tx %" B_PRIu32
				" us)\n", on, on >> 30, ((on >> 16) & 0x1fff) * 100,
				(on & 0x1fff) * 100, off, ((off >> 16) & 0x1fff) * 100,
				(off & 0x1fff) * 100);
		} else
			print_reg("PP_STATUS", XE_PP_STATUS + b);
	}

	printf("== Backlight PWM\n");
	for (int c = 0; c < 2; c++) {
		uint32 control, freq, duty;
		uint32 b = c * 0x100;
		if (display_reg(XE_BLC_PWM_CTL1 + b, control)
			&& display_reg(XE_BLC_PWM_FREQ1 + b, freq)
			&& display_reg(XE_BLC_PWM_DUTY1 + b, duty)) {
			printf("  controller %d: CTL 0x%08" B_PRIx32 " (enabled %s, "
				"inverted %s), FREQ %" B_PRIu32 ", DUTY %" B_PRIu32 " (%"
				B_PRIu32 "%%)\n", c, control,
				yes_no(control & XE_BLC_PWM_ENABLE),
				yes_no(control & XE_BLC_PWM_POLARITY), freq, duty,
				freq != 0 ? (uint32)((uint64)duty * 100 / freq) : 0);
		} else
			print_reg("BLC_PWM_CTL", XE_BLC_PWM_CTL1 + b);
	}
}


//	#pragma mark - GGTT


struct ggtt_result {
	bool	valid;
	uint32	offset;
	uint32	count;
	uint64	firstPte;
	bool	allPresent;
	bool	allDm;
	bool	contiguous;
	uint64	firstAddress;
};

static ggtt_result sGgtt;


static void
print_ggtt(int fd, const intel_xe_probe_info& info)
{
	printf("== GGTT entries behind the scanout surface\n");
	intel_xe_probe_ggtt* ggtt = (intel_xe_probe_ggtt*)calloc(1,
		sizeof(intel_xe_probe_ggtt));
	if (ggtt == NULL)
		return;
	if (ioctl(fd, INTEL_XE_PROBE_READ_GGTT, ggtt, sizeof(*ggtt)) != 0) {
		printf("  not read: %s\n", strerror(errno));
		free(ggtt);
		return;
	}

	sGgtt.valid = true;
	sGgtt.offset = ggtt->ggtt_offset;
	sGgtt.count = ggtt->count;
	sGgtt.firstPte = ggtt->ptes[0];
	sGgtt.firstAddress = ggtt->ptes[0] & XE_GGTT_PTE_ADDR_MASK;
	sGgtt.allPresent = true;
	sGgtt.allDm = true;
	sGgtt.contiguous = true;
	for (uint32 i = 0; i < ggtt->count; i++) {
		uint64 pte = ggtt->ptes[i];
		if ((pte & XE_GGTT_PTE_PRESENT) == 0)
			sGgtt.allPresent = false;
		if ((pte & XE_GGTT_PTE_DM) == 0)
			sGgtt.allDm = false;
		if ((pte & XE_GGTT_PTE_ADDR_MASK)
				!= sGgtt.firstAddress + (uint64)i * 4096)
			sGgtt.contiguous = false;
	}
	uint64 last = ggtt->ptes[ggtt->count - 1];
	printf("  %" B_PRIu32 " PTEs for GGTT 0x%08" B_PRIx32 "..0x%08" B_PRIx32
		"\n", ggtt->count, ggtt->ggtt_offset,
		ggtt->ggtt_offset + ggtt->count * 4096);
	printf("  first PTE 0x%016" B_PRIx64 " (present %s, DM %s, PAT0 %s, PAT1 "
		"%s, address 0x%" B_PRIx64 ")\n", sGgtt.firstPte,
		yes_no(sGgtt.firstPte & XE_GGTT_PTE_PRESENT),
		yes_no(sGgtt.firstPte & XE_GGTT_PTE_DM),
		yes_no(sGgtt.firstPte & XE_GGTT_PTE_PAT0),
		yes_no(sGgtt.firstPte & XE_GGTT_PTE_PAT1), sGgtt.firstAddress);
	printf("  last PTE  0x%016" B_PRIx64 "\n", last);
	printf("  all present %s, all DM (stolen) %s, physically contiguous %s\n",
		yes_no(sGgtt.allPresent), yes_no(sGgtt.allDm),
		yes_no(sGgtt.contiguous));
	if (sGgtt.allDm) {
		// DM PTEs hold an offset from GSMBASE; stolen (DSM) starts 8 MiB in,
		// the CPU sees it through BAR2 (xe_ttm_stolen_mgr.c).
		uint64 gsm = base_reg(XE_GSMBASE_LO)
			| ((uint64)base_reg(XE_GSMBASE_HI) << 32);
		printf("  -> stolen-relative offset 0x%" B_PRIx64 " (DSM offset 0x%"
			B_PRIx64 "), physical 0x%" B_PRIx64 ", CPU via BAR2 0x%" B_PRIx64
			"\n", sGgtt.firstAddress, sGgtt.firstAddress - 0x800000,
			(gsm & ~(uint64)0xfffff) + sGgtt.firstAddress,
			info.bar2_base + sGgtt.firstAddress);
	}
	free(ggtt);
}


struct value_count {
	uint64	value;
	uint32	count;
};


static int
compare_uint64(const void* a, const void* b)
{
	uint64 x = *(const uint64*)a;
	uint64 y = *(const uint64*)b;
	return x < y ? -1 : x > y ? 1 : 0;
}


//! Sorts \a values and returns the \a max most frequent values.
static uint32
top_values(uint64* values, uint32 count, value_count* top, uint32 max)
{
	qsort(values, count, sizeof(uint64), compare_uint64);
	uint32 found = 0;
	for (uint32 i = 0; i < count;) {
		uint32 run = 1;
		while (i + run < count && values[i + run] == values[i])
			run++;
		// insert into the descending top list
		uint32 slot = found < max ? found : max;
		while (slot > 0 && top[slot - 1].count < run) {
			if (slot < max)
				top[slot] = top[slot - 1];
			slot--;
		}
		if (slot < max) {
			top[slot].value = values[i];
			top[slot].count = run;
			if (found < max)
				found++;
		}
		i += run;
	}
	return found;
}


static void
print_pte_value(uint64 value)
{
	if (value == 0) {
		printf("0x%016" B_PRIx64 " (zero)", value);
		return;
	}
	printf("0x%016" B_PRIx64 " (%s%s page 0x%" B_PRIx64 ")", value,
		(value & XE_GGTT_PTE_PRESENT) ? "present " : "not present ",
		(value & XE_GGTT_PTE_DM) ? "stolen" : "system",
		value & XE_GGTT_PTE_ADDR_MASK);
}


/*!	Histogram of the GGTT sample windows, and the verdict the intel_xe
	driver would reach (find_free_pte(): one value in >= 95 % of the samples
	outside the firmware surface and filling one whole window).
*/
static void
print_ggtt_windows(int fd)
{
	printf("== GGTT sample windows (unused-entry value)\n");
	intel_xe_probe_ggtt_windows* data = (intel_xe_probe_ggtt_windows*)calloc(
		1, sizeof(intel_xe_probe_ggtt_windows));
	uint64* all = (uint64*)malloc(sizeof(uint64) * INTEL_XE_PROBE_MAX_WINDOWS
		* INTEL_XE_PROBE_WINDOW_PTES);
	uint64* window = (uint64*)malloc(sizeof(uint64)
		* INTEL_XE_PROBE_WINDOW_PTES);
	if (data == NULL || all == NULL || window == NULL
		|| ioctl(fd, INTEL_XE_PROBE_READ_GGTT_WINDOWS, data, sizeof(*data))
			!= 0) {
		printf("  not read: %s\n", strerror(errno));
		free(data);
		free(all);
		free(window);
		return;
	}

	uint64 gopStart = sGgtt.valid ? sGgtt.offset : 0;
	uint64 gopEnd = sGgtt.valid ? gopStart + (uint64)sGgtt.count * 4096 : 0;
	uint32 total = 0;
	for (uint32 w = 0; w < data->window_count; w++) {
		uint32 count = 0;
		for (uint32 i = 0; i < INTEL_XE_PROBE_WINDOW_PTES; i++) {
			uint64 address = data->windows[w] + (uint64)i * 4096;
			if (address >= gopStart && address < gopEnd)
				continue;
			window[count++] = data->ptes[w][i];
			all[total++] = data->ptes[w][i];
		}
		value_count top[3];
		uint32 found = top_values(window, count, top, 3);
		printf("  GGTT 0x%08" B_PRIx32 "+2M: %3" B_PRIu32 " entries%s",
			data->windows[w], count,
			count < INTEL_XE_PROBE_WINDOW_PTES ? " (firmware surface excluded)"
				: "");
		for (uint32 t = 0; t < found; t++) {
			printf("%s %" B_PRIu32 "x ", t == 0 ? ":" : ",", top[t].count);
			print_pte_value(top[t].value);
		}
		printf("\n");
	}

	value_count top[5];
	uint32 found = top_values(all, total, top, 5);
	printf("  overall (%" B_PRIu32 " entries):\n", total);
	for (uint32 t = 0; t < found; t++) {
		printf("    %5" B_PRIu32 "x ", top[t].count);
		print_pte_value(top[t].value);
		printf("\n");
	}

	if (found > 0) {
		uint64 candidate = top[0].value;
		bool fullWindow = false;
		for (uint32 w = 0; w < data->window_count && !fullWindow; w++) {
			bool full = data->windows[w] + INTEL_XE_PROBE_WINDOW_PTES * 4096ULL
				<= gopStart || data->windows[w] >= gopEnd;
			for (uint32 i = 0; i < INTEL_XE_PROBE_WINDOW_PTES && full; i++)
				full = data->ptes[w][i] == candidate;
			fullWindow = full;
		}
		bool majority = (uint64)top[0].count * 100 >= (uint64)total * 95;
		bool sane = candidate == 0 || (candidate & XE_GGTT_PTE_PRESENT) != 0;
		printf("  verdict: candidate ");
		print_pte_value(candidate);
		printf(" in %u%% of samples, full window %s -> %s\n",
			(unsigned)((uint64)top[0].count * 100 / total), yes_no(fullWindow),
			majority && fullWindow && sane
				? (candidate == 0 ? "unused entries are 0: takeover possible"
					: "scratch entry: takeover possible")
				: "no dominant value: intel_xe would adopt");
	}
	free(data);
	free(all);
	free(window);
}


//	#pragma mark - OpRegion / VBT


struct vbt_result {
	bool	valid;
	int		source;
	uint16	bdbVersion;
	int		panelType;
	int		backlightType;
	int		backlightController;
	int		backlightControlType;
	int		pwmFreqHz;
	int		minBrightness;	// -1 if the block is too short to hold it
	bool	activeLow;
	bool	saved;
};

static vbt_result sVbt;


static const uint8*
find_bdb_block(const uint8* bdb, uint32 bdbSize, uint32 headerSize, int id,
	uint32* _size)
{
	// intel_bios.c, find_raw_section()
	uint32 index = headerSize;
	while (index + 3 < bdbSize) {
		int currentId = bdb[index];
		uint32 size = bdb[index + 1] | (bdb[index + 2] << 8);
		if (currentId == 53 && index + 8 <= bdbSize && bdb[index + 3] >= 3)
			memcpy(&size, bdb + index + 4, 4);
		index += 3;
		if (size > bdbSize - index)
			return NULL;
		if (currentId == id) {
			*_size = size;
			return bdb + index;
		}
		index += size;
	}
	return NULL;
}


static void
print_vbt(const intel_xe_probe_opregion& data, const char* vbtPath)
{
	printf("== OpRegion / VBT\n");
	if (!data.opregion_valid) {
		printf("  no valid OpRegion\n");
		return;
	}
	const uint8* op = data.opregion;
	uint32 mboxes;
	memcpy(&mboxes, op + XE_OPREGION_HDR_MBOXES, 4);
	printf("  OpRegion version %u.%u.%u, mailboxes 0x%" B_PRIx32 ", VBT from "
		"%s (%" B_PRIu32 " bytes)\n", op[XE_OPREGION_HDR_OVER + 3],
		op[XE_OPREGION_HDR_OVER + 2], op[XE_OPREGION_HDR_OVER + 1], mboxes,
		data.vbt_source == 2 ? "RVDA" : data.vbt_source == 1 ? "mailbox 4"
			: "nowhere", data.vbt_size);

	const uint8* vbt = data.vbt;
	if (data.vbt_size < 0x30 || memcmp(vbt, "$VBT", 4) != 0) {
		printf("  VBT signature not found\n");
		return;
	}
	if (vbtPath != NULL) {
		FILE* file = fopen(vbtPath, "wb");
		if (file != NULL) {
			sVbt.saved = fwrite(vbt, 1, data.vbt_size, file) == data.vbt_size;
			if (fclose(file) != 0)
				sVbt.saved = false;
		}
		if (sVbt.saved)
			printf("  raw VBT saved to %s\n", vbtPath);
		else {
			fprintf(stderr, "cannot save the VBT to %s: %s\n", vbtPath,
				strerror(errno));
		}
	}
	uint16 vbtSize;
	uint32 bdbOffset;
	memcpy(&vbtSize, vbt + 24, 2);
	memcpy(&bdbOffset, vbt + 28, 4);
	if (bdbOffset > data.vbt_size - 22) {
		printf("  bad BDB offset\n");
		return;
	}
	const uint8* bdb = vbt + bdbOffset;
	uint16 bdbVersion, headerSize, bdbSize;
	memcpy(&bdbVersion, bdb + 16, 2);
	memcpy(&headerSize, bdb + 18, 2);
	memcpy(&bdbSize, bdb + 20, 2);
	if (bdbOffset + bdbSize > data.vbt_size)
		bdbSize = data.vbt_size - bdbOffset;
	printf("  VBT '%.20s' size %u, BDB version %u size %u\n",
		(const char*)vbt, vbtSize, bdbVersion, bdbSize);
	sVbt.valid = true;
	sVbt.source = data.vbt_source;
	sVbt.bdbVersion = bdbVersion;
	sVbt.panelType = -1;
	sVbt.backlightType = -1;

	uint32 size;
	const uint8* block = find_bdb_block(bdb, bdbSize, headerSize,
		XE_BDB_LFP_OPTIONS, &size);
	if (block != NULL && size >= 2) {
		sVbt.panelType = block[0];
		printf("  LFP options: panel_type %u, panel_type2 %u%s\n", block[0],
			block[1], block[0] == 0xff ? " (0xff: chosen by PnP ID)" : "");
	}

	block = find_bdb_block(bdb, bdbSize, headerSize, XE_BDB_LFP_BACKLIGHT,
		&size);
	int panel = sVbt.panelType >= 0 && sVbt.panelType < 16
		? sVbt.panelType : 0;
	if (block != NULL && size >= 1 + 16 * 6) {
		// intel_vbt_defs.h, struct bdb_lfp_backlight
		const uint8* entry = block + 1 + panel * 6;
		sVbt.backlightType = entry[0] & 0x3;
		sVbt.activeLow = (entry[0] & 0x4) != 0;
		sVbt.pwmFreqHz = entry[1] | (entry[2] << 8);
		sVbt.minBrightness = entry[3];
		if (bdbVersion >= 234) {
			// brightness_min_level[]: 16 bit level, 16 bit reserved per panel
			const uint32 kMinOffset = 1 + 16 * 6 + 16 + 16 + 16 * 4;
			const uint32 kPrecisionOffset = kMinOffset + 16 * 4;
			sVbt.minBrightness = -1;
			if (size >= kPrecisionOffset) {
				const uint8* level = block + kMinOffset + panel * 4;
				sVbt.minBrightness = level[0] | (level[1] << 8);
				if (bdbVersion >= 236 && size >= kPrecisionOffset + 16
					&& block[kPrecisionOffset + panel] == 16)
					sVbt.minBrightness /= 255;
			}
		}
		printf("  LFP backlight (entry size %u, panel %d): type %d (%s), PWM "
			"%d Hz, active low %s, min brightness %d\n", block[0], panel,
			sVbt.backlightType,
			sVbt.backlightType == XE_BDB_BACKLIGHT_TYPE_PWM ? "PWM" : "not PWM",
			sVbt.pwmFreqHz, yes_no(sVbt.activeLow), sVbt.minBrightness);
		uint32 controlOffset = 1 + 16 * 6 + 16;
		if (bdbVersion >= 191 && size >= controlOffset + 16) {
			uint8 method = block[controlOffset + panel];
			sVbt.backlightControlType = method & 0xf;
			sVbt.backlightController = method >> 4;
			printf("  backlight control method: type %d, controller %d "
				"(intel_bios.h: 2 = display DDI PWM, 5 = VESA eDP AUX)\n",
				sVbt.backlightControlType, sVbt.backlightController);
		}
	}

	block = find_bdb_block(bdb, bdbSize, headerSize,
		XE_BDB_GENERAL_DEFINITIONS, &size);
	if (block != NULL && size >= 5) {
		uint32 childSize = block[4];
		if (childSize >= 27) {
			uint32 count = (size - 5) / childSize;
			printf("  child devices (size %" B_PRIu32 "):\n", childSize);
			for (uint32 i = 0; i < count; i++) {
				const uint8* child = block + 5 + i * childSize;
				uint16 handle = child[0] | (child[1] << 8);
				uint16 type = child[2] | (child[3] << 8);
				if (type == 0)
					continue;
				// handle, device_type, dvo_port @16, ddc_pin @19,
				// hdmi/dp support bits @24, aux_channel @25
				printf("    #%" B_PRIu32 " handle 0x%04x type 0x%04x dvo_port "
					"%u ddc_pin 0x%02x aux_ch 0x%02x support 0x%02x\n", i,
					handle, type, child[16], child[19], child[25], child[24]);
			}
		}
	}
}


//	#pragma mark - summary


static void
print_summary(const intel_xe_probe_info& info)
{
	printf("== Summary\n");

	uint32 gmd = base_reg(XE_GMD_ID_DISPLAY);
	printf("display IP: GMD_ID_DISPLAY 0x%08" B_PRIx32 " = %" B_PRIu32 ".%02"
		B_PRIu32 " step %" B_PRIu32 " (%s)\n", gmd, XE_GMD_ID_ARCH(gmd),
		XE_GMD_ID_RELEASE(gmd), XE_GMD_ID_STEP(gmd),
		XE_GMD_ID_ARCH(gmd) == 30 && XE_GMD_ID_RELEASE(gmd) == 2
			? "30.02 as expected: wcl_display" : "NOT 30.02");

	int active = -1;
	uint32 value;
	const char* why;
	for (int i = 0; i < 3; i++) {
		if (sPipes[i].transcoderEnabled && sPipes[i].planeEnabled) {
			active = i;
			break;
		}
	}

	printf("firmware frame buffer: EFI physical 0x%" B_PRIx64, info.boot_fb_physical);
	if (sGgtt.valid) {
		printf(", plane surface GGTT 0x%08" B_PRIx32 " -> PTE address 0x%"
			B_PRIx64 " with DM=%s", sGgtt.offset, sGgtt.firstAddress,
			yes_no(sGgtt.allDm));
		if (sGgtt.allDm) {
			uint64 cpu = info.bar2_base + sGgtt.firstAddress;
			printf(" -> in stolen memory, CPU address BAR2+0x%" B_PRIx64
				" = 0x%" B_PRIx64 " (%s EFI address)", sGgtt.firstAddress, cpu,
				cpu == info.boot_fb_physical ? "matches" : "does NOT match");
		} else {
			printf(" -> system RAM (%s EFI address)",
				sGgtt.firstAddress == info.boot_fb_physical ? "matches"
					: "does NOT match");
		}
		printf("; PTEs contiguous %s (%" B_PRIu32 " checked%s)\n",
			yes_no(sGgtt.contiguous), sGgtt.count,
			sGgtt.count == INTEL_XE_PROBE_MAX_PTES
				? ", the driver's limit: the surface may be larger" : "");
	} else
		printf(", GGTT not read\n");

	if (active >= 0) {
		const pipe_summary& pipe = sPipes[active];
		printf("active output: pipe %c / transcoder %c -> %s, mode %s, x%d "
			"lanes, %dx%d (total %dx%d)", 'A' + active, 'A' + active,
			port_name(pipe.port), pipe.mode == 2 ? "DP SST (eDP)" : "other",
			pipe.lanes, pipe.hActive, pipe.vActive, pipe.hTotal, pipe.vTotal);
		uint32 valfreq;
		if (pipe.port >= 0 && pipe.port <= 1
			&& display_reg(pipe.port == 0 ? XE_DDI_CLK_VALFREQ_A
				: XE_DDI_CLK_VALFREQ_B, valfreq) && valfreq != 0) {
			printf(", DDI_CLK_VALFREQ %" B_PRIu32 " kHz (= 8b/10b link rate "
				"%" B_PRIu32 ".%02" B_PRIu32 " Gbps/lane)", valfreq,
				valfreq / 100000, (valfreq / 1000) % 100);
		} else if (pipe.linkN != 0 && pipe.hTotal != 0) {
			// LINK_M/N = pixel clock / link symbol clock (8b/10b)
			double pixel = (double)pipe.hTotal * pipe.vTotal * 60.0;
			double link = pixel * pipe.linkN / (pipe.linkM & 0xffffff);
			printf(", link rate estimated from LINK M/N assuming 60 Hz: %.2f "
				"Gbps/lane", link * 10 / 1e9);
		}
		printf("; plane %s, %s, decompression %s, rotation %u\n",
			plane_format_name(XE_PLANE_CTL_FORMAT(pipe.planeControl)),
			tiling_name(XE_PLANE_CTL_TILED(pipe.planeControl)),
			yes_no(pipe.planeControl & XE_PLANE_CTL_DECOMPRESSION),
			XE_PLANE_CTL_ROTATE(pipe.planeControl) * 90);
	} else if (!display_reg(XE_CDCLK_CTL, value, &why)) {
		// needs only PW_1, so nothing of the display was read
		printf("active output: unknown, display registers %s\n", why);
	} else
		printf("active output: no enabled pipe with an enabled plane found\n");

	uint32 dc = base_reg(XE_DC_STATE_EN);
	uint32 program;
	bool dmcRead = display_reg(XE_DMC_PROGRAM_START, program);
	printf("DMC/DC states: DC_STATE_EN 0x%08" B_PRIx32 " (%s); DMC program memory "
		"word 0 %s\n", dc, (dc & XE_DC_STATE_EN_UPTO_MASK) == 0
			? "DC states disabled" : "DC states ENABLED",
		dmcRead ? (program != 0 ? "non-zero (a DMC payload looks loaded)"
			: "zero (no DMC payload)") : "not read");

	uint32 control, freq, duty;
	printf("backlight: ");
	if (display_reg(XE_BLC_PWM_CTL1, control)
		&& display_reg(XE_BLC_PWM_FREQ1, freq)
		&& display_reg(XE_BLC_PWM_DUTY1, duty)) {
		printf("PWM controller 0 %s, freq %" B_PRIu32 " duty %" B_PRIu32,
			(control & XE_BLC_PWM_ENABLE) ? "ENABLED" : "disabled", freq, duty);
	} else
		printf("PWM registers not read");
	if (sVbt.valid && sVbt.backlightType >= 0) {
		printf("; VBT type %s, %d Hz, control type %d controller %d",
			sVbt.backlightType == XE_BDB_BACKLIGHT_TYPE_PWM ? "PWM" : "not PWM",
			sVbt.pwmFreqHz, sVbt.backlightControlType,
			sVbt.backlightController);
	}
	printf("\n");

	uint32 ggc = base_reg(XE_GGC);
	uint64 reserved = base_reg(XE_STOLEN_RESERVED_LO)
		| ((uint64)base_reg(XE_STOLEN_RESERVED_HI) << 32);
	uint64 dsm = stolen_size_from_gms(XE_GGC_GMS(ggc));
	uint64 wopcm = wopcm_size(XE_WOPCM_SIZE_FIELD(reserved));
	printf("stolen memory: GMS 0x%02" B_PRIx32 " -> DSM %" B_PRIu64 " MiB, WOPCM %"
		B_PRIu64 " MiB at the top, usable %" B_PRIu64 " MiB; GSCPSMI not read "
		"(media GT register)\n", XE_GGC_GMS(ggc), dsm >> 20, wopcm >> 20,
		dsm > wopcm ? (dsm - wopcm) >> 20 : 0);
}


int
main(int argc, char** argv)
{
	const char* vbtPath = NULL;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-v") == 0 && i + 1 < argc)
			vbtPath = argv[++i];
		else {
			fprintf(stderr, "usage: %s [-v <vbt-output-file>]\n", argv[0]);
			return 1;
		}
	}

	int fd = open(kDevicePath, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "cannot open %s: %s\n", kDevicePath, strerror(errno));
		return 1;
	}

	intel_xe_probe_info info;
	if (ioctl(fd, INTEL_XE_PROBE_GET_INFO, &info, sizeof(info)) != 0) {
		fprintf(stderr, "GET_INFO failed: %s\n", strerror(errno));
		return 1;
	}
	print_info(info);

	if (ioctl(fd, INTEL_XE_PROBE_READ_BASE, &sBase, sizeof(sBase)) != 0) {
		fprintf(stderr, "READ_BASE failed: %s\n", strerror(errno));
		return 1;
	}
	if (!print_base(info)) {
		close(fd);
		return 2;
	}

	if (ioctl(fd, INTEL_XE_PROBE_READ_DISPLAY, &sDisplay, sizeof(sDisplay))
			== 0) {
		sDisplayValid = true;
		print_display();
	} else
		printf("READ_DISPLAY failed: %s\n", strerror(errno));

	print_ggtt(fd, info);
	print_ggtt_windows(fd);

	intel_xe_probe_opregion* opregion = (intel_xe_probe_opregion*)calloc(1,
		sizeof(intel_xe_probe_opregion));
	if (opregion != NULL && ioctl(fd, INTEL_XE_PROBE_READ_OPREGION, opregion,
			sizeof(*opregion)) == 0) {
		print_vbt(*opregion, vbtPath);
	} else
		printf("== OpRegion / VBT\n  not read: %s\n", strerror(errno));
	free(opregion);
	close(fd);

	print_summary(info);
	return vbtPath != NULL && !sVbt.saved ? 1 : 0;
}
