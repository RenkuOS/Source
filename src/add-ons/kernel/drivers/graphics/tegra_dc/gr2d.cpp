/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	The 2D engine of the NVIDIA Tegra 2, used to copy what app_server has
	drawn from its back buffer to the frame buffer.

	The engine takes its register writes from a channel of the host1x, which
	reads them from memory (the push buffer). A command at the end of each job
	has the engine count up a sync point when it is done, and the host1x
	interrupts when that reaches a threshold.

	Neither of them sees the CPU's caches. The back buffer is cached, as
	app_server reads it a lot, and what is still in the caches is written back
	before the engine reads it.

	Nothing here is touched before app_server asks for a back buffer. If the
	engine does not answer, it is left alone until the driver is loaded again,
	and app_server copies with the CPU as it does without it.
*/


#include "gr2d.h"

#include <string.h>

#include <KernelExport.h>

#include <arch_cpu.h>
#include <lock.h>
#include <smp.h>
#include <team.h>
#include <util/AutoLock.h>
#include <vm/vm.h>


#define ERROR(x...) dprintf("tegra_dc: " x)


#define TEGRA20_CAR_BASE		0x60006000
#define CAR_RST_DEVICES_L		0x004
#define CAR_CLK_OUT_ENB_L		0x010
#define CAR_CLK_SOURCE_G2D		0x15c
// 216 MHz divided by 1.5: up to 171 MHz work with a core voltage of 1.0 V
#define CAR_CLK_SOURCE_PLLP_144	((2u << 30) | 1)
#define CAR_RST_DEV_L_SET		0x300
#define CAR_RST_DEV_L_CLR		0x304
#define CAR_CLK_ENB_L_SET		0x320
#define CAR_CLK_ENB_L_CLR		0x324
#define CAR_2D_BIT				(1u << 21)
#define CAR_HOST1X_BIT			(1u << 28)

#define TEGRA20_HOST1X_BASE		0x50000000
#define TEGRA20_HOST1X_SIZE		0x24000
#define TEGRA20_HOST1X_SYNCPT_INTERRUPT	(32 + 65)

// Each channel has its own registers. The display driver doesn't use any.
#define GR2D_CHANNEL			1
#define HOST1X_CHANNEL(reg)		(GR2D_CHANNEL * 0x4000 + (reg))
#define CHANNEL_DMASTART		HOST1X_CHANNEL(0x14)
#define CHANNEL_DMAPUT			HOST1X_CHANNEL(0x18)
#define CHANNEL_DMAGET			HOST1X_CHANNEL(0x1c)
#define CHANNEL_DMAEND			HOST1X_CHANNEL(0x20)
#define CHANNEL_DMACTRL			HOST1X_CHANNEL(0x24)
#define DMACTRL_STOP			(1u << 0)
#define DMACTRL_GET_RESET		(1u << 1)
#define DMACTRL_INIT_GET		(1u << 2)

// The display controllers count their vertical blanks in 26 and 27.
#define GR2D_SYNCPT				18
#define SYNC_THRESH_INT_STATUS	0x3040
#define SYNC_THRESH_INT_DISABLE	0x3060
#define SYNC_THRESH_INT_ENABLE	0x3068
#define SYNC_CHANNEL_TEARDOWN	0x30b0
#define SYNC_SYNCPT				(0x3400 + GR2D_SYNCPT * 4)
#define SYNC_SYNCPT_INT_THRESH	(0x3500 + GR2D_SYNCPT * 4)

// Channel commands
#define CLASS_GR2D				0x51
#define OP_SET_CLASS(id)		((id) << 6)
#define OP_INCREASING(reg, count)	((1u << 28) | ((reg) << 16) | (count))
#define OP_MASK(reg, mask)		((3u << 28) | ((reg) << 16) | (mask))
#define OP_NOP					(2u << 28)

