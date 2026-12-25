/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	xe_hdmi_probe: what an external HDMI output on Wildcat Lake would start
	from, read through the intel_xe_probe driver.

	- The VBT's child devices (the board's ports): DDI, signal type, DDC
	  pin, AUX channel, HDMI settings.
	- Hotplug state of DDI A/B and the TC ports, read only.
	- The state of pipe B, transcoder B and DDI B (did the firmware light
	  an HDMI monitor?).
	- With --read-edid, the EDID of the monitor on DDI B's DDC pin over
	  GMBUS, decoded: preferred mode, range limits, HDMI and HDMI Forum
	  TMDS limits. This is the only option that writes registers (GMBUS0 and
	  GMBUS1, in the probe driver); without it, nothing is written.

	Usage: xe_hdmi_probe [--read-edid] [--save-edid <file>]
	       xe_hdmi_probe --vbt-file <file> [--edid-file <file>]
	The second form decodes files and does not open the device.
*/


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <graphic_driver.h>

#include "intel_xe.h"
#include "intel_xe_probe.h"
#include "intel_xe_regs.h"


static intel_xe_probe_regs sBase;
static intel_xe_probe_regs sDisplay;


//! A register from the probe's lists; false if it was not read.
static bool
live(uint32 offset, uint32& value)
{
	const intel_xe_probe_regs* lists[] = { &sDisplay, &sBase };
	for (size_t l = 0; l < B_COUNT_OF(lists); l++) {
		for (uint32 i = 0; i < lists[l]->count; i++) {
			const intel_xe_probe_reg& reg = lists[l]->regs[i];
			if (reg.offset == offset && (reg.flags & XE_REG_READ) != 0) {
				value = reg.value;
				return true;
			}
		}
	}
	value = 0;
	return false;
}


static void
print_reg(const char* name, uint32 offset)
{
	uint32 value;
	if (live(offset, value)) {
		printf("  %-20s [0x%06" B_PRIx32 "] = 0x%08" B_PRIx32 "\n", name,
			offset, value);
	} else
		printf("  %-20s [0x%06" B_PRIx32 "]   (not read)\n", name, offset);
}


//	#pragma mark - VBT child devices (intel_vbt_defs.h, intel_bios.c)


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


/*!	DVO port to DDI for display version >= 13 (dvo_port_to_port(),
	xelpd_port_mapping): DPA/HDMIA = A, B, C, D, E, then F..I = TC1..TC4.
*/
static const char*
ddi_name(uint8 dvoPort)
{
	switch (dvoPort) {
		case 0: case 10: return "A";
		case 1: case 7: return "B";
		case 2: case 8: return "C";
		case 3: case 9: return "D";
		case 11: case 12: return "E";
		case 13: case 14: return "TC1";
		case 15: case 16: return "TC2";
		case 17: case 18: return "TC3";
		case 19: case 20: return "TC4";
	}
	return "?";
}


//! VBT DDC pin to GMBUS pin (map_ddc_pin(), adlp_ddc_pin_map); 0 = none.
static uint32
gmbus_pin(uint8 ddcPin)
{
	switch (ddcPin) {
		case 1: return 1;	// DDI A
		case 2: return 2;	// DDI B
		case 3: return 9;	// TC1
		case 4: return 10;
		case 5: return 11;
		case 6: return 12;
	}
	return 0;
}


//! VBT AUX channel (adlp_aux_ch_map): 0x40 A, 0x10 B, 0x60..0x90 USB-C 1..4.
static const char*
aux_name(uint8 aux)
{
	switch (aux) {
		case 0x40: return "A";
		case 0x10: return "B";
		case 0x20: return "C";
		case 0x30: return "D";
		case 0x50: return "E";
		case 0x60: return "USBC1";
		case 0x70: return "USBC2";
		case 0x80: return "USBC3";
		case 0x90: return "USBC4";
	}
	return "none";
}


//! VBT hdmi_max_data_rate (intel_bios_hdmi_max_tmds_clock()), in MHz.
static uint32
vbt_hdmi_max_rate(uint8 code)
{
	static const uint32 kRates[] = { 0, 297, 165, 594, 340, 300 };
	return code < B_COUNT_OF(kRates) ? kRates[code] : 0;
}


