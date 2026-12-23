/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	HDMI output of the Tegra 2: while a screen is plugged in, display
	controller B scans out the panel's frame buffer, scaled to the screen's
	mode, and the HDMI block sends it out as TMDS.

	The register descriptions of the HDMI block are not in the public
	Technical Reference Manual; the register layout and the power up
	sequence follow the Linux tegra-drm driver, used as documentation only.
	On the Toshiba AC100 the HDMI block is powered by LDO7 (AVDD_HDMI,
	3.3 V) and LDO8 (AVDD_HDMI_PLL, 1.8 V) of the TPS6586x, the hot plug
	detect line is GPIO N7 and the DDC bus is I2C2.
*/


#include "hdmi.h"
#include "tegra_dc_info.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <KernelExport.h>
#include <OS.h>
#include <driver_settings.h>
#include <lock.h>
#include <util/AutoLock.h>


#define ERROR(x...) dprintf("tegra_dc: hdmi: " x)


extern "C" status_t arm_dvc_i2c_read(uint8 address, uint8 reg, uint8* data,
	uint32 length);
extern "C" status_t arm_dvc_i2c_write(uint8 address, uint8 reg,
	const uint8* data, uint32 length);


// TPS6586x power management IC
#define TPS6586X_ADDRESS			0x34
#define TPS6586X_SUPPLYENC			0x12
#define TPS6586X_SUPPLYEND			0x13
#define TPS6586X_LDO7				(1 << 5)	// AVDD_HDMI
#define TPS6586X_LDO8				(1 << 6)	// AVDD_HDMI_PLL

// Clock and reset controller
#define TEGRA20_CAR_BASE			0x60006000
// These change single bits, so that the drivers sharing them need no lock.
#define CAR_RST_DEV_SET(bank)		(0x300 + (bank) * 8)
#define CAR_RST_DEV_CLR(bank)		(0x304 + (bank) * 8)
#define CAR_CLK_ENB_SET(bank)		(0x320 + (bank) * 8)
#define CAR_CLK_ENB_CLR(bank)		(0x324 + (bank) * 8)
#define CAR_BANK_L					0
#define CAR_BANK_H					1
#define CAR_PLLD_BASE				0x0d0
#define CAR_PLLD_MISC				0x0dc
#define CAR_CLK_SOURCE_DISP2		0x13c
#define CAR_CLK_SOURCE_HDMI			0x18c
#define CAR_CLK_SOURCE_I2C2			0x198
#define CAR_DISP2_BIT				(1u << 26)	// in the L registers
#define CAR_HDMI_BIT				(1u << 19)	// in the H registers
#define CAR_I2C2_BIT				(1u << 22)	// in the H registers
#define CAR_SOURCE_PLL_D_OUT0		(1u << 30)
#define CAR_SOURCE_PLL_P			(0u << 30)

#define PLLD_BYPASS					(1u << 31)
#define PLLD_ENABLE					(1u << 30)
#define PLLD_LOCK					(1u << 27)
#define PLLD_DIVN(n)				((uint32)(n) << 8)
#define PLLD_DIVM(m)				((uint32)(m) << 0)
#define PLLD_MISC_LOCK_ENABLE		(1u << 22)
#define PLLD_MISC_CPCON(x)			((uint32)(x) << 8)
#define PLLD_MISC_LFCON(x)			((uint32)(x) << 4)
#define OSC_KHZ						12000

// GPIO port N is in bank 3; the masked registers are 0x800 further
#define TEGRA20_GPIO_BASE			0x6000d000
#define GPIO_BANK3_PORT1			(0x180 + 0x04)
#define GPIO_CNF					0x000
#define GPIO_OE						0x010
#define GPIO_IN						0x030
#define GPIO_MASKED					0x800
#define HOT_PLUG_BIT				7

// I2C2, the DDC bus
#define TEGRA20_I2C2_BASE			0x7000c400
#define I2C_CNFG					0x000
#define I2C_CNFG_PACKET_MODE		(1u << 10)
#define I2C_CNFG_NEW_MASTER_FSM		(1u << 11)
#define I2C_CNFG_DEBOUNCE(x)		((uint32)(x) << 12)
#define I2C_SL_CNFG					0x020
#define I2C_SL_CNFG_NACK			(1u << 1)
#define I2C_SL_CNFG_NEWSL			(1u << 2)
#define I2C_SL_ADDR1				0x02c
#define I2C_SL_ADDR2				0x030
#define I2C_TX_FIFO					0x050
#define I2C_RX_FIFO					0x054
#define I2C_FIFO_CONTROL			0x05c
#define I2C_FIFO_FLUSH				0x03
#define I2C_FIFO_STATUS				0x060
#define I2C_FIFO_STATUS_RX(x)		((x) & 0xf)
#define I2C_FIFO_STATUS_TX(x)		(((x) >> 4) & 0xf)
#define I2C_INT_STATUS				0x068
#define I2C_INT_ARBITRATION_LOST	(1u << 2)
#define I2C_INT_NO_ACK				(1u << 3)
#define I2C_INT_PACKET_COMPLETE		(1u << 7)
#define I2C_PACKET_PROTOCOL_I2C		(1u << 4)
#define I2C_PACKET_ID(id)			((uint32)(id) << 16)
#define I2C_HEADER_REPEAT_START		(1u << 16)
#define I2C_HEADER_IE_ENABLE		(1u << 17)
#define I2C_HEADER_READ				(1u << 19)
#define DDC_BUS_KHZ					100
#define DDC_EDID_ADDRESS			0x50

// Display controller B (word offsets)
#define TEGRA20_DC_B_BASE			0x54240000
#define TEGRA20_DC_SIZE				0x10000
#define DC_CMD_DISPLAY_COMMAND		0x032
#define DISPLAY_CTRL_C_DISPLAY		(1u << 5)
#define DC_CMD_DISPLAY_POWER_CONTROL	0x036
#define DISPLAY_POWER_ALL			0x00050155	// PW0-PW4, PM0, PM1
#define DC_CMD_INT_MASK				0x038
#define DC_CMD_INT_ENABLE			0x039
#define DC_CMD_STATE_CONTROL		0x041
#define STATE_GENERAL_ACT_REQ		(1u << 0)
#define STATE_WIN_A_ACT_REQ			(1u << 1)
#define STATE_WIN_B_ACT_REQ			(1u << 2)
#define STATE_WIN_C_ACT_REQ			(1u << 3)
#define STATE_WIN_B_UPDATE			(1u << 10)
#define STATE_GENERAL_UPDATE		(1u << 8)
#define STATE_WIN_A_UPDATE			(1u << 9)
#define STATE_WIN_C_UPDATE			(1u << 11)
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
#define DC_DISP_BORDER_COLOR		0x435

#define WIN_OPTIONS					0x700
#define WIN_OPTIONS_COLOR_EXPAND	(1u << 6)
#define WIN_OPTIONS_ENABLE			(1u << 30)
#define WIN_BYTE_SWAP				0x701
#define WIN_COLOR_DEPTH				0x703
#define WIN_POSITION				0x704
#define WIN_SIZE					0x705
#define WIN_PRESCALED_SIZE			0x706
#define WIN_H_INITIAL_DDA			0x707
#define WIN_V_INITIAL_DDA			0x708
#define WIN_DDA_INCREMENT			0x709
#define WIN_LINE_STRIDE				0x70a
#define WIN_BUF_STRIDE				0x70b
#define WIN_BUFFER_ADDR_MODE		0x70d
#define WIN_OPTIONS_H_FILTER		(1u << 8)
#define WIN_OPTIONS_V_FILTER		(1u << 10)
#define WIN_OPTIONS_CSC				(1u << 18)
#define WINC_H_FILTER_P00			0x601
#define WINC_CSC_YOF				0x611
#define WINC_V_FILTER_P00			0x619
#define DC_DISP_COLOR_KEY0_LOWER	0x436
#define DC_DISP_COLOR_KEY0_UPPER	0x437
#define BLEND_CKEY0					1u
#define MAX_H_DDA_2_BYTES			0x8000
#define MAX_H_DDA_4_BYTES			0x4000
#define MAX_V_DDA					0xf000
#define WIN_BLEND_NOKEY				0x70f
#define WIN_BLEND_1WIN				0x710
#define WIN_BLEND_2WIN_X			0x711
#define WIN_BLEND_2WIN_Y			0x712
#define WIN_BLEND_3WIN				0x713
#define WINBUF_START_ADDR			0x800
#define WINBUF_ADDR_H_OFFSET		0x806
#define WINBUF_ADDR_V_OFFSET		0x808
#define BLEND_FIX_255				0x00ffff00
#define BLEND_ALPHA_255				0x00ffff04
#define BLEND_DEPENDENT				0x00000008
#define COLOR_DEPTH_B5G6R5			6
#define COLOR_DEPTH_B8G8R8A8		12
#define CURSOR_BYTES_PER_ROW		256

