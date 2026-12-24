/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * HDMI0 of the Raspberry Pi 4 / 400 / CM4 under the Raspberry Pi UEFI
 * firmware, through the VideoCore firmware's "firmware KMS" property tags.
 *
 * The firmware keeps driving the display hardware. The driver owns a frame
 * buffer, sets the monitor's preferred EDID timing (SET_TIMING) and has the
 * firmware's compositor (HVS) show the buffer as a plane (SET_PLANE). After
 * SET_TIMING the firmware no longer shows the frame buffer the UEFI firmware
 * booted with, so the driver's plane must always be shown.
 *
 * The firmware never sets the response bit of SET_PLANE and SET_TIMING, so
 * their answers say nothing. Before the first SET_TIMING the driver checks
 * that its plane reached the compositor: the display list of the HDMI0
 * channel changes. The compositor's registers are only read, within the
 * range the ACPI tables give for the GPU. If the check fails (firmware KMS
 * off, as with dtoverlay=upstream-pi4), nothing was changed for good and the
 * open fails, so app_server uses the framebuffer driver.
 *
 * The monitor's EDID timings HDMI0 can send are the display modes; a mode
 * change is a SET_TIMING and the plane shown again at the new size. When a
 * monitor is connected (HDMI0's hot plug level), the timing and the planes
 * are set again, and a monitor with another EDID gets its own modes.
 *
 * A monitor on HDMI1 shows a copy: HDMI1 runs at its monitor's preferred
 * timing and shows the page HDMI0 shows, scaled to fit, with the cursor.
 * While it has a monitor, each mode is also offered twice as wide, the way
 * the Screen preferences combine displays horizontally: one frame buffer,
 * whose left half HDMI0 shows and right half HDMI1 (or the other way
 * around, "swap displays"), each head a plane of its own and the cursor on
 * the head it is on.
 */


#include <string.h>

#include <ACPI.h>
#include <Drivers.h>
#include <driver_settings.h>
#include <graphic_driver.h>
#include <KernelExport.h>
#include <OS.h>

#include <bcm2711_mailbox.h>
#include <boot_item.h>
#include <frame_buffer_console.h>
#include <kernel.h>
#include <lock.h>
#include <team.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include <bcm2711_display_info.h>
#include <vesa_info.h>

#include "acpi.h"
#include "edid_timing.h"
#include "utility.h"


#define DEVICE_NAME		"bcm2711_display"

#define ERROR(x...)	dprintf(DEVICE_NAME ": " x)
#define INFO(x...)	dprintf(DEVICE_NAME ": " x)


// property tags
static const uint32 kTagGetEdidBlockDisplay = 0x00030023;
static const uint32 kTagGetDisplayConfig = 0x00040018;
static const uint32 kTagSetPlane = 0x00048015;
static const uint32 kTagSetTiming = 0x00048017;
static const uint32 kTagSetDisplayPower = 0x00048019;

// the firmware's display id of HDMI0, its first plane, above the firmware's
// own frame buffer
static const uint8 kDisplay = 2;
static const uint8 kPlane = 0;
static const int8 kPlaneLayer = 1;
static const uint8 kImageXrgb8888 = 44;

// the cursor's plane, above the frame buffer's (as air/OS numbers them)
static const uint8 kCursorPlane = 7;
static const int8 kCursorLayer = 2;
static const uint8 kImageArgb8888 = 43;
static const uint32 kCursorBytes
	= BCM2711_DISPLAY_CURSOR_SIZE * BCM2711_DISPLAY_CURSOR_SIZE * 4;

// HDMI1 shows a copy: the firmware's display id, the planes of the second
// display (air/OS's numbering: three a display, the cursor eight a display
// and 7)
static const uint8 kCloneDisplay = 7;
static const uint8 kClonePlane = 3;
static const uint8 kCloneCursorPlane = 15;

// The VideoCore sees the ARM's first GB at this bus address.
static const uint32 kVideoCoreBusAlias = 0xc0000000;
static const phys_addr_t kVideoCoreLimit = 0x40000000;

// The BCM2711 compositor (HVS), read only. HDMI0 takes the channel its
// mux says; per channel: display list start, control (enable bit 31, width
// 28:16, height 12:0) and a frame count.
static const phys_addr_t kHvsBase = 0xfe400000;
static const uint32 kHvsDispDither = 0x14;		// HDMI1's mux: 31:30
static const uint32 kHvsDispEoln = 0x18;		// HDMI0's mux: 31:30
static const uint32 kHvsDispList0 = 0x20;
static const uint32 kHvsDispCtrl0 = 0x40;
static const uint32 kHvsDispStat1 = 0x58;		// counts 0: 25:20, 1: 19:14
static const uint32 kHvsDispStat2 = 0x68;		// count 2: 19:14
static const uint32 kHvsUsed = 0x6c;

// The HDMI blocks' HDMI_HOTPLUG register, read only: bit 0 is the hot plug
// level (the blocks from Linux's bcm2711.dtsi, the register from
// vc4_hdmi_regs.h). The ACPI tables do not describe the HDMI blocks, and a
// block whose clock the firmware has not set up stalls the CPU when it is
// read (Linux's vc4_hdmi_runtime_resume(); the firmware leaves an output
// without a monitor at boot so unless config.txt forces it). It is read
// only while a compositor channel feeds the output, that is while the
// firmware drives it, and never while DPMS is off. Otherwise the firmware
// is asked for the monitor's EDID every kEdidProbePolls polls instead.
static const phys_addr_t kHdmi0Base = 0xfef00000;
static const phys_addr_t kHdmi1Base = 0xfef05000;
static const uint32 kHdmiHotplug = 0x8a8;
static const uint32 kEdidProbePolls = 10;

static const bigtime_t kPlaneTimeout = 150000;
static const bigtime_t kTimingTimeout = 500000;

// the retrace thread reads the frame count from this long before a frame
// is due, this often
static const bigtime_t kRetraceMargin = 1500;
static const bigtime_t kRetracePoll = 250;


struct firmware_plane {
	uint8	display;
	uint8	plane_id;
	uint8	image_type;
	int8	layer;
	uint16	width;
	uint16	height;
	uint16	pitch;
	uint16	vpitch;
	uint32	src_x;			// 16.16
	uint32	src_y;
	uint32	src_w;
	uint32	src_h;
	int16	dst_x;
	int16	dst_y;
	uint16	dst_w;
	uint16	dst_h;
	uint8	alpha;
	uint8	num_planes;
	uint8	is_vu;
	uint8	color_encoding;
	uint32	planes[4];
	uint32	transform;
} _PACKED;
static_assert(sizeof(firmware_plane) == 60, "SET_PLANE ABI");


struct frame_buffer {
	area_id				area;
	uint8*				address;
	phys_addr_t			physical;
	size_t				size;
};

struct cursor_info {
	frame_buffer		buffer;
		// two images: one is shown while the other one is written
	uint32				image;			// the one shown
	bool				defined;
	bool				visible;
	int32				x;				// the hot spot
	int32				y;
	uint16				hot_x;
	uint16				hot_y;
	firmware_plane		plane;			// as last sent
};

struct hotplug_info {
	area_id				area;
	volatile uint32*	level_register;	// NULL: not followed
	uint32				mux_register;	// of the channel feeding the output
	uint8				display;		// the firmware's display id
	uint32				polls;
	bool				level;			// the last sample
	bool				connected;		// two samples in a row agreed
};

struct clone_info {
	bool				shown;			// HDMI1 shows what HDMI0 shows
	firmware_timing		timing;			// HDMI1's
	int32				x;				// where the picture is on HDMI1
	int32				y;
	uint32				width;
	uint32				height;
	firmware_plane		cursor;			// as last sent
	hotplug_info		hotplug;
};

struct display_info {
	bool				shown;			// the plane shows the buffer
	area_id				shared_area;
	bcm2711_display_shared_info* shared_info;
	frame_buffer		buffer;
	firmware_timing		timings[BCM2711_DISPLAY_MAX_MODES];
	uint32				mode_count;
	uint32				current_mode;	// into timings
	bool				combined;		// across both heads, twice as wide
	bool				swap_heads;		// HDMI1 shows the left half
	uint32				virtual_height;
	uint32				display_start;
	bool				powered;		// not off through DPMS
		// the shared info has copies for the accelerant: userland can map it
		// writable, so the driver never reads anything back from it
	cursor_info			cursor;
	sem_id				retrace_sem;
	thread_id			retrace_thread;
	bool				retrace_quit;
	hotplug_info		hotplug;
	clone_info			clone;
};


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = { BCM2711_DISPLAY_DEVICE_NAME, NULL };
static bcm2711_mailbox_module_info* sMailbox;
static area_id sHvsArea = -1;
static volatile uint32* sHvs;
static mutex sLock = MUTEX_INITIALIZER(DEVICE_NAME);
static display_info sInfo = { false, -1, NULL, { -1, NULL, 0, 0 } };
	// retrace_sem and retrace_thread start out as 0: not there
static bool sFollowHotplug = true;
	// "hot_plug false" in the driver's settings turns it off


//	#pragma mark - compositor (read only)


static inline uint32
hvs_read(uint32 offset)
{
	return sHvs[offset / 4];
}


/*!	The compositor channel the mux in \a muxRegister gives an output, or -1
	if none feeds it.
*/
static int32
output_channel(uint32 muxRegister)
{
	uint32 channel = hvs_read(muxRegister) >> 30;
	if (channel > 2 || (hvs_read(kHvsDispCtrl0 + channel * 0x10) >> 31) == 0)
		return -1;
	return channel;
}


static int32
hdmi0_channel()
{
	return output_channel(kHvsDispEoln);
}


static int32
hdmi1_channel()
{
	return output_channel(kHvsDispDither);
}


static uint32
display_list(int32 channel)
{
	return hvs_read(kHvsDispList0 + channel * 4);
}


static void
channel_size(int32 channel, uint32& width, uint32& height)
{
	uint32 control = hvs_read(kHvsDispCtrl0 + channel * 0x10);
	width = (control >> 16) & 0x1fff;
	height = control & 0x1fff;
}


static uint32
frame_count(int32 channel)
{
	if (channel == 0)
		return (hvs_read(kHvsDispStat1) >> 20) & 0x3f;
	return (hvs_read(channel == 1 ? kHvsDispStat1 : kHvsDispStat2) >> 14)
		& 0x3f;
}


/*!	Waits until \a frames frames of \a channel have begun, so that the
	compositor no longer reads what it showed before.
*/
static void
wait_frames(int32 channel, int32 frames)
{
	if (channel < 0) {
		snooze(frames * 20000);
		return;
	}
	bigtime_t timeout = system_time() + frames * 50000;
	uint32 count = frame_count(channel);
	while (frames > 0 && system_time() < timeout) {
		snooze(1000);
		uint32 now = frame_count(channel);
		if (now != count) {
			count = now;
			frames--;
		}
	}
}


static acpi_status
find_hvs_range(ACPI_RESOURCE* resource, void* context)
{
	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
		phys_addr_t base = resource->Data.FixedMemory32.Address;
		phys_addr_t end = base + resource->Data.FixedMemory32.AddressLength;
		if (base <= kHvsBase && kHvsBase + kHvsUsed <= end) {
			*(bool*)context = true;
			return AE_CTRL_TERMINATE;
		}
	}
	return AE_OK;
}


