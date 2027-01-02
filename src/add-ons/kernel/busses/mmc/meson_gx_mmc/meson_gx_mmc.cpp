/*
 * Copyright 2026 Akakor
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * The module glue and the copying of the I/O vectors come from the Allwinner
 * driver in this tree, sunxi_mmc.cpp. The register definitions and the
 * programming of the controller are ported from NetBSD:
 *
 * Ported-from: NetBSD/src dcc41137c0545fdf663c67f553723d6985d08537
 *		sys/arch/arm/amlogic/mesongx_mmc.c
 * Ported-from-license: BSD-2-Clause
 *
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 *
 * Copyright (c) 2019 Jared McNeill <jmcneill@invisible.ca>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*	The SD/MMC host controller of the Amlogic GX SoCs (S905, S905X, S905D and
	S912), "SD_EMMC" in the S905X Datasheet, revision 0.2, chapter 32. The
	SoC has three: port A for SDIO (Wi-Fi), port B for the SD card slot, and
	port C for the eMMC.

	shortcut: only port B is driven. The eMMC holds the vendor's system and
	its boot loader, so port C stays untouched; port A needs SDIO transfers.

	Commands go through the descriptor registers, one at a time, and the
	controller moves the data by DMA. As in the Allwinner driver, which the
	module glue comes from, the operation's memory is copied through one
	uncached, physically contiguous buffer.

	Pins and card power stay as the boot firmware set them up. The slot is
	probed once, when the bus comes up. */


#include <algorithm>
#include <new>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>

#include <arch/atomic.h>
#include <condition_variable.h>
#include <util/BitUtils.h>
#include <vm/vm.h>

#include "IOSchedulerSimple.h"
#include "mmc.h"


//#define TRACE_MESON_GX_MMC
#ifdef TRACE_MESON_GX_MMC
#	define TRACE(x...) dprintf("meson_gx_mmc: " x)
#else
#	define TRACE(x...) ;
#endif
#define INFO(x...)	dprintf("meson_gx_mmc: " x)
#define ERROR(x...)	dprintf("meson_gx_mmc: " x)


#define MESON_GX_MMC_DRIVER_MODULE_NAME	"busses/mmc/meson_gx_mmc/driver_v1"
#define MESON_GX_MMC_BUS_MODULE_NAME	"busses/mmc/meson_gx_mmc/device/v1"


// controller registers, S905X Datasheet 32.7
#define SD_EMMC_CLOCK			0x00
#define CLOCK_CO_PHASE_180		(2u << 8)
#define CLOCK_SOURCE_XTAL		(0u << 6)
#define CLOCK_SOURCE_FCLK_DIV2	(1u << 6)
#define SD_EMMC_DELAY			0x04
#define SD_EMMC_ADJUST			0x08
#define SD_EMMC_START			0x40
#define SD_EMMC_CFG				0x44
#define CFG_ERROR_ABORT			(1u << 27)
#define CFG_AUTO_CLOCK			(1u << 23)
#define CFG_STOP_CLOCK			(1u << 22)
#define CFG_RC_CC(log2)			((uint32)(log2) << 12)
#define CFG_RESPONSE_TIMEOUT(log2)	((uint32)(log2) << 8)
#define CFG_BLOCK_LENGTH(log2)	((uint32)(log2) << 4)
#define CFG_BLOCK_LENGTH_MASK	(0xfu << 4)
#define CFG_BUS_WIDTH_MASK		0x3u
#define SD_EMMC_STATUS			0x48
#define STATUS_CORE_BUSY		(1u << 31)
#define SD_EMMC_IRQ_ENABLE		0x4c
#define SD_EMMC_CMD_CFG			0x50
#define SD_EMMC_CMD_ARG			0x54	// writing it starts the command
#define SD_EMMC_CMD_DAT			0x58
#define SD_EMMC_CMD_RSP			0x5c	// bits 31:0, the others follow

// interrupt bits, in the status and the interrupt enable register
#define INT_END_OF_CHAIN		(1u << 13)
#define INT_DESC_TIMEOUT		(1u << 12)
#define INT_RESPONSE_TIMEOUT	(1u << 11)
#define INT_RESPONSE_CRC		(1u << 10)
#define INT_DESC_ERROR			(1u << 9)
#define INT_TX_CRC				(1u << 8)
#define INT_RX_CRC				0xffu
#define INT_TIMEOUTS			(INT_DESC_TIMEOUT | INT_RESPONSE_TIMEOUT)
#define INT_ERRORS				(INT_TIMEOUTS | INT_RESPONSE_CRC \
									| INT_DESC_ERROR | INT_TX_CRC | INT_RX_CRC)
#define INT_WANTED				(INT_END_OF_CHAIN | INT_ERRORS)
#define INT_ALL					0xffffu