// HDMI block (word offsets)
#define TEGRA20_HDMI_BASE			0x54280000
#define HDMI_SIZE					0x1000
#define HDMI_SOR_STATE0				0x01
#define SOR_STATE_UPDATE			(1u << 0)
#define HDMI_SOR_STATE1				0x02
#define SOR_STATE_HEAD_OPMODE_AWAKE	(2u << 0)
#define SOR_STATE_ORMODE_NORMAL		(1u << 2)
#define SOR_STATE_ATTACHED			(1u << 3)
#define HDMI_SOR_STATE2				0x03
#define SOR_STATE_OWNER_HEAD0		(1u << 0)
#define SOR_STATE_SUBOWNER_BOTH		(3u << 4)
#define SOR_STATE_CRCMODE_COMPLETE	(1u << 6)
#define SOR_STATE_PROTOCOL_TMDS_A	(1u << 8)
#define SOR_STATE_HSYNC_NEGATIVE	(1u << 12)
#define SOR_STATE_VSYNC_NEGATIVE	(1u << 13)
#define HDMI_AUDIO_INFOFRAME_CTRL	0x1e
#define HDMI_AUDIO_INFOFRAME_HEADER	0x20
#define HDMI_AVI_INFOFRAME_CTRL		0x23
#define INFOFRAME_CTRL_ENABLE		(1u << 0)
#define HDMI_AVI_INFOFRAME_HEADER	0x25
#define HDMI_GENERIC_CTRL			0x2a
#define GENERIC_CTRL_AUDIO			(1u << 16)
#define HDMI_ACR_CTRL				0x35
// i: 32, 44.1, 88.2, 176.4, 48, 96, 192 kHz
#define HDMI_ACR_SUBPACK_LOW(i)		(0x36 + 2 * (i))
#define HDMI_ACR_SUBPACK_HIGH(i)	(0x37 + 2 * (i))
#define ACR_SUBPACK_CTS(x)			(((uint32)(x) & 0xffffff) << 8)
#define ACR_SUBPACK_N(x)			((uint32)(x) & 0xffffff)
#define ACR_ENABLE					(1u << 31)
#define HDMI_SPARE					0x4f
#define SPARE_HW_CTS				(1u << 0)
#define SPARE_FORCE_SW_CTS			(1u << 1)
#define SPARE_CTS_RESET_VAL(x)		(((uint32)(x) & 0x7) << 16)
#define HDMI_AUDIO_FS(x)			(0x82 + (x))
#define AUDIO_FS_LOW(x)				((uint32)(x) & 0xfff)
#define AUDIO_FS_HIGH(x)			(((uint32)(x) & 0xfff) << 16)
#define HDMI_AUDIO_CNTRL0			0x8b
#define AUDIO_CNTRL0_ERROR_TOLERANCE(x)	((uint32)(x) & 0xff)
#define AUDIO_CNTRL0_SOURCE_SPDIF	(1u << 20)
#define AUDIO_CNTRL0_FRAMES_PER_BLOCK(x)	(((uint32)(x) & 0xff) << 24)
#define HDMI_AUDIO_N				0x8c
#define AUDIO_N_VALUE(x)			((uint32)(x) & 0xfffff)
#define AUDIO_N_RESETF				(1u << 20)
#define AUDIO_N_GENERATE_ALTERNATE	(1u << 24)
#define HDMI_AUDIO_CLOCK			216000000	// Hz
#define HDMI_CTRL					0x44
#define HDMI_CTRL_REKEY(x)			((uint32)(x) & 0x7f)
#define HDMI_CTRL_MAX_AC_PACKET(x)	(((uint32)(x) & 0x1f) << 16)
#define HDMI_CTRL_ENABLE			(1u << 30)
#define HDMI_REKEY					56
#define HDMI_MIN_H_BLANK			(HDMI_REKEY + 18)
#define HDMI_VSYNC_WINDOW			0x46
#define VSYNC_WINDOW_END(x)			((uint32)(x) & 0x3ff)
#define VSYNC_WINDOW_START(x)		(((uint32)(x) & 0x3ff) << 16)
#define VSYNC_WINDOW_ENABLE			(1u << 31)
#define HDMI_SOR_PWR				0x55
#define SOR_PWR_NORMAL_STATE_PU		(1u << 0)
#define SOR_PWR_SETTING_NEW			(1u << 31)	// trigger, then pending
#define HDMI_SOR_PLL0				0x57
#define SOR_PLL_PWR					(1u << 0)
#define SOR_PLL_PDBG				(1u << 1)
#define SOR_PLL_RESISTORSEL			(1u << 4)
#define SOR_PLL_VCOCAP(x)			(((uint32)(x) & 0xf) << 8)
#define SOR_PLL_BG_V17_S(x)			(((uint32)(x) & 0xf) << 12)
#define SOR_PLL_ICHPMP(x)			(((uint32)(x) & 0xf) << 24)
#define SOR_PLL_TX_REG_LOAD(x)		(((uint32)(x) & 0xf) << 28)
#define HDMI_SOR_PLL1				0x58
#define SOR_PLL_TMDS_TERM_ENABLE	(1u << 8)
#define SOR_PLL_PE_EN				(1u << 28)
#define HDMI_SOR_CSTM				0x5a
#define SOR_CSTM_ROTCLK(x)			(((uint32)(x) & 0xf) << 24)
#define SOR_CSTM_PLLDIV				(1u << 21)
#define SOR_CSTM_LVDS_ENABLE		(1u << 16)
#define SOR_CSTM_MODE_MASK			(3u << 12)
#define SOR_CSTM_MODE_TMDS			(1u << 12)
#define HDMI_SOR_SEQ_CTL			0x5f
#define SOR_SEQ_PD_PC(x)			(((uint32)(x) & 0xf) << 8)
#define SOR_SEQ_PD_PC_ALT(x)		(((uint32)(x) & 0xf) << 12)
#define HDMI_SOR_SEQ_INST(x)		(0x60 + (x))
#define SOR_SEQ_INST_WAIT_TIME(x)	((uint32)(x) & 0x3ff)
#define SOR_SEQ_INST_WAIT_VSYNC		(2u << 12)
#define SOR_SEQ_INST_HALT			(1u << 15)
#define SOR_SEQ_INST_DRIVE_PWM_LOW	(1u << 23)
#define HDMI_SOR_LANE_DRIVE_CURRENT	0x7e
#define DRIVE_CURRENT_ALL(x)		((uint32)(x) * 0x01010101)
#define DRIVE_CURRENT_7_125_MA		0x0f
#define DRIVE_CURRENT_FUSE_OVERRIDE	(1u << 31)
#define HDMI_SOR_REFCLK				0x95
#define SOR_REFCLK_DIV_INT(x)		(((uint32)(x) & 0xff) << 8)
#define SOR_REFCLK_DIV_FRAC(x)		(((uint32)(x) & 0x3) << 6)
#define HDMI_INPUT_CONTROL			0x97
#define HDMI_SOURCE_DISPLAY_B		(1u << 0)
#define HDMI_VIDEO_RANGE_LIMITED	(1u << 1)
#define HDMI_PE_CURRENT				0x99
#define PE_CURRENT_ALL(x)			((uint32)(x) * 0x01010101)

#define POLL_INTERVAL				500000
#define EDID_SIZE					256


struct hdmi_mode {
	uint32	pixel_clock;	// kHz
	uint16	h_display, h_sync_start, h_sync_end, h_total;
	uint16	v_display, v_sync_start, v_sync_end, v_total;
	bool	h_sync_positive;
	bool	v_sync_positive;
	uint8	vic;			// CEA video identification code, or 0
};


// 1280x720 at 60 Hz (CEA-861 VIC 4), for screens without a usable EDID mode
static const hdmi_mode k720p = {
	74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, true, true, 4
};


// TMDS output settings; the driver settings can change them for screens or
// cables that need it (they are read again at each hot plug)
struct tmds_settings {
	bool	force_dvi;
	uint32	pre_emphasis;	// PE_CURRENT units of 0.5 mA, 0 = off
	uint32	drive_current;	// DRIVE_CURRENT code, 1.5 mA + n * 0.375 mA
	uint32	vco_cap;

	// experiments with the HDMI audio, also from the driver settings
	bool	force_720p;		// "hdmi_mode 720p"
	bool	preferred_mode;	// "hdmi_mode preferred"
	bool	hardware_cts;	// "hdmi_hw_cts": the block measures CTS itself
	bool	audio_auto;		// "hdmi_audio_auto": source chosen by the block
							// (the default: S/PDIF forced sounded worse)
};


static struct {
	// held while a screen is connected or disconnected, taken before the lock
	mutex			connect_lock;
	// the state and the registers, only held for short
	mutex			lock;
	thread_id		thread;
	volatile bool	quit;

	area_id			car_area;
	volatile uint32* car;
	area_id			gpio_area;
	volatile uint32* gpio;
	area_id			i2c_area;
	volatile uint32* i2c;
	area_id			dc_area;
	volatile uint32* dc;
	area_id			hdmi_area;
	volatile uint32* hdmi;

	// what display controller B scans out
	uint32			physical;
	uint16			width;
	uint16			height;
	uint32			color_depth;
	uint32			bytes_per_row;

	// where window A shows it on the screen
	uint32			window_x;
	uint32			window_y;
	uint32			window_width;
	uint32			window_height;

	// the cursor, in panel coordinates
	struct {
		bool		visible;
		uint32		physical;
		int32		x;
		int32		y;
		uint32		width;
		uint32		height;
		uint32		skip_x;
		uint32		skip_y;
	}				cursor;

	hdmi_overlay	overlay;
	hdmi_video		video;
	bool			output_enabled;	// "hdmi_output false" turns it off

	bool			plugged;
	bool			has_edid;
	bool			hdmi_sink;
	bool			sending_dvi;
	char			screen_name[16];
	bool			active;
	hdmi_mode		mode;
	tmds_settings	tmds;
} sHdmi;


static inline uint32
read_car(uint32 offset)
{
	return sHdmi.car[offset / 4];
}


static inline void
write_car(uint32 offset, uint32 value)
{
	sHdmi.car[offset / 4] = value;
}


static inline uint32
read_dc(uint32 word)
{
	return sHdmi.dc[word];
}


static inline void
write_dc(uint32 word, uint32 value)
{
	sHdmi.dc[word] = value;
}


static inline uint32
read_hdmi(uint32 word)
{
	return sHdmi.hdmi[word];
}


static inline void
write_hdmi(uint32 word, uint32 value)
{
	sHdmi.hdmi[word] = value;
}


