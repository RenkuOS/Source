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


/*!	Scanout takeover/adoption for the Intel Wildcat Lake display engine.

	The driver keeps everything the firmware set up (power wells, CDCLK,
	PHY, PLL, link, transcoder, pipe, plane format). In takeover mode it only
	moves plane 1 of pipe A to a buffer it owns in stolen memory; in adopt
	mode it uses the firmware's buffer as is. The only register writes are
	PLANE_SURF and PLANE_CTL of that plane (in our own scanout only; the
	latter to blank), in own mode also the pipe source size, plane size and
	stride and pipe scaler 1 for scaled modes (scaler.cpp), port B's PHY
	registers and pipe B / transcoder B / DDI B registers while a clone
	operation runs (cx0.cpp, clone.cpp), the
	backlight PWM duty, and GMBUS0/GMBUS1 to read an external monitor's
	EDID (hotplug.cpp); see write_register(). GGTT entries are written only in takeover
	mode and only inside the range we allocated; see write_pte(). Unused
	GGTT entries hold whatever value the firmware uses for them (0 or a
	scratch page entry, as xe_ggtt_clear() does); we learn it by sampling
	(find_free_pte()) and write it back when we release our range.

	Own mode claims its GGTT range by policy instead (prepare_own()): the
	lowest suitably aligned range of the part Linux xe manages as the
	driver's own (XE_GGTT_DRIVER_START..XE_GGTT_DRIVER_END) that does not
	overlap the firmware's surface. The entries found there are saved, never
	interpreted, and written back on release. The firmware's own range is
	never written or freed.

	Derived from Linux v7.4 (MIT): the initial plane readout and takeover of
	drivers/gpu/drm/i915/display/skl_universal_plane.c
	(skl_get_initial_plane_config()) and drivers/gpu/drm/xe/display/
	xe_initial_plane.c, the GGTT entry format and scratch entries of
	drivers/gpu/drm/xe/xe_ggtt.c and xe_ttm_stolen_mgr.c, the dot clock of intel_display.c
	(intel_dotclock_calculate()) and the PWM backlight of intel_backlight.c.
*/


#include "driver.h"

#include <stdlib.h>
#include <string.h>

#include <boot_item.h>
#include <frame_buffer_console.h>
#include <vm/vm.h>

#include "intel_xe_regs.h"


#define MMIO_SIZE			(16 * 1024 * 1024)
#define STOLEN_DSM_OFFSET	(8 * 1024 * 1024)
	// DSM starts 8 MiB above GSM; DM entries are GSM-relative
#define GGTT_ADDRESS_SPACE	((uint64)XE_GGTT_SIZE / 8 * B_PAGE_SIZE)
	// 8 MiB of 8 byte entries map 4 GiB
#define LATCH_TIMEOUT		100000
	// PLANE_SURF latches at the next vblank; 100 ms are six frames at 60 Hz

#define REQUIRE(condition, message...) \
	do { \
		if (!(condition)) { \
			TRACE("refusing: " message); \
			return B_DEV_NOT_READY; \
		} \
	} while (false)


//	#pragma mark - StolenAllocator


void
StolenAllocator::Init(uint64 start, uint64 end)
{
	fStart = start;
	fEnd = end;
	fNext = start;
}


status_t
StolenAllocator::Allocate(uint64 size, uint64 alignment, uint64* _offset)
{
	uint64 offset = (fNext + alignment - 1) & ~(alignment - 1);
	if (offset < fNext || offset + size > fEnd || offset + size < offset)
		return B_NO_MEMORY;

	fNext = offset + size;
	*_offset = offset;
	return B_OK;
}


void
StolenAllocator::Reset()
{
	fNext = fStart;
}


//	#pragma mark - hardware access


//!	Registers only our own scanout may write: re-pointing and blanking the
//!	plane, and (own mode only) the scaled modes of scaler.cpp.
static bool
own_scanout_register(const intel_xe_info& info, uint32 offset)
{
	if (info.scanout_mode != INTEL_XE_SCANOUT_TAKEOVER)
		return false;
	if (offset == XE_PLANE_SURF_1 || offset == XE_PLANE_CTL_1)
		return true;
	if (!info.policy_range)
		return false;
	switch (offset) {
		case XE_PIPE_SRC:
		case XE_PLANE_SIZE_1:
		case XE_PLANE_STRIDE_1:
		case XE_PS_1A_CTRL:
		case XE_PS_1A_VPHASE:
		case XE_PS_1A_HPHASE:
		case XE_PS_WIN_POS(XE_PS_1A_CTRL):
		case XE_PS_WIN_SZ(XE_PS_1A_CTRL):
			return true;
	}
	return false;
}


//!	The only register writes of the driver go through here.
status_t
write_register(intel_xe_info& info, uint32 offset, uint32 value)
{
	bool portB = info.port_b_writes
		&& (xe_phy_b_register(offset) || xe_clone_register(offset));
	bool allowed = offset == XE_BLC_PWM_DUTY1
		|| offset == XE_GMBUS0 || offset == XE_GMBUS1
		|| own_scanout_register(info, offset) || portB;
	if (!allowed) {
		TRACE("BUG: write to register 0x%" B_PRIx32 " is not allowed\n",
			offset);
		return B_NOT_ALLOWED;
	}
	if (portB && info.clone_debug) {
		TRACE("write 0x%06" B_PRIx32 " = 0x%08" B_PRIx32 "\n", offset,
			value);
	}

	*(volatile uint32*)(info.mmio + offset) = value;
	read32(info, offset);
		// posting read
	return B_OK;
}


static inline uint64
read_pte(const intel_xe_info& info, uint32 ggttOffset)
{
	volatile uint64* entries
		= (volatile uint64*)(info.mmio + XE_GGTT_OFFSET_IN_BAR0);
	return entries[ggttOffset / B_PAGE_SIZE];
}


//!	GGTT entries are only ever written inside our own range.
static status_t
write_pte(intel_xe_info& info, uint32 ggttOffset, uint64 value)
{
	if (info.scanout_mode != INTEL_XE_SCANOUT_TAKEOVER
		|| ggttOffset < info.fb_ggtt
		|| (uint64)ggttOffset >= (uint64)info.fb_ggtt
			+ (uint64)info.fb_pages * B_PAGE_SIZE) {
		TRACE("BUG: GGTT write at 0x%" B_PRIx32 " outside our range\n",
			ggttOffset);
		return B_NOT_ALLOWED;
	}

	// xe_ggtt_set_pte(): one 64 bit store per entry
	volatile uint64* entries
		= (volatile uint64*)(info.mmio + XE_GGTT_OFFSET_IN_BAR0);
	entries[ggttOffset / B_PAGE_SIZE] = value;
	return B_OK;
}


