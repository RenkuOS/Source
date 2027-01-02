/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The hardware: clock, power, MMUs, caches, resets, the start of jobs and the
	interrupts.

	Between jobs the processors are freshly reset and their MMUs lead every
	address to one spare page. So the GPU cannot reach memory of a program
	unless a job of that program runs.
*/


#include "mali_private.h"

#include <kernel.h>
#include <util/AutoLock.h>


// Registers of the SoC (S905X datasheet, chapters 16, 17 and 21). The
// addresses belong to the SoC, the compatible string stands for them.

#define HIU_BASE					0xc883c000
#define HIU_SIZE					0x1000
#define HHI_MALI_CLK_CNTL			(0x6c * 4)
#define		MALI_CLK_SELECT_SECOND		(1u << 31)
#define		MALI_CLK_FIRST_MASK			0xfffu
#define		MALI_CLK_FCLK_DIV4			(5u << 9)
#define		MALI_CLK_FCLK_DIV3			(6u << 9)
#define		MALI_CLK_ENABLE				(1u << 8)
	// bits 6:0 are the divider - 1
#define HHI_MPLL_CNTL6				(0xa5 * 4)
#define		MPLL_CNTL6_DIV3_ENABLE		(1u << 28)
#define		MPLL_CNTL6_DIV4_ENABLE		(1u << 29)

#define RESET_BASE					0xc1104000
#define RESET_SIZE					0x1000
#define RESET0_LEVEL				0x480
#define		RESET0_MALI_CAPB3			(1u << 20)
#define RESET2_LEVEL				0x488
#define		RESET2_MALI					(1u << 14)

#define AO_BASE						0xc8100000
#define AO_SIZE						0x1000
#define GEN_PWR_ISO_CNTL0			0xec
#define GEN_PWR_SLEEP_ACK0			0xf0
#define		SLEEP_ACK_MALI_SHIFT		4
	// the domains in the order of the power registers, 1 = off

// The upper half of a version register
#define PRODUCT_MALI450_GP			0x0d07
#define PRODUCT_MALI450_PP			0xcf07

static const uint32 kPowerDomains = 3;
	// GP, PP0, and PP1 with PP2
static const bigtime_t kPowerTimeout = 100000;
static const bigtime_t kRegisterTimeout = 10000;

static const int32 kHotTemperature = 80;
	// Beelink's Android slows the GPU down from here on (its device tree)
static const int32 kCoolTemperature = 75;
	// to go back to the fast clock
static const bigtime_t kFastInterval = 1000000;
static const bigtime_t kSlowInterval = 10000000;
	// so the slow clock stays for at least this long


static inline uint32
read32(addr_t address)
{
	return *(volatile uint32*)address;
}


static inline void
write32(addr_t address, uint32 value)
{
	*(volatile uint32*)address = value;
}


static area_id
map_registers(phys_addr_t base, size_t size, addr_t* _address)
{
	return map_physical_memory("meson_mali registers", base, size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)_address);
}


//	#pragma mark - power


static void
disable_clock(mali_info* info)
{
	write32(info->hiu + HHI_MALI_CLK_CNTL,
		read32(info->hiu + HHI_MALI_CLK_CNTL) & ~MALI_CLK_ENABLE);
}


/*!	Runs the GPU from the first clock, at 666 MHz from FCLK_DIV3 or at 500 MHz
	from FCLK_DIV4. Beelink's Android has both in its device tree, with the same
	voltage.
*/
static void
enable_clock(mali_info* info)
{
	uint32 source = info->fast ? MALI_CLK_FCLK_DIV3 : MALI_CLK_FCLK_DIV4;
	uint32 enable = info->fast
		? MPLL_CNTL6_DIV3_ENABLE : MPLL_CNTL6_DIV4_ENABLE;
	uint32 dividers = read32(info->hiu + HHI_MPLL_CNTL6);
	if ((dividers & enable) == 0) {
		INFO("turning FCLK_DIV%d on\n", info->fast ? 3 : 4);
		write32(info->hiu + HHI_MPLL_CNTL6, dividers | enable);
	}

	// change the source only while the clock is off
	disable_clock(info);
	read32(info->hiu + HHI_MALI_CLK_CNTL);
	spin(10);
	uint32 clock = read32(info->hiu + HHI_MALI_CLK_CNTL)
		& ~(MALI_CLK_SELECT_SECOND | MALI_CLK_FIRST_MASK);
	write32(info->hiu + HHI_MALI_CLK_CNTL, clock);
	write32(info->hiu + HHI_MALI_CLK_CNTL, clock | source);
	write32(info->hiu + HHI_MALI_CLK_CNTL, clock | source | MALI_CLK_ENABLE);

	// the clock must run before the first access to the GPU
	read32(info->hiu + HHI_MALI_CLK_CNTL);
	spin(10);
}