// command configuration, S905X Datasheet table 32.5
#define CMD_OWNER				(1u << 31)
#define CMD_INDEX(command)		((uint32)(command) << 24)
#define CMD_RESPONSE_IN_REG		(1u << 22)
#define CMD_LONG_RESPONSE		(1u << 21)
#define CMD_NO_RESPONSE_CRC		(1u << 20)
#define CMD_WRITE				(1u << 19)
#define CMD_DATA				(1u << 18)
#define CMD_NO_RESPONSE			(1u << 16)
#define CMD_TIMEOUT(log2)		((uint32)(log2) << 12)		// 2^n ms
#define CMD_END_OF_CHAIN		(1u << 11)
#define CMD_CHECK_BUSY			(1u << 10)
#define CMD_BLOCK_MODE			(1u << 9)

#define RESPONSE_NONE	CMD_NO_RESPONSE
#define RESPONSE_R1		CMD_RESPONSE_IN_REG
#define RESPONSE_R1B	(RESPONSE_R1 | CMD_CHECK_BUSY)
#define RESPONSE_R2		(CMD_RESPONSE_IN_REG | CMD_LONG_RESPONSE)
#define RESPONSE_R3		(CMD_RESPONSE_IN_REG | CMD_NO_RESPONSE_CRC)
#define RESPONSE_R6		RESPONSE_R1
#define RESPONSE_R7		RESPONSE_R1

// The clock controller ("HIU"), S905X Datasheet table III.21.4 on page 62 for
// the gate, and page 76 for HHI_SD_EMMC_CLK_CNTL
#define HIU_BASE				0xc883c000
#define HIU_SIZE				0x1000
#define HHI_GCLK_MPEG0			(0x50 * 4)
#define GCLK_MPEG0_SD_EMMC_B	(1u << 25)
#define HHI_SD_EMMC_CLK_CNTL	(0x99 * 4)
#define SD_EMMC_B_CLK_MASK		(0xfffu << 16)
#define SD_EMMC_B_CLK_ENABLE	(1u << 23)		// source 0, crystal; divide by 1

static const phys_addr_t kPortBBase = 0xd0072000;

static const uint32 kCrystalRate = 24000000;
static const uint32 kFclkDiv2Rate = 1000000000;

// shortcut: 40 MHz at most, the limit in U-Boot v2026.10 as well
// (drivers/mmc/meson_gx_mmc.c, line 351), instead of the 50 MHz of a high speed
// card. More needs the sampling point to be tuned.
static const uint32 kMaxClockRate = 40000000;

static const size_t kBufferSize = 128 * 1024;
static const uint32 kBlockSize = 512;
	// a command moves at most 511 blocks

// Error bits of an R1 card status
static const uint32 kR1ErrorMask = 0xfff9a080;
static const uint32 kR1OutOfRange = 1u << 31;


device_manager_info* gDeviceManager;


struct meson_gx_mmc_device {
	device_node*	node;
	uint64			registers;
	uint64			registersSize;
	uint32			interrupt;
	uint32			maxFrequency;	// Hz
};


class MesonGxMmcBus {
public:
								MesonGxMmcBus(const meson_gx_mmc_device& device);
								~MesonGxMmcBus();

			status_t			InitCheck() const { return fStatus; }

			status_t			SetClock(uint32 kilohertz);
			status_t			ExecuteCommand(uint8 command, uint32 argument,
									uint32* response);
			status_t			DoIO(uint8 command, IOOperation* operation,
									bool offsetAsSectors);
			void				SetScanSemaphore(sem_id semaphore);
			void				SetBusWidth(int width);
			void				SetCardType(card_type type)
									{ fCardType = type; }
			status_t			ReadData(uint8 command, uint32 argument,
									void* buffer, size_t length);
			status_t			SetTiming(int timing, uint32 flags);
			void				Terminate();

			int32				HandleInterrupt();

private:
			uint32				_Read(uint32 reg)
									{ return *(volatile uint32*)(fRegisters + reg); }
			void				_Write(uint32 reg, uint32 value)
									{ *(volatile uint32*)(fRegisters + reg) = value; }

			status_t			_EnableClocks();
			status_t			_AllocateBuffer();
			void				_Stop();
			status_t			_Wait(bigtime_t timeout);
			status_t			_SendCommand(uint8 command, uint32 argument,
									uint32 flags, uint32* response,
									size_t blockCount = 0,
									size_t blockSize = kBlockSize);
			status_t			_CopyVecs(bool toBuffer,
									const generic_io_vec* vecs, size_t count,
									size_t& index, generic_size_t& vecOffset,
									size_t size);

private:
			meson_gx_mmc_device	fDevice;
			area_id				fRegisterArea;
			volatile uint8*		fRegisters;
			status_t			fStatus;
			bool				fInterruptInstalled;
			uint32				fClock;			// Hz
			int32				fEvents;
			ConditionVariable	fEventCondition;
			card_type			fCardType;
			area_id				fBufferArea;
			uint8*				fBuffer;
			phys_addr_t			fBufferAddress;
};