//!	Gives our range back: the entries as found (own mode), or the unused
//!	value (takeover mode, as xe_ggtt_clear() does).
static void
release_ptes(intel_xe_info& info)
{
	for (uint32 i = 0; i < info.fb_pages; i++) {
		write_pte(info, info.fb_ggtt + i * B_PAGE_SIZE,
			info.saved_ptes != NULL ? info.saved_ptes[i] : info.free_pte);
	}
	read_pte(info, info.fb_ggtt);
}


static bool
wait_for_live_surface(const intel_xe_info& info, uint32 ggttOffset)
{
	bigtime_t timeout = system_time() + LATCH_TIMEOUT;
	do {
		if ((read32(info, XE_PLANE_SURFLIVE_1) & XE_PLANE_SURF_ADDR_MASK)
				== ggttOffset)
			return true;
		snooze(1000);
	} while (system_time() < timeout);
	return false;
}


static uint64
bar_base(const pci_info& pci, int index, uint64* _size)
{
	uint64 base = pci.u.h0.base_registers[index];
	uint64 size = pci.u.h0.base_register_sizes[index];
	if ((pci.u.h0.base_register_flags[index] & PCI_address_type)
			== PCI_address_type_64) {
		base |= (uint64)pci.u.h0.base_registers[index + 1] << 32;
		size |= (uint64)pci.u.h0.base_register_sizes[index + 1] << 32;
	}
	*_size = size;
	return base;
}


//! Configuration space reads only: the device must answer in D0, decoding.
static status_t
check_device(pci_module_info* pci, const intel_xe_info& info)
{
	const pci_info& dev = info.pci;
	REQUIRE(pci->read_pci_config(dev.bus, dev.device, dev.function,
			PCI_vendor_id, 2) == dev.vendor_id
		&& pci->read_pci_config(dev.bus, dev.device, dev.function,
			PCI_device_id, 2) == dev.device_id, "device id changed\n");
	REQUIRE((pci->read_pci_config(dev.bus, dev.device, dev.function,
			PCI_command, 2) & PCI_command_memory) != 0,
		"memory decoding is off\n");
	uint8 state = PCI_pm_state_d0;
	REQUIRE(pci->get_powerstate(dev.bus, dev.device, dev.function, &state)
			!= B_OK || state == PCI_pm_state_d0, "device is in D%u\n", state);
	return B_OK;
}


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
		field--;
	if (field <= 3)
		return (uint64)(1u << field) * 1024 * 1024;
	return 0;
}


//	#pragma mark - state capture (reads only)


