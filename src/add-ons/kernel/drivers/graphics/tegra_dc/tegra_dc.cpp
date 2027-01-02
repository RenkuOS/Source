/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Driver for the display controller of the NVIDIA Tegra 2 (Tegra20), as in
	the Toshiba AC100. Register descriptions come from the Tegra 2 Technical
	Reference Manual, chapter 29 "Display Controller".

	The firmware (U-Boot) has set the panel up: clocks, pins, timings and
	window A scanning out a 16 bit frame buffer from memory it reserved. This
	driver keeps all of that and only changes window A: its pixel format and
	line stride, to offer 32 bit as well as 16 bit. It also takes the vertical
	blank interrupt for the retrace semaphore.

	The driver only publishes its device when it finds this state. Otherwise
	app_server keeps using the generic frame buffer driver.

	While the screen sleeps (any DPMS mode but on), the backlight is off,
	window A stops reading the frame buffer and, if the device tree names the
	GPIO that switches the panel's supply, the panel is switched off too
	(about 0.9 W on the AC100). The display controller keeps running, so the
	vertical blank interrupt and the retrace semaphore go on. The setting
	"panel_power_off false" in ~/config/settings/kernel/drivers/tegra_dc
	keeps the panel powered.
*/


#include <stdio.h>
#include <string.h>

#include <KernelExport.h>
#include <OS.h>
#include <boot_item.h>
#include <driver_settings.h>
#include <frame_buffer_console.h>
#include <graphic_driver.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <team.h>
#include <vm/vm.h>

#include <gpio/tegra.h>
#include <libfdt.h>

#include "gr2d.h"
#include "tegra_dc_info.h"


//#define TRACE_TEGRA_DC
#ifdef TRACE_TEGRA_DC
#	define TRACE(x...) dprintf("tegra_dc: " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...) dprintf("tegra_dc: " x)


extern void* gFDT;


#define VESA_EDID_BOOT_INFO			"vesa_edid/v1"

#define TEGRA20_CAR_BASE			0x60006000
#define CAR_RST_DEVICES_L			0x004
#define CAR_CLK_OUT_ENB_L			0x010
#define CAR_DISP1_BIT				(1u << 27)
#define CAR_PWM_BIT					(1u << 17)

// The panel backlight: channel 0 of the PWM controller. The embedded
// controller driver (nvec) changes it too, for the brightness keys and the
// lid; the register itself is the state both start from.
#define TEGRA20_PWM_BASE			0x7000a000
#define PWM_ENABLE					(1u << 31)
#define PWM_DUTY_SHIFT				16
#define PWM_DUTY_MASK				(0x1ffu << 16)	// 0 - 256

#define TEGRA20_DC_A_BASE			0x54200000
#define TEGRA20_DC_SIZE				0x10000
#define TEGRA20_DC_A_INTERRUPT		(32 + 73)

// The memory the firmware reserved for its frame buffer. The kernel keeps
// it out of its free memory, up to its last 192KB (the physical page pool).
#define SCANOUT_BASE				0x1f800000
#define SCANOUT_SIZE				0x500000

// The cursor image, 64x64 B8G8R8A8, after room for a 32 bit frame buffer
#define CURSOR_OFFSET				0x400000
#define CURSOR_BYTES_PER_ROW		(TEGRA_DC_CURSOR_SIZE * 4)

#define PANEL_WIDTH					1024
#define PANEL_HEIGHT				600

// Display controller registers, word offsets (TRM 29.7 - 29.15)
#define DC_CMD_INT_STATUS			0x037
#define DC_CMD_INT_MASK				0x038
#define DC_CMD_INT_ENABLE			0x039
#define DC_CMD_INT_TYPE				0x03a
#define DC_CMD_INT_POLARITY			0x03b
#define DC_CMD_STATE_CONTROL		0x041
#define DC_DISP_MEM_HIGH_PRIORITY	0x403
#define DC_DISP_MEM_HIGH_PRIORITY_TIMER	0x404
#define DC_DISP_SYNC_WIDTH			0x407
#define DC_DISP_BACK_PORCH			0x408
#define DC_DISP_DISP_ACTIVE			0x409
#define DC_DISP_FRONT_PORCH			0x40a
#define DC_DISP_DISP_CLOCK_CONTROL	0x42e
#define DC_DISP_DATA_ENABLE_OPTIONS	0x432

#define INT_V_BLANK					(1u << 2)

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

#define WIN_OPTIONS					0x700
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
#define WIN_BLEND_NOKEY				0x70f
#define WIN_BLEND_1WIN				0x710
#define WIN_BLEND_2WIN_X			0x711	// A: with B, C: with A
#define WIN_BLEND_2WIN_Y			0x712	// A: with C, C: with B
#define WIN_BLEND_3WIN				0x713
#define WINBUF_START_ADDR			0x800
#define WINBUF_ADDR_H_OFFSET		0x806
#define WINBUF_ADDR_V_OFFSET		0x808

#define DDA_INCREMENT_1_TO_1		0x10001000

// Blend control (TRM 29.10.18 - 29.10.21)
#define BLEND_WEIGHT1(x)			((uint32)(x) << 16)
#define BLEND_WEIGHT0(x)			((uint32)(x) << 8)
#define BLEND_CONTROL_FIX			(0u << 2)
#define BLEND_CONTROL_ALPHA			(1u << 2)
#define BLEND_CONTROL_DEPENDENT		(2u << 2)