static volatile uint32*
map_registers(const char* name, phys_addr_t base, size_t size, area_id* _area)
{
	void* address;
	*_area = map_physical_memory(name, base, size, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
	return *_area >= 0 ? (volatile uint32*)address : NULL;
}


/*!	Turns the clock of a block on and takes it out of reset, or puts it
	back into reset and stops its clock.
*/
static void
enable_block(uint32 bank, uint32 bit, bool enable)
{
	write_car(CAR_RST_DEV_SET(bank), bit);
	if (enable) {
		write_car(CAR_CLK_ENB_SET(bank), bit);
		snooze(1000);
		write_car(CAR_RST_DEV_CLR(bank), bit);
		spin(10);
	} else
		write_car(CAR_CLK_ENB_CLR(bank), bit);
}


//	#pragma mark - power and hot plug


static status_t
set_hdmi_power(bool on)
{
	const uint8 supplies = TPS6586X_LDO7 | TPS6586X_LDO8;
	const uint8 registers[] = { TPS6586X_SUPPLYENC, TPS6586X_SUPPLYEND };
	for (size_t i = 0; i < B_COUNT_OF(registers); i++) {
		uint8 value;
		status_t status = arm_dvc_i2c_read(TPS6586X_ADDRESS, registers[i],
			&value, 1);
		if (status != B_OK)
			return status;
		uint8 newValue = on ? value | supplies : value & ~supplies;
		if (newValue == value)
			continue;
		status = arm_dvc_i2c_write(TPS6586X_ADDRESS, registers[i], &newValue,
			1);
		if (status != B_OK)
			return status;
	}
	if (on)
		snooze(5000);
	return B_OK;
}


static void
setup_hot_plug_pin()
{
	// GPIO mode, input: the masked registers change only this pin
	volatile uint32* port = sHdmi.gpio + GPIO_BANK3_PORT1 / 4;
	port[(GPIO_MASKED + GPIO_OE) / 4] = 1u << (HOT_PLUG_BIT + 8);
	port[(GPIO_MASKED + GPIO_CNF) / 4]
		= (1u << (HOT_PLUG_BIT + 8)) | (1u << HOT_PLUG_BIT);
}


static bool
screen_plugged()
{
	volatile uint32* port = sHdmi.gpio + GPIO_BANK3_PORT1 / 4;
	return (port[GPIO_IN / 4] & (1u << HOT_PLUG_BIT)) != 0;
}


//	#pragma mark - DDC


/*!	I2C2 is also set up by the tegra_i2c bus driver, with no devices on it;
	it is reset here every time with the same settings (100 kHz): after a
	hot plug the controller kept words in its transmit FIFO and never sent
	them.
*/
static void
setup_ddc()
{
	write_car(CAR_CLK_SOURCE_I2C2, CAR_SOURCE_PLL_P
		| ((216000 + 8 * DDC_BUS_KHZ - 1) / (8 * DDC_BUS_KHZ) - 1));
	enable_block(CAR_BANK_H, CAR_I2C2_BIT, true);

	volatile uint32* i2c = sHdmi.i2c;
	i2c[I2C_CNFG / 4] = I2C_CNFG_NEW_MASTER_FSM | I2C_CNFG_PACKET_MODE
		| I2C_CNFG_DEBOUNCE(2);
	// not a slave
	i2c[I2C_SL_CNFG / 4] |= I2C_SL_CNFG_NACK | I2C_SL_CNFG_NEWSL;
	i2c[I2C_SL_ADDR1 / 4] = 0xfc;
	i2c[I2C_SL_ADDR2 / 4] = 0;
}


template<typename Condition>
static bool
ddc_wait(Condition condition)
{
	for (int32 i = 0; i < 50000; i++) {
		if (condition())
			return true;
		spin(1);
	}
	return false;
}


/*!	One I2C message on the DDC bus: writes \a length bytes of \a data or
	reads them into it. With \a repeatStart the bus is kept for the next one.
*/
static status_t
ddc_transfer(uint8 address, uint8* data, uint32 length, bool read,
	bool repeatStart)
{
	volatile uint32* i2c = sHdmi.i2c;
	if (length == 0 || length > 32)
		return B_BAD_VALUE;

	i2c[I2C_FIFO_CONTROL / 4] |= I2C_FIFO_FLUSH;
	if (!ddc_wait([i2c] {
			return (i2c[I2C_FIFO_CONTROL / 4] & I2C_FIFO_FLUSH) == 0; })) {
		return B_TIMED_OUT;
	}
	i2c[I2C_INT_STATUS / 4] = 0xffffffff;

	uint32 words[3 + 8];
	uint32 count = 0;
	words[count++] = I2C_PACKET_PROTOCOL_I2C | I2C_PACKET_ID(1);
	words[count++] = length - 1;
	words[count++] = (address << 1) | I2C_HEADER_IE_ENABLE
		| (read ? I2C_HEADER_READ : 0)
		| (repeatStart ? I2C_HEADER_REPEAT_START : 0);
	if (!read) {
		for (uint32 i = 0; i < length; i += 4) {
			uint32 word = 0;
			for (uint32 j = 0; j < 4 && i + j < length; j++)
				word |= (uint32)data[i + j] << (j * 8);
			words[count++] = word;
		}
	}

	for (uint32 i = 0; i < count; i++) {
		if (!ddc_wait([i2c] {
				return I2C_FIFO_STATUS_TX(i2c[I2C_FIFO_STATUS / 4]) > 0; })) {
			return B_TIMED_OUT;
		}
		i2c[I2C_TX_FIFO / 4] = words[i];
	}

	if (read) {
		for (uint32 i = 0; i < length; i += 4) {
			if (!ddc_wait([i2c] {
					return I2C_FIFO_STATUS_RX(i2c[I2C_FIFO_STATUS / 4]) > 0
						|| (i2c[I2C_INT_STATUS / 4] & I2C_INT_NO_ACK) != 0;
					})
				|| I2C_FIFO_STATUS_RX(i2c[I2C_FIFO_STATUS / 4]) == 0) {
				return B_IO_ERROR;
			}
			uint32 word = i2c[I2C_RX_FIFO / 4];
			for (uint32 j = 0; j < 4 && i + j < length; j++)
				data[i + j] = word >> (j * 8);
		}
	}

	uint32 status = 0;
	bool done = ddc_wait([i2c, &status] {
		status = i2c[I2C_INT_STATUS / 4];
		return (status & (I2C_INT_PACKET_COMPLETE | I2C_INT_NO_ACK
			| I2C_INT_ARBITRATION_LOST)) != 0; });
	i2c[I2C_INT_STATUS / 4] = status;
	if (!done)
		return B_TIMED_OUT;
	if ((status & (I2C_INT_NO_ACK | I2C_INT_ARBITRATION_LOST)) != 0)
		return B_IO_ERROR;
	return B_OK;
}


/*!	Reads the base EDID block and, if there is one, the first extension. */
static status_t
read_edid(uint8* edid, uint32* _size)
{
	uint32 size = 128;
	for (uint32 offset = 0; offset < size; offset += 32) {
		uint8 start = offset;
		status_t status = ddc_transfer(DDC_EDID_ADDRESS, &start, 1, false,
			true);
		bool wrote = status == B_OK;
		if (wrote) {
			status = ddc_transfer(DDC_EDID_ADDRESS, edid + offset, 32, true,
				false);
		}
		if (status != B_OK) {
			ERROR("DDC %s at offset %" B_PRIu32 ": %s, interrupt status %#"
				B_PRIx32 ", FIFO status %#" B_PRIx32 "\n",
				wrote ? "read" : "write", offset, strerror(status),
				sHdmi.i2c[I2C_INT_STATUS / 4], sHdmi.i2c[I2C_FIFO_STATUS / 4]);
			return status;
		}
		if (offset == 96 && edid[126] > 0)
			size = EDID_SIZE;
	}

	static const uint8 kHeader[] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	if (memcmp(edid, kHeader, sizeof(kHeader)) != 0)
		return B_BAD_DATA;
	*_size = size;
	return B_OK;
}


//	#pragma mark - modes


static uint8
cea_vic(const hdmi_mode& mode)
{
	uint32 refresh = (mode.pixel_clock * 1000 + mode.h_total * mode.v_total / 2)
		/ (mode.h_total * mode.v_total);
	struct { uint16 width, height; uint32 refresh; uint8 vic; } kModes[] = {
		{ 640, 480, 60, 1 }, { 720, 480, 60, 2 }, { 1280, 720, 60, 4 },
		{ 1920, 1080, 60, 16 }, { 720, 576, 50, 17 }, { 1280, 720, 50, 19 },
		{ 1920, 1080, 50, 31 },
	};
	for (size_t i = 0; i < B_COUNT_OF(kModes); i++) {
		if (kModes[i].width == mode.h_display
			&& kModes[i].height == mode.v_display
			&& kModes[i].refresh == refresh) {
			return kModes[i].vic;
		}
	}
	return 0;
}


/*!	A detailed timing descriptor of an EDID, if it is one this hardware can
	drive: progressive, separate sync, up to 1920x1200 and 148.5 MHz.
*/
static bool
parse_detailed_timing(const uint8* d, hdmi_mode& mode)
{
	uint32 pixelClock = (d[0] | (d[1] << 8)) * 10;
	if (pixelClock == 0)
		return false;

	uint32 hActive = d[2] | ((d[4] >> 4) << 8);
	uint32 hBlank = d[3] | ((d[4] & 0xf) << 8);
	uint32 vActive = d[5] | ((d[7] >> 4) << 8);
	uint32 vBlank = d[6] | ((d[7] & 0xf) << 8);
	uint32 hSyncOffset = d[8] | (((d[11] >> 6) & 3) << 8);
	uint32 hSyncWidth = d[9] | (((d[11] >> 4) & 3) << 8);
	uint32 vSyncOffset = (d[10] >> 4) | (((d[11] >> 2) & 3) << 4);
	uint32 vSyncWidth = (d[10] & 0xf) | ((d[11] & 3) << 4);
	uint8 flags = d[17];

	dprintf("tegra_dc: hdmi: EDID mode %" B_PRIu32 "x%" B_PRIu32 "%s, %"
		B_PRIu32 " kHz, totals %" B_PRIu32 "x%" B_PRIu32 "\n", hActive,
		vActive, (flags & 0x80) != 0 ? " interlaced" : "", pixelClock,
		hActive + hBlank, vActive + vBlank);
	if ((flags & 0x80) != 0 || (flags & 0x18) != 0x18
		|| pixelClock > 148500 || hActive > 1920 || vActive > 1200
		|| hActive < 640 || vActive < 480) {
		return false;
	}
	// the sync pulses lie inside the blanking, and the data packets of HDMI
	// need some of it too
	if (hSyncWidth == 0 || vSyncWidth == 0 || hBlank < HDMI_MIN_H_BLANK
		|| hSyncOffset + hSyncWidth >= hBlank
		|| vSyncOffset + vSyncWidth >= vBlank) {
		return false;
	}

	mode.pixel_clock = pixelClock;
	mode.h_display = hActive;
	mode.h_sync_start = hActive + hSyncOffset;
	mode.h_sync_end = mode.h_sync_start + hSyncWidth;
	mode.h_total = hActive + hBlank;
	mode.v_display = vActive;
	mode.v_sync_start = vActive + vSyncOffset;
	mode.v_sync_end = mode.v_sync_start + vSyncWidth;
	mode.v_total = vActive + vBlank;
	mode.h_sync_positive = (flags & 0x02) != 0;
	mode.v_sync_positive = (flags & 0x04) != 0;
	mode.vic = cea_vic(mode);
	return true;
}


// 1920x1080 at 60 Hz (CEA-861 VIC 16)
static const hdmi_mode k1080p = {
	148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, true, true, 16
};


/*!	The smallest mode the screen lists that still holds the panel's picture
	(1024x600) without shrinking it, usually 1280x720: a larger one only
	scales the same picture more, at a higher clock that is harder on the
	link (the HDMI audio sounded metallic at 1080p, clean at 720p).
	With \a preferred, the screen's preferred mode if this hardware can
	drive it, or else the largest it can.
	The candidates are the detailed timings and, as 720p and 1080p are often
	only listed by their CEA codes, the CEA video codes.
*/
static bool
choose_mode(const uint8* edid, uint32 size, bool preferred,
	hdmi_mode& chosen)
{
	bool found = false;
	auto holdsPanel = [](const hdmi_mode& mode) {
		return mode.h_display >= sHdmi.width && mode.v_display >= sHdmi.height;
	};
	auto consider = [&](const hdmi_mode& mode) {
		uint32 area = (uint32)mode.h_display * mode.v_display;
		uint32 chosenArea = (uint32)chosen.h_display * chosen.v_display;
		bool better;
		if (!found)
			better = true;
		else if (preferred)
			better = area > chosenArea;
		else if (holdsPanel(mode) != holdsPanel(chosen))
			better = holdsPanel(mode);
		else
			better = holdsPanel(mode) ? area < chosenArea : area > chosenArea;
		if (better) {
			chosen = mode;
			found = true;
		}
	};

	for (uint32 offset = 0x36; offset < 0x7e; offset += 18) {
		hdmi_mode mode;
		if (parse_detailed_timing(edid + offset, mode)) {
			consider(mode);
			if (offset == 0x36 && preferred)
				return true;
		}
	}

	if (size >= 256 && edid[128] == 0x02) {
		const uint8* cea = edid + 128;
		uint32 end = cea[2];
		for (uint32 offset = end; offset + 18 <= 127 && end >= 4;
				offset += 18) {
			hdmi_mode mode;
			if (parse_detailed_timing(cea + offset, mode))
				consider(mode);
		}
		for (uint32 i = 4; i < end && i < 127;) {
			uint32 tag = cea[i] >> 5;
			uint32 length = cea[i] & 0x1f;
			if (tag == 2) {
				for (uint32 j = 1; j <= length && i + j < 127; j++) {
					if ((cea[i + j] & 0x7f) == k1080p.vic)
						consider(k1080p);
					else if ((cea[i + j] & 0x7f) == k720p.vic)
						consider(k720p);
				}
			}
			i += 1 + length;
		}
	}
	return found;
}


/*!	A screen is an HDMI sink, rather than a DVI one, if its CEA extension
	has the HDMI vendor specific data block.
*/
static bool
is_hdmi_sink(const uint8* edid, uint32 size)
{
	if (size < 256 || edid[128] != 0x02)
		return false;
	const uint8* cea = edid + 128;
	uint32 end = min_c(cea[2], 127);
	for (uint32 i = 4; i + 3 < end;) {
		uint32 tag = cea[i] >> 5;
		uint32 length = cea[i] & 0x1f;
		if (tag == 3 && length >= 3 && cea[i + 1] == 0x03
			&& cea[i + 2] == 0x0c && cea[i + 3] == 0x00) {
			return true;
		}
		i += 1 + length;
	}
	return false;
}


//	#pragma mark - display controller B


/*!	PLL_D runs at twice the pixel clock: display controller B and the HDMI
	block take its output divided by two.
*/
static status_t
set_pll_d(uint32 pixelClock)
{
	uint32 target = pixelClock * 2;
	uint32 bestM = 0, bestN = 0, bestError = ~0u;
	// comparison frequency 1 - 6 MHz
	for (uint32 m = 2; m <= OSC_KHZ / 1000; m++) {
		uint32 n = (target * m + OSC_KHZ / 2) / OSC_KHZ;
		if (n < 1 || n > 1023)
			continue;
		uint32 rate = OSC_KHZ * n / m;
		uint32 error = rate > target ? rate - target : target - rate;
		if (error < bestError) {
			bestError = error;
			bestM = m;
			bestN = n;
		}
	}
	if (bestM == 0 || bestError * 200 > target)
		return B_BAD_VALUE;

	// Charge pump current by the feedback divider (TRM table 17)
	uint32 cpcon = bestN < 150 ? 2 : bestN < 450 ? 4 : bestN < 800 ? 8 : 12;

	write_car(CAR_PLLD_BASE, PLLD_BYPASS | PLLD_DIVN(bestN)
		| PLLD_DIVM(bestM));
	write_car(CAR_PLLD_MISC, PLLD_MISC_LOCK_ENABLE | PLLD_MISC_CPCON(cpcon)
		| PLLD_MISC_LFCON(bestN >= 600 ? 1 : 0));
	write_car(CAR_PLLD_BASE, read_car(CAR_PLLD_BASE) | PLLD_ENABLE);

	bigtime_t timeout = system_time() + 10000;
	while ((read_car(CAR_PLLD_BASE) & PLLD_LOCK) == 0) {
		if (system_time() > timeout) {
			ERROR("PLL_D does not lock (n %" B_PRIu32 ", m %" B_PRIu32 ")\n",
				bestN, bestM);
			write_car(CAR_PLLD_BASE, 0);
			return B_TIMED_OUT;
		}
		spin(10);
	}
	write_car(CAR_PLLD_BASE, read_car(CAR_PLLD_BASE) & ~PLLD_BYPASS);

	dprintf("tegra_dc: hdmi: PLL_D %" B_PRIu32 " kHz (n %" B_PRIu32 ", m %"
		B_PRIu32 ")\n", OSC_KHZ * bestN / bestM, bestN, bestM);
	return B_OK;
}


static uint32
dda_increment(uint32 source, uint32 target)
{
	if (target <= 1 || source <= 1)
		return 0x1000;
	return ((source - 1) * 0x1000 + (target - 1) / 2) / (target - 1);
}


/*!	Window A of display controller B shows the panel's frame buffer, scaled
	to fill the screen without changing its proportions.
*/
static void
program_mirror_window()
{
	const hdmi_mode& mode = sHdmi.mode;
	uint32 bytesPerPixel = sHdmi.color_depth == COLOR_DEPTH_B5G6R5 ? 2 : 4;

	uint32 width = mode.h_display;
	uint32 height = (uint32)sHdmi.height * width / sHdmi.width;
	if (height > mode.v_display) {
		height = mode.v_display;
		width = (uint32)sHdmi.width * height / sHdmi.height;
	}
	uint32 x = (mode.h_display - width) / 2;
	uint32 y = (mode.v_display - height) / 2;
	sHdmi.window_x = x;
	sHdmi.window_y = y;
	sHdmi.window_width = width;
	sHdmi.window_height = height;

	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_A_SELECT);
	write_dc(WIN_COLOR_DEPTH, sHdmi.color_depth);
	write_dc(WIN_BYTE_SWAP, 0);
	write_dc(WIN_POSITION, (y << 16) | x);
	write_dc(WIN_SIZE, (height << 16) | width);
	write_dc(WIN_PRESCALED_SIZE, ((uint32)sHdmi.height << 16)
		| (sHdmi.width * bytesPerPixel));
	write_dc(WIN_H_INITIAL_DDA, 0);
	write_dc(WIN_V_INITIAL_DDA, 0);
	write_dc(WIN_DDA_INCREMENT, (dda_increment(sHdmi.height, height) << 16)
		| dda_increment(sHdmi.width, width));
	write_dc(WIN_LINE_STRIDE, sHdmi.bytes_per_row);
	write_dc(WIN_BUF_STRIDE, 0);
	write_dc(WIN_BUFFER_ADDR_MODE, 0);
	write_dc(WIN_BLEND_NOKEY, BLEND_FIX_255);
	write_dc(WIN_BLEND_1WIN, BLEND_FIX_255);
	write_dc(WINBUF_START_ADDR, sHdmi.physical);
	write_dc(WINBUF_ADDR_H_OFFSET, 0);
	write_dc(WINBUF_ADDR_V_OFFSET, 0);
	write_dc(WIN_OPTIONS, sHdmi.video.enabled ? 0 : WIN_OPTIONS_ENABLE
		| (bytesPerPixel == 2 ? WIN_OPTIONS_COLOR_EXPAND : 0));

	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_UPDATE | STATE_WIN_A_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_ACT_REQ
		| STATE_WIN_A_ACT_REQ);
}


