/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Picks the timing to drive an HDMI monitor with from its EDID, in the form
 * the Raspberry Pi firmware's SET_TIMING property tag takes.
 */
#ifndef BCM2711_EDID_TIMING_H
#define BCM2711_EDID_TIMING_H


#include <SupportDefs.h>

#include <string.h>


/*!	SET_TIMING's value (the firmware's display timing ABI). Flags: bit 0
	positive horizontal sync, bit 1 positive vertical sync, bits 7:4 the
	picture aspect ratio (0 here), bit 9 DVI (no HDMI info frames).
*/
struct firmware_timing {
	uint8	display;
	uint8	padding;
	uint16	video_id_code;
	uint32	clock;			// kHz
	uint16	hdisplay, hsync_start, hsync_end, htotal;
	uint16	hskew, vdisplay, vsync_start, vsync_end, vtotal, vscan;
	uint16	vrefresh;
	uint16	padding2;
	uint32	flags;
} _PACKED;
static_assert(sizeof(firmware_timing) == 36, "SET_TIMING ABI");

#define TIMING_DVI				(1u << 9)

// The pixel clock (kHz) both HDMI outputs reach when the firmware does not
// say: 4K at 30 Hz. 60 Hz needs hdmi_enable_4kp60 in config.txt.
#define DEFAULT_MAX_PIXEL_CLOCK	300000


static inline bool
valid_edid_block(const uint8* data, bool base)
{
	static const uint8 kHeader[] = { 0, 255, 255, 255, 255, 255, 255, 0 };
	if (base && memcmp(data, kHeader, sizeof(kHeader)) != 0)
		return false;
	uint8 sum = 0;
	for (int i = 0; i < 128; i++)
		sum += data[i];
	return sum == 0;
}


static inline uint16
refresh_rate(const firmware_timing& t)
{
	uint32 pixels = (uint32)t.htotal * t.vtotal;
	return (uint16)(((uint64)t.clock * 1000 + pixels / 2) / pixels);
}


/*!	Decodes an 18 byte detailed timing descriptor; only progressive timings
	with separate digital sync are taken.
*/
static inline bool
decode_detailed_timing(const uint8* d, firmware_timing& timing)
{
	firmware_timing t = {};
	t.clock = (d[0] | (d[1] << 8)) * 10;
	if (t.clock == 0 || (d[17] & 0x98) != 0x18)
		return false;
	t.hdisplay = d[2] | ((d[4] & 0xf0) << 4);
	t.htotal = t.hdisplay + (d[3] | ((d[4] & 0x0f) << 8));
	t.vdisplay = d[5] | ((d[7] & 0xf0) << 4);
	t.vtotal = t.vdisplay + (d[6] | ((d[7] & 0x0f) << 8));
	t.hsync_start = t.hdisplay + (d[8] | ((d[11] & 0xc0) << 2));
	t.hsync_end = t.hsync_start + (d[9] | ((d[11] & 0x30) << 4));
	t.vsync_start = t.vdisplay + ((d[10] >> 4) | ((d[11] & 0x0c) << 2));
	t.vsync_end = t.vsync_start + ((d[10] & 0x0f) | ((d[11] & 0x03) << 4));
	if (t.hdisplay == 0 || t.vdisplay == 0)
		return false;
	t.flags = ((d[17] & 2) != 0 ? 1 : 0) | ((d[17] & 4) != 0 ? 2 : 0);
	t.vrefresh = refresh_rate(t);
	timing = t;
	return true;
}


/*!	Whether the HDMI output can send \a t: within its pixel clock, even
	horizontal values (the BCM2711 sends two pixels a clock), a sane size
	and refresh rate.
*/
static inline bool
usable_timing(const firmware_timing& t, uint32 maxClock)
{
	return t.clock != 0 && t.clock <= maxClock
		&& t.hdisplay >= 320 && t.vdisplay >= 200 && t.hdisplay <= 4096
		&& t.vdisplay <= 2160 && t.hsync_start > t.hdisplay
		&& t.hsync_end > t.hsync_start && t.hsync_end <= t.htotal
		&& t.vsync_start > t.vdisplay && t.vsync_end > t.vsync_start
		&& t.vsync_end <= t.vtotal
		&& ((t.hdisplay | t.hsync_start | t.hsync_end | t.htotal) & 1) == 0
		&& t.vrefresh >= 23 && t.vrefresh <= 85;
}


/*!	Picks the timing to drive a monitor with: its preferred timing (the
	first detailed timing) when the output can send it, otherwise the largest
	of the other detailed timings it can send (base block and CTA extension),
	the faster one of two of the same size. Without an HDMI vendor block in
	the CTA extension the monitor is driven as DVI.
	\a edid holds \a length bytes: the base block and, if there is one, the
	CTA extension.
*/
static inline bool
preferred_edid_timing(const uint8* edid, size_t length, uint32 maxClock,
	firmware_timing& timing)
{
	if (length < 128 || !valid_edid_block(edid, true))
		return false;

	const uint8* cta = edid + 128;
	uint32 ctaEnd = 0;
	if (length >= 256 && edid[126] != 0 && valid_edid_block(cta, false)
		&& cta[0] == 2 && cta[2] >= 4 && cta[2] <= 127) {
		ctaEnd = cta[2];
	}

	// detailed timing descriptors: four in the base block, the rest of the
	// CTA extension after its data blocks
	const uint8* descriptors[4 + 6];
	uint32 count = 0;
	for (uint32 offset = 54; offset + 18 <= 126; offset += 18)
		descriptors[count++] = edid + offset;
	for (uint32 offset = ctaEnd; ctaEnd != 0 && offset + 18 <= 127;
			offset += 18) {
		descriptors[count++] = cta + offset;
	}

	bool found = false;
	for (uint32 i = 0; i < count; i++) {
		firmware_timing t;
		if (!decode_detailed_timing(descriptors[i], t)
			|| !usable_timing(t, maxClock)) {
			continue;
		}
		if (found) {
			uint32 area = (uint32)t.hdisplay * t.vdisplay;
			uint32 bestArea = (uint32)timing.hdisplay * timing.vdisplay;
			if (area < bestArea
				|| (area == bestArea && t.vrefresh <= timing.vrefresh)) {
				continue;
			}
		}
		timing = t;
		found = true;
		if (i == 0)
			break;
	}
	if (!found)
		return false;

	// HDMI vendor-specific data block (IEEE OUI 00-0c-03)
	bool hdmi = false;
	for (uint32 i = 4; i < ctaEnd && !hdmi;) {
		uint32 size = cta[i] & 0x1f;
		hdmi = (cta[i] >> 5) == 3 && size >= 3 && i + 3 < ctaEnd
			&& cta[i + 1] == 0x03 && cta[i + 2] == 0x0c && cta[i + 3] == 0;
		i += size + 1;
	}
	if (!hdmi) {
		// DVI has no info frames to carry a video code or an aspect ratio
		timing.flags = (timing.flags & 3) | TIMING_DVI;
		timing.video_id_code = 0;
	}
	return true;
}


#endif	// BCM2711_EDID_TIMING_H