/*!	Picks the clock by the temperature of the SoC, before a job. An idle GPU
	needs no watching. Without a reading the clock is the slow one; the next
	try can find the module or the sensor ready.
*/
void
update_clock(mali_info* info)
{
	if (system_time() < info->nextReading)
		return;

	if (info->scpi == NULL && get_module(MESON_SCPI_MODULE_NAME,
			(module_info**)&info->scpi) != B_OK) {
		info->scpi = NULL;
	}
	int32 celsius;
	bool known = info->scpi != NULL
		&& info->scpi->get_temperature(&celsius) == B_OK;
	bool fast = known
		&& celsius < (info->fast ? kHotTemperature : kCoolTemperature);
	info->nextReading = system_time() + (fast ? kFastInterval : kSlowInterval);
	if (fast == info->fast)
		return;

	// what was written to the GPU has to arrive before its clock stops
	read32(info->gpu + MALI_GP + GP_VERSION);
	info->fast = fast;
	enable_clock(info);
	if (known) {
		INFO("clock %d MHz at %" B_PRId32 " C\n", fast ? 666 : 500, celsius);
	} else
		INFO("clock 500 MHz, no temperature\n");
}


static void
release_reset(mali_info* info, uint32 offset, uint32 bit)
{
	uint32 level = read32(info->reset + offset);
	if ((level & bit) != 0)
		return;
	INFO("releasing the reset at %#" B_PRIx32 "\n", offset);
	write32(info->reset + offset, level | bit);
	read32(info->reset + offset);
	spin(10);
}


static status_t
switch_domain(mali_info* info, uint32 domain, bool on)
{
	uint32 off = 1u << (SLEEP_ACK_MALI_SHIFT + domain);
	if (((read32(info->ao + GEN_PWR_SLEEP_ACK0) & off) == 0) == on)
		return B_OK;

	addr_t unit = info->gpu + MALI_POWER;
	write32(unit + POWER_INTERRUPT_CLEAR, POWER_COMMAND_DONE);
	write32(unit + (on ? POWER_ON : POWER_OFF), 1u << domain);
	bigtime_t timeout = system_time() + kPowerTimeout;
	while (((read32(info->ao + GEN_PWR_SLEEP_ACK0) & off) == 0) != on
		|| (read32(unit + POWER_INTERRUPT_RAW) & POWER_COMMAND_DONE) == 0) {
		if (system_time() > timeout) {
			ERROR("power domain %" B_PRIu32 " does not go %s, state %#"
				B_PRIx32 "\n", domain, on ? "on" : "off",
				read32(info->ao + GEN_PWR_SLEEP_ACK0));
			return B_TIMED_OUT;
		}
		snooze(10);
	}
	write32(unit + POWER_INTERRUPT_CLEAR, POWER_COMMAND_DONE);
	return B_OK;
}


static status_t
power_down(mali_info* info)
{
	status_t status = B_OK;
	for (uint32 i = kPowerDomains; status == B_OK && i-- > 0;)
		status = switch_domain(info, i, false);
	disable_clock(info);
	info->powered = false;
	return status;
}


