/*
 * Copyright 2006-2010, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Support for i915 chipset and up based on the X driver,
 * Copyright 2006-2007 Intel Corporation.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 */


#include <algorithm>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <Debug.h>

#include <accelerant_ext.h>
#include <create_display_modes.h>
#include <ddc.h>
#include <edid.h>
#include <validate_display_mode.h>

#include "accelerant_protos.h"
#include "accelerant.h"
#include "HaswellHDMI.h"
#include "pll.h"
#include "Ports.h"
#include "utility.h"


#undef TRACE
#define TRACE_MODE
#ifdef TRACE_MODE
#	define TRACE(x...) _sPrintf("intel_extreme: " x)
#else
#	define TRACE(x...)
#endif

#define ERROR(x...) _sPrintf("intel_extreme: " x)
#define CALLED(x...) TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


static void
get_color_space_format(const display_mode &mode, uint32 &colorMode,
	uint32 &bytesPerRow, uint32 &bitsPerPixel)
{
	uint32 bytesPerPixel;

	switch (mode.space) {
		case B_RGB32_LITTLE:
			if (gInfo->shared_info->device_type.InFamily(INTEL_FAMILY_LAKE)) {
				colorMode = DISPLAY_CONTROL_RGB32_SKY;
			} else {
				colorMode = DISPLAY_CONTROL_RGB32;
			}
			bytesPerPixel = 4;
			bitsPerPixel = 32;
			break;
		case B_RGB16_LITTLE:
			if (gInfo->shared_info->device_type.InFamily(INTEL_FAMILY_LAKE)) {
				colorMode = DISPLAY_CONTROL_RGB16_SKY;
			} else {
				colorMode = DISPLAY_CONTROL_RGB16;
			}
			bytesPerPixel = 2;
			bitsPerPixel = 16;
			break;
		case B_RGB15_LITTLE:
			if (gInfo->shared_info->device_type.InFamily(INTEL_FAMILY_LAKE)) {
				colorMode = DISPLAY_CONTROL_RGB15_SKY;
			} else {
				colorMode = DISPLAY_CONTROL_RGB15;
			}
			bytesPerPixel = 2;
			bitsPerPixel = 15;
			break;
		case B_CMAP8:
		default:
			if (gInfo->shared_info->device_type.InFamily(INTEL_FAMILY_LAKE)) {
				colorMode = DISPLAY_CONTROL_CMAP8_SKY;
			} else {
				colorMode = DISPLAY_CONTROL_CMAP8;
			}
			bytesPerPixel = 1;
			bitsPerPixel = 8;
			break;
	}

	bytesPerRow = mode.virtual_width * bytesPerPixel;

	// Make sure bytesPerRow is a multiple of 64
	if ((bytesPerRow & 63) != 0)
		bytesPerRow = (bytesPerRow + 63) & ~63;
}


static bool
sanitize_display_mode(display_mode& mode)
{
	uint16 pixelCount = 1;
	// Older cards require pixel count to be even
	if (gInfo->shared_info->device_type.InGroup(INTEL_GROUP_Gxx)
			|| gInfo->shared_info->device_type.InGroup(INTEL_GROUP_96x)
			|| gInfo->shared_info->device_type.InGroup(INTEL_GROUP_94x)
			|| gInfo->shared_info->device_type.InGroup(INTEL_GROUP_91x)
			|| gInfo->shared_info->device_type.InFamily(INTEL_FAMILY_8xx)) {
		pixelCount = 2;
	}

	display_constraints constraints = {
		// resolution
		320, 4096, 200, 4096,
		// pixel clock
		gInfo->shared_info->pll_info.min_frequency,
		gInfo->shared_info->pll_info.max_frequency,
		// horizontal
		{pixelCount, 0, 8160, 32, 8192, 0, 8192},
		{1, 1, 8190, 2, 8192, 1, 8192}
	};

	return sanitize_display_mode(mode, constraints,
		gInfo->has_edid ? &gInfo->edid_info : NULL);
}


// #pragma mark -


//! hStart: first frame buffer column the plane scans (the half it shows in combine mode)
static void
set_frame_buffer_registers(uint32 offset, uint32 hStart)
{
	intel_shared_info &sharedInfo = *gInfo->shared_info;
	display_mode &mode = sharedInfo.current_mode;
	uint32 bytes_per_pixel = (sharedInfo.bits_per_pixel + 7) / 8;

	if (sharedInfo.device_type.InGroup(INTEL_GROUP_96x)
		|| sharedInfo.device_type.InGroup(INTEL_GROUP_G4x)
		|| sharedInfo.device_type.InGroup(INTEL_GROUP_ILK)
		|| sharedInfo.device_type.InFamily(INTEL_FAMILY_SER5)
		|| sharedInfo.device_type.InFamily(INTEL_FAMILY_LAKE)
		|| sharedInfo.device_type.InFamily(INTEL_FAMILY_SOC0)) {
		// From Skylake on, the planes have no linear offset register any more,
		// only PLANE_OFFSET with x and y (PLANE_SURF needs 4K alignment).
		if (sharedInfo.device_type.InGroup(INTEL_GROUP_HAS)
			|| sharedInfo.device_type.InGroup(INTEL_GROUP_VLV)
			|| sharedInfo.device_type.InGroup(INTEL_GROUP_CHV)
			|| sharedInfo.device_type.InGroup(INTEL_GROUP_BDW)
			|| sharedInfo.device_type.InFamily(INTEL_FAMILY_LAKE)) {
			uint32 offsetValue = ((uint32)mode.v_display_start << 16) | hStart;
			write32(INTEL_DISPLAY_A_OFFSET_HAS + offset, offsetValue);
			read32(INTEL_DISPLAY_A_OFFSET_HAS + offset);
		} else {
			uint32 baseValue = mode.v_display_start * sharedInfo.bytes_per_row
				+ hStart * bytes_per_pixel;
			write32(INTEL_DISPLAY_A_BASE + offset, baseValue);
			read32(INTEL_DISPLAY_A_BASE + offset);
		}
		write32(INTEL_DISPLAY_A_SURFACE + offset, sharedInfo.frame_buffer_offset);
		read32(INTEL_DISPLAY_A_SURFACE + offset);
	} else {
		write32(INTEL_DISPLAY_A_BASE + offset, sharedInfo.frame_buffer_offset
			+ mode.v_display_start * sharedInfo.bytes_per_row
			+ hStart * bytes_per_pixel);
		read32(INTEL_DISPLAY_A_BASE + offset);
	}
}


void
set_frame_buffer_base()
{
	// In combine mode each pipe scans its half of the frame buffer, otherwise both clone it
	const uint16 hStart = gInfo->shared_info->current_mode.h_display_start;
	set_frame_buffer_registers(0, hStart + pipe_x_offset(0));
	set_frame_buffer_registers(INTEL_DISPLAY_OFFSET, hStart + pipe_x_offset(1));
}


//! The connected port driven by the given pipe, if any
static Port*
port_on_pipe(pipe_index pipe)
{
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		Port* port = gInfo->ports[i];
		if (is_port_connected(port) && port->GetPipe() != NULL
			&& port->GetPipe()->Index() == pipe) {
			return port;
		}
	}
	return NULL;
}


