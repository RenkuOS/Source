/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef TEGRA_DC_REGISTERS_H
#define TEGRA_DC_REGISTERS_H


#include <SupportDefs.h>


// The registers of the display controllers: A drives the panel, B the HDMI
// output. Word offsets (TRM 29.7 - 29.15).
#define TEGRA20_DC_A_BASE			0x54200000
#define TEGRA20_DC_B_BASE			0x54240000
#define TEGRA20_DC_SIZE				0x10000

#define DC_CMD_DISPLAY_COMMAND		0x032
#define DISPLAY_CTRL_C_DISPLAY		(1u << 5)
#define DC_CMD_DISPLAY_POWER_CONTROL	0x036
#define DISPLAY_POWER_ALL			0x00050155	// PW0-PW4, PM0, PM1

#define DC_CMD_INT_STATUS			0x037
#define DC_CMD_INT_MASK				0x038
#define DC_CMD_INT_ENABLE			0x039
#define DC_CMD_INT_TYPE				0x03a
#define DC_CMD_INT_POLARITY			0x03b
#define INT_V_BLANK					(1u << 2)

#define DC_CMD_STATE_CONTROL		0x041
#define STATE_GENERAL_ACT_REQ		(1u << 0)
#define STATE_WIN_A_ACT_REQ			(1u << 1)
#define STATE_WIN_B_ACT_REQ			(1u << 2)
#define STATE_WIN_C_ACT_REQ			(1u << 3)
#define STATE_GENERAL_UPDATE		(1u << 8)
#define STATE_WIN_A_UPDATE			(1u << 9)
#define STATE_WIN_B_UPDATE			(1u << 10)
#define STATE_WIN_C_UPDATE			(1u << 11)

// The window registers (TRM 29.10 - 29.15) are those of the window that
// DC_CMD_DISPLAY_WINDOW_HEADER selects. The per window apertures Linux uses
// (0xa00, 0xc00, 0xe00) are not separate windows on the AC100: they all
// reach the selected one.
#define DC_CMD_DISPLAY_WINDOW_HEADER	0x042
#define WINDOW_A_SELECT				(1u << 4)
#define WINDOW_B_SELECT				(1u << 5)
#define WINDOW_C_SELECT				(1u << 6)

#define DC_DISP_SIGNAL_OPTIONS0		0x400
#define H_PULSE2_ENABLE				(1u << 12)
#define DC_DISP_WIN_OPTIONS			0x402
#define HDMI_ENABLE					(1u << 30)
#define DC_DISP_MEM_HIGH_PRIORITY	0x403
#define DC_DISP_MEM_HIGH_PRIORITY_TIMER	0x404
#define DC_DISP_TIMING_OPTIONS		0x405
#define DC_DISP_REF_TO_SYNC			0x406
#define DC_DISP_SYNC_WIDTH			0x407
#define DC_DISP_BACK_PORCH			0x408
#define DC_DISP_ACTIVE				0x409
#define DC_DISP_FRONT_PORCH			0x40a
#define DC_DISP_H_PULSE2_CONTROL	0x415
#define PULSE_QUAL_VACTIVE			(2u << 6)
#define PULSE_LAST_END_A			(1u << 8)
#define DC_DISP_H_PULSE2_POSITION_A	0x416
#define DC_DISP_CLOCK_CONTROL		0x42e
#define DC_DISP_INTERFACE_CONTROL	0x42f
#define DC_DISP_COLOR_CONTROL		0x430
#define BASE_COLOR_SIZE_888			8
#define DC_DISP_DATA_ENABLE_OPTIONS	0x432
#define DC_DISP_BORDER_COLOR		0x435
#define DC_DISP_COLOR_KEY0_LOWER	0x436
#define DC_DISP_COLOR_KEY0_UPPER	0x437

// Window B/C scaling filters and color space conversion (TRM 29.12)
#define WINC_H_FILTER_P00			0x601
#define WINC_CSC_YOF				0x611
#define WINC_CSC_KYRGB				0x612
#define WINC_CSC_KUR				0x613
#define WINC_CSC_KVR				0x614
#define WINC_CSC_KUG				0x615
#define WINC_CSC_KVG				0x616
#define WINC_CSC_KUB				0x617
#define WINC_CSC_KVB				0x618
#define WINC_V_FILTER_P00			0x619

#define WIN_OPTIONS					0x700
#define WIN_OPTIONS_COLOR_EXPAND	(1u << 6)
#define WIN_OPTIONS_H_FILTER		(1u << 8)
#define WIN_OPTIONS_V_FILTER		(1u << 10)
#define WIN_OPTIONS_CSC				(1u << 18)
#define WIN_OPTIONS_ENABLE			(1u << 30)
#define WIN_BYTE_SWAP				0x701
#define BYTE_SWAP_SWAP2				1
#define WIN_COLOR_DEPTH				0x703
#define COLOR_DEPTH_B5G6R5			6
#define COLOR_DEPTH_B8G8R8A8		12
#define COLOR_DEPTH_YCbCr422		16
#define WIN_POSITION				0x704
#define WIN_SIZE					0x705
#define WIN_PRESCALED_SIZE			0x706
#define WIN_H_INITIAL_DDA			0x707
#define WIN_V_INITIAL_DDA			0x708
#define WIN_DDA_INCREMENT			0x709
#define DDA_INCREMENT_1_TO_1		0x10001000
#define WIN_LINE_STRIDE				0x70a
#define WIN_BUF_STRIDE				0x70b
#define WIN_BUFFER_ADDR_MODE		0x70d
#define WIN_BLEND_NOKEY				0x70f
#define WIN_BLEND_1WIN				0x710
#define WIN_BLEND_2WIN_X			0x711	// A: with B, C: with A
#define WIN_BLEND_2WIN_Y			0x712	// A: with C, C: with B
#define WIN_BLEND_3WIN				0x713

// Blend control (TRM 29.10.18 - 29.10.21)
#define BLEND_CKEY0					1u
#define BLEND_CONTROL_FIX			(0u << 2)
#define BLEND_CONTROL_ALPHA			(1u << 2)
#define BLEND_CONTROL_DEPENDENT		(2u << 2)
#define BLEND_WEIGHT0(x)			((uint32)(x) << 8)
#define BLEND_WEIGHT1(x)			((uint32)(x) << 16)
#define BLEND_OPAQUE				(BLEND_CONTROL_FIX | BLEND_WEIGHT1(255) \
										| BLEND_WEIGHT0(255))
#define BLEND_ALPHA					(BLEND_CONTROL_ALPHA | BLEND_WEIGHT1(255) \
										| BLEND_WEIGHT0(255))

#define WINBUF_START_ADDR			0x800
#define WINBUF_ADDR_H_OFFSET		0x806
#define WINBUF_ADDR_V_OFFSET		0x808

// Largest downscaling, in source pixels for each one on screen
#define MAX_H_SCALE_2_BYTES			8
#define MAX_H_SCALE_4_BYTES			4
#define MAX_V_SCALE					15

// what WIN_LINE_STRIDE holds
#define MAX_BYTES_PER_ROW			0xffff
// what WIN_PRESCALED_SIZE holds, bytes and lines
#define MAX_PRESCALED_WIDTH			0x7fff
#define MAX_PRESCALED_HEIGHT		0x1fff


// in tegra_dc.cpp, for both controllers
void setup_video_window(volatile uint32* registers);


#endif	// TEGRA_DC_REGISTERS_H
