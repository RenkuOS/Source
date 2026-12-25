/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INTEL_XE_H
#define INTEL_XE_H


/*!	Interface between the intel_xe kernel driver and intel_xe.accelerant,
	which keep the mode and the scanout the firmware left running instead of
	setting a mode.

	The kernel driver owns all hardware access. The accelerant never maps
	registers; it reads the state the driver captured into the shared info
	area and asks the driver to take over the scanout or set the backlight.
*/


#include <Accelerant.h>
#include <Drivers.h>


#define INTEL_XE_ACCELERANT_NAME	"intel_xe.accelerant"
#define INTEL_XE_ABI_VERSION		6

//! One-shot arm file: without it the driver publishes no device.
#define INTEL_XE_ARM_FILE			"/boot/home/config/settings/intel_xe_arm"
//! The arm file is renamed to this on the first open of a boot.
#define INTEL_XE_ARM_FILE_USED		"/boot/home/config/settings/intel_xe_arm.used"
//! Arm file contents (first word) selecting the scanout mode: "own" (our
//! buffer in a GGTT range claimed by policy, falling back to adopt),
//! "takeover", or "auto" (take over if a free GGTT range can be identified
//! by its contents, adopt otherwise). Anything else, including an empty
//! file, means "adopt", so our own scanout only runs when it is asked for.
#define INTEL_XE_ARM_ADOPT			"adopt"
#define INTEL_XE_ARM_TAKEOVER		"takeover"
#define INTEL_XE_ARM_AUTO			"auto"
#define INTEL_XE_ARM_OWN			"own"

//! How the frame buffer is provided.
enum {
	//! Our own buffer in stolen memory; PLANE_SURF re-pointed to it.
	INTEL_XE_SCANOUT_TAKEOVER = 0,
	//! The firmware's buffer as is; no PLANE_SURF or GGTT write at all.
	INTEL_XE_SCANOUT_ADOPT = 1,
};

//! Backlight duty never goes below this share of the PWM period.
#define INTEL_XE_MIN_BRIGHTNESS_PERMILLE	50


enum {
	//! out: area_id of the intel_xe_shared_info area
	INTEL_XE_GET_PRIVATE_DATA = B_DEVICE_OP_CODES_END + 0x7f00,
	//! out: device name below /dev, B_PATH_NAME_LENGTH bytes
	INTEL_XE_GET_DEVICE_NAME,
	//! out: area_info of a clone of our frame buffer in the calling team
	INTEL_XE_CLONE_FRAME_BUFFER,
	//! Takeover mode: copies the firmware image and re-points plane 1 of
	//! pipe A to our buffer; fails without having changed the display if
	//! anything does not match. Adopt mode: does nothing. No argument.
	INTEL_XE_TAKEOVER,
	//! in: uint32 brightness in per mille (clamped to the safe minimum)
	INTEL_XE_SET_BRIGHTNESS,
	//! out: uint32 brightness in per mille
	INTEL_XE_GET_BRIGHTNESS,
	//! in: uint32 INTEL_XE_PATTERN_*. Draws colour bars into memory only
	//! (no register access), to show which buffer is scanned out.
	INTEL_XE_DRAW_TEST_PATTERN,
	//! in: uint32 B_DPMS_*. Anything but B_DPMS_ON blanks: backlight duty 0,
	//! and in own mode plane 1 disabled. Nothing else is touched.
	INTEL_XE_SET_DPMS,
	//! out: uint32 B_DPMS_ON or B_DPMS_OFF
	INTEL_XE_GET_DPMS,
	//! in: uint32 index into intel_xe_shared_info::modes. Own mode only: the
	//! panel keeps its timing, the pipe scaler fits the smaller plane.
	INTEL_XE_SET_MODE,
	//! in: uint32 INTEL_XE_CLONE_*. Confirms a trial of the HDMI clone (it
	//! then stays on), or turns the clone off until the monitor is plugged
	//! in again, or hands the trial of the combined desktop to the Screen
	//! preferences' dialog. B_BAD_VALUE if no trial is running (confirm,
	//! dialog) or the clone is off.
	INTEL_XE_CLONE_CONTROL,
};

enum {
	INTEL_XE_CLONE_CONFIRM = 1,
	INTEL_XE_CLONE_OFF = 2,
	//! The combined desktop just set is under the Screen preferences' "keep
	//! these settings?" dialog: its Undo (or countdown) sets another mode,
	//! so the trial ends kept instead of rolled back.
	INTEL_XE_CLONE_DIALOG = 3,
};

//! intel_xe_shared_info::external_hpd
enum {
	INTEL_XE_HPD_DISCONNECTED = 0,
	INTEL_XE_HPD_CONNECTED = 1,
	INTEL_XE_HPD_DETECTION_OFF = 2,	//!< the firmware left HPD detection off
	INTEL_XE_HPD_UNKNOWN = 3,		//!< not polled yet, or registers off
};

#define INTEL_XE_EXTERNAL_EDID_SIZE	256	//!< base block and one extension

//! Modes the driver offers: the native one first, then scaled ones.
#define INTEL_XE_MAX_MODES			8

enum {
	INTEL_XE_PATTERN_OUR_BUFFER = 0,		//!< ours; only when taken over
	INTEL_XE_PATTERN_FIRMWARE_BUFFER = 1,	//!< the firmware's buffer
};


typedef struct {
	uint32			abi_version;

	area_id			mode_list_area;		//!< created by the primary accelerant
	uint32			mode_count;
	display_mode	current_mode;		//!< from the running hardware timings
	uint32			bytes_per_row;

	uint32			scanout_mode;		//!< INTEL_XE_SCANOUT_*
	bool			taken_over;
	bool			has_backlight;
	uint16			_reserved;
	uint32			dpms_capabilities;	//!< B_DPMS_* the driver can do

	uint32			pwm_frequency;		//!< BLC_PWM_FREQ1 at open
	uint32			gop_ggtt_offset;	//!< firmware surface
	uint32			ggtt_offset;		//!< scanned-out surface
	uint32			stolen_offset;		//!< scanned-out buffer, GSM-relative
	uint64			free_pte;			//!< value of unused GGTT entries
	uint32			frame_buffer_size;
	uint64			frame_buffer_physical;	//!< CPU address (BAR2 window)

	uint32			mode_index;			//!< current entry of modes
	uint32			hw_mode_count;		//!< 1 unless the scaler can be used
	display_mode	modes[INTEL_XE_MAX_MODES];

	// The external monitor on DDI B (HDMI), polled by the driver once a
	// second (hotplug.cpp). Not shown yet: the screen is the panel's, so
	// this is not reported through B_GET_EDID_INFO.
	uint32			external_generation;	//!< bumped on every change
	uint8			external_hpd;			//!< INTEL_XE_HPD_*
	uint8			external_edid_blocks;	//!< 0 if no EDID was read
	uint16			_reserved2;
	uint8			external_edid[INTEL_XE_EXTERNAL_EDID_SIZE];
} intel_xe_shared_info;


#endif	/* INTEL_XE_H */