static int32
meson_gx_mmc_interrupt(void* data)
{
	return ((MesonGxMmcBus*)data)->HandleInterrupt();
}


MesonGxMmcBus::MesonGxMmcBus(const meson_gx_mmc_device& device)
	:
	fDevice(device),
	fRegisterArea(-1),
	fRegisters(NULL),
	fStatus(B_NO_INIT),
	fInterruptInstalled(false),
	fClock(0),
	fEvents(0),
	fCardType(CARD_TYPE_UNKNOWN),
	fBufferArea(-1),
	fBuffer(NULL),
	fBufferAddress(0)
{
	fEventCondition.Init(this, "meson_gx_mmc events");

	// The clocks first: a block without its bus clock may hang the CPU.
	fStatus = _EnableClocks();
	if (fStatus != B_OK)
		return;

	fRegisterArea = map_physical_memory("meson_gx_mmc registers",
		fDevice.registers, fDevice.registersSize, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&fRegisters);
	if (fRegisterArea < 0) {
		fStatus = fRegisterArea;
		return;
	}

	fStatus = _AllocateBuffer();
	if (fStatus != B_OK)
		return;

	_Write(SD_EMMC_IRQ_ENABLE, 0);
	_Stop();
	_Write(SD_EMMC_DELAY, 0);
	_Write(SD_EMMC_ADJUST, 0);
	// 16 clock cycles between commands and 256 to wait for a response (a
	// card starts it within 64, SD Physical Layer Specification 4.12)
	_Write(SD_EMMC_CFG, CFG_ERROR_ABORT | CFG_AUTO_CLOCK
		| CFG_RC_CC(4) | CFG_RESPONSE_TIMEOUT(8) | CFG_BLOCK_LENGTH(9));

	fStatus = install_io_interrupt_handler(fDevice.interrupt,
		meson_gx_mmc_interrupt, this, 0);
	if (fStatus != B_OK) {
		ERROR("cannot install the handler for interrupt %" B_PRIu32 "\n",
			fDevice.interrupt);
		return;
	}
	fInterruptInstalled = true;
	_Write(SD_EMMC_IRQ_ENABLE, INT_WANTED);

	fStatus = SetClock(400);
	if (fStatus != B_OK)
		return;

	INFO("SD card slot at %#" B_PRIx64 ", interrupt %" B_PRIu32 ", up to %"
		B_PRIu32 " Hz\n", fDevice.registers, fDevice.interrupt,
		fDevice.maxFrequency);
}


MesonGxMmcBus::~MesonGxMmcBus()
{
	if (fInterruptInstalled) {
		_Write(SD_EMMC_IRQ_ENABLE, 0);
		remove_io_interrupt_handler(fDevice.interrupt, meson_gx_mmc_interrupt,
			this);
	}
	// the controller must not write to the buffer once that is gone
	if (fRegisters != NULL)
		_Stop();
	if (fBufferArea >= 0)
		delete_area(fBufferArea);
	if (fRegisterArea >= 0)
		delete_area(fRegisterArea);
}


/*!	Turns on the bus clock of port B and its crystal clock input. The other
	input, FCLK_DIV2, always runs: the firmware needs it for other blocks.

	shortcut: the registers are shared with other clocks and changed without
	a lock, which needs a clock driver once a second driver does the same.
*/
status_t
MesonGxMmcBus::_EnableClocks()
{
	volatile uint32* hiu;
	area_id area = map_physical_memory("meson_gx_mmc clock controller",
		HIU_BASE, HIU_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&hiu);
	if (area < 0)
		return area;

	volatile uint32& gate = hiu[HHI_GCLK_MPEG0 / 4];
	volatile uint32& clock = hiu[HHI_SD_EMMC_CLK_CNTL / 4];
	TRACE("firmware gate %#" B_PRIx32 ", clock %#" B_PRIx32 "\n", gate, clock);
	gate = gate | GCLK_MPEG0_SD_EMMC_B;
	clock = (clock & ~SD_EMMC_B_CLK_MASK) | SD_EMMC_B_CLK_ENABLE;
	memory_full_barrier();
	delete_area(area);
	return B_OK;
}