/*!	Window C of display controller B shows the cursor image as window C of
	controller A does on the panel, scaled as the frame buffer is.
*/
static void
program_cursor_window()
{
	const auto& cursor = sHdmi.cursor;
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_C_SELECT);
	if (!cursor.visible || cursor.width == 0 || cursor.height == 0
		|| sHdmi.video.enabled) {
		write_dc(WIN_OPTIONS, 0);
	} else {
		uint32 x = sHdmi.window_x
			+ cursor.x * sHdmi.window_width / sHdmi.width;
		uint32 y = sHdmi.window_y
			+ cursor.y * sHdmi.window_height / sHdmi.height;
		uint32 width = max_c(cursor.width * sHdmi.window_width
			/ sHdmi.width, 1u);
		uint32 height = max_c(cursor.height * sHdmi.window_height
			/ sHdmi.height, 1u);
		width = min_c(width, sHdmi.mode.h_display - x);
		height = min_c(height, sHdmi.mode.v_display - y);

		write_dc(WIN_COLOR_DEPTH, COLOR_DEPTH_B8G8R8A8);
		write_dc(WIN_BYTE_SWAP, 0);
		write_dc(WIN_POSITION, (y << 16) | x);
		write_dc(WIN_SIZE, (height << 16) | width);
		write_dc(WIN_PRESCALED_SIZE, (cursor.height << 16)
			| (cursor.width * 4));
		write_dc(WIN_H_INITIAL_DDA, 0);
		write_dc(WIN_V_INITIAL_DDA, 0);
		write_dc(WIN_DDA_INCREMENT,
			(dda_increment(cursor.height, height) << 16)
				| dda_increment(cursor.width, width));
		write_dc(WIN_LINE_STRIDE, CURSOR_BYTES_PER_ROW);
		write_dc(WIN_BUF_STRIDE, 0);
		write_dc(WIN_BUFFER_ADDR_MODE, 0);
		write_dc(WINBUF_START_ADDR, cursor.physical);
		write_dc(WINBUF_ADDR_H_OFFSET, cursor.skip_x * 4);
		write_dc(WINBUF_ADDR_V_OFFSET, cursor.skip_y);
		write_dc(WIN_OPTIONS, WIN_OPTIONS_ENABLE);
	}
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_A_SELECT);

	write_dc(DC_CMD_STATE_CONTROL, STATE_WIN_C_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_WIN_C_ACT_REQ);
}