/*!	Maps the compositor's registers read only, if the ACPI tables describe
	them as a resource of the GPU device.
*/
static status_t
map_compositor()
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return B_DEVICE_NOT_FOUND;

	char path[256];
	acpi_handle handle;
	bool described = false;
	if (acpi->get_device("BCM2850", 0, path, sizeof(path)) == B_OK
		&& acpi->get_handle(NULL, path, &handle) == B_OK) {
		acpi->walk_resources(handle, (char*)"_CRS", find_hvs_range,
			&described);
	}
	put_module(B_ACPI_MODULE_NAME);
	if (!described)
		return B_DEVICE_NOT_FOUND;

	sHvsArea = map_physical_memory("bcm2711 display hvs", kHvsBase,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA, (void**)&sHvs);
	return sHvsArea < 0 ? sHvsArea : B_OK;
}


//	#pragma mark - firmware


/*!	Sends a tag that the firmware never answers with the response bit set
	(SET_PLANE, SET_TIMING): only the message's status counts.
*/
static status_t
call_unanswered(uint32 tag, const void* value, uint32 size)
{
	uint32 message[6 + 15];
	uint32 words = size / 4;
	if (words > 15)
		return B_BAD_VALUE;
	message[0] = (6 + words) * 4;
	message[1] = 0;
	message[2] = tag;
	message[3] = size;
	message[4] = 0;
	memcpy(&message[5], value, size);
	message[5 + words] = 0;
	return sMailbox->call_property(message, (6 + words) * 4);
}


/*!	Shows \a width x \a height pixels from column \a column of the image at
	\a physical, \a pitch bytes a row, as plane \a planeId of \a display,
	scaled to \a dstWidth x \a dstHeight at \a dstX, \a dstY.
*/
static status_t
show_plane_at(uint8 display, uint8 planeId, phys_addr_t physical,
	uint32 column, uint32 width, uint32 height, uint32 pitch, int32 dstX,
	int32 dstY, uint32 dstWidth, uint32 dstHeight)
{
	firmware_plane plane = {};
	plane.display = display;
	plane.plane_id = planeId;
	plane.image_type = kImageXrgb8888;
	plane.layer = kPlaneLayer;
	plane.width = column + width;
	plane.height = height;
	plane.pitch = pitch;
	plane.vpitch = 1;
	plane.src_x = column << 16;
	plane.src_w = width << 16;
	plane.src_h = height << 16;
	plane.dst_x = dstX;
	plane.dst_y = dstY;
	plane.dst_w = dstWidth;
	plane.dst_h = dstHeight;
	plane.alpha = 0xff;
	plane.num_planes = 1;
	plane.planes[0] = (uint32)physical | kVideoCoreBusAlias;
	return call_unanswered(kTagSetPlane, &plane, sizeof(plane));
}


/*!	Shows \a width x \a height pixels at \a physical on HDMI0, scaled to
	the \a outputWidth x \a outputHeight of the output.
*/
static status_t
show_plane(phys_addr_t physical, uint32 width, uint32 height,
	uint32 outputWidth, uint32 outputHeight)
{
	return show_plane_at(kDisplay, kPlane, physical, 0, width, height,
		width * 4, 0, 0, outputWidth, outputHeight);
}


static void
remove_plane(uint8 display = kDisplay, uint8 planeId = kPlane)
{
	firmware_plane plane = {};
	plane.display = display;
	plane.plane_id = planeId;
	call_unanswered(kTagSetPlane, &plane, sizeof(plane));
}


/*!	Reads the base EDID block and, if there is one, the first extension, of
	the monitor on \a display.
*/
static size_t
read_edid(uint8* edid, uint8 display = kDisplay)
{
	size_t length = 0;
	for (uint32 block = 0; block < 2; block++) {
		// block number, status (0: read), 128 bytes
		uint32 values[2 + 32] = { block, display };
		if (sMailbox->property(kTagGetEdidBlockDisplay, values,
				B_COUNT_OF(values)) != B_OK || values[1] != 0
			|| !valid_edid_block((uint8*)&values[2], block == 0)) {
			break;
		}
		memcpy(edid + block * 128, &values[2], 128);
		length += 128;
		if (edid[126] == 0)
			break;
	}
	return length;
}