/*!	Prints the child devices and returns the GMBUS pin of the first HDMI
	capable port that is not a TC port (0 if none).
*/
static uint32
print_vbt_children(const uint8* vbt, uint32 vbtSize)
{
	printf("== Ports (VBT child devices)\n");
	if (vbtSize < 0x30 || memcmp(vbt, "$VBT", 4) != 0) {
		printf("  no VBT\n");
		return 0;
	}
	uint32 bdbOffset;
	memcpy(&bdbOffset, vbt + 28, 4);
	if (bdbOffset + 22 > vbtSize) {
		printf("  VBT header out of range\n");
		return 0;
	}
	const uint8* bdb = vbt + bdbOffset;
	uint16 version, headerSize, bdbSize;
	memcpy(&version, bdb + 16, 2);
	memcpy(&headerSize, bdb + 18, 2);
	memcpy(&bdbSize, bdb + 20, 2);
	if (bdbOffset + bdbSize > vbtSize)
		bdbSize = vbtSize - bdbOffset;

	uint32 size;
	const uint8* block = find_block(bdb, bdbSize, headerSize,
		XE_BDB_GENERAL_DEFINITIONS, &size);
	if (block == NULL || size < 5 || block[4] < 34) {
		printf("  no general definitions block (BDB %u)\n", version);
		return 0;
	}
	uint32 childSize = block[4];
	uint32 count = (size - 5) / childSize;
	printf("  BDB version %u, %" B_PRIu32 " child slots of %" B_PRIu32
		" bytes\n", version, count, childSize);

	uint32 hdmiPin = 0;
	for (uint32 i = 0; i < count; i++) {
		const uint8* c = block + 5 + i * childSize;
		uint16 type = c[2] | (c[3] << 8);
		if (type == 0)
			continue;
		uint8 dvoPort = c[16];
		uint8 ddcPin = c[19];
		uint8 flags = c[23];
		uint8 aux = c[25];
		uint8 tcFlags = c[33];
		bool hdmi = (type & (1u << 4)) != 0 && (type & (1u << 11)) == 0;
			// TMDS/DVI signalling and not "not HDMI output"
		bool dp = (type & (1u << 2)) != 0;
		bool internal = (type & (1u << 12)) != 0;
		bool tc = (tcFlags & 0x3) != 0;

		printf("  child %" B_PRIu32 ": DDI %-4s type 0x%04x (%s%s%s%s)\n", i,
			ddi_name(dvoPort), type, internal ? "internal " : "",
			dp ? "DP" : "", dp && hdmi ? "+" : "", hdmi ? "HDMI" : "");
		printf("    DDC pin %u (GMBUS pin %" B_PRIu32 "), AUX %s, lane "
			"reversal %u, max lanes %u", ddcPin, gmbus_pin(ddcPin),
			aux_name(aux), (flags >> 1) & 1, ((flags >> 6) & 3) + 1);
		if (tc)
			printf(", USB-C%s", (tcFlags & 0x2) != 0 ? "/TBT" : "");
		printf("\n");
		if (hdmi) {
			uint32 rate = vbt_hdmi_max_rate(c[6] >> 5);
			// intel_bios_hdmi_level_shift() ignores the level shifter on
			// display >= 14: HDMI takes the C10 table's last entry.
			printf("    HDMI: level shifter %u (unused on display 30), "
				"iboost %u, max TMDS %s",
				c[6] & 0x1f, (flags >> 3) & 1,
				rate == 0 ? "platform default" : "");
			if (rate != 0)
				printf("%" B_PRIu32 " MHz", rate);
			printf(", HPD invert %u, dongle detect %u\n", (flags >> 4) & 1,
				c[26]);
			if (!tc && !internal && hdmiPin == 0)
				hdmiPin = gmbus_pin(ddcPin);
		}
	}
	return hdmiPin;
}


//	#pragma mark - live state