/*!	One domain after the other, as the datasheet asks for (table II.17.4). */
static status_t
power_up(mali_info* info)
{
	enable_clock(info);
	release_reset(info, RESET0_LEVEL, RESET0_MALI_CAPB3);
	release_reset(info, RESET2_LEVEL, RESET2_MALI);

	info->powered = true;

	write32(info->gpu + MALI_POWER + POWER_INTERRUPT_MASK, 0);
	write32(info->gpu + MALI_POWER + POWER_SWITCH_DELAY, POWER_SLOWEST_SWITCH);
	for (uint32 i = 0; i < kPowerDomains; i++) {
		status_t status = switch_domain(info, i, true);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


//	#pragma mark - blocks


/*!	Waits until the bits \a mask of a register are \a value. */
static status_t
wait_for(mali_info* info, uint32 offset, uint32 mask, uint32 value)
{
	bigtime_t start = system_time();
	while ((read32(info->gpu + offset) & mask) != value) {
		bigtime_t elapsed = system_time() - start;
		if (elapsed > kRegisterTimeout) {
			ERROR("register %#" B_PRIx32 " stays %#" B_PRIx32 ", waited for %#"
				B_PRIx32 " in %#" B_PRIx32 "\n", offset,
				read32(info->gpu + offset), value, mask);
			return B_TIMED_OUT;
		}
		if (elapsed < 100)
			spin(1);
		else
			snooze(100);
	}
	return B_OK;
}


static status_t
clear_cache(mali_info* info, uint32 cache)
{
	status_t status = wait_for(info, cache + CACHE_STATUS, CACHE_BUSY, 0);
	if (status != B_OK)
		return status;
	write32(info->gpu + cache + CACHE_COMMAND, CACHE_CLEAR_ALL);
	return wait_for(info, cache + CACHE_STATUS, CACHE_BUSY, 0);
}


/*!	Moves an MMU to another page directory. An MMU with an active page fault
	cannot stall, and need not.
*/
static status_t
set_directory(mali_info* info, uint32 mmu, phys_addr_t directory)
{
	addr_t base = info->gpu + mmu;
	bool stall = (read32(base + MMU_STATUS) & (MMU_PAGING | MMU_FAULT_ACTIVE))
		== MMU_PAGING;
	status_t status = B_OK;
	if (stall) {
		write32(base + MMU_COMMAND, MMU_STALL);
		status = wait_for(info, mmu + MMU_STATUS,
			MMU_STALLED | MMU_STALL_INCOMPLETE, MMU_STALLED);
	}
	write32(base + MMU_DIRECTORY, directory);
	write32(base + MMU_COMMAND, MMU_FLUSH);
	if (stall) {
		write32(base + MMU_COMMAND, MMU_END_STALL);
		if (status == B_OK)
			status = wait_for(info, mmu + MMU_STATUS, MMU_STALLED, 0);
	}
	return status;
}


static status_t
reset_mmu(mali_info* info, uint32 mmu)
{
	// The register keeps the upper 20 bits, and a reset clears it.
	const uint32 kMarker = 0x5a5a5000;
	addr_t base = info->gpu + mmu;
	write32(base + MMU_DIRECTORY, kMarker | 0xfff);
	uint32 directory = read32(base + MMU_DIRECTORY);
	if (directory != kMarker) {
		ERROR("no MMU at %#" B_PRIx32 ", directory %#" B_PRIx32 ", status %#"
			B_PRIx32 "\n", mmu, directory, read32(base + MMU_STATUS));
		return B_DEVICE_NOT_FOUND;
	}
	write32(base + MMU_COMMAND, MMU_RESET);
	status_t status = wait_for(info, mmu + MMU_DIRECTORY, ~(uint32)0, 0);
	if (status != B_OK)
		return status;

	write32(base + MMU_INTERRUPT_MASK, 0);
	write32(base + MMU_INTERRUPT_CLEAR, MMU_ALL_INTERRUPTS);
	write32(base + MMU_DIRECTORY, info->idleDirectoryAddress);
	write32(base + MMU_COMMAND, MMU_ENABLE_PAGING);
	return wait_for(info, mmu + MMU_STATUS, MMU_PAGING, MMU_PAGING);
}


/*!	The quick reset after each job. Leaves the interrupts off. */
static status_t
reset_gp(mali_info* info)
{
	addr_t gp = info->gpu + MALI_GP;
	write32(gp + GP_INTERRUPT_MASK, 0);
	write32(gp + GP_INTERRUPT_CLEAR, GP_RESET_DONE);
	write32(gp + GP_COMMAND, GP_SOFT_RESET);
	status_t status = wait_for(info, MALI_GP + GP_INTERRUPT_RAW, GP_RESET_DONE,
		GP_RESET_DONE);
	write32(gp + GP_INTERRUPT_CLEAR, GP_ALL_INTERRUPTS);
	return status;
}


static status_t
reset_pp(mali_info* info, uint32 index)
{
	addr_t pp = info->gpu + MALI_PP(index);
	write32(pp + PP_INTERRUPT_MASK, 0);
	// the reset has to clear these again, that shows that it is done
	write32(pp + PP_INTERRUPT_RAW, PP_ALL_INTERRUPTS);
	write32(pp + PP_COMMAND, PP_SOFT_RESET);
	status_t status = wait_for(info, MALI_PP(index) + PP_STATUS, PP_RENDERING,
		0);
	if (status == B_OK) {
		status = wait_for(info, MALI_PP(index) + PP_INTERRUPT_RAW, ~(uint32)0,
			PP_RESET_DONE);
	}
	write32(pp + PP_INTERRUPT_CLEAR, PP_ALL_INTERRUPTS);
	return status;
}


/*!	The full reset of a GP or PP at \a block that failed. It must not be on the
	bus then, or the answer to a request from before the reset goes wrong. So
	that is what an error means here. A reset that does not end is only
	reported, because the power goes off after it.
*/
static status_t
force_reset(mali_info* info, uint32 block, bool isGp)
{
	const uint32 kBefore = 0x5a5a5000;
	const uint32 kAfter = 0xa5a5a000;
	addr_t base = info->gpu + block;
	uint32 command = isGp ? GP_COMMAND : PP_COMMAND;
	uint32 scratch = isGp ? GP_SCRATCH : PP_SCRATCH;

	write32(base + (isGp ? GP_INTERRUPT_MASK : PP_INTERRUPT_MASK), 0);
	write32(base + command, isGp ? GP_STOP_BUS : PP_STOP_BUS);
	uint32 stopped = isGp ? GP_BUS_STOPPED : PP_BUS_STOPPED;
	status_t status = wait_for(info, block + (isGp ? GP_STATUS : PP_STATUS),
		stopped, stopped);
	if (status != B_OK)
		return status;

	// The scratch register does not take a value until the reset is done.
	write32(base + scratch, kBefore);
	write32(base + command, isGp ? GP_HARD_RESET : PP_HARD_RESET);
	bigtime_t timeout = system_time() + kRegisterTimeout;
	do {
		if (system_time() > timeout) {
			ERROR("the reset of %#" B_PRIx32 " does not end\n", block);
			return B_OK;
		}
		write32(base + scratch, kAfter);
	} while (read32(base + scratch) != kAfter);

	write32(base + scratch, 0);
	write32(base + (isGp ? GP_INTERRUPT_CLEAR : PP_INTERRUPT_CLEAR),
		isGp ? GP_ALL_INTERRUPTS : PP_ALL_INTERRUPTS);
	return B_OK;
}


static uint32
mmu_of(uint32 pipe, uint32 index)
{
	return pipe == LIMA_PIPE_GP ? MALI_GP_MMU : MALI_PP_MMU(index);
}


static uint32
unit_count(uint32 pipe)
{
	return pipe == LIMA_PIPE_GP ? 1 : kPixelProcessors;
}


static status_t
set_directories(mali_info* info, uint32 pipe, phys_addr_t directory)
{
	status_t status = B_OK;
	for (uint32 i = 0; i < unit_count(pipe); i++) {
		status_t result = set_directory(info, mmu_of(pipe, i), directory);
		if (result != B_OK)
			status = result;
	}
	return status;
}


static void
set_broadcast(mali_info* info, uint32 select, uint32 interrupts)
{
	write32(info->gpu + MALI_BROADCAST + BROADCAST_SELECT, select);
	write32(info->gpu + MALI_BROADCAST + BROADCAST_INTERRUPTS, interrupts);
}


/*!	Everything the GPU forgot while it was off. */
static status_t
initialize_blocks(mali_info* info)
{
	const uint32 caches[] = { MALI_GP_CACHE, MALI_PP_CACHE };
	for (uint32 cache : caches) {
		status_t status = clear_cache(info, cache);
		if (status != B_OK)
			return status;
		write32(info->gpu + cache + CACHE_ENABLE, CACHE_ON_AND_FILL);
	}

	addr_t balancer = info->gpu + MALI_BALANCER;
	write32(balancer + BALANCER_PAGE, info->balancerPageAddress | 1);
	write32(balancer + BALANCER_PAGE_ADDRESS, BALANCER_WINDOW);
	for (uint32 offset = BALANCER_JOB; offset <= BALANCER_PPS; offset += 4)
		write32(balancer + offset, 0);
	set_broadcast(info, BROADCAST_ALL_PRESENT, BROADCAST_ALL_PPS);

	const uint32 pipes[] = { LIMA_PIPE_GP, LIMA_PIPE_PP };
	for (uint32 pipe : pipes) {
		for (uint32 i = 0; i < unit_count(pipe); i++) {
			status_t status = reset_mmu(info, mmu_of(pipe, i));
			if (status == B_OK) {
				status = pipe == LIMA_PIPE_GP
					? reset_gp(info) : reset_pp(info, i);
			}
			if (status != B_OK)
				return status;
		}
	}
	return B_OK;
}


//	#pragma mark - jobs


/*!	Gets the processors ready for a job in the address space \a directory. */
status_t
begin_job(mali_info* info, uint32 pipe, phys_addr_t directory)
{
	status_t status = clear_cache(info,
		pipe == LIMA_PIPE_GP ? MALI_GP_CACHE : MALI_PP_CACHE);
	if (status != B_OK)
		return status;
	return set_directories(info, pipe, directory);
}


/*!	Expects interrupts of a job from here on; \a pending is what has to end.
	The interrupt lock is held until the job is started, so that the handler
	does not take processors that did not start yet for done.
*/
static void
arm_interrupts(mali_info* info, uint32 pipe, uint32 pending)
{
	info->armed = true;
	info->pipe = pipe;
	info->pending = pending;
	info->failure = 0;
	info->faultStatus = 0;
	atomic_set(&info->events, 0);
	for (uint32 i = 0; i < unit_count(pipe); i++) {
		write32(info->gpu + mmu_of(pipe, i) + MMU_INTERRUPT_MASK,
			MMU_ALL_INTERRUPTS);
		if (pipe == LIMA_PIPE_PP) {
			write32(info->gpu + MALI_PP(i) + PP_INTERRUPT_MASK,
				(pending & 1u << i) != 0 ? PP_USED_INTERRUPTS : 0);
		}
	}
	if (pipe == LIMA_PIPE_GP)
		write32(info->gpu + MALI_GP + GP_INTERRUPT_MASK, GP_USED_INTERRUPTS);
}


void
disarm_interrupts(mali_info* info)
{
	InterruptsSpinLocker locker(info->interruptLock);
	info->armed = false;
	for (uint32 i = 0; i < unit_count(info->pipe); i++) {
		write32(info->gpu + mmu_of(info->pipe, i) + MMU_INTERRUPT_MASK, 0);
		if (info->pipe == LIMA_PIPE_PP)
			write32(info->gpu + MALI_PP(i) + PP_INTERRUPT_MASK, 0);
	}
	if (info->pipe == LIMA_PIPE_GP)
		write32(info->gpu + MALI_GP + GP_INTERRUPT_MASK, 0);
}


void
start_gp(mali_info* info, const uint32* frame)
{
	addr_t gp = info->gpu + MALI_GP;
	uint32 start = 0;
	if (frame[0] != frame[1])
		start |= GP_START_VERTEX_LIST;
	if (frame[2] != frame[3])
		start |= GP_START_TILING_LIST;

	for (uint32 i = 0; i < LIMA_GP_FRAME_REG_NUM; i++)
		write32(gp + GP_VERTEX_LIST_START + i * 4, frame[i]);

	InterruptsSpinLocker locker(info->interruptLock);
	arm_interrupts(info, LIMA_PIPE_GP, start);
	write32(gp + GP_COMMAND, GP_LOAD_HEAP);
	memory_full_barrier();
		// what the program wrote for the job comes before the start
	write32(gp + GP_COMMAND, start);
}


/*!	New page table entries are in place while a GP job waits for them. */
status_t
reload_gp_page_tables(mali_info* info)
{
	status_t status = clear_cache(info, MALI_GP_CACHE);
	write32(info->gpu + MALI_GP_MMU + MMU_COMMAND, MMU_FLUSH);
	return status;
}


/*!	Lets a GP job go on that waits because its heap was full. */
void
continue_gp(mali_info* info, uint32 oldEnd, uint32 newEnd)
{
	addr_t gp = info->gpu + MALI_GP;
	write32(gp + GP_INTERRUPT_CLEAR, GP_HEAP_FULL | GP_HANG);
	write32(gp + GP_INTERRUPT_MASK, GP_USED_INTERRUPTS);
	write32(gp + GP_HEAP_START, oldEnd);
	write32(gp + GP_HEAP_END, newEnd);
	write32(gp + GP_COMMAND, GP_LOAD_HEAP);
}


void
start_pp(mali_info* info, const drm_lima_m450_pp_frame& frame)
{
	const uint32 selected = (1u << frame.num_pp) - 1;
	addr_t balancer = info->gpu + MALI_BALANCER;
	write32(balancer + BALANCER_PPS, frame.use_dlbu != 0 ? selected : 0);
	if (frame.use_dlbu != 0) {
		for (uint32 i = 0; i < B_COUNT_OF(frame.dlbu_regs); i++)
			write32(balancer + BALANCER_JOB + i * 4, frame.dlbu_regs[i]);
	}

	set_broadcast(info, BROADCAST_ALL_PRESENT | selected, BROADCAST_ALL_PPS);
	addr_t all = info->gpu + MALI_ALL_PPS;
	for (uint32 i = 0; i < LIMA_PP_FRAME_REG_NUM; i++)
		write32(all + i * 4, frame.frame[i]);
	for (uint32 i = 0; i < B_COUNT_OF(frame.wb); i++) {
		write32(all + PP_OUTPUT(i / LIMA_PP_WB_REG_NUM)
			+ i % LIMA_PP_WB_REG_NUM * 4, frame.wb[i]);
	}
	for (uint32 i = 0; i < frame.num_pp; i++) {
		addr_t pp = info->gpu + MALI_PP(i);
		write32(pp + PP_STACK, frame.fragment_stack_address[i]);
		write32(pp + PP_TILE_LIST, frame.use_dlbu != 0
			? BALANCER_WINDOW : frame.plbu_array_address[i]);
	}

	InterruptsSpinLocker locker(info->interruptLock);
	arm_interrupts(info, LIMA_PIPE_PP, selected);
	memory_full_barrier();
		// what the program wrote for the job comes before the start
	write32(all + PP_COMMAND, PP_START);
}


/*!	After a job that went well. On an error the caller has to recover_gpu(). */
status_t
end_job(mali_info* info, uint32 pipe)
{
	for (uint32 i = 0; i < unit_count(pipe); i++) {
		status_t status = pipe == LIMA_PIPE_GP
			? reset_gp(info) : reset_pp(info, i);
		if (status != B_OK)
			return status;
	}
	return set_directories(info, pipe, info->idleDirectoryAddress);
}


/*!	Gets the processors of a failed job off the bus. */
static status_t
stop_processors(mali_info* info, uint32 pipe)
{
	bool isGp = pipe == LIMA_PIPE_GP;
	for (uint32 i = 0; i < unit_count(pipe); i++) {
		if (isGp)
			write32(info->gpu + MALI_GP + GP_COMMAND, GP_STOP_BUS);
		else
			write32(info->gpu + MALI_PP(i) + PP_COMMAND, PP_STOP_BUS);
	}

	// A processor with a page fault never gets off the bus. Let its accesses
	// go on, to the spare page.
	set_directories(info, pipe, info->idleDirectoryAddress);
	for (uint32 i = 0; i < unit_count(pipe); i++)
		write32(info->gpu + mmu_of(pipe, i) + MMU_COMMAND, MMU_END_FAULT);

	if (!isGp)
		set_broadcast(info, 0, 0);
	for (uint32 i = 0; i < unit_count(pipe); i++) {
		status_t status = force_reset(info, isGp ? MALI_GP : MALI_PP(i), isGp);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


/*!	After a job that failed: turns the GPU off and on again.

	Resetting only the MMU is not enough. On the box its directory register did
	not read back a new value after a page fault, as it does after a power up.
	If a processor does not get off the bus, the GPU stays off.
*/
void
recover_gpu(mali_info* info, uint32 pipe)
{
	status_t status = stop_processors(info, pipe);
	bool isOff = power_down(info) == B_OK;
	if (status == B_OK && isOff) {
		status = power_up(info);
		if (status == B_OK)
			status = initialize_blocks(info);
		if (status == B_OK)
			return;
		isOff = power_down(info) == B_OK;
	}
	info->broken = true;
	info->unsafe = !isOff;
	ERROR("the GPU cannot be reset, it is %s until the next boot\n",
		info->unsafe ? "not used" : "off");
}


//	#pragma mark - interrupts


static uint32
handle_mmu(mali_info* info, uint32 mmu)
{
	addr_t base = info->gpu + mmu;
	if (read32(base + MMU_INTERRUPT) == 0)
		return 0;
	write32(base + MMU_INTERRUPT_MASK, 0);
	info->faultStatus = read32(base + MMU_STATUS);
	info->faultAddress = read32(base + MMU_FAULT_ADDRESS);
	return kEventFault;
}


static uint32
handle_gp(mali_info* info)
{
	addr_t gp = info->gpu + MALI_GP;
	uint32 status = read32(gp + GP_STATUS);
	uint32 interrupts = read32(gp + GP_INTERRUPT);
	if (interrupts == 0)
		return 0;

	if ((interrupts & ~GP_LIST_DONE_MASK) != 0) {
		// the job thread clears it
		write32(gp + GP_INTERRUPT_MASK, 0);
		if ((interrupts & ~(GP_LIST_DONE_MASK | GP_HEAP_FULL)) == 0)
			return kEventHeapFull;
		info->failure = interrupts;
		return kEventError;
	}

	write32(gp + GP_INTERRUPT_CLEAR, interrupts);
	info->pending &= ~interrupts;
	if ((status & (GP_VERTEX_ACTIVE | GP_TILING_ACTIVE)) == 0)
		info->pending = 0;
	return info->pending == 0 ? kEventDone : kEventProgress;
}


static uint32
handle_pps(mali_info* info)
{
	uint32 seen = 0;
	uint32 idle = 0;
	for (uint32 i = 0; i < kPixelProcessors; i++) {
		if ((info->pending & 1u << i) == 0)
			continue;
		addr_t pp = info->gpu + MALI_PP(i);
		// in this order: a PP that ends in between still has its interrupt
		uint32 status = read32(pp + PP_STATUS);
		uint32 interrupts = read32(pp + PP_INTERRUPT);
		if ((interrupts & ~PP_FRAME_DONE) != 0) {
			write32(pp + PP_INTERRUPT_MASK, 0);
			info->failure = interrupts;
			return kEventError;
		}
		if (interrupts != 0) {
			write32(pp + PP_INTERRUPT_CLEAR, interrupts);
			seen |= 1u << i;
		} else if ((status & PP_RENDERING) == 0)
			idle |= 1u << i;
	}
	if (seen == 0)
		return 0;

	// a PP that got no work may end without an interrupt
	info->pending &= ~(seen | idle);
	return info->pending == 0 ? kEventDone : kEventProgress;
}


static int32
handle_interrupt(void* data)
{
	mali_info* info = (mali_info*)data;
	SpinLocker locker(info->interruptLock);
	if (!info->armed)
		return B_UNHANDLED_INTERRUPT;

	uint32 events = 0;
	for (uint32 i = 0; i < unit_count(info->pipe); i++)
		events |= handle_mmu(info, mmu_of(info->pipe, i));
	events |= info->pipe == LIMA_PIPE_GP ? handle_gp(info) : handle_pps(info);
	if (events == 0)
		return B_UNHANDLED_INTERRUPT;
	atomic_or(&info->events, events);
	info->eventCondition.NotifyAll();
	return B_HANDLED_INTERRUPT;
}


//	#pragma mark - start and stop


static status_t
identify(mali_info* info)
{
	info->gpVersion = read32(info->gpu + MALI_GP + GP_VERSION);
	info->ppVersion = read32(info->gpu + MALI_PP(0) + PP_VERSION);
	INFO("GP version %#" B_PRIx32 ", PP version %#" B_PRIx32 "\n",
		info->gpVersion, info->ppVersion);
	if (info->gpVersion >> 16 != PRODUCT_MALI450_GP
		|| info->ppVersion >> 16 != PRODUCT_MALI450_PP) {
		ERROR("not a Mali-450\n");
		return B_DEVICE_NOT_FOUND;
	}
	for (uint32 i = 1; i < kPixelProcessors; i++) {
		uint32 version = read32(info->gpu + MALI_PP(i) + PP_VERSION);
		if (version != info->ppVersion) {
			ERROR("PP%" B_PRIu32 " has version %#" B_PRIx32 "\n", i, version);
			return B_DEVICE_NOT_FOUND;
		}
	}
	return B_OK;
}


static status_t
create_idle_space(mali_info* info)
{
	phys_addr_t tableAddress;
	phys_addr_t spareAddress;
	info->idleDirectory = create_gpu_page(info->idleDirectoryAddress);
	info->idleTable = create_gpu_page(tableAddress);
	info->sparePage = create_gpu_page(spareAddress);
	info->balancerPage = create_gpu_page(info->balancerPageAddress);
	if (info->idleDirectory == NULL || info->idleTable == NULL
		|| info->sparePage == NULL || info->balancerPage == NULL) {
		return B_NO_MEMORY;
	}
	for (uint32 i = 0; i < kPageEntries; i++) {
		info->idleDirectory[i] = (uint32)tableAddress | MMU_PRESENT;
		info->idleTable[i] = (uint32)spareAddress | MMU_UNCACHED_PAGE;
	}
	memory_full_barrier();
	return B_OK;
}


status_t
start_gpu(mali_info* info)
{
	if (info->broken)
		return B_DEVICE_NOT_FOUND;

	info->gpuArea = map_registers(MALI_BASE, MALI_SIZE, &info->gpu);
	info->hiuArea = map_registers(HIU_BASE, HIU_SIZE, &info->hiu);
	info->resetArea = map_registers(RESET_BASE, RESET_SIZE, &info->reset);
	info->aoArea = map_registers(AO_BASE, AO_SIZE, &info->ao);

	status_t status = B_NO_MEMORY;
	if (info->gpuArea >= 0 && info->hiuArea >= 0 && info->resetArea >= 0
		&& info->aoArea >= 0) {
		status = create_idle_space(info);
	}
	if (status == B_OK) {
		INFO("powering up, clock %#" B_PRIx32 ", isolation %#" B_PRIx32
			", power state %#" B_PRIx32 "\n",
			read32(info->hiu + HHI_MALI_CLK_CNTL),
			read32(info->ao + GEN_PWR_ISO_CNTL0),
			read32(info->ao + GEN_PWR_SLEEP_ACK0));
		status = power_up(info);
	}
	if (status == B_OK)
		status = identify(info);
	if (status == B_OK)
		status = initialize_blocks(info);
	for (uint32 i = 0; status == B_OK && i < B_COUNT_OF(kMaliInterrupts); i++) {
		status = install_io_interrupt_handler(kMaliInterrupts[i],
			handle_interrupt, info, 0);
	}
	if (status != B_OK)
		stop_gpu(info);
	return status;
}


/*!	Also undoes a start_gpu() that got only half way. */
void
stop_gpu(mali_info* info)
{
	// removing a handler that is not there only returns an error
	for (uint32 interrupt : kMaliInterrupts)
		remove_io_interrupt_handler(interrupt, handle_interrupt, info);

	bool isOff = !info->unsafe
		&& (!info->powered || power_down(info) == B_OK);
	if (isOff) {
		delete_gpu_page(info->idleDirectory);
		delete_gpu_page(info->idleTable);
		delete_gpu_page(info->sparePage);
		delete_gpu_page(info->balancerPage);
	}
	info->idleDirectory = info->idleTable = NULL;
	info->sparePage = info->balancerPage = NULL;

	delete_area(info->gpuArea);
	delete_area(info->hiuArea);
	delete_area(info->resetArea);
	delete_area(info->aoArea);
	info->gpuArea = info->hiuArea = info->resetArea = info->aoArea = -1;
}