/*!	Whether the firmware has a valid EDID base block for the monitor on
	\a display: a mailbox request, no access to the HDMI block.
*/
static bool
has_edid(uint8 display)
{
	uint32 values[2 + 32] = { 0, display };
	return sMailbox->property(kTagGetEdidBlockDisplay, values,
			B_COUNT_OF(values)) == B_OK && values[1] == 0
		&& valid_edid_block((uint8*)&values[2], true);
}


/*!	The highest pixel clock (kHz) HDMI0, or HDMI1 with \a output 1, can
	send, as the firmware says.
*/
static uint32
max_pixel_clock(uint32 output = 0)
{
	// the firmware answers four words: HDMI0, HDMI1 and two unused
	uint32 limits[4] = {};
	if (sMailbox->property(kTagGetDisplayConfig, limits, 4) == B_OK
		&& limits[output] >= 25000000) {
		return limits[output] / 1000;
	}
	return DEFAULT_MAX_PIXEL_CLOCK;
}


//	#pragma mark - frame buffer


static status_t
create_buffer(frame_buffer& buffer, size_t size)
{
	size = ROUND_TO_PAGE_SIZE(size);
	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address_specification = B_ANY_KERNEL_ADDRESS;
	physical_address_restrictions physicalRestrictions = {};
	physicalRestrictions.high_address = kVideoCoreLimit;
	buffer.area = create_area_etc(B_SYSTEM_TEAM,
		"bcm2711 display frame buffer", size, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0, &virtualRestrictions,
		&physicalRestrictions, (void**)&buffer.address);
	if (buffer.area < 0)
		return buffer.area;

	physical_entry entry;
	status_t status = get_memory_map(buffer.address, B_PAGE_SIZE, &entry, 1);
	if (status == B_OK) {
		// No dirty line of the cacheable alias may be written back over
		// what the compositor reads later.
		memset(buffer.address, 0, size);
		uint64 ctr;
		asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
		size_t line = 4 << ((ctr >> 16) & 0xf);
		for (addr_t p = (addr_t)buffer.address;
				p < (addr_t)buffer.address + size; p += line) {
			asm volatile("dc civac, %0" : : "r"(p) : "memory");
		}
		asm volatile("dsb sy" : : : "memory");
		status = vm_set_area_memory_type(buffer.area, entry.address,
			B_WRITE_COMBINING_MEMORY);
	}
	if (status != B_OK) {
		delete_area(buffer.area);
		buffer.area = -1;
		return status;
	}
	buffer.physical = entry.address;
	buffer.size = size;
	return B_OK;
}


/*!	The frame buffer's width: the mode's, twice that across both heads. */
static uint32
buffer_width(const display_info& info)
{
	return info.timings[info.current_mode].hdisplay * (info.combined ? 2 : 1);
}


/*!	The first frame buffer column \a head (0: HDMI0, 1: HDMI1) shows: its
	half across both heads, otherwise the first; HDMI1 shows a copy then.
*/
static int32
head_column(const display_info& info, uint32 head)
{
	if (!info.combined || (head == 1) == info.swap_heads)
		return 0;
	return info.timings[info.current_mode].hdisplay;
}


//	#pragma mark - cursor


/*!	The cursor's plane on a head that shows the frame buffer from column
	\a column: where its hot spot is, cut to what the head shows of it, or
	no plane while it is hidden or off that head.
*/
static firmware_plane
cursor_plane(const display_info& info, uint8 display, uint8 planeId,
	int32 column)
{
	const cursor_info& cursor = info.cursor;
	const firmware_timing& timing = info.timings[info.current_mode];
	const int32 size = BCM2711_DISPLAY_CURSOR_SIZE;
	int32 left = cursor.x - cursor.hot_x - column;
	int32 top = cursor.y - cursor.hot_y;
	int32 cutLeft = max_c(-left, 0);
	int32 cutTop = max_c(-top, 0);
	int32 width = min_c(size, (int32)timing.hdisplay - left) - cutLeft;
	int32 height = min_c(size, (int32)timing.vdisplay - top) - cutTop;

	firmware_plane plane = {};
	plane.display = display;
	plane.plane_id = planeId;
	if (cursor.defined && cursor.visible && width > 0 && height > 0) {
		// the firmware takes cursor planes as wide as their pitch, the
		// part shown is the source rectangle
		plane.image_type = kImageArgb8888;
		plane.layer = kCursorLayer;
		plane.width = size;
		plane.height = size;
		plane.pitch = size * 4;
		plane.src_x = cutLeft << 16;
		plane.src_y = cutTop << 16;
		plane.src_w = width << 16;
		plane.src_h = height << 16;
		plane.dst_x = left + cutLeft;
		plane.dst_y = top + cutTop;
		plane.dst_w = width;
		plane.dst_h = height;
		plane.alpha = 0xff;
		plane.num_planes = 1;
		plane.planes[0] = (uint32)(cursor.buffer.physical
			+ cursor.image * kCursorBytes) | kVideoCoreBusAlias;
	}
	return plane;
}


/*!	Puts the cursor's plane on each head where the hot spot is, scaled on
	HDMI1 as its picture, or takes it away while it is hidden or off that
	head. The firmware only gets a plane that changed, unless \a force says
	the display list was emptied.
*/
static void
update_cursor(display_info& info, bool force)
{
	firmware_plane plane = cursor_plane(info, kDisplay, kCursorPlane,
		head_column(info, 0));
	if (force || memcmp(&plane, &info.cursor.plane, sizeof(plane)) != 0) {
		info.cursor.plane = plane;
		call_unanswered(kTagSetPlane, &plane, sizeof(plane));
	}

	clone_info& clone = info.clone;
	if (!clone.shown)
		return;
	const firmware_timing& timing = info.timings[info.current_mode];
	plane = cursor_plane(info, kCloneDisplay, kCloneCursorPlane,
		head_column(info, 1));
	if (plane.num_planes != 0) {
		plane.dst_x = clone.x + plane.dst_x * (int32)clone.width
			/ timing.hdisplay;
		plane.dst_y = clone.y + plane.dst_y * (int32)clone.height
			/ timing.vdisplay;
		plane.dst_w = max_c(1u, plane.dst_w * clone.width / timing.hdisplay);
		plane.dst_h = max_c(1u, plane.dst_h * clone.height / timing.vdisplay);
	}
	if (force || memcmp(&plane, &clone.cursor, sizeof(plane)) != 0) {
		clone.cursor = plane;
		call_unanswered(kTagSetPlane, &plane, sizeof(plane));
	}
}


/*!	Copies the caller's cursor into the image that is not shown and shows
	that one. The firmware blends ARGB planes as premultiplied, as
	app_server keeps its cursors (checked against app_server's own cursor
	on the Raspberry Pi 4).
*/
static status_t
define_cursor(display_info& info,
	const bcm2711_display_cursor_bitmap& bitmap)
{
	const uint32 size = BCM2711_DISPLAY_CURSOR_SIZE;
	if (bitmap.width == 0 || bitmap.width > size || bitmap.height == 0
		|| bitmap.height > size || bitmap.hot_x >= bitmap.width
		|| bitmap.hot_y >= bitmap.height
		|| bitmap.bytes_per_row < bitmap.width * 4u
		|| bitmap.bytes_per_row > size * 64) {
		return B_BAD_VALUE;
	}
	if (!is_user_address_range(bitmap.bits,
			(bitmap.height - 1) * bitmap.bytes_per_row + bitmap.width * 4)) {
		return B_BAD_ADDRESS;
	}

	cursor_info& cursor = info.cursor;
	if (cursor.buffer.address == NULL) {
		status_t status = create_buffer(cursor.buffer, 2 * kCursorBytes);
		if (status != B_OK) {
			cursor.buffer.address = NULL;
			return status;
		}
	}
	uint32 image = cursor.image ^ 1;
	uint32* target = (uint32*)(cursor.buffer.address + image * kCursorBytes);
	for (uint32 y = 0; y < size; y++) {
		// B, G, R, A in memory: the firmware's ARGB8888
		uint32 row[size] = {};
		if (y < bitmap.height && user_memcpy(row,
				(const uint8*)bitmap.bits + y * bitmap.bytes_per_row,
				bitmap.width * 4) != B_OK) {
			return B_BAD_ADDRESS;
		}
		memcpy(target + y * size, row, sizeof(row));
	}
	cursor.image = image;
	cursor.hot_x = bitmap.hot_x;
	cursor.hot_y = bitmap.hot_y;
	cursor.defined = true;
	update_cursor(info, false);
	return B_OK;
}