/*!	The cursor (window C) blends by its alpha over the frame buffer
	(window A), which takes what the cursor leaves.
*/
static void
setup_cursor_blending()
{
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_C_SELECT);
	write_dc(WIN_BLEND_NOKEY, BLEND_FIX_255);
	write_dc(WIN_BLEND_1WIN, BLEND_ALPHA_255);
	write_dc(WIN_BLEND_2WIN_X, BLEND_ALPHA_255);
	write_dc(WIN_BLEND_2WIN_Y, BLEND_ALPHA_255);
	write_dc(WIN_BLEND_3WIN, BLEND_ALPHA_255);

	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_A_SELECT);
	write_dc(WIN_BLEND_2WIN_X, BLEND_FIX_255);
	write_dc(WIN_BLEND_2WIN_Y, BLEND_DEPENDENT);
	write_dc(WIN_BLEND_3WIN, BLEND_DEPENDENT);
}


/*!	Window B of display controller B: the scaling filters and the BT.601
	color space conversion, as window B of controller A has them.
*/
static void
setup_overlay_window()
{
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_B_SELECT);
	for (uint32 phase = 0; phase < 16; phase++) {
		write_dc(WINC_H_FILTER_P00 + phase,
			((8 * phase) << 16) | ((128 - 8 * phase) << 8));
		write_dc(WINC_V_FILTER_P00 + phase, 128 - 8 * phase);
	}
	static const uint32 kCsc[] = { 0xf0, 298, 0, 409, 0x400 - 100,
		0x400 - 208, 516, 0 };
	for (size_t i = 0; i < B_COUNT_OF(kCsc); i++)
		write_dc(WINC_CSC_YOF + i, kCsc[i]);

	// opaque, under the cursor
	write_dc(WIN_BLEND_NOKEY, BLEND_FIX_255);
	write_dc(WIN_BLEND_1WIN, BLEND_FIX_255);
	write_dc(WIN_BLEND_2WIN_X, BLEND_DEPENDENT);
	write_dc(WIN_BLEND_2WIN_Y, BLEND_DEPENDENT);
	write_dc(WIN_BLEND_3WIN, BLEND_DEPENDENT);
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_A_SELECT);
}


/*!	A video on the whole screen, in its proportions: window B alone. */
static void
program_video_window()
{
	const hdmi_video& video = sHdmi.video;
	const hdmi_mode& mode = sHdmi.mode;
	uint32 width = mode.h_display;
	uint32 height = video.height * width / video.width;
	if (height > mode.v_display) {
		height = mode.v_display;
		width = video.width * height / video.height;
	}
	uint32 x = (mode.h_display - width) / 2;
	uint32 y = (mode.v_display - height) / 2;
	uint32 hIncrement = dda_increment(video.width, width);
	uint32 vIncrement = dda_increment(video.height, height);
	uint32 maxHIncrement = video.bytes_per_pixel == 2
		? MAX_H_DDA_2_BYTES : MAX_H_DDA_4_BYTES;
	bool visible = width > 1 && height > 1 && hIncrement <= maxHIncrement
		&& vIncrement <= MAX_V_DDA;

	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_B_SELECT);
	write_dc(WIN_COLOR_DEPTH, video.color_depth);
	write_dc(WIN_BYTE_SWAP, video.byte_swap);
	write_dc(WIN_POSITION, (y << 16) | x);
	write_dc(WIN_SIZE, (height << 16) | width);
	write_dc(WIN_PRESCALED_SIZE, (video.height << 16)
		| (video.width * video.bytes_per_pixel));
	write_dc(WIN_H_INITIAL_DDA, 0);
	write_dc(WIN_V_INITIAL_DDA, 0);
	write_dc(WIN_DDA_INCREMENT, (vIncrement << 16) | hIncrement);
	write_dc(WIN_LINE_STRIDE, video.bytes_per_row);
	write_dc(WIN_BUF_STRIDE, 0);
	write_dc(WIN_BUFFER_ADDR_MODE, 0);
	write_dc(WINBUF_START_ADDR, video.physical);
	write_dc(WINBUF_ADDR_H_OFFSET, 0);
	write_dc(WINBUF_ADDR_V_OFFSET, 0);
	write_dc(WIN_OPTIONS, visible ? video.options : 0);
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_A_SELECT);

	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_UPDATE | STATE_WIN_A_UPDATE
		| STATE_WIN_B_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_ACT_REQ
		| STATE_WIN_A_ACT_REQ | STATE_WIN_B_ACT_REQ);
}


/*!	The video at the same place of the mirrored picture as on the panel. */
static void
program_overlay_window()
{
	if (sHdmi.video.enabled) {
		program_video_window();
		return;
	}

	const hdmi_overlay& overlay = sHdmi.overlay;
	uint32 x = sHdmi.window_x + overlay.x * sHdmi.window_width / sHdmi.width;
	uint32 y = sHdmi.window_y
		+ overlay.y * sHdmi.window_height / sHdmi.height;
	uint32 width = overlay.width * sHdmi.window_width / sHdmi.width;
	uint32 height = overlay.height * sHdmi.window_height / sHdmi.height;
	width = min_c(width, sHdmi.mode.h_display - x);
	height = min_c(height, sHdmi.mode.v_display - y);
	uint32 hIncrement = dda_increment(overlay.source_width, width);
	uint32 vIncrement = dda_increment(overlay.source_height, height);
	uint32 maxHIncrement = overlay.bytes_per_pixel == 2
		? MAX_H_DDA_2_BYTES : MAX_H_DDA_4_BYTES;
	bool visible = overlay.visible && width > 1 && height > 1
		&& hIncrement <= maxHIncrement && vIncrement <= MAX_V_DDA;

	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_B_SELECT);
	if (!visible)
		write_dc(WIN_OPTIONS, 0);
	else {
		write_dc(WIN_COLOR_DEPTH, overlay.color_depth);
		write_dc(WIN_BYTE_SWAP, overlay.byte_swap);
		write_dc(WIN_POSITION, (y << 16) | x);
		write_dc(WIN_SIZE, (height << 16) | width);
		write_dc(WIN_PRESCALED_SIZE, (overlay.source_height << 16)
			| (overlay.source_width * overlay.bytes_per_pixel));
		write_dc(WIN_H_INITIAL_DDA, 0);
		write_dc(WIN_V_INITIAL_DDA, 0);
		write_dc(WIN_DDA_INCREMENT, (vIncrement << 16) | hIncrement);
		write_dc(WIN_LINE_STRIDE, overlay.bytes_per_row);
		write_dc(WIN_BUF_STRIDE, 0);
		write_dc(WIN_BUFFER_ADDR_MODE, 0);
		write_dc(WINBUF_START_ADDR, overlay.physical);
		write_dc(WINBUF_ADDR_H_OFFSET,
			overlay.source_x * overlay.bytes_per_pixel);
		write_dc(WINBUF_ADDR_V_OFFSET, overlay.source_y);
		write_dc(WIN_OPTIONS, overlay.options);
	}

	// The frame buffer gives way to the video where it has the key color
	write_dc(DC_DISP_COLOR_KEY0_LOWER, overlay.key_lower & 0xffffff);
	write_dc(DC_DISP_COLOR_KEY0_UPPER, overlay.key_upper & 0xffffff);
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_A_SELECT);
	uint32 under = overlay.color_key ? BLEND_CKEY0 : 0;
	write_dc(WIN_BLEND_2WIN_X, under);
	write_dc(WIN_BLEND_3WIN, visible ? under : BLEND_DEPENDENT);

	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_UPDATE | STATE_WIN_A_UPDATE
		| STATE_WIN_B_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_ACT_REQ
		| STATE_WIN_A_ACT_REQ | STATE_WIN_B_ACT_REQ);
}


