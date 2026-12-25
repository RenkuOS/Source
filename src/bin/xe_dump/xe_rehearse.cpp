/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	xe_rehearse: zero-write rehearsal of the eDP panel bring-up. Computes
	the full sequence for the running mode with bringup.cpp (the code a
	future writer will use) and compares every steady-state register with
	the hardware, read through the read-only intel_xe_probe driver (the
	same allow-list and power-well gating as xe_dump). Writes nothing: no
	MMIO, no message bus, no AUX/DPCD transactions.

	Usage: xe_rehearse [--timing live|vbt|edid=<file>] [--link <kHz>,<lanes>]
		[--bpp 18|24|30] [--ssc on|off] [--panel <n>]
	       xe_rehearse --hdmi --edid <file> [--reference <file>]
		[--audio on|off] [--range full|limited] [--layout extend|single]
		[--latency <l0>,...,<l5>[,<SAGV block time>]]

	--hdmi plans an HDMI monitor on DDI B / pipe B next to the panel
	(xe_bringup_compute_hdmi()) from its EDID file (xe_hdmi_probe
	--save-edid writes one) and compares it with the live registers, or
	with a register dump in intel_reg's format (--reference; the device is
	then not opened, so the comparison also runs on another machine).
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "intel_xe_bringup.h"
#include "intel_xe_probe.h"
#include "intel_xe_regs.h"


static intel_xe_probe_regs sBase;
static intel_xe_probe_regs sDisplay;
static intel_xe_probe_opregion* sOpRegion;
static intel_xe_probe_info sInfo;
static intel_xe_probe_ggtt* sGgtt;	//!< NULL if not readable

//! A register dump (--reference) used instead of the probe.
struct reference_reg {
	uint32	offset;
	uint32	value;
};
static reference_reg* sReference;
static uint32 sReferenceCount;


static const intel_xe_probe_reg*
find_reg(const intel_xe_probe_regs& regs, uint32 offset)
{
	for (uint32 i = 0; i < regs.count; i++) {
		if (regs.regs[i].offset == offset)
			return &regs.regs[i];
	}
	return NULL;
}


//! A live register: false if it is not in the probe's list or was skipped.
static bool
live(uint32 offset, uint32& value, const char** _why = NULL)
{
	if (sReference != NULL) {
		for (uint32 i = 0; i < sReferenceCount; i++) {
			if (sReference[i].offset == offset) {
				value = sReference[i].value;
				return true;
			}
		}
		if (_why != NULL)
			*_why = "not in the reference dump";
		value = 0;
		return false;
	}

	const intel_xe_probe_reg* reg = find_reg(sDisplay, offset);
	if (reg == NULL)
		reg = find_reg(sBase, offset);
	const char* why = "not in the probe's read list";
	if (reg != NULL && (reg->flags & XE_REG_READ) != 0) {
		value = reg->value;
		return true;
	}
	if (reg != NULL)
		why = (reg->flags & XE_REG_SKIPPED_DC) != 0 ? "skipped: DC states on"
			: "skipped: power well off";
	if (_why != NULL)
		*_why = why;
	value = 0;
	return false;
}


static uint32
live_or_zero(uint32 offset)
{
	uint32 value;
	live(offset, value);
	return value;
}


//	#pragma mark - VBT


struct vbt_info {
	bool			valid;
	uint16			version;
	int				panel_type;		//!< from block 40, 0xff = by PnP ID
	bool			ssc;			//!< block 1 enable_ssc
	const uint8*	edp;			//!< block 27
	uint32			edp_size;
	const uint8*	lfp_data;		//!< block 42
	uint32			lfp_size;
	const uint8*	backlight;		//!< block 43
	uint32			backlight_size;
};