/*!	Reads what the firmware left on pipe A and refuses anything this driver
	does not handle: other display IPs, DC states, disabled wells or pipe,
	another port or mode, tiled/compressed/rotated/offset planes, FBC, PSR,
	a pending flip, non-stolen or non-contiguous GGTT entries, or a frame
	buffer that does not match the one the EFI loader reported.
*/
static status_t
capture_state(intel_xe_info& info, display_mode& mode, uint32& bytesPerRow)
{
	uint32 gmd = read32(info, XE_GMD_ID_DISPLAY);
	REQUIRE(XE_GMD_ID_ARCH(gmd) == 30 && XE_GMD_ID_RELEASE(gmd) == 2,
		"display IP 0x%08" B_PRIx32 " is not 30.02\n", gmd);
	REQUIRE((read32(info, XE_DC_STATE_EN) & XE_DC_STATE_EN_UPTO_MASK) == 0,
		"DC states are enabled\n");
	uint32 wells = read32(info, XE_PWR_WELL_CTL1)
		| read32(info, XE_PWR_WELL_CTL2);
	REQUIRE((wells & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_1)) != 0
		&& (wells & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_A)) != 0,
		"PW_1/PW_A are off\n");

	uint32 transConf = read32(info, XE_TRANSCONF);
	REQUIRE((transConf & XE_TRANSCONF_ENABLE) != 0
		&& (transConf & XE_TRANSCONF_STATE_ENABLE) != 0,
		"transcoder A is not running\n");
	uint32 ddi = read32(info, XE_TRANS_DDI_FUNC_CTL);
	REQUIRE((ddi & XE_TRANS_DDI_FUNC_ENABLE) != 0
		&& XE_TRANS_DDI_PORT(ddi) == 1 && XE_TRANS_DDI_MODE(ddi) == 2,
		"transcoder A is not DP SST on DDI A (0x%08" B_PRIx32 ")\n", ddi);
	REQUIRE((read32(info, XE_FBC_A_CONTROL) & XE_FBC_CTL_EN) == 0,
		"FBC is enabled\n");
	REQUIRE((read32(info, XE_PSR_CTL_A) & XE_PSR_ENABLE) == 0
		&& (read32(info, XE_PSR2_CTL_A) & XE_PSR2_ENABLE) == 0,
		"PSR is enabled\n");

	// skl_get_initial_plane_config()
	uint32 control = read32(info, XE_PLANE_CTL_1);
	REQUIRE((control & XE_PLANE_CTL_ENABLE) != 0
		&& XE_PLANE_CTL_FORMAT(control) == 0x08
		&& XE_PLANE_CTL_TILED(control) == 0
		&& XE_PLANE_CTL_ROTATE(control) == 0
		&& (control & XE_PLANE_CTL_DECOMPRESSION) == 0,
		"plane 1 is not a linear, unrotated XRGB8888 plane (0x%08" B_PRIx32
		")\n", control);
	uint32 size = read32(info, XE_PLANE_SIZE_1);
	uint32 width = (size & 0xffff) + 1;
	uint32 height = (size >> 16) + 1;
	uint32 stride = (read32(info, XE_PLANE_STRIDE_1) & 0xfff) * 64;
	uint32 source = read32(info, XE_PIPE_SRC);
	uint32 hTotal = read32(info, XE_TRANS_HTOTAL);
	uint32 vTotal = read32(info, XE_TRANS_VTOTAL);
	REQUIRE(read32(info, XE_PLANE_POS_1) == 0
		&& read32(info, XE_PLANE_OFFSET_1) == 0, "plane is offset\n");
	REQUIRE((source >> 16) + 1 == width && (source & 0xffff) + 1 == height
		&& (hTotal & 0xffff) + 1 == width && (vTotal & 0xffff) + 1 == height,
		"plane %" B_PRIu32 "x%" B_PRIu32 " does not fill the pipe\n", width,
		height);
	REQUIRE(stride == width * 4, "stride %" B_PRIu32 " is padded\n", stride);

	uint32 surface = read32(info, XE_PLANE_SURF_1);
	uint32 ggtt = surface & XE_PLANE_SURF_ADDR_MASK;
	REQUIRE((read32(info, XE_PLANE_SURFLIVE_1) & XE_PLANE_SURF_ADDR_MASK)
		== ggtt, "a flip is pending\n");
	uint64 surfaceBytes = (uint64)stride * height;
	REQUIRE(surfaceBytes <= GGTT_ADDRESS_SPACE, "surface is too large\n");
	uint32 pages = (uint32)((surfaceBytes + B_PAGE_SIZE - 1) / B_PAGE_SIZE);
	REQUIRE(ggtt % XE_PLANE_LINEAR_ALIGNMENT == 0
		&& (uint64)ggtt + (uint64)pages * B_PAGE_SIZE <= GGTT_ADDRESS_SPACE,
		"surface 0x%08" B_PRIx32 " is misplaced\n", ggtt);

	// Stolen memory (xe_ttm_stolen_mgr.c, detect_lmembar_integrated())
	uint32 ggc = read32(info, XE_GGC);
	uint64 reserved = read32(info, XE_STOLEN_RESERVED_LO)
		| ((uint64)read32(info, XE_STOLEN_RESERVED_HI) << 32);
	uint64 dsmSize = stolen_size_from_gms(XE_GGC_GMS(ggc));
	uint64 wopcm = wopcm_size(XE_WOPCM_SIZE_FIELD(reserved));
	REQUIRE(XE_GGC_GGMS(ggc) == 3 && dsmSize > wopcm && wopcm != 0
		&& STOLEN_DSM_OFFSET + dsmSize <= info.bar2_size,
		"unexpected stolen memory (GGC 0x%08" B_PRIx32 ")\n", ggc);
	uint64 stolenEnd = STOLEN_DSM_OFFSET + dsmSize - wopcm;

	// The firmware's GGTT entries: present, stolen (DM), one contiguous run.
	uint64 first = read_pte(info, ggtt);
	uint64 flags = first & ~XE_GGTT_PTE_ADDR_MASK;
	uint64 address = first & XE_GGTT_PTE_ADDR_MASK;
	REQUIRE((first & XE_GGTT_PTE_PRESENT) != 0 && (first & XE_GGTT_PTE_DM) != 0,
		"surface PTE 0x%016" B_PRIx64 " is not in stolen memory\n", first);
	REQUIRE(address >= STOLEN_DSM_OFFSET
		&& address + (uint64)pages * B_PAGE_SIZE <= stolenEnd,
		"surface outside of usable stolen memory\n");
	for (uint32 i = 1; i < pages; i++) {
		REQUIRE(read_pte(info, ggtt + i * B_PAGE_SIZE)
				== ((address + (uint64)i * B_PAGE_SIZE) | flags),
			"surface PTEs are not contiguous at page %" B_PRIu32 "\n", i);
	}

	// The kernel console must be looking at the same memory.
	frame_buffer_boot_info* boot = (frame_buffer_boot_info*)get_boot_item(
		FRAME_BUFFER_BOOT_INFO, NULL);
	REQUIRE(boot != NULL && (uint32)boot->width == width
		&& (uint32)boot->height == height && boot->depth == 32
		&& (uint32)boot->bytes_per_row == stride
		&& boot->physical_frame_buffer == info.bar2_base + address,
		"EFI frame buffer does not match the plane\n");

	info.gop_plane_ctl = control;
	info.gop_plane_surf = surface;
	info.gop_ggtt = ggtt;
	info.gop_pages = pages;
	info.gop_stolen = address;
	info.gop_pte_flags = flags;
	info.stolen.Init(address + (uint64)pages * B_PAGE_SIZE, stolenEnd);

	uint32 pwmControl = read32(info, XE_BLC_PWM_CTL1);
	info.pwm_frequency = read32(info, XE_BLC_PWM_FREQ1);
	info.has_backlight = (pwmControl & XE_BLC_PWM_ENABLE) != 0
		&& info.pwm_frequency != 0;

	// Mode from the running timings. Dot clock per intel_dotclock_calculate()
	// with an 8b/10b link: link symbol clock (DDI_CLK_VALFREQ) * M / N.
	uint32 hSync = read32(info, XE_TRANS_HSYNC);
	uint32 vSync = read32(info, XE_TRANS_VSYNC);
	uint32 symbolClock = read32(info, XE_DDI_CLK_VALFREQ_A);
	uint64 linkM = read32(info, XE_TRANS_LINK_M1) & XE_DATA_LINK_M_N_MASK;
	uint64 linkN = read32(info, XE_TRANS_LINK_N1) & XE_DATA_LINK_M_N_MASK;
	REQUIRE(symbolClock != 0 && linkN != 0 && linkM != 0,
		"link clock unknown\n");

	memset(&mode, 0, sizeof(mode));
	mode.timing.pixel_clock = (linkM * symbolClock + linkN - 1) / linkN;
	mode.timing.h_display = width;
	mode.timing.h_sync_start = (hSync & 0xffff) + 1;
	mode.timing.h_sync_end = (hSync >> 16) + 1;
	mode.timing.h_total = (hTotal >> 16) + 1;
	mode.timing.v_display = height;
	mode.timing.v_sync_start = (vSync & 0xffff) + 1;
	mode.timing.v_sync_end = (vSync >> 16) + 1;
	mode.timing.v_total = (vTotal >> 16) + 1;
	if ((ddi & XE_TRANS_DDI_PHSYNC) != 0)
		mode.timing.flags |= B_POSITIVE_HSYNC;
	if ((ddi & XE_TRANS_DDI_PVSYNC) != 0)
		mode.timing.flags |= B_POSITIVE_VSYNC;
	mode.space = B_RGB32;
	mode.virtual_width = width;
	mode.virtual_height = height;
	bytesPerRow = stride;

	TRACE("pipe A: %" B_PRIu32 "x%" B_PRIu32 " %" B_PRIu32 " kHz, surface "
		"GGTT 0x%08" B_PRIx32 " -> stolen 0x%" B_PRIx64 " (PTE flags 0x%"
		B_PRIx64 "), backlight %s freq %" B_PRIu32 "\n", width, height,
		mode.timing.pixel_clock, ggtt, address, flags,
		info.has_backlight ? "PWM" : "none", info.pwm_frequency);
	return B_OK;
}