static void
print_hotplug()
{
	printf("== Hotplug (read only)\n");
	uint32 control, isr, tcControl, pica;
	bool haveControl = live(XE_SHOTPLUG_CTL_DDI, control);
	bool haveIsr = live(XE_SDEISR, isr);
	for (int ddi = 0; ddi < 2; ddi++) {
		if (!haveControl || !haveIsr) {
			printf("  DDI %c: not readable\n", 'A' + ddi);
			continue;
		}
		bool enabled = (control & XE_SHOTPLUG_HPD_ENABLE(ddi)) != 0;
		bool high = (isr & XE_SDE_DDI_HOTPLUG(ddi)) != 0;
		static const char* kPulse[] = { "none", "short", "long",
			"short+long" };
		printf("  DDI %c: detection %s, live %s, latched pulse %s\n",
			'A' + ddi, enabled ? "enabled" : "DISABLED",
			!enabled ? "(not meaningful)" : high ? "CONNECTED"
				: "not connected",
			kPulse[XE_SHOTPLUG_HPD_STATUS(control, ddi)]);
	}
	if (live(XE_SHOTPLUG_CTL_TC, tcControl) && haveIsr) {
		for (int tc = 0; tc < 2; tc++) {
			printf("  TC%d: legacy detection %s, live %s\n", tc + 1,
				(tcControl & XE_SHOTPLUG_HPD_ENABLE(tc)) != 0 ? "enabled"
					: "disabled",
				(isr & XE_SDE_TC_HOTPLUG(tc)) != 0 ? "high" : "low");
		}
	}
	if (live(XE_PICAINTERRUPT_ISR, pica))
		printf("  PICAINTERRUPT_ISR 0x%08" B_PRIx32 " (TC alt mode/TBT)\n",
			pica);
	print_reg("SDEISR", XE_SDEISR);
	print_reg("SHOTPLUG_CTL_DDI", XE_SHOTPLUG_CTL_DDI);
	print_reg("SHOTPLUG_CTL_TC", XE_SHOTPLUG_CTL_TC);
	print_reg("SHPD_FILTER_CNT", XE_SHPD_FILTER_CNT);
}


static void
print_port_b()
{
	printf("== Pipe B / transcoder B / DDI B\n");
	uint32 wells = 0, value;
	if (live(XE_PWR_WELL_CTL1, value))
		wells |= value;
	if (live(XE_PWR_WELL_CTL2, value))
		wells |= value;
	printf("  PW_B %s\n", (wells & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_B)) != 0
		? "on" : "off");

	uint32 conf, function, buffer;
	bool running = live(XE_TRANSCONF + XE_PIPE_STRIDE, conf)
		&& (conf & XE_TRANSCONF_ENABLE) != 0;
	bool driven = live(XE_TRANS_DDI_FUNC_CTL + XE_TRANS_STRIDE, function)
		&& (function & XE_TRANS_DDI_FUNC_ENABLE) != 0;
	bool bufferOn = live(XE_DDI_BUF_CTL_B, buffer)
		&& (buffer & XE_DDI_BUF_CTL_ENABLE) != 0;
	printf("  transcoder B %s", running ? "running" : "off");
	if (driven) {
		static const char* kMode[] = { "HDMI", "DVI", "DP SST", "DP MST",
			"FDI", "?", "?", "?" };
		printf(", drives port %" B_PRIu32 " in %s mode",
			XE_TRANS_DDI_PORT(function) - 1,
			kMode[XE_TRANS_DDI_MODE(function)]);
	}
	printf("; DDI B buffer %s\n", bufferOn ? "on" : "off");
	if (running || bufferOn)
		printf("  -> the firmware lights an output on pipe B/DDI B\n");
	print_reg("TRANSCONF_B", XE_TRANSCONF + XE_PIPE_STRIDE);
	print_reg("TRANS_DDI_FUNC_CTL_B", XE_TRANS_DDI_FUNC_CTL + XE_TRANS_STRIDE);
	print_reg("TRANS_HTOTAL_B", XE_TRANS_HTOTAL + XE_TRANS_STRIDE);
	print_reg("TRANS_VTOTAL_B", XE_TRANS_VTOTAL + XE_TRANS_STRIDE);
	print_reg("PLANE_CTL_1_B", XE_PLANE_CTL_1 + XE_PIPE_STRIDE);
	print_reg("PLANE_SURF_1_B", XE_PLANE_SURF_1 + XE_PIPE_STRIDE);
	print_reg("DDI_BUF_CTL_B", XE_DDI_BUF_CTL_B);
	print_reg("DDI_CLK_VALFREQ_B", XE_DDI_CLK_VALFREQ_B);
	print_reg("PORT_BUF_CTL1_B", XE_PORT_BUF_CTL1_B);
	print_reg("PORT_CLOCK_CTL_B", XE_PORT_CLOCK_CTL_B);
	print_reg("GMBUS0", XE_GMBUS0);
	print_reg("GMBUS1", XE_GMBUS1);
	print_reg("GMBUS4", XE_GMBUS4);
}