status_t
MesonGxMmcBus::_AllocateBuffer()
{
	void* address;
	fBufferArea = create_area("meson_gx_mmc DMA buffer", &address,
		B_ANY_KERNEL_ADDRESS, kBufferSize, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (fBufferArea < 0)
		return fBufferArea;

	physical_entry entry;
	status_t status = get_memory_map(address, kBufferSize, &entry, 1);
	if (status != B_OK)
		return status;
	if (entry.size < kBufferSize || entry.address + kBufferSize > (1ull << 32)) {
		// the controller takes 32 bit addresses
		return B_BAD_DATA;
	}

	// The controller reads and writes the memory behind the CPU's back:
	// take what the allocation left in the cache out of it, and keep the
	// buffer out of the cache from here on.
	for (addr_t line = (addr_t)address; line < (addr_t)address + kBufferSize;
			line += 64) {
		asm volatile("dc civac, %0" : : "r" (line) : "memory");
	}
	memory_full_barrier();

	status = vm_set_area_memory_type(fBufferArea, entry.address,
		B_WRITE_COMBINING_MEMORY);
	if (status != B_OK)
		return status;

	fBuffer = (uint8*)address;
	fBufferAddress = entry.address;
	return B_OK;
}


/*!	Stops what the controller is doing, and forgets what it signalled. */
void
MesonGxMmcBus::_Stop()
{
	_Write(SD_EMMC_START, 0);
	_Write(SD_EMMC_STATUS, INT_ALL);

	bigtime_t deadline = system_time() + 100000;
	while ((_Read(SD_EMMC_STATUS) & STATUS_CORE_BUSY) != 0) {
		if (system_time() > deadline) {
			ERROR("the controller does not stop, status %#" B_PRIx32 "\n",
				_Read(SD_EMMC_STATUS));
			break;
		}
		snooze(50);
		_Write(SD_EMMC_STATUS, INT_ALL);
	}
	atomic_set(&fEvents, 0);
}


status_t
MesonGxMmcBus::SetClock(uint32 kilohertz)
{
	uint32 hertz = (uint32)std::min((uint64)kilohertz * 1000,
		(uint64)std::min(fDevice.maxFrequency, kMaxClockRate));
	if (hertz == 0)
		return B_BAD_VALUE;

	// the divider goes up to 63: 15.9 MHz is the least FCLK_DIV2 can make
	uint32 source = CLOCK_SOURCE_XTAL;
	uint32 sourceRate = kCrystalRate;
	if (hertz > 16000000) {
		source = CLOCK_SOURCE_FCLK_DIV2;
		sourceRate = kFclkDiv2Rate;
	}
	uint32 divider = (sourceRate + hertz - 1) / hertz;
	if (divider > 63)
		return B_BAD_VALUE;

	uint32 config = _Read(SD_EMMC_CFG);
	_Write(SD_EMMC_CFG, config | CFG_STOP_CLOCK);
	// The phases NetBSD uses: core clock 180 degrees, the others 0. The
	// datasheet recommends 180 for the transmit clock as well.
	_Write(SD_EMMC_CLOCK, CLOCK_CO_PHASE_180 | source | divider);
	_Write(SD_EMMC_CFG, config & ~CFG_STOP_CLOCK);
	fClock = sourceRate / divider;

	TRACE("clock: %" B_PRIu32 " kHz asked for, %" B_PRIu32 " Hz set\n",
		kilohertz, fClock);
	return B_OK;
}


/*!	Waits until the controller is done with a command. */
status_t
MesonGxMmcBus::_Wait(bigtime_t timeout)
{
	bigtime_t deadline = system_time() + timeout;

	while (true) {
		ConditionVariableEntry entry;
		fEventCondition.Add(&entry);

		uint32 events = atomic_get(&fEvents);
		if ((events & (INT_END_OF_CHAIN | INT_ERRORS)) != 0) {
			if ((events & INT_TIMEOUTS) != 0)
				return B_TIMED_OUT;
			return (events & INT_ERRORS) != 0 ? B_IO_ERROR : B_OK;
		}

		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT, deadline);
		if (status != B_OK && status != B_INTERRUPTED) {
			ERROR("no interrupt, status %#" B_PRIx32 "\n",
				_Read(SD_EMMC_STATUS));
			return status;
		}
	}
}