#define WIN_OPTIONS_COLOR_EXPAND	(1u << 6)

#define WIN_OPTIONS_ENABLE			(1u << 30)

#define COLOR_DEPTH_B5G6R5			6
#define COLOR_DEPTH_B8G8R8A8		12

// The pixel clock: PLL_P divided by the shift clock divider
#define PLL_P_KHZ					216000


struct tegra_dc_device {
	mutex				lock;
	int32				open_count;

	area_id				registers_area;
	volatile uint32*	registers;

	area_id				scanout_area;
	uint8*				scanout;

	uint32				scanout_bytes_per_row;
		// the shared info can be written by userland

	area_id				shared_area;
	tegra_dc_shared_info* shared_info;

	area_id				pwm_area;
	volatile uint32*	pwm;
	uint32				saved_pwm;		// the duty, while the screen sleeps

	// the GPIO switching the panel's supply, if the device tree names one
	tegra_gpio_interface* gpio;
	int32				panel_power_pin;
	bool				panel_power_high;	// level that switches it on
	bool				panel_asleep;		// window A parked, panel off

	// hardware cursor, on window C
	bool				cursor_ready;	// window C and blending set up
	bool				cursor_shown;
	int32				cursor_x;		// hot spot on screen
	int32				cursor_y;
	uint16				cursor_width;
	uint16				cursor_height;
	uint16				cursor_hot_x;
	uint16				cursor_hot_y;
};


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = { TEGRA_DC_DEVICE_NAME, NULL };
static tegra_dc_device sDevice;


static inline uint32
read_dc(uint32 word)
{
	return sDevice.registers[word];
}


static inline void
write_dc(uint32 word, uint32 value)
{
	sDevice.registers[word] = value;
}


/*!	Selects the window whose registers the window register offsets reach.
	Window A stays selected otherwise, as the firmware left it.
*/
static inline void
select_window(uint32 select)
{
	write_dc(DC_CMD_DISPLAY_WINDOW_HEADER, select);
}