//	#pragma mark - EDID


static void
print_dtd(const char* label, const uint8* d)
{
	uint32 clock = (d[0] | (d[1] << 8)) * 10;
	uint32 ha = d[2] | ((d[4] >> 4) << 8);
	uint32 hb = d[3] | ((d[4] & 0xf) << 8);
	uint32 va = d[5] | ((d[7] >> 4) << 8);
	uint32 vb = d[6] | ((d[7] & 0xf) << 8);
	uint32 hso = d[8] | (((d[11] >> 6) & 3) << 8);
	uint32 hsw = d[9] | (((d[11] >> 4) & 3) << 8);
	uint32 vso = (d[10] >> 4) | (((d[11] >> 2) & 3) << 4);
	uint32 vsw = (d[10] & 0xf) | ((d[11] & 3) << 4);
	uint32 htotal = ha + hb, vtotal = va + vb;
	bool interlaced = (d[17] & 0x80) != 0;
	bool separate = (d[17] & 0x18) == 0x18;
	uint32 milliHz = htotal != 0 && vtotal != 0
		? (uint32)((uint64)clock * 1000000 / ((uint64)htotal * vtotal)) : 0;
	printf("  %s %" B_PRIu32 "x%" B_PRIu32 "%s @ %" B_PRIu32 ".%02" B_PRIu32
		" Hz, %" B_PRIu32 " kHz\n", label, ha, va, interlaced ? "i" : "",
		milliHz / 1000, milliHz % 1000 / 10, clock);
	printf("      h %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32
		", v %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32
		", sync %s\n", ha, ha + hso, ha + hso + hsw, htotal, va, va + vso,
		va + vso + vsw, vtotal, !separate ? "composite/other"
			: (d[17] & 0x02) != 0 ? ((d[17] & 0x04) != 0 ? "+h +v" : "+h -v")
			: ((d[17] & 0x04) != 0 ? "-h +v" : "-h -v"));
}


static bool
block_checksum_ok(const uint8* block)
{
	uint8 sum = 0;
	for (int i = 0; i < INTEL_XE_EDID_BLOCK_SIZE; i++)
		sum += block[i];
	return sum == 0;
}


//! Decodes the CTA-861 extension's data blocks; returns its max TMDS (MHz).
static uint32
print_cta(const uint8* cta, bool& _hdmi, bool& _scdc)
{
	uint8 dtdStart = cta[2];
	printf("  CTA-861 revision %u: RGB%s%s%s\n", cta[1],
		(cta[3] & 0x20) != 0 ? ", YCbCr 4:4:4" : "",
		(cta[3] & 0x10) != 0 ? ", YCbCr 4:2:2" : "",
		(cta[3] & 0x40) != 0 ? ", basic audio" : "");
	uint32 maxTmds = 0;
	if (dtdStart < 4 || dtdStart > 127)
		dtdStart = 4;	// no data blocks
	for (uint32 i = 4; i < dtdStart;) {
		uint8 tag = cta[i] >> 5;
		uint8 length = cta[i] & 0x1f;
		const uint8* p = cta + i + 1;
		if (i + 1 + length > dtdStart)
			break;
		if (tag == 2) {
			printf("  video VICs:");
			for (uint32 v = 0; v < length; v++) {
				uint8 vic = p[v];
				bool native = (vic & 0x80) != 0 && (vic & 0x7f) <= 64;
				printf(" %u%s", native ? vic & 0x7f : vic,
					native ? "*" : "");
			}
			printf("  (* native)\n");
		} else if (tag == 3 && length >= 3) {
			uint32 oui = p[0] | (p[1] << 8) | (p[2] << 16);
			if (oui == 0x000c03) {
				_hdmi = true;
				printf("  HDMI VSDB: physical address %u.%u.%u.%u",
					length >= 5 ? p[3] >> 4 : 0, length >= 5 ? p[3] & 0xf : 0,
					length >= 5 ? p[4] >> 4 : 0, length >= 5 ? p[4] & 0xf : 0);
				if (length >= 6) {
					printf(", deep colour%s%s%s", (p[5] & 0x40) != 0
						? " 48" : "", (p[5] & 0x20) != 0 ? " 36" : "",
						(p[5] & 0x10) != 0 ? " 30" : "");
				}
				if (length >= 7 && p[6] != 0) {
					printf(", max TMDS %u MHz", p[6] * 5);
					if (maxTmds == 0)
						maxTmds = p[6] * 5;
				}
				printf("\n");
			} else if (oui == 0xc45dd8 && length >= 6) {
				_scdc = (p[5] & 0x80) != 0;
				printf("  HDMI Forum VSDB: version %u, max TMDS character "
					"rate %u MHz, SCDC %s, max FRL %u\n", p[3], p[4] * 5,
					_scdc ? "yes" : "no", length >= 7 ? p[6] >> 4 : 0);
				if (p[4] != 0)
					maxTmds = p[4] * 5;
			} else
				printf("  vendor block OUI %06" B_PRIx32 "\n", oui);
		} else if (tag == 7 && length >= 1) {
			printf("  extended block tag %u, %u bytes\n", p[0], length);
		} else if (tag == 1)
			printf("  audio block, %u bytes\n", length);
		else if (tag == 4)
			printf("  speaker allocation block\n");
		i += 1 + length;
	}
	for (uint32 d = cta[2]; d >= 4 && d + 18 <= 127; d += 18) {
		if (cta[d] == 0 && cta[d + 1] == 0)
			break;
		print_dtd("CTA DTD  ", cta + d);
	}
	return maxTmds;
}


