/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * The timings of an HDMI monitor's EDID the Raspberry Pi 4 can send, in the
 * form the Raspberry Pi firmware's SET_TIMING property tag takes.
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


/*!	The CTA-861 video formats (\a code, aspect ratio in the flags) and the
	VESA DMT modes (code 0) a monitor may list without a detailed timing.
*/
static const struct {
	uint8	code;
	uint8	flags;			// as firmware_timing's
	uint32	clock;
	uint16	h[4];
	uint16	v[4];
} kKnownTimings[] = {
	{ 1, 0x10, 25175, {640, 656, 752, 800}, {480, 490, 492, 525} },
	{ 2, 0x10, 27000, {720, 736, 798, 858}, {480, 489, 495, 525} },
	{ 3, 0x20, 27000, {720, 736, 798, 858}, {480, 489, 495, 525} },
	{ 4, 0x23, 74250, {1280, 1390, 1430, 1650}, {720, 725, 730, 750} },
	{ 16, 0x23, 148500, {1920, 2008, 2052, 2200}, {1080, 1084, 1089, 1125} },
	{ 17, 0x10, 27000, {720, 732, 796, 864}, {576, 581, 586, 625} },
	{ 18, 0x20, 27000, {720, 732, 796, 864}, {576, 581, 586, 625} },
	{ 19, 0x23, 74250, {1280, 1720, 1760, 1980}, {720, 725, 730, 750} },
	{ 31, 0x23, 148500, {1920, 2448, 2492, 2640}, {1080, 1084, 1089, 1125} },
	{ 32, 0x23, 74250, {1920, 2558, 2602, 2750}, {1080, 1084, 1089, 1125} },
	{ 33, 0x23, 74250, {1920, 2448, 2492, 2640}, {1080, 1084, 1089, 1125} },
	{ 34, 0x23, 74250, {1920, 2008, 2052, 2200}, {1080, 1084, 1089, 1125} },
	{ 93, 0x23, 297000, {3840, 5116, 5204, 5500}, {2160, 2168, 2178, 2250} },
	{ 94, 0x23, 297000, {3840, 4896, 4984, 5280}, {2160, 2168, 2178, 2250} },
	{ 95, 0x23, 297000, {3840, 4016, 4104, 4400}, {2160, 2168, 2178, 2250} },
	{ 96, 0x23, 594000, {3840, 4896, 4984, 5280}, {2160, 2168, 2178, 2250} },
	{ 97, 0x23, 594000, {3840, 4016, 4104, 4400}, {2160, 2168, 2178, 2250} },
	{ 0, 0x03, 40000, {800, 840, 968, 1056}, {600, 601, 605, 628} },
	{ 0, 0x00, 65000, {1024, 1048, 1184, 1344}, {768, 771, 777, 806} },
	{ 0, 0x02, 83500, {1280, 1352, 1480, 1680}, {800, 803, 809, 831} },
	{ 0, 0x03, 108000, {1280, 1328, 1440, 1688}, {1024, 1025, 1028, 1066} },
	{ 0, 0x03, 85500, {1360, 1424, 1536, 1792}, {768, 771, 777, 795} },
	{ 0, 0x02, 106500, {1440, 1520, 1672, 1904}, {900, 903, 909, 934} },
	{ 0, 0x03, 108000, {1600, 1624, 1704, 1800}, {900, 901, 904, 1000} },
	{ 0, 0x03, 162000, {1600, 1664, 1856, 2160}, {1200, 1201, 1204, 1250} },
	{ 0, 0x02, 146250, {1680, 1784, 1960, 2240}, {1050, 1053, 1059, 1089} },
	{ 0, 0x01, 154000, {1920, 1968, 2000, 2080}, {1200, 1203, 1209, 1235} },
};


/*!	Looks up the CTA-861 video format \a code or, with \a code 0, the first
	known timing of \a width x \a height at \a refresh Hz.
*/
static inline bool
known_timing(uint32 code, uint32 width, uint32 height, uint32 refresh,
	firmware_timing& timing)
{
	for (size_t i = 0; i < B_COUNT_OF(kKnownTimings); i++) {
		firmware_timing t = {};
		t.video_id_code = kKnownTimings[i].code;
		t.flags = kKnownTimings[i].flags;
		t.clock = kKnownTimings[i].clock;
		t.hdisplay = kKnownTimings[i].h[0];
		t.hsync_start = kKnownTimings[i].h[1];
		t.hsync_end = kKnownTimings[i].h[2];
		t.htotal = kKnownTimings[i].h[3];
		t.vdisplay = kKnownTimings[i].v[0];
		t.vsync_start = kKnownTimings[i].v[1];
		t.vsync_end = kKnownTimings[i].v[2];
		t.vtotal = kKnownTimings[i].v[3];
		t.vrefresh = refresh_rate(t);
		if (code != 0 ? t.video_id_code == code
				: t.hdisplay == width && t.vdisplay == height
					&& t.vrefresh == refresh) {
			timing = t;
			return true;
		}
	}
	return false;
}


/*!	Adds \a t to the list unless the output cannot send it or the list has
	a timing of its size and refresh rate already.
*/
static inline void
add_timing(firmware_timing* timings, uint32& count, uint32 maxCount,
	const firmware_timing& t, uint32 maxClock)
{
	if (count == maxCount || !usable_timing(t, maxClock))
		return;
	for (uint32 i = 0; i < count; i++) {
		if (timings[i].hdisplay == t.hdisplay
			&& timings[i].vdisplay == t.vdisplay
			&& timings[i].vrefresh == t.vrefresh) {
			return;
		}
	}
	timings[count++] = t;
}