/*!	Sets \a timing on HDMI0 and shows \a buffer at its size: SET_TIMING
	empties the channel's display list. Fails if the output did not get the
	size or the plane is not shown; the plane is shown in any case, scaled
	to what the output has. With \a clear, the buffer is cleared first if
	the output got the size.
*/
static status_t
set_timing(const firmware_timing& timing, const frame_buffer& buffer,
	bool clear)
{
	uint32 width = timing.hdisplay;
	uint32 height = timing.vdisplay;
	bigtime_t start = system_time();
	status_t status = call_unanswered(kTagSetTiming, &timing, sizeof(timing));
	bigtime_t timingTime = system_time() - start;
	uint32 power[2] = { kDisplay, 1 };
	if (status == B_OK
		&& sMailbox->property(kTagSetDisplayPower, power, 2) != B_OK) {
		ERROR("SET_DISPLAY_POWER not answered\n");
	}

	// the channel may be off for a moment while the output changes
	bigtime_t timeout = system_time() + kTimingTimeout;
	int32 channel = -1;
	uint32 outputWidth = 0, outputHeight = 0;
	while (system_time() < timeout) {
		channel = hdmi0_channel();
		if (channel >= 0) {
			channel_size(channel, outputWidth, outputHeight);
			if (outputWidth == width && outputHeight == height)
				break;
		}
		snooze(10000);
	}
	if (outputWidth != width || outputHeight != height) {
		ERROR("SET_TIMING (%s) gave %" B_PRIu32 "x%" B_PRIu32 ", not %"
			B_PRIu32 "x%" B_PRIu32 "\n", strerror(status), outputWidth,
			outputHeight, width, height);
		if (status == B_OK)
			status = B_ERROR;
	} else if (clear)
		memset(buffer.address, 0, (size_t)width * height * 4);

	// scaled if the output did not get the size asked for
	if (outputWidth == 0 || outputHeight == 0) {
		outputWidth = width;
		outputHeight = height;
	}
	status_t planeStatus = show_plane(buffer.physical, width, height,
		outputWidth, outputHeight);
	timeout = system_time() + kPlaneTimeout;
	while (planeStatus == B_OK && channel >= 0 && display_list(channel) == 0
		&& system_time() < timeout) {
		snooze(5000);
	}
	if (planeStatus != B_OK || channel < 0 || display_list(channel) == 0) {
		ERROR("the plane is not shown after SET_TIMING: %s\n",
			strerror(planeStatus));
		if (status == B_OK)
			status = planeStatus != B_OK ? planeStatus : B_ERROR;
	}

	INFO("HDMI0 %" B_PRIu32 "x%" B_PRIu32 " at %u Hz (%" B_PRIu32
		" kHz, code %u, flags %#" B_PRIx32 "), SET_TIMING %" B_PRId64
		" µs, channel %" B_PRId32 "\n", width, height, timing.vrefresh,
		timing.clock, timing.video_id_code, timing.flags, timingTime,
		channel);
	return status;
}


/*!	Shows HDMI1's part of the page, a copy of HDMI0's or the other half
	across both, as large as it fits, centred.
*/
static void
show_clone_page(display_info& info)
{
	clone_info& clone = info.clone;
	if (!clone.shown)
		return;
	const firmware_timing& timing = info.timings[info.current_mode];
	uint32 outputWidth = clone.timing.hdisplay;
	uint32 outputHeight = clone.timing.vdisplay;
	uint32 width = outputWidth;
	uint32 height = (uint64)timing.vdisplay * outputWidth / timing.hdisplay;
	if (height > outputHeight) {
		height = outputHeight;
		width = (uint64)timing.hdisplay * outputHeight / timing.vdisplay;
	}
	// a pixel of rounding is not worth a border
	if (outputWidth - width <= 2)
		width = outputWidth;
	if (outputHeight - height <= 2)
		height = outputHeight;
	clone.x = (outputWidth - width) / 2;
	clone.y = (outputHeight - height) / 2;
	clone.width = width;
	clone.height = height;
	uint32 pitch = buffer_width(info) * 4;
	show_plane_at(kCloneDisplay, kClonePlane, info.buffer.physical
			+ (phys_addr_t)info.display_start * pitch, head_column(info, 1),
		timing.hdisplay, timing.vdisplay, pitch, clone.x, clone.y, width,
		height);
}


static status_t show_page(display_info& info);
static status_t move_display(display_info& info, uint32 column, uint32 row);
static status_t change_power(display_info& info, uint32 mode);


/*!	The frame buffer a mode needs, with a second page and a row to flip
	to or without. Across both heads, twice as wide.
*/
static size_t
mode_buffer_size(const firmware_timing& timing, bool flipping,
	bool combined = false)
{
	return (size_t)timing.hdisplay * (combined ? 2 : 1)
		* (flipping ? 2u * timing.vdisplay + 1 : timing.vdisplay) * 4;
}


/*!	Makes the frame buffer once, at the takeover, for the largest mode, so
	that a mode change needs no other one: memory below 1 GB gets
	fragmented, and a large contiguous buffer may not be there later.
	With less memory it is smaller, down to the smallest mode's, so that
	HDMI0 shows a picture (also after a driver that showed one is gone,
	when the firmware no longer shows the boot frame buffer).
	A mode's size: two pages and a row, across both heads.
	Returns the first mode that fits.
*/
static status_t
create_mode_buffer(display_info& info, uint32& _first)
{
	size_t combined = 0, largest = 0, smallest = ~(size_t)0;
	for (uint32 i = 0; i < info.mode_count; i++) {
		combined = max_c(combined,
			mode_buffer_size(info.timings[i], true, true));
		largest = max_c(largest, mode_buffer_size(info.timings[i], true));
		smallest = min_c(smallest, mode_buffer_size(info.timings[i], false));
	}
	size_t preferred = mode_buffer_size(info.timings[0], true);
	size_t single = mode_buffer_size(info.timings[0], false);
	const size_t sizes[] = { combined, largest, preferred, single, smallest };
	status_t status = B_NO_MEMORY;
	for (size_t i = 0; i < B_COUNT_OF(sizes) && status != B_OK; i++) {
		if (i == 0 || sizes[i] < sizes[i - 1])
			status = create_buffer(info.buffer, sizes[i]);
	}
	if (status != B_OK)
		return status;
	_first = 0;
	while (mode_buffer_size(info.timings[_first], false) > info.buffer.size)
		_first++;
	INFO("frame buffer of %" B_PRIuSIZE " bytes, starting at %ux%u\n",
		info.buffer.size, info.timings[_first].hdisplay,
		info.timings[_first].vdisplay);
	return B_OK;
}


/*!	Has the kernel's console, and with it the kernel debugger, draw to the
	page that is shown.
*/
static void
update_console(const display_info& info)
{
	const firmware_timing& timing = info.timings[info.current_mode];
	uint32 pitch = buffer_width(info) * 4;
	frame_buffer_update((addr_t)info.buffer.address
			+ (size_t)info.display_start * pitch, timing.hdisplay,
		timing.vdisplay, 32, pitch);
}