/*!	Sends a command, and moves \a blockCount blocks between the card and the
	buffer if it has a data phase (CMD_DATA in \a flags). \a blockSize must be
	a power of two.
*/
status_t
MesonGxMmcBus::_SendCommand(uint8 command, uint32 argument, uint32 flags,
	uint32* response, size_t blockCount, size_t blockSize)
{
	uint32 address = 0;
	if ((flags & CMD_DATA) != 0) {
		_Write(SD_EMMC_CFG, (_Read(SD_EMMC_CFG) & ~CFG_BLOCK_LENGTH_MASK)
			| CFG_BLOCK_LENGTH(log2(blockSize)));
		flags |= CMD_BLOCK_MODE | (uint32)blockCount;
		address = (uint32)fBufferAddress;
	}

	// an erase may take long, everything else is done within 4 seconds
	uint32 timeout = command == SD_ERASE ? 15 : 12;

	atomic_set(&fEvents, 0);
	_Write(SD_EMMC_CMD_CFG, CMD_OWNER | CMD_END_OF_CHAIN | CMD_TIMEOUT(timeout)
		| CMD_INDEX(command) | flags);
	_Write(SD_EMMC_CMD_DAT, address);
	_Write(SD_EMMC_CMD_RSP, 0);
		// with CMD_RESPONSE_IN_REG: no interrupts for response status bits
	memory_full_barrier();
	_Write(SD_EMMC_CMD_ARG, argument);

	status_t status = _Wait((1000LL << timeout) + 1000000);
	if (status != B_OK) {
		// Cards that do not know a command do not answer; the bus manager
		// probes that way, so it is not worth a line in the log.
		TRACE("command %u (%#" B_PRIx32 ") failed: %s, events %#" B_PRIx32
			"\n", command, argument, strerror(status),
			(uint32)atomic_get(&fEvents));
		_Stop();
		return status;
	}

	if (response != NULL && (flags & CMD_NO_RESPONSE) == 0) {
		if ((flags & CMD_LONG_RESPONSE) != 0) {
			// The registers have bits 127..0 of an R2 reply, CRC included;
			// the MMC stack wants bits 127..8, lowest word first.
			uint32 words[5] = {};
			for (int i = 0; i < 4; i++)
				words[i] = _Read(SD_EMMC_CMD_RSP + 4 * i);
			for (int i = 0; i < 4; i++)
				response[i] = (words[i] >> 8) | (words[i + 1] << 24);
		} else
			response[0] = _Read(SD_EMMC_CMD_RSP);
	}

	return B_OK;
}


status_t
MesonGxMmcBus::ExecuteCommand(uint8 command, uint32 argument, uint32* response)
{
	if (fStatus != B_OK)
		return fStatus;

	uint32 flags;
	switch (command) {
		case GO_IDLE_STATE:
			flags = RESPONSE_NONE;
			break;

		case SD_APP_CMD:
		case SEND_STATUS:
		case SET_BLOCK_COUNT:
		case SD_ERASE_WR_BLK_START:
		case SD_ERASE_WR_BLK_END:
			flags = RESPONSE_R1;
			break;

		case SD_SET_BUS_WIDTH:
			// also MMC_SWITCH, which has R1b
			flags = is_mmc_card_type(fCardType) ? RESPONSE_R1B : RESPONSE_R1;
			break;

		case SELECT_DESELECT_CARD:
			flags = argument == 0 ? RESPONSE_NONE : RESPONSE_R1B;
			break;

		case SD_ERASE:
		case SD_STOP_TRANSMISSION:
			flags = RESPONSE_R1B;
			break;

		case ALL_SEND_CID:
		case SEND_CSD:
			flags = RESPONSE_R2;
			break;

		case MMC_SEND_OP_COND:
		case SD_SEND_OP_COND:
			flags = RESPONSE_R3;
			break;

		case SD_SEND_RELATIVE_ADDR:
			flags = is_mmc_card_type(fCardType) ? RESPONSE_R1 : RESPONSE_R6;
			break;

		case SD_SEND_IF_COND:
			if (is_mmc_card_type(fCardType))
				return B_NOT_ALLOWED;
					// MMC_SEND_EXT_CSD has a data phase: read_data()
			flags = RESPONSE_R7;
			break;

		default:
			ERROR("unknown command %u\n", command);
			return B_BAD_DATA;
	}

	if (response == NULL && flags != RESPONSE_NONE)
		return B_BAD_VALUE;

	return _SendCommand(command, argument, flags, response);
}