static const uint8*
find_block(const uint8* bdb, uint32 bdbSize, uint32 headerSize, int id,
	uint32* _size)
{
	uint32 index = headerSize;
	while (index + 3 < bdbSize) {
		int currentId = bdb[index];
		uint32 size = bdb[index + 1] | (bdb[index + 2] << 8);
		if (currentId == 53 && index + 8 <= bdbSize && bdb[index + 3] >= 3)
			memcpy(&size, bdb + index + 4, 4);
		index += 3;
		if (index + size > bdbSize)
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
parse_vbt(vbt_info& info)
{
	memset(&info, 0, sizeof(info));
	info.panel_type = -1;
	if (sOpRegion == NULL || !sOpRegion->opregion_valid)
		return;
	const uint8* vbt = sOpRegion->vbt;
	uint32 vbtSize = sOpRegion->vbt_size;
	if (vbtSize < 0x30 || memcmp(vbt, "$VBT", 4) != 0)
		return;
	uint32 bdbOffset;
	memcpy(&bdbOffset, vbt + 28, 4);
	if (bdbOffset + 22 > vbtSize)
		return;
	const uint8* bdb = vbt + bdbOffset;
	uint16 headerSize, bdbSize;
	memcpy(&info.version, bdb + 16, 2);
	memcpy(&headerSize, bdb + 18, 2);
	memcpy(&bdbSize, bdb + 20, 2);
	if (bdbOffset + bdbSize > vbtSize)
		bdbSize = vbtSize - bdbOffset;

	uint32 size;
	const uint8* block = find_block(bdb, bdbSize, headerSize, 1, &size);
	if (block != NULL && size >= 2)
		info.ssc = (block[1] & 0x02) != 0;
			// bdb_general_features byte 2 bit 1: enable_ssc
	block = find_block(bdb, bdbSize, headerSize, XE_BDB_LFP_OPTIONS, &size);
	if (block != NULL && size >= 1)
		info.panel_type = block[0];
	info.edp = find_block(bdb, bdbSize, headerSize, 27, &info.edp_size);
	info.lfp_data = find_block(bdb, bdbSize, headerSize, 42, &info.lfp_size);
	info.backlight = find_block(bdb, bdbSize, headerSize,
		XE_BDB_LFP_BACKLIGHT, &info.backlight_size);
	info.valid = true;
}


/*!	A detailed timing descriptor (EDID layout; the VBT uses the same 18
	bytes). VBT polarity bits follow Linux's struct bdb_edid_dtd (bits 5/6
	of byte 17); EDID files use the EDID definition (bits 2/1).
*/
static bool
parse_dtd(const uint8* d, bool vbtLayout, xe_bringup_timing& t)
{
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


//!	Block 42 without block 41: 16 entries of fp_timing (38 bytes), DTD (18)
//!	and PnP ID (10), as Linux generate_lfp_data_ptrs() assumes.
static const uint8*
vbt_panel_dtd(const vbt_info& vbt, int panel)
{
	if (vbt.lfp_data == NULL || vbt.lfp_size < 16 * 66)
		return NULL;
	return vbt.lfp_data + panel * 66 + 38;
}


static bool
vbt_panel_pps(const vbt_info& vbt, int panel, xe_pps_delays& pps)
{
	if (vbt.edp == NULL || vbt.edp_size < 160)
		return false;
	const uint8* p = vbt.edp + panel * 10;
	pps.power_up = p[0] | (p[1] << 8);
	pps.backlight_on = p[2] | (p[3] << 8);
	pps.backlight_off = p[4] | (p[5] << 8);
	pps.power_down = p[6] | (p[7] << 8);
	pps.power_cycle = p[8] | (p[9] << 8);
	return true;
}


//	#pragma mark - live mode


static bool
live_timing(xe_bringup_timing& t)
{
	uint32 h, hs, v, vs, ddi, linkM, linkN, valfreq;
	if (!live(XE_TRANS_HTOTAL, h) || !live(XE_TRANS_HSYNC, hs)
		|| !live(XE_TRANS_VTOTAL, v) || !live(XE_TRANS_VSYNC, vs)
		|| !live(XE_TRANS_DDI_FUNC_CTL, ddi) || !live(XE_TRANS_LINK_M1, linkM)
		|| !live(XE_TRANS_LINK_N1, linkN)
		|| !live(XE_DDI_CLK_VALFREQ_A, valfreq) || linkN == 0)
		return false;
	t.h_display = (h & 0xffff) + 1;
	t.h_total = (h >> 16) + 1;
	t.h_sync_start = (hs & 0xffff) + 1;
	t.h_sync_end = (hs >> 16) + 1;
	t.v_display = (v & 0xffff) + 1;
	t.v_total = (v >> 16) + 1;
	t.v_sync_start = (vs & 0xffff) + 1;
	t.v_sync_end = (vs >> 16) + 1;
	t.positive_hsync = (ddi & XE_TRANS_DDI_PHSYNC) != 0;
	t.positive_vsync = (ddi & XE_TRANS_DDI_PVSYNC) != 0;
	uint64 m = linkM & XE_DATA_LINK_M_N_MASK;
	uint64 n = linkN & XE_DATA_LINK_M_N_MASK;
	t.pixel_clock = (uint32)((m * valfreq + n - 1) / n);
	return true;
}


//	#pragma mark - report


static const char*
kind_name(uint8 kind)
{
	switch (kind) {
		case XE_BRINGUP_FINAL: return "final";
		case XE_BRINGUP_SEQUENCE: return "seq";
		case XE_BRINGUP_PHY: return "phy";
		case XE_BRINGUP_DPCD: return "dpcd";
	}
	return "?";
}


struct counts {
	uint32	match;
	uint32	explained;
	uint32	differ;
	uint32	unread;
	uint32	computed_only;
};


static void
report(const xe_bringup_plan& plan, counts& c)
{
	printf("\n== Bring-up sequence (computed) and live comparison\n");
	printf("  %-3s %-11s %-5s %-36s %-8s %-10s %-10s %s\n", "#", "stage",
		"kind", "register", "offset", "computed", "live", "result");
	memset(&c, 0, sizeof(c));
	for (uint32 i = 0; i < plan.count; i++) {
		const xe_bringup_step& s = plan.steps[i];
		printf("  %-3" B_PRIu32 " %-11s %-5s %-36.36s 0x%06" B_PRIx32
			" 0x%08" B_PRIx32 " ", i, xe_bringup_stage_name(s.stage),
			kind_name(s.kind), s.name, s.offset, s.value);

		if (s.kind != XE_BRINGUP_FINAL) {
			c.computed_only++;
			printf("%-10s %s\n", "-",
				s.kind == XE_BRINGUP_SEQUENCE ? "sequence write, not compared"
				: s.kind == XE_BRINGUP_PHY ? "not readable without message-bus "
					"transactions (MMIO writes)"
				: "not done: needs AUX transactions (MMIO writes)");
			continue;
		}

		uint32 value;
		const char* why;
		if (!live(s.offset, value, &why)) {
			c.unread++;
			printf("%-10s NOT READ (%s)\n", "-", why);
			continue;
		}
		uint32 diff = s.value ^ value;
		uint32 compared = diff & s.compare_mask;
		uint32 unexpected = compared & ~s.expected_diff;
		uint32 distance = s.value > value ? s.value - value : value - s.value;
		if (unexpected != 0 && s.tolerance != 0 && distance <= s.tolerance)
			unexpected = 0;
		// "at least" fields: each run of bits in at_least is a field where a
		// live value at or above the computed one is enough
		for (uint32 bit = 0; bit < 32 && unexpected != 0;) {
			if ((s.at_least & (1u << bit)) == 0) {
				bit++;
				continue;
			}
			uint32 first = bit;
			while (bit < 32 && (s.at_least & (1u << bit)) != 0)
				bit++;
			uint32 field = (bit - first == 32 ? ~0u
				: ((1u << (bit - first)) - 1)) << first;
			if ((value & field) >= (s.value & field))
				unexpected &= ~field;
		}
		printf("0x%08" B_PRIx32 " ", value);
		if (unexpected != 0) {
			c.differ++;
			printf("DIFFER (bits 0x%08" B_PRIx32 ")\n", unexpected);
		} else if (diff != 0) {
			c.explained++;
			printf("EXPLAINED (bits 0x%08" B_PRIx32 ")\n", diff);
		} else {
			c.match++;
			printf("MATCH\n");
		}
		if (diff != 0 && s.note != NULL)
			printf("        note: %s\n", s.note);
	}
}


static void
usage(const char* name)
{
	fprintf(stderr, "usage: %s [--timing live|vbt|edid=<file>] "
		"[--link <kHz>,<lanes>] [--bpp 18|24|30] [--ssc on|off] "
		"[--panel <n>]\n"
		"       %s --hdmi --edid <file> [--reference <file>] "
		"[--audio on|off] [--range full|limited] [--layout extend|single]\n"
		"       [--latency <l0>,...,<l5>[,<SAGV block time>]] (us)\n",
		name, name);
	exit(1);
}


//! Reads the probe's base and display registers; false on failure.
static bool
read_probe(int& fd)
{
	fd = open("/dev/" INTEL_XE_PROBE_DEVICE_NAME, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "cannot open the probe: %s\n", strerror(errno));
		return false;
	}
	if (ioctl(fd, INTEL_XE_PROBE_READ_BASE, &sBase, sizeof(sBase)) != 0
		|| ioctl(fd, INTEL_XE_PROBE_READ_DISPLAY, &sDisplay, sizeof(sDisplay))
			!= 0) {
		fprintf(stderr, "probe read failed: %s\n", strerror(errno));
		close(fd);
		return false;
	}
	return true;
}


//	#pragma mark - HDMI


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
match_vic(const xe_bringup_timing& t)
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


//! intel_reg output: lines with "(0x<offset>): 0x<value>".
static bool
load_reference(const char* path)
{
	FILE* file = fopen(path, "r");
	if (file == NULL) {
		fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno));
		return false;
	}
	const uint32 kMaxRegs = 1024;
	sReference = (reference_reg*)calloc(kMaxRegs, sizeof(reference_reg));
	char line[256];
	while (sReference != NULL && sReferenceCount < kMaxRegs
		&& fgets(line, sizeof(line), file) != NULL) {
		const char* start = strstr(line, "(0x");
		unsigned int offset, value;
		if (start != NULL
			&& sscanf(start, "(0x%x): 0x%x", &offset, &value) == 2) {
			sReference[sReferenceCount].offset = offset;
			sReference[sReferenceCount].value = value;
			sReferenceCount++;
		}
	}
	fclose(file);
	return sReference != NULL && sReferenceCount > 0;
}