//! Two screens on pipes A and B that can show the two halves of a twice as wide frame buffer
static bool
combine_capable()
{
	// shortcut: only Alder Lake's pipes A+B are set up for this (Phase B DBUF split)
	return gInfo->shared_info->device_type.InGroup(INTEL_GROUP_ALD)
		&& port_on_pipe(INTEL_PIPE_A) != NULL && port_on_pipe(INTEL_PIPE_B) != NULL;
}


//! Horizontal combine of the Screen preferences: the desktop spans both screens side by side
bool
is_combine_mode(const display_mode& mode)
{
	return mode.virtual_width == 2 * mode.timing.h_display && combine_capable();
}


//! First frame buffer column pipe A (0) or B (1) shows, relative to the display start
uint16
pipe_x_offset(uint32 pipe)
{
	const display_mode& mode = gInfo->shared_info->current_mode;
	if (!is_combine_mode(mode))
		return 0;
	return (pipe == 1) != gInfo->swap_heads ? mode.timing.h_display : 0;
}


static bool
limit_modes_for_gen3_lvds(display_mode* mode)
{
	// Filter out modes with resolution higher than the internal LCD can
	// display.
	// FIXME do this only for that display. The whole display mode logic
	// needs to be adjusted to know which display we're talking about.
	if (gInfo->shared_info->panel_timing.h_display < mode->timing.h_display)
		return false;
	if (gInfo->shared_info->panel_timing.v_display < mode->timing.v_display)
		return false;

	return true;
}


// Scaled modes offered in addition to the EDID ones on a high-DPI internal
// panel. The port runs the panel at its native timing and the panel fitter
// scales, so these timings are only nominal.
static const uint32 kScaledModeFlags = B_8_BIT_DAC | B_HARDWARE_CURSOR
	| B_PARALLEL_ACCESS | B_DPMS | B_SUPPORTS_OVERLAYS | B_SCROLL;

static const display_mode kScaledHighDPIModes[] = {
	{{241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481,
		B_POSITIVE_HSYNC | B_POSITIVE_VSYNC}, B_RGB32, 2560, 1440, 0, 0,
		kScaledModeFlags},
	{{268500, 2560, 2608, 2640, 2720, 1600, 1603, 1609, 1646,
		B_POSITIVE_HSYNC | B_POSITIVE_VSYNC}, B_RGB32, 2560, 1600, 0, 0,
		kScaledModeFlags},
	{{162000, 2048, 2074, 2154, 2250, 1152, 1155, 1160, 1200,
		B_POSITIVE_HSYNC | B_POSITIVE_VSYNC}, B_RGB32, 2048, 1152, 0, 0,
		kScaledModeFlags},
	{{198000, 2304, 2336, 2368, 2440, 1296, 1299, 1304, 1350,
		B_POSITIVE_HSYNC | B_POSITIVE_VSYNC}, B_RGB32, 2304, 1296, 0, 0,
		kScaledModeFlags},
};


/*!	Returns whether the EDID the mode list is built from is that of a
	high-DPI internal panel. Only then is a smaller mode scaled by the panel
	fitter; an external monitor would be sent the nominal timings directly.
	\a edidPort is the port the EDID was read from, or NULL for the EDID the
	VESA BIOS gave at boot.
*/
static bool
edid_is_high_dpi_internal_panel(Port* edidPort)
{
	if (!gInfo->has_edid)
		return false;

	// The first detailed timing is the preferred, native one.
	const edid1_detailed_timing* native = NULL;
	for (uint32 i = 0; i < EDID1_NUM_DETAILED_MONITOR_DESC; i++) {
		const edid1_detailed_monitor& monitor
			= gInfo->edid_info.detailed_monitor[i];
		if (monitor.monitor_desc_type == EDID1_IS_DETAILED_TIMING) {
			native = &monitor.data.detailed_timing;
			break;
		}
	}
	if (native == NULL || native->h_active < 3000)
		return false;

	// Ask the port, as its SetDisplayMode() does before it scales: the VBT
	// panel timing can be a placeholder (1366x768 on a Dell XPS 15 9560 with
	// a 3840x2160 panel).
	if (edidPort != NULL)
		return edidPort->IsInternalPanel();

	// Without the port, the EDID is the panel's if the VBT has its size.
	const display_timing& panel = gInfo->shared_info->panel_timing;
	return gInfo->shared_info->got_vbt
		&& native->h_active == panel.h_display
		&& native->v_active == panel.v_display;
}


/*!	Returns whether \a panelPort is the only display. The mode set gives
	every port in gInfo->ports (the ones found connected) the same mode, and
	only the panel scales a smaller one; a monitor next to it would be sent
	the nominal timings. Without the port, allow at most one display.
*/
static bool
is_only_display(Port* panelPort)
{
	uint32 count = 0;
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (!is_port_connected(gInfo->ports[i]))
			continue;
		if (panelPort != NULL ? gInfo->ports[i] != panelPort : ++count > 1)
			return false;
	}
	return true;
}


//! Refresh live hot-plug state under accelerant_lock and assign pipes if needed
void
refresh_hotplug_ports_locked(bool allowTeardown)
{
	bool changed = false;
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (gInfo->ports[i] != NULL
			&& gInfo->ports[i]->RefreshConnection(allowTeardown)) {
			changed = true;
		}
	}
	if (changed || allowTeardown)
		assign_pipes();
}


//! Refresh live hot-plug state; hardware teardown runs only in intel_set_display_mode()
static void
refresh_hotplug_ports(bool allowTeardown)
{
	Autolock locker(gInfo->shared_info->accelerant_lock);
	refresh_hotplug_ports_locked(allowTeardown);
}


//! Whether any port stays in gInfo->ports[] when disconnected (hot-pluggable)
static bool
has_hotpluggable_port()
{
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (gInfo->ports[i] != NULL && gInfo->ports[i]->KeepWhenDisconnected())
			return true;
	}
	return false;
}


//! Whether any connected port drives an internal panel (LVDS/eDP)
static bool
has_internal_panel()
{
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (is_port_connected(gInfo->ports[i])
			&& gInfo->ports[i]->IsInternalPanel()) {
			return true;
		}
	}
	return false;
}


/*!	The internal panel, if it is the only display and no other one can be
	plugged in later, or NULL. The mode list and the current mode stay when a
	monitor is plugged in, and it must not get the panel's refresh rate.
*/
static Port*
only_internal_panel()
{
	if (has_hotpluggable_port())
		return NULL;

	Port* panel = NULL;
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		Port* port = gInfo->ports[i];
		if (!is_port_connected(port))
			continue;
		if (panel != NULL || !port->IsInternalPanel())
			return NULL;
		panel = port;
	}
	return panel;
}


/*!	Gives \a mode the refresh rate of the timing \a panel really sends for
	it: a panel that scales a mode runs at its own timing. Only the pixel
	clock changes.
*/
static void
use_panel_refresh(Port* panel, display_mode& mode)
{
	display_timing hardware;
	panel->ScaledTiming(mode, hardware, true);

	const uint64 hardwareTotal = (uint64)hardware.h_total * hardware.v_total;
	if (hardwareTotal == 0)
		return;

	mode.timing.pixel_clock = ((uint64)hardware.pixel_clock
		* mode.timing.h_total * mode.timing.v_total + hardwareTotal / 2)
		/ hardwareTotal;
}


//! Refresh rate of \a mode in tenths of a Hz.
static uint32
refresh_tenths(const display_mode& mode)
{
	const uint64 total = (uint64)mode.timing.h_total * mode.timing.v_total;
	if (total == 0)
		return 0;
	return ((uint64)mode.timing.pixel_clock * 10000 + total / 2) / total;
}