static void
start_display_controller()
{
	const hdmi_mode& mode = sHdmi.mode;

	write_car(CAR_CLK_SOURCE_DISP2, CAR_SOURCE_PLL_D_OUT0);
	enable_block(CAR_BANK_L, CAR_DISP2_BIT, true);

	write_dc(DC_CMD_INT_ENABLE, 0);
	write_dc(DC_CMD_INT_MASK, 0);
	write_dc(DC_DISP_MEM_HIGH_PRIORITY, 0x00202020);
	write_dc(DC_DISP_MEM_HIGH_PRIORITY_TIMER, 0x00010101);
	write_dc(DC_DISP_BORDER_COLOR, 0);

	// Pixel clock = the controller clock (shift clock divider 0)
	write_dc(DC_DISP_CLOCK_CONTROL, 0);
	write_dc(DC_DISP_INTERFACE_CONTROL, 0);
	write_dc(DC_DISP_TIMING_OPTIONS, 1);	// vsync at the first pixel
	write_dc(DC_DISP_REF_TO_SYNC, (1 << 16) | 1);
	write_dc(DC_DISP_SYNC_WIDTH, ((mode.v_sync_end - mode.v_sync_start) << 16)
		| (mode.h_sync_end - mode.h_sync_start));
	write_dc(DC_DISP_BACK_PORCH, ((mode.v_total - mode.v_sync_end) << 16)
		| (mode.h_total - mode.h_sync_end));
	write_dc(DC_DISP_FRONT_PORCH, ((mode.v_sync_start - mode.v_display) << 16)
		| (mode.h_sync_start - mode.h_display));
	write_dc(DC_DISP_ACTIVE, ((uint32)mode.v_display << 16) | mode.h_display);
	write_dc(DC_DISP_COLOR_CONTROL, BASE_COLOR_SIZE_888);

	// The HDMI video preamble comes from H pulse 2
	uint32 pulseStart = 1 + (mode.h_sync_end - mode.h_sync_start)
		+ (mode.h_total - mode.h_sync_end) - 10;
	write_dc(DC_DISP_SIGNAL_OPTIONS0, H_PULSE2_ENABLE);
	write_dc(DC_DISP_H_PULSE2_CONTROL, PULSE_QUAL_VACTIVE | PULSE_LAST_END_A);
	write_dc(DC_DISP_H_PULSE2_POSITION_A, ((pulseStart + 8) << 16)
		| pulseStart);

	static const uint32 kOtherWindows[] = { WINDOW_B_SELECT,
		WINDOW_C_SELECT };
	for (size_t i = 0; i < B_COUNT_OF(kOtherWindows); i++) {
		write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, kOtherWindows[i]);
		write_dc(WIN_OPTIONS, 0);
	}
	setup_cursor_blending();
	setup_overlay_window();
	program_mirror_window();
	program_cursor_window();
	program_overlay_window();

	write_dc(DC_CMD_DISPLAY_COMMAND, DISPLAY_CTRL_C_DISPLAY);
	write_dc(DC_CMD_DISPLAY_POWER_CONTROL, DISPLAY_POWER_ALL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_ACT_REQ);
}


static void
stop_display_controller()
{
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, WINDOW_A_SELECT);
	write_dc(WIN_OPTIONS, 0);
	write_dc(DC_DISP_WIN_OPTIONS, 0);
	write_dc(DC_CMD_DISPLAY_COMMAND, 0);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_UPDATE | STATE_WIN_A_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_ACT_REQ
		| STATE_WIN_A_ACT_REQ);
	snooze(40000);
	write_dc(DC_CMD_DISPLAY_POWER_CONTROL, 0);

	enable_block(CAR_BANK_L, CAR_DISP2_BIT, false);
}


//	#pragma mark - HDMI block


/*!	Writes an infoframe (3 header bytes, a checksum and the payload) into
	the header register at \a word and the subpack registers after it.
*/
static void
write_infoframe(uint32 word, uint8* frame, size_t size)
{
	uint8 sum = 0;
	frame[3] = 0;
	for (size_t i = 0; i < size; i++)
		sum += frame[i];
	frame[3] = 0x100 - sum;

	write_hdmi(word++, frame[0] | (frame[1] << 8) | (frame[2] << 16));
	// subpacks of 7 bytes: 4 in the low word, 3 in the high one
	for (size_t i = 3; i < size; i += 7) {
		uint32 low = 0, high = 0;
		for (size_t j = 0; j < 4 && i + j < size; j++)
			low |= (uint32)frame[i + j] << (j * 8);
		for (size_t j = 0; j < 3 && i + 4 + j < size; j++)
			high |= (uint32)frame[i + 4 + j] << (j * 8);
		write_hdmi(word++, low);
		write_hdmi(word++, high);
	}
}


/*!	Audio clock regeneration and the audio infoframe for the 44.1 kHz
	stereo that the tegra_audio driver sends through the S/PDIF controller:
	N = 6272 (the HDMI recommendation for 44.1 kHz), CTS = pixel clock * N /
	(128 * 44100).
*/
static void
setup_audio_packets()
{
	const uint32 n = 6272;
	uint32 cts = (uint32)(((uint64)sHdmi.mode.pixel_clock * 1000 * n
		+ 128 * 44100 / 2) / (128 * 44100));

	write_hdmi(HDMI_AUDIO_CNTRL0, AUDIO_CNTRL0_FRAMES_PER_BLOCK(0xc0)
		| AUDIO_CNTRL0_ERROR_TOLERANCE(6)
		| (sHdmi.tmds.audio_auto ? 0 : AUDIO_CNTRL0_SOURCE_SPDIF));

	write_hdmi(HDMI_ACR_CTRL, 0);
	write_hdmi(HDMI_AUDIO_N, AUDIO_N_RESETF | AUDIO_N_GENERATE_ALTERNATE
		| AUDIO_N_VALUE(n - 1));
	// One pair of registers per sample rate; only the 44.1 kHz one is
	// enabled (enabling all of them made a television lose the picture)
	for (uint32 i = 0; i < 7; i++) {
		write_hdmi(HDMI_ACR_SUBPACK_HIGH(i), i == 1
			? ACR_SUBPACK_N(n) | ACR_ENABLE : 0);
		write_hdmi(HDMI_ACR_SUBPACK_LOW(i), i == 1
			? ACR_SUBPACK_CTS(cts) : 0);
	}
	write_hdmi(HDMI_SPARE, SPARE_HW_CTS
		| (sHdmi.tmds.hardware_cts ? 0 : SPARE_FORCE_SW_CTS)
		| SPARE_CTS_RESET_VAL(1));
	write_hdmi(HDMI_AUDIO_N, read_hdmi(HDMI_AUDIO_N) & ~AUDIO_N_RESETF);

	// Limits of the measured sample rate, in audio clocks per 8 frames
	static const uint32 kRates[] = { 32000, 44100, 48000, 88200, 96000,
		176400, 192000 };
	for (size_t i = 0; i < B_COUNT_OF(kRates); i++) {
		uint32 rate = kRates[i];
		uint32 delta = rate > 96000 ? 2 : rate > 48000 ? 6 : 9;
		uint32 eightHalf = (8 * (uint64)HDMI_AUDIO_CLOCK) / (rate * 128);
		write_hdmi(HDMI_AUDIO_FS(i), AUDIO_FS_LOW(eightHalf - delta)
			| AUDIO_FS_HIGH(eightHalf + delta));
	}

	// Two channels, everything else from the stream; only the first 10
	// bytes fit the registers
	uint8 frame[14] = {};
	frame[0] = 0x84;	// type
	frame[1] = 1;		// version
	frame[2] = 10;		// length
	frame[4] = 1;		// channel count - 1
	write_infoframe(HDMI_AUDIO_INFOFRAME_HEADER, frame, 10);
	write_hdmi(HDMI_AUDIO_INFOFRAME_CTRL, INFOFRAME_CTRL_ENABLE);
	write_hdmi(HDMI_GENERIC_CTRL, read_hdmi(HDMI_GENERIC_CTRL)
		| GENERIC_CTRL_AUDIO);
}


/*!	The AVI infoframe: RGB, 16:9 or 4:3 picture, the CEA mode if it is one. */
static void
write_avi_infoframe()
{
	const hdmi_mode& mode = sHdmi.mode;
	uint8 frame[17] = {};
	frame[0] = 0x82;	// type
	frame[1] = 2;		// version
	frame[2] = 13;		// length
	frame[4] = 0x10;	// RGB, active format present
	bool wide = mode.h_display * 3 > mode.v_display * 4 + mode.v_display / 2;
	frame[5] = (wide ? 0x20 : 0x10) | 0x08;	// picture aspect, same active
	frame[7] = mode.vic;
	write_infoframe(HDMI_AVI_INFOFRAME_HEADER, frame, sizeof(frame));
	write_hdmi(HDMI_AVI_INFOFRAME_CTRL, INFOFRAME_CTRL_ENABLE);
}