static void
print_edid(const uint8* edid, uint32 blocks)
{
	static const uint8 kHeader[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0 };
	printf("== EDID (%" B_PRIu32 " block%s)\n", blocks, blocks == 1 ? "" : "s");
	if (memcmp(edid, kHeader, 8) != 0) {
		printf("  no EDID header\n");
		return;
	}
	for (uint32 b = 0; b < blocks; b++) {
		if (!block_checksum_ok(edid + b * INTEL_XE_EDID_BLOCK_SIZE))
			printf("  block %" B_PRIu32 ": BAD CHECKSUM\n", b);
	}
	uint16 id = (edid[8] << 8) | edid[9];
	printf("  vendor %c%c%c product 0x%04x, made week %u of %u, EDID %u.%u, "
		"%u extension block%s\n", '@' + ((id >> 10) & 0x1f),
		'@' + ((id >> 5) & 0x1f), '@' + (id & 0x1f), edid[10] | (edid[11] << 8),
		edid[16], 1990 + edid[17], edid[18], edid[19], edid[126],
		edid[126] == 1 ? "" : "s");
	printf("  input %s, max image %u x %u cm\n",
		(edid[20] & 0x80) != 0 ? "digital" : "analog", edid[21], edid[22]);

	uint32 rangeMaxClock = 0;
	bool havePreferred = false;
	for (int i = 0; i < 4; i++) {
		const uint8* d = edid + 54 + i * 18;
		if (d[0] != 0 || d[1] != 0) {
			print_dtd(havePreferred ? "DTD      " : "preferred", d);
			havePreferred = true;
			continue;
		}
		if (d[3] == 0xfc || d[3] == 0xff) {
			char text[14];
			memcpy(text, d + 5, 13);
			text[13] = '\0';
			for (int c = 0; c < 13; c++) {
				if (text[c] == '\n')
					text[c] = '\0';
			}
			printf("  %s \"%s\"\n", d[3] == 0xfc ? "name  " : "serial", text);
		} else if (d[3] == 0xfd) {
			rangeMaxClock = d[9] * 10;
			printf("  range limits: %u-%u Hz vertical, %u-%u kHz horizontal, "
				"max pixel clock %" B_PRIu32 " MHz\n", d[5], d[6], d[7], d[8],
				rangeMaxClock);
		}
	}

	bool hdmi = false, scdc = false, displayId = false;
	uint32 maxTmds = 0;
	for (uint32 b = 1; b < blocks; b++) {
		const uint8* ext = edid + b * INTEL_XE_EDID_BLOCK_SIZE;
		if (ext[0] == 0x02)
			maxTmds = print_cta(ext, hdmi, scdc);
		else if (ext[0] == 0x70) {
			displayId = true;
			printf("  extension block %" B_PRIu32 ": DisplayID (not decoded)\n",
				b);
		} else
			printf("  extension block %" B_PRIu32 ": tag 0x%02x\n", b, ext[0]);
	}
	if (blocks <= edid[126] && edid[126] > 0) {
		printf("  (only %" B_PRIu32 " of %u blocks read)\n", blocks,
			edid[126] + 1);
	}

	if (displayId && !hdmi) {
		// a panel (eDP) EDID; HDMI/DVI does not apply
		return;
	}
	printf("  => sink: %s", hdmi ? "HDMI" : "DVI (no HDMI VSDB: no infoframes,"
		" no audio)");
	if (hdmi) {
		if (maxTmds != 0)
			printf(", max TMDS %" B_PRIu32 " MHz", maxTmds);
		else
			printf(", max TMDS not stated (HDMI 1.x: 165 MHz)");
		printf(", scrambling (> 340 MHz) %s", scdc ? "possible (SCDC)"
			: "not possible");
	}
	printf("\n");
}


