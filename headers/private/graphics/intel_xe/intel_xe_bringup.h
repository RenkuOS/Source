/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INTEL_XE_BRINGUP_H
#define INTEL_XE_BRINGUP_H


/*!	The eDP panel bring-up on display version 30 (Wildcat Lake), computed
	from a mode description. xe_bringup_compute() only fills a plan; it has
	no side effects and touches no hardware, so the same plan can be
	compared with the running hardware (xe_rehearse) or, later, be handed
	to a writer. No writer exists yet.
*/


#include <SupportDefs.h>


//! eDP power sequencer delays, in units of 100 us (as in the VBT).
typedef struct {
	uint16	power_up;		//!< T1+T3
	uint16	backlight_on;	//!< T8
	uint16	backlight_off;	//!< T9
	uint16	power_down;		//!< T10
	uint16	power_cycle;	//!< T11+T12
} xe_pps_delays;

typedef struct {
	uint32	pixel_clock;	//!< kHz
	uint16	h_display;
	uint16	h_sync_start;
	uint16	h_sync_end;
	uint16	h_total;
	uint16	v_display;
	uint16	v_sync_start;
	uint16	v_sync_end;
	uint16	v_total;
	bool	positive_hsync;
	bool	positive_vsync;
} xe_bringup_timing;

typedef struct {
	xe_bringup_timing timing;
	uint32	link_rate;		//!< kHz per lane, e.g. 540000 for HBR2
	uint32	lanes;
	uint32	bpp;			//!< pipe bits per pixel, 18/24/30
	bool	enhanced_framing;
	bool	ssc;			//!< spread spectrum (VBT and DPCD MAX_DOWNSPREAD)

	xe_pps_delays vbt_pps;
	xe_pps_delays bios_pps;	//!< current registers, as Linux takes the max
	bool	have_bios_pps;

	uint32	cdclk_reference;	//!< kHz, from DSSM
	uint32	raw_clock;		//!< kHz, PWM clock (38400 on MTL+)
	uint32	pwm_frequency_hz;	//!< VBT backlight PWM frequency
	uint32	pwm_bios_frequency;	//!< current BLC_PWM_FREQ1 (kept if set)
	bool	pwm_active_low;
	uint32	pwm_duty;			//!< brightness to restore

	uint32	plane_width;
	uint32	plane_height;
	uint32	plane_stride;	//!< bytes
	uint32	plane_surface;	//!< GGTT offset of the scanout buffer
	uint32	active_pipes;
} xe_bringup_input;


enum {
	XE_BRINGUP_FINAL = 0,		//!< steady-state MMIO value, comparable
	XE_BRINGUP_SEQUENCE,		//!< intermediate MMIO write, not comparable
	XE_BRINGUP_PHY,				//!< C10 PHY register over the message bus
	XE_BRINGUP_DPCD,			//!< DPCD write over AUX
};

typedef struct {
	uint8		kind;
	uint8		stage;
	uint16		tolerance;		//!< |computed - live| allowed, see note
	uint32		offset;			//!< MMIO, PHY or DPCD address
	uint32		value;
	uint32		compare_mask;	//!< bits that must match the hardware
	uint32		expected_diff;	//!< compared bits that may differ, see note
	uint32		at_least;		//!< fields (runs of bits) where live >= computed
								//!< is enough
	const char*	name;
	const char*	note;			//!< why expected_diff / masked bits differ
} xe_bringup_step;

enum {
	XE_STAGE_CDCLK = 0,
	XE_STAGE_PMDEMAND,
	XE_STAGE_PPS,
	XE_STAGE_PLL,
	XE_STAGE_TRANSCODER,
	XE_STAGE_LINK,
	XE_STAGE_PANEL_POWER,
	XE_STAGE_PIPE,
	XE_STAGE_PLANE,
	XE_STAGE_BACKLIGHT,
	XE_STAGE_COUNT
};

#define XE_BRINGUP_MAX_STEPS	128

typedef struct {
	xe_bringup_step	steps[XE_BRINGUP_MAX_STEPS];
	uint32		count;
	bool		overflow;

	// derived values, for the report
	uint32		cdclk;				//!< kHz chosen
	uint32		min_cdclk;			//!< kHz required by the pixel rate
	uint32		cdclk_vco;			//!< kHz
	uint32		symbol_clock;		//!< kHz
	uint32		data_m, data_n, link_m, link_n;
	xe_pps_delays pps;				//!< final delays as programmed
	uint32		c10_port_clock;		//!< kHz, recomputed from the C10 table
	const char*	error;				//!< set if the input cannot be handled
} xe_bringup_plan;


#ifdef __cplusplus
extern "C" {
#endif

const char*	xe_bringup_stage_name(uint32 stage);
bool		xe_bringup_compute(const xe_bringup_input* input,
				xe_bringup_plan* plan);

#ifdef __cplusplus
}
#endif


#endif	/* INTEL_XE_BRINGUP_H */