/*!	The current mode as the accelerant and the console see it; set_timing()
	turned HDMI0 on. Both heads get their part of the first page.
*/
static void
update_mode(display_info& info, uint32 index, bool combined,
	uint32 virtualHeight)
{
	bcm2711_display_shared_info& sharedInfo = *info.shared_info;
	info.powered = true;
	sharedInfo.dpms_mode = B_DPMS_ON;
	info.current_mode = index;
	info.combined = combined;
	sharedInfo.current_mode = index + (combined ? info.mode_count : 0);
	info.virtual_height = sharedInfo.virtual_height = virtualHeight;
	info.display_start = sharedInfo.display_start = 0;
	sharedInfo.bytes_per_row = buffer_width(info) * 4;
	sharedInfo.frame_buffer_size = info.buffer.size;
	update_console(info);
	show_page(info);
}


/*!	Shows the page of the frame buffer that starts at the display start, on
	HDMI0 and HDMI1.
*/
static status_t
show_page(display_info& info)
{
	const firmware_timing& timing = info.timings[info.current_mode];
	uint32 pitch = buffer_width(info) * 4;
	status_t status = show_plane_at(kDisplay, kPlane, info.buffer.physical
			+ (phys_addr_t)info.display_start * pitch, head_column(info, 0),
		timing.hdisplay, timing.vdisplay, pitch, 0, 0, timing.hdisplay,
		timing.vdisplay);
	show_clone_page(info);
	return status;
}


/*!	Switches HDMI0 to the mode \a index of the shared list with
	\a virtualHeight rows of frame buffer: up to two pages and a row, to
	flip between. An index of the second half of the list (while HDMI1 has
	a monitor) is the same timing across both heads, twice as wide. The
	buffer is replaced by a larger one if the mode needs it; if the mode
	does not come up, the previous one is set again. Only the rows changing
	needs no new timing: the page shown is kept, moved to the top.
*/
static status_t
change_mode(display_info& info, uint32 index, uint32 virtualHeight)
{
	bcm2711_display_shared_info& sharedInfo = *info.shared_info;
	bool combined = index >= info.mode_count;
	if (combined && info.clone.shown)
		index -= info.mode_count;
	if (index >= info.mode_count)
		return B_BAD_VALUE;
	const firmware_timing& timing = info.timings[index];
	if (virtualHeight < timing.vdisplay
		|| virtualHeight > 2u * timing.vdisplay + 1) {
		return B_BAD_VALUE;
	}
	// A mode set turns HDMI0 on; HDMI1 has to follow, as the hot plug
	// registers are read again from then on.
	if (!info.powered)
		change_power(info, B_DPMS_ON);

	bool sameTiming = index == info.current_mode;
	bool sameLayout = sameTiming && combined == info.combined;
	if (sameLayout && virtualHeight == info.virtual_height)
		return move_display(info, 0, 0);

	uint32 width = timing.hdisplay * (combined ? 2 : 1);
	size_t pageSize = (size_t)width * timing.vdisplay * 4;
	size_t size = (size_t)width * virtualHeight * 4;
	frame_buffer buffer = info.buffer;
	if (size > info.buffer.size) {
		status_t status = create_buffer(buffer, size);
		if (status != B_OK) {
			ERROR("no frame buffer for %" B_PRIu32 "x%" B_PRIu32 ": %s\n",
				width, virtualHeight, strerror(status));
			return status;
		}
	}

	status_t status;
	if (sameTiming) {
		// the planes follow in update_mode(); a new layout is redrawn
		uint8* shown = info.buffer.address + pageSize / timing.vdisplay
			* info.display_start;
		if (!sameLayout)
			memset(buffer.address, 0, pageSize);
		else if (buffer.address != shown)
			memmove(buffer.address, shown, pageSize);
		status = B_OK;
	} else {
		status = set_timing(timing, buffer, buffer.area == info.buffer.area);
		if (status != B_OK) {
			set_timing(info.timings[info.current_mode], info.buffer, false);
			show_page(info);
			update_cursor(info, true);
		}
	}
	if (status != B_OK) {
		if (buffer.area != info.buffer.area) {
			wait_frames(hdmi0_channel(), 2);
			delete_area(buffer.area);
		}
		return status;
	}

	if (buffer.area != info.buffer.area) {
		// The console moves first; the compositor may still read the old
		// buffer for a frame. A clone in a team keeps its pages.
		frame_buffer old = info.buffer;
		info.buffer = buffer;
		update_mode(info, index, combined, virtualHeight);
		sharedInfo.frame_buffer_generation++;
		wait_frames(hdmi0_channel(), 2);
		if (info.clone.shown)
			wait_frames(hdmi1_channel(), 2);
		delete_area(old.area);
	} else
		update_mode(info, index, combined, virtualHeight);
	update_cursor(info, true);
	return B_OK;
}


/*!	Flips: the firmware shows the page from the next frame on. */
static status_t
move_display(display_info& info, uint32 column, uint32 row)
{
	const firmware_timing& timing = info.timings[info.current_mode];
	if (column != 0 || row > info.virtual_height - timing.vdisplay)
		return B_BAD_VALUE;
	if (row == info.display_start)
		return B_OK;
	uint32 previous = info.display_start;
	info.display_start = row;
	status_t status = show_page(info);
	if (status != B_OK) {
		info.display_start = previous;
		return status;
	}
	info.shared_info->display_start = row;
	update_console(info);
	return B_OK;
}


//	#pragma mark - retrace


/*!	Releases the threads waiting on the retrace semaphore at the end of
	every frame of HDMI0. The firmware has the compositor's interrupt, but
	the compositor counts the frames of a channel, and the count goes up at
	the end of a frame: it is read from shortly before a frame is due until
	it changes. Without a frame (output off, mode change) the waiting
	threads are released on time anyway.
*/
static int32
retrace_thread(void* data)
{
	display_info& info = *(display_info*)data;
	bigtime_t due = 0;
		// when the next frame ends; 0 while that is not known
	while (!info.retrace_quit) {
		const firmware_timing& timing = info.timings[info.current_mode];
		bigtime_t period = timing.clock == 0 ? 0
			: (bigtime_t)timing.htotal * timing.vtotal * 1000 / timing.clock;
		if (period <= 0) {
			// the mode list is being made again (hot plug)
			period = 16667;
		}
		if (due != 0)
			snooze_until(due - kRetraceMargin, B_SYSTEM_TIMEBASE);

		// around the time it is due, or for a frame to find it again
		bigtime_t limit = (due != 0 ? due : system_time() + period)
			+ kRetraceMargin;
		bigtime_t poll = due != 0 ? kRetracePoll : 4 * kRetracePoll;
		int32 channel = hdmi0_channel();
		bool seen = false;
		if (channel >= 0) {
			uint32 count = frame_count(channel);
			while (!seen && system_time() < limit) {
				snooze(poll);
				seen = frame_count(channel) != count;
			}
		} else
			snooze(period);
		due = seen ? system_time() + period : 0;

		int32 waiting;
		sem_id sem = info.retrace_sem;
		if (get_sem_count(sem, &waiting) == B_OK && waiting < 0)
			release_sem_etc(sem, -waiting, B_DO_NOT_RESCHEDULE);
	}
	return 0;
}


/*!	The retrace semaphore, owned by the caller's team (app_server's, which
	asks first): a team cannot acquire the kernel's semaphores. It is made
	again if its team is gone.
*/
static status_t
retrace_semaphore(display_info& info, sem_id& _sem)
{
	sem_info semInfo;
	if (info.retrace_sem <= 0
		|| get_sem_info(info.retrace_sem, &semInfo) != B_OK) {
		sem_id sem = create_sem(0, "bcm2711 display retrace");
		if (sem < 0)
			return sem;
		set_sem_owner(sem, team_get_current_team_id());
		info.retrace_sem = sem;
	}
	if (info.retrace_thread <= 0) {
		info.retrace_thread = spawn_kernel_thread(retrace_thread,
			"bcm2711 display retrace", B_REAL_TIME_DISPLAY_PRIORITY, &info);
		if (info.retrace_thread < 0) {
			status_t status = info.retrace_thread;
			info.retrace_thread = 0;
			return status;
		}
		resume_thread(info.retrace_thread);
	}
	_sem = info.retrace_sem;
	return B_OK;
}