/*!	When an internal panel is the only display, lists every mode with the
	refresh rate the panel really runs it at, and each such mode once.
	Returns the new mode count.
*/
static uint32
list_panel_refresh(display_mode* list, uint32 count)
{
	Port* panel = only_internal_panel();
	if (panel == NULL)
		return count;

	uint32 kept = 0;
	for (uint32 i = 0; i < count; i++) {
		display_mode mode = list[i];
		use_panel_refresh(panel, mode);

		bool duplicate = false;
		for (uint32 j = 0; j < kept && !duplicate; j++) {
			const display_mode& other = list[j];
			duplicate = other.timing.h_display == mode.timing.h_display
				&& other.timing.v_display == mode.timing.v_display
				&& other.virtual_width == mode.virtual_width
				&& other.virtual_height == mode.virtual_height
				&& other.space == mode.space
				&& refresh_tenths(other) == refresh_tenths(mode);
		}
		if (!duplicate)
			list[kept++] = mode;
	}
	return kept;
}


//! Lowest pixel clock limit (kHz) of the connected ports' sink paths, 0 if none
static uint32
max_port_pixel_clock()
{
	uint32 limit = 0;
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (!is_port_connected(gInfo->ports[i]))
			continue;
		uint32 portLimit = gInfo->ports[i]->MaxPixelClock();
		if (portLimit != 0 && (limit == 0 || portLimit < limit))
			limit = portLimit;
	}
	return limit;
}


//! Whether all connected ports have a PLL setting for the pixel clock (kHz)
static bool
ports_support_pixel_clock(uint32 pixelClock)
{
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (is_port_connected(gInfo->ports[i])
			&& !gInfo->ports[i]->SupportsPixelClock(pixelClock)) {
			return false;
		}
	}
	return true;
}


static bool
limit_modes_for_ports(display_mode* mode)
{
	uint32 limit = max_port_pixel_clock();
	return limit == 0 || mode->timing.pixel_clock <= limit;
}

/*!	Creates the initial mode list of the primary accelerant.
	It's called from intel_init_accelerant().
*/
status_t
create_mode_list(void)
{
	CALLED();

	Port* edidPort = NULL;

	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (!is_port_connected(gInfo->ports[i]))
			continue;

		status_t status = gInfo->ports[i]->GetEDID(&gInfo->edid_info);
		if (status == B_OK) {
			gInfo->has_edid = true;
			edidPort = gInfo->ports[i];
			break;
		}
	}
	// use EDID found at boot time if there since we don't have any ourselves
	if (!gInfo->has_edid && gInfo->shared_info->has_vesa_edid_info) {
		TRACE("%s: Using VESA edid info\n", __func__);
		memcpy(&gInfo->edid_info, &gInfo->shared_info->vesa_edid_info,
			sizeof(edid1_info));
		// show in log what we got
		edid_dump(&gInfo->edid_info);
		gInfo->has_edid = true;
	}

	display_mode* list;
	uint32 count = 0;

	const color_space kSupportedSpaces[] = {B_RGB32_LITTLE, B_RGB16_LITTLE,
		B_CMAP8};
	const color_space* supportedSpaces;
	int colorSpaceCount;

	if (gInfo->shared_info->device_type.Generation() >= 4) {
		// No B_RGB15, use our custom colorspace list
		supportedSpaces = kSupportedSpaces;
		colorSpaceCount = B_COUNT_OF(kSupportedSpaces);
	} else {
		supportedSpaces = NULL;
		colorSpaceCount = 0;
	}

	// If no EDID, but have vbt from driver, use that mode
	if (!gInfo->has_edid && gInfo->shared_info->got_vbt) {
		// We could not read any EDID info. Fallback to creating a list with
		// only the mode set up by the BIOS.

		check_display_mode_hook limitModes = NULL;
		if (gInfo->shared_info->device_type.Generation() < 4)
			limitModes = limit_modes_for_gen3_lvds;

		display_mode mode;
		mode.timing = gInfo->shared_info->panel_timing;
		mode.space = B_RGB32;
		mode.virtual_width = mode.timing.h_display;
		mode.virtual_height = mode.timing.v_display;
		mode.h_display_start = 0;
		mode.v_display_start = 0;
		mode.flags = 0;

		// TODO: support lower modes via scaling and windowing
		gInfo->mode_list_area = create_display_modes("intel extreme modes", NULL, &mode, 1,
			supportedSpaces, colorSpaceCount, limitModes, &list, &count);
	} else {
		// Otherwise return the 'real' list of modes
		const display_mode* scaledModes = NULL;
		uint32 scaledModeCount = 0;
		if (edid_is_high_dpi_internal_panel(edidPort)
			&& is_only_display(edidPort)) {
			scaledModes = kScaledHighDPIModes;
			scaledModeCount = B_COUNT_OF(kScaledHighDPIModes);
		}

		// Keep full internal panel modes in the static list when a hot-pluggable
		// port is present next to an internal panel; intel_propose_display_mode()
		// enforces the live clock limit while HDMI is connected. Without an
		// internal panel, keep static filtering so refused modes are omitted.
		check_display_mode_hook modeFilter = NULL;
		if (max_port_pixel_clock() != 0
			&& (!has_hotpluggable_port() || !has_internal_panel())) {
			modeFilter = limit_modes_for_ports;
		}

		gInfo->mode_list_area = create_display_modes("intel extreme modes",
			gInfo->has_edid ? &gInfo->edid_info : NULL, scaledModes,
			scaledModeCount, supportedSpaces, colorSpaceCount,
			modeFilter, &list, &count);
	}

	if (gInfo->mode_list_area < B_OK)
		return gInfo->mode_list_area;

	count = list_panel_refresh(list, count);

	if (combine_capable()) {
		// Offer every mode a second time with both screens side by side (same timing on both).
		// shortcut: the list is built from the first screen's EDID only, like clone mode
		size_t size = (2 * count * sizeof(display_mode) + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1);
		display_mode* combined;
		area_id area = create_area("intel extreme modes", (void**)&combined, B_ANY_ADDRESS,
			size, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
		if (area >= B_OK) {
			memcpy(combined, list, count * sizeof(display_mode));
			for (uint32 i = 0; i < count; i++) {
				combined[count + i] = list[i];
				combined[count + i].virtual_width = 2 * list[i].timing.h_display;
				combined[count + i].flags |= B_SCROLL;
			}
			delete_area(gInfo->mode_list_area);
			gInfo->mode_list_area = area;
			list = combined;
			TRACE("%s: added %" B_PRIu32 " combine modes\n", __func__, count);
			count *= 2;
		} else
			ERROR("%s: no memory for the combine modes\n", __func__);
	}

	gInfo->mode_list = list;
	gInfo->shared_info->mode_list_area = gInfo->mode_list_area;
	gInfo->shared_info->mode_count = count;

	return B_OK;
}


void
wait_for_vblank(void)
{
	acquire_sem_etc(gInfo->shared_info->vblank_sem, 1, B_RELATIVE_TIMEOUT,
		21000);
		// With the output turned off via DPMS, we might not get any interrupts
		// anymore that's why we don't wait forever for it. At 50Hz, we're sure
		// to get a vblank in at most 20ms, so there is no need to wait longer
		// than that.
}


