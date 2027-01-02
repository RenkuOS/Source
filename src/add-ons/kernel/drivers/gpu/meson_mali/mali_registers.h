/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef MALI_REGISTERS_H
#define MALI_REGISTERS_H


/*!	The registers of the Mali-450 in the S905X, as offsets from its base.

	The blocks, the interrupts and the power unit's commands are in the S905X
	datasheet 0.2 (pages 48 to 51 and 98). The rest is written from a list of
	facts: places, bits and values in our own words. Those were looked up in the
	machine code of ARM's driver r6p1-01rel0 (mali.ko in Beelink's Android
	firmware 113M0) and in the lima driver of Linux v6.12, including lima_regs.h,
	which is GPL-2.0 only. The list was made separately, and this driver was
	written without the machine code and lima_regs.h. The places of the blocks and
	the product numbers were also taken from the MIT licensed files of lima.
*/


#define MALI_BASE					0xd00c0000
#define MALI_SIZE					0x40000

static const uint32 kPixelProcessors = 3;


// Blocks

#define MALI_GP						0x00000
#define MALI_PP_CACHE				0x01000
#define MALI_POWER					0x02000
#define MALI_GP_MMU					0x03000
#define MALI_PP_MMU(i)				(0x04000 + (i) * 0x1000)
#define MALI_PP(i)					(0x08000 + (i) * 0x2000)
#define MALI_GP_CACHE				0x10000
#define MALI_BROADCAST				0x13000
#define MALI_BALANCER				0x14000
#define MALI_ALL_PPS				0x16000
	// writes here reach every PP that the broadcast block selects

// Interrupts, numbered as the interrupt controller does (SPI + 32)
static const uint32 kMaliInterrupts[] = {
	192, 193,			// GP and its MMU
	194,				// all PPs together
	196, 198, 200,		// each PP
	197, 199, 201		// their MMUs
};


// Power unit; one bit per domain: GP, PP0, PP1 with PP2

#define POWER_ON					0x00
#define POWER_OFF					0x04
#define POWER_INTERRUPT_MASK		0x0c
#define POWER_INTERRUPT_RAW			0x10
#define POWER_INTERRUPT_CLEAR		0x18
#define		POWER_COMMAND_DONE			(1u << 0)
#define POWER_SWITCH_DELAY			0x1c
#define		POWER_SLOWEST_SWITCH		0xffffu


// Geometry processor

#define GP_VERTEX_LIST_START		0x00	// first of six registers
#define GP_HEAP_START				0x10
#define GP_HEAP_END					0x14
#define GP_COMMAND					0x20
#define		GP_START_VERTEX_LIST		(1u << 0)
#define		GP_START_TILING_LIST		(1u << 1)
#define		GP_LOAD_HEAP				(1u << 4)
#define		GP_HARD_RESET				(1u << 5)
#define		GP_STOP_BUS					(1u << 9)
#define		GP_SOFT_RESET				(1u << 10)
#define GP_INTERRUPT_RAW			0x24
#define GP_INTERRUPT_CLEAR			0x28
#define GP_INTERRUPT_MASK			0x2c
#define GP_INTERRUPT				0x30
#define		GP_LIST_DONE_MASK			0x00000003u	// same bits as the start
#define		GP_HEAP_FULL				(1u << 2)
#define		GP_HANG						(1u << 5)
#define		GP_RESET_DONE				(1u << 19)
#define		GP_ALL_INTERRUPTS			0x00787fffu
#define		GP_USED_INTERRUPTS			0x00706e47u	// the lists and all errors
#define GP_SCRATCH					0x54
#define GP_STATUS					0x68
#define		GP_VERTEX_ACTIVE			(1u << 1)
#define		GP_BUS_STOPPED				(1u << 2)
#define		GP_TILING_ACTIVE			(1u << 3)
#define GP_VERSION					0x6c


// Pixel processor

#define PP_TILE_LIST				0x0000	// the first of a job's registers
#define PP_STACK					0x0030
#define PP_OUTPUT(i)				(0x0100 + (i) * 0x100)
#define PP_VERSION					0x1000
#define PP_STATUS					0x1008
#define		PP_RENDERING				(1u << 0)
#define		PP_BUS_STOPPED				(1u << 4)
#define PP_COMMAND					0x100c
#define		PP_STOP_BUS					(1u << 0)
#define		PP_HARD_RESET				(1u << 5)
#define		PP_START					(1u << 6)
#define		PP_SOFT_RESET				(1u << 7)
#define PP_INTERRUPT_RAW			0x1020
#define PP_INTERRUPT_CLEAR			0x1024
#define PP_INTERRUPT_MASK			0x1028
#define PP_INTERRUPT				0x102c
#define		PP_FRAME_DONE				(1u << 0)
#define		PP_RESET_DONE				(1u << 12)
#define		PP_ALL_INTERRUPTS			0x1fffu
#define		PP_USED_INTERRUPTS			0x0f19u	// the frame and all errors
#define PP_SCRATCH					0x1088


// MMU, one per processor

#define MMU_DIRECTORY				0x00
#define MMU_STATUS					0x04
#define		MMU_PAGING					(1u << 0)
#define		MMU_FAULT_ACTIVE			(1u << 1)
#define		MMU_STALLED					(1u << 2)
#define		MMU_FAULT_WAS_WRITE			(1u << 5)
#define		MMU_STALL_INCOMPLETE		(1u << 31)
#define MMU_COMMAND					0x08
#define		MMU_ENABLE_PAGING			0
#define		MMU_STALL					2
#define		MMU_END_STALL				3
#define		MMU_FLUSH					4
#define		MMU_END_FAULT				5
#define		MMU_RESET					6
#define MMU_FAULT_ADDRESS			0x0c
#define MMU_INTERRUPT_CLEAR			0x18
#define MMU_INTERRUPT_MASK			0x1c
#define MMU_INTERRUPT				0x20
#define		MMU_ALL_INTERRUPTS			0x3u	// page fault, bus error

// Page directory and page table: 1024 entries each, 4 KB pages
#define MMU_PRESENT					(1u << 0)
#define MMU_UNCACHED_PAGE			0x007u	// present, readable, writable
#define MMU_CACHED_PAGE				0x1dfu	// and in the GPU's own caches


// Level 2 caches

#define CACHE_STATUS				0x08
#define		CACHE_BUSY					(1u << 0)
#define CACHE_COMMAND				0x10
#define		CACHE_CLEAR_ALL				1
#define CACHE_ENABLE				0x1c
#define		CACHE_ON_AND_FILL			0x3u


// Broadcast

#define BROADCAST_SELECT			0x0
#define		BROADCAST_ALL_PRESENT		(0x7u << 16)
	// the lower half selects the PPs that MALI_ALL_PPS writes to
#define BROADCAST_INTERRUPTS		0x4
#define		BROADCAST_ALL_PPS			0x7u


// Load balancer: hands the tiles of one list out to the PPs

#define BALANCER_PAGE				0x00	// physical, and bit 0
#define BALANCER_PAGE_ADDRESS		0x04	// the same page for the GPU
#define BALANCER_JOB				0x08	// four registers
#define BALANCER_PPS				0x18
#define		BALANCER_WINDOW				0xfff00000u
	// Where the balancer's page is in every address space; the last megabyte
	// is not for programs.


#endif	// MALI_REGISTERS_H