static volatile uint32*
map_registers(const char* name, phys_addr_t base, size_t size, area_id* _area)
{
	void* address;
	*_area = map_physical_memory(name, base, size, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
	return *_area >= 0 ? (volatile uint32*)address : NULL;
}


/*!	Reads the panel timing the firmware programmed. The front porch register
	holds one less than the front porch (as U-Boot programs it; it makes the
	frame rate come out at the panel's 60 Hz).
*/
static void
read_timing(display_timing& timing)
{
	uint32 syncWidth = read_dc(DC_DISP_SYNC_WIDTH);
	uint32 backPorch = read_dc(DC_DISP_BACK_PORCH);
	uint32 active = read_dc(DC_DISP_DISP_ACTIVE);
	uint32 frontPorch = read_dc(DC_DISP_FRONT_PORCH);
	uint32 clockControl = read_dc(DC_DISP_DISP_CLOCK_CONTROL);

	timing.h_display = active & 0xffff;
	timing.h_sync_start = timing.h_display + (frontPorch & 0xffff) + 1;
	timing.h_sync_end = timing.h_sync_start + (syncWidth & 0xffff);
	timing.h_total = timing.h_sync_end + (backPorch & 0xffff);

	timing.v_display = active >> 16;
	timing.v_sync_start = timing.v_display + (frontPorch >> 16) + 1;
	timing.v_sync_end = timing.v_sync_start + (syncWidth >> 16);
	timing.v_total = timing.v_sync_end + (backPorch >> 16);

	// Shift clock divider n: the pixel clock is the source / (n / 2 + 1)
	uint32 divider = clockControl & 0xff;
	timing.pixel_clock = PLL_P_KHZ * 2 / (divider + 2);
	timing.flags = 0;
}


static void
fill_mode(display_mode& mode, color_space space)
{
	memset(&mode, 0, sizeof(display_mode));
	mode.timing = sDevice.shared_info->timing;
	mode.space = space;
	mode.virtual_width = PANEL_WIDTH;
	mode.virtual_height = PANEL_HEIGHT;
	mode.flags = B_8_BIT_DAC | B_PARALLEL_ACCESS | B_HARDWARE_CURSOR;
	if (sDevice.shared_info->has_backlight)
		mode.flags |= B_DPMS;
}


/*!	Moves a window register change from the assembly copy through the armed
	copy to the active one. The two steps have to be separate writes (TRM
	29.7.28); the second one takes effect at the next frame boundary.
*/
static status_t
commit_window_a()
{
	write_dc(DC_CMD_STATE_CONTROL, STATE_WIN_A_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_WIN_A_ACT_REQ);

	bigtime_t timeout = system_time() + 100000;
	while ((read_dc(DC_CMD_STATE_CONTROL) & STATE_WIN_A_ACT_REQ) != 0) {
		if (system_time() > timeout)
			return B_TIMED_OUT;
		snooze(1000);
	}
	return B_OK;
}


static status_t
program_display_mode(const display_mode& mode)
{
	uint32 bytesPerPixel;
	uint32 colorDepth;
	uint32 kdlDepth;
	switch (mode.space) {
		case B_RGB16:
			bytesPerPixel = 2;
			colorDepth = COLOR_DEPTH_B5G6R5;
			kdlDepth = 16;
			break;
		case B_RGB32:
		case B_RGBA32:
			bytesPerPixel = 4;
			colorDepth = COLOR_DEPTH_B8G8R8A8;
			kdlDepth = 32;
			break;
		default:
			return B_BAD_VALUE;
	}
	if (mode.virtual_width != PANEL_WIDTH
		|| mode.virtual_height != PANEL_HEIGHT
		|| mode.timing.h_display != PANEL_WIDTH
		|| mode.timing.v_display != PANEL_HEIGHT) {
		return B_BAD_VALUE;
	}

	uint32 bytesPerRow = PANEL_WIDTH * bytesPerPixel;
	if (bytesPerRow * PANEL_HEIGHT > SCANOUT_SIZE)
		return B_BAD_VALUE;

	// Start from a black screen: app_server draws everything again
	memset(sDevice.scanout, 0, bytesPerRow * PANEL_HEIGHT);

	select_window(WINDOW_A_SELECT);
	uint32 options = read_dc(WIN_OPTIONS) | WIN_OPTIONS_ENABLE;
	if (bytesPerPixel == 2)
		options |= WIN_OPTIONS_COLOR_EXPAND;
	else
		options &= ~WIN_OPTIONS_COLOR_EXPAND;

	write_dc(WIN_COLOR_DEPTH, colorDepth);
	write_dc(WIN_OPTIONS, options);
	write_dc(WIN_POSITION, 0);
	write_dc(WIN_SIZE, (PANEL_HEIGHT << 16) | PANEL_WIDTH);
	write_dc(WIN_PRESCALED_SIZE, (PANEL_HEIGHT << 16) | bytesPerRow);
	write_dc(WIN_H_INITIAL_DDA, 0);
	write_dc(WIN_V_INITIAL_DDA, 0);
	write_dc(WIN_DDA_INCREMENT, DDA_INCREMENT_1_TO_1);
	write_dc(WIN_LINE_STRIDE, bytesPerRow);
	write_dc(WINBUF_START_ADDR, SCANOUT_BASE);
	write_dc(WINBUF_ADDR_H_OFFSET, 0);
	write_dc(WINBUF_ADDR_V_OFFSET, 0);

	status_t status = commit_window_a();
	if (status != B_OK) {
		ERROR("window A did not take the new mode\n");
		return status;
	}

	tegra_dc_shared_info& info = *sDevice.shared_info;
	fill_mode(info.current_mode, (color_space)mode.space);
	info.bytes_per_row = bytesPerRow;
	sDevice.scanout_bytes_per_row = bytesPerRow;

	// The kernel debugger writes the screen too
	frame_buffer_update((addr_t)sDevice.scanout, PANEL_WIDTH, PANEL_HEIGHT,
		kdlDepth, bytesPerRow);

	dprintf("tegra_dc: %dx%d, %" B_PRIu32 " bits per pixel\n", PANEL_WIDTH,
		PANEL_HEIGHT, kdlDepth);
	return B_OK;
}


//	#pragma mark - backlight


static bool
pwm_running()
{
	area_id area;
	volatile uint32* car = map_registers("tegra car", TEGRA20_CAR_BASE,
		B_PAGE_SIZE, &area);
	if (car == NULL)
		return false;
	bool running = (car[CAR_CLK_OUT_ENB_L / 4] & CAR_PWM_BIT) != 0
		&& (car[CAR_RST_DEVICES_L / 4] & CAR_PWM_BIT) == 0;
	delete_area(area);
	return running;
}


static uint32
backlight_duty()
{
	uint32 pwm = *sDevice.pwm;
	if ((pwm & PWM_ENABLE) == 0)
		return 0;
	return (pwm & PWM_DUTY_MASK) >> PWM_DUTY_SHIFT;
}


static status_t
set_backlight_duty(uint32 duty)
{
	if (duty < 1 || duty > 256)
		return B_BAD_VALUE;
	if (sDevice.shared_info->dpms_mode != B_DPMS_ON) {
		// takes effect when the screen wakes up
		sDevice.saved_pwm = duty << PWM_DUTY_SHIFT;
		return B_OK;
	}
	*sDevice.pwm = (*sDevice.pwm & ~PWM_DUTY_MASK) | PWM_ENABLE
		| (duty << PWM_DUTY_SHIFT);
	return B_OK;
}


//	#pragma mark - panel power


/*!	Finds the GPIO of the regulator the panel's "power-supply" names, as in
	the AC100's device tree: a "regulator-fixed" with "gpio" on the Tegra
	GPIO controller ("+3VS,vdd_pnl", GPIO A4). Returns the pin, or -1.
*/
static int32
find_panel_power_pin(bool& activeHigh)
{
	if (gFDT == NULL)
		return -1;

	int panel = fdt_path_offset(gFDT, "/panel");
	if (panel < 0)
		return -1;
	int length;
	const fdt32_t* supply = (const fdt32_t*)fdt_getprop(gFDT, panel,
		"power-supply", &length);
	if (supply == NULL || length < (int)sizeof(fdt32_t))
		return -1;
	int regulator = fdt_node_offset_by_phandle(gFDT, fdt32_to_cpu(*supply));
	if (regulator < 0
		|| fdt_node_check_compatible(gFDT, regulator, "regulator-fixed") != 0)
		return -1;

	// <&gpio pin flags>
	const fdt32_t* gpio = (const fdt32_t*)fdt_getprop(gFDT, regulator, "gpio",
		&length);
	if (gpio == NULL || length < 3 * (int)sizeof(fdt32_t))
		return -1;
	int controller = fdt_node_offset_by_phandle(gFDT, fdt32_to_cpu(gpio[0]));
	if (controller < 0 || fdt_node_check_compatible(gFDT, controller,
			"nvidia,tegra20-gpio") != 0) {
		return -1;
	}
	uint32 pin = fdt32_to_cpu(gpio[1]);
	if (pin >= TEGRA_GPIO_PIN_COUNT)
		return -1;

	// a fixed regulator is active low unless it says otherwise
	activeHigh = fdt_getprop(gFDT, regulator, "enable-active-high", NULL)
		!= NULL;
	return pin;
}


/*!	Takes the GPIO of the panel's supply, if there is one and switching the
	panel off is not disabled. It stays on, as the firmware left it.
*/
static void
init_panel_power()
{
	sDevice.panel_power_pin = -1;
	sDevice.panel_asleep = false;

	void* settings = load_driver_settings("tegra_dc");
	bool enabled = get_driver_boolean_parameter(settings, "panel_power_off",
		true, true);
	unload_driver_settings(settings);
	if (!enabled)
		return;

	bool activeHigh;
	int32 pin = find_panel_power_pin(activeHigh);
	if (pin < 0)
		return;
	if (get_module(TEGRA_GPIO_MODULE_NAME, (module_info**)&sDevice.gpio)
			!= B_OK) {
		sDevice.gpio = NULL;
		return;
	}
	if (sDevice.gpio->acquire(pin, "tegra_dc") != B_OK
		|| sDevice.gpio->configure_output(pin, activeHigh) != B_OK) {
		ERROR("cannot take the panel power GPIO %" B_PRId32 "\n", pin);
		sDevice.gpio->release(pin, "tegra_dc");
		put_module(TEGRA_GPIO_MODULE_NAME);
		sDevice.gpio = NULL;
		return;
	}
	sDevice.panel_power_pin = pin;
	sDevice.panel_power_high = activeHigh;
}


static void
uninit_panel_power()
{
	if (sDevice.gpio == NULL)
		return;
	if (sDevice.panel_power_pin >= 0)
		sDevice.gpio->release(sDevice.panel_power_pin, "tegra_dc");
	put_module(TEGRA_GPIO_MODULE_NAME);
	sDevice.gpio = NULL;
	sDevice.panel_power_pin = -1;
}


/*!	Stops window A reading the frame buffer, then switches the panel's supply
	off. The backlight must be off already. The display controller keeps its
	timing, and with it the vertical blank interrupt.
*/
static void
panel_sleep()
{
	if (sDevice.panel_asleep)
		return;

	select_window(WINDOW_A_SELECT);
	write_dc(WIN_OPTIONS, read_dc(WIN_OPTIONS) & ~WIN_OPTIONS_ENABLE);
	commit_window_a();

	// the controller sends the background color from the next frame on
	snooze(20000);
	if (sDevice.panel_power_pin >= 0) {
		sDevice.gpio->write(sDevice.panel_power_pin,
			!sDevice.panel_power_high);
	}
	sDevice.panel_asleep = true;
}


/*!	Powers the panel, gives it valid frames again, and waits until it shows
	them, before the backlight goes on.
*/
static void
panel_wake()
{
	if (!sDevice.panel_asleep)
		return;

	if (sDevice.panel_power_pin >= 0) {
		sDevice.gpio->write(sDevice.panel_power_pin,
			sDevice.panel_power_high);
		// the supply rises and the panel starts up
		snooze(50000);
	}

	select_window(WINDOW_A_SELECT);
	write_dc(WIN_OPTIONS, read_dc(WIN_OPTIONS) | WIN_OPTIONS_ENABLE);
	commit_window_a();

	// a few frames, so that the backlight does not show the panel starting
	snooze(50000);
	sDevice.panel_asleep = false;
}


/*!	The panel has no power saving modes of its own: all of them switch the
	backlight off, stop window A and the panel (see panel_sleep()), and on
	again as it was.
*/
static status_t
set_screen_power(uint32 mode)
{
	uint32& current = sDevice.shared_info->dpms_mode;
	if (mode != B_DPMS_ON && mode != B_DPMS_STAND_BY && mode != B_DPMS_SUSPEND
		&& mode != B_DPMS_OFF) {
		return B_BAD_VALUE;
	}
	if (mode == current)
		return B_OK;

	// The screen sleeps with the duty at 0 and gets its duty back when it
	// wakes. The enable bit belongs to the lid (nvec switches it off while
	// the lid is closed): if both saved and restored the whole register, a
	// screen that went to sleep with the lid closed woke up with the
	// backlight off for good.
	if (current == B_DPMS_ON) {
		sDevice.saved_pwm = *sDevice.pwm & PWM_DUTY_MASK;
		*sDevice.pwm &= ~PWM_DUTY_MASK;
		panel_sleep();
	} else if (mode == B_DPMS_ON) {
		panel_wake();
		*sDevice.pwm = (*sDevice.pwm & ~PWM_DUTY_MASK) | sDevice.saved_pwm;
	}

	current = mode;
	return B_OK;
}


//	#pragma mark - cursor


/*!	The cursor is window C, the top window: a 64x64 B8G8R8A8 image blended
	with its alpha over window A. Linux does the same on the Tegra 2, whose
	own hardware cursor only has two colors.
*/
static void
setup_cursor_window()
{
	select_window(WINDOW_C_SELECT);
	write_dc(WIN_OPTIONS, 0);
	write_dc(WIN_COLOR_DEPTH, COLOR_DEPTH_B8G8R8A8);
	write_dc(WIN_H_INITIAL_DDA, 0);
	write_dc(WIN_V_INITIAL_DDA, 0);
	write_dc(WIN_DDA_INCREMENT, DDA_INCREMENT_1_TO_1);
	write_dc(WIN_LINE_STRIDE, CURSOR_BYTES_PER_ROW);
	write_dc(WIN_BUF_STRIDE, 0);
	write_dc(WIN_BUFFER_ADDR_MODE, 0);
	write_dc(WINBUF_START_ADDR, SCANOUT_BASE + CURSOR_OFFSET);

	// Window C by the alpha of its pixels, wherever it is
	const uint32 alpha = BLEND_CONTROL_ALPHA | BLEND_WEIGHT1(255)
		| BLEND_WEIGHT0(255);
	write_dc(WIN_BLEND_NOKEY, BLEND_WEIGHT1(255) | BLEND_WEIGHT0(255));
	write_dc(WIN_BLEND_1WIN, alpha);
	write_dc(WIN_BLEND_2WIN_X, alpha);
	write_dc(WIN_BLEND_2WIN_Y, alpha);
	write_dc(WIN_BLEND_3WIN, alpha);

	// Window A takes what window C leaves
	select_window(WINDOW_A_SELECT);
	write_dc(WIN_BLEND_2WIN_Y, BLEND_CONTROL_DEPENDENT);
	write_dc(WIN_BLEND_3WIN, BLEND_CONTROL_DEPENDENT);

	// High priority memory requests for window C too, as U-Boot set them for
	// window A
	write_dc(DC_DISP_MEM_HIGH_PRIORITY,
		(read_dc(DC_DISP_MEM_HIGH_PRIORITY) & ~(0x7fu << 16)) | (0x20u << 16));
	write_dc(DC_DISP_MEM_HIGH_PRIORITY_TIMER,
		(read_dc(DC_DISP_MEM_HIGH_PRIORITY_TIMER) & ~(0x3fu << 16))
			| (1u << 16));

	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_UPDATE | STATE_WIN_A_UPDATE
		| STATE_WIN_C_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_GENERAL_ACT_REQ | STATE_WIN_A_ACT_REQ
		| STATE_WIN_C_ACT_REQ);

	sDevice.cursor_ready = true;
}