//	#pragma mark -


uint32
intel_accelerant_mode_count(void)
{
	CALLED();
	return gInfo->shared_info->mode_count;
}


status_t
intel_get_mode_list(display_mode* modeList)
{
	CALLED();
	memcpy(modeList, gInfo->mode_list,
		gInfo->shared_info->mode_count * sizeof(display_mode));
	return B_OK;
}


/*!	The Screen preferences' multi-monitor settings tunnel (preferences/screen/multimon.cpp),
	as in the nvidia accelerant. Returns false if this is a normal mode proposal.
*/
static bool
handle_multimon_tunnel(display_mode* target, const display_mode* low,
	const display_mode* high, status_t& result)
{
	// TestMultiMonSupport(): only answered with two screens, which shows the combine options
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
		|| low->timing.pixel_clock != 'TKTK' || high->timing.pixel_clock != 'KTKT')
		return false;

	result = B_ERROR;
	if (!combine_capable() || target->h_display_start != ms_swap)
		return true;
		// ms_use_laptop_panel and ms_tv_standard make no sense here

	switch (target->v_display_start) {
		case 0:
			target->timing.flags = gInfo->swap_heads ? 1 : 0;
			result = B_OK;
			break;
		case 1:
		{
			gInfo->swap_heads = target->timing.flags != 0;
			TRACE("%s: swap displays: %d\n", __func__, gInfo->swap_heads);
			// only which half each pipe scans changes; the mode and frame buffer stay
			Autolock locker(gInfo->shared_info->accelerant_lock);
			set_frame_buffer_base();
			result = B_OK;
			break;
		}
	}
	return true;
}


status_t
intel_propose_display_mode(display_mode* target, const display_mode* low,
	const display_mode* high)
{
	CALLED();

	status_t tunnelResult;
	if (handle_multimon_tunnel(target, low, high, tunnelResult))
		return tunnelResult;

	// Refresh connection state and EDID for live clock/mode validation
	// without tearing down display hardware during a query; unplugged port
	// teardown happens in intel_set_display_mode().
	refresh_hotplug_ports(false);

	display_mode mode = *target;

	if (sanitize_display_mode(*target)) {
		TRACE("Video mode was adjusted by sanitize_display_mode\n");
		TRACE("Initial mode: Hd %d Hs %d He %d Ht %d Vd %d Vs %d Ve %d Vt %d\n",
			mode.timing.h_display, mode.timing.h_sync_start,
			mode.timing.h_sync_end, mode.timing.h_total,
			mode.timing.v_display, mode.timing.v_sync_start,
			mode.timing.v_sync_end, mode.timing.v_total);
		TRACE("Sanitized: Hd %d Hs %d He %d Ht %d Vd %d Vs %d Ve %d Vt %d\n",
			target->timing.h_display, target->timing.h_sync_start,
			target->timing.h_sync_end, target->timing.h_total,
			target->timing.v_display, target->timing.v_sync_start,
			target->timing.v_sync_end, target->timing.v_total);
	}
	// (most) modeflags are outputs from us (the driver). So we should
	// set them depending on the mode and the current hardware config
	target->flags |= B_SCROLL;

	if (gInfo->shared_info->device_type.InGroup(INTEL_GROUP_ALD)
		&& target->virtual_width == 2 * target->timing.h_display && !is_combine_mode(*target)) {
		TRACE("%s: combine mode needs screens on pipes A and B\n", __func__);
		return B_BAD_VALUE;
	}
	if (target->virtual_height == 2 * target->timing.v_display
		&& target->virtual_width == target->timing.h_display && combine_capable()) {
		TRACE("%s: vertical combine is not supported\n", __func__);
		return B_BAD_VALUE;
	}

	// e.g. a DP++ adaptor's TMDS clock limit or a DP link's bandwidth
	uint32 maxPixelClock = max_port_pixel_clock();
	if (maxPixelClock != 0 && target->timing.pixel_clock > maxPixelClock) {
		TRACE("%s: pixel clock %" B_PRIu32 " kHz above the port limit of %" B_PRIu32 " kHz\n",
			__func__, target->timing.pixel_clock, maxPixelClock);
		return B_BAD_VALUE;
	}

	// e.g. a TMDS clock the combo PHY's PLL has no dividers for
	if (!ports_support_pixel_clock(target->timing.pixel_clock)) {
		TRACE("%s: no PLL setting for a pixel clock of %" B_PRIu32 " kHz\n", __func__,
			target->timing.pixel_clock);
		return B_BAD_VALUE;
	}

	return is_display_mode_within_bounds(*target, *low, *high)
		? B_OK : B_BAD_VALUE;
}