static bool
in_range(uint64 value, uint64 start, uint64 bytes)
{
	return value >= start && value < start + bytes;
}


/*!	Learns the value of unused GGTT entries from kXeGgttSampleWindows,
	ignoring the firmware's surface: one value must make up at least 95 %
	of the samples and fill at least one whole window. A non-zero value must
	be a present entry whose page is neither the firmware's frame buffer nor
	our buffer. Reads only.
*/
static status_t
find_free_pte(intel_xe_info& info, uint64* _value)
{
	uint64 gopBytes = (uint64)info.gop_pages * B_PAGE_SIZE;

	// majority vote (Boyer-Moore), then count
	uint64 candidate = 0;
	uint32 votes = 0;
	for (size_t w = 0; w < B_COUNT_OF(kXeGgttSampleWindows); w++) {
		for (uint32 i = 0; i < XE_GGTT_SAMPLE_ENTRIES; i++) {
			uint64 address = kXeGgttSampleWindows[w] + (uint64)i * B_PAGE_SIZE;
			if (in_range(address, info.gop_ggtt, gopBytes))
				continue;
			uint64 pte = read_pte(info, address);
			if (votes == 0) {
				candidate = pte;
				votes = 1;
			} else if (pte == candidate)
				votes++;
			else
				votes--;
		}
	}

	uint32 samples = 0;
	uint32 matches = 0;
	bool fullWindow = false;
	for (size_t w = 0; w < B_COUNT_OF(kXeGgttSampleWindows); w++) {
		uint32 windowSamples = 0;
		uint32 windowMatches = 0;
		for (uint32 i = 0; i < XE_GGTT_SAMPLE_ENTRIES; i++) {
			uint64 address = kXeGgttSampleWindows[w] + (uint64)i * B_PAGE_SIZE;
			if (in_range(address, info.gop_ggtt, gopBytes))
				continue;
			windowSamples++;
			if (read_pte(info, address) == candidate)
				windowMatches++;
		}
		samples += windowSamples;
		matches += windowMatches;
		if (windowSamples == XE_GGTT_SAMPLE_ENTRIES
			&& windowMatches == windowSamples)
			fullWindow = true;
	}

	TRACE("GGTT: unused-entry candidate 0x%016" B_PRIx64 " in %" B_PRIu32
		" of %" B_PRIu32 " samples, full window %s\n", candidate, matches,
		samples, fullWindow ? "yes" : "no");
	if (samples == 0 || (uint64)matches * 100 < (uint64)samples * 95
		|| !fullWindow) {
		TRACE("GGTT: no dominant unused-entry value\n");
		return B_ENTRY_NOT_FOUND;
	}

	if (candidate != 0) {
		uint64 page = candidate & XE_GGTT_PTE_ADDR_MASK;
		if ((candidate & XE_GGTT_PTE_PRESENT) == 0) {
			TRACE("GGTT: candidate is neither 0 nor a present entry\n");
			return B_ENTRY_NOT_FOUND;
		}
		if ((candidate & XE_GGTT_PTE_DM) != 0
			&& (in_range(page, info.gop_stolen, gopBytes)
				|| in_range(page, info.fb_stolen,
					(uint64)info.fb_pages * B_PAGE_SIZE))) {
			TRACE("GGTT: scratch page 0x%" B_PRIx64 " overlaps a frame "
				"buffer\n", page);
			return B_ENTRY_NOT_FOUND;
		}
		TRACE("GGTT: scratch entry 0x%016" B_PRIx64 " (%s page 0x%" B_PRIx64
			")\n", candidate, (candidate & XE_GGTT_PTE_DM) != 0
				? "stolen" : "system", page);
	}

	*_value = candidate;
	return B_OK;
}


/*!	Finds a GGTT range for our surface whose entries are all unused. Tries
	just below the firmware's surface first (if there is room below it),
	then 16 MiB. All range arithmetic is in uint64 and every candidate lies
	completely inside the 4 GiB GGTT and outside the firmware's surface, so
	the uint32 offsets used below cannot wrap.
*/
static status_t
find_free_ggtt(intel_xe_info& info, uint32 pages, uint32* _offset)
{
	uint64 bytes = (uint64)pages * B_PAGE_SIZE;
	uint64 aligned = (bytes + XE_PLANE_LINEAR_ALIGNMENT - 1)
		& ~(uint64)(XE_PLANE_LINEAR_ALIGNMENT - 1);
	uint64 gopStart = info.gop_ggtt;
	uint64 gopEnd = gopStart + (uint64)info.gop_pages * B_PAGE_SIZE;

	uint64 candidates[2];
	size_t count = 0;
	if (gopStart >= aligned)
		candidates[count++] = gopStart - aligned;
	candidates[count++] = 16 * 1024 * 1024;

	for (size_t c = 0; c < count; c++) {
		uint64 start = candidates[c];
		if (bytes == 0 || start + bytes > GGTT_ADDRESS_SPACE)
			continue;
		if (start < gopEnd && start + bytes > gopStart)
			continue;
			// overlaps the firmware's surface

		bool free = true;
		for (uint32 i = 0; i < pages && free; i++) {
			if (read_pte(info, start + i * B_PAGE_SIZE) != info.free_pte)
				free = false;
		}
		if (free) {
			*_offset = start;
			return B_OK;
		}
		TRACE("GGTT 0x%08" B_PRIx64 " is in use\n", start);
	}
	return B_BUSY;
}


//	#pragma mark - public


/*!	Prepares takeover mode: our buffer in stolen memory and a GGTT range
	whose entries all hold the unused value. Reads only.
*/
static status_t
prepare_takeover(intel_xe_info& info)
{
	info.fb_pages = info.gop_pages;
	status_t status = info.stolen.Allocate(
		(uint64)info.fb_pages * B_PAGE_SIZE, XE_PLANE_LINEAR_ALIGNMENT,
		&info.fb_stolen);
	if (status != B_OK) {
		TRACE("not enough stolen memory\n");
		return status;
	}
	status = find_free_pte(info, &info.free_pte);
	if (status == B_OK) {
		status = find_free_ggtt(info, info.fb_pages, &info.fb_ggtt);
		if (status != B_OK)
			TRACE("no free GGTT range\n");
	}
	return status;
}