/*!	Places window C over the cursor image. A window must lie inside the
	active display, and its position cannot be negative: a cursor partly
	off the screen is cropped, by starting to read the image further in.
	The change takes effect at the next frame.
*/
static void
update_cursor_window()
{
	int32 left = sDevice.cursor_x - sDevice.cursor_hot_x;
	int32 top = sDevice.cursor_y - sDevice.cursor_hot_y;
	int32 right = left + sDevice.cursor_width;
	int32 bottom = top + sDevice.cursor_height;

	int32 skipX = left < 0 ? -left : 0;
	int32 skipY = top < 0 ? -top : 0;
	if (right > PANEL_WIDTH)
		right = PANEL_WIDTH;
	if (bottom > PANEL_HEIGHT)
		bottom = PANEL_HEIGHT;
	left += skipX;
	top += skipY;

	bool visible = sDevice.cursor_shown && right > left && bottom > top;

	select_window(WINDOW_C_SELECT);
	if (!visible) {
		write_dc(WIN_OPTIONS, 0);
	} else {
		uint32 width = right - left;
		uint32 height = bottom - top;
		write_dc(WIN_POSITION, (top << 16) | left);
		write_dc(WIN_SIZE, (height << 16) | width);
		write_dc(WIN_PRESCALED_SIZE, (height << 16) | (width * 4));
		write_dc(WINBUF_ADDR_H_OFFSET, skipX * 4);
		write_dc(WINBUF_ADDR_V_OFFSET, skipY);
		write_dc(WIN_OPTIONS, WIN_OPTIONS_ENABLE);
	}
	select_window(WINDOW_A_SELECT);

	write_dc(DC_CMD_STATE_CONTROL, STATE_WIN_C_UPDATE);
	read_dc(DC_CMD_STATE_CONTROL);
	write_dc(DC_CMD_STATE_CONTROL, STATE_WIN_C_ACT_REQ);
}