// Registers of the engine
#define G2_INCR_SYNCPT			0x00
#define INCR_SYNCPT_OP_DONE		(1u << 8)
#define G2_TRIGGER				0x09	// the register that starts it
#define G2_CMDSEL				0x0c
#define G2_CONTROL_SECOND		0x1e	// and CONTROL_MAIN, ROP_FADE
#define CONTROL_MAIN_32_BIT		(2u << 16)
#define CONTROL_MAIN_SAME_DEPTH	(1u << 20)
#define ROP_COPY				0xcc
#define G2_DST_BASE				0x2b
#define G2_DST_STRIDE			0x2e
#define G2_SRC_BASE				0x31
#define G2_SRC_STRIDE			0x33
#define G2_SRC_SIZE				0x37	// and DST_SIZE, SRC_POS, DST_POS
#define G2_DST_POS				0x3a
#define G2_TILE_MODE			0x46


static const uint32 kPushBufferSize = B_PAGE_SIZE;
static const uint32 kSetupWords = 18;
static const uint32 kRectWords = 6;
static const bigtime_t kTimeout = 100000;
static const uint32 kMaxLostInterrupts = 10;
	// each of them costs kTimeout


static mutex sEngineLock = MUTEX_INITIALIZER("tegra 2d engine");

static struct {
	area_id				car_area;
	area_id				host_area;
	area_id				push_area;
	volatile uint32*	car;
	volatile uint32*	host;
	volatile uint32*	push;
	phys_addr_t			push_physical;
	uint32				put;			// in words
	sem_id				done_sem;
	bool				ready;
	bool				failed;
	uint32				lost_interrupts;

	area_id				back_area;
	team_id				back_team;		// that asked for it
	phys_addr_t			back_physical;
	uint32				back_height;
	uint32				back_bytes_per_row;
} sEngine = { -1, -1, -1, NULL, NULL, NULL, 0, 0, -1, false, false, 0, -1, -1,
	0, 0, 0 };


static inline uint32
read_host(uint32 reg)
{
	return sEngine.host[reg / 4];
}


static inline void
write_host(uint32 reg, uint32 value)
{
	sEngine.host[reg / 4] = value;
}


static inline uint32
read_car(uint32 reg)
{
	return sEngine.car[reg / 4];
}


static inline void
write_car(uint32 reg, uint32 value)
{
	sEngine.car[reg / 4] = value;
}


static inline void
push(uint32 first, uint32 second)
{
	// The channel fetches commands in pairs.
	sEngine.push[sEngine.put++] = first;
	sEngine.push[sEngine.put++] = second;
}