/*!	Anything but B_DPMS_ON turns HDMI0 and its copy off; on again, the
	planes are shown once more.
*/
static status_t
change_power(display_info& info, uint32 mode)
{
	if (mode != B_DPMS_ON && mode != B_DPMS_STAND_BY && mode != B_DPMS_SUSPEND
		&& mode != B_DPMS_OFF) {
		return B_BAD_VALUE;
	}
	uint32 power[2] = { kDisplay, mode == B_DPMS_ON ? 1u : 0u };
	status_t status = sMailbox->property(kTagSetDisplayPower, power, 2);
	if (status != B_OK)
		return status;
	if (info.clone.shown) {
		uint32 clonePower[2] = { kCloneDisplay, power[1] };
		if (sMailbox->property(kTagSetDisplayPower, clonePower, 2) != B_OK)
			ERROR("HDMI1: SET_DISPLAY_POWER not answered\n");
	}
	if (mode == B_DPMS_ON) {
		show_page(info);
		update_cursor(info, true);
	}
	info.powered = mode == B_DPMS_ON;
	info.shared_info->dpms_mode = info.powered ? B_DPMS_ON : B_DPMS_OFF;
	return B_OK;
}


/*!	The timings of \a edid HDMI0 can send into \a timings, the monitor's
	preferred one first; returns how many.
*/
static uint32
edid_modes(const uint8* edid, size_t length, firmware_timing* timings)
{
	uint32 count = edid_timings(edid, length, max_pixel_clock(), timings,
		BCM2711_DISPLAY_MAX_MODES);
	for (uint32 i = 0; i < count; i++)
		timings[i].display = kDisplay;
	return count;
}


/*!	Lists the modes across both heads while HDMI1 has a monitor. */
static void
update_heads(display_info& info)
{
	bcm2711_display_shared_info& sharedInfo = *info.shared_info;
	sharedInfo.heads = info.clone.shown ? 2 : 1;
	sharedInfo.mode_count = info.mode_count * sharedInfo.heads;
}


/*!	Takes \a count timings as the modes, and \a edid as the monitor's. Each
	is also a mode twice as wide, across both heads.
*/
static void
set_mode_list(display_info& info, const firmware_timing* timings,
	uint32 count, const uint8* edid, size_t edidLength)
{
	bcm2711_display_shared_info& sharedInfo = *info.shared_info;
	memcpy(sharedInfo.edid, edid, edidLength);
	sharedInfo.edid_length = edidLength;
	for (uint32 i = 0; i < count; i++) {
		const firmware_timing& timing = info.timings[i] = timings[i];
		display_mode& mode = sharedInfo.modes[i];
		mode.timing.pixel_clock = timing.clock;
		mode.timing.h_display = timing.hdisplay;
		mode.timing.h_sync_start = timing.hsync_start;
		mode.timing.h_sync_end = timing.hsync_end;
		mode.timing.h_total = timing.htotal;
		mode.timing.v_display = timing.vdisplay;
		mode.timing.v_sync_start = timing.vsync_start;
		mode.timing.v_sync_end = timing.vsync_end;
		mode.timing.v_total = timing.vtotal;
		mode.timing.flags = ((timing.flags & 1) != 0 ? B_POSITIVE_HSYNC : 0)
			| ((timing.flags & 2) != 0 ? B_POSITIVE_VSYNC : 0);
		mode.space = B_RGB32;
		mode.virtual_width = timing.hdisplay;
		mode.virtual_height = timing.vdisplay;
		mode.flags = B_8_BIT_DAC | B_PARALLEL_ACCESS | B_DPMS
			| B_HARDWARE_CURSOR | B_SCROLL;
		display_mode& combined = sharedInfo.modes[count + i] = mode;
		combined.virtual_width = 2 * timing.hdisplay;
	}
	info.mode_count = count;
	update_heads(info);
}


static void map_hotplug(hotplug_info& hotplug, phys_addr_t base,
	uint32 muxRegister, uint8 display, const char* name);
static void connect_clone(display_info& info);


/*!	Takes HDMI0 over: buffer, plane, the monitor's timing, the console.
	Fails without a lasting change unless the firmware showed the plane.
*/
static status_t
take_over(display_info& info)
{
	int32 channel = hdmi0_channel();
	if (channel < 0) {
		ERROR("HDMI0 has no compositor channel\n");
		return B_DEVICE_NOT_FOUND;
	}

	uint8 edid[256];
	size_t edidLength = read_edid(edid);
	firmware_timing timings[BCM2711_DISPLAY_MAX_MODES] = {};
	uint32 count = edid_modes(edid, edidLength, timings);
	if (count == 0) {
		ERROR("no EDID timing for HDMI0 up to %" B_PRIu32 " kHz\n",
			max_pixel_clock());
		return B_DEV_NOT_READY;
	}
	set_mode_list(info, timings, count, edid, edidLength);
	uint32 first;
	status_t status = create_mode_buffer(info, first);
	if (status != B_OK) {
		ERROR("no frame buffer for any mode: %s\n", strerror(status));
		return status;
	}
	const firmware_timing& timing = info.timings[first];
	uint32 width = timing.hdisplay;
	uint32 height = timing.vdisplay;

	// Show the plane over the current mode first: its display list has to
	// change, or firmware KMS is off and the boot frame buffer stays.
	uint32 outputWidth, outputHeight;
	channel_size(channel, outputWidth, outputHeight);
	uint32 list = display_list(channel);
	wait_frames(channel, 2);
	if (display_list(channel) != list) {
		ERROR("the display list changes by itself, cannot check planes\n");
		delete_area(info.buffer.area);
		info.buffer.area = -1;
		return B_NOT_SUPPORTED;
	}
	status = show_plane(info.buffer.physical, width, height, outputWidth,
		outputHeight);
	bigtime_t timeout = system_time() + kPlaneTimeout;
	while (status == B_OK && display_list(channel) == list
		&& system_time() < timeout) {
		snooze(5000);
	}
	if (status != B_OK || display_list(channel) == list) {
		ERROR("the firmware does not show planes (firmware KMS off?): %s\n",
			status != B_OK ? strerror(status) : "display list unchanged");
		remove_plane();
		wait_frames(channel, 2);
		delete_area(info.buffer.area);
		info.buffer.area = -1;
		return B_NOT_SUPPORTED;
	}

	// From here on the firmware no longer shows the boot frame buffer: the
	// plane is all there is, so the driver stays even if a check fails.
	set_timing(timing, info.buffer, false);
	info.shown = true;
	update_mode(info, first, false, timing.vdisplay);
	map_hotplug(info.hotplug, kHdmi0Base, kHvsDispEoln, kDisplay, "HDMI0");
	// Without its hot plug level, HDMI1 gets a copy if it has an EDID.
	map_hotplug(info.clone.hotplug, kHdmi1Base, kHvsDispDither,
		kCloneDisplay, "HDMI1");
	if (info.clone.hotplug.level_register == NULL
		|| info.clone.hotplug.connected) {
		connect_clone(info);
	}
	return B_OK;
}


//	#pragma mark - hot plug


/*!	Samples whether a monitor is connected to an output. While a compositor
	channel feeds the output, the firmware drives it and the HDMI block's
	clock runs: its hot plug level is read. Without a channel the block may
	be off and is not touched; every kEdidProbePolls polls the firmware is
	asked whether it has an EDID for the monitor instead (it keeps one after
	unplugging, so this sees monitors come rather than go). False when there
	is no sample this time.
*/
static bool
sample_hotplug(hotplug_info& hotplug, bool& level)
{
	if (output_channel(hotplug.mux_register) >= 0) {
		level = (*hotplug.level_register & 1) != 0;
		return true;
	}
	if (hotplug.polls++ % kEdidProbePolls != 0)
		return false;
	level = has_edid(hotplug.display);
	return true;
}