static status_t
load_cursor_image(const tegra_dc_cursor_bitmap& cursor)
{
	if (cursor.width == 0 || cursor.height == 0
		|| cursor.width > TEGRA_DC_CURSOR_SIZE
		|| cursor.height > TEGRA_DC_CURSOR_SIZE
		|| cursor.hot_x >= cursor.width || cursor.hot_y >= cursor.height
		|| cursor.bytes_per_row < cursor.width * 4u) {
		return B_BAD_VALUE;
	}

	// Copy the image row by row, transparent around it
	uint8* image = sDevice.scanout + CURSOR_OFFSET;
	uint8 row[CURSOR_BYTES_PER_ROW];
	for (uint32 y = 0; y < TEGRA_DC_CURSOR_SIZE; y++) {
		memset(row, 0, sizeof(row));
		if (y < cursor.height
			&& user_memcpy(row, (const uint8*)cursor.bits
				+ y * cursor.bytes_per_row, cursor.width * 4) != B_OK) {
			return B_BAD_ADDRESS;
		}
		memcpy(image + y * CURSOR_BYTES_PER_ROW, row, sizeof(row));
	}

	if (!sDevice.cursor_ready)
		setup_cursor_window();

	sDevice.cursor_width = cursor.width;
	sDevice.cursor_height = cursor.height;
	sDevice.cursor_hot_x = cursor.hot_x;
	sDevice.cursor_hot_y = cursor.hot_y;
	update_cursor_window();
	return B_OK;
}