static status_t
start_hdmi(bool hdmiSink)
{
	const hdmi_mode& mode = sHdmi.mode;

	write_car(CAR_CLK_SOURCE_HDMI, CAR_SOURCE_PLL_D_OUT0);
	enable_block(CAR_BANK_H, CAR_HDMI_BIT, true);

	// Power the serializer's PLL up
	write_hdmi(HDMI_SOR_PLL0, read_hdmi(HDMI_SOR_PLL0) & ~SOR_PLL_PDBG);
	spin(20);
	write_hdmi(HDMI_SOR_PLL0, read_hdmi(HDMI_SOR_PLL0) & ~SOR_PLL_PWR);

	write_hdmi(HDMI_VSYNC_WINDOW, VSYNC_WINDOW_ENABLE
		| VSYNC_WINDOW_START(0x200) | VSYNC_WINDOW_END(0x210));
	// CEA modes on HDMI sinks have limited range RGB, DVI full range
	write_hdmi(HDMI_INPUT_CONTROL, HDMI_SOURCE_DISPLAY_B
		| (hdmiSink && mode.vic > 1 ? HDMI_VIDEO_RANGE_LIMITED : 0));

	// Reference clock in quarters of MHz
	uint32 quarters = mode.pixel_clock / 1000 * 4;
	write_hdmi(HDMI_SOR_REFCLK, SOR_REFCLK_DIV_INT(quarters >> 2)
		| SOR_REFCLK_DIV_FRAC(quarters));

	uint32 hBlank = mode.h_total - mode.h_display;
	uint32 control = HDMI_CTRL_REKEY(HDMI_REKEY)
		| HDMI_CTRL_MAX_AC_PACKET((hBlank - HDMI_MIN_H_BLANK) / 32);
	if (hdmiSink)
		control |= HDMI_CTRL_ENABLE;
	write_hdmi(HDMI_CTRL, control);
	if (hdmiSink) {
		write_avi_infoframe();
		setup_audio_packets();
	} else {
		write_hdmi(HDMI_AVI_INFOFRAME_CTRL, 0);
		write_hdmi(HDMI_AUDIO_INFOFRAME_CTRL, 0);
	}

	// TMDS settings of the Tegra 2: pre-emphasis above 27 MHz
	const tmds_settings& tmds = sHdmi.tmds;
	bool slow = mode.pixel_clock <= 27000;
	uint32 preEmphasis = slow ? 0 : tmds.pre_emphasis;
	write_hdmi(HDMI_SOR_PLL0, SOR_PLL_BG_V17_S(3) | SOR_PLL_ICHPMP(1)
		| SOR_PLL_RESISTORSEL | SOR_PLL_VCOCAP(slow ? 0 : tmds.vco_cap)
		| SOR_PLL_TX_REG_LOAD(3));
	write_hdmi(HDMI_SOR_PLL1, SOR_PLL_TMDS_TERM_ENABLE
		| (preEmphasis != 0 ? SOR_PLL_PE_EN : 0));
	write_hdmi(HDMI_PE_CURRENT, PE_CURRENT_ALL(preEmphasis));
	write_hdmi(HDMI_SOR_LANE_DRIVE_CURRENT,
		DRIVE_CURRENT_ALL(tmds.drive_current) | DRIVE_CURRENT_FUSE_OVERRIDE);

	write_hdmi(HDMI_SOR_SEQ_CTL, SOR_SEQ_PD_PC(8) | SOR_SEQ_PD_PC_ALT(8));
	uint32 instruction = SOR_SEQ_INST_WAIT_TIME(1) | SOR_SEQ_INST_WAIT_VSYNC
		| SOR_SEQ_INST_HALT | SOR_SEQ_INST_DRIVE_PWM_LOW;
	write_hdmi(HDMI_SOR_SEQ_INST(0), instruction);
	write_hdmi(HDMI_SOR_SEQ_INST(8), instruction);

	uint32 custom = read_hdmi(HDMI_SOR_CSTM);
	custom &= ~(SOR_CSTM_ROTCLK(0xf) | SOR_CSTM_LVDS_ENABLE
		| SOR_CSTM_MODE_MASK);
	custom |= SOR_CSTM_ROTCLK(2) | SOR_CSTM_PLLDIV | SOR_CSTM_MODE_TMDS;
	write_hdmi(HDMI_SOR_CSTM, custom);

	// Start the serializer
	write_hdmi(HDMI_SOR_PWR, SOR_PWR_NORMAL_STATE_PU | SOR_PWR_SETTING_NEW);
	write_hdmi(HDMI_SOR_PWR, SOR_PWR_NORMAL_STATE_PU);
	bigtime_t timeout = system_time() + 100000;
	while ((read_hdmi(HDMI_SOR_PWR) & SOR_PWR_SETTING_NEW) != 0) {
		if (system_time() > timeout) {
			ERROR("the serializer does not power up\n");
			return B_TIMED_OUT;
		}
		spin(10);
	}

	uint32 state = SOR_STATE_CRCMODE_COMPLETE | SOR_STATE_OWNER_HEAD0
		| SOR_STATE_SUBOWNER_BOTH | SOR_STATE_PROTOCOL_TMDS_A;
	if (!mode.h_sync_positive)
		state |= SOR_STATE_HSYNC_NEGATIVE;
	if (!mode.v_sync_positive)
		state |= SOR_STATE_VSYNC_NEGATIVE;
	write_hdmi(HDMI_SOR_STATE2, state);

	state = SOR_STATE_HEAD_OPMODE_AWAKE | SOR_STATE_ORMODE_NORMAL;
	write_hdmi(HDMI_SOR_STATE1, state);
	write_hdmi(HDMI_SOR_STATE0, 0);
	write_hdmi(HDMI_SOR_STATE0, SOR_STATE_UPDATE);
	write_hdmi(HDMI_SOR_STATE1, state | SOR_STATE_ATTACHED);
	write_hdmi(HDMI_SOR_STATE0, 0);

	// Display controller B feeds the HDMI block
	write_dc(DC_DISP_WIN_OPTIONS, HDMI_ENABLE);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_ACT_REQ);
	return B_OK;
}


static void
stop_hdmi()
{
	write_hdmi(HDMI_AVI_INFOFRAME_CTRL, 0);
	write_hdmi(HDMI_AUDIO_INFOFRAME_CTRL, 0);
	write_hdmi(HDMI_GENERIC_CTRL, 0);
	write_hdmi(HDMI_SOR_PLL0, read_hdmi(HDMI_SOR_PLL0) | SOR_PLL_PWR
		| SOR_PLL_PDBG);
	enable_block(CAR_BANK_H, CAR_HDMI_BIT, false);
}


//	#pragma mark - connect and disconnect


//!	Both locks must be held.
static void
disconnect()
{
	if (!sHdmi.active)
		return;

	stop_display_controller();
	stop_hdmi();
	write_car(CAR_PLLD_BASE, 0);
	set_hdmi_power(false);
	sHdmi.active = false;
	dprintf("tegra_dc: hdmi: screen unplugged\n");
}


/*!	Only the connect lock must be held: the screen may take seconds to
	answer, while the cursor and the video on the panel must go on.
*/
static void
connect()
{
	void* settings = load_driver_settings("tegra_dc");
	tmds_settings tmds = {};
	// "hdmi_output false" leaves the HDMI block off with a screen plugged in
	bool outputEnabled = get_driver_boolean_parameter(settings, "hdmi_output",
		true, true);
	mutex_lock(&sHdmi.lock);
	sHdmi.output_enabled = outputEnabled;
	mutex_unlock(&sHdmi.lock);
	if (!outputEnabled) {
		unload_driver_settings(settings);
		dprintf("tegra_dc: hdmi: output turned off in the settings\n");
		return;
	}
	// "hdmi_dvi true" sends plain DVI even to HDMI sinks
	tmds.force_dvi = get_driver_boolean_parameter(settings, "hdmi_dvi", false,
		true);
	tmds.pre_emphasis = min_c(strtoul(get_driver_parameter(settings,
		"hdmi_pre_emphasis", "12", "12"), NULL, 0), 0xfu);
		// 12 = 6 mA, as Linux has it for the Tegra 2
	tmds.drive_current = min_c(strtoul(get_driver_parameter(settings,
		"hdmi_drive_current", "15", "15"), NULL, 0), 0x3fu);
	const char* modeName = get_driver_parameter(settings, "hdmi_mode", NULL,
		NULL);
	tmds.force_720p = modeName != NULL && strcmp(modeName, "720p") == 0;
	tmds.preferred_mode = modeName != NULL
		&& strcmp(modeName, "preferred") == 0;
	tmds.hardware_cts = get_driver_boolean_parameter(settings, "hdmi_hw_cts",
		false, true);
	tmds.audio_auto = get_driver_boolean_parameter(settings,
		"hdmi_audio_auto", true, true);
	tmds.vco_cap = min_c(strtoul(get_driver_parameter(settings,
		"hdmi_vco_cap", "1", "1"), NULL, 0), 0xfu);
	unload_driver_settings(settings);

	status_t status = set_hdmi_power(true);
	if (status != B_OK) {
		ERROR("cannot power the HDMI block: %s\n", strerror(status));
		return;
	}

	// The screen may need a while after the hot plug line rises before it
	// answers on the DDC bus (a television took more than a second)
	uint8 edid[EDID_SIZE];
	uint32 edidSize = 0;
	for (int32 attempt = 0; attempt < 10; attempt++) {
		snooze(200000);
		setup_ddc();
		status = read_edid(edid, &edidSize);
		if (status == B_OK)
			break;
		ERROR("EDID attempt %" B_PRId32 ": %s, I2C status %#" B_PRIx32 "\n",
			attempt, strerror(status), sHdmi.i2c[I2C_INT_STATUS / 4]);
	}

	MutexLocker locker(sHdmi.lock);

	bool hdmiSink = true;
	sHdmi.tmds = tmds;
	sHdmi.mode = k720p;
	sHdmi.screen_name[0] = '\0';
	sHdmi.has_edid = status == B_OK;
	if (status == B_OK) {
		hdmiSink = is_hdmi_sink(edid, edidSize);
		hdmi_mode chosen;
		if (!tmds.force_720p && choose_mode(edid, edidSize,
				tmds.preferred_mode, chosen))
			sHdmi.mode = chosen;
		char name[14] = "";
		for (uint32 offset = 0x36; offset < 0x7e; offset += 18) {
			const uint8* descriptor = edid + offset;
			if (descriptor[0] == 0 && descriptor[1] == 0
				&& descriptor[3] == 0xfc) {
				for (int32 i = 0; i < 13; i++) {
					char c = descriptor[5 + i];
					name[i] = c == '\n' ? '\0' : c;
					if (c == '\n')
						break;
				}
				name[13] = '\0';
			}
		}
		dprintf("tegra_dc: hdmi: EDID of \"%s\", %s sink\n", name,
			hdmiSink ? "HDMI" : "DVI");
		strlcpy(sHdmi.screen_name, name, sizeof(sHdmi.screen_name));
	} else
		ERROR("no EDID (%s), trying 1280x720\n", strerror(status));

	sHdmi.hdmi_sink = hdmiSink;
	if (tmds.force_dvi)
		hdmiSink = false;
	sHdmi.sending_dvi = !hdmiSink;

	const hdmi_mode& mode = sHdmi.mode;
	status = set_pll_d(mode.pixel_clock);
	if (status != B_OK) {
		set_hdmi_power(false);
		return;
	}

	sHdmi.active = true;
	start_display_controller();
	status = start_hdmi(hdmiSink);
	if (status != B_OK) {
		disconnect();
		return;
	}

	dprintf("tegra_dc: hdmi: %ux%u, %" B_PRIu32 " kHz, totals %ux%u, VIC %u, "
		"%s, pre-emphasis %" B_PRIu32 ", drive %" B_PRIu32 ", VCO cap %"
		B_PRIu32 "%s%s\n", mode.h_display, mode.v_display, mode.pixel_clock,
		mode.h_total, mode.v_total, mode.vic, hdmiSink ? "HDMI" : "DVI",
		tmds.pre_emphasis, tmds.drive_current, tmds.vco_cap,
		tmds.hardware_cts ? ", hardware CTS" : "",
		tmds.audio_auto ? ", audio source auto" : "");
}