status_t
intel_set_display_mode(display_mode* mode)
{
	if (mode == NULL)
		return B_BAD_VALUE;

	TRACE("%s(%" B_PRIu16 "x%" B_PRIu16 ", virtual: %" B_PRIu16 "x%" B_PRIu16 ")\n", __func__,
		mode->timing.h_display, mode->timing.v_display, mode->virtual_width, mode->virtual_height);

	display_mode target = *mode;

	if (intel_propose_display_mode(&target, &target, &target) != B_OK)
		return B_BAD_VALUE;

	uint32 colorMode, bytesPerRow, bitsPerPixel;
	get_color_space_format(target, colorMode, bytesPerRow, bitsPerPixel);

	// TODO: do not go further if the mode is identical to the current one.
	// This would avoid the screen being off when switching workspaces when they
	// have the same resolution.

	intel_shared_info &sharedInfo = *gInfo->shared_info;
	Autolock locker(sharedInfo.accelerant_lock);

	refresh_hotplug_ports_locked(true);

	// First register dump
	//dump_registers();

	// TODO: This may not be neccesary
	set_display_power_mode(B_DPMS_OFF);

	// free old and allocate new frame buffer in graphics memory

	intel_free_memory(sharedInfo.frame_buffer);

	addr_t base;
	if (intel_allocate_memory(bytesPerRow * target.virtual_height, 0,
			base) < B_OK) {
		// oh, how did that happen? Unfortunately, there is no really good way
		// back. Try to restore a framebuffer for the previous mode, at least.
		if (intel_allocate_memory(sharedInfo.current_mode.virtual_height
				* sharedInfo.bytes_per_row, 0, base) == B_OK) {
			sharedInfo.frame_buffer = base;
			sharedInfo.frame_buffer_offset = base
				- (addr_t)sharedInfo.graphics_memory;
			set_frame_buffer_base();
		}

		ERROR("%s: Failed to allocate framebuffer !\n", __func__);
		return B_NO_MEMORY;
	}

	// clear frame buffer before using it
	memset((uint8*)base, 0, bytesPerRow * target.virtual_height);
	sharedInfo.frame_buffer = base;
	sharedInfo.frame_buffer_offset = base - (addr_t)sharedInfo.graphics_memory;

#if 0
	if ((gInfo->head_mode & HEAD_MODE_TESTING) != 0) {
		// 1. Enable panel power as needed to retrieve panel configuration
		// (use AUX VDD enable bit)
			// skip, did detection already, might need that before that though

		// 2. Enable PCH clock reference source and PCH SSC modulator,
		// wait for warmup (Can be done anytime before enabling port)
			// skip, most certainly already set up by bios to use other ports,
			// will need for coldstart though

		// 3. If enabling CPU embedded DisplayPort A: (Can be done anytime
		// before enabling CPU pipe or port)
		//	a.	Enable PCH 120MHz clock source output to CPU, wait for DMI
		//		latency
		//	b.	Configure and enable CPU DisplayPort PLL in the DisplayPort A
		//		register, wait for warmup
			// skip, not doing eDP right now, should go into
			// EmbeddedDisplayPort class though

		// 4. If enabling port on PCH: (Must be done before enabling CPU pipe
		// or FDI)
		//	a.	Enable PCH FDI Receiver PLL, wait for warmup plus DMI latency
		//	b.	Switch from Rawclk to PCDclk in FDI Receiver (FDI A OR FDI B)
		//	c.	[DevSNB] Enable CPU FDI Transmitter PLL, wait for warmup
		//	d.	[DevILK] CPU FDI PLL is always on and does not need to be
		//		enabled
		FDILink* link = pipe->FDILink();
		if (link != NULL) {
			link->Receiver().EnablePLL();
			link->Receiver().SwitchClock(true);
			link->Transmitter().EnablePLL();
		}

		// 5. Enable CPU panel fitter if needed for hires, required for VGA
		// (Can be done anytime before enabling CPU pipe)
		PanelFitter* fitter = pipe->PanelFitter();
		if (fitter != NULL)
			fitter->Enable(mode);

		// 6. Configure CPU pipe timings, M/N/TU, and other pipe settings
		// (Can be done anytime before enabling CPU pipe)
		pll_divisors divisors;
		compute_pll_divisors(target, divisors, false);
		pipe->ConfigureTimings(divisors);

		// 7. Enable CPU pipe
		pipe->Enable();

8. Configure and enable CPU planes (VGA or hires)
9. If enabling port on PCH:
		//	a.   Program PCH FDI Receiver TU size same as Transmitter TU size for TU error checking
		//	b.   Train FDI
		//		i. Set pre-emphasis and voltage (iterate if training steps fail)
                    ii. Enable CPU FDI Transmitter and PCH FDI Receiver with Training Pattern 1 enabled.
                   iii. Wait for FDI training pattern 1 time
                   iv. Read PCH FDI Receiver ISR ([DevIBX-B+] IIR) for bit lock in bit 8 (retry at least once if no lock)
                    v. Enable training pattern 2 on CPU FDI Transmitter and PCH FDI Receiver
                   vi.  Wait for FDI training pattern 2 time
                  vii. Read PCH FDI Receiver ISR ([DevIBX-B+] IIR) for symbol lock in bit 9 (retry at least once if no
                        lock)
                  viii. Enable normal pixel output on CPU FDI Transmitter and PCH FDI Receiver
                   ix.  Wait for FDI idle pattern time for link to become active
         c.   Configure and enable PCH DPLL, wait for PCH DPLL warmup (Can be done anytime before enabling
              PCH transcoder)
         d.   [DevCPT] Configure DPLL SEL to set the DPLL to transcoder mapping and enable DPLL to the
              transcoder.
         e.   [DevCPT] Configure DPLL_CTL DPLL_HDMI_multipler.
         f.   Configure PCH transcoder timings, M/N/TU, and other transcoder settings (should match CPU settings).
         g.   [DevCPT] Configure and enable Transcoder DisplayPort Control if DisplayPort will be used
         h.   Enable PCH transcoder
10. Enable ports (DisplayPort must enable in training pattern 1)
11. Enable panel power through panel power sequencing
12. Wait for panel power sequencing to reach enabled steady state
13. Disable panel power override
14. If DisplayPort, complete link training
15. Enable panel backlight
	}
#endif

	// make sure VGA display is disabled
	write32(INTEL_VGA_DISPLAY_CONTROL, VGA_DISPLAY_DISABLED);
	read32(INTEL_VGA_DISPLAY_CONTROL);

	// Go over each port and set the display mode
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (gInfo->ports[i] == NULL || !gInfo->ports[i]->IsConnected())
			continue;

		status_t status = gInfo->ports[i]->SetDisplayMode(&target, colorMode);
		if (status != B_OK)
			ERROR("%s: Unable to set display mode!\n", __func__);
	}

	// A panel that scales the mode runs at its own timing: report the refresh
	// rate it really has, also to the caller (app_server keeps this mode).
	// The whole timing goes back: intel_propose_display_mode() may have
	// changed the totals the pixel clock was computed for.
	Port* panel = only_internal_panel();
	if (panel != NULL) {
		use_panel_refresh(panel, target);
		mode->timing = target.timing;
	}

	// Valleyview: the panel has pipe A without a port of its own; it shows
	// nothing while a monitor runs on another pipe. Its backlight stays on:
	// a duty cycle of 0 outlives a crash and a warm restart.
	if (sharedInfo.device_type.InGroup(INTEL_GROUP_VLV) && gInfo->port_count > 0
		&& port_on_pipe(INTEL_PIPE_A) == NULL) {
		gInfo->pipes[0]->Enable(false);
	}

	TRACE("%s: Port configuration completed successfully!\n", __func__);

	// We set the same color mode across all pipes, and make them linear
	program_pipe_color_modes(colorMode);

	// TODO: This may not be neccesary (see DPMS OFF at top)
	set_display_power_mode(sharedInfo.dpms_mode);

	// Changing bytes per row seems to be ignored if the plane/pipe is turned
	// off

	// Always set both pipes, just in case
	// TODO rework this when we get multiple head support with different
	// resolutions
	if (sharedInfo.device_type.InFamily(INTEL_FAMILY_LAKE)) {
		TRACE("%s: LAKE family, writing A=0x%" B_PRIx32 " (addr 0x%" B_PRIx32
			") B=0x%" B_PRIx32 " (addr 0x%" B_PRIx32 ")\n", __func__,
			bytesPerRow >> 6, (uint32)INTEL_DISPLAY_A_BYTES_PER_ROW,
			bytesPerRow >> 6, (uint32)INTEL_DISPLAY_B_BYTES_PER_ROW);
		write32(INTEL_DISPLAY_A_BYTES_PER_ROW, bytesPerRow >> 6);
		write32(INTEL_DISPLAY_B_BYTES_PER_ROW, bytesPerRow >> 6);
	} else {
		TRACE("%s: non-LAKE, writing A=0x%" B_PRIx32 " (addr 0x%" B_PRIx32
			") B=0x%" B_PRIx32 " (addr 0x%" B_PRIx32 ")\n", __func__,
			bytesPerRow, (uint32)INTEL_DISPLAY_A_BYTES_PER_ROW,
			bytesPerRow, (uint32)INTEL_DISPLAY_B_BYTES_PER_ROW);
		write32(INTEL_DISPLAY_A_BYTES_PER_ROW, bytesPerRow);
		write32(INTEL_DISPLAY_B_BYTES_PER_ROW, bytesPerRow);
		TRACE("%s: read back A=0x%" B_PRIx32 " B=0x%" B_PRIx32 "\n",
			__func__, read32(INTEL_DISPLAY_A_BYTES_PER_ROW),
			read32(INTEL_DISPLAY_B_BYTES_PER_ROW));
	}

	// update shared info
	sharedInfo.current_mode = target;
	sharedInfo.bytes_per_row = bytesPerRow;
	sharedInfo.bits_per_pixel = bitsPerPixel;

	set_frame_buffer_base();
		// triggers writing back double-buffered registers
		// which is INTEL_DISPLAY_X_BYTES_PER_ROW only apparantly

	if (sharedInfo.device_type.InGroup(INTEL_GROUP_VLV))
		vlv_update_cursor_b();

	// Second register dump
	//dump_registers();

	return B_OK;
}