static bool
read_file(const char* path, uint8* buffer, size_t size, size_t& _length)
{
	FILE* file = fopen(path, "rb");
	if (file == NULL) {
		fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno));
		return false;
	}
	_length = fread(buffer, 1, size, file);
	fclose(file);
	return true;
}


/*!	Sends INTEL_XE_CLONE_CONTROL to the intel_xe driver. Only while
	app_server already runs on it: opening the device otherwise starts the
	driver.
*/
static int
clone_control(uint32 operation)
{
	DIR* dir = opendir("/dev/graphics");
	if (dir == NULL) {
		fprintf(stderr, "no /dev/graphics: %s\n", strerror(errno));
		return 1;
	}
	int result = 1;
	bool found = false;
	while (struct dirent* entry = readdir(dir)) {
		if (strncmp(entry->d_name, "intel_xe_", 9) != 0)
			continue;
		char path[B_PATH_NAME_LENGTH];
		snprintf(path, sizeof(path), "/dev/graphics/%s", entry->d_name);
		int fd = open(path, B_READ_WRITE);
		if (fd < 0)
			continue;
		char signature[B_FILE_NAME_LENGTH];
		if (ioctl(fd, B_GET_ACCELERANT_SIGNATURE, signature,
				sizeof(signature)) == 0
			&& strcmp(signature, INTEL_XE_ACCELERANT_NAME) == 0) {
			found = true;
			if (ioctl(fd, INTEL_XE_CLONE_CONTROL, &operation,
					sizeof(operation)) == 0) {
				printf("%s\n", operation == INTEL_XE_CLONE_CONFIRM
					? "clone confirmed: it stays on"
					: "clone turned off (until the monitor is plugged in again)");
				result = 0;
			} else {
				fprintf(stderr, "%s\n", operation == INTEL_XE_CLONE_CONFIRM
					? "no clone trial is running" : "the clone is off");
			}
		}
		close(fd);
		if (found)
			break;
	}
	closedir(dir);
	if (!found)
		fprintf(stderr, "the intel_xe driver is not in /dev/graphics\n");
	return result;
}


static void
usage(const char* name)
{
	fprintf(stderr, "usage: %s [--read-edid] [--save-edid <file>]\n"
		"       %s --vbt-file <file> [--edid-file <file>]\n"
		"       %s --confirm | --clone-off\n"
		"  --read-edid  read the EDID of the monitor on DDI B over GMBUS (the\n"
		"               only option that writes registers: GMBUS0/GMBUS1)\n"
		"  --confirm    keep the HDMI clone of a trial on (\"hdmi trial\")\n"
		"  --clone-off  turn the HDMI clone off until the next plug-in\n",
		name, name, name);
	exit(1);
}