static status_t
hot_plug_thread(void*)
{
	bool plugged = false;
	int32 stable = 0;
	while (!sHdmi.quit) {
		bool now = screen_plugged();
		stable = now != plugged ? stable + 1 : 0;
		if (stable >= 2) {
			// the line kept its new level for two polls
			plugged = now;
			stable = 0;
			MutexLocker connectLocker(sHdmi.connect_lock);
			MutexLocker locker(sHdmi.lock);
			sHdmi.plugged = plugged;
			if (plugged) {
				locker.Unlock();
				connect();
			} else
				disconnect();
		}
		snooze(POLL_INTERVAL);
	}
	return B_OK;
}


//	#pragma mark - interface


static void
unmap_all()
{
	delete_area(sHdmi.hdmi_area);
	delete_area(sHdmi.dc_area);
	delete_area(sHdmi.i2c_area);
	delete_area(sHdmi.gpio_area);
	delete_area(sHdmi.car_area);
	sHdmi.hdmi_area = sHdmi.dc_area = sHdmi.i2c_area = sHdmi.gpio_area
		= sHdmi.car_area = -1;
}


status_t
hdmi_start(uint32 physical, uint16 width, uint16 height, uint32 colorDepth,
	uint32 bytesPerRow)
{
	memset(&sHdmi, 0, sizeof(sHdmi));
	sHdmi.thread = -1;
	sHdmi.output_enabled = true;

	// "hdmi false" in the driver settings leaves the HDMI block off
	void* settings = load_driver_settings("tegra_dc");
	bool enabled = get_driver_boolean_parameter(settings, "hdmi", true, true);
	unload_driver_settings(settings);
	if (!enabled)
		return B_OK;

	sHdmi.car_area = sHdmi.gpio_area = sHdmi.i2c_area = sHdmi.dc_area
		= sHdmi.hdmi_area = -1;
	mutex_init(&sHdmi.connect_lock, "tegra_dc hdmi connect");
	mutex_init(&sHdmi.lock, "tegra_dc hdmi");
	sHdmi.physical = physical;
	sHdmi.width = width;
	sHdmi.height = height;
	sHdmi.color_depth = colorDepth;
	sHdmi.bytes_per_row = bytesPerRow;

	sHdmi.car = map_registers("tegra_dc hdmi car", TEGRA20_CAR_BASE,
		B_PAGE_SIZE, &sHdmi.car_area);
	sHdmi.gpio = map_registers("tegra_dc hdmi gpio", TEGRA20_GPIO_BASE,
		B_PAGE_SIZE, &sHdmi.gpio_area);
	sHdmi.i2c = map_registers("tegra_dc ddc", TEGRA20_I2C2_BASE & ~0xfff,
		B_PAGE_SIZE, &sHdmi.i2c_area);
	sHdmi.dc = map_registers("tegra_dc b registers", TEGRA20_DC_B_BASE,
		TEGRA20_DC_SIZE, &sHdmi.dc_area);
	sHdmi.hdmi = map_registers("tegra_dc hdmi registers", TEGRA20_HDMI_BASE,
		HDMI_SIZE, &sHdmi.hdmi_area);
	if (sHdmi.car == NULL || sHdmi.gpio == NULL || sHdmi.i2c == NULL
		|| sHdmi.dc == NULL || sHdmi.hdmi == NULL) {
		unmap_all();
		mutex_destroy(&sHdmi.lock);
		mutex_destroy(&sHdmi.connect_lock);
		return B_NO_MEMORY;
	}
	sHdmi.i2c += (TEGRA20_I2C2_BASE & 0xfff) / 4;

	setup_hot_plug_pin();
	sHdmi.thread = spawn_kernel_thread(&hot_plug_thread, "tegra_dc hot plug",
		B_LOW_PRIORITY, NULL);
	if (sHdmi.thread < 0) {
		status_t status = sHdmi.thread;
		unmap_all();
		mutex_destroy(&sHdmi.lock);
		mutex_destroy(&sHdmi.connect_lock);
		return status;
	}
	resume_thread(sHdmi.thread);
	return B_OK;
}


void
hdmi_stop()
{
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	sHdmi.quit = true;
	status_t result;
	wait_for_thread(sHdmi.thread, &result);
	sHdmi.thread = -1;

	mutex_lock(&sHdmi.connect_lock);
	mutex_lock(&sHdmi.lock);
	disconnect();
	unmap_all();
	mutex_destroy(&sHdmi.lock);
	mutex_destroy(&sHdmi.connect_lock);
}


void
hdmi_set_source(uint32 colorDepth, uint32 bytesPerRow)
{
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	MutexLocker locker(sHdmi.lock);
	sHdmi.color_depth = colorDepth;
	sHdmi.bytes_per_row = bytesPerRow;
	if (sHdmi.active)
		program_mirror_window();
}


void
hdmi_set_overlay(const hdmi_overlay& overlay)
{
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	MutexLocker locker(sHdmi.lock);
	sHdmi.overlay = overlay;
	if (sHdmi.active)
		program_overlay_window();
}


void
hdmi_get_status(tegra_dc_hdmi_status& status)
{
	memset(&status, 0, sizeof(status));
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	MutexLocker locker(sHdmi.lock);
	status.available = true;
	status.plugged = sHdmi.plugged;
	status.active = sHdmi.active;
	status.enabled = sHdmi.output_enabled;
	status.video = sHdmi.video.enabled;
	status.has_edid = sHdmi.has_edid;
	status.hdmi_sink = sHdmi.hdmi_sink;
	status.dvi = sHdmi.sending_dvi;
	strlcpy(status.screen_name, sHdmi.screen_name,
		sizeof(status.screen_name));
	if (sHdmi.active) {
		status.width = sHdmi.mode.h_display;
		status.height = sHdmi.mode.v_display;
		status.pixel_clock = sHdmi.mode.pixel_clock;
		status.h_total = sHdmi.mode.h_total;
		status.v_total = sHdmi.mode.v_total;
	}
}


void
hdmi_reconnect()
{
	if (sHdmi.thread <= 0)
		return;

	MutexLocker connectLocker(sHdmi.connect_lock);
	MutexLocker locker(sHdmi.lock);
	disconnect();
	bool plugged = sHdmi.plugged;
	locker.Unlock();
	if (plugged)
		connect();
}


static void
set_video_locked(const hdmi_video& video)
{
	bool changed = video.enabled != sHdmi.video.enabled;
	sHdmi.video = video;
	if (!sHdmi.active)
		return;
	if (changed) {
		program_mirror_window();
		program_cursor_window();
	}
	program_overlay_window();
}


void
hdmi_set_video(const hdmi_video& video)
{
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	MutexLocker locker(sHdmi.lock);
	set_video_locked(video);
}


/*!	Waits until window B shows what it was last set to: that happens at the
	next frame boundary, and until then it reads the buffer from before.
*/
void
hdmi_wait_for_video()
{
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	bigtime_t timeout = system_time() + 100000;
	while (system_time() < timeout) {
		MutexLocker locker(sHdmi.lock);
		if (!sHdmi.active
			|| (read_dc(DC_CMD_STATE_CONTROL) & STATE_WIN_B_ACT_REQ) == 0) {
			return;
		}
		locker.Unlock();
		snooze(1000);
	}
}


/*!	The buffer is about to be freed: stops showing it, and returns once it is
	not read any more.
*/
void
hdmi_release_buffer(uint32 physical)
{
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	MutexLocker locker(sHdmi.lock);
	if (sHdmi.video.enabled && sHdmi.video.physical == physical) {
		hdmi_video off = {};
		set_video_locked(off);
	}
	if (sHdmi.overlay.visible && sHdmi.overlay.physical == physical) {
		sHdmi.overlay.visible = false;
		if (sHdmi.active)
			program_overlay_window();
	}
	locker.Unlock();

	hdmi_wait_for_video();
}


void
hdmi_set_cursor(bool visible, uint32 physical, int32 x, int32 y,
	uint32 width, uint32 height, uint32 skipX, uint32 skipY)
{
	// thread ids are positive; before hdmi_start() it is 0
	if (sHdmi.thread <= 0)
		return;

	MutexLocker locker(sHdmi.lock);
	auto& cursor = sHdmi.cursor;
	cursor.visible = visible;
	cursor.physical = physical;
	cursor.x = x;
	cursor.y = y;
	cursor.width = width;
	cursor.height = height;
	cursor.skip_x = skipX;
	cursor.skip_y = skipY;
	if (sHdmi.active)
		program_cursor_window();
}