/*!	Prepares own mode (reads only): our buffer in stolen memory and a GGTT
	range chosen by policy, not by its contents. Refuses unless plane 1 of
	pipe A is the only thing the display engine scans out, so that nothing
	else can be using a GGTT range we claim.
*/
static status_t
prepare_own(intel_xe_info& info)
{
	// Planes 2-5 and the cursor of pipe A must be off ...
	for (uint32 plane = 1; plane < XE_PIPE_PLANES; plane++) {
		uint32 control = read32(info,
			XE_PLANE_CTL_1 + plane * XE_PLANE_STRIDE_N);
		if ((control & XE_PLANE_CTL_ENABLE) != 0) {
			TRACE("own: plane %" B_PRIu32 " of pipe A is enabled\n",
				plane + 1);
			return B_BUSY;
		}
	}
	if ((read32(info, XE_CUR_CTL_A) & XE_CUR_MODE_MASK) != 0) {
		TRACE("own: the cursor of pipe A is enabled\n");
		return B_BUSY;
	}
	// ... and pipes B and C must not run (checked only if their wells are
	// on; with the well off the pipe cannot run).
	uint32 wells = read32(info, XE_PWR_WELL_CTL1)
		| read32(info, XE_PWR_WELL_CTL2);
	static const uint32 kPipeWells[] = { XE_PW_IDX_PW_B, XE_PW_IDX_PW_C };
	for (uint32 pipe = 1; pipe < 3; pipe++) {
		if ((wells & XE_PWR_WELL_CTL_STATE(kPipeWells[pipe - 1])) == 0
			|| (pipe == 2
				&& (wells & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_2)) == 0))
			continue;
		if ((read32(info, XE_TRANSCONF + pipe * XE_PIPE_STRIDE)
				& XE_TRANSCONF_ENABLE) != 0) {
			TRACE("own: pipe %c is running\n", 'A' + (char)pipe);
			return B_BUSY;
		}
	}

	// Twice the panel's width if stolen memory allows, for the combined
	// desktop with an HDMI monitor (scaler.cpp); otherwise the panel's size.
	uint32 stride = (read32(info, XE_PLANE_STRIDE_1) & 0xfff) * 64;
	uint32 height = (read32(info, XE_PLANE_SIZE_1) >> 16) + 1;
	uint32 widePages = (uint32)(((uint64)2 * stride * height + B_PAGE_SIZE - 1)
		/ B_PAGE_SIZE);
	info.fb_wide = gHdmiPolicy != HDMI_OFF && widePages > info.gop_pages
		&& info.stolen.Allocate((uint64)widePages * B_PAGE_SIZE,
			XE_PLANE_LINEAR_ALIGNMENT, &info.fb_stolen) == B_OK;
	if (gHdmiPolicy != HDMI_OFF && !info.fb_wide)
		TRACE("own: no room for a buffer twice as wide, no combined mode\n");
	info.fb_pages = info.fb_wide ? widePages : info.gop_pages;
	uint64 bytes = (uint64)info.fb_pages * B_PAGE_SIZE;
	if (!info.fb_wide) {
		status_t status = info.stolen.Allocate(bytes,
			XE_PLANE_LINEAR_ALIGNMENT, &info.fb_stolen);
		if (status != B_OK) {
			TRACE("own: not enough stolen memory\n");
			return status;
		}
	}

	// The lowest aligned range of the driver's part of the GGTT that does
	// not overlap the firmware's surface.
	uint64 aligned = (bytes + XE_PLANE_LINEAR_ALIGNMENT - 1)
		& ~(uint64)(XE_PLANE_LINEAR_ALIGNMENT - 1);
	uint64 gopStart = info.gop_ggtt;
	uint64 gopEnd = gopStart + (uint64)info.gop_pages * B_PAGE_SIZE;
	uint64 start = XE_GGTT_DRIVER_START;
	if (start < gopEnd && start + aligned > gopStart) {
		start = (gopEnd + XE_PLANE_LINEAR_ALIGNMENT - 1)
			& ~(uint64)(XE_PLANE_LINEAR_ALIGNMENT - 1);
	}
	if (start + aligned > XE_GGTT_DRIVER_END) {
		TRACE("own: no room for %" B_PRIu64 " bytes in the driver's GGTT\n",
			bytes);
		return B_NO_MEMORY;
	}

	info.saved_ptes = (uint64*)malloc(sizeof(uint64) * info.fb_pages);
	if (info.saved_ptes == NULL)
		return B_NO_MEMORY;
	for (uint32 i = 0; i < info.fb_pages; i++)
		info.saved_ptes[i] = read_pte(info, start + (uint64)i * B_PAGE_SIZE);

	info.fb_ggtt = (uint32)start;
	info.policy_range = true;
	return B_OK;
}


//!	Undoes a prepared takeover/own setup that was never scanned out.
static void
forget_own_buffer(intel_xe_info& info)
{
	free(info.saved_ptes);
	info.saved_ptes = NULL;
	info.policy_range = false;
	info.fb_wide = false;
	info.fb_ggtt = 0;
	info.fb_pages = 0;
	info.fb_stolen = 0;
	info.stolen.Reset();
}


//!	Maps the buffer the current scanout mode uses and describes it in the
//!	shared info.
static status_t
map_scanout_buffer(intel_xe_info& info)
{
	// Takeover/own: our buffer. Adopt: the firmware's own buffer, the same
	// memory the kernel console already draws into.
	bool ours = info.scanout_mode == INTEL_XE_SCANOUT_TAKEOVER;
	uint64 stolen = ours ? info.fb_stolen : info.gop_stolen;
	uint32 pages = ours ? info.fb_pages : info.gop_pages;
	info.fb_area = map_physical_memory("intel_xe frame buffer",
		info.bar2_base + stolen, (size_t)pages * B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&info.fb);
	if (info.fb_area < 0)
		return info.fb_area;

	if (info.shared != NULL) {
		intel_xe_shared_info& shared = *info.shared;
		shared.scanout_mode = info.scanout_mode;
		shared.ggtt_offset = ours ? info.fb_ggtt : info.gop_ggtt;
		shared.stolen_offset = (uint32)stolen;
		shared.frame_buffer_size = pages * B_PAGE_SIZE;
		shared.frame_buffer_physical = info.bar2_base + stolen;
		shared.dpms_capabilities = intel_xe_dpms_capabilities(info);
	}
	return B_OK;
}