/*!	Maps the hot plug register of the HDMI block at \a base, unless the
	settings say no, and takes a first sample as the connection. Mapping
	does not touch the block.
*/
static void
map_hotplug(hotplug_info& hotplug, phys_addr_t base, uint32 muxRegister,
	uint8 display, const char* name)
{
	if (!sFollowHotplug) {
		INFO("%s hot plug not followed (settings)\n", name);
		return;
	}
	void* registers;
	hotplug.area = map_physical_memory("bcm2711 display hdmi", base,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA, &registers);
	if (hotplug.area < 0) {
		ERROR("cannot map %s's hot plug register: %s\n", name,
			strerror(hotplug.area));
		return;
	}
	hotplug.level_register
		= (volatile uint32*)((uint8*)registers + kHdmiHotplug);
	hotplug.mux_register = muxRegister;
	hotplug.display = display;
	bool fed = output_channel(muxRegister) >= 0;
	bigtime_t start = system_time();
	sample_hotplug(hotplug, hotplug.level);
	hotplug.connected = hotplug.level;
	INFO("%s %s, from the %s in %" B_PRId64 " µs\n", name,
		hotplug.connected ? "connected" : "not connected",
		fed ? "hot plug level" : "firmware's EDID (no channel)",
		system_time() - start);
}


/*!	Samples the connection; true when it changed: two samples in a row
	agree on a new state.
*/
static bool
hotplug_changed(hotplug_info& hotplug)
{
	bool level;
	if (hotplug.level_register == NULL || !sample_hotplug(hotplug, level))
		return false;
	bool stable = level == hotplug.level;
	hotplug.level = level;
	if (!stable || level == hotplug.connected)
		return false;
	hotplug.connected = level;
	return true;
}


/*!	Has HDMI1 show what HDMI0 shows, at the preferred timing of its
	monitor, scaled to fit. HDMI1 is not one of app_server's screens.
*/
static void
connect_clone(display_info& info)
{
	uint8 edid[256];
	size_t length = read_edid(edid, kCloneDisplay);
	firmware_timing timings[BCM2711_DISPLAY_MAX_MODES] = {};
	if (edid_timings(edid, length, max_pixel_clock(1), timings,
			B_COUNT_OF(timings)) == 0) {
		ERROR("HDMI1: no EDID timing (%" B_PRIuSIZE " bytes of EDID), no "
			"copy\n", length);
		return;
	}
	firmware_timing& timing = timings[0];
	timing.display = kCloneDisplay;
	status_t status = call_unanswered(kTagSetTiming, &timing, sizeof(timing));
	uint32 power[2] = { kCloneDisplay, 1 };
	if (status == B_OK)
		status = sMailbox->property(kTagSetDisplayPower, power, 2);

	// the channel may be off for a moment while the output changes
	bigtime_t timeout = system_time() + kTimingTimeout;
	int32 channel = -1;
	uint32 width = 0, height = 0;
	while (system_time() < timeout) {
		channel = hdmi1_channel();
		if (channel >= 0) {
			channel_size(channel, width, height);
			if (width == timing.hdisplay && height == timing.vdisplay)
				break;
		}
		snooze(10000);
	}

	clone_info& clone = info.clone;
	clone.timing = timing;
	clone.shown = true;
	update_heads(info);
	show_clone_page(info);
	update_cursor(info, true);
	INFO("HDMI1: %ux%u at %u Hz (%" B_PRIu32 " kHz, %s, channel %" B_PRId32
		" at %" B_PRIu32 "x%" B_PRIu32 "), HDMI0's picture at %" B_PRId32
		",%" B_PRId32 " %" B_PRIu32 "x%" B_PRIu32 "\n", timing.hdisplay,
		timing.vdisplay, timing.vrefresh, timing.clock, strerror(status),
		channel, width, height, clone.x, clone.y, clone.width, clone.height);
}


static void
disconnect_clone(display_info& info)
{
	if (!info.clone.shown)
		return;
	info.clone.shown = false;
	update_heads(info);
	remove_plane(kCloneDisplay, kClonePlane);
	remove_plane(kCloneDisplay, kCloneCursorPlane);
}


/*!	Follows HDMI0's hot plug level; app_server asks once a second. When a
	monitor is connected, HDMI0 gets its timing and planes again, as the
	firmware may have reset the output. If the monitor's EDID differs, its
	modes become the list and \a changed is set: app_server then sets the
	mode stored for the monitor, or its preferred one. The mode shown stays
	in the list until then. HDMI1 gets a copy while a monitor is connected
	to it, and the modes across both heads are listed then: its monitor
	coming or going sets \a changed too, so that app_server falls back to
	one head. While the outputs are off (DPMS), the registers are not read.
*/
static void
update_displays(display_info& info, bool& changed)
{
	changed = false;
	bcm2711_display_shared_info& sharedInfo = *info.shared_info;
	if (!info.powered)
		return;
	if (hotplug_changed(info.clone.hotplug)) {
		// the modes across both heads come or go
		changed = true;
		INFO("HDMI1: monitor %s\n",
			info.clone.hotplug.connected ? "connected" : "disconnected");
		if (info.clone.hotplug.connected)
			connect_clone(info);
		else
			disconnect_clone(info);
	}
	if (!hotplug_changed(info.hotplug))
		return;
	if (!info.hotplug.connected) {
		INFO("HDMI0: monitor disconnected\n");
		return;
	}

	uint8 edid[256];
	bigtime_t start = system_time();
	size_t length = read_edid(edid);
	INFO("HDMI0: monitor connected, %" B_PRIuSIZE " bytes of EDID in %"
		B_PRId64 " µs\n", length, system_time() - start);
	set_timing(info.timings[info.current_mode], info.buffer, false);
	show_page(info);
	update_cursor(info, true);
	if (length == 0 || (length == sharedInfo.edid_length
			&& memcmp(edid, sharedInfo.edid, length) == 0)) {
		return;
	}

	firmware_timing timings[BCM2711_DISPLAY_MAX_MODES] = {};
	uint32 count = edid_modes(edid, length, timings);
	if (count == 0) {
		ERROR("HDMI0: no timing in the new EDID, the modes stay\n");
		return;
	}
	const firmware_timing current = info.timings[info.current_mode];
	uint32 index = 0;
	while (index < count
		&& memcmp(&timings[index], &current, sizeof(current)) != 0) {
		index++;
	}
	if (index == count) {
		if (count == B_COUNT_OF(timings))
			count--;
		index = count;
		timings[count++] = current;
	}
	set_mode_list(info, timings, count, edid, length);
	info.current_mode = index;
	sharedInfo.current_mode = index + (info.combined ? count : 0);
	INFO("HDMI0: a new monitor, %" B_PRIu32 " modes, preferred %ux%u at %u "
		"Hz\n", count, timings[0].hdisplay, timings[0].vdisplay,
		timings[0].vrefresh);
	changed = true;
}


//	#pragma mark - device hooks