status_t
intel_get_display_mode(display_mode* _currentMode)
{
	CALLED();

	*_currentMode = gInfo->shared_info->current_mode;

	// This seems unreliable. We should always know the current_mode
	//retrieve_current_mode(*_currentMode, INTEL_DISPLAY_A_PLL);
	return B_OK;
}


static void
get_edid_preferred_size(const edid1_info& edid, uint16& width, uint16& height)
{
	width = 0;
	height = 0;
	for (uint32 i = 0; i < EDID1_NUM_DETAILED_MONITOR_DESC; i++) {
		if (edid.detailed_monitor[i].monitor_desc_type
				!= EDID1_IS_DETAILED_TIMING) {
			continue;
		}
		const edid1_detailed_timing& t
			= edid.detailed_monitor[i].data.detailed_timing;
		if (t.h_active >= 640 && t.v_active >= 350) {
			width = t.h_active;
			height = t.v_active;
			return;
		}
	}
}


status_t
intel_get_preferred_mode(display_mode* preferredMode)
{
	TRACE("%s\n", __func__);
	if (preferredMode == NULL)
		return B_BAD_VALUE;

	if (has_hotpluggable_port() && gInfo->mode_list != NULL
		&& gInfo->shared_info->mode_count > 0) {
		refresh_hotplug_ports(false);

		uint16 panelWidth = 0;
		uint16 panelHeight = 0;
		Port* internalPanel = NULL;
		for (uint32 i = 0; i < gInfo->port_count; i++) {
			if (gInfo->ports[i] != NULL && gInfo->ports[i]->IsInternalPanel()
				&& is_port_connected(gInfo->ports[i])) {
				internalPanel = gInfo->ports[i];
				break;
			}
		}
		if (internalPanel != NULL) {
			edid1_info panelEdid;
			if (internalPanel->GetEDID(&panelEdid) == B_OK)
				get_edid_preferred_size(panelEdid, panelWidth, panelHeight);
			else if (gInfo->has_edid) {
				get_edid_preferred_size(gInfo->edid_info, panelWidth,
					panelHeight);
			}
			if ((panelWidth == 0 || panelHeight == 0)
				&& gInfo->shared_info->got_vbt) {
				panelWidth = gInfo->shared_info->panel_timing.h_display;
				panelHeight = gInfo->shared_info->panel_timing.v_display;
			}
		}

		uint32 targetSpace = gInfo->shared_info->current_mode.space;
		if (targetSpace == 0)
			targetSpace = B_RGB32;
		uint32 maxClock = max_port_pixel_clock();

		bool externalConnected = false;
		uint16 extMaxWidth = 0;
		uint16 extMaxHeight = 0;
		for (uint32 i = 0; i < gInfo->port_count; i++) {
			Port* port = gInfo->ports[i];
			if (port == NULL || !port->KeepWhenDisconnected()
				|| !port->IsConnected()) {
				continue;
			}
			externalConnected = true;

			// Prefer the external monitor's own native EDID detailed timing
			// when it fits the HDMI clock limit and internal panel bounds.
			edid1_info extEdid;
			if (port->GetEDID(&extEdid) == B_OK) {
				uint16 portMaxW = 0;
				uint16 portMaxH = 0;
				for (uint32 j = 0; j < EDID1_NUM_DETAILED_MONITOR_DESC; j++) {
					if (extEdid.detailed_monitor[j].monitor_desc_type
							!= EDID1_IS_DETAILED_TIMING) {
						continue;
					}
					const edid1_detailed_timing& t
						= extEdid.detailed_monitor[j].data.detailed_timing;
					if (t.h_active > portMaxW)
						portMaxW = t.h_active;
					if (t.v_active > portMaxH)
						portMaxH = t.v_active;

					display_mode candidate;
					if (!hsw_mode_from_edid_timing(&t, targetSpace, &candidate))
						continue;
					if (maxClock != 0 && candidate.timing.pixel_clock > maxClock)
						continue;
					if (!ports_support_pixel_clock(candidate.timing.pixel_clock))
						continue;
					if (panelWidth != 0 && candidate.timing.h_display > panelWidth)
						continue;
					if (panelHeight != 0 && candidate.timing.v_display > panelHeight)
						continue;
					*preferredMode = candidate;
					return B_OK;
				}
				if (portMaxW != 0 && (extMaxWidth == 0 || portMaxW < extMaxWidth))
					extMaxWidth = portMaxW;
				if (portMaxH != 0 && (extMaxHeight == 0 || portMaxH < extMaxHeight))
					extMaxHeight = portMaxH;
			}
		}

		if (externalConnected || panelWidth != 0) {
			uint16 targetWidth = externalConnected ? 1920 : panelWidth;
			uint16 targetHeight = externalConnected ? 1080 : panelHeight;

			display_mode selected;
			if (hsw_select_preferred_mode(gInfo->mode_list,
					gInfo->shared_info->mode_count, targetSpace,
					maxClock, extMaxWidth, extMaxHeight,
					targetWidth, targetHeight, &selected)
				&& ports_support_pixel_clock(selected.timing.pixel_clock)) {
				*preferredMode = selected;
				return B_OK;
			}
		}
	}

	display_mode mode;

	if (gInfo->has_edid || !gInfo->shared_info->got_vbt
			|| !gInfo->shared_info->device_type.IsMobile()) {
		return B_ERROR;
	}

	mode.timing = gInfo->shared_info->panel_timing;
	mode.space = B_RGB32;
	mode.virtual_width = mode.timing.h_display;
	mode.virtual_height = mode.timing.v_display;
	mode.h_display_start = 0;
	mode.v_display_start = 0;
	mode.flags = 0;
	memcpy(preferredMode, &mode, sizeof(mode));
	return B_OK;
}


status_t
intel_get_edid_info(void* info, size_t size, uint32* _version)
{
	if (info == NULL || _version == NULL)
		return B_BAD_VALUE;
	if (size < sizeof(struct edid1_info))
		return B_BUFFER_OVERFLOW;

	if (has_hotpluggable_port()) {
		refresh_hotplug_ports(false);
		for (uint32 i = 0; i < gInfo->port_count; i++) {
			Port* port = gInfo->ports[i];
			if (port == NULL || !port->KeepWhenDisconnected()
				|| !port->IsConnected()) {
				continue;
			}
			edid1_info extEdid;
			if (port->GetEDID(&extEdid) == B_OK) {
				memcpy(info, &extEdid, sizeof(struct edid1_info));
				*_version = EDID_VERSION_1;
				return B_OK;
			}
		}
	}

	if (!gInfo->has_edid)
		return B_ERROR;

	memcpy(info, &gInfo->edid_info, sizeof(struct edid1_info));
	*_version = EDID_VERSION_1;
	return B_OK;
}