status_t
MesonGxMmcBus::DoIO(uint8 command, IOOperation* operation, bool offsetAsSectors)
{
	if (fStatus != B_OK)
		return fStatus;

	bool isWrite = operation->IsWrite();
	if (command != (isWrite ? SD_WRITE_MULTIPLE_BLOCKS : SD_READ_MULTIPLE_BLOCKS))
		return B_BAD_VALUE;

	uint64 offset = operation->Offset();
	generic_size_t length = operation->Length();
	if (offset % kBlockSize != 0 || length % kBlockSize != 0)
		return B_BAD_VALUE;

	const generic_io_vec* vecs = operation->Vecs();
	size_t count = operation->VecCount();
	uint64 unit = offsetAsSectors ? kBlockSize : 1;
	size_t vecIndex = 0;
	generic_size_t vecOffset = 0;

	while (length != 0) {
		size_t size = std::min(length, (generic_size_t)kBufferSize);

		if (isWrite) {
			status_t status = _CopyVecs(true, vecs, count, vecIndex,
				vecOffset, size);
			if (status != B_OK)
				return status;
		}

		uint32 response = 0;
		status_t status = _SendCommand(command, offset / unit,
			RESPONSE_R1 | CMD_DATA | (isWrite ? CMD_WRITE : 0), &response,
			size / kBlockSize);
		if (status == B_OK && (response & kR1ErrorMask) != 0)
			status = B_IO_ERROR;

		// The card goes on until it is told to stop, also after an error.
		// Only then does it report what went wrong while writing. A read up
		// to the end of the card may report "out of range" here, which means
		// nothing (SD Physical Layer Specification 4.3.3).
		uint32 stopResponse = 0;
		status_t stopStatus = _SendCommand(SD_STOP_TRANSMISSION, 0,
			RESPONSE_R1B, &stopResponse);
		if (!isWrite)
			stopResponse &= ~kR1OutOfRange;
		if (stopStatus == B_OK && (stopResponse & kR1ErrorMask) != 0)
			stopStatus = B_IO_ERROR;
		if (status == B_OK)
			status = stopStatus;

		if (status != B_OK) {
			ERROR("%s of %" B_PRIuSIZE " bytes at %" B_PRIu64 " failed: "
				"%s, response %#" B_PRIx32 ", at the stop %#" B_PRIx32 "\n",
				isWrite ? "write" : "read", size, offset, strerror(status),
				response, stopResponse);
			return status;
		}

		if (!isWrite) {
			memory_full_barrier();
			status = _CopyVecs(false, vecs, count, vecIndex, vecOffset,
				size);
			if (status != B_OK)
				return status;
		}

		offset += size;
		length -= size;
	}

	return B_OK;
}


/*!	Copies the next \a size bytes of the operation's memory to the buffer
	or back, and moves \a index and \a vecOffset past them.
*/
status_t
MesonGxMmcBus::_CopyVecs(bool toBuffer, const generic_io_vec* vecs, size_t count,
	size_t& index, generic_size_t& vecOffset, size_t size)
{
	uint8* buffer = fBuffer;

	while (size != 0) {
		if (index >= count)
			return B_BAD_VALUE;
		if (vecOffset == vecs[index].length) {
			index++;
			vecOffset = 0;
			continue;
		}

		size_t toCopy = std::min((generic_size_t)size,
			vecs[index].length - vecOffset);
		status_t status;
		if (toBuffer) {
			status = vm_memcpy_from_physical(buffer,
				vecs[index].base + vecOffset, toCopy, false);
		} else {
			status = vm_memcpy_to_physical(vecs[index].base + vecOffset,
				buffer, toCopy, false);
		}
		if (status != B_OK)
			return status;

		buffer += toCopy;
		vecOffset += toCopy;
		size -= toCopy;
	}

	return B_OK;
}


/*!	A command that reads one small block (at most 512 bytes) through the
	data lines, such as the SD configuration register or the switch status.
*/
status_t
MesonGxMmcBus::ReadData(uint8 command, uint32 argument, void* buffer,
	size_t length)
{
	if (fStatus != B_OK)
		return fStatus;
	if (buffer == NULL || length == 0 || length > kBlockSize
		|| (length & (length - 1)) != 0) {
		return B_BAD_VALUE;
	}

	uint32 response = 0;
	status_t status = _SendCommand(command, argument, RESPONSE_R1 | CMD_DATA,
		&response, 1, length);
	if (status == B_OK && (response & kR1ErrorMask) != 0)
		status = B_IO_ERROR;
	if (status == B_OK) {
		memory_full_barrier();
		memcpy(buffer, fBuffer, length);
	}
	return status;
}


/*!	The card was switched to \a timing by the bus manager: clock it to
	match. The controller has no DDR or 1.8 V signaling here, so only the
	legacy and high speed timings are supported.
*/
status_t
MesonGxMmcBus::SetTiming(int timing, uint32 flags)
{
	uint32 kilohertz;
	switch (timing) {
		case MMC_TIMING_LEGACY:
			kilohertz = 25000;
			break;
		case MMC_TIMING_HS:
		case MMC_TIMING_HS_SDR25:
			kilohertz = is_mmc_card_type(fCardType) ? 52000 : 50000;
			if (fDevice.maxFrequency < 50000000)
				return B_NOT_SUPPORTED;
			break;
		default:
			return B_NOT_SUPPORTED;
	}
	if ((flags & MMC_TIMING_QUERY) != 0)
		return B_OK;

	status_t status = SetClock(kilohertz);
	if (status == B_OK)
		INFO("%s timing: %" B_PRIu32 " Hz\n", mmc_timing_name(timing), fClock);
	return status;
}


void
MesonGxMmcBus::SetScanSemaphore(sem_id semaphore)
{
	// shortcut: the card detect pin is not read, so a card inserted later is
	// not noticed, which needs a driver for the GPIO pins. Have the bus look
	// for a card right away.
	if (semaphore >= 0)
		release_sem(semaphore);
}


