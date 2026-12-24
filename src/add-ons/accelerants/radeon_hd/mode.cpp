/*
 * Copyright 2006-2013, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Support for i915 chipset and up based on the X driver,
 * Copyright 2006-2007 Intel Corporation.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Alexander von Gluck, kallisti5@unixzen.com
 */


#include "mode.h"

#include <create_display_modes.h>
#include <radeon/accelerant_ext.h>
#include <validate_display_mode.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "accelerant.h"
#include "accelerant_protos.h"
#include "bios.h"
#include "connector.h"
#include "display.h"
#include "displayport.h"
#include "encoder.h"
#include "gpu.h"
#include "hdmi.h"
#include "pll.h"
#include "utility.h"


#define TRACE_MODE
#ifdef TRACE_MODE
extern "C" void _sPrintf(const char* format, ...);
#	define TRACE(x...) _sPrintf("radeon_hd: " x)
#else
#	define TRACE(x...) ;
#endif

#define ERROR(x...) _sPrintf("radeon_hd: " x)


static bool combine_capable();
static bool is_mode_supported_on_display(uint32 crtid, display_mode* mode);


status_t
create_mode_list(void)
{
	// TODO: multi-monitor?  for now we use VESA and not gDisplay edid
	uint8 crtcID = 0;

	const color_space kRadeonHDSpaces[] = {B_RGB32_LITTLE, B_RGB24_LITTLE,
		B_RGB16_LITTLE, B_RGB15_LITTLE, B_CMAP8};

	gInfo->mode_list_area = create_display_modes("radeon HD modes",
		&gDisplay[crtcID]->edidData, NULL, 0, kRadeonHDSpaces,
		B_COUNT_OF(kRadeonHDSpaces), is_mode_supported, &gInfo->mode_list,
		&gInfo->shared_info->mode_count);
	if (gInfo->mode_list_area < B_OK)
		return gInfo->mode_list_area;

	if (combine_capable()) {
		// Offer the modes a second time with both displays side by side,
		// each showing one half of a twice as wide frame buffer. Both get
		// the same timing, so these too come from display 0's EDID.
		uint32 count = gInfo->shared_info->mode_count;
		size_t size = (2 * count * sizeof(display_mode) + B_PAGE_SIZE - 1)
			& ~(B_PAGE_SIZE - 1);
		display_mode* list;
		area_id area = create_area("radeon HD modes", (void**)&list,
			B_ANY_ADDRESS, size, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
		if (area >= B_OK) {
			memcpy(list, gInfo->mode_list, count * sizeof(display_mode));
			uint32 combined = 0;
			for (uint32 i = 0; i < count; i++) {
				display_mode& mode = list[count + combined];
				mode = list[i];
				mode.virtual_width = 2 * mode.timing.h_display;
				mode.flags |= B_SCROLL;
				// the wider frame buffer may not fit
				if (is_mode_supported(&mode))
					combined++;
			}
			delete_area(gInfo->mode_list_area);
			gInfo->mode_list_area = area;
			gInfo->mode_list = list;
			gInfo->shared_info->mode_count = count + combined;
			TRACE("%s: added %" B_PRIu32 " combined modes\n", __func__,
				combined);
		} else
			ERROR("%s: no memory for the combined modes\n", __func__);
	}

	gInfo->shared_info->mode_list_area = gInfo->mode_list_area;

	return B_OK;
}


/*!	Whether two displays are attached, which can then show the two halves
	of a twice as wide frame buffer ("Combine displays" in the Screen
	preferences).
*/
static bool
combine_capable()
{
	uint32 count = 0;
	for (uint8 crtcID = 0; crtcID < MAX_DISPLAY; crtcID++) {
		if (gDisplay[crtcID]->attached)
			count++;
	}
	return count == 2;
}


//! Displays side by side, each showing one half of the frame buffer
bool
is_combine_mode(const display_mode* mode)
{
	return mode->virtual_width == 2 * mode->timing.h_display
		&& combine_capable();
}


//! First frame buffer column the display shows
uint16
display_x_offset(uint8 crtcID, const display_mode* mode)
{
	if (!is_combine_mode(mode))
		return 0;

	// detect_displays() fills the displays in order, so with two attached
	// they are 0 and 1. is_mode_supported() only combines widths that are
	// a multiple of 4, as the viewport start has to be.
	bool rightHalf = (crtcID != 0) != gInfo->swapDisplays;
	return rightHalf ? mode->timing.h_display : 0;
}


//! Point every attached display at its part of the frame buffer
static void
set_viewport_starts()
{
	display_mode* mode = &gInfo->shared_info->current_mode;
	for (uint8 crtcID = 0; crtcID < MAX_DISPLAY; crtcID++) {
		if (gDisplay[crtcID]->attached) {
			Write32(CRT, gDisplay[crtcID]->regs->viewportStart,
				(uint32)display_x_offset(crtcID, mode) << 16);
		}
	}
}


//	#pragma mark -


uint32
radeon_accelerant_mode_count(void)
{
	TRACE("%s\n", __func__);
	// TODO: multi-monitor?  we need crtcid here

	return gInfo->shared_info->mode_count;
}


status_t
radeon_get_mode_list(display_mode* modeList)
{
	TRACE("%s\n", __func__);
	// TODO: multi-monitor?  we need crtcid here
	memcpy(modeList, gInfo->mode_list,
		gInfo->shared_info->mode_count * sizeof(display_mode));
	return B_OK;
}


status_t
radeon_get_preferred_mode(display_mode* preferredMode)
{
	TRACE("%s\n", __func__);

	uint8_t crtc = 0;

	if (gDisplay[crtc]->preferredMode.virtual_width > 0
		&& gDisplay[crtc]->preferredMode.virtual_height > 0) {
		TRACE("%s: preferred mode was found for display %" B_PRIu8 "\n",
			__func__, crtc);
		memcpy(preferredMode, &gDisplay[crtc]->preferredMode,
			sizeof(gDisplay[crtc]->preferredMode));
		return B_OK;
	}

	return B_ERROR;
}


status_t
radeon_get_edid_info(void* info, size_t size, uint32* edid_version)
{
	// TODO: multi-monitor?  for now we use display 0
	uint8 crtcID = 0;

	TRACE("%s\n", __func__);
	if (!gInfo->shared_info->has_edid)
		return B_ERROR;
	if (size < sizeof(struct edid1_info))
		return B_BUFFER_OVERFLOW;

	//memcpy(info, &gInfo->shared_info->edid_info, sizeof(struct edid1_info));
		// VESA
	memcpy(info, &gDisplay[crtcID]->edidData, sizeof(struct edid1_info));
		// Display 0

	*edid_version = EDID_VERSION_1;

	return B_OK;
}


uint32
radeon_dpms_capabilities(void)
{
	// These should be pretty universally supported on Radeon HD cards
	return B_DPMS_ON | B_DPMS_STAND_BY | B_DPMS_SUSPEND | B_DPMS_OFF;
}


uint32
radeon_dpms_mode(void)
{
	// TODO: this really isn't a good long-term solution
	// we may need to look at the encoder dpms scratch registers
	return gInfo->dpms_mode;
}


void
radeon_dpms_set(uint8 id, int mode)
{
	if (mode == B_DPMS_ON) {
		display_crtc_dpms(id, mode);
		encoder_dpms_set(id, mode);
	} else {
		encoder_dpms_set(id, mode);
		display_crtc_dpms(id, mode);
	}
	gInfo->dpms_mode = mode;
}


void
radeon_dpms_set_hook(int mode)
{
	// Power every display that mirrors the frame buffer; one that was left
	// out of the mirror has no current mode and stays off.
	for (uint8 crtcID = 0; crtcID < MAX_DISPLAY; crtcID++) {
		if (!gDisplay[crtcID]->attached)
			continue;
		if (crtcID != 0
			&& gDisplay[crtcID]->currentMode.timing.pixel_clock == 0) {
			continue;
		}
		radeon_dpms_set(crtcID, mode);
	}
}


/*! Program one CRTC and its encoder chain with the given mode, scanning
	out of the shared frame buffer.
*/
static void
radeon_set_display_mode_on(uint8 crtcID, display_mode* mode)
{
	// Copy this display mode into the "current mode" for the display
	memcpy(&gDisplay[crtcID]->currentMode, mode, sizeof(display_mode));

	uint32 connectorIndex = gDisplay[crtcID]->connectorIndex;

	// Determine DP lanes if DP
	if (connector_is_dp(connectorIndex)) {
		dp_info *dpInfo = &gConnector[connectorIndex]->dpInfo;
		dpInfo->laneCount = dp_get_lane_count(connectorIndex, mode);
		dpInfo->linkRate = dp_get_link_rate(connectorIndex, mode);
	}

	// *** crtc and encoder prep
	// From DCE 6 on, the pipe may be power gated; it has to be on to be set
	// up, as in Linux's atombios_crtc_prepare().
	if (gInfo->shared_info->dceMajor >= 6)
		display_crtc_powergate(crtcID, ATOM_DISABLE);
	encoder_output_lock(true);
	display_crtc_lock(crtcID, ATOM_ENABLE);
	radeon_dpms_set(crtcID, B_DPMS_OFF);

	// *** Set up encoder -> crtc routing
	encoder_assign_crtc(crtcID);

	// *** CRT controler mode set
	// Set up PLL for connector
	pll_pick(connectorIndex, crtcID);
	pll_info* pll = &gConnector[connectorIndex]->encoder.pll;
	TRACE("%s: pll %d selected for connector %" B_PRIu32 "\n", __func__,
		pll->id, connectorIndex);
	if (pll_set(mode, crtcID) != B_OK) {
		// as before, carry on: the rest of the mode is still set up
		ERROR("%s: setting the PLL failed for display %" B_PRIu8 "\n",
			__func__, crtcID);
	}

	display_crtc_set_dtd(crtcID, mode);

	display_crtc_fb_set(crtcID, mode);
	// atombios_overscan_setup
	display_crtc_scale(crtcID, mode);

	// *** encoder mode set
	encoder_mode_set(crtcID);

	// *** encoder and CRT controller commit
	radeon_dpms_set(crtcID, B_DPMS_ON);
	display_crtc_lock(crtcID, ATOM_DISABLE);
	encoder_output_lock(false);

	if (display_get_encoder_mode(connectorIndex) == ATOM_ENCODER_MODE_HDMI) {
		hdmi_avi_infoframe_program(crtcID, mode);
		hdmi_registers_dump(crtcID);
	}
}


/*!	The Screen preferences' multi-monitor settings tunnel
	(preferences/screen/multimon.cpp), as in the intel_extreme accelerant.
	Returns false if this is a normal mode proposal.
*/
static bool
handle_multimon_tunnel(display_mode* target, const display_mode* low,
	const display_mode* high, status_t& result)
{
	// TestMultiMonSupport(): only answered with two displays, which makes
	// the Screen preferences show the combine options
	if ((target->timing.flags & RADEON_MODE_MULTIMON_REQUEST) != 0
		&& (target->timing.flags & RADEON_MODE_MULTIMON_REPLY) == 0) {
		if (!combine_capable())
			return false;
		target->timing.flags &= ~RADEON_MODE_MULTIMON_REQUEST;
		target->timing.flags |= RADEON_MODE_MULTIMON_REPLY;
		result = B_OK;
		return true;
	}

	if (target->space != 0 || low->space != 0 || high->space != 0
		|| low->virtual_width != 0xffff || low->virtual_height != 0xffff
		|| high->virtual_width != 0 || high->virtual_height != 0
		|| target->timing.pixel_clock != 0
		|| low->timing.pixel_clock != 'TKTK'
		|| high->timing.pixel_clock != 'KTKT')
		return false;

	result = B_ERROR;
	if (!combine_capable() || target->h_display_start != ms_swap)
		return true;
		// there is no laptop panel or TV out to choose here

	switch (target->v_display_start) {
		case 0:
			target->timing.flags = gInfo->swapDisplays ? 1 : 0;
			result = B_OK;
			break;
		case 1:
			gInfo->swapDisplays = target->timing.flags != 0;
			TRACE("%s: swap displays: %d\n", __func__, gInfo->swapDisplays);
			// only which half each display shows changes
			set_viewport_starts();
			result = B_OK;
			break;
	}
	return true;
}


status_t
radeon_propose_display_mode(display_mode* target, const display_mode* low,
	const display_mode* high)
{
	status_t tunnelResult;
	if (handle_multimon_tunnel(target, low, high, tunnelResult))
		return tunnelResult;

	// The Screen preferences ask for a twice as high frame buffer to put
	// the displays one above the other, which isn't supported. Only refuse
	// it here: a set mode that high is a double buffered one.
	if (target->virtual_height == 2 * target->timing.v_display
		&& target->virtual_width == target->timing.h_display
		&& combine_capable()) {
		TRACE("%s: combining displays vertically isn't supported\n",
			__func__);
		return B_BAD_VALUE;
	}

	if (!is_mode_supported(target))
		return B_BAD_VALUE;

	return is_display_mode_within_bounds(*target, *low, *high)
		? B_OK : B_BAD_VALUE;
}


status_t
radeon_set_display_mode(display_mode* mode)
{
	TRACE("%s\n", __func__);
	TRACE("  mode->space: %#" B_PRIx32 "\n", mode->space);
	TRACE("  mode->virtual_width: %" B_PRIu16 "\n", mode->virtual_width);
	TRACE("  mode->virtual_height: %" B_PRIu16 "\n", mode->virtual_height);
	TRACE("  mode->h_display_start: %" B_PRIu16 "\n", mode->h_display_start);
	TRACE("  mode->v_display_start: %" B_PRIu16 "\n", mode->v_display_start);
	TRACE("  mode->flags: %#" B_PRIx32 "\n", mode->flags);

	if (gDisplay[0]->attached == false)
		return B_ERROR;

	// app_server can restore a saved mode that is no longer in the mode
	// list, so check it against the same limits.
	if (!is_mode_supported(mode))
		return B_BAD_VALUE;

	// Mirror mode: every attached display that can show the mode scans the
	// same frame buffer out with it. Display 0 decides which modes there are;
	// another display that can't show this one (a laptop panel only takes
	// its native timing) is left out and switched off. Each CRTC is
	// programmed independently, so a failure on one leaves the others
	// running.
	for (uint8 crtcID = 0; crtcID < MAX_DISPLAY; crtcID++) {
		if (!gDisplay[crtcID]->attached)
			continue;
		if (crtcID != 0 && !is_mode_supported_on_display(crtcID, mode)) {
			TRACE("%s: display %" B_PRIu8 " can't show this mode, switching "
				"it off\n", __func__, crtcID);
			if (gDisplay[crtcID]->powered) {
				encoder_dpms_set(crtcID, B_DPMS_OFF);
				display_crtc_dpms(crtcID, B_DPMS_OFF);
			}
			memset(&gDisplay[crtcID]->currentMode, 0, sizeof(display_mode));
			continue;
		}
		radeon_set_display_mode_on(crtcID, mode);
	}

	#ifdef TRACE_MODE
	// for debugging
	debug_dp_info();
	radeon_gpu_dump_registers();
	#endif

	return B_OK;
}


status_t
radeon_get_display_mode(display_mode* _currentMode)
{
	TRACE("%s\n", __func__);

	*_currentMode = gInfo->shared_info->current_mode;
	//*_currentMode = gDisplay[X]->currentMode;
	return B_OK;
}


status_t
radeon_get_frame_buffer_config(frame_buffer_config* config)
{
	TRACE("%s\n", __func__);

	config->frame_buffer = gInfo->shared_info->frame_buffer;
	config->frame_buffer_dma = (uint8*)gInfo->shared_info->frame_buffer_phys;

	config->bytes_per_row = gInfo->shared_info->bytes_per_row;

	TRACE("  config->frame_buffer: %#" B_PRIxADDR "\n",
		(phys_addr_t)config->frame_buffer);
	TRACE("  config->frame_buffer_dma: %#" B_PRIxADDR "\n",
		(phys_addr_t)config->frame_buffer_dma);
	TRACE("  config->bytes_per_row: %" B_PRIu32 "\n", config->bytes_per_row);

	return B_OK;
}


status_t
radeon_get_pixel_clock_limits(display_mode* mode, uint32* _low, uint32* _high)
{
	TRACE("%s\n", __func__);

	if (_low != NULL) {
		// lower limit of about 48Hz vertical refresh
		uint32 totalClocks = (uint32)mode->timing.h_total
			* (uint32)mode->timing.v_total;
		uint32 low = (totalClocks * 48L) / 1000L;

		if (low < PLL_MIN_DEFAULT)
			low = PLL_MIN_DEFAULT;
		else if (low > PLL_MAX_DEFAULT)
			return B_ERROR;

		*_low = low;
	}

	if (_high != NULL)
		*_high = PLL_MAX_DEFAULT;

	//*_low = 48L;
	//*_high = 100 * 1000000L;
	return B_OK;
}


/*! Whether the display at \a crtid can show the given mode. */
static bool
is_mode_supported_on_display(uint32 crtid, display_mode* mode)
{
	bool sane = true;

	radeon_shared_info &info = *gInfo->shared_info;
	uint32 pixelClock = mode->timing.pixel_clock;

	// A laptop panel only takes its native timing, and the driver can't
	// scale smaller modes up to it yet: offer only that.
	{
		connector_info* panel = gConnector[gDisplay[crtid]->connectorIndex];
		const display_mode& native = gDisplay[crtid]->preferredMode;
		if ((panel->type == VIDEO_CONNECTOR_LVDS
				|| panel->type == VIDEO_CONNECTOR_EDP)
			&& native.virtual_width > 0
			&& (mode->timing.h_display != native.timing.h_display
				|| mode->timing.v_display != native.timing.v_display)) {
			TRACE("%s: rejecting %" B_PRIu32 "x%" B_PRIu32 ", not the "
				"panel's native %" B_PRIu32 "x%" B_PRIu32 "\n", __func__,
				(uint32)mode->timing.h_display, (uint32)mode->timing.v_display,
				(uint32)native.timing.h_display,
				(uint32)native.timing.v_display);
			return false;
		}
	}

	// With the render node, GPU clients own the memory above the display's
	// part of the frame buffer, and the screen starts at offset 0. Without
	// it, the display has all of the mapped frame buffer (in kB). A combined
	// mode's frame buffer is twice as wide, so it may not fit either way.
	uint64 displayMemory = info.display_memory_size != 0
		? info.display_memory_size : (uint64)info.frame_buffer_size * 1024;
	if (displayMemory != 0) {
		uint32 bytesPerPixel = (get_mode_bpp(mode) + 7) / 8;
		uint64 size = (uint64)display_crtc_pitch(mode->virtual_width,
			bytesPerPixel) * bytesPerPixel * mode->virtual_height;
		if (size > displayMemory) {
			TRACE("%s: rejecting %" B_PRIu32 "x%" B_PRIu32 ", its frame "
				"buffer (%" B_PRIu64 " bytes) is over the display's %"
				B_PRIu64 " bytes\n", __func__, (uint32)mode->virtual_width,
				(uint32)mode->virtual_height, size, displayMemory);
			return false;
		}
	}

	// Single-link TMDS tops out at 165 MHz, except that DCE6+ HDMI 1.3
	// allows 340 MHz. Dual-link DVI and HDMI type B carry more (as Linux
	// radeon_dvi_mode_valid()).
	connector_info* connector = gConnector[gDisplay[crtid]->connectorIndex];
	if (connector->encoder.type == VIDEO_ENCODER_TMDS) {
		uint32 tmdsMaxKHz = 0;
		switch (connector->objectID) {
			case CONNECTOR_OBJECT_ID_SINGLE_LINK_DVI_I:
			case CONNECTOR_OBJECT_ID_SINGLE_LINK_DVI_D:
				tmdsMaxKHz = 165000;
				break;
			case CONNECTOR_OBJECT_ID_HDMI_TYPE_A:
				tmdsMaxKHz = info.dceMajor >= 6 ? 340000 : 165000;
				break;
			case CONNECTOR_OBJECT_ID_DISPLAYPORT:
				// An HDMI or DVI sink on a dual-mode port, or behind a
				// passive adapter, is driven with TMDS too (as Linux
				// radeon_dp_mode_valid())
				if (!connector->dualModeTMDS)
					break;
				tmdsMaxKHz = info.dceMajor >= 6
					&& edid_is_hdmi_sink(&gDisplay[crtid]->edidData)
					? 340000 : 165000;
				break;
		}
		if (tmdsMaxKHz != 0 && pixelClock > tmdsMaxKHz) {
			TRACE("%s: rejecting %" B_PRIu32 "x%" B_PRIu32 ", pixel clock %"
				B_PRIu32 " kHz is over the connector's %" B_PRIu32
				" kHz TMDS limit\n", __func__, (uint32)mode->virtual_width,
				(uint32)mode->virtual_height, pixelClock, tmdsMaxKHz);
			sane = false;
		}
	}

	// Above these pixel clocks scanout corrupts on these chips, measured on
	// an HD 7470 (Caicos), HD 6570 (Turks), and HD 6850 (Barts). The likely
	// cause is that without power management the memory clock stays at the
	// low level the VBIOS left it at.
	uint32 capKHz = 0;
	if (info.chipsetID == RADEON_CAICOS)
		capKHz = 165000;
	else if (info.chipsetID == RADEON_TURKS)
		capKHz = 250000;
	else if (info.chipsetID == RADEON_BARTS)
		capKHz = 340000;
	if (capKHz != 0 && pixelClock > capKHz) {
		TRACE("%s: rejecting %" B_PRIu32 "x%" B_PRIu32 ", pixel clock %"
			B_PRIu32 " kHz is over this chip's %" B_PRIu32 " kHz cap\n",
			__func__, (uint32)mode->virtual_width,
			(uint32)mode->virtual_height, pixelClock, capKHz);
		sane = false;
	}

	// if we have edid info, check frequency adginst crt reported valid ranges
	if (gInfo->shared_info->has_edid
		&& gDisplay[crtid]->foundRanges) {

		// The range fields are uint32, so write the lower bound as
		// freq + 1 < min: min - 1 would wrap around when min is 0.

		// validate horizontal frequency range
		uint32 hfreq = mode->timing.pixel_clock / mode->timing.h_total;
		if (hfreq > gDisplay[crtid]->hfreqMax + 1
			|| hfreq + 1 < gDisplay[crtid]->hfreqMin) {
			TRACE("%s: hfreq %" B_PRIu32 " outside EDID range [%" B_PRIu32
				", %" B_PRIu32 "]\n", __func__, hfreq,
				gDisplay[crtid]->hfreqMin, gDisplay[crtid]->hfreqMax);
			sane = false;
		}

		// validate vertical frequency range
		uint32 vfreq = mode->timing.pixel_clock * 1000
			/ (mode->timing.v_total * mode->timing.h_total);
		if (vfreq > gDisplay[crtid]->vfreqMax + 1
			|| vfreq + 1 < gDisplay[crtid]->vfreqMin) {
			TRACE("%s: vfreq %" B_PRIu32 " outside EDID range [%" B_PRIu32
				", %" B_PRIu32 "]\n", __func__, vfreq,
				gDisplay[crtid]->vfreqMin, gDisplay[crtid]->vfreqMax);
			sane = false;
		}
	}

	#if 0
	// Lots of spam, but good for understanding what modelines are in use
	TRACE("MODE: %d ; %d %d %d %d ; %d %d %d %d is %s\n",
		mode->timing.pixel_clock, mode->timing.h_display,
		mode->timing.h_sync_start, mode->timing.h_sync_end,
		mode->timing.h_total, mode->timing.v_display,
		mode->timing.v_sync_start, mode->timing.v_sync_end,
		mode->timing.v_total,
		sane ? "OK." : "BAD, out of range!");
	#endif

	return sane;
}


bool
is_mode_supported(display_mode* mode)
{
	// Validate modeline is within a sane range. The checks below divide
	// by the totals, so stop here if it isn't.
	if (is_mode_sane(mode) != B_OK)
		return false;

	// A twice as wide frame buffer is the Screen preferences' combine
	// mode, which needs two displays.
	if (mode->virtual_width == 2 * mode->timing.h_display
		&& !combine_capable()) {
		TRACE("%s: combining displays needs two of them\n", __func__);
		return false;
	}
	if (mode->virtual_width == 2 * mode->timing.h_display
		&& (mode->timing.h_display & 3) != 0) {
		// the right half's viewport start has to be a multiple of 4 (as
		// Linux's dce4_crtc_do_set_base())
		TRACE("%s: can't combine displays %" B_PRIu16 " pixels wide\n",
			__func__, mode->timing.h_display);
		return false;
	}
	// Combined, each display shows one half, so both have to be able to.
	if (is_combine_mode(mode)) {
		for (uint32 crtid = 0; crtid < MAX_DISPLAY; crtid++) {
			if (gDisplay[crtid]->attached
				&& !is_mode_supported_on_display(crtid, mode)) {
				return false;
			}
		}
		return true;
	}

	// Display 0 decides which modes there are; the other displays mirror
	// a mode only if they can show it (see radeon_set_display_mode()).
	return is_mode_supported_on_display(0, mode);
}


/*
 * A quick sanity check of the provided display_mode
 */
status_t
is_mode_sane(display_mode* mode)
{
	// horizontal timing
	// validate h_sync_start is less then h_sync_end
	if (mode->timing.h_sync_start > mode->timing.h_sync_end) {
		TRACE("%s: ERROR: (%dx%d) "
			"received h_sync_start greater then h_sync_end!\n",
			__func__, mode->timing.h_display, mode->timing.v_display);
		return B_ERROR;
	}
	// validate h_total is greater then h_display
	if (mode->timing.h_total < mode->timing.h_display) {
		TRACE("%s: ERROR: (%dx%d) "
			"received h_total greater then h_display!\n",
			__func__, mode->timing.h_display, mode->timing.v_display);
		return B_ERROR;
	}

	// vertical timing
	// validate v_start is less then v_end
	if (mode->timing.v_sync_start > mode->timing.v_sync_end) {
		TRACE("%s: ERROR: (%dx%d) "
			"received v_sync_start greater then v_sync_end!\n",
			__func__, mode->timing.h_display, mode->timing.v_display);
		return B_ERROR;
	}
	// validate v_total is greater then v_display
	if (mode->timing.v_total < mode->timing.v_display) {
		TRACE("%s: ERROR: (%dx%d) "
			"received v_total greater then v_display!\n",
			__func__, mode->timing.h_display, mode->timing.v_display);
		return B_ERROR;
	}

	// radeon_set_display_mode() passes modes from clients, not only from
	// our own list, so don't divide by zero below
	if (mode->timing.h_total == 0 || mode->timing.v_total == 0) {
		TRACE("%s: ERROR: (%dx%d) received a zero h_total or v_total!\n",
			__func__, mode->timing.h_display, mode->timing.v_display);
		return B_ERROR;
	}

	// calculate refresh rate for given timings to whole int (in Hz)
	int refresh = mode->timing.pixel_clock * 1000
		/ (mode->timing.h_total * mode->timing.v_total);

	if (refresh < 30 || refresh > 250) {
		TRACE("%s: ERROR: (%dx%d) "
			"refresh rate of %dHz is unlikely for any kind of monitor!\n",
			__func__, mode->timing.h_display, mode->timing.v_display, refresh);
		return B_ERROR;
	}

	return B_OK;
}


uint32
get_mode_bpp(display_mode* mode)
{
	// Get bitsPerPixel for given mode

	switch (mode->space) {
		case B_CMAP8:
			return 8;
		case B_RGB15_LITTLE:
			return 15;
		case B_RGB16_LITTLE:
			return 16;
		case B_RGB24_LITTLE:
		case B_RGB32_LITTLE:
			return 32;
	}
	ERROR("%s: Unknown colorspace for mode, guessing 32 bits per pixel\n",
		__func__);
	return 32;
}


static uint32_t
radeon_get_backlight_register()
{
	// R600 and up is 0x172c else its 0x0018
	if (gInfo->shared_info->chipsetID >= RADEON_R600)
		return 0x172c;
	return 0x0018;
}


status_t
radeon_set_brightness(float brightness)
{
	TRACE("%s (%f)\n", __func__, brightness);

	if (brightness < 0 || brightness > 1)
		return B_BAD_VALUE;

	uint32_t backlightReg = radeon_get_backlight_register();
	uint8_t brightnessRaw = (uint8_t)ceilf(brightness * 255);
	uint32_t level = Read32(OUT, backlightReg);
	TRACE("brightness level = %lx\n", level);
	level &= ~ATOM_S2_CURRENT_BL_LEVEL_MASK;
	level |= (( brightnessRaw << ATOM_S2_CURRENT_BL_LEVEL_SHIFT )
					& ATOM_S2_CURRENT_BL_LEVEL_MASK);
	TRACE("new brightness level = %lx\n", level);

	Write32(OUT, backlightReg, level);

	//TODO crtcID = 0: see create_mode
	// TODO: multi-monitor?  for now we use VESA and not gDisplay edid
	uint8 crtcID = 0;
	//TODO : test if it is a LCD ?
	uint32 connectorIndex = gDisplay[crtcID]->connectorIndex;
	connector_info* connector = gConnector[connectorIndex];
	pll_info* pll = &connector->encoder.pll;

	transmitter_dig_setup(connectorIndex, pll->pixelClock,
		0, 0, ATOM_TRANSMITTER_ACTION_BL_BRIGHTNESS_CONTROL);
	transmitter_dig_setup(connectorIndex, pll->pixelClock,
		0, 0, ATOM_TRANSMITTER_ACTION_LCD_BLON);

	return B_OK;
}


status_t
radeon_get_brightness(float* brightness)
{
	TRACE("%s\n", __func__);

	if (brightness == NULL)
		return B_BAD_VALUE;

	uint32_t backlightReg = Read32(OUT, radeon_get_backlight_register());
	uint8_t brightnessRaw = ((backlightReg & ATOM_S2_CURRENT_BL_LEVEL_MASK) >>
			ATOM_S2_CURRENT_BL_LEVEL_SHIFT);
	*brightness = (float)brightnessRaw / 255;

	return B_OK;
}