/*!	Fills \a timings with up to \a maxCount timings of the monitor's EDID
	the HDMI output can send: the detailed timings (base block, then CTA
	extension), the CTA short video descriptors, then the established and
	standard timings that are known DMT or CTA timings, and 640x480 at
	60 Hz. One per size and refresh rate, the first found. The first is the
	one to drive the monitor with: its preferred timing (the first detailed
	timing) when the output can send it, otherwise the largest one, the
	faster one of two of the same size. Without an HDMI vendor block in the
	CTA extension the monitor is driven as DVI.
	\a edid holds \a length bytes: the base block and, if there is one, the
	CTA extension. Returns the number of timings, 0 for none.
*/
static inline uint32
edid_timings(const uint8* edid, size_t length, uint32 maxClock,
	firmware_timing* timings, uint32 maxCount)
{
	if (length < 128 || !valid_edid_block(edid, true))
		return 0;

	const uint8* cta = edid + 128;
	uint32 ctaEnd = 0;
	if (length >= 256 && edid[126] != 0 && valid_edid_block(cta, false)
		&& cta[0] == 2 && cta[2] >= 4 && cta[2] <= 127) {
		ctaEnd = cta[2];
	}

	// detailed timing descriptors: four in the base block, the rest of the
	// CTA extension after its data blocks
	uint32 count = 0;
	firmware_timing t;
	for (uint32 offset = 54; offset + 18 <= 126; offset += 18) {
		if (decode_detailed_timing(edid + offset, t))
			add_timing(timings, count, maxCount, t, maxClock);
	}
	for (uint32 offset = ctaEnd; ctaEnd != 0 && offset + 18 <= 127;
			offset += 18) {
		if (decode_detailed_timing(cta + offset, t))
			add_timing(timings, count, maxCount, t, maxClock);
	}

	// CTA data blocks: video (tag 2) and the HDMI vendor-specific block
	// (tag 3, IEEE OUI 00-0c-03)
	bool hdmi = false;
	for (uint32 i = 4; i < ctaEnd;) {
		uint32 tag = cta[i] >> 5;
		uint32 size = cta[i] & 0x1f;
		if (i + size >= ctaEnd)
			break;
		hdmi |= tag == 3 && size >= 3 && cta[i + 1] == 0x03
			&& cta[i + 2] == 0x0c && cta[i + 3] == 0;
		for (uint32 j = 1; tag == 2 && j <= size; j++) {
			// codes 1 - 64 may carry the "native" bit
			uint32 code = cta[i + j];
			if (code >= 129 && code <= 192)
				code &= 0x7f;
			if (known_timing(code, 0, 0, 0, t))
				add_timing(timings, count, maxCount, t, maxClock);
		}
		i += size + 1;
	}

	// established timings at 60 Hz, then the standard timings
	static const struct { uint8 byte, bit; uint16 width, height; }
		kEstablished[] = {
			{ 35, 5, 640, 480 }, { 35, 0, 800, 600 }, { 36, 3, 1024, 768 }
		};
	for (size_t i = 0; i < B_COUNT_OF(kEstablished); i++) {
		if ((edid[kEstablished[i].byte] & (1 << kEstablished[i].bit)) != 0
			&& known_timing(0, kEstablished[i].width, kEstablished[i].height,
				60, t)) {
			add_timing(timings, count, maxCount, t, maxClock);
		}
	}
	for (uint32 offset = 38; offset < 54; offset += 2) {
		if (edid[offset] <= 1)
			continue;
		uint32 width = (edid[offset] + 31) * 8;
		static const uint8 kAspect[4][2]
			= { {16, 10}, {4, 3}, {5, 4}, {16, 9} };
		const uint8* aspect = kAspect[edid[offset + 1] >> 6];
		uint32 height = width * aspect[1] / aspect[0];
		if (known_timing(0, width, height, (edid[offset + 1] & 0x3f) + 60, t))
			add_timing(timings, count, maxCount, t, maxClock);
	}
	if (count == 0)
		return 0;

	// Every sink has to take 640x480 at 60 Hz (CTA-861-H section 3.2), even
	// if its EDID does not list it.
	if (known_timing(1, 0, 0, 0, t))
		add_timing(timings, count, maxCount, t, maxClock);

	// The preferred timing was added first if it can be sent.
	firmware_timing first;
	if (!decode_detailed_timing(edid + 54, first)
		|| !usable_timing(first, maxClock)) {
		uint32 best = 0;
		for (uint32 i = 1; i < count; i++) {
			uint32 area = (uint32)timings[i].hdisplay * timings[i].vdisplay;
			uint32 bestArea = (uint32)timings[best].hdisplay
				* timings[best].vdisplay;
			if (area > bestArea || (area == bestArea
					&& timings[i].vrefresh > timings[best].vrefresh)) {
				best = i;
			}
		}
		t = timings[best];
		memmove(timings + 1, timings, best * sizeof(firmware_timing));
		timings[0] = t;
	}

	for (uint32 i = 0; !hdmi && i < count; i++) {
		// DVI has no info frames to carry a video code or an aspect ratio
		timings[i].flags = (timings[i].flags & 3) | TIMING_DVI;
		timings[i].video_id_code = 0;
	}
	return count;
}


#endif	// BCM2711_EDID_TIMING_H