void
MesonGxMmcBus::SetBusWidth(int width)
{
	_Write(SD_EMMC_CFG, (_Read(SD_EMMC_CFG) & ~CFG_BUS_WIDTH_MASK)
		| (width == 8 ? 2 : width == 4 ? 1 : 0));
}


void
MesonGxMmcBus::Terminate()
{
	_Write(SD_EMMC_IRQ_ENABLE, 0);
	_Write(SD_EMMC_CFG, _Read(SD_EMMC_CFG) | CFG_STOP_CLOCK);
}


int32
MesonGxMmcBus::HandleInterrupt()
{
	uint32 events = _Read(SD_EMMC_STATUS) & INT_WANTED;
	if (events == 0)
		return B_UNHANDLED_INTERRUPT;

	// acknowledge
	_Write(SD_EMMC_STATUS, events);
	memory_full_barrier();

	atomic_or(&fEvents, events);
	fEventCondition.NotifyAll();
	return B_HANDLED_INTERRUPT;
}


//	#pragma mark - driver


static float
meson_gx_mmc_supports_device(device_node* parent)
{
	const char* bus;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false) != B_OK
		|| strcmp(bus, "fdt") != 0) {
		return 0.0f;
	}

	const char* compatible;
	if (gDeviceManager->get_attr_string(parent, "fdt/compatible", &compatible,
			false) != B_OK
		|| strcmp(compatible, "amlogic,meson-gx-mmc") != 0) {
		return 0.0f;
	}

	// controllers the board does not wire up are disabled
	fdt_device_module_info* fdt;
	fdt_device* device;
	if (gDeviceManager->get_driver(parent, (driver_module_info**)&fdt,
			(void**)&device) != B_OK) {
		return 0.0f;
	}
	const char* status = (const char*)fdt->get_prop(device, "status", NULL);
	if (status != NULL && strcmp(status, "okay") != 0
		&& strcmp(status, "ok") != 0) {
		return 0.0f;
	}

	// only the SD card slot, see the top of this file
	uint64 registers;
	uint64 size;
	if (!fdt->get_reg(device, 0, &registers, &size) || registers != kPortBBase)
		return 0.0f;
	return 1.0f;
}


static status_t
meson_gx_mmc_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{.string = "Amlogic GX SD/MMC controller"}},
		{}
	};

	return gDeviceManager->register_node(parent, MESON_GX_MMC_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static uint32
get_cell(fdt_device_module_info* fdt, fdt_device* device, const char* name,
	uint32 defaultValue)
{
	int length;
	const uint32* property = (const uint32*)fdt->get_prop(device, name,
		&length);
	if (property == NULL || length != 4)
		return defaultValue;
	return B_BENDIAN_TO_HOST_INT32(*property);
}


static status_t
meson_gx_mmc_init_driver(device_node* node, void** _cookie)
{
	device_node* parent = gDeviceManager->get_parent_node(node);
	fdt_device_module_info* fdt;
	fdt_device* fdtDevice;
	status_t status = gDeviceManager->get_driver(parent,
		(driver_module_info**)&fdt, (void**)&fdtDevice);
	if (status != B_OK) {
		gDeviceManager->put_node(parent);
		return status;
	}

	meson_gx_mmc_device* device = new(std::nothrow) meson_gx_mmc_device;
	if (device == NULL) {
		gDeviceManager->put_node(parent);
		return B_NO_MEMORY;
	}
	device->node = node;

	uint64 interrupt = 0;
	if (!fdt->get_reg(fdtDevice, 0, &device->registers, &device->registersSize)
		|| !fdt->get_interrupt(fdtDevice, 0, NULL, &interrupt)) {
		ERROR("no registers or no interrupt in the device tree\n");
		gDeviceManager->put_node(parent);
		delete device;
		return B_BAD_DATA;
	}
	device->interrupt = interrupt;

	device->maxFrequency = std::min(get_cell(fdt, fdtDevice, "max-frequency",
		52000000), (uint32)52000000);

	gDeviceManager->put_node(parent);

	*_cookie = device;
	return B_OK;
}


static void
meson_gx_mmc_uninit_driver(void* cookie)
{
	delete (meson_gx_mmc_device*)cookie;
}


static status_t
meson_gx_mmc_register_child_devices(void* cookie)
{
	meson_gx_mmc_device* device = (meson_gx_mmc_device*)cookie;

	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{.string = "SD card slot"}},
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "mmc"}},
		{B_DEVICE_FIXED_CHILD, B_STRING_TYPE, {.string = MMC_BUS_MODULE_NAME}},
		// whole blocks in pieces of memory that are copied through the
		// driver's own buffer, at most the buffer's size per transfer
		{B_DMA_ALIGNMENT, B_UINT32_TYPE, {.ui32 = kBlockSize - 1}},
		{B_DMA_MAX_SEGMENT_COUNT, B_UINT32_TYPE,
			{.ui32 = (uint32)(kBufferSize / B_PAGE_SIZE)}},
		{B_DMA_MAX_SEGMENT_BLOCKS, B_UINT32_TYPE,
			{.ui32 = (uint32)(kBufferSize / kBlockSize)}},
		{B_DMA_MAX_TRANSFER_BLOCKS, B_UINT32_TYPE,
			{.ui32 = (uint32)(kBufferSize / kBlockSize)}},
		{}
	};

	return gDeviceManager->register_node(device->node,
		MESON_GX_MMC_BUS_MODULE_NAME, attrs, NULL, NULL);
}


