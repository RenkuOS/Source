/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INTEL_XE_BRINGUP_H
#define INTEL_XE_BRINGUP_H


/*!	The eDP panel bring-up on display version 30 (Wildcat Lake), and the
	HDMI bring-up on DDI B / pipe B, computed from a mode description.
	xe_bringup_compute() and xe_bringup_compute_hdmi() only fill a plan;
	they have no side effects and touch no hardware, so the same plan can
	be compared with the running hardware or a register dump (xe_rehearse)
	or, later, be handed to a writer. No writer exists yet.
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

//! An HDMI monitor on DDI B, driven by pipe B and transcoder B, while the
//! panel keeps pipe A.
typedef struct {
	xe_bringup_timing timing;	//!< from the EDID
	uint32	bpc;				//!< 8 (deep colour is not handled)
	bool	hdmi_sink;			//!< HDMI VSDB in the EDID: HDMI mode, AVI
	bool	audio;				//!< plan CDCLK for HDMI audio (2 x BCLK)
	bool	limited_range;		//!< RGB 16-235 as Linux sends CE modes; the
								//!< pipe CSC this needs is not planned
	uint8	vic;				//!< CTA-861 VIC of the timing, 0 if none
	uint8	picture_aspect;		//!< 0 none, 1 4:3, 2 16:9 (from the VIC)
	uint32	other_pixel_clock;	//!< kHz, pipe A (the panel); 0 if off
	uint32	other_port_clock;	//!< kHz, DDI A's port clock
	uint32	cdclk_reference;	//!< kHz, from DSSM

	uint32	plane_width;		//!< source; other than the mode: scaled
	uint32	plane_height;		//!< (aspect kept, centred: the clone)
	uint32	plane_stride;		//!< bytes
	uint32	plane_x;			//!< first column (extended desktop)
	uint32	plane_surface;		//!< GGTT offset of the frame buffer
} xe_hdmi_input;

#define XE_WM_LEVELS	6

//! One pipe for the watermark plan: plane 1 linear XRGB8888, unscaled.
typedef struct {
	bool	active;
	uint32	pixel_clock;		//!< kHz
	uint32	h_total;
	uint32	plane_width;		//!< pixels
} xe_wm_pipe;

//! Watermarks and display buffer allocation for pipes A and B.
typedef struct {
	xe_wm_pipe pipes[2];		//!< A, B
	uint16	latency[XE_WM_LEVELS];	//!< us, MTL_LATENCY_LP0..LP5 as read
	uint16	sagv_block_time;	//!< us, MTL_LATENCY_SAGV; 0 if unknown
} xe_wm_input;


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
	XE_STAGE_POWER,
	XE_STAGE_VRR,
	XE_STAGE_INFOFRAME,
	XE_STAGE_DBUF,
	XE_STAGE_WATERMARKS,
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
	uint32		vrr_guardband;		//!< lines (HDMI)
	uint32		pipe_pixel_rate;	//!< kHz, HDMI pipe, after scaling
	uint32		scaler_window_x, scaler_window_y;	//!< HDMI pipe scaler
	uint32		scaler_window_width, scaler_window_height;
	uint32		scaler_hphase, scaler_vphase;
	uint8		avi[17];			//!< HDMI: AVI infoframe HB0-2, PB0-13
	uint16		wm_latency[XE_WM_LEVELS];	//!< us, after Linux's adjustment
	uint16		wm_level[2];		//!< highest enabled level per pipe
	uint16		cursor_blocks[2];	//!< DDB blocks kept for each cursor
	const char*	error;				//!< set if the input cannot be handled
} xe_bringup_plan;


#ifdef __cplusplus
extern "C" {
#endif

const char*	xe_bringup_stage_name(uint32 stage);
bool		xe_bringup_compute(const xe_bringup_input* input,
				xe_bringup_plan* plan);
bool		xe_bringup_compute_hdmi(const xe_hdmi_input* input,
				xe_bringup_plan* plan);
bool		xe_bringup_compute_watermarks(const xe_wm_input* input,
				xe_bringup_plan* plan);
bool		xe_bringup_check_kept_watermarks(const xe_bringup_plan* wmPlan,
				uint32 pipe, uint32 (*read)(void* cookie, uint32 offset),
				void* cookie, const char** _reason);

// EDID (xe_rehearse and the driver's HDMI clone)
bool		xe_bringup_parse_dtd(const uint8* dtd, bool vbtLayout,
				xe_bringup_timing* timing);
void		xe_bringup_parse_cta(const uint8* edid, uint32 length, bool* _hdmi,
				bool* _audio, uint32* _maxTmds);
void		xe_bringup_match_vic(const xe_bringup_timing* timing, uint8* _vic,
				uint8* _aspect);

#ifdef __cplusplus
}
#endif


#endif	/* INTEL_XE_BRINGUP_H */