static status_t
device_open(const char* name, uint32 flags, void** _cookie)
{
	if (strcmp(name, sDeviceNames[0]) != 0)
		return B_BAD_VALUE;

	MutexLocker locker(sLock);
	if (!sInfo.shown) {
		sInfo.shared_area = create_area("bcm2711 display shared info",
			(void**)&sInfo.shared_info, B_ANY_KERNEL_ADDRESS,
			ROUND_TO_PAGE_SIZE(sizeof(bcm2711_display_shared_info)),
			B_FULL_LOCK,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
		if (sInfo.shared_area < 0)
			return sInfo.shared_area;
		memset(sInfo.shared_info, 0, sizeof(bcm2711_display_shared_info));

		status_t status = take_over(sInfo);
		if (status != B_OK) {
			delete_area(sInfo.shared_area);
			sInfo.shared_area = -1;
			return status;
		}
	}
	*_cookie = &sInfo;
	return B_OK;
}


static status_t
device_close(void* cookie)
{
	return B_OK;
}


static status_t
device_free(void* cookie)
{
	// The plane and the buffer stay when the last user is gone: the
	// firmware does not show anything else, and the console draws there.
	return B_OK;
}


static status_t
device_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	display_info* info = (display_info*)cookie;

	switch (op) {
		case B_GET_ACCELERANT_SIGNATURE:
			if (user_strlcpy((char*)buffer, BCM2711_DISPLAY_ACCELERANT_NAME,
					B_FILE_NAME_LENGTH) < B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;

		case BCM2711_DISPLAY_GET_PRIVATE_DATA:
			return user_memcpy(buffer, &info->shared_area, sizeof(area_id));

		case BCM2711_DISPLAY_CLONE_FRAME_BUFFER:
		{
			MutexLocker locker(sLock);
			void* address;
			area_id area = vm_clone_area(B_CURRENT_TEAM,
				"cloned frame buffer", &address, B_ANY_ADDRESS,
				B_READ_AREA | B_WRITE_AREA, 0, info->buffer.area, true);
			if (area < 0)
				return area;
			// A clone of a RAM area is mapped cacheable: what app_server
			// draws would reach the compositor only when the CPU's cache
			// writes it back, as torn or stale pieces on the screen.
			status_t status = vm_set_area_memory_type(area,
				info->buffer.physical, B_WRITE_COMBINING_MEMORY);
			if (status != B_OK) {
				_user_delete_area(area);
				return status;
			}
			return _user_get_area_info(area, (area_info*)buffer);
		}

		case BCM2711_DISPLAY_SET_DISPLAY_MODE:
		{
			bcm2711_display_set_mode mode;
			if (user_memcpy(&mode, buffer, sizeof(mode)) != B_OK)
				return B_BAD_ADDRESS;
			MutexLocker locker(sLock);
			return change_mode(*info, mode.index, mode.virtual_height);
		}

		case BCM2711_DISPLAY_SET_DPMS_MODE:
		{
			uint32 value;
			if (user_memcpy(&value, buffer, sizeof(value)) != B_OK)
				return B_BAD_ADDRESS;
			MutexLocker locker(sLock);
			return change_power(*info, value);
		}

		case BCM2711_DISPLAY_MOVE_DISPLAY:
		{
			uint16 start[2];
			if (user_memcpy(start, buffer, sizeof(start)) != B_OK)
				return B_BAD_ADDRESS;
			MutexLocker locker(sLock);
			return move_display(*info, start[0], start[1]);
		}

		case BCM2711_DISPLAY_GET_RETRACE_SEMAPHORE:
		{
			MutexLocker locker(sLock);
			sem_id sem;
			status_t status = retrace_semaphore(*info, sem);
			if (status != B_OK)
				return status;
			return user_memcpy(buffer, &sem, sizeof(sem));
		}

		case BCM2711_DISPLAY_SET_CURSOR_BITMAP:
		{
			bcm2711_display_cursor_bitmap bitmap;
			if (user_memcpy(&bitmap, buffer, sizeof(bitmap)) != B_OK)
				return B_BAD_ADDRESS;
			MutexLocker locker(sLock);
			return define_cursor(*info, bitmap);
		}

		case BCM2711_DISPLAY_MOVE_CURSOR:
		{
			uint16 position[2];
			if (user_memcpy(position, buffer, sizeof(position)) != B_OK)
				return B_BAD_ADDRESS;
			MutexLocker locker(sLock);
			info->cursor.x = position[0];
			info->cursor.y = position[1];
			update_cursor(*info, false);
			return B_OK;
		}

		case BCM2711_DISPLAY_SHOW_CURSOR:
		{
			uint32 visible;
			if (user_memcpy(&visible, buffer, sizeof(visible)) != B_OK)
				return B_BAD_ADDRESS;
			if (visible > 1)
				return B_BAD_VALUE;
			MutexLocker locker(sLock);
			info->cursor.visible = visible != 0;
			update_cursor(*info, false);
			return B_OK;
		}

		case BCM2711_DISPLAY_UPDATE_DISPLAYS:
		{
			bool changed;
			{
				MutexLocker locker(sLock);
				update_displays(*info, changed);
			}
			uint32 value = changed ? 1 : 0;
			return user_memcpy(buffer, &value, sizeof(value));
		}

		case BCM2711_DISPLAY_SET_SWAP_HEADS:
		{
			uint32 swap;
			if (user_memcpy(&swap, buffer, sizeof(swap)) != B_OK)
				return B_BAD_ADDRESS;
			if (swap > 1)
				return B_BAD_VALUE;
			MutexLocker locker(sLock);
			info->swap_heads = swap != 0;
			info->shared_info->swap_heads = swap;
			show_page(*info);
			update_cursor(*info, true);
			return B_OK;
		}
	}

	return B_DEV_INVALID_IOCTL;
}


static device_hooks sDeviceHooks = {
	device_open,
	device_close,
	device_free,
	device_ioctl,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL
};


//	#pragma mark - driver


extern "C" status_t
init_hardware(void)
{
	// as the framebuffer driver: a UEFI frame buffer, no VESA
	if (get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL) == NULL
		|| get_boot_item(VESA_MODES_BOOT_INFO, NULL) != NULL) {
		return B_ERROR;
	}

	// The mailbox module only loads under the Raspberry Pi UEFI firmware.
	module_info* mailbox;
	if (get_module(BCM2711_MAILBOX_MODULE_NAME, &mailbox) != B_OK)
		return B_ERROR;
	put_module(BCM2711_MAILBOX_MODULE_NAME);
	return B_OK;
}


extern "C" status_t
init_driver(void)
{
	status_t status = get_module(BCM2711_MAILBOX_MODULE_NAME,
		(module_info**)&sMailbox);
	if (status != B_OK)
		return status;

	status = map_compositor();
	if (status != B_OK) {
		ERROR("no compositor in the ACPI tables: %s\n", strerror(status));
		put_module(BCM2711_MAILBOX_MODULE_NAME);
		return status;
	}

	void* settings = load_driver_settings(DEVICE_NAME);
	sFollowHotplug = get_driver_boolean_parameter(settings, "hot_plug", true,
		true);
	unload_driver_settings(settings);
	return B_OK;
}


extern "C" void
uninit_driver(void)
{
	if (sInfo.retrace_thread > 0) {
		sInfo.retrace_quit = true;
		status_t result;
		wait_for_thread(sInfo.retrace_thread, &result);
	}
	if (sInfo.retrace_sem > 0)
		delete_sem(sInfo.retrace_sem);
	if (sInfo.shown) {
		// The firmware has nothing else to show; the screen stays black
		// until the next driver or reboot.
		frame_buffer_update(0, 0, 0, 0, 0);
		sInfo.cursor.visible = false;
		update_cursor(sInfo, true);
		remove_plane();
		bool cloned = sInfo.clone.shown;
		disconnect_clone(sInfo);
		int32 channel = hdmi0_channel();
		if (channel >= 0)
			wait_frames(channel, 2);
		else
			snooze(100000);
		if (cloned)
			wait_frames(hdmi1_channel(), 2);
		if (sInfo.cursor.buffer.address != NULL)
			delete_area(sInfo.cursor.buffer.area);
		delete_area(sInfo.buffer.area);
		delete_area(sInfo.shared_area);
		sInfo.shown = false;
	}
	if (sInfo.hotplug.level_register != NULL)
		delete_area(sInfo.hotplug.area);
	if (sInfo.clone.hotplug.level_register != NULL)
		delete_area(sInfo.clone.hotplug.area);
	delete_area(sHvsArea);
	put_module(BCM2711_MAILBOX_MODULE_NAME);
}


extern "C" const char**
publish_devices(void)
{
	return sDeviceNames;
}


extern "C" device_hooks*
find_device(const char* name)
{
	if (strcmp(name, sDeviceNames[0]) == 0)
		return &sDeviceHooks;
	return NULL;
}