//	#pragma mark - bus


static status_t
meson_gx_mmc_init_bus(device_node* node, void** _cookie)
{
	device_node* parent = gDeviceManager->get_parent_node(node);
	meson_gx_mmc_device* device;
	status_t status = gDeviceManager->get_driver(parent, NULL,
		(void**)&device);
	gDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;

	MesonGxMmcBus* bus = new(std::nothrow) MesonGxMmcBus(*device);
	if (bus == NULL)
		return B_NO_MEMORY;

	status = bus->InitCheck();
	if (status != B_OK) {
		delete bus;
		return status;
	}

	*_cookie = bus;
	return B_OK;
}


static void
meson_gx_mmc_uninit_bus(void* cookie)
{
	delete (MesonGxMmcBus*)cookie;
}


static status_t
meson_gx_mmc_set_clock(void* cookie, uint32_t kilohertz)
{
	return ((MesonGxMmcBus*)cookie)->SetClock(kilohertz);
}


static status_t
meson_gx_mmc_execute_command(void* cookie, uint8_t command, uint32_t argument,
	uint32_t* response)
{
	return ((MesonGxMmcBus*)cookie)->ExecuteCommand(command, argument, response);
}


static status_t
meson_gx_mmc_do_io(void* cookie, uint8_t command, IOOperation* operation,
	bool offsetAsSectors)
{
	return ((MesonGxMmcBus*)cookie)->DoIO(command, operation, offsetAsSectors);
}


static void
meson_gx_mmc_set_scan_semaphore(void* cookie, sem_id semaphore)
{
	((MesonGxMmcBus*)cookie)->SetScanSemaphore(semaphore);
}


static void
meson_gx_mmc_set_bus_width(void* cookie, int width)
{
	((MesonGxMmcBus*)cookie)->SetBusWidth(width);
}


static void
meson_gx_mmc_terminate_bus(void* cookie)
{
	((MesonGxMmcBus*)cookie)->Terminate();
}


static void
meson_gx_mmc_set_card_type(void* cookie, card_type type)
{
	((MesonGxMmcBus*)cookie)->SetCardType(type);
}


static status_t
meson_gx_mmc_read_data(void* cookie, uint8_t command, uint32_t argument,
	void* buffer, size_t length)
{
	return ((MesonGxMmcBus*)cookie)->ReadData(command, argument, buffer, length);
}


static status_t
meson_gx_mmc_set_timing(void* cookie, int timing, uint32_t flags)
{
	return ((MesonGxMmcBus*)cookie)->SetTiming(timing, flags);
}


static driver_module_info sMesonGxMmcDriver = {
	{
		MESON_GX_MMC_DRIVER_MODULE_NAME,
		0,
		NULL
	},
	meson_gx_mmc_supports_device,
	meson_gx_mmc_register_device,
	meson_gx_mmc_init_driver,
	meson_gx_mmc_uninit_driver,
	meson_gx_mmc_register_child_devices,
	NULL,	// rescan
	NULL,	// device removed
};

static mmc_bus_interface sMesonGxMmcBus = {
	.info = {
		.info = {
			.name = MESON_GX_MMC_BUS_MODULE_NAME,
		},
		.init_driver = meson_gx_mmc_init_bus,
		.uninit_driver = meson_gx_mmc_uninit_bus,
	},
	.set_clock = meson_gx_mmc_set_clock,
	.execute_command = meson_gx_mmc_execute_command,
	.do_io = meson_gx_mmc_do_io,
	.set_scan_semaphore = meson_gx_mmc_set_scan_semaphore,
	.set_bus_width = meson_gx_mmc_set_bus_width,
	.terminate_bus = meson_gx_mmc_terminate_bus,
	.set_card_type = meson_gx_mmc_set_card_type,
	.read_data = meson_gx_mmc_read_data,
	.set_timing = meson_gx_mmc_set_timing
};

module_dependency module_dependencies[] = {
	{B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager},
	{}
};

module_info* modules[] = {
	(module_info*)&sMesonGxMmcDriver,
	(module_info*)&sMesonGxMmcBus,
	NULL
};