// Get the backlight registers. We need the backlight frequency (we never write it, but we ned to
// know it's value as the duty cycle/brihtness level is proportional to it), and the duty cycle
// register (read to get the current backlight value, written to set it). On older generations,
// the two values are in the same register (16 bits each), on newer ones there are two separate
// registers.
static int32_t
intel_get_backlight_register(bool period)
{
	if (gInfo->shared_info->pch_info >= INTEL_PCH_CNP) {
		if (period)
			return PCH_SOUTH_BLC_PWM_PERIOD;
		else
			return PCH_SOUTH_BLC_PWM_DUTY_CYCLE;
	} else if (gInfo->shared_info->pch_info >= INTEL_PCH_LPT)
		return BLC_PWM_PCH_CTL2;

	if (gInfo->shared_info->pch_info == INTEL_PCH_NONE)
		return MCH_BLC_PWM_CTL;

	// FIXME this mixup of south and north registers seems very strange; it should either be
	// a single register with both period and duty in it, or two separate registers.
	if (period)
		return PCH_SOUTH_BLC_PWM_PERIOD;
	else
		return PCH_BLC_PWM_CTL;
}


static const bigtime_t kMonitorCommandInterval = 50000;
	// DDC/CI: what a monitor needs between two commands
static const bigtime_t kMonitorBrightnessLifetime = 2000000;
	// how long the monitor's answer, or its silence, is taken for granted

static i2c_bus sMonitorBus;
static status_t sMonitorBusStatus = B_NO_INIT;
static bigtime_t sMonitorCommandTime = 0;
static status_t sMonitorBrightnessStatus = B_NO_INIT;
static bigtime_t sMonitorBrightnessTime = 0;
static uint16 sMonitorBrightness = 0;
static uint16 sMonitorMaxBrightness = 0;


/*!	Without a built-in panel, the brightness is the monitor's own, set over DDC/CI.
	Sets up the channel to the first monitor that can have one.
*/
static status_t
init_monitor_bus()
{
	for (uint32 i = 0; i < gInfo->port_count; i++) {
		if (gInfo->ports[i] != NULL && gInfo->ports[i]->IsInternalPanel())
			return B_UNSUPPORTED;
	}

	for (uint32 i = 0; i < gInfo->port_count; i++) {
		Port* port = gInfo->ports[i];
		// only the DDC pins of a TMDS sink (HDMI, DVI): DDC/CI over a DisplayPort AUX
		// channel is untested
		if (port == NULL || (port->Type() != INTEL_PORT_TYPE_DVI
				&& port->Type() != INTEL_PORT_TYPE_HDMI)) {
			continue;
		}
		if (port->SetupI2c(&sMonitorBus) == B_OK && sMonitorBus.send_receive == NULL)
			return B_OK;
	}
	return B_UNSUPPORTED;
}


static void
wait_for_monitor()
{
	bigtime_t wait = sMonitorCommandTime + kMonitorCommandInterval - system_time();
	if (wait > 0)
		snooze(wait);
}


/*!	Asks the monitor for its brightness, unless its last answer is recent.
	The caller holds the accelerant lock.
*/
static status_t
update_monitor_brightness()
{
	if (sMonitorBusStatus == B_NO_INIT)
		sMonitorBusStatus = init_monitor_bus();
	if (sMonitorBusStatus != B_OK)
		return sMonitorBusStatus;

	if (sMonitorBrightnessStatus != B_NO_INIT
		&& system_time() - sMonitorBrightnessTime < kMonitorBrightnessLifetime) {
		return sMonitorBrightnessStatus;
	}

	uint16 value = 0;
	uint16 maximum = 0;
	wait_for_monitor();
	status_t status = ddc2_get_vcp_feature(&sMonitorBus, DDC_VCP_LUMINANCE, &value, &maximum);
	sMonitorCommandTime = system_time();
	if (status == B_OK && maximum == 0)
		status = B_BAD_DATA;

	if (status == B_OK) {
		sMonitorBrightness = std::min(value, maximum);
		sMonitorMaxBrightness = maximum;
	} else if (sMonitorBrightnessStatus == B_OK) {
		// a monitor that has answered keeps the brightness, at its last known value
		status = B_OK;
	}
	if (status != sMonitorBrightnessStatus) {
		if (status == B_OK) {
			TRACE("%s: the monitor's brightness is %u of %u (DDC/CI)\n", __func__, value,
				maximum);
		} else {
			TRACE("%s: the monitor gives no brightness over DDC/CI: %s\n", __func__,
				strerror(status));
		}
	}
	sMonitorBrightnessStatus = status;
	sMonitorBrightnessTime = system_time();
	return status;
}


//! The caller holds the accelerant lock, and update_monitor_brightness() succeeded.
static status_t
set_monitor_brightness(float brightness)
{
	uint16 value = (uint16)(brightness * sMonitorMaxBrightness + 0.5f);
	if (value == sMonitorBrightness)
		return B_OK;

	wait_for_monitor();
	status_t status = ddc2_set_vcp_feature(&sMonitorBus, DDC_VCP_LUMINANCE, value);
	sMonitorCommandTime = system_time();
	if (status != B_OK)
		return status;

	sMonitorBrightness = value;
	sMonitorBrightnessTime = sMonitorCommandTime;
	return B_OK;
}


// On Lynx Point (Haswell) PCH, firmware such as Apple EFI may leave backlight
// PWM driven by the CPU registers with BLM_PCH_OVERRIDE_ENABLE cleared, in
// which case writes to BLC_PWM_PCH_CTL2 are ignored by the hardware. Hand off
// the current CPU duty cycle to the PCH override register and disable the CPU
// PWM enable bit so native PCH backlight control takes effect.
static void
intel_lpt_ensure_pch_override()
{
	if (gInfo->shared_info->pch_info != INTEL_PCH_LPT)
		return;

	uint32 pchCtl1 = read32(BLC_PWM_PCH_CTL1);
	uint32 cpuCtl2 = read32(PCH_BLC_PWM_CTL2);
	if ((pchCtl1 & BLM_PCH_PWM_ENABLE) != 0
		&& (pchCtl1 & BLM_PCH_OVERRIDE_ENABLE) == 0
		&& (cpuCtl2 & BLM_CPU_PWM_ENABLE) != 0) {
		uint32 pchCtl2 = read32(BLC_PWM_PCH_CTL2);
		uint32 pchPeriod = pchCtl2 >> 16;
		if (pchPeriod == 0)
			return;
		uint32 cpuDuty = read32(PCH_BLC_PWM_CTL) & 0xffff;
		if (cpuDuty > pchPeriod)
			cpuDuty = pchPeriod;
		TRACE("LPT backlight in CPU mode (pchCtl1=%#" B_PRIx32
			", pchCtl2=%#" B_PRIx32 ", cpuCtl2=%#" B_PRIx32
			", cpuDuty=%#" B_PRIx32 "), switching to PCH override\n",
			pchCtl1, pchCtl2, cpuCtl2, cpuDuty);
		write32(BLC_PWM_PCH_CTL2, (pchCtl2 & 0xffff0000) | cpuDuty);
		write32(BLC_PWM_PCH_CTL1, pchCtl1 | BLM_PCH_OVERRIDE_ENABLE);
		write32(PCH_BLC_PWM_CTL2, cpuCtl2 & ~BLM_CPU_PWM_ENABLE);
	}
}