//	#pragma mark - interrupts


static int32
vblank_interrupt(void* data)
{
	uint32 status = read_dc(DC_CMD_INT_STATUS);
	if (status == 0)
		return B_UNHANDLED_INTERRUPT;

	// write 1 to clear
	write_dc(DC_CMD_INT_STATUS, status);
	if ((status & INT_V_BLANK) == 0)
		return B_HANDLED_INTERRUPT;

	sDevice.shared_info->vblank_count++;

	// Wake whoever waits for the retrace, without letting the count grow
	sem_id sem = sDevice.shared_info->vblank_sem;
	int32 count;
	if (get_sem_count(sem, &count) == B_OK && count < 0) {
		release_sem_etc(sem, -count, B_DO_NOT_RESCHEDULE);
		return B_INVOKE_SCHEDULER;
	}
	return B_HANDLED_INTERRUPT;
}


static void
enable_vblank_interrupt(bool enable)
{
	// The driver owns all the display controller interrupts. Start from all
	// of them off and nothing pending, then enable V_BLANK: edge triggered,
	// default polarity.
	write_dc(DC_CMD_INT_MASK, 0);
	write_dc(DC_CMD_INT_ENABLE, 0);
	write_dc(DC_CMD_INT_STATUS, 0xffffffff);
	write_dc(DC_CMD_INT_TYPE, 0);
	write_dc(DC_CMD_INT_POLARITY, 0);

	if (enable) {
		// A set mask bit lets the interrupt through
		write_dc(DC_CMD_INT_ENABLE, INT_V_BLANK);
		write_dc(DC_CMD_INT_MASK, INT_V_BLANK);
	}
}


static void
uninit_device()
{
	// leave the screen on, for the frame buffer console and whoever comes
	// next
	if (sDevice.panel_asleep) {
		panel_wake();
		if (sDevice.pwm != NULL) {
			*sDevice.pwm = (*sDevice.pwm & ~PWM_DUTY_MASK)
				| sDevice.saved_pwm;
		}
	}
	uninit_panel_power();

	if (sDevice.shared_info != NULL) {
		enable_vblank_interrupt(false);
		remove_io_interrupt_handler(TEGRA20_DC_A_INTERRUPT, vblank_interrupt,
			NULL);
		delete_sem(sDevice.shared_info->vblank_sem);
	}
	delete_area(sDevice.pwm_area);
	delete_area(sDevice.shared_area);
	delete_area(sDevice.scanout_area);
	delete_area(sDevice.registers_area);
	sDevice.shared_area = sDevice.scanout_area = sDevice.registers_area = -1;
	sDevice.pwm_area = -1;
	sDevice.pwm = NULL;
	sDevice.shared_info = NULL;
	sDevice.scanout = NULL;
	sDevice.registers = NULL;
}