/*!	First open: map, capture, choose the scanout mode, allocate. Reads
	registers but writes none.
*/
status_t
intel_xe_init(intel_xe_info& info, arm_request request)
{
	pci_module_info* pci;
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&pci) != B_OK)
		return B_ERROR;
	status_t status = check_device(pci, info);
	put_module(B_PCI_MODULE_NAME);
	if (status != B_OK)
		return status;

	uint64 bar0Size;
	phys_addr_t bar0 = bar_base(info.pci, 0, &bar0Size);
	info.bar2_base = bar_base(info.pci, 2, &info.bar2_size);
	if (bar0 == 0 || bar0Size < MMIO_SIZE || info.bar2_base == 0)
		return B_DEV_NOT_READY;

	info.fb_area = -1;
	info.shared_area = -1;
	info.external_thread = -1;
	info.external_quit = -1;
	info.port_b_writes = false;
	info.clone_debug = false;
	info.clone_stage = 0;
	info.clone_surface = 0;
	info.clone_blocked = false;
	info.clone_extend = false;
	info.combined_index = 0;
	info.clone_trial = false;
	info.clone_trial_end = 0;
	info.clone_trial_dialog = false;
	info.clone_debug = gHdmiDebug;
	info.shared = NULL;
	info.taken_over = false;
	info.blanked = false;
	info.plane_blanked = false;
	info.unblank_duty = 0;
	info.mode_index = 0;
	info.mode_count = 0;
	info.scanout_mode = INTEL_XE_SCANOUT_ADOPT;
	info.free_pte = 0;
	info.saved_ptes = NULL;
	info.policy_range = false;
	info.fb_wide = false;
	info.fb_ggtt = 0;
	info.fb_pages = 0;
	info.fb_stolen = 0;
	info.mmio_area = map_physical_memory("intel_xe mmio", bar0, MMIO_SIZE,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&info.mmio);
	if (info.mmio_area < 0)
		return info.mmio_area;

	display_mode mode;
	uint32 bytesPerRow;
	status = capture_state(info, mode, bytesPerRow);

	// Policy: adopt unless our own scanout was asked for. "own" claims a
	// GGTT range by policy and adopts if that is not possible; "takeover"
	// takes over or refuses; "auto" takes over if a free GGTT range can be
	// identified by its contents and adopts otherwise.
	if (status == B_OK && request == ARM_OWN) {
		if (prepare_own(info) == B_OK)
			info.scanout_mode = INTEL_XE_SCANOUT_TAKEOVER;
		else {
			TRACE("own: not possible, adopting\n");
			forget_own_buffer(info);
		}
	} else if (status == B_OK && request != ARM_ADOPT) {
		if (prepare_takeover(info) == B_OK)
			info.scanout_mode = INTEL_XE_SCANOUT_TAKEOVER;
		else if (request == ARM_TAKEOVER)
			status = B_BUSY;
		else
			forget_own_buffer(info);
	}

	if (status == B_OK)
		status = map_scanout_buffer(info);
	if (status == B_OK) {
		info.shared_area = create_area("intel_xe shared info",
			(void**)&info.shared, B_ANY_KERNEL_ADDRESS,
			(sizeof(intel_xe_shared_info) + B_PAGE_SIZE - 1)
				& ~(B_PAGE_SIZE - 1), B_FULL_LOCK,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
		if (info.shared_area < 0)
			status = info.shared_area;
	}
	if (status != B_OK) {
		intel_xe_uninit(info);
		return status;
	}

	bool takeover = info.scanout_mode == INTEL_XE_SCANOUT_TAKEOVER;
	intel_xe_shared_info& shared = *info.shared;
	memset(&shared, 0, sizeof(shared));
	shared.abi_version = INTEL_XE_ABI_VERSION;
	shared.mode_list_area = -1;
	shared.current_mode = mode;
	shared.bytes_per_row = bytesPerRow;
	shared.scanout_mode = info.scanout_mode;
	shared.has_backlight = info.has_backlight;
	shared.dpms_capabilities = intel_xe_dpms_capabilities(info);
	shared.pwm_frequency = info.pwm_frequency;
	shared.gop_ggtt_offset = info.gop_ggtt;
	shared.ggtt_offset = takeover ? info.fb_ggtt : info.gop_ggtt;
	shared.stolen_offset = takeover ? info.fb_stolen : info.gop_stolen;
	shared.free_pte = info.free_pte;
	shared.frame_buffer_size
		= (takeover ? info.fb_pages : info.gop_pages) * B_PAGE_SIZE;
	shared.frame_buffer_physical = info.bar2_base + shared.stolen_offset;

	intel_xe_build_modes(info);
	intel_xe_start_external_display(info);

	if (takeover && info.policy_range) {
		TRACE("ready (own): our surface GGTT 0x%08" B_PRIx32 " (claimed by "
			"policy) -> stolen 0x%" B_PRIx64 " (%" B_PRIu32 " pages), not yet "
			"scanned out\n", info.fb_ggtt, info.fb_stolen, info.fb_pages);
	} else if (takeover) {
		TRACE("ready (takeover): our surface GGTT 0x%08" B_PRIx32 " -> stolen "
			"0x%" B_PRIx64 " (%" B_PRIu32 " pages), unused entries 0x%016"
			B_PRIx64 ", not yet scanned out\n", info.fb_ggtt, info.fb_stolen,
			info.fb_pages, info.free_pte);
	} else {
		TRACE("ready (adopt): using the firmware surface GGTT 0x%08" B_PRIx32
			" / stolen 0x%" B_PRIx64 " as is; no PLANE_SURF or GGTT writes\n",
			info.gop_ggtt, info.gop_stolen);
	}
	return B_OK;
}