//! The CTA-861 extension's HDMI vendor block and basic audio flag.
static void
parse_cta(const uint8* edid, size_t length, bool& _hdmi, bool& _audio)
{
	_hdmi = _audio = false;
	if (length < 256 || edid[126] == 0 || edid[128] != 0x02)
		return;
	const uint8* cta = edid + 128;
	_audio = (cta[3] & 0x40) != 0;
	uint32 end = cta[2] >= 4 && cta[2] <= 127 ? cta[2] : 4;
	for (uint32 i = 4; i < end;) {
		uint32 tag = cta[i] >> 5, size = cta[i] & 0x1f;
		if (i + 1 + size > end)
			break;
		if (tag == 3 && size >= 3 && cta[i + 1] == 0x03 && cta[i + 2] == 0x0c
			&& cta[i + 3] == 0x00)
			_hdmi = true;
		i += 1 + size;
	}
}


static int
rehearse_hdmi(const char* edidPath, const char* referencePath, bool audio,
	bool limitedRange, bool extend, const uint16* latency,
	uint16 sagvBlockTime)
{
	if (referencePath != NULL) {
		if (!load_reference(referencePath)) {
			fprintf(stderr, "no registers in %s\n", referencePath);
			return 1;
		}
	} else {
		int fd;
		if (!read_probe(fd))
			return 1;
		close(fd);
	}

	uint8 edid[256];
	memset(edid, 0, sizeof(edid));
	FILE* file = fopen(edidPath, "rb");
	size_t length = file != NULL ? fread(edid, 1, sizeof(edid), file) : 0;
	if (file != NULL)
		fclose(file);
	xe_hdmi_input in;
	memset(&in, 0, sizeof(in));
	if (length < 128 || !parse_dtd(edid + 54, false, in.timing)) {
		fprintf(stderr, "cannot read a preferred DTD from %s\n", edidPath);
		return 1;
	}

	printf("== Inputs (HDMI on DDI B, pipe B)\n");
	printf("  registers          %s\n", referencePath != NULL
		? referencePath : "live, through intel_xe_probe");
	const xe_bringup_timing& t = in.timing;
	printf("  monitor timing     EDID %s, preferred DTD: %" B_PRIu32 " kHz "
		"%ux%u, H %u-%u/%u, V %u-%u/%u, %chsync %cvsync\n", edidPath,
		t.pixel_clock, t.h_display, t.v_display, t.h_sync_start, t.h_sync_end,
		t.h_total, t.v_sync_start, t.v_sync_end, t.v_total,
		t.positive_hsync ? '+' : '-', t.positive_vsync ? '+' : '-');

	bool sinkAudio;
	parse_cta(edid, length, in.hdmi_sink, sinkAudio);
	const vic_timing* vic = match_vic(t);
	in.vic = vic != NULL ? vic->vic : 0;
	in.picture_aspect = vic != NULL ? vic->aspect : 0;
	in.bpc = 8;
	in.audio = audio;
	in.limited_range = limitedRange;
	printf("  sink               %s, VIC %u (%s), basic audio %s; audio %s "
		"(--audio), RGB %s range (--range)\n",
		in.hdmi_sink ? "HDMI (VSDB)" : "DVI (no HDMI VSDB)", in.vic,
		in.picture_aspect == 2 ? "16:9" : in.picture_aspect == 1
			? "4:3" : "no CTA mode", sinkAudio ? "yes" : "no",
		audio ? "planned" : "not planned", limitedRange ? "limited" : "full");

	// the panel on pipe A, from the live (or reference) registers
	xe_bringup_timing panel;
	memset(&panel, 0, sizeof(panel));
	if (live_timing(panel)) {
		in.other_pixel_clock = panel.pixel_clock;
		in.other_port_clock = live_or_zero(XE_DDI_CLK_VALFREQ_A);
	}
	printf("  panel (pipe A)     %" B_PRIu32 " kHz %ux%u, port clock %"
		B_PRIu32 " kHz\n", in.other_pixel_clock, panel.h_display,
		panel.v_display, in.other_port_clock);
	uint32 dssm;
	static const uint32 kRef[] = { 24000, 19200, 38400 };
	bool haveDssm = live(XE_SKL_DSSM, dssm) && XE_DSSM_REFCLK(dssm) < 3;
	in.cdclk_reference = haveDssm ? kRef[XE_DSSM_REFCLK(dssm)] : 38400;
	printf("  CDCLK reference    %" B_PRIu32 " kHz%s\n", in.cdclk_reference,
		haveDssm ? " (DSSM)" : " (DSSM not read: Wildcat Lake's)");

	in.plane_width = t.h_display;
	in.plane_height = t.v_display;
	if (extend && panel.h_display != 0) {
		// one frame buffer with the monitor right of the panel, as Linux's
		// fbdev set it up on the test machine
		in.plane_stride = ((panel.h_display + t.h_display) * 4 + 63) & ~63u;
		in.plane_x = panel.h_display;
	} else
		in.plane_stride = (t.h_display * 4 + 63) & ~63u;
	printf("  plane              %" B_PRIu32 "x%" B_PRIu32 " from column %"
		B_PRIu32 " of a buffer with stride %" B_PRIu32 " (%s)\n",
		in.plane_width, in.plane_height, in.plane_x, in.plane_stride,
		extend ? "extended desktop" : "own buffer");

	xe_bringup_plan* plan = (xe_bringup_plan*)calloc(1, sizeof(*plan));
	if (plan == NULL)
		return 1;
	if (!xe_bringup_compute_hdmi(&in, plan)) {
		fprintf(stderr, "cannot compute: %s\n",
			plan->error != NULL ? plan->error : "plan too long");
		free(plan);
		return 1;
	}
	printf("\n== Derived\n");
	printf("  TMDS clock         %" B_PRIu32 " kHz (8 bpc); the C10 table "
		"entry recomputes %" B_PRIu32 " kHz\n", plan->symbol_clock,
		plan->c10_port_clock);
	printf("  CDCLK              %" B_PRIu32 " kHz (needs >= %" B_PRIu32 ")\n",
		plan->cdclk, plan->min_cdclk);
	printf("  VRR guardband      %" B_PRIu32 " lines (fixed refresh)\n",
		plan->vrr_guardband);
	if (in.hdmi_sink) {
		printf("  AVI infoframe     ");
		for (int i = 0; i < 17; i++)
			printf(" %02x", plan->avi[i]);
		printf("\n");
	}

	counts c;
	report(*plan, c);

	// --- watermarks and display buffer for pipes A and B
	xe_wm_input wm;
	memset(&wm, 0, sizeof(wm));
	wm.pipes[0].active = in.other_pixel_clock != 0;
	wm.pipes[0].pixel_clock = in.other_pixel_clock;
	wm.pipes[0].h_total = panel.h_total;
	wm.pipes[0].plane_width = panel.h_display;
	wm.pipes[1].active = true;
	wm.pipes[1].pixel_clock = t.pixel_clock;
	wm.pipes[1].h_total = t.h_total;
	wm.pipes[1].plane_width = in.plane_width;
	const char* latencySource = "--latency";
	bool haveLatencies = true;
	if (latency != NULL)
		memcpy(&wm.latency, latency, sizeof(wm.latency));
	else {
		static const uint32 kLatencyRegs[] = { XE_MTL_LATENCY_LP0_LP1,
			XE_MTL_LATENCY_LP2_LP3, XE_MTL_LATENCY_LP4_LP5 };
		latencySource = "MTL_LATENCY_LP0..LP5";
		for (int i = 0; i < 3; i++) {
			uint32 value;
			if (!live(kLatencyRegs[i], value)) {
				latencySource = "not readable: give --latency";
				haveLatencies = false;
			}
			wm.latency[i * 2] = value & 0x1fff;
			wm.latency[i * 2 + 1] = (value >> 16) & 0x1fff;
		}
	}
	uint32 sagvValue;
	if (latency != NULL)
		wm.sagv_block_time = sagvBlockTime;
	else if (live(XE_MTL_LATENCY_SAGV, sagvValue))
		wm.sagv_block_time = sagvValue & 0x1fff;
	printf("\n== Watermarks: inputs\n");
	printf("  latencies          %u %u %u %u %u %u us, SAGV block time %u us "
		"(%s)\n", wm.latency[0], wm.latency[1], wm.latency[2], wm.latency[3],
		wm.latency[4], wm.latency[5], wm.sagv_block_time, latencySource);
	printf("  pipe A             %" B_PRIu32 " kHz, htotal %" B_PRIu32 ", plane "
		"%" B_PRIu32 " wide; pipe B %" B_PRIu32 " kHz, htotal %" B_PRIu32
		", plane %" B_PRIu32 " wide (linear XRGB8888)\n",
		wm.pipes[0].pixel_clock, wm.pipes[0].h_total, wm.pipes[0].plane_width,
		wm.pipes[1].pixel_clock, wm.pipes[1].h_total, wm.pipes[1].plane_width);
	counts wmCounts;
	memset(&wmCounts, 0, sizeof(wmCounts));
	if (!haveLatencies)
		printf("  not computed: the latencies are not known\n");
	else if (!xe_bringup_compute_watermarks(&wm, plan)) {
		printf("  not computed: %s\n", plan->error != NULL ? plan->error
			: "plan too long");
	} else {
		printf("  adjusted latency   %u %u %u %u %u %u us (WaWmMemoryReadLatency)"
			"\n  highest level      pipe A %u, pipe B %u; cursor reserves %u / "
			"%u blocks\n", plan->wm_latency[0], plan->wm_latency[1],
			plan->wm_latency[2], plan->wm_latency[3], plan->wm_latency[4],
			plan->wm_latency[5], plan->wm_level[0], plan->wm_level[1],
			plan->cursor_blocks[0], plan->cursor_blocks[1]);
		report(*plan, wmCounts);
	}
	c.match += wmCounts.match;
	c.explained += wmCounts.explained;
	c.differ += wmCounts.differ;
	c.unread += wmCounts.unread;

	printf("\n== Summary\n");
	printf("  compared registers: %" B_PRIu32 " match, %" B_PRIu32
		" differ only in explained bits, %" B_PRIu32 " DIFFER, %" B_PRIu32
		" not readable\n", c.match, c.explained, c.differ, c.unread);
	printf("  computed only: %" B_PRIu32 " steps (sequence writes, C10 PHY "
		"registers)\n", c.computed_only);
	printf("  nothing was written (no MMIO, message-bus or GMBUS writes)\n");
	free(plan);
	free(sReference);
	sReference = NULL;
	return c.differ == 0 ? 0 : 3;
}