static status_t
init_device()
{
	sDevice.registers = map_registers("tegra_dc registers", TEGRA20_DC_A_BASE,
		TEGRA20_DC_SIZE, &sDevice.registers_area);
	if (sDevice.registers == NULL)
		return sDevice.registers_area;

	// Write combining device memory: a clone in app_server gets the same
	// memory type, the display controller does not see the CPU caches
	sDevice.scanout_area = map_physical_memory("tegra_dc frame buffer",
		SCANOUT_BASE, SCANOUT_SIZE,
		B_ANY_KERNEL_BLOCK_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA,
		(void**)&sDevice.scanout);
	if (sDevice.scanout_area < 0) {
		status_t status = sDevice.scanout_area;
		uninit_device();
		return status;
	}

	sDevice.shared_area = create_area("tegra_dc shared info",
		(void**)&sDevice.shared_info, B_ANY_KERNEL_ADDRESS,
		(sizeof(tegra_dc_shared_info) + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1),
		B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (sDevice.shared_area < 0) {
		status_t status = sDevice.shared_area;
		uninit_device();
		return status;
	}

	tegra_dc_shared_info& info = *sDevice.shared_info;
	memset(&info, 0, sizeof(tegra_dc_shared_info));
	info.mode_list_area = -1;
	info.frame_buffer_size = SCANOUT_SIZE;
	read_timing(info.timing);

	// The backlight, if the firmware left its PWM running: accessing a device
	// without its clock hangs the bus
	info.dpms_mode = B_DPMS_ON;
	if (pwm_running()) {
		sDevice.pwm = map_registers("tegra_dc backlight", TEGRA20_PWM_BASE,
			B_PAGE_SIZE, &sDevice.pwm_area);
		info.has_backlight = sDevice.pwm != NULL;
	}
	init_panel_power();

	// The mode the firmware left
	select_window(WINDOW_A_SELECT);
	bool depth32 = read_dc(WIN_COLOR_DEPTH) == COLOR_DEPTH_B8G8R8A8;
	fill_mode(info.current_mode, depth32 ? B_RGB32 : B_RGB16);
	info.bytes_per_row = read_dc(WIN_LINE_STRIDE) & 0xffff;
	sDevice.scanout_bytes_per_row = 0;
		// until app_server sets a mode

	edid1_info* edid = (edid1_info*)get_boot_item(VESA_EDID_BOOT_INFO, NULL);
	if (edid != NULL) {
		info.edid_info = *edid;
		info.has_edid = true;
	}

	info.vblank_sem = create_sem(0, "tegra_dc retrace");
	if (info.vblank_sem < 0) {
		status_t status = info.vblank_sem;
		uninit_device();
		return status;
	}
	// Userland cannot acquire a kernel semaphore: give it to the team that
	// opens the device first (app_server), as intel_extreme does
	thread_info threadInfo;
	if (get_thread_info(find_thread(NULL), &threadInfo) == B_OK)
		set_sem_owner(info.vblank_sem, threadInfo.team);

	status_t status = install_io_interrupt_handler(TEGRA20_DC_A_INTERRUPT,
		vblank_interrupt, NULL, 0);
	if (status != B_OK) {
		ERROR("cannot install the interrupt handler: %s\n", strerror(status));
		delete_sem(info.vblank_sem);
		sDevice.shared_info = NULL;
		uninit_device();
		return status;
	}
	enable_vblank_interrupt(true);

	dprintf("tegra_dc: %" B_PRIu32 "x%" B_PRIu32 " panel, pixel clock %"
		B_PRIu32 " kHz, totals %" B_PRIu32 "x%" B_PRIu32 ", %s\n",
		(uint32)info.timing.h_display, (uint32)info.timing.v_display,
		info.timing.pixel_clock, (uint32)info.timing.h_total,
		(uint32)info.timing.v_total, depth32 ? "32 bit" : "16 bit");
	return B_OK;
}


//	#pragma mark - device hooks


static status_t
tegra_dc_open(const char* name, uint32 flags, void** _cookie)
{
	MutexLocker locker(sDevice.lock);
	if (sDevice.open_count == 0) {
		status_t status = init_device();
		if (status != B_OK)
			return status;
	}
	sDevice.open_count++;
	*_cookie = &sDevice;
	return B_OK;
}


static status_t
tegra_dc_close(void* cookie)
{
	return B_OK;
}


static status_t
tegra_dc_free(void* cookie)
{
	MutexLocker locker(sDevice.lock);
	if (--sDevice.open_count == 0) {
		gr2d_uninit();
		uninit_device();
	}
	return B_OK;
}


static status_t
tegra_dc_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	switch (op) {
		case B_GET_ACCELERANT_SIGNATURE:
			if (user_strlcpy((char*)buffer, TEGRA_DC_ACCELERANT_NAME,
					B_FILE_NAME_LENGTH) < B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;

		case TEGRA_DC_GET_PRIVATE_DATA:
			return user_memcpy(buffer, &sDevice.shared_area, sizeof(area_id));

		case TEGRA_DC_GET_DEVICE_NAME:
			if (user_strlcpy((char*)buffer, TEGRA_DC_DEVICE_NAME,
					B_PATH_NAME_LENGTH) < B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;

		case TEGRA_DC_CLONE_FRAME_BUFFER:
		{
			void* address;
			area_id area = vm_clone_area(B_CURRENT_TEAM,
				"tegra_dc cloned frame buffer", &address, B_ANY_ADDRESS,
				B_READ_AREA | B_WRITE_AREA, REGION_NO_PRIVATE_MAP,
				sDevice.scanout_area, true);
			if (area < 0)
				return area;
			return _user_get_area_info(area, (area_info*)buffer);
		}

		case TEGRA_DC_GET_BRIGHTNESS:
		{
			if (sDevice.pwm == NULL)
				return B_NOT_SUPPORTED;
			uint32 duty = backlight_duty();
			if (sDevice.shared_info->dpms_mode != B_DPMS_ON) {
				duty = (sDevice.saved_pwm & PWM_DUTY_MASK) >> PWM_DUTY_SHIFT;
			}
			return user_memcpy(buffer, &duty, sizeof(uint32));
		}

		case TEGRA_DC_SET_BRIGHTNESS:
		case TEGRA_DC_SET_DPMS_MODE:
		{
			if (sDevice.pwm == NULL)
				return B_NOT_SUPPORTED;
			uint32 value;
			if (length < sizeof(uint32)
				|| user_memcpy(&value, buffer, sizeof(uint32)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			MutexLocker locker(sDevice.lock);
			if (op == TEGRA_DC_SET_BRIGHTNESS)
				return set_backlight_duty(value);
			return set_screen_power(value);
		}

		case TEGRA_DC_SET_CURSOR_BITMAP:
		{
			tegra_dc_cursor_bitmap cursor;
			if (length < sizeof(cursor)
				|| user_memcpy(&cursor, buffer, sizeof(cursor)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			MutexLocker locker(sDevice.lock);
			return load_cursor_image(cursor);
		}

		case TEGRA_DC_MOVE_CURSOR:
		{
			uint16 position[2];
			if (length < sizeof(position)
				|| user_memcpy(position, buffer, sizeof(position)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			MutexLocker locker(sDevice.lock);
			sDevice.cursor_x = position[0];
			sDevice.cursor_y = position[1];
			if (sDevice.cursor_ready)
				update_cursor_window();
			return B_OK;
		}

		case TEGRA_DC_SHOW_CURSOR:
		{
			uint32 show;
			if (length < sizeof(show)
				|| user_memcpy(&show, buffer, sizeof(show)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			MutexLocker locker(sDevice.lock);
			sDevice.cursor_shown = show != 0;
			if (sDevice.cursor_ready)
				update_cursor_window();
			return B_OK;
		}

		case TEGRA_DC_ALLOCATE_BACK_BUFFER:
		{
			tegra_dc_back_buffer back;
			if (length < sizeof(back)
				|| user_memcpy(&back, buffer, sizeof(back)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			if (back.height != PANEL_HEIGHT
				|| back.bytes_per_row != PANEL_WIDTH * 4) {
				return B_BAD_VALUE;
			}
			status_t status = gr2d_allocate_back_buffer(back.height,
				back.bytes_per_row, back.area);
			if (status != B_OK)
				return status;
			if (user_memcpy(buffer, &back, sizeof(back)) != B_OK) {
				vm_delete_area(team_get_current_team_id(), back.area, true);
				return B_BAD_ADDRESS;
			}
			return B_OK;
		}

		case TEGRA_DC_PRESENT:
		{
			tegra_dc_present present;
			fill_rect_params rects[TEGRA_DC_MAX_PRESENT_RECTS];
			if (length < sizeof(present)
				|| user_memcpy(&present, buffer, sizeof(present)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			if (present.count == 0
				|| present.count > TEGRA_DC_MAX_PRESENT_RECTS) {
				return B_BAD_VALUE;
			}
			if (!IS_USER_ADDRESS(present.rects)
				|| user_memcpy(rects, present.rects,
					present.count * sizeof(fill_rect_params)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			// Without the lock: the cursor goes on moving meanwhile.
			// app_server doesn't change the mode while it copies.
			if (sDevice.scanout_bytes_per_row != PANEL_WIDTH * 4)
				return B_NOT_SUPPORTED;
			return gr2d_present(SCANOUT_BASE, PANEL_WIDTH, PANEL_HEIGHT,
				PANEL_WIDTH * 4, rects, present.count);
		}

		case TEGRA_DC_SET_DISPLAY_MODE:
		{
			display_mode mode;
			if (length < sizeof(display_mode)
				|| user_memcpy(&mode, buffer, sizeof(display_mode)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			MutexLocker locker(sDevice.lock);
			return program_display_mode(mode);
		}
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
tegra_dc_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
tegra_dc_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static device_hooks sDeviceHooks = {
	tegra_dc_open,
	tegra_dc_close,
	tegra_dc_free,
	tegra_dc_ioctl,
	tegra_dc_read,
	tegra_dc_write,
};


//	#pragma mark - driver


/*!	Only claims the display when the firmware left it as expected: a Tegra 2,
	display controller A running, and window A scanning out of the memory
	reserved for it.
*/
status_t
init_hardware(void)
{
	if (gFDT == NULL || fdt_node_check_compatible(gFDT, 0, "nvidia,tegra20")
			!= 0) {
		return B_DEVICE_NOT_FOUND;
	}

	area_id carArea;
	volatile uint32* car = map_registers("tegra car", TEGRA20_CAR_BASE,
		B_PAGE_SIZE, &carArea);
	if (car == NULL)
		return B_ERROR;
	bool running = (car[CAR_CLK_OUT_ENB_L / 4] & CAR_DISP1_BIT) != 0
		&& (car[CAR_RST_DEVICES_L / 4] & CAR_DISP1_BIT) == 0;
	delete_area(carArea);
	if (!running) {
		dprintf("tegra_dc: display controller A is not running\n");
		return B_DEVICE_NOT_FOUND;
	}

	area_id dcArea;
	volatile uint32* dc = map_registers("tegra_dc registers",
		TEGRA20_DC_A_BASE, TEGRA20_DC_SIZE, &dcArea);
	if (dc == NULL)
		return B_ERROR;
	dc[DC_CMD_DISPLAY_WINDOW_HEADER] = WINDOW_A_SELECT;
	uint32 options = dc[WIN_OPTIONS];
	uint32 start = dc[WINBUF_START_ADDR];
	uint32 size = dc[WIN_SIZE];
	delete_area(dcArea);

	if ((options & WIN_OPTIONS_ENABLE) == 0 || start != SCANOUT_BASE
		|| size != ((PANEL_HEIGHT << 16) | PANEL_WIDTH)) {
		dprintf("tegra_dc: window A not as expected (options %#" B_PRIx32
			", start %#" B_PRIx32 ", size %#" B_PRIx32 ")\n", options, start,
			size);
		return B_DEVICE_NOT_FOUND;
	}
	return B_OK;
}


status_t
init_driver(void)
{
	memset(&sDevice, 0, sizeof(sDevice));
	sDevice.registers_area = sDevice.scanout_area = sDevice.shared_area = -1;
	sDevice.pwm_area = -1;
	sDevice.panel_power_pin = -1;
	mutex_init(&sDevice.lock, "tegra_dc");
	return B_OK;
}


void
uninit_driver(void)
{
	mutex_destroy(&sDevice.lock);
}


const char**
publish_devices(void)
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	return &sDeviceHooks;
}