/*!	Last close: give the plane back to the firmware buffer if we took it,
	point the kernel console back at it, and release everything.
*/
void
intel_xe_uninit(intel_xe_info& info)
{
	intel_xe_stop_external_display(info);
		// before anything it reads is unmapped
	mutex_lock(&info.clone_lock);
	xe_clone_disable(info);
	info.clone_extend = false;
	mutex_unlock(&info.clone_lock);

	if (info.blanked && info.mmio_area >= 0)
		intel_xe_set_dpms(info, B_DPMS_ON);
		// never leave the panel dark for the framebuffer driver
	if (info.taken_over && info.mode_index != 0
		&& intel_xe_restore_native_mode(info) != B_OK)
		TRACE("could not restore the native mode\n");

	if (info.taken_over) {
		write_register(info, XE_PLANE_SURF_1, info.gop_plane_surf);
		bool restored = wait_for_live_surface(info, info.gop_ggtt);

		frame_buffer_boot_info* boot = (frame_buffer_boot_info*)
			get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
		area_info areaInfo;
		if (boot != NULL && get_area_info(boot->area, &areaInfo) == B_OK) {
			frame_buffer_update(boot->frame_buffer, boot->width, boot->height,
				boot->depth, boot->bytes_per_row);
		} else
			frame_buffer_update(0, 0, 0, 0, 0);

		if (restored)
			release_ptes(info);
		else
			TRACE("firmware surface did not latch, leaving our PTEs\n");
		info.taken_over = false;
		TRACE("restored surface GGTT 0x%08" B_PRIx32 "\n", info.gop_ggtt);
	}

	if (info.fb_area >= 0) {
		vm_change_clones_to_null_areas(info.fb_area);
		delete_area(info.fb_area);
		info.fb_area = -1;
	}
	if (info.shared_area >= 0) {
		delete_area(info.shared_area);
		info.shared_area = -1;
	}
	info.shared = NULL;
	if (info.mmio_area >= 0) {
		delete_area(info.mmio_area);
		info.mmio_area = -1;
	}
	forget_own_buffer(info);
	info.scanout_mode = INTEL_XE_SCANOUT_ADOPT;
}


/*!	Copies the firmware image into our buffer, maps our buffer in the GGTT
	and re-points plane 1 of pipe A (the PLANE_SURF write arms the update,
	as skl_universal_plane.c icl_plane_update_arm() does). Format, stride
	and size stay as they are. Undoes itself if the new surface does not
	latch.
*/
static status_t
do_takeover(intel_xe_info& info, bool& _clean)
{
	_clean = true;

	// Nothing may have changed since open.
	REQUIRE(read32(info, XE_PLANE_SURF_1) == info.gop_plane_surf
		&& (read32(info, XE_PLANE_SURFLIVE_1) & XE_PLANE_SURF_ADDR_MASK)
			== info.gop_ggtt
		&& read32(info, XE_PLANE_CTL_1) == info.gop_plane_ctl
		&& (read32(info, XE_DC_STATE_EN) & XE_DC_STATE_EN_UPTO_MASK) == 0,
		"pipe A changed since open\n");
	for (uint32 i = 0; i < info.fb_pages && !info.policy_range; i++) {
		REQUIRE(read_pte(info, info.fb_ggtt + i * B_PAGE_SIZE)
				== info.free_pte, "our GGTT range got used\n");
	}

	// the firmware's image; the rest of a wide buffer starts black
	size_t bytes = (size_t)info.gop_pages * B_PAGE_SIZE;
	uint8* source;
	area_id sourceArea = map_physical_memory("intel_xe firmware frame buffer",
		info.bar2_base + info.gop_stolen, bytes,
		B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY, B_KERNEL_READ_AREA,
		(void**)&source);
	if (sourceArea < 0)
		return sourceArea;
	memcpy(info.fb, source, bytes);
	delete_area(sourceArea);
	memset(info.fb + bytes, 0, (size_t)info.fb_pages * B_PAGE_SIZE - bytes);
	memory_write_barrier();
		// drain the write combining buffers before the display reads

	// xe_ggtt: address | DM | present, PAT bits as the firmware used them
	for (uint32 i = 0; i < info.fb_pages; i++) {
		write_pte(info, info.fb_ggtt + i * B_PAGE_SIZE,
			(info.fb_stolen + (uint64)i * B_PAGE_SIZE) | info.gop_pte_flags);
	}
	for (uint32 i = 0; i < info.fb_pages; i++) {
		uint64 expected = (info.fb_stolen + (uint64)i * B_PAGE_SIZE)
			| info.gop_pte_flags;
		if (read_pte(info, info.fb_ggtt + i * B_PAGE_SIZE) != expected) {
			TRACE("PTE %" B_PRIu32 " did not stick, giving up\n", i);
			release_ptes(info);
			return B_IO_ERROR;
		}
	}

	write_register(info, XE_PLANE_SURF_1,
		info.fb_ggtt | (info.gop_plane_surf & ~XE_PLANE_SURF_ADDR_MASK));
	if (!wait_for_live_surface(info, info.fb_ggtt)) {
		TRACE("our surface did not latch, going back\n");
		write_register(info, XE_PLANE_SURF_1, info.gop_plane_surf);
		if (wait_for_live_surface(info, info.gop_ggtt))
			release_ptes(info);
		else {
			TRACE("firmware surface did not latch either\n");
			_clean = false;
		}
		return B_TIMED_OUT;
	}

	info.taken_over = true;
	info.shared->taken_over = true;
	const display_mode& mode = info.shared->current_mode;
	frame_buffer_update((addr_t)info.fb, mode.virtual_width,
		mode.virtual_height, 32, info.shared->bytes_per_row);

	TRACE("takeover: surface GGTT 0x%08" B_PRIx32 " -> 0x%08" B_PRIx32
		" (stolen 0x%" B_PRIx64 "), console follows\n", info.gop_ggtt,
		info.fb_ggtt, info.fb_stolen);
	return B_OK;
}


/*!	Starts scanning out the buffer the mode chose. In own mode a failure that
	left the display as the firmware had it falls back to adopt mode, so the
	accelerant still gets a working frame buffer; it clones the frame buffer
	only after this call.
*/
status_t
intel_xe_takeover(intel_xe_info& info)
{
	if (info.scanout_mode == INTEL_XE_SCANOUT_ADOPT) {
		TRACE("adopt: scanning out the firmware buffer, display untouched\n");
		return B_OK;
	}
	if (info.taken_over)
		return B_OK;

	bool clean;
	status_t status = do_takeover(info, clean);
	if (status == B_OK || !info.policy_range || !clean)
		return status;

	TRACE("own: %s, display untouched, falling back to adopt\n",
		strerror(status));
	vm_change_clones_to_null_areas(info.fb_area);
	delete_area(info.fb_area);
	info.fb_area = -1;
	info.scanout_mode = INTEL_XE_SCANOUT_ADOPT;
	forget_own_buffer(info);
	status = map_scanout_buffer(info);
	if (status == B_OK)
		intel_xe_build_modes(info);
	return status;
}