int
main(int argc, char** argv)
{
	const char* timingSource = "live";
	int forcedRate = 0, forcedLanes = 0, forcedBpp = 0, forcedSsc = -1;
	int forcedPanel = -1;
	bool hdmi = false, audio = false, limitedRange = false, extend = true;
	bool haveLatency = false;
	uint16 latency[XE_WM_LEVELS] = {};
	uint16 sagvBlockTime = 0;
	const char* edidPath = NULL;
	const char* referencePath = NULL;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--hdmi") == 0)
			hdmi = true;
		else if (strcmp(argv[i], "--edid") == 0 && i + 1 < argc)
			edidPath = argv[++i];
		else if (strcmp(argv[i], "--reference") == 0 && i + 1 < argc)
			referencePath = argv[++i];
		else if (strcmp(argv[i], "--audio") == 0 && i + 1 < argc)
			audio = strcmp(argv[++i], "on") == 0;
		else if (strcmp(argv[i], "--latency") == 0 && i + 1 < argc) {
			unsigned int l[7] = {};
			int count = sscanf(argv[++i], "%u,%u,%u,%u,%u,%u,%u", &l[0], &l[1],
				&l[2], &l[3], &l[4], &l[5], &l[6]);
			if (count < XE_WM_LEVELS)
				usage(argv[0]);
			for (int level = 0; level < XE_WM_LEVELS; level++)
				latency[level] = (uint16)l[level];
			sagvBlockTime = (uint16)l[6];
			haveLatency = true;
		} else if (strcmp(argv[i], "--range") == 0 && i + 1 < argc)
			limitedRange = strcmp(argv[++i], "limited") == 0;
		else if (strcmp(argv[i], "--layout") == 0 && i + 1 < argc)
			extend = strcmp(argv[++i], "single") != 0;
		else if (strcmp(argv[i], "--timing") == 0 && i + 1 < argc)
			timingSource = argv[++i];
		else if (strcmp(argv[i], "--link") == 0 && i + 1 < argc) {
			if (sscanf(argv[++i], "%d,%d", &forcedRate, &forcedLanes) != 2)
				usage(argv[0]);
		} else if (strcmp(argv[i], "--bpp") == 0 && i + 1 < argc)
			forcedBpp = atoi(argv[++i]);
		else if (strcmp(argv[i], "--ssc") == 0 && i + 1 < argc)
			forcedSsc = strcmp(argv[++i], "on") == 0 ? 1 : 0;
		else if (strcmp(argv[i], "--panel") == 0 && i + 1 < argc)
			forcedPanel = atoi(argv[++i]);
		else
			usage(argv[0]);
	}

	if (hdmi) {
		if (edidPath == NULL)
			usage(argv[0]);
		return rehearse_hdmi(edidPath, referencePath, audio, limitedRange,
			extend, haveLatency ? latency : NULL, sagvBlockTime);
	}
	if (edidPath != NULL || referencePath != NULL)
		usage(argv[0]);

	int fd;
	if (!read_probe(fd))
		return 1;
	if (ioctl(fd, INTEL_XE_PROBE_GET_INFO, &sInfo, sizeof(sInfo)) != 0)
		memset(&sInfo, 0, sizeof(sInfo));
	sGgtt = (intel_xe_probe_ggtt*)calloc(1, sizeof(*sGgtt));
	if (sGgtt != NULL && ioctl(fd, INTEL_XE_PROBE_READ_GGTT, sGgtt,
			sizeof(*sGgtt)) != 0) {
		// only possible while plane 1 is enabled
		free(sGgtt);
		sGgtt = NULL;
	}
	sOpRegion = (intel_xe_probe_opregion*)calloc(1, sizeof(*sOpRegion));
	if (sOpRegion != NULL && ioctl(fd, INTEL_XE_PROBE_READ_OPREGION, sOpRegion,
			sizeof(*sOpRegion)) != 0) {
		free(sOpRegion);
		sOpRegion = NULL;
	}
	close(fd);

	uint32 gmd = live_or_zero(XE_GMD_ID_DISPLAY);
	if (XE_GMD_ID_ARCH(gmd) != 30 || XE_GMD_ID_RELEASE(gmd) != 2) {
		fprintf(stderr, "display IP 0x%08" B_PRIx32 " is not 30.02\n", gmd);
		return 1;
	}

	vbt_info vbt;
	parse_vbt(vbt);

	// --- inputs, each with its source
	xe_bringup_input in;
	memset(&in, 0, sizeof(in));
	printf("== Inputs\n");

	xe_bringup_timing liveTiming;
	memset(&liveTiming, 0, sizeof(liveTiming));
	bool haveLive = live_timing(liveTiming);

	int panel = forcedPanel;
	const char* panelSource = "--panel";
	if (panel < 0 && vbt.panel_type >= 0 && vbt.panel_type < 16) {
		panel = vbt.panel_type;
		panelSource = "VBT panel_type";
	}
	if (panel < 0 && haveLive) {
		// panel_type 0xff: Linux matches the EDID PnP ID, which needs AUX;
		// take the VBT entry with the running resolution instead.
		for (int i = 0; i < 16 && panel < 0; i++) {
			xe_bringup_timing candidate;
			const uint8* dtd = vbt_panel_dtd(vbt, i);
			if (dtd != NULL && parse_dtd(dtd, true, candidate)
				&& candidate.h_display == liveTiming.h_display
				&& candidate.v_display == liveTiming.v_display)
				panel = i;
		}
		panelSource = "VBT entry with the running resolution (PnP ID match "
			"would need the EDID over AUX)";
	}
	if (panel < 0)
		panel = 0;
	printf("  VBT panel          %d (%s; VBT panel_type %d)\n", panel,
		panelSource, vbt.panel_type);

	if (strcmp(timingSource, "live") == 0) {
		if (!haveLive) {
			fprintf(stderr, "live timing not readable\n");
			return 1;
		}
		in.timing = liveTiming;
		printf("  timing             live transcoder registers (the timing "
			"registers then only check the encoding; EDID over AUX would be "
			"the source)\n");
	} else if (strcmp(timingSource, "vbt") == 0) {
		const uint8* dtd = vbt_panel_dtd(vbt, panel);
		if (dtd == NULL || !parse_dtd(dtd, true, in.timing)) {
			fprintf(stderr, "no VBT DTD for panel %d\n", panel);
			return 1;
		}
		printf("  timing             VBT panel %d DTD\n", panel);
	} else if (strncmp(timingSource, "edid=", 5) == 0) {
		uint8 edid[128];
		FILE* file = fopen(timingSource + 5, "rb");
		if (file == NULL || fread(edid, 1, sizeof(edid), file) != sizeof(edid)
			|| !parse_dtd(edid + 54, false, in.timing)) {
			fprintf(stderr, "cannot read a DTD from %s\n", timingSource + 5);
			return 1;
		}
		fclose(file);
		printf("  timing             EDID file %s, first DTD\n",
			timingSource + 5);
	} else
		usage(argv[0]);
	const xe_bringup_timing& t = in.timing;
	printf("                     %" B_PRIu32 " kHz %ux%u, H %u-%u/%u, V %u-%u/"
		"%u, %chsync %cvsync\n", t.pixel_clock, t.h_display, t.v_display,
		t.h_sync_start, t.h_sync_end, t.h_total, t.v_sync_start, t.v_sync_end,
		t.v_total, t.positive_hsync ? '+' : '-', t.positive_vsync ? '+' : '-');

	uint32 ddi = live_or_zero(XE_TRANS_DDI_FUNC_CTL);
	in.link_rate = forcedRate != 0 ? forcedRate
		: live_or_zero(XE_DDI_CLK_VALFREQ_A);
	in.lanes = forcedLanes != 0 ? forcedLanes : XE_TRANS_DDI_PORT_WIDTH(ddi);
	printf("  link               %" B_PRIu32 " kHz x%" B_PRIu32 " (%s; the "
		"VBT has no eDP link parameters, Linux takes them from DPCD over "
		"AUX)\n", in.link_rate, in.lanes, forcedRate != 0 ? "--link"
			: "live DDI_CLK_VALFREQ and TRANS_DDI_FUNC_CTL");
	static const uint32 kBpp[] = { 24, 30, 18, 36 };
	uint32 liveBpc = XE_TRANS_DDI_BPC(ddi);
	in.bpp = forcedBpp != 0 ? forcedBpp : liveBpc < 4 ? kBpp[liveBpc] : 24;
	printf("  pipe bpp           %" B_PRIu32 " (%s; Linux takes it from the "
		"EDID)\n", in.bpp, forcedBpp != 0 ? "--bpp" : "live");
	bool firmwareSsc
		= (live_or_zero(XE_PORT_CLOCK_CTL_A) & XE_PORT_SSC_ENABLE_PLLB) != 0;
	in.ssc = forcedSsc >= 0 ? forcedSsc != 0 : firmwareSsc;
	printf("  SSC                %s (%s; the VBT's enable_ssc is %s, so Linux "
		"would run %s; it also needs DPCD MAX_DOWNSPREAD)\n",
		in.ssc ? "on" : "off", forcedSsc >= 0 ? "--ssc"
			: "the firmware's PORT_CLOCK_CTL", vbt.ssc ? "1" : "0",
		vbt.ssc ? "with SSC" : "without SSC");
	in.enhanced_framing = true;
	printf("  enhanced framing   on (assumed; eDP panels support it, DPCD "
		"would confirm)\n");

	if (!vbt_panel_pps(vbt, panel, in.vbt_pps))
		printf("  VBT PPS            none\n");
	else {
		printf("  VBT PPS            T1+T3 %u, T8 %u, T9 %u, T10 %u, T11+T12 "
			"%u (x 100 us)\n", in.vbt_pps.power_up, in.vbt_pps.backlight_on,
			in.vbt_pps.backlight_off, in.vbt_pps.power_down,
			in.vbt_pps.power_cycle);
	}
	uint32 ppOn, ppOff, ppControl;
	if (live(XE_PP_ON_DELAYS, ppOn) && live(XE_PP_OFF_DELAYS, ppOff)
		&& live(XE_PP_CONTROL, ppControl)) {
		in.have_bios_pps = true;
		in.bios_pps.power_up = (ppOn >> 16) & 0x1fff;
		in.bios_pps.backlight_on = ppOn & 0x1fff;
		in.bios_pps.power_down = (ppOff >> 16) & 0x1fff;
		in.bios_pps.backlight_off = ppOff & 0x1fff;
		uint32 cycle = (ppControl >> 4) & 0x1f;
		in.bios_pps.power_cycle = cycle > 0 ? (cycle - 1) * 1000 : 0;
		printf("  current PPS        T1+T3 %u, T8 %u, T9 %u, T10 %u, T11+T12 "
			"%u (Linux uses max(current, VBT))\n", in.bios_pps.power_up,
			in.bios_pps.backlight_on, in.bios_pps.backlight_off,
			in.bios_pps.power_down, in.bios_pps.power_cycle);
	}

	static const uint32 kRef[] = { 24000, 19200, 38400 };
	uint32 refField = XE_DSSM_REFCLK(live_or_zero(XE_SKL_DSSM));
	in.cdclk_reference = refField < 3 ? kRef[refField] : 0;
	in.raw_clock = 38400;
	in.pwm_frequency_hz = 200;
	if (vbt.backlight != NULL && vbt.backlight_size >= 1 + 16 * 6) {
		const uint8* entry = vbt.backlight + 1 + panel * 6;
		in.pwm_frequency_hz = entry[1] | (entry[2] << 8);
		in.pwm_active_low = (entry[0] & 0x4) != 0;
	}
	in.pwm_bios_frequency = live_or_zero(XE_BLC_PWM_FREQ1);
	in.pwm_duty = live_or_zero(XE_BLC_PWM_DUTY1);
	printf("  backlight          VBT %" B_PRIu32 " Hz%s, current period %"
		B_PRIu32 ", duty %" B_PRIu32 " (kept)\n", in.pwm_frequency_hz,
		in.pwm_active_low ? " active low" : "", in.pwm_bios_frequency,
		in.pwm_duty);

	in.plane_width = t.h_display;
	in.plane_height = t.v_display;
	in.plane_stride = (t.h_display * 4 + 63) & ~63u;
	// own mode's policy range: lowest 256 KiB-aligned range from 8 MiB that
	// does not overlap the firmware's surface
	// Which buffer is scanned out: the firmware's surface maps the EFI frame
	// buffer; ours (own mode) lies in the driver's part of the GGTT.
	uint32 liveSurface = live_or_zero(XE_PLANE_SURF_1) & XE_PLANE_SURF_ADDR_MASK;
	uint64 bytes = (uint64)in.plane_stride * in.plane_height;
	uint64 aligned = (bytes + XE_PLANE_LINEAR_ALIGNMENT - 1)
		& ~(uint64)(XE_PLANE_LINEAR_ALIGNMENT - 1);
	bool firmwareSurface;
	const char* surfaceSource;
	if (sGgtt != NULL && sGgtt->count > 0) {
		uint64 address = sGgtt->ptes[0] & XE_GGTT_PTE_ADDR_MASK;
		firmwareSurface = sInfo.boot_fb_valid
			&& sInfo.bar2_base + address == sInfo.boot_fb_physical;
		surfaceSource = "from its GGTT entry";
	} else {
		firmwareSurface = !(liveSurface >= XE_GGTT_DRIVER_START
			&& (uint64)liveSurface + aligned <= XE_GGTT_DRIVER_END);
		surfaceSource = "plane disabled, GGTT entries not readable; judged by "
			"its GGTT range";
	}
	uint64 surface = liveSurface;
	if (firmwareSurface) {
		surface = XE_GGTT_DRIVER_START;
		if (surface < liveSurface + bytes && surface + aligned > liveSurface) {
			surface = (liveSurface + bytes + XE_PLANE_LINEAR_ALIGNMENT - 1)
				& ~(uint64)(XE_PLANE_LINEAR_ALIGNMENT - 1);
		}
	}
	in.plane_surface = (uint32)surface;
	printf("  scanout            %s at GGTT 0x%08" B_PRIx32 " (%s)\n",
		firmwareSurface ? "the firmware's surface (adopt)"
			: "our own buffer (own mode)", liveSurface, surfaceSource);
	in.active_pipes = 1;
	printf("  plane              %" B_PRIu32 "x%" B_PRIu32 " stride %" B_PRIu32
		", our buffer at GGTT 0x%08" B_PRIx32 " (own-mode policy)\n",
		in.plane_width, in.plane_height, in.plane_stride, in.plane_surface);

	// --- compute and compare
	xe_bringup_plan* plan = (xe_bringup_plan*)calloc(1, sizeof(*plan));
	if (plan == NULL)
		return 1;
	if (!xe_bringup_compute(&in, plan)) {
		fprintf(stderr, "cannot compute: %s\n",
			plan->error != NULL ? plan->error : "plan too long");
		return 1;
	}
	printf("\n== Derived\n");
	printf("  CDCLK              %" B_PRIu32 " kHz (VCO %" B_PRIu32 "; the pixel "
		"rate needs >= %" B_PRIu32 " kHz at 2 pixels per clock)\n",
		plan->cdclk, plan->cdclk_vco, plan->min_cdclk);
	printf("  C10 PLL            port clock %" B_PRIu32 " kHz recomputed from "
		"the table (link rate %" B_PRIu32 ")\n", plan->c10_port_clock,
		in.link_rate);
	printf("  M/N                data 0x%06" B_PRIx32 "/0x%06" B_PRIx32
		", link 0x%06" B_PRIx32 "/0x%06" B_PRIx32 "\n", plan->data_m,
		plan->data_n, plan->link_m, plan->link_n);
	printf("  PPS programmed     T1+T3 %u, T8 %u, T9 %u, T10 %u, T11+T12 %u\n",
		plan->pps.power_up, plan->pps.backlight_on, plan->pps.backlight_off,
		plan->pps.power_down, plan->pps.power_cycle);

	// intel_xe's soft blank (DPMS) disables plane 1 (own mode) and sets the
	// backlight duty to 0 while the pipe keeps running.
	uint32 control = live_or_zero(XE_PLANE_CTL_1);
	bool pipeRunning = (live_or_zero(XE_TRANSCONF) & XE_TRANSCONF_ENABLE) != 0;
	bool blanked = pipeRunning && (control & XE_PLANE_CTL_ENABLE) == 0
		&& in.pwm_duty == 0;
	if (blanked) {
		printf("\n  note: the panel is soft-blanked (DPMS): plane 1 disabled, "
			"backlight duty 0, pipe running. PLANE_CTL bit 31 and the duty "
			"are compared as such.\n");
		for (uint32 i = 0; i < plan->count; i++) {
			xe_bringup_step& s = plan->steps[i];
			if (s.kind == XE_BRINGUP_FINAL && s.offset == XE_PLANE_CTL_1) {
				s.expected_diff |= XE_PLANE_CTL_ENABLE;
				s.note = "bit 31: plane 1 is disabled by intel_xe's soft blank "
					"(DPMS) at the time of this run; bit 3 is Allow Double "
					"Buffer Update Disable (Intel PRM), reset default 1, which "
					"Linux's full write clears";
			}
		}
	}

	counts c;
	report(*plan, c);

	printf("\n== Summary\n");
	printf("  compared registers: %" B_PRIu32 " match, %" B_PRIu32
		" differ only in explained bits, %" B_PRIu32 " DIFFER, %" B_PRIu32
		" not readable\n", c.match, c.explained, c.differ, c.unread);
	printf("  computed only: %" B_PRIu32 " steps (sequence writes, C10 PHY "
		"registers, DPCD writes)\n", c.computed_only);
	printf("  nothing was written (no MMIO, message-bus or AUX writes)\n");
	free(plan);
	free(sOpRegion);
	free(sGgtt);
	return c.differ == 0 ? 0 : 3;
}