static status_t
map_registers(const char* name, phys_addr_t base, size_t size, area_id& _area,
	volatile uint32*& _registers)
{
	void* address;
	_area = map_physical_memory(name, base, size, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
	if (_area < 0)
		return _area;
	_registers = (volatile uint32*)address;
	return B_OK;
}


static status_t
allocate_contiguous(const char* name, size_t size, area_id& _area,
	void*& _address, phys_addr_t& _physical)
{
	area_id area = create_area(name, &_address, B_ANY_KERNEL_ADDRESS, size,
		B_32_BIT_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (area < 0)
		return area;

	physical_entry entry;
	status_t status = get_memory_map(_address, size, &entry, 1);
	if (status != B_OK) {
		delete_area(area);
		return status;
	}

	memset(_address, 0, size);
	_area = area;
	_physical = entry.address;
	return B_OK;
}


/*!	The push buffer from its start. The channel must have nothing left to do.
*/
static void
restart_channel()
{
	write_host(CHANNEL_DMACTRL, DMACTRL_STOP);
	write_host(CHANNEL_DMASTART, sEngine.push_physical);
	write_host(CHANNEL_DMAPUT, 0);
	write_host(CHANNEL_DMAEND, kPushBufferSize);
	write_host(CHANNEL_DMACTRL,
		DMACTRL_STOP | DMACTRL_GET_RESET | DMACTRL_INIT_GET);
	write_host(CHANNEL_DMACTRL, 0);
	sEngine.put = 0;
}


static int32
syncpt_interrupt(void* /*data*/)
{
	const uint32 bit = 1u << GR2D_SYNCPT;
	if ((read_host(SYNC_THRESH_INT_STATUS) & bit) == 0)
		return B_UNHANDLED_INTERRUPT;

	write_host(SYNC_THRESH_INT_DISABLE, bit);
	write_host(SYNC_THRESH_INT_STATUS, bit);
	release_sem_etc(sEngine.done_sem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


static void
delete_all()
{
	if (sEngine.done_sem >= 0)
		delete_sem(sEngine.done_sem);
	delete_area(sEngine.push_area);
	delete_area(sEngine.host_area);
	delete_area(sEngine.car_area);
	sEngine.done_sem = sEngine.push_area = -1;
	sEngine.host_area = sEngine.car_area = -1;
}


static status_t
init_engine()
{
	if (sEngine.failed)
		return B_DEV_NOT_READY;
	if (sEngine.ready)
		return B_OK;

	void* address = NULL;
	status_t status = map_registers("tegra 2d car", TEGRA20_CAR_BASE,
		B_PAGE_SIZE, sEngine.car_area, sEngine.car);

	// The display controllers are behind the host1x: it runs, or its
	// registers must not be touched.
	if (status == B_OK && ((read_car(CAR_CLK_OUT_ENB_L) & CAR_HOST1X_BIT) == 0
			|| (read_car(CAR_RST_DEVICES_L) & CAR_HOST1X_BIT) != 0)) {
		status = B_DEV_NOT_READY;
	}
	if (status == B_OK) {
		status = map_registers("tegra host1x", TEGRA20_HOST1X_BASE,
			TEGRA20_HOST1X_SIZE, sEngine.host_area, sEngine.host);
	}
	if (status == B_OK) {
		status = allocate_contiguous("tegra 2d commands", kPushBufferSize,
			sEngine.push_area, address, sEngine.push_physical);
	}
	if (status == B_OK) {
		sEngine.push = (volatile uint32*)address;
		status = vm_set_area_memory_type(sEngine.push_area,
			sEngine.push_physical, B_WRITE_COMBINING_MEMORY);
	}
	if (status == B_OK) {
		sEngine.done_sem = create_sem(0, "tegra 2d done");
		if (sEngine.done_sem < 0)
			status = sEngine.done_sem;
	}
	if (status == B_OK) {
		write_host(SYNC_THRESH_INT_DISABLE, 1u << GR2D_SYNCPT);
		write_host(SYNC_THRESH_INT_STATUS, 1u << GR2D_SYNCPT);
		status = install_io_interrupt_handler(TEGRA20_HOST1X_SYNCPT_INTERRUPT,
			syncpt_interrupt, NULL, 0);
	}
	if (status != B_OK) {
		ERROR("no 2D engine: %s\n", strerror(status));
		delete_all();
		sEngine.failed = true;
		return status;
	}

	write_car(CAR_RST_DEV_L_SET, CAR_2D_BIT);
	write_car(CAR_CLK_ENB_L_SET, CAR_2D_BIT);
	write_car(CAR_CLK_SOURCE_G2D, CAR_CLK_SOURCE_PLLP_144);
	read_car(CAR_CLK_SOURCE_G2D);
	snooze(2000);
	write_car(CAR_RST_DEV_L_CLR, CAR_2D_BIT);
	read_car(CAR_RST_DEVICES_L);
	snooze(100);
	write_car(CAR_CLK_ENB_L_CLR, CAR_2D_BIT);

	restart_channel();
	sEngine.ready = true;
	return B_OK;
}


/*!	Works by set and way: a line that moves to the other CPU's cache while both
	do this can be missed. That would show a few old pixels until the next
	copy, which is not worth stopping the other CPU for.
*/
static void
clean_level_1(void* /*cookie*/, int /*cpu*/)
{
	arm_clean_invalidate_dcache_all();
}


static inline bool
syncpt_reached(uint32 value)
{
	// 16 bits are compared by the interrupt, too
	return (int16)(read_host(SYNC_SYNCPT) - value) >= 0;
}


static void
enable_syncpt_interrupt(uint32 value)
{
	write_host(SYNC_SYNCPT_INT_THRESH, value & 0xffff);
	write_host(SYNC_THRESH_INT_STATUS, 1u << GR2D_SYNCPT);
	write_host(SYNC_THRESH_INT_ENABLE, 1u << GR2D_SYNCPT);
}


static status_t
wait_for_engine(uint32 value)
{
	const bigtime_t deadline = system_time() + kTimeout;
	while (acquire_sem_etc(sEngine.done_sem, 1, B_ABSOLUTE_TIMEOUT, deadline)
			== B_OK) {
		if (syncpt_reached(value))
			return B_OK;

		// Too early: only the time says whether something is wrong
		snooze(100);
		enable_syncpt_interrupt(value);

		// If it got done just before that, its interrupt was cleared.
		if (syncpt_reached(value)) {
			write_host(SYNC_THRESH_INT_DISABLE, 1u << GR2D_SYNCPT);
			return B_OK;
		}
	}

	write_host(SYNC_THRESH_INT_DISABLE, 1u << GR2D_SYNCPT);
	if (syncpt_reached(value)) {
		// The copy is there and the engine has nothing left to do. A single
		// late interrupt is no reason to give it up.
		ERROR("the 2D engine is done, but there was no interrupt\n");
		if (++sEngine.lost_interrupts >= kMaxLostInterrupts) {
			ERROR("too many lost interrupts, not using the 2D engine\n");
			sEngine.failed = true;
		}
		return B_OK;
	}

	ERROR("the 2D engine doesn't answer (sync point %#" B_PRIx32
		" instead of %#" B_PRIx32 ", put %#" B_PRIx32 ", get %#" B_PRIx32
		")\n", read_host(SYNC_SYNCPT), value, read_host(CHANNEL_DMAPUT),
		read_host(CHANNEL_DMAGET));

	// It may still read its commands and buffers: they are kept, and so is its
	// clock, as it may be in the middle of a memory access.
	write_host(CHANNEL_DMACTRL, DMACTRL_STOP);
	write_host(SYNC_CHANNEL_TEARDOWN, 1u << GR2D_CHANNEL);
	sEngine.failed = true;
	return B_TIMED_OUT;
}


//	#pragma mark -


/*!	Allocates the buffer gr2d_present() copies from, in place of the last one,
	and clones it into the calling team, which owns the clone. The memory is
	there for as long as either of them is.
	There is only one: while the team that asked for it is alive, no other team
	gets one or can copy from it.
*/
status_t
gr2d_allocate_back_buffer(uint32 height, uint32 bytesPerRow, area_id& _clone)
{
	MutexLocker _(sEngineLock);

	status_t status = init_engine();
	if (status != B_OK)
		return status;

	const team_id team = team_get_current_team_id();
	team_info info;
	if (sEngine.back_area >= 0 && sEngine.back_team != team
		&& get_team_info(sEngine.back_team, &info) == B_OK) {
		return B_BUSY;
	}

	delete_area(sEngine.back_area);
	sEngine.back_area = -1;

	void* address;
	size_t size = ROUNDUP((size_t)height * bytesPerRow, B_PAGE_SIZE);
	status = allocate_contiguous("tegra 2d back buffer", size,
		sEngine.back_area, address, sEngine.back_physical);
	if (status != B_OK)
		return status;

	area_id clone = vm_clone_area(B_CURRENT_TEAM, "back buffer", &address,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, REGION_NO_PRIVATE_MAP,
		sEngine.back_area, true);
	if (clone < 0) {
		delete_area(sEngine.back_area);
		sEngine.back_area = -1;
		return clone;
	}

	sEngine.back_team = team;
	sEngine.back_height = height;
	sEngine.back_bytes_per_row = bytesPerRow;
	_clone = clone;
	return B_OK;
}


/*!	Copies the rectangles from the back buffer to the same place in the frame
	buffer, which has 32 bits per pixel, and waits until they are there.
*/
status_t
gr2d_present(phys_addr_t frameBuffer, uint32 width, uint32 height,
	uint32 bytesPerRow, const fill_rect_params* rects, uint32 count)
{
	MutexLocker _(sEngineLock);

	if (!sEngine.ready || sEngine.back_area < 0)
		return B_NO_INIT;
	if (sEngine.failed)
		return B_DEV_NOT_READY;
	if (sEngine.back_team != team_get_current_team_id())
		return B_NOT_ALLOWED;
	if (count == 0 || count > TEGRA_DC_MAX_PRESENT_RECTS)
		return B_BAD_VALUE;

	height = min_c(height, sEngine.back_height);
	width = min_c(width, sEngine.back_bytes_per_row / 4);
	for (uint32 i = 0; i < count; i++) {
		if (rects[i].left > rects[i].right || rects[i].top > rects[i].bottom
			|| rects[i].right >= width || rects[i].bottom >= height) {
			return B_BAD_VALUE;
		}
	}

	// What the CPUs have drawn has to be in memory. The level 1 caches are
	// small, and the outer cache finds what it has to write by itself: that
	// is a lot faster than looking for every line of a large rectangle.
	call_all_cpus_sync(&clean_level_1, NULL);
	arm_outer_cache_clean_all();

	STATIC_ASSERT((kSetupWords + TEGRA_DC_MAX_PRESENT_RECTS * kRectWords + 2)
		* 4 <= kPushBufferSize);
	if ((sEngine.put + kSetupWords + count * kRectWords + 2) * 4
			> kPushBufferSize) {
		restart_channel();
	}

	push(OP_SET_CLASS(CLASS_GR2D), OP_MASK(G2_TRIGGER, 0x9));
	push(G2_DST_POS, 0);
	push(OP_MASK(G2_CONTROL_SECOND, 0x7), 0);
	push(CONTROL_MAIN_32_BIT | CONTROL_MAIN_SAME_DEPTH, ROP_COPY);
	push(OP_MASK(G2_DST_BASE, 0x9), frameBuffer);
	push(bytesPerRow, OP_MASK(G2_SRC_BASE, 0x5));
	push(sEngine.back_physical, sEngine.back_bytes_per_row);
	push(OP_INCREASING(G2_TILE_MODE, 1), 0);
	push(OP_NOP, OP_NOP);

	for (uint32 i = 0; i < count; i++) {
		const fill_rect_params& rect = rects[i];
		const uint32 size = (uint32)(rect.bottom - rect.top + 1) << 16
			| (rect.right - rect.left + 1);
		const uint32 position = (uint32)rect.top << 16 | rect.left;
		push(OP_NOP, OP_INCREASING(G2_SRC_SIZE, 4));
		push(size, size);
		push(position, position);
	}

	const uint32 value = read_host(SYNC_SYNCPT) + 1;
	push(OP_INCREASING(G2_INCR_SYNCPT, 1), INCR_SYNCPT_OP_DONE | GR2D_SYNCPT);

	enable_syncpt_interrupt(value);

	// The clock only runs while there is something to do.
	write_car(CAR_CLK_ENB_L_SET, CAR_2D_BIT);
	read_car(CAR_CLK_OUT_ENB_L);
	spin(2);

	// The commands have to be in memory before the channel is told. They are
	// not cached, but may still be in the store buffer of the outer cache.
	memory_full_barrier();
	arm_outer_cache_idle_sync();
	write_host(CHANNEL_DMAPUT, sEngine.put * 4);

	status_t status = wait_for_engine(value);
	if (status == B_OK)
		write_car(CAR_CLK_ENB_L_CLR, CAR_2D_BIT);
	return status;
}


void
gr2d_uninit()
{
	MutexLocker _(sEngineLock);

	if (!sEngine.ready)
		return;

	write_host(CHANNEL_DMACTRL, DMACTRL_STOP);
	write_host(SYNC_THRESH_INT_DISABLE, 1u << GR2D_SYNCPT);
	remove_io_interrupt_handler(TEGRA20_HOST1X_SYNCPT_INTERRUPT,
		syncpt_interrupt, NULL);

	if (sEngine.failed) {
		// The engine may still read these: their memory is never freed.
		sEngine.push_area = -1;
		sEngine.back_area = -1;
	}
	delete_area(sEngine.back_area);
	sEngine.back_area = -1;
	sEngine.ready = false;
	delete_all();
}