//!	Colour bars into memory only: ours (if scanned out) or the firmware's.
status_t
intel_xe_draw_test_pattern(intel_xe_info& info, uint32 target)
{
	static const uint32 kBars[] = {
		0xffffff, 0xffff00, 0x00ffff, 0x00ff00,
		0xff00ff, 0xff0000, 0x0000ff, 0x000000
	};
	const display_mode& mode = info.shared->current_mode;
	uint32 bytesPerRow = info.shared->bytes_per_row;
	uint32 left = 64, top = 64, barWidth = 64, height = 256;
	if ((uint32)mode.virtual_width < left + barWidth * B_COUNT_OF(kBars)
		|| (uint32)mode.virtual_height < top + height)
		return B_BAD_VALUE;

	uint8* base;
	area_id area = -1;
	if (target == INTEL_XE_PATTERN_OUR_BUFFER) {
		if (!info.taken_over)
			return B_NOT_ALLOWED;
		base = info.fb;
	} else if (target == INTEL_XE_PATTERN_FIRMWARE_BUFFER) {
		area = map_physical_memory("intel_xe firmware frame buffer",
			info.bar2_base + info.gop_stolen,
			(size_t)info.gop_pages * B_PAGE_SIZE,
			B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&base);
		if (area < 0)
			return area;
	} else
		return B_BAD_VALUE;

	for (uint32 y = top; y < top + height; y++) {
		uint32* row = (uint32*)(base + (size_t)y * bytesPerRow);
		for (uint32 x = left; x < left + barWidth * B_COUNT_OF(kBars); x++)
			row[x] = kBars[(x - left) / barWidth];
	}
	memory_write_barrier();
	if (area >= 0)
		delete_area(area);

	TRACE("test pattern drawn into the %s buffer\n",
		target == INTEL_XE_PATTERN_OUR_BUFFER ? "our" : "firmware");
	return B_OK;
}


//!	PWM duty only (intel_backlight.c, cnp/bxt "set" path, controller 0).
status_t
intel_xe_set_brightness(intel_xe_info& info, uint32 perMille)
{
	if (!info.has_backlight)
		return B_NOT_SUPPORTED;
	if ((read32(info, XE_BLC_PWM_CTL1) & XE_BLC_PWM_ENABLE) == 0
		|| read32(info, XE_BLC_PWM_FREQ1) != info.pwm_frequency)
		return B_DEV_NOT_READY;

	if (perMille > 1000)
		perMille = 1000;
	if (perMille < INTEL_XE_MIN_BRIGHTNESS_PERMILLE)
		perMille = INTEL_XE_MIN_BRIGHTNESS_PERMILLE;
	uint32 duty = (uint32)((uint64)info.pwm_frequency * perMille / 1000);
	if (duty == 0)
		duty = 1;
	if (info.blanked) {
		// applied on unblank; the floor only matters while lit
		info.unblank_duty = duty;
		return B_OK;
	}
	return write_register(info, XE_BLC_PWM_DUTY1, duty);
}


status_t
intel_xe_get_brightness(intel_xe_info& info, uint32* _perMille)
{
	if (!info.has_backlight)
		return B_NOT_SUPPORTED;
	uint32 duty = info.blanked ? info.unblank_duty
		: read32(info, XE_BLC_PWM_DUTY1);
	if (duty > info.pwm_frequency)
		duty = info.pwm_frequency;
	*_perMille = (uint32)((uint64)duty * 1000 / info.pwm_frequency);
	return B_OK;
}


//	#pragma mark - soft blank


uint32
intel_xe_dpms_capabilities(const intel_xe_info& info)
{
	if (!info.has_backlight && info.scanout_mode != INTEL_XE_SCANOUT_TAKEOVER)
		return B_DPMS_ON;
	return B_DPMS_ON | B_DPMS_STAND_BY | B_DPMS_SUSPEND | B_DPMS_OFF;
}


//!	Waits until the pipe's frame counter has moved on (a vblank passed).
void
wait_for_vblank(const intel_xe_info& info)
{
	uint32 start = read32(info, XE_PIPE_FRMCOUNT);
	bigtime_t timeout = system_time() + LATCH_TIMEOUT;
	while (read32(info, XE_PIPE_FRMCOUNT) == start && system_time() < timeout)
		snooze(1000);
}


/*!	Soft blank: B_DPMS_ON lights the panel, anything else blanks it. The
	panel, link, transcoder and pipe keep running: blanking sets the
	backlight duty to 0 and, when we scan out our own buffer, disables
	plane 1 (the pipe then shows its background colour); in adopt mode the
	firmware's plane is left alone. Unblanking restores the plane first and
	the backlight one frame later, so no stale frame is lit.
*/
status_t
intel_xe_set_dpms(intel_xe_info& info, uint32 mode)
{
	bool blank = mode != B_DPMS_ON;
	if (blank == info.blanked)
		return B_OK;
	if (blank && intel_xe_dpms_capabilities(info) == B_DPMS_ON)
		return B_NOT_SUPPORTED;

	if (blank) {
		if (info.has_backlight) {
			info.unblank_duty = read32(info, XE_BLC_PWM_DUTY1);
			write_register(info, XE_BLC_PWM_DUTY1, 0);
		}
		if (info.taken_over) {
			uint32 control = read32(info, XE_PLANE_CTL_1);
			write_register(info, XE_PLANE_CTL_1,
				control & ~XE_PLANE_CTL_ENABLE);
			write_register(info, XE_PLANE_SURF_1,
				read32(info, XE_PLANE_SURF_1));
				// the PLANE_SURF write arms the update
			info.plane_blanked = true;
		}
		info.blanked = true;
		mutex_lock(&info.clone_lock);
		xe_clone_follow(info);
			// the monitor goes dark with the panel
		mutex_unlock(&info.clone_lock);
		TRACE("dpms: blanked (backlight %s, plane %s)\n",
			info.has_backlight ? "0" : "untouched",
			info.plane_blanked ? "off" : "untouched");
		return B_OK;
	}

	if (info.plane_blanked) {
		uint32 control = read32(info, XE_PLANE_CTL_1);
		write_register(info, XE_PLANE_CTL_1, control | XE_PLANE_CTL_ENABLE);
		write_register(info, XE_PLANE_SURF_1, read32(info, XE_PLANE_SURF_1));
		wait_for_vblank(info);
		info.plane_blanked = false;
	}
	if (info.has_backlight)
		write_register(info, XE_BLC_PWM_DUTY1, info.unblank_duty);
	info.blanked = false;
	mutex_lock(&info.clone_lock);
	xe_clone_follow(info);
	mutex_unlock(&info.clone_lock);
	TRACE("dpms: lit (backlight duty %" B_PRIu32 ")\n", info.unblank_duty);
	return B_OK;
}