int
main(int argc, char** argv)
{
	bool readEdid = false;
	const char* saveEdid = NULL;
	const char* vbtFile = NULL;
	const char* edidFile = NULL;
	for (int i = 1; i < argc; i++) {
		if (argc == 2 && strcmp(argv[i], "--confirm") == 0)
			return clone_control(INTEL_XE_CLONE_CONFIRM);
		if (argc == 2 && strcmp(argv[i], "--clone-off") == 0)
			return clone_control(INTEL_XE_CLONE_OFF);
		if (strcmp(argv[i], "--read-edid") == 0)
			readEdid = true;
		else if (strcmp(argv[i], "--save-edid") == 0 && i + 1 < argc) {
			saveEdid = argv[++i];
			readEdid = true;
		} else if (strcmp(argv[i], "--vbt-file") == 0 && i + 1 < argc)
			vbtFile = argv[++i];
		else if (strcmp(argv[i], "--edid-file") == 0 && i + 1 < argc)
			edidFile = argv[++i];
		else
			usage(argv[0]);
	}
	if ((vbtFile != NULL || edidFile != NULL) && readEdid)
		usage(argv[0]);

	if (vbtFile != NULL || edidFile != NULL) {
		// Offline: decode files only, no device access.
		static uint8 buffer[INTEL_XE_VBT_MAX_SIZE];
		size_t length;
		if (vbtFile != NULL) {
			if (!read_file(vbtFile, buffer, sizeof(buffer), length))
				return 1;
			print_vbt_children(buffer, length);
		}
		if (edidFile != NULL) {
			if (!read_file(edidFile, buffer, sizeof(buffer), length))
				return 1;
			uint32 blocks = length / INTEL_XE_EDID_BLOCK_SIZE;
			if (blocks > INTEL_XE_EDID_MAX_BLOCKS)
				blocks = INTEL_XE_EDID_MAX_BLOCKS;
			if (blocks == 0) {
				fprintf(stderr, "%s: shorter than one EDID block\n", edidFile);
				return 1;
			}
			print_edid(buffer, blocks);
		}
		return 0;
	}

	int fd = open("/dev/" INTEL_XE_PROBE_DEVICE_NAME, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "cannot open the probe: %s\n", strerror(errno));
		return 1;
	}
	if (ioctl(fd, INTEL_XE_PROBE_READ_BASE, &sBase, sizeof(sBase)) != 0
		|| ioctl(fd, INTEL_XE_PROBE_READ_DISPLAY, &sDisplay, sizeof(sDisplay))
			!= 0) {
		fprintf(stderr, "probe read failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	uint32 gmd;
	if (!live(XE_GMD_ID_DISPLAY, gmd) || XE_GMD_ID_ARCH(gmd) != 30) {
		fprintf(stderr, "display IP 0x%08" B_PRIx32 " is not version 30\n",
			gmd);
		close(fd);
		return 1;
	}

	uint32 hdmiPin = 0;
	intel_xe_probe_opregion* opRegion
		= (intel_xe_probe_opregion*)calloc(1, sizeof(*opRegion));
	if (opRegion != NULL && ioctl(fd, INTEL_XE_PROBE_READ_OPREGION, opRegion,
			sizeof(*opRegion)) == 0 && opRegion->vbt_size > 0)
		hdmiPin = print_vbt_children(opRegion->vbt, opRegion->vbt_size);
	else
		printf("== Ports: VBT not readable\n");
	free(opRegion);

	print_hotplug();
	print_port_b();

	int result = 0;
	if (readEdid) {
		if (hdmiPin != XE_GMBUS_PIN_DDI_B) {
			fprintf(stderr, "the VBT names no HDMI port on DDI B (GMBUS pin "
				"%" B_PRIu32 "); not reading\n", hdmiPin);
			close(fd);
			return 1;
		}
		intel_xe_probe_edid edid;
		memset(&edid, 0, sizeof(edid));
		edid.pin = hdmiPin;
		if (ioctl(fd, INTEL_XE_PROBE_READ_DDC_EDID, &edid, sizeof(edid))
				!= 0) {
			int error = errno;
			fprintf(stderr, "EDID read on GMBUS pin %" B_PRIu32 " failed: %s%s"
				"\n", hdmiPin, strerror(error), error == B_DEV_NOT_READY
					? " (no answer: no monitor, or it is off)" : "");
			result = 1;
		} else {
			printf("  GMBUS2 at the end 0x%08" B_PRIx32 "\n", edid.gmbus2);
			print_edid(edid.edid, edid.blocks);
			if (saveEdid != NULL) {
				FILE* file = fopen(saveEdid, "wb");
				if (file == NULL || fwrite(edid.edid, INTEL_XE_EDID_BLOCK_SIZE,
						edid.blocks, file) != edid.blocks) {
					fprintf(stderr, "cannot write %s\n", saveEdid);
					result = 1;
				}
				if (file != NULL)
					fclose(file);
			}
		}
	} else
		printf("(EDID not read; --read-edid reads it over GMBUS)\n");

	close(fd);
	return result;
}