status_t
intel_set_brightness(float brightness)
{
	CALLED();

	if (brightness < 0 || brightness > 1)
		return B_BAD_VALUE;

	{
		Autolock locker(gInfo->shared_info->accelerant_lock);
		if (update_monitor_brightness() == B_OK)
			return set_monitor_brightness(brightness);
	}

	intel_lpt_ensure_pch_override();

	// The "duty cycle" is a proportion of the period (0 = backlight off,
	// period = maximum brightness).
	// Additionally we don't want it to be completely 0 here, because then
	// it becomes hard to turn the display on again (at least until we get
	// working ACPI keyboard shortcuts for this). So always keep the backlight
	// at least a little bit on for now.

	if (gInfo->shared_info->pch_info >= INTEL_PCH_CNP) {
		uint32_t period = read32(intel_get_backlight_register(true));
		if (period == 0)
			return B_UNSUPPORTED;

		uint32_t duty = (uint32_t)(period * brightness);
		duty = std::max(duty, (uint32_t)gInfo->shared_info->min_brightness);

		write32(intel_get_backlight_register(false), duty);
	} else if (gInfo->shared_info->pch_info >= INTEL_PCH_LPT) {
		uint32_t period = read32(intel_get_backlight_register(true)) >> 16;
		if (period == 0)
			return B_UNSUPPORTED;

		uint32_t duty = (uint32_t)(period * brightness) & 0xffff;
		duty = std::max(duty, (uint32_t)gInfo->shared_info->min_brightness);

		write32(intel_get_backlight_register(false), duty | (period << 16));
	} else {
		// On older devices there is a single register with both period and duty cycle
		uint32 tmp = read32(intel_get_backlight_register(true));
		bool legacyMode = false;
		if (gInfo->shared_info->device_type.Generation() == 2
			|| gInfo->shared_info->device_type.IsModel(INTEL_MODEL_915M)
			|| gInfo->shared_info->device_type.IsModel(INTEL_MODEL_945M)) {
			legacyMode = (tmp & BLM_LEGACY_MODE) != 0;
		}

		uint32_t period = tmp >> 16;

		uint32_t mask = 0xffff;
		uint32_t shift = 0;
		if (gInfo->shared_info->device_type.Generation() < 4) {
			// The low bit must be masked out because
			// it is apparently used for something else on some Atom machines (no
			// reference to that in the documentation that I know of).
			mask = 0xfffe;
			shift = 1;
			period = tmp >> 17;
		}
		if (legacyMode)
			period *= 0xfe;
		uint32_t duty = (uint32_t)(period * brightness);
		if (legacyMode) {
			uint8 lpc = duty / 0xff + 1;
			duty /= lpc;

			// set pci config reg with lpc
			intel_brightness_legacy brightnessLegacy;
			brightnessLegacy.magic = INTEL_PRIVATE_DATA_MAGIC;
			brightnessLegacy.lpc = lpc;
			ioctl(gInfo->device, INTEL_SET_BRIGHTNESS_LEGACY, &brightnessLegacy,
				sizeof(brightnessLegacy));
		}

		duty = std::max(duty, (uint32_t)gInfo->shared_info->min_brightness);
		duty <<= shift;

		write32(intel_get_backlight_register(false), (duty & mask) | (tmp & ~mask));
	}

	return B_OK;
}


status_t
intel_get_brightness(float* brightness)
{
	CALLED();

	if (brightness == NULL)
		return B_BAD_VALUE;

	{
		Autolock locker(gInfo->shared_info->accelerant_lock);
		if (update_monitor_brightness() == B_OK) {
			*brightness = (float)sMonitorBrightness / sMonitorMaxBrightness;
			return B_OK;
		}
	}

	intel_lpt_ensure_pch_override();

	uint32_t duty;
	uint32_t period;

	if (gInfo->shared_info->pch_info >= INTEL_PCH_CNP) {
		period = read32(intel_get_backlight_register(true));
		duty = read32(intel_get_backlight_register(false));
	} else {
		uint32 tmp = read32(intel_get_backlight_register(true));
		bool legacyMode = false;
		if (gInfo->shared_info->device_type.Generation() == 2
			|| gInfo->shared_info->device_type.IsModel(INTEL_MODEL_915M)
			|| gInfo->shared_info->device_type.IsModel(INTEL_MODEL_945M)) {
			legacyMode = (tmp & BLM_LEGACY_MODE) != 0;
		}
		period = tmp >> 16;
		duty = read32(intel_get_backlight_register(false)) & 0xffff;
		if (legacyMode) {
			period *= 0xff;

			// get lpc from pci config reg
			intel_brightness_legacy brightnessLegacy;
			brightnessLegacy.magic = INTEL_PRIVATE_DATA_MAGIC;
			ioctl(gInfo->device, INTEL_GET_BRIGHTNESS_LEGACY, &brightnessLegacy,
				sizeof(brightnessLegacy));
			duty *= brightnessLegacy.lpc;
		}
		if (gInfo->shared_info->device_type.Generation() < 4) {
			period >>= 1;
			duty >>= 1;
		}
	}
	if (period == 0)
		return B_UNSUPPORTED;

	*brightness = (float)duty / period;

	return B_OK;
}


status_t
intel_get_frame_buffer_config(frame_buffer_config* config)
{
	CALLED();

	uint32 offset = gInfo->shared_info->frame_buffer_offset;

	config->frame_buffer = gInfo->shared_info->graphics_memory + offset;
	config->frame_buffer_dma
		= (uint8*)gInfo->shared_info->physical_graphics_memory + offset;
	config->bytes_per_row = gInfo->shared_info->bytes_per_row;

	return B_OK;
}


status_t
intel_get_pixel_clock_limits(display_mode* mode, uint32* _low, uint32* _high)
{
	CALLED();

	if (_low != NULL) {
		// lower limit of about 48Hz vertical refresh
		uint32 totalClocks = (uint32)mode->timing.h_total
			* (uint32)mode->timing.v_total;
		uint32 low = (totalClocks * 48L) / 1000L;
		if (low < gInfo->shared_info->pll_info.min_frequency)
			low = gInfo->shared_info->pll_info.min_frequency;
		else if (low > gInfo->shared_info->pll_info.max_frequency)
			return B_ERROR;

		*_low = low;
	}

	if (_high != NULL)
		*_high = gInfo->shared_info->pll_info.max_frequency;

	return B_OK;
}


status_t
intel_move_display(uint16 horizontalStart, uint16 verticalStart)
{
	intel_shared_info &sharedInfo = *gInfo->shared_info;
	Autolock locker(sharedInfo.accelerant_lock);

	display_mode &mode = sharedInfo.current_mode;
	const uint32 width = is_combine_mode(mode) ? 2 * mode.timing.h_display
		: mode.timing.h_display;

	if (horizontalStart + width > mode.virtual_width
		|| verticalStart + mode.timing.v_display > mode.virtual_height)
		return B_BAD_VALUE;

	mode.h_display_start = horizontalStart;
	mode.v_display_start = verticalStart;

	set_frame_buffer_base();

	return B_OK;
}


status_t
intel_get_timing_constraints(display_timing_constraints* constraints)
{
	CALLED();
	return B_ERROR;
}


void
intel_set_indexed_colors(uint count, uint8 first, uint8* colors, uint32 flags)
{
	TRACE("%s(colors = %p, first = %u)\n", __func__, colors, first);

	if (colors == NULL)
		return;

	Autolock locker(gInfo->shared_info->accelerant_lock);

	for (; count-- > 0; first++) {
		uint32 color = colors[0] << 16 | colors[1] << 8 | colors[2];
		colors += 3;

		write32(INTEL_DISPLAY_A_PALETTE + first * sizeof(uint32), color);
		write32(INTEL_DISPLAY_B_PALETTE + first * sizeof(uint32), color);
	}
}
