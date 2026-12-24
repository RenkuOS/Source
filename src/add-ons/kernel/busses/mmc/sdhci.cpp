/*
 * Copyright 2018-2025 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		B Krishnan Iyer, krishnaniyer97@gmail.com
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 *		Ron Ben Aroya, sed4906birdie@gmail.com
 */


#include <algorithm>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <driver_settings.h>
#include <vm/vm.h>

#include <bus/PCI.h>
#include <ACPI.h>
#include "acpi.h"

#include <KernelExport.h>

#include "IOSchedulerSimple.h"
#include "mmc.h"
#include "sdhci.h"


// Verbose tracing, including from the interrupt handler. Printing there slows
// interrupt handling down enough to break transfers, keep it off normally.
//#define TRACE_SDHCI
#ifdef TRACE_SDHCI
#	define TRACE(x...) dprintf("\33[33msdhci:\33[0m " x)
#else
#	define TRACE(x...) do {} while (false)
#endif
#define TRACE_ALWAYS(x...)	dprintf("\33[33msdhci:\33[0m " x)
#define ERROR(x...)			dprintf("\33[33msdhci:\33[0m " x)
#define CALLED(x...)		TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


#define SDHCI_DEVICE_MODULE_NAME "busses/mmc/sdhci/driver_v1"


device_manager_info* gDeviceManager;
device_module_info* gMMCBusController;


static int32
sdhci_generic_interrupt(void* data)
{
	SdhciBus* bus = (SdhciBus*)data;
	return bus->HandleInterrupt();
}


// the ADMA2 descriptor table and, after it, the bounce buffer
static const size_t kDmaAreaSize = B_PAGE_SIZE + MMC_MAX_TRANSFER_SIZE;


SdhciBus::SdhciBus(struct registers* registers, uint8_t irq, bool poll,
	const SdhciQuirks* quirks)
	:
	fRegisters(registers),
	fIrq(irq),
	fWorkerThread(0),
	fCardType(CARD_TYPE_UNKNOWN),
	fDmaArea(-1),
	fDmaDescriptors(NULL),
	fDmaDescriptorsPhysical(0),
	fBounceBuffer(NULL),
	fBouncePhysical(0),
	fTransferModeSelected(false),
	fDataMode(kDataModePio),
	fSdioAdmaFailed(false),
	fLastAdmaError(0),
	fStopMode(kStopModeSingle),
	fReportsTransferComplete(false),
	fReference(NULL),
	fUseDataTransferMode(false),
	fDataTransferMode(0),
	fSelectedRca(0),
	fCardInterruptHandler(NULL),
	fCardInterruptCookie(NULL),
	fCardInterruptLock(B_SPINLOCK_INITIALIZER)
{
	if (quirks != NULL)
		fQuirks = *quirks;
	else
		memset(&fQuirks, 0, sizeof(fQuirks));

	const bool haveIrq = irq != 0 && irq != 0xff;
	if (!haveIrq) {
		// The interrupt routing gave this controller no interrupt line. Seen
		// on the Surface Go 2 when booting from its eMMC (but not when booting
		// from USB). Failing here left the system without its boot volume.
		// Poll the status register instead: slower to react, but it works.
		TRACE_ALWAYS("no interrupt line assigned (%u), polling the controller "
			"instead\n", irq);
		fIrq = 0;
		poll = true;
	}

	fInterruptNotifier.Init(this, "SDHCI interrupts");

	DisableInterrupts();

	if (haveIrq) {
		fStatus = install_io_interrupt_handler(fIrq,
			sdhci_generic_interrupt, this, 0);

		if (fStatus != B_OK) {
			ERROR("can't install interrupt handler\n");
			return;
		}
	} else
		fStatus = B_OK;

	// Memory for DMA: page 0 holds the ADMA2 descriptor table, the rest is a
	// bounce buffer used by the transfer self test, by ReadData() and by SDIO
	// transfers, which may be as large as MMC_MAX_TRANSFER_SIZE bytes (the
	// whole receive FIFO of the RTL8723BS in one CMD53). It has to be
	// physically contiguous, and below 4GB since we use the 32-bit
	// descriptor format and the 32-bit SDMA address register.
	const size_t dmaSize = kDmaAreaSize;
	fDmaArea = create_area("sdhci dma", (void**)&fDmaDescriptors,
		B_ANY_KERNEL_ADDRESS, dmaSize, B_32_BIT_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (fDmaArea < 0) {
		ERROR("Could not allocate DMA memory\n");
		fStatus = fDmaArea;
		return;
	}

	physical_entry entry;
	fStatus = get_memory_map(fDmaDescriptors, dmaSize, &entry, 1);
	if (fStatus != B_OK) {
		ERROR("Could not get physical address of DMA memory\n");
		return;
	}
	fDmaDescriptorsPhysical = entry.address;
#ifdef __ARM__
	// The DMA engine does not snoop the CPU caches here: keep the descriptor
	// table and the bounce buffer out of them
	fStatus = vm_set_area_memory_type(fDmaArea, entry.address,
		B_UNCACHED_MEMORY);
	if (fStatus != B_OK) {
		ERROR("Could not make the DMA memory uncached\n");
		return;
	}
#endif
	fBounceBuffer = (uint8*)fDmaDescriptors + B_PAGE_SIZE;
	fBouncePhysical = entry.address + B_PAGE_SIZE;
	TRACE("DMA memory: descriptor table at %" B_PRIxPHYSADDR
		", bounce buffer at %" B_PRIxPHYSADDR "\n", fDmaDescriptorsPhysical,
		fBouncePhysical);

	// First of all, we have to make sure we are in a sane state. The easiest
	// way is to reset everything.
	Reset();

	if (fQuirks.forceCardPresent)
		fRegisters->host_control.ForceCardInserted();

	TRACE("Controller spec version: %d, vendor version: %#02x\n",
		fRegisters->host_controller_version.specVersion,
		fRegisters->host_controller_version.vendorVersion);

	TRACE("Capabilities: %s%s%s%s%s%s%s%s%s%s%s%s%s%s\n"
		"    Clock multiplier: %" PRIx8 "\n"
		"    Retuning modes: %" PRIx8 "\n"
		"    Retuning timer count: %" PRIx8 "\n"
		"    Slot type: %" PRIx8 "\n"
		"    Supported voltages: %" PRIx8 "\n"
		"    Max block length: %" PRIx8 "\n"
		"    Base clock frequency: %" PRId8 " MHz\n"
		"    Timeout clock: %" PRId8 " kHz\n",
		fRegisters->capabilities.UseTuningForSDR50() ? "SDR50 needs retuning, " : "",
		fRegisters->capabilities.TypeDSupport() ? "Type-D, " : "",
		fRegisters->capabilities.TypeCSupport() ? "Type-C, " : "",
		fRegisters->capabilities.TypeASupport() ? "Type-A, " : "",
		fRegisters->capabilities.DDR50Support() ? "DDR50, " : "",
		fRegisters->capabilities.SDR104Support() ? "SDR104, " : "",
		fRegisters->capabilities.SDR50Support() ? "SDR50, " : "",
		fRegisters->capabilities.AsynchronousInterrupts() ? "Asynchronous interrupts, " : "",
		fRegisters->capabilities.SystemBus64Bits() ? "64-bit system bus, " : "",
		fRegisters->capabilities.SuspendResume() ? "Suspend/Resume, " : "",
		fRegisters->capabilities.SimpleDMA() ? "Simple DMA, " : "",
		fRegisters->capabilities.HighSpeed() ? "High speed, " : "",
		fRegisters->capabilities.AdvancedDMA() ? "Advanced DMA, " : "",
		fRegisters->capabilities.Embedded8Bit() ? "8-bit Embedded mode, " : "",
		fRegisters->capabilities.ClockMultiplier(),
		fRegisters->capabilities.RetuningModes(),
		fRegisters->capabilities.RetuningTimerCount(),
		fRegisters->capabilities.SlotType(),
		fRegisters->capabilities.SupportedVoltages(),
		fRegisters->capabilities.MaxBlockLength(),
		fRegisters->capabilities.BaseClockFrequency(),
		fRegisters->capabilities.TimeoutClockFrequency());
	TRACE("Initial host control: %x\n", fRegisters->host_control.Bits());
	TRACE("Initial host control 2: %x\n", fRegisters->host_control_2);

	if (_SpecVersion() > 3) {
		// TODO proper class for manipulating host_control_2
		fRegisters->host_control_2 &= ~(1<<12);
		TRACE("Host control 2 after disabling v4 DMA mode: %x\n", fRegisters->host_control_2);
	}

	// Turn on the power supply to the card, if there is a card inserted
	if (PowerOn()) {
		// Then we configure the clock to the frequency needed for
		// initialization
		SetClock(400, false);
	}

	if (fQuirks.brokenTimeoutValue)
		fRegisters->timeout_control.SetMaximum();
	else {
		fRegisters->timeout_control.SetDivider(
			fRegisters->capabilities.TimeoutClockFrequency(), 500);
	}

	// Finally, configure some useful interrupts. Card removal means nothing
	// when the card is taken as always present.
	EnableInterrupts(SDHCI_INT_CMD_CMP
		| (_IsEmbeddedSlot() ? 0 : SDHCI_INT_CARD_REM)
		| SDHCI_INT_TRANS_CMP | SDHCI_INT_DATA_TIMEOUT | SDHCI_INT_COMMAND_TIMEOUT);

	// We want to see the other bits in the status register, but not have an
	// interrupt trigger on them (we get a "command complete" interrupt on
	// errors already)
	fRegisters->interrupt_status_enable |= SDHCI_INT_ERROR_MASK | SDHCI_INT_NORMAL_MASK;

	if (poll) {
		// Spawn a polling thread, as the interrupts won't currently work on ACPI.
		fWorkerThread = spawn_kernel_thread(_WorkerThread, "SD bus poller",
			B_NORMAL_PRIORITY, this);
		resume_thread(fWorkerThread);
	}
}


SdhciBus::~SdhciBus()
{
	TerminateBus();

	// Stop the polling thread first: it reads the registers, which are
	// unmapped below. (This used to happen after unmapping them.)
	fStatus = B_SHUTTING_DOWN;
	status_t result;
	if (fWorkerThread > 0)
		wait_for_thread(fWorkerThread, &result);

	if (fIrq != 0)
		remove_io_interrupt_handler(fIrq, sdhci_generic_interrupt, this);

	area_id regs_area = area_for(fRegisters);
	delete_area(regs_area);

	if (fDmaArea >= 0)
		delete_area(fDmaArea);

	free(fReference);
}


void
SdhciBus::EnableInterrupts(uint32_t mask)
{
	fRegisters->interrupt_status_enable |= mask;
	fRegisters->interrupt_signal_enable |= mask;
}


void
SdhciBus::DisableInterrupts()
{
	fRegisters->interrupt_status_enable = 0;
	fRegisters->interrupt_signal_enable = 0;
}


// Status bits that end the data phase of a transfer with an error
static const uint32 kDataErrorBits = SDHCI_INT_DATA_TIMEOUT
	| SDHCI_INT_DATA_CRC | SDHCI_INT_DATA_END | SDHCI_INT_ADMA_ERROR
	| SDHCI_INT_AUTO_CMD_ERROR;

// All status bits related to data transfers, cleared before each transfer
static const uint32 kDataStatusBits = SDHCI_INT_TRANS_CMP
	| SDHCI_INT_BLOCK_GAP | SDHCI_INT_DMA | SDHCI_INT_BUF_WRITE_READY
	| SDHCI_INT_BUF_READ_READY | kDataErrorBits;

// Everything except the card insertion and removal events, which must not be
// lost when cleaning up after an error
static const uint32 kClearableStatusBits = ~(uint32)(SDHCI_INT_CARD_INS
	| SDHCI_INT_CARD_REM | SDHCI_INT_CARD_STATUS);

// #pragma mark -
/*
PartA2, SD Host Controller Simplified Specification, Version 4.20
§3.7.1.1 The sequence to issue an SD Command
*/
status_t
SdhciBus::ExecuteCommand(uint8_t command, uint32_t argument, uint32_t* response)
{
	TRACE("ExecuteCommand(%d, %x)\n", command, argument);

	// First of all clear the result
	fCommandResult = 0;

	// Check if it's possible to send a command right now.
	// It is not possible to send a command as long as the command line is busy.
	// The spec says we should wait, but we can't do that on kernel side, since
	// it leaves no chance for the upper layers to handle the problem. So we
	// just say we're busy and the caller can retry later.
	// Note that this should normally never happen: the command line is busy
	// only during command execution, and we don't leave this function with a
	// command running.
	// After a command timed out, the controller can keep the inhibit bit set
	// for a short moment after the reset of the command line, and some
	// controllers (NVIDIA Tegra) still show it busy for a moment after the
	// previous command ended. Give it 50ms before reporting busy: the SDIO
	// probe (CMD5) comes right after CMD8, which times out on SDIO cards, and
	// was lost that way. Poll often, the usual wait is a few microseconds.
	if (fRegisters->present_state.CommandInhibit()) {
		bigtime_t deadline = system_time() + 50000;
		while (fRegisters->present_state.CommandInhibit()
			&& system_time() < deadline) {
			snooze(50);
		}
	}
	if (fRegisters->present_state.CommandInhibit()) {
		TRACE_ALWAYS("Command execution impossible, command inhibit\n");
		return B_BUSY;
	}

	uint32_t replyType = 0;
	uint16 transferMode = 0;
	bool dataCommand = false;

	switch (command) {
		// Basic reply types
		case GO_IDLE_STATE:
			replyType = Command::kNoReplyType;
			break;
		case SD_APP_CMD:
		case SDIO_IO_RW_DIRECT:
			// R5 has the size and checks of R1
		case SD_ERASE_WR_BLK_START:
		case SD_ERASE_WR_BLK_END:
		case SEND_STATUS:
		case SET_BLOCK_COUNT:
			replyType = Command::kR1Type;
			break;
		case SELECT_DESELECT_CARD:
		case SD_ERASE:
		case SD_STOP_TRANSMISSION:
			replyType = Command::kR1bType;
			break;
		case ALL_SEND_CID:
		case SEND_CSD:
			replyType = Command::kR2Type;
			break;
		case MMC_SEND_OP_COND:
		case SD_SEND_OP_COND: // SD Application command
		case SDIO_IO_SEND_OP_COND:
			// R4, the reply to the SDIO command, has the same format as R3:
			// 48 bits, no CRC and no command index
			replyType = Command::kR3Type;
			break;

		// Commands defined with different reply types in SD and MMC specifications.
		// Note that both MMC card types (standard and high capacity) must be
		// checked here, not only CARD_TYPE_MMC.
		case SD_SET_BUS_WIDTH: // SD application command. Also MMC_SWITCH, which is not.
			if (_IsMMC())
				replyType = Command::kR1bType;
			else
				replyType = Command::kR1Type;
			break;
		case SD_SEND_RELATIVE_ADDR: // also MMC_SET_RELATIVE_ADDR
			if (_IsMMC())
				replyType = Command::kR1Type;
			else
				replyType = Command::kR6Type;
			break;
		case SD_SEND_IF_COND: // also MMC_SEND_EXT_CSD
			if (_IsMMC()) {
				// On eMMC this reads the 512 byte EXT_CSD register through
				// the data lines, so only the data transfer code, which sets
				// up the buffer, can send it.
				if (!fUseDataTransferMode) {
					ERROR("MMC_SEND_EXT_CSD can only be sent through read_data\n");
					return B_NOT_ALLOWED;
				}
				dataCommand = true;
			} else
				replyType = Command::kR7Type;
			break;

		// Commands with a data phase. The transfer mode (DMA or not, stop
		// method) is decided by the data transfer code.
		case SD_READ_SINGLE_BLOCK:
		case SD_READ_MULTIPLE_BLOCKS:
		case SD_WRITE_SINGLE_BLOCK:
		case SD_WRITE_MULTIPLE_BLOCKS:
		case MMC_SEND_TUNING_BLOCK:
		case SDIO_IO_RW_EXTENDED:
			if (!fUseDataTransferMode) {
				ERROR("Data command %d sent outside of the data transfer code\n",
					command);
				return B_NOT_ALLOWED;
			}
			dataCommand = true;
			break;
		default:
			ERROR("Unknown command %x\n", command);
			return B_BAD_DATA;
	}

	if (dataCommand) {
		replyType = Command::kR1Type | Command::kDataPresent;
		transferMode = fDataTransferMode;
	}

	// Commands that use the data lines (data transfers, and R1b commands,
	// which signal busy on DAT0) need them to be idle. CMD12 is the exception:
	// its purpose is precisely to stop a transfer that is still running.
	// Commands without a data phase (for example CMD13) can always be sent.
	//
	// Previously this returned B_BUSY right away. After a single transfer
	// that did not complete, every later command then failed and the bus
	// never recovered, so wait a bit and reset the data line instead.
	bool usesDataLine = dataCommand || replyType == Command::kR1bType;
	if (usesDataLine && command != SD_STOP_TRANSMISSION
		&& fRegisters->present_state.DataInhibit()
		&& _WaitDataLineIdle(500000) != B_OK) {
		ERROR("data line still busy before command %d (state %08" B_PRIx32
			"), resetting it\n", command, fRegisters->present_state.Bits());
		fRegisters->software_reset.ResetDataLine();
	}

	if (fRegisters->present_state.CommandInhibit())
		panic("Command line busy at start of execute command\n");

	// Get ready to accept interrupts that will occur during the command
	ConditionVariableEntry waiter;
	fInterruptNotifier.Add(&waiter);

	fRegisters->argument = argument;

	_WriteCommand(command, replyType, transferMode,
		replyType == Command::kR1bType || dataCommand);

	// Wait for command response to be available ("command complete" interrupt)
	TRACE("Wait for command complete...");
	int rounds = 0;
	do {
		status_t result = waiter.Wait(B_RELATIVE_TIMEOUT, 1000000);
		if (result == B_TIMED_OUT) {
			TRACE("Command complete interrupt did not trigger for a while, status %x\n",
				fRegisters->interrupt_status);
			if (++rounds >= 5 && fCommandResult == 0) {
				ERROR("no response to command %d after 5s (int status %08"
					B_PRIx32 ", state %08" B_PRIx32 "), resetting\n", command,
					fRegisters->interrupt_status,
					fRegisters->present_state.Bits());
				fRegisters->software_reset.ResetCommandAndDataLines();
				return B_TIMED_OUT;
			}
		} else if (result != B_OK)
			panic("sdhci: Failed to wait for command complete: %s", strerror(result));

		fInterruptNotifier.Add(&waiter);
		TRACE("Command status: %x\n", fCommandResult);
		TRACE("real status = %x command line busy: %d\n",
			fRegisters->interrupt_status,
			fRegisters->present_state.CommandInhibit());
	} while (fCommandResult == 0);

	TRACE("Command response available\n");

	// A data error that comes in while a command without a data phase runs
	// belongs to a transfer that was given up on after an error (the card
	// goes on sending for a moment). It says nothing about this command,
	// which completed: Linux ignores such an interrupt too ("got data
	// interrupt even though no data operation was in progress"). Failing
	// the command made the driver lose the answer of a good CMD52.
	const uint32 kCommandErrorBits = SDHCI_INT_COMMAND_TIMEOUT
		| SDHCI_INT_COMMAND_CRC | SDHCI_INT_COMMAND_END_BIT
		| SDHCI_INT_COMMAND_INDEX;
	if (!dataCommand && (fCommandResult & SDHCI_INT_ERROR) != 0
		&& (fCommandResult & SDHCI_INT_CMD_CMP) != 0
		&& (fCommandResult & kCommandErrorBits) == 0) {
		static int32 sStaleLogCount = 0;
		if (atomic_add(&sStaleLogCount, 1) < 20) {
			ERROR("command %d: ignoring stale data error %08" B_PRIx32 "\n",
				command, fCommandResult);
		}
		fRegisters->interrupt_status = fCommandResult & kClearableStatusBits;
		fRegisters->software_reset.ResetDataLine();
		fCommandResult &= ~(SDHCI_INT_ERROR | kDataErrorBits);
	}

	if (fCommandResult & SDHCI_INT_ERROR) {
		// TODO is it a good idea to clear interrupts here from outside the interrupt handler?
		// Write-1-to-clear register: write only the bits to acknowledge. A
		// read-modify-write ("|=") would also clear bits that arrived in the
		// meantime, without anybody having seen them.
		fRegisters->interrupt_status = fCommandResult & kClearableStatusBits;
		if (fCommandResult & SDHCI_INT_COMMAND_TIMEOUT) {
			ERROR("Command execution timed out\n");
			// At this point, the "command inhibit" bit is not set yet, it will be set only after
			// another command is sent while the controller is in the timeout state.
			// But resetting the controller state pre-emptively will allow to send another command.
			//
			// Clear the data line at the same time if it is busy
			fRegisters->software_reset.ResetCommandAndDataLines();
			return B_TIMED_OUT;
		}
		if (fCommandResult & SDHCI_INT_COMMAND_CRC) {
			ERROR("CRC error\n");
			return B_BAD_VALUE;
		}
		ERROR("Command execution failed %x\n", fCommandResult);
		// TODO look at errors in interrupt_status register for more details
		// and return a more appropriate error code
		return B_ERROR;
	}

	// The command line can still be marked busy for a moment after the
	// response arrived, for example when a write starts sending its data
	// right away (seen on NVIDIA Tegra)
	bigtime_t stallDeadline = system_time() + 10000;
	while (fRegisters->present_state.CommandInhibit()
		&& system_time() < stallDeadline) {
		snooze(50);
	}
	if (fRegisters->present_state.CommandInhibit()) {
		ERROR("command %d: command line still busy, state %08" B_PRIx32 "\n",
			command, fRegisters->present_state.Bits());
		if (!dataCommand) {
			// Clear the stall
			fRegisters->software_reset.ResetCommandLine();
			return B_ERROR;
		}
		// A data transfer is running, the data transfer code waits for its
		// end and handles errors
	}

	switch (replyType & Command::kReplySizeMask) {
		case Command::k32BitResponse:
			*response = fRegisters->response[0];
			break;
		case Command::k128BitResponse:
			response[0] = fRegisters->response[0];
			response[1] = fRegisters->response[1];
			response[2] = fRegisters->response[2];
			response[3] = fRegisters->response[3];
			break;

		default:
			// No response
			break;
	}

	if ((replyType == Command::kR1bType)
			&& (fCommandResult & SDHCI_INT_TRANSFER_MASK) == 0) {
		// R1b commands may use the data line so we must wait for the busy
		// signal on DAT0 to end. This used to wait forever, which hung the
		// whole bus if the card never released the line.
		TRACE("Waiting for data line...\n");
		// An eMMC switch command can be a cache flush, which may keep the
		// device busy much longer than the others: allow 30s, as Linux does.
		// The caller holds the bus until then, so nothing else can be sent
		// to the busy device.
		const bigtime_t busyTimeout
			= _IsMMC() && command == MMC_SWITCH ? 30000000 : 2000000;
		if (_WaitDataLineIdle(busyTimeout) != B_OK) {
			ERROR("busy signal after command %d did not end (state %08"
				B_PRIx32 "), resetting the data line\n", command,
				fRegisters->present_state.Bits());
			fRegisters->software_reset.ResetDataLine();
			return B_TIMED_OUT;
		}
		TRACE("Dataline is released.\n");
	}

	// Remember which card is selected, it is needed to query its status
	// during error recovery
	if (command == SELECT_DESELECT_CARD)
		fSelectedRca = argument >> 16;

	TRACE("Command execution %d complete\n", command);
	return B_OK;
}


status_t
SdhciBus::InitCheck()
{
	return fStatus;
}


uint8_t
SdhciBus::_SpecVersion()
{
	// 1 is the encoding of version 2.00
	if (fQuirks.forceSpec200)
		return 1;
	return fRegisters->host_controller_version.specVersion;
}


uint32_t
SdhciBus::_BaseClockKHz()
{
	if (fQuirks.baseClockKHz != 0)
		return fQuirks.baseClockKHz;
	return fRegisters->capabilities.BaseClockFrequency() * 1000;
}


/*!	Starts a command. The transfer mode register is written too if
	\a writeTransferMode is set.
*/
void
SdhciBus::_WriteCommand(uint8_t command, uint8_t replyType,
	uint16 transferMode, bool writeTransferMode)
{
	if (fQuirks.combinedCommandWrite) {
		// A 16 bit write of either register is not reliable here: write both
		// in one go. The transfer mode is the low half of the 32 bit word.
		*(volatile uint32_t*)&fRegisters->transfer_mode
			= ((uint32_t)((command << 8) | replyType) << 16)
				| (writeTransferMode ? transferMode : 0);
		return;
	}

	if (writeTransferMode)
		fRegisters->transfer_mode = transferMode;
	fRegisters->command.SendCommand(command, replyType);
}


void
SdhciBus::Reset()
{
	if (!fRegisters->software_reset.ResetAll())
		ERROR("SdhciBus::Reset: SoftwareReset timeout\n");
}


void
SdhciBus::SetClock(int kilohertz, bool allowAuto)
{
	// Preset values only choose the divider: the clock must already be
	// running. It is not when the slot was empty at startup and a card was
	// inserted later, so set it explicitly then.
	if (allowAuto && _SpecVersion() > 2
		&& fRegisters->clock_control.SDEnabled()) {
		TRACE("Ignoring set_clock, controller support presets\n");
		fRegisters->host_control_2 |= (1<<15);
		TRACE("Host control 2 after enabling preset mode: %x\n", fRegisters->host_control_2);
		return;
	}

	int baseClockKHz = _BaseClockKHz();
	// Try to get as close to the requested frequency as possible, but not
	// faster: round the divider up. (It used to be rounded down, which went
	// unnoticed for 400kHz and 25MHz, which divide the usual base clocks
	// exactly, but made a 52MHz request run at 100MHz on a 200MHz base.)
	int divider = (baseClockKHz + kilohertz - 1) / kilohertz;

	// The clock to the card must be stopped while the divider changes
	fRegisters->clock_control.DisableSD();

	if (_SpecVersion() <= 1) {
		// Old controller only support power of two dividers up to 256,
		// round to next power of two up to 256
		if (divider > 256)
			divider = 256;

		divider--;
		divider |= divider >> 1;
		divider |= divider >> 2;
		divider |= divider >> 4;
		divider++;
	}

	divider = fRegisters->clock_control.SetDivider(divider);

	// Log the value after possible rounding by SetDivider (only even values
	// are allowed).
	TRACE("SDCLK frequency: requested %dkHz, effective %dkHz / %d = %dkHz\n", kilohertz,
		baseClockKHz, divider, baseClockKHz / divider);

	// We have set the divider, now we can enable the internal clock.
	fRegisters->clock_control.EnableInternal();

	// wait until internal clock is stabilized
	while (!(fRegisters->clock_control.InternalStable()));

	fRegisters->clock_control.EnablePLL();
	while (!(fRegisters->clock_control.InternalStable()));

	// Finally, route the clock to the SD card
	fRegisters->clock_control.EnableSD();
}


// #pragma mark - data transfers


static const uint32 kBlockSize = 512;

// Long enough for 512KB on a single data line at 25MHz (about 170ms), with a
// large margin for slow devices and writes.
static const bigtime_t kTransferTimeout = 5000000;

// The self test only moves 1KB. A short timeout keeps the boot fast when a
// transfer method does not work at all.
static const bigtime_t kSelfTestTimeout = 300000;

// Error bits of the R1 card status that mean the card refused a command
static const uint32 kCardStatusErrorBits = (1u << 31) | (1 << 30) | (1 << 29)
	| (1 << 28) | (1 << 27) | (1 << 26) | (1 << 24) | (1 << 23) | (1 << 22)
	| (1 << 21) | (1 << 20) | (1 << 19) | (1 << 7);

static const char* const kDataModeNames[] = { "adma2", "sdma", "pio" };
static const char* const kStopModeNames[] = { "cmd23", "auto_cmd12", "single" };


/*!	Slot type 1 in the capabilities: a device soldered to the board, such as
	an eMMC. It is always there, card detection means nothing for it. The same
	goes for a slot whose card is taken as always present (quirk).
*/
bool
SdhciBus::_IsEmbeddedSlot()
{
	// A controller whose card detection is not used (it is done through a
	// GPIO instead, or the device is soldered) is handled the same way
	return fQuirks.forceCardPresent
		|| fRegisters->capabilities.SlotType() == 1;
}


bool
SdhciBus::_IsCardPresent()
{
	return _IsEmbeddedSlot() || fRegisters->present_state.IsCardInserted();
}


bool
SdhciBus::_UsesSectorAddressing() const
{
	// Standard capacity SD cards and MMC devices up to 2GB use byte offsets,
	// all the other types use sector offsets.
	return fCardType != CARD_TYPE_SD && fCardType != CARD_TYPE_MMC;
}


// Offset of the ADMA System Address register, from the SD Host Controller
// specification. The register is reached through this offset rather than
// through the (packed) registers structure, to be able to access it as two
// 32-bit halves.
static const size_t kAdmaSystemAddressOffset = 0x58;


void
SdhciBus::_SetAdmaAddress(phys_addr_t address)
{
	// Some controllers ignore a single 64-bit access to this register. It then
	// keeps pointing at 0, and the ADMA engine fails while fetching the first
	// descriptor (ADMA error state ST_FDS). Only use 32-bit accesses, like
	// other SDHCI drivers do.
	volatile uint32* reg = (volatile uint32*)((volatile uint8*)fRegisters
		+ kAdmaSystemAddressOffset);
	reg[0] = (uint32)address;
	reg[1] = (uint32)((uint64)address >> 32);
}


uint64
SdhciBus::_AdmaAddress()
{
	volatile uint32* reg = (volatile uint32*)((volatile uint8*)fRegisters
		+ kAdmaSystemAddressOffset);
	uint32 low = reg[0];
	uint32 high = reg[1];
	return ((uint64)high << 32) | low;
}


status_t
SdhciBus::_WaitDataLineIdle(bigtime_t timeout)
{
	bigtime_t deadline = system_time() + timeout;
	bigtime_t delay = 5;
	while (fRegisters->present_state.DataInhibit()) {
		if (system_time() >= deadline)
			return B_TIMED_OUT;
		snooze(delay);
		if (delay < 1000)
			delay *= 2;
	}
	return B_OK;
}


status_t
SdhciBus::_SendDataCommand(uint8 command, uint32 argument,
	uint16 transferMode, uint32* _response)
{
	fUseDataTransferMode = true;
	fDataTransferMode = transferMode;
	status_t status = ExecuteCommand(command, argument, _response);
	fUseDataTransferMode = false;
	return status;
}


void
SdhciBus::_LogCardStatus(const char* when, uint32 status)
{
	static const char* const kStates[] = { "idle", "ready", "ident", "stby",
		"tran", "data", "rcv", "prg", "dis", "btst", "slp", "?", "?", "?", "?",
		"?" };

	ERROR("card status %s: %08" B_PRIx32 " state=%s ready_for_data=%d"
		"%s%s%s%s%s%s%s%s%s\n", when, status, kStates[(status >> 9) & 0xF],
		(int)((status >> 8) & 1),
		(status & (1u << 31)) != 0 ? " ADDRESS_OUT_OF_RANGE" : "",
		(status & (1 << 30)) != 0 ? " ADDRESS_MISALIGN" : "",
		(status & (1 << 29)) != 0 ? " BLOCK_LEN_ERROR" : "",
		(status & (1 << 26)) != 0 ? " WP_VIOLATION" : "",
		(status & (1 << 23)) != 0 ? " COM_CRC_ERROR" : "",
		(status & (1 << 22)) != 0 ? " ILLEGAL_COMMAND" : "",
		(status & (1 << 21)) != 0 ? " DEVICE_ECC_FAILED" : "",
		(status & (1 << 19)) != 0 ? " ERROR" : "",
		(status & (1 << 7)) != 0 ? " SWITCH_ERROR" : "");
}


/*!	Brings controller and card back to a known state after a transfer that
	did not complete. Without this, the card stays in the data state (for
	example still streaming an open ended multiple block read), DAT0 stays
	low, and every following command fails.
*/
void
SdhciBus::_AbortTransfer(const char* reason)
{
	static int32 sAbortLogCount = 0;
	if (atomic_add(&sAbortLogCount, 1) < 100) {
		ERROR("abort (%s): state %08" B_PRIx32 ", int status %08" B_PRIx32
			", adma error %02x, auto cmd error %04x, host control %02x\n", reason,
			fRegisters->present_state.Bits(), fRegisters->interrupt_status,
			fRegisters->adma_error_status, fRegisters->auto_cmd12_error_status,
			fRegisters->host_control.Bits());
	}

	// Stop the controller side of the transfer
	fRegisters->software_reset.ResetCommandAndDataLines();
	fRegisters->interrupt_status = kClearableStatusBits;

	// Ask the card where it is. CMD12 is only needed if it is still sending
	// or receiving data: in the transfer state it is an illegal command, which
	// then shows up as ILLEGAL_COMMAND in the next status.
	uint32 response = 0;
	status_t status;
	bool needStop = true;
	if (fCardType == CARD_TYPE_SDIO) {
		// The card does not know about an error the host saw (a data CRC
		// error, for example) and goes on sending the remaining blocks of a
		// read. A command sent meanwhile is not seen correctly, and the card
		// and host lose step. Wait until the card let go of DAT[3:0]
		// (present state bits 23:20) first.
		// Only DAT0 (present state bit 20) tells that the card stopped
		// sending: DAT1 is also the card interrupt line in 4 bit mode and is
		// low whenever the card has something to report. Intel erratum
		// VLT7 asks for 128us between an error interrupt and a software
		// reset.
		const uint32 kData0Level = 1 << 20;
		bigtime_t deadline = system_time() + 5000;
		spin(150);
		while ((fRegisters->present_state.Bits() & kData0Level) == 0
				&& system_time() < deadline) {
			spin(10);
		}
		fRegisters->software_reset.ResetCommandAndDataLines();
		fRegisters->interrupt_status = kClearableStatusBits;

		// The controller must be out of the transfer: after the abort a
		// next command (a CMD52) was seen to fail with the data inhibit and
		// read transfer active bits (0x202) still set. Reset again until
		// they are clear.
		const uint32 kTransferBits = (1 << 1) | (1 << 2) | (1 << 9) | (1 << 8);
		for (int attempt = 0; attempt < 3
				&& (fRegisters->present_state.Bits() & kTransferBits) != 0;
				attempt++) {
			spin(150);
			fRegisters->software_reset.ResetCommandAndDataLines();
			fRegisters->interrupt_status = kClearableStatusBits;
		}
		static int32 sDirtyLogCount = 0;
		if ((fRegisters->present_state.Bits() & kTransferBits) != 0
				&& atomic_add(&sDirtyLogCount, 1) < 20) {
			ERROR("abort: transfer state %08" B_PRIx32 " after reset\n",
				fRegisters->present_state.Bits());
		}

		// No command to the card: like Linux, only the host lines are
		// reset. An I/O abort (CCCR 06h) stopped the RTL8723BS in the
		// middle of a receive request, after which it received nothing
		// any more.
		needStop = false;
	} else if (fSelectedRca != 0) {
		status = ExecuteCommand(SEND_STATUS, (uint32)fSelectedRca << 16,
			&response);
		if (status == B_OK) {
			_LogCardStatus("at abort", response);
			const uint32 state = (response >> 9) & 0xF;
			const uint32 kStateData = 5;
			const uint32 kStateReceive = 6;
			needStop = state == kStateData || state == kStateReceive;
		} else
			ERROR("abort: CMD13 failed: %s\n", strerror(status));
	}

	if (needStop) {
		status = ExecuteCommand(SD_STOP_TRANSMISSION, 0, &response);
		TRACE("abort: CMD12 %s\n", strerror(status));
		if (fSelectedRca != 0
			&& ExecuteCommand(SEND_STATUS, (uint32)fSelectedRca << 16,
				&response) == B_OK) {
			_LogCardStatus("after CMD12", response);
		}
	}

	if (fRegisters->present_state.DataInhibit()
		&& _WaitDataLineIdle(500000) != B_OK) {
		fRegisters->software_reset.ResetDataLine();
	}
	fRegisters->interrupt_status = kClearableStatusBits;
}


#ifdef __ARM__
/*!	The DMA engine is not coherent with the CPU data caches on ARM. Before a
	transfer, write back (and for reads also discard) the cached lines of the
	buffer, so that no dirty line is later evicted over the data the controller
	wrote; after a read, discard them again, as they may have been fetched
	speculatively while the transfer was running.
	A line shared with other data would be discarded with what the CPU wrote to
	it meanwhile. There is none: the buffers begin and end at multiples of 512
	bytes, as the DMA alignment of the bus asks for (others are bounced).
*/
static void
sync_dma_buffer(phys_addr_t address, size_t size, bool isWrite)
{
	uint32 ctr;
	asm volatile ("mrc p15, 0, %0, c0, c0, 1" : "=r" (ctr));
	const addr_t lineSize = 4 << ((ctr >> 16) & 0xf);
	ASSERT(((address | size) & (lineSize - 1)) == 0);

	const phys_addr_t end = address + size;
	while (address < end) {
		phys_addr_t page = ROUNDDOWN(address, B_PAGE_SIZE);
		size_t chunk = std::min(end, page + B_PAGE_SIZE) - address;

		addr_t virtualPage;
		void* handle;
		if (vm_get_physical_page(page, &virtualPage, &handle) != B_OK) {
			panic("sdhci: could not map DMA buffer page %#" B_PRIxPHYSADDR,
				page);
			return;
		}

		addr_t start = virtualPage + (address - page);
		for (addr_t line = start & ~(lineSize - 1); line < start + chunk;
				line += lineSize) {
			if (isWrite) {
				// DCCMVAC: clean to the point of coherency
				asm volatile ("mcr p15, 0, %0, c7, c10, 1" : : "r" (line)
					: "memory");
			} else {
				// DCCIMVAC: clean and invalidate to the point of coherency
				asm volatile ("mcr p15, 0, %0, c7, c14, 1" : : "r" (line)
					: "memory");
			}
		}
		asm volatile ("dsb" : : : "memory");

		// The outer cache too. For reads, discard the inner lines again, so
		// that none of them is refilled from it with old data meanwhile.
		if (isWrite)
			arm_outer_cache_clean_range(address, chunk);
		else {
			arm_outer_cache_flush_range(address, chunk);
			for (addr_t line = start & ~(lineSize - 1); line < start + chunk;
					line += lineSize) {
				// DCIMVAC: invalidate to the point of coherency
				asm volatile ("mcr p15, 0, %0, c7, c6, 1" : : "r" (line)
					: "memory");
			}
			asm volatile ("dsb" : : : "memory");
		}

		vm_put_physical_page(virtualPage, handle);
		address += chunk;
	}
}
#endif


/*!	Whether one ADMA2 descriptor table can describe all of the ranges. */
bool
SdhciBus::_FitsDescriptorTable(const generic_io_vec* vecs, uint32 vecCount)
{
	const uint32 maxDescriptors = B_PAGE_SIZE / sizeof(adma2_descriptor);
	uint32 count = 0;
	for (uint32 i = 0; i < vecCount; i++) {
		const uint64 base = vecs[i].base;
		const uint64 length = vecs[i].length;
		if ((base & 3) != 0 || (length & 3) != 0
			|| base + length > 0x100000000ULL) {
			return false;
		}
		count += (length + kAdma2MaxTransferLength - 1)
			/ kAdma2MaxTransferLength;
		if (count > maxDescriptors)
			return false;
	}
	return count > 0;
}


/*!	Runs one data command and its data phase.
	\a physical is used for DMA. For PIO, the data is copied from/to \a buffer
	if it is not NULL (kernel address), and from/to \a physical otherwise.
*/
status_t
SdhciBus::_TransferChunk(uint8 command, uint32 argument, uint32 blockCount,
	uint32 blockSize, bool isWrite, int dataMode, int stopMode,
	phys_addr_t physical, uint8* buffer, bigtime_t timeout,
	const generic_io_vec* vecs, uint32 vecCount)
{
	// With ADMA2, the data may also be given as a list of physical ranges
	// (\a vecs) instead of \a physical: one descriptor table covers them all,
	// and the whole list is a single command. The caller checked it with
	// _FitsDescriptorTable(), before any command for it (CMD23) was sent.
	if (vecs != NULL && dataMode != kDataModeAdma2)
		return B_BAD_VALUE;

	const bool multi = command == SD_READ_MULTIPLE_BLOCKS
		|| command == SD_WRITE_MULTIPLE_BLOCKS
		|| (command == SDIO_IO_RW_EXTENDED && blockCount > 1);
	const size_t length = (size_t)blockCount * blockSize;

	// The buffer data port is 32 bits wide. A byte mode CMD53 may move any
	// size from 1 to 512 bytes: by PIO, the last word is read or written
	// whole, and the controller moves only blockSize bytes on the bus.
	const bool partialWord = (blockSize % 4) != 0;
	if (blockSize == 0 || blockSize > kBlockSize
		|| (partialWord && (command != SDIO_IO_RW_EXTENDED
			|| dataMode != kDataModePio))
		|| blockCount == 0 || blockCount > 0xffff) {
		return B_BAD_VALUE;
	}

	if (fRegisters->present_state.DataInhibit()
		&& _WaitDataLineIdle(timeout) != B_OK) {
		_AbortTransfer("data line busy before transfer");
	}

	// Forget status bits left over by an earlier transfer
	fRegisters->interrupt_status = kDataStatusBits;

	// (The casts avoid binding a reference to the in-class constants, which
	// have no out-of-class definition.)
	uint16 transferMode = isWrite
		? (uint16)TransferMode::kWrite : (uint16)TransferMode::kRead;
	if (multi) {
		transferMode |= TransferMode::kMulti | TransferMode::kBlockCountEnable;
		if (stopMode == kStopModeAutoCmd12)
			transferMode |= TransferMode::kAutoCmd12Enable;
	}

	if (dataMode != kDataModePio && (uint64)physical + length > 0x100000000ULL) {
		ERROR("buffer at %" B_PRIxPHYSADDR " is above 4GB, cannot use DMA\n",
			physical);
		return B_BAD_ADDRESS;
	}

	switch (dataMode) {
		case kDataModeAdma2:
		{
			const uint32 maxDescriptors = B_PAGE_SIZE / sizeof(adma2_descriptor);
			uint32 count = 0;
			size_t total = 0;
			const uint32 rangeCount = vecs != NULL ? vecCount : 1;
			for (uint32 i = 0; i < rangeCount; i++) {
				phys_addr_t address = vecs != NULL ? vecs[i].base : physical;
				size_t remaining = vecs != NULL ? vecs[i].length : length;
				if ((address & 3) != 0 || (remaining & 3) != 0
					|| (uint64)address + remaining > 0x100000000ULL) {
					return B_NOT_SUPPORTED;
				}
				total += remaining;
				while (remaining > 0) {
					if (count >= maxDescriptors)
						return B_NOT_SUPPORTED;
					size_t chunk = std::min(remaining, kAdma2MaxTransferLength);
					adma2_descriptor& descriptor = fDmaDescriptors[count++];
					descriptor.attributes = kAdma2Valid | kAdma2ActTran;
					descriptor.length = chunk;
					descriptor.address = (uint32)address;
					address += chunk;
					remaining -= chunk;
				}
			}
			if (count == 0 || total != length)
				return B_NOT_SUPPORTED;
			// The last descriptor ends the table
			fDmaDescriptors[count - 1].attributes |= kAdma2End | kAdma2Interrupt;

			fRegisters->host_control.SetDMAMode(HostControl::kAdma32);
			_SetAdmaAddress(fDmaDescriptorsPhysical);

			uint64 readBack = _AdmaAddress();
			if (readBack != (uint64)fDmaDescriptorsPhysical) {
				ERROR("ADMA address register reads back %" B_PRIx64
					" instead of %" B_PRIxPHYSADDR "\n", readBack,
					fDmaDescriptorsPhysical);
			}
			transferMode |= TransferMode::kDmaEnable;
			break;
		}

		case kDataModeSdma:
			fRegisters->host_control.SetDMAMode(HostControl::kSdma);
			fRegisters->system_address = (uint32)physical;
			transferMode |= TransferMode::kDmaEnable;
			break;

		default:
			// PIO, the CPU moves the data through the buffer data port
			break;
	}

#ifdef __ARM__
	// The descriptor table and the bounce buffer are uncached, any other
	// buffer has to be made coherent with the caches by hand. The barrier
	// makes sure the descriptors are in memory before the transfer starts.
	const bool cachedBuffer = dataMode != kDataModePio
		&& (vecs != NULL || physical < fDmaDescriptorsPhysical
			|| physical >= fDmaDescriptorsPhysical + kDmaAreaSize);
	if (cachedBuffer) {
		if (vecs != NULL) {
			for (uint32 i = 0; i < vecCount; i++)
				sync_dma_buffer(vecs[i].base, vecs[i].length, isWrite);
		} else
			sync_dma_buffer(physical, length, isWrite);
	}
	asm volatile ("dsb" : : : "memory");
#endif

	// For multiple block transfers, the DMA boundary is set to the largest
	// value. The device node properties make sure the DMA resource never gives
	// us a buffer crossing it, but SDMA boundary interrupts are handled below
	// anyway.
	fRegisters->block_size.ConfigureTransfer(blockSize,
		BlockSize::kDmaBoundary512K);
	fRegisters->block_count = blockCount;

	uint32 response = 0;
	status_t status = _SendDataCommand(command, argument, transferMode,
		&response);
	if (status != B_OK) {
		TRACE("data command %u (argument %" B_PRIx32 ", %" B_PRIu32
			" blocks, %s/%s) failed: %s\n", command, argument, blockCount,
			kDataModeNames[dataMode], kStopModeNames[stopMode],
			strerror(status));
		_AbortTransfer("data command failed");
		return status;
	}

	if (command == SDIO_IO_RW_EXTENDED) {
		// R5: COM_CRC_ERROR, ILLEGAL_COMMAND, ERROR, FUNCTION_NUMBER and
		// OUT_OF_RANGE in bits 15:8
		if ((response & 0xCB00) != 0) {
			ERROR("CMD53 %08" B_PRIx32 " failed, R5 flags %02" B_PRIx32 "\n",
				argument, (response >> 8) & 0xFF);
		}
	} else if ((response & kCardStatusErrorBits) != 0)
		_LogCardStatus("in response to the data command", response);

	uint32 intStatus = 0;

	if (dataMode == kDataModePio) {
		const uint32 readyBit = isWrite
			? SDHCI_INT_BUF_WRITE_READY : SDHCI_INT_BUF_READ_READY;
		const uint32 wordCount = (blockSize + 3) / 4;
		uint32 words[kBlockSize / 4];

		// Present state: buffer write enable (bit 10), buffer read enable
		// (bit 11). They say the same as the buffer ready status bits, but
		// cannot be lost by a status acknowledge, so check both.
		const uint32 bufferEnableBit = isWrite
			? (uint32)PresentState::kBufferWriteEnable
			: (uint32)PresentState::kBufferReadEnable;

		// A multi-block CMD53 is read as fast as the blocks come: a reader
		// that comes late lets the controller stop SDCLK between the blocks,
		// and under load the RTL8723BS then answered with data CRC and end
		// bit errors (int status 0x00608000). A block of 512 bytes takes
		// about 160us on a single data line at 25MHz, so spin up to 2ms.
		const bool spinForBlocks = command == SDIO_IO_RW_EXTENDED
			&& blockCount > 1;

		for (uint32 block = 0; block < blockCount; block++) {
			bigtime_t deadline = system_time() + timeout;
			bigtime_t spinUntil = spinForBlocks ? system_time() + 2000 : 0;
			bigtime_t delay = 5;
			while (true) {
				uint32 live = fRegisters->interrupt_status;
				uint32 recorded = fCommandResult;
				intStatus = live | (recorded & kDataErrorBits);
				if ((intStatus & kDataErrorBits) != 0) {
					status = B_IO_ERROR;
					break;
				}
				// With earlyBufferReadEnable (Tegra 2) the buffer read
				// enable bit counts only once the controller stopped
				// receiving (read transfer active, bit 9, clear): it is set
				// while a block is still coming in, and a block read then was
				// half old data, the rest of the block left for the next read.
				uint32 present = fRegisters->present_state.Bits();
				bool bufferEnabled = (present & bufferEnableBit) != 0
					&& (isWrite || !fQuirks.earlyBufferReadEnable
						|| (present & PresentState::kReadTransferActive) == 0);
				if ((live & readyBit) != 0 || bufferEnabled)
					break;
				bigtime_t now = system_time();
				if (now >= deadline) {
					status = B_TIMED_OUT;
					break;
				}
				if (now < spinUntil) {
					spin(1);
					continue;
				}
				snooze(delay);
				if (delay < 1000)
					delay *= 2;
			}
			if (status != B_OK)
				break;

			fRegisters->interrupt_status = readyBit;

			size_t offset = (size_t)block * blockSize;
			if (isWrite) {
				if (buffer != NULL) {
					// A byte mode CMD53 can end inside a word: clear
					// the bytes behind the block before copying.
					words[wordCount - 1] = 0;
					memcpy(words, buffer + offset, blockSize);
				} else
					vm_memcpy_from_physical(words, physical + offset, blockSize,
						false);
				for (uint32 i = 0; i < wordCount; i++)
					fRegisters->buffer_data_port = words[i];
			} else {
				for (uint32 i = 0; i < wordCount; i++)
					words[i] = fRegisters->buffer_data_port;
				if (buffer != NULL)
					memcpy(buffer + offset, words, blockSize);
				else
					vm_memcpy_to_physical(physical + offset, words, blockSize,
						false);
			}
		}
	}

	if (status == B_OK) {
		// Wait for the end of the transfer. The transfer complete status bit
		// is the normal signal. As a safety net, the end of the data line
		// busy state means the same (the controller clears both together),
		// and cannot be lost. SDMA stops at each buffer boundary, writing the
		// address register again lets it continue.
		static int32 sFallbackLogCount = 0;
		bigtime_t start = system_time();
		bigtime_t deadline = start + timeout;
		bool sawDataLineBusy = false;
		while (true) {
			uint32 live = fRegisters->interrupt_status;
			uint32 recorded = fCommandResult;
			intStatus = live | (recorded & (SDHCI_INT_TRANS_CMP | kDataErrorBits));

			if ((intStatus & kDataErrorBits) != 0) {
				status = B_IO_ERROR;
				break;
			}
			if ((intStatus & SDHCI_INT_TRANS_CMP) != 0) {
				fReportsTransferComplete = true;
				break;
			}
			if ((live & SDHCI_INT_DMA) != 0) {
				fRegisters->interrupt_status = SDHCI_INT_DMA;
				fRegisters->system_address = fRegisters->system_address;
				continue;
			}
			if (fRegisters->present_state.DataInhibit())
				sawDataLineBusy = true;
			else if (sawDataLineBusy || system_time() - start > 250000) {
				// The controller sets the status bit and releases the data
				// line together, so the bit may simply have arrived between
				// the two register reads above. Check once more.
				// Only once the data line was seen busy, though: for a read,
				// it only becomes busy when the device starts sending, and
				// a read taken as done before that left the data of the
				// previous transfer in the buffer (seen on the Toshiba AC100
				// eMMC: the backup GPT read returned the primary header).
				uint32 again = fRegisters->interrupt_status | fCommandResult;
				if ((again & kDataErrorBits) != 0) {
					status = B_IO_ERROR;
					break;
				}
				if ((again & SDHCI_INT_TRANS_CMP) != 0) {
					fReportsTransferComplete = true;
					break;
				}
				if (!sawDataLineBusy && fReportsTransferComplete) {
					// This controller does report the end of its transfers,
					// and there was no sign of this one at all: the buffer
					// would hold old data.
					status = B_TIMED_OUT;
					break;
				}
				if (atomic_add(&sFallbackLogCount, 1) < 5) {
					TRACE_ALWAYS("transfer end detected from the data line "
						"state, transfer complete status not seen (command "
						"%u, %s)\n", command,
						sawDataLineBusy ? "line was busy" : "after 250ms");
				}
				break;
			}
			if (system_time() >= deadline) {
				status = B_TIMED_OUT;
				break;
			}

			// Sleep until the next interrupt: transfer complete is signaled,
			// and the interrupt handler wakes us up right away. This used to
			// poll with sleeps growing up to 1ms, which at 200MHz (about
			// 2.5ms for 512KB) wasted a large part of the time. The timeout
			// only matters for the data line check above, which comes without
			// an interrupt.
			ConditionVariableEntry waiter;
			fInterruptNotifier.Add(&waiter);
			if (((fRegisters->interrupt_status | fCommandResult)
					& (SDHCI_INT_TRANS_CMP | kDataErrorBits | SDHCI_INT_DMA))
					== 0) {
				waiter.Wait(B_RELATIVE_TIMEOUT, 1000);
			}
		}
	}

	fLastAdmaError = 0;
	if (status != B_OK && (intStatus & SDHCI_INT_ADMA_ERROR) != 0)
		fLastAdmaError = fRegisters->adma_error_status | 0x100;

	if (status != B_OK) {
		ERROR("transfer failed: command %u, argument %" B_PRIx32 ", %" B_PRIu32
			" blocks, %s/%s: %s, int status %08" B_PRIx32 ", state %08" B_PRIx32
			", adma error %02x, auto cmd error %04x, adma address %" B_PRIx64
			"\n", command, argument, blockCount, kDataModeNames[dataMode],
			kStopModeNames[stopMode], strerror(status), intStatus,
			fRegisters->present_state.Bits(), fRegisters->adma_error_status,
			fRegisters->auto_cmd12_error_status, _AdmaAddress());
		_AbortTransfer("data phase failed");
		return status;
	}

	// The card may keep DAT0 low while it finishes internally, after a write
	// or after the stop command sent by auto CMD12. Wait for that, so that the
	// next command does not find the data line busy.
	if (_WaitDataLineIdle(timeout) != B_OK) {
		_AbortTransfer("data line stuck busy after transfer");
		return B_TIMED_OUT;
	}

	// ExecuteCommand() leaves a command line that stays busy alone while the
	// data moves. Now that the transfer is over it must be free, or the next
	// command would only wait for it and fail.
	if (fRegisters->present_state.CommandInhibit()) {
		ERROR("command %u: command line still busy after the transfer, "
			"resetting it\n", command);
		fRegisters->software_reset.ResetCommandLine();
	}

	fRegisters->interrupt_status = kDataStatusBits;

#ifdef __ARM__
	if (cachedBuffer && !isWrite) {
		if (vecs != NULL) {
			for (uint32 i = 0; i < vecCount; i++)
				sync_dma_buffer(vecs[i].base, vecs[i].length, false);
		} else
			sync_dma_buffer(physical, length, false);
	}
#endif
	return B_OK;
}


status_t
SdhciBus::_TransferBlocks(bool isWrite, uint32 argument, uint32 argumentStep,
	uint32 blockCount, int dataMode, int stopMode, phys_addr_t physical,
	uint8* buffer, bigtime_t timeout, const generic_io_vec* vecs,
	uint32 vecCount)
{
	if (stopMode == kStopModeSingle) {
		uint8 command = isWrite ? SD_WRITE_SINGLE_BLOCK : SD_READ_SINGLE_BLOCK;
		for (uint32 i = 0; i < blockCount; i++) {
			status_t status = _TransferChunk(command, argument + i * argumentStep,
				1, kBlockSize, isWrite, dataMode, stopMode,
				physical + (phys_addr_t)i * kBlockSize,
				buffer != NULL ? buffer + (size_t)i * kBlockSize : NULL,
				timeout);
			if (status != B_OK)
				return status;
		}
		return B_OK;
	}

	if (stopMode == kStopModeCmd23) {
		// Bit 31 of the argument would request a reliable write, we don't
		// want that.
		uint32 response = 0;
		status_t status = ExecuteCommand(SET_BLOCK_COUNT, blockCount & 0xffff,
			&response);
		if (status != B_OK) {
			ERROR("CMD23 (set block count %" B_PRIu32 ") failed: %s\n",
				blockCount, strerror(status));
			return status;
		}
		if ((response & kCardStatusErrorBits) != 0)
			_LogCardStatus("in response to CMD23", response);
	}

	uint8 command = isWrite ? SD_WRITE_MULTIPLE_BLOCKS : SD_READ_MULTIPLE_BLOCKS;
	return _TransferChunk(command, argument, blockCount, kBlockSize, isWrite,
		dataMode, stopMode, physical, buffer, timeout, vecs, vecCount);
}


/*!	Brings the device and the controller back to step, when the data read
	may be that of an earlier command: a device stuck sending data (in the
	data state, as after a read whose end it did not get) is stopped, and
	data left in the controller's buffer is thrown away.
	Seen on the Toshiba AC100 eMMC, after a battery that ran out while the
	system wrote: every read returned the data of the previous one, with
	any transfer method, while U-Boot read the device correctly.
*/
void
SdhciBus::_ResyncDevice(const char* when)
{
	uint32 present = fRegisters->present_state.Bits();
	uint32 cardStatus = 0;
	if (fSelectedRca != 0) {
		status_t status = ExecuteCommand(SEND_STATUS,
			(uint32)fSelectedRca << 16, &cardStatus);
		uint32 state = (cardStatus >> 9) & 0xf;
		TRACE_ALWAYS("%s: present state %08" B_PRIx32 ", card status %08"
			B_PRIx32 " (state %" B_PRIu32 ")%s\n", when, present, cardStatus,
			state, status != B_OK ? ", CMD13 failed" : "");

		// 5: data, 6: receive data. CMD12 is harmless in the transfer state.
		if (status != B_OK || state == 5 || state == 6) {
			uint32 response;
			ExecuteCommand(SD_STOP_TRANSMISSION, 0, &response);
			TRACE_ALWAYS("%s: stop transmission sent\n", when);
		}
	}

	// data the controller still holds for the driver to read
	uint32 drained = 0;
	while ((fRegisters->present_state.Bits()
				& PresentState::kBufferReadEnable) != 0
		&& drained < 64 * 1024) {
		(void)fRegisters->buffer_data_port;
		drained += 4;
	}
	if (drained > 0)
		TRACE_ALWAYS("%s: %" B_PRIu32 " stale bytes drained\n", when, drained);

	fRegisters->software_reset.ResetDataLine();
	fRegisters->interrupt_status = kClearableStatusBits;
}


/*!	Decides how data is moved, the first time data is accessed.
	The first two blocks of the device are read in the simplest possible way
	(PIO, one block at a time) as a reference. Then the transfer methods are
	tried in order of preference, and the first one that reads the same data
	is kept. On the Surface Go 2 the first candidate always works; the others
	are there for controllers that behave differently.
*/
status_t
SdhciBus::_SelectTransferMode()
{
	if (fTransferModeSelected)
		return B_OK;
	fTransferModeSelected = true;

	const bool canAdma = fRegisters->capabilities.AdvancedDMA();
	const bool canSdma = fRegisters->capabilities.SimpleDMA();
	const bool mmc = _IsMMC();
	const uint32 step = _UsesSectorAddressing() ? 1 : kBlockSize;

	TRACE_ALWAYS("controller: spec %d, SDMA %s, ADMA2 %s, high speed %s, DDR50 %s, "
		"SDR104/HS200 %s, HS400 (Intel bit 63) %s, base clock %u MHz; card "
		"type %d (%s addressing), RCA %u\n",
		_SpecVersion(),
		canSdma ? "yes" : "no", canAdma ? "yes" : "no",
		fRegisters->capabilities.HighSpeed() ? "yes" : "no",
		fRegisters->capabilities.DDR50Support() ? "yes" : "no",
		fRegisters->capabilities.SDR104Support() ? "yes" : "no",
		fRegisters->capabilities.IntelHS400Support() ? "yes" : "no",
		_BaseClockKHz() / 1000, fCardType,
		step == 1 ? "sector" : "byte", fSelectedRca);

	// Order of preference. CMD23 is the normal way for eMMC, auto CMD12 for SD
	// (where CMD23 is optional and would need checking the SCR first).
	static const struct {
		int	data;
		int	stop;
	} kMmcCandidates[] = {
		{ kDataModeAdma2, kStopModeCmd23 },
		{ kDataModeAdma2, kStopModeAutoCmd12 },
		{ kDataModeSdma, kStopModeCmd23 },
		{ kDataModeSdma, kStopModeAutoCmd12 },
		{ kDataModeAdma2, kStopModeSingle },
		{ kDataModeSdma, kStopModeSingle },
		{ kDataModePio, kStopModeCmd23 },
		{ kDataModePio, kStopModeSingle },
	}, kSdCandidates[] = {
		{ kDataModeAdma2, kStopModeAutoCmd12 },
		{ kDataModeSdma, kStopModeAutoCmd12 },
		{ kDataModeAdma2, kStopModeSingle },
		{ kDataModeSdma, kStopModeSingle },
		{ kDataModePio, kStopModeAutoCmd12 },
		{ kDataModePio, kStopModeSingle },
	};
	const auto* candidates = mmc ? kMmcCandidates : kSdCandidates;
	const size_t candidateCount = mmc
		? sizeof(kMmcCandidates) / sizeof(kMmcCandidates[0])
		: sizeof(kSdCandidates) / sizeof(kSdCandidates[0]);

	int chosenData = -1;
	int chosenStop = -1;

	const size_t testLength = 2 * kBlockSize;
	uint8* reference = (uint8*)malloc(testLength);
	bool haveReference = false;

	_ResyncDevice("before the transfer self-test");

	if (reference != NULL) {
		// A device out of step returns the data of the previous read: read
		// the reference twice, and resync until both reads agree
		uint8* again = (uint8*)malloc(testLength);
		status_t status = B_ERROR;
		for (int attempt = 0; attempt < 4; attempt++) {
			status = B_OK;
			for (uint32 i = 0; i < 2 && status == B_OK; i++) {
				status = _TransferChunk(SD_READ_SINGLE_BLOCK, i * step, 1,
					kBlockSize, false, kDataModePio, kStopModeSingle, 0,
					reference + i * kBlockSize, kSelfTestTimeout);
			}
			for (uint32 i = 0; i < 2 && status == B_OK && again != NULL;
					i++) {
				status = _TransferChunk(SD_READ_SINGLE_BLOCK, i * step, 1,
					kBlockSize, false, kDataModePio, kStopModeSingle, 0,
					again + i * kBlockSize, kSelfTestTimeout);
			}
			if (status == B_OK && (again == NULL
					|| memcmp(again, reference, testLength) == 0))
				break;
			ERROR("reference reads disagree (attempt %d): %s\n", attempt + 1,
				status == B_OK ? "data out of step" : strerror(status));
			_ResyncDevice("reference reads disagree");
			status = B_ERROR;
		}
		free(again);
		haveReference = status == B_OK;
		if (haveReference) {
			TRACE("reference read OK:%s%s\n",
				reference[510] == 0x55 && reference[511] == 0xaa
					? " MBR signature" : " no MBR signature",
				memcmp(reference + kBlockSize, "EFI PART", 8) == 0
					? ", GPT header" : "");
		} else {
			ERROR("reference read (pio, one block at a time) FAILED: "
				"%s\n", strerror(status));
		}
	}

	for (size_t i = 0; i < candidateCount && chosenData < 0; i++) {
		const int data = candidates[i].data;
		const int stop = candidates[i].stop;
		if ((data == kDataModeAdma2 && !canAdma)
			|| (data == kDataModeSdma && !canSdma)) {
			continue;
		}

		memset(fBounceBuffer, 0xa5, testLength);
		status_t status = _TransferBlocks(false, 0, step, 2, data, stop,
			fBouncePhysical, data == kDataModePio ? fBounceBuffer : NULL,
			kSelfTestTimeout);

		const char* verdict = NULL;
		if (status != B_OK)
			verdict = strerror(status);
		else if (haveReference
			&& memcmp(fBounceBuffer, reference, testLength) != 0)
			verdict = "data differs from the reference";

		if (verdict == NULL) {
			chosenData = data;
			chosenStop = stop;
			if (!haveReference)
				TRACE("%s/%s completed, but could not be verified\n",
					kDataModeNames[data], kStopModeNames[stop]);
		} else {
			ERROR("%s/%s does not work: %s\n", kDataModeNames[data],
				kStopModeNames[stop], verdict);
		}
	}

	// Keep the reference to check transfers after a bus timing change
	if (haveReference) {
		free(fReference);
		fReference = reference;
	} else
		free(reference);

	if (chosenData >= 0) {
		fDataMode = chosenData;
		fStopMode = chosenStop;
	} else {
		// Nothing worked. PIO one block at a time is the least demanding
		// method, keep it in the hope that the problem was transient.
		fDataMode = kDataModePio;
		fStopMode = kStopModeSingle;
		ERROR("no transfer method worked\n");
	}

	TRACE_ALWAYS("data transfers: %s, %s\n", kDataModeNames[fDataMode],
		kStopModeNames[fStopMode]);
	return B_OK;
}


/*!	Reads the first two blocks again with the selected transfer method, and
	compares them with what the self test read at the initial bus settings.
*/
status_t
SdhciBus::_VerifyTransfers(const char* what)
{
	if (fReference == NULL) {
		TRACE("%s: no reference data, transfers not verified\n", what);
		return B_OK;
	}

	const uint32 step = _UsesSectorAddressing() ? 1 : kBlockSize;
	const size_t length = 2 * kBlockSize;
	for (int round = 0; round < 4; round++) {
		memset(fBounceBuffer, 0x5a, length);
		status_t status = _TransferBlocks(false, 0, step, 2, fDataMode,
			fStopMode, fBouncePhysical,
			fDataMode == kDataModePio ? fBounceBuffer : NULL, kSelfTestTimeout);
		if (status != B_OK) {
			TRACE("%s: verification read %d failed: %s\n", what, round,
				strerror(status));
			return status;
		}
		if (memcmp(fBounceBuffer, fReference, length) != 0) {
			TRACE("%s: verification read %d returned different data\n",
				what, round);
			return B_IO_ERROR;
		}
	}
	return B_OK;
}


/*!	HS200 tuning, SD Host Controller Simplified Specification 3.00, section
	3.13.2: with "execute tuning" set, the controller reads the tuning block
	(CMD21) as many times as it needs to find a good sampling point, then
	clears the bit. "Sampling clock select" then says whether it succeeded.
	The tuning block data is consumed by the controller, not read here.
*/
status_t
SdhciBus::_ExecuteTuning()
{
	const uint16 kExecuteTuning = 1 << 6;
	const uint16 kSamplingClockSelect = 1 << 7;
	const uint32 blockSize = (fRegisters->host_control.Bits()
		& HostControl::kDataTransfer8Bit) != 0 ? 128 : 64;

	fRegisters->host_control_2 = (fRegisters->host_control_2
		& ~(uint16)(kExecuteTuning | kSamplingClockSelect)) | kExecuteTuning;

	bool success = false;
	int round;
	const char* reason = "the controller did not finish within 40 blocks";
	for (round = 0; round < 40; round++) {
		// Only the command line must be free before each block. The data line
		// stays "busy" during tuning: the controller keeps the tuning block
		// in its buffer, and the driver must not read it, so the read
		// transfer never ends from the controller's point of view. Other
		// SDHCI drivers ignore the data line here as well.
		bigtime_t idleDeadline = system_time() + 10000;
		while (fRegisters->present_state.CommandInhibit()
			&& system_time() < idleDeadline) {
			snooze(10);
		}
		if (fRegisters->present_state.CommandInhibit()) {
			reason = "command line still busy";
			break;
		}

		fRegisters->interrupt_status = kClearableStatusBits;
		fRegisters->block_size.ConfigureTransfer(blockSize, 0);
		fRegisters->block_count = 1;
		fRegisters->argument = 0;

		// While tuning, the controller does not report "command complete":
		// the buffer read ready status is the only sign that the device
		// answered. So the command is sent directly here, and not through
		// ExecuteCommand(), which waits for command complete (that is what
		// made the first version of this give up after 5s, although the
		// tuning block had arrived).
		_WriteCommand(MMC_SEND_TUNING_BLOCK,
			Command::kR1Type | Command::kDataPresent,
			(uint16)TransferMode::kRead, true);

		// Wait for the tuning block (buffer read ready), 50ms at most
		bigtime_t deadline = system_time() + 50000;
		bool received = false;
		while (system_time() < deadline) {
			if ((fRegisters->interrupt_status & SDHCI_INT_BUF_READ_READY)
					!= 0) {
				received = true;
				break;
			}
			snooze(10);
		}
		if (!received) {
			reason = (fRegisters->interrupt_status
					& SDHCI_INT_COMMAND_TIMEOUT) != 0
				? "no response to CMD21" : "no tuning block received";
			break;
		}
		fRegisters->interrupt_status = SDHCI_INT_BUF_READ_READY;

		uint16 hostControl2 = fRegisters->host_control_2;
		if ((hostControl2 & kExecuteTuning) == 0) {
			success = (hostControl2 & kSamplingClockSelect) != 0;
			reason = success ? "" : "the controller found no good sampling point";
			break;
		}
	}

	if (!success) {
		// Back to the default sampling point, and make sure the device is
		// not left sending a tuning block
		fRegisters->host_control_2 = fRegisters->host_control_2
			& ~(uint16)(kExecuteTuning | kSamplingClockSelect);
		fRegisters->software_reset.ResetCommandAndDataLines();
		fRegisters->interrupt_status = kClearableStatusBits;
		uint32 response = 0;
		ExecuteCommand(SD_STOP_TRANSMISSION, 0, &response);
		fRegisters->interrupt_status = kClearableStatusBits;
		ERROR("tuning FAILED after %d blocks of %" B_PRIu32 " bytes: %s\n",
			round + 1, blockSize, reason);
		return B_ERROR;
	}

	// Drop the last tuning block left in the buffer. A data line reset does
	// not touch Host Control 2, so the tuning result stays.
	if (fRegisters->present_state.DataInhibit())
		fRegisters->software_reset.ResetDataLine();
	fRegisters->interrupt_status = kClearableStatusBits;

	TRACE("tuning done after %d blocks of %" B_PRIu32 " bytes (host "
		"control 2 %04x)\n", round + 1, blockSize, fRegisters->host_control_2);
	return B_OK;
}


/*!	Configures the controller side of a bus timing (see
	mmc_bus_timing in mmc.h), tunes for HS200, and checks that data
	transfers still work.
*/
status_t
SdhciBus::SetTiming(int timing, uint32 flags)
{
	if (timing < MMC_TIMING_LEGACY || timing > MMC_TIMING_HS400)
		return B_BAD_VALUE;
	// The bus manager switches SD memory cards with the SCR and the CMD6
	// switch status, which ExecuteCommand() and ReadData() cannot read yet:
	// such cards stay at the legacy timing.
	if (timing != MMC_TIMING_LEGACY && !_IsMMC()
		&& fCardType != CARD_TYPE_SDIO) {
		return B_NOT_SUPPORTED;
	}
	const char* name = mmc_timing_name(timing);

	int kilohertz = 52000;
	bool highSpeed = true;
	uint16 uhsMode = 0;		// Host Control 2 bits 2-0
	switch (timing) {
		case MMC_TIMING_LEGACY:
			kilohertz = 25000;
			highSpeed = false;
			break;
		case MMC_TIMING_HS:
			break;
		case MMC_TIMING_HS_SDR25:
			uhsMode = 1;
			break;
		case MMC_TIMING_DDR52:
			uhsMode = 4;
			break;
		case MMC_TIMING_HS200:
			// SDHCI has no HS200 mode: it is the SD SDR104 mode electrically
			uhsMode = 3;
			kilohertz = 200000;
			flags |= MMC_TIMING_SIGNALING_1V8;
			break;
		case MMC_TIMING_HS400:
			uhsMode = 5;
			kilohertz = 200000;
			flags |= MMC_TIMING_SIGNALING_1V8 | MMC_TIMING_KEEP_TUNING;
			break;
	}

	const char* missing = NULL;
	if (highSpeed && !fRegisters->capabilities.HighSpeed())
		missing = "high speed";
	else if (timing == MMC_TIMING_DDR52
		&& !fRegisters->capabilities.DDR50Support())
		missing = "DDR50";
	else if (timing == MMC_TIMING_HS200
		&& !fRegisters->capabilities.SDR104Support())
		missing = "SDR104 (needed for HS200)";
	else if (timing == MMC_TIMING_HS400
		&& !fRegisters->capabilities.IntelHS400Support())
		missing = "HS400 (capability bit 63)";
	if (missing != NULL) {
		TRACE("timing %s: controller has no %s support\n", name, missing);
		return B_NOT_SUPPORTED;
	}
	if ((flags & MMC_TIMING_QUERY) != 0)
		return B_OK;

	// Stop the clock to the card while the timing changes, as other SDHCI
	// drivers do
	fRegisters->clock_control.DisableSD();

	uint16 hostControl2 = fRegisters->host_control_2;
	if ((hostControl2 & (1 << 15)) != 0)
		TRACE("disabling preset values, the clock is set explicitly\n");
	// The 1.8V signaling bit is cleared unless this timing asks for it. That
	// is not a change from what the firmware left: the constructor's reset
	// for all clears this register, so the device is identified and the
	// legacy timing first runs with the bit clear, and going back to legacy
	// returns to that state.
	uint16 clear = (1 << 15) | (1 << 3) | 0x7;
	if ((flags & MMC_TIMING_KEEP_TUNING) == 0)
		clear |= (1 << 6) | (1 << 7);	// tuning result
	hostControl2 &= ~clear;
	hostControl2 |= uhsMode;
	if ((flags & MMC_TIMING_SIGNALING_1V8) != 0)
		hostControl2 |= 1 << 3;
	// Host Control 2 only exists from version 3.00 of the specification on:
	// leave it alone on a controller known to implement an older one
	if (!fQuirks.forceSpec200)
		fRegisters->host_control_2 = hostControl2;

	if (!fQuirks.noHighSpeedBit)
		fRegisters->host_control.SetHighSpeed(highSpeed);

	// Also starts the clock to the card again
	SetClock(kilohertz, false);

	const bool signaling18 = (flags & MMC_TIMING_SIGNALING_1V8) != 0;
#ifdef TRACE_SDHCI
	const int baseClockKHz = _BaseClockKHz();
	const int divider = (baseClockKHz + kilohertz - 1) / kilohertz;
	const int effective = baseClockKHz
		/ (divider <= 1 ? 1 : (divider + 1) / 2 * 2);
	TRACE("timing %s%s: clock about %d kHz, host control %02x, host "
		"control 2 %04x\n", name, signaling18 ? " (1.8V signaling)" : "",
		effective, fRegisters->host_control.Bits(),
		fRegisters->host_control_2);
#endif

	if (timing == MMC_TIMING_HS200) {
		status_t status = _ExecuteTuning();
		if (status != B_OK)
			return status;
	}

	if ((flags & MMC_TIMING_NO_VERIFY) != 0)
		return B_OK;

	char what[48];
	snprintf(what, sizeof(what), "timing %s%s", name,
		signaling18 ? "+1.8V" : "");
	return _VerifyTransfers(what);
}


status_t
SdhciBus::DoIO(uint8_t command, IOOperation* operation, bool offsetAsSectors)
{
	// The command given by the upper layer is only a hint (read or write
	// multiple blocks): the actual commands depend on the transfer method.
	(void)command;

	bool isWrite = operation->IsWrite();
	off_t offset = operation->Offset();
	generic_size_t length = operation->Length();

	TRACE("%s %" B_PRIuGENADDR " bytes at %" B_PRIdOFF "\n",
		isWrite ? "Write" : "Read", length, offset);

	// Check that the IO scheduler did its job in following our DMA restrictions
	// We can start a read only at a sector boundary
	ASSERT(offset % kBlockSize == 0);
	// We can only read complete sectors
	ASSERT(length % kBlockSize == 0);

	// The command argument is 32 bits: in bytes or in sectors, the end of
	// the transfer must fit in it, or the address would wrap around.
	const off_t unit = offsetAsSectors ? kBlockSize : 1;
	if (offset < 0 || (uint64)(offset + length) / unit > ((uint64)1 << 32))
		return B_BAD_VALUE;

	_SelectTransferMode();

	const generic_io_vec* vecs = operation->Vecs();
	generic_size_t vecOffset = 0;

	// ADMA2 gathers the physical ranges of the whole operation in one
	// descriptor table: one command instead of one per range (often a single
	// page), whose overhead dominated the transfer time.
	if (fDataMode == kDataModeAdma2 && fStopMode != kStopModeSingle) {
		uint32 vecCount = operation->VecCount();
		generic_size_t total = 0;
		for (uint32 i = 0; i < vecCount; i++)
			total += vecs[i].length;
		if (vecCount > 1 && total == length && length / kBlockSize <= 0xffff
			&& _FitsDescriptorTable(vecs, vecCount)) {
			uint32 argument = offset / (offsetAsSectors ? kBlockSize : 1);
			// One command now moves up to 32 MiB, and a slow card writes only
			// a few MB/s: allow a second per MiB on top.
			const bigtime_t timeout = kTransferTimeout
				+ (bigtime_t)(length >> 20) * 1000000;
			status_t status = _TransferBlocks(isWrite, argument,
				offsetAsSectors ? 1 : kBlockSize, length / kBlockSize,
				fDataMode, fStopMode, 0, NULL, timeout, vecs, vecCount);
			if (status != B_OK) {
				ERROR("%s of %" B_PRIuGENADDR " bytes in %" B_PRIu32
					" ranges at %" B_PRIdOFF " failed: %s\n",
					isWrite ? "write" : "read", length, vecCount, offset,
					strerror(status));
			}
			return status;
		}
		// else the ranges go one by one
	}

	while (length > 0) {
		size_t toCopy = std::min((generic_size_t)length,
			vecs->length - vecOffset);

		// If the current vec is empty, we can move to the next
		if (toCopy == 0) {
			vecs++;
			vecOffset = 0;
			continue;
		}

		ASSERT(toCopy % kBlockSize == 0);

		uint32 argument = offset / (offsetAsSectors ? kBlockSize : 1);
		status_t status = _TransferBlocks(isWrite, argument,
			offsetAsSectors ? 1 : kBlockSize, toCopy / kBlockSize, fDataMode,
			fStopMode, vecs->base + vecOffset, NULL, kTransferTimeout);
		if (status != B_OK) {
			ERROR("%s of %" B_PRIuSIZE " bytes at %" B_PRIdOFF " failed: %s\n",
				isWrite ? "write" : "read", toCopy, offset, strerror(status));
			return status;
		}

		length -= toCopy;
		vecOffset += toCopy;
		offset += toCopy;
	}

	return B_OK;
}


status_t
SdhciBus::ReadData(uint8_t command, uint32_t argument, void* buffer,
	size_t length)
{
	if (buffer == NULL || length == 0 || length > kBlockSize
		|| (length % 4) != 0) {
		return B_BAD_VALUE;
	}

	_SelectTransferMode();

	int dataMode = fDataMode;
	status_t status = _TransferChunk(command, argument, 1, length, false,
		dataMode, kStopModeSingle, fBouncePhysical,
		dataMode == kDataModePio ? fBounceBuffer : NULL, kTransferTimeout);
	if (status != B_OK) {
		ERROR("read_data(command %u, %" B_PRIuSIZE " bytes) failed: %s\n",
			command, length, strerror(status));
		return status;
	}

	memcpy(buffer, fBounceBuffer, length);
	return B_OK;
}


/*!	Executes an SDIO CMD53 with its data phase, through the bounce buffer:
	by ADMA2 for more than one block, by PIO otherwise. The transfer mode
	self test, which reads blocks of a memory card, is not used for SDIO.
*/
status_t
SdhciBus::TransferIO(uint32 argument, bool isWrite, void* buffer,
	uint32 blockCount, uint32 blockSize)
{
	const size_t length = (size_t)blockCount * blockSize;
	if (buffer == NULL || length == 0 || length > MMC_MAX_TRANSFER_SIZE)
		return B_BAD_VALUE;

	if (isWrite)
		memcpy(fBounceBuffer, buffer, length);

	// Multi-block transfers use ADMA2 as on Linux, so that the controller
	// never has to stop SDCLK between blocks for a late PIO reader. After
	// an ADMA error, PIO is used for the rest of the session.
	int dataMode = kDataModePio;
	if (blockCount > 1 && !fSdioAdmaFailed
		&& fRegisters->capabilities.AdvancedDMA())
		dataMode = kDataModeAdma2;

	status_t status = _TransferChunk(SDIO_IO_RW_EXTENDED, argument,
		blockCount, blockSize, isWrite, dataMode, kStopModeSingle,
		fBouncePhysical, dataMode == kDataModePio ? fBounceBuffer : NULL,
		kTransferTimeout);
	if (status != B_OK && dataMode == kDataModeAdma2
		&& fLastAdmaError != 0) {
		fSdioAdmaFailed = true;
		ERROR("SDIO: ADMA error %02" B_PRIx32 ", using PIO from now on\n",
			fLastAdmaError);
	}
	if (status != B_OK) {
		TRACE("CMD53 %08" B_PRIx32 " (%" B_PRIu32 " x %" B_PRIu32 ") failed: "
			"%s\n", argument, blockCount, blockSize, strerror(status));
		return status;
	}

	if (!isWrite)
		memcpy(buffer, fBounceBuffer, length);
	return B_OK;
}


void
SdhciBus::SetCardInterrupt(void (*handler)(void*), void* cookie)
{
	// Mask the interrupt before the handler goes away. The interrupt
	// handler calls it with fCardInterruptLock held, so once the lock was
	// taken here, it does not run on any CPU and will not be called again.
	if (handler == NULL) {
		fRegisters->interrupt_signal_enable &= ~SDHCI_INT_CARD_STATUS;
		fRegisters->interrupt_status_enable &= ~SDHCI_INT_CARD_STATUS;
	}

	cpu_status state = disable_interrupts();
	acquire_spinlock(&fCardInterruptLock);
	fCardInterruptHandler = handler;
	fCardInterruptCookie = cookie;
	release_spinlock(&fCardInterruptLock);
	restore_interrupts(state);

	if (handler != NULL)
		EnableInterrupts(SDHCI_INT_CARD_STATUS);
}


void
SdhciBus::SetScanSemaphore(sem_id sem)
{
	fScanSemaphore = sem;

	// If there is already a card in, start a scan immediately. A device
	// soldered to the board (embedded slot) is always there, whatever the card
	// detect bit says: it may not be stable yet right after the reset.
	if (_IsCardPresent())
		release_sem(fScanSemaphore);

	TRACE("slot type %d (%s), card detect %s\n",
		fRegisters->capabilities.SlotType(),
		_IsEmbeddedSlot() ? "embedded, card detect ignored" : "removable",
		fRegisters->present_state.IsCardInserted() ? "inserted" : "empty");

	// We can now enable the card insertion interrupt for next time a card
	// is inserted. Not for an embedded slot: insertion and removal events
	// mean nothing there, and acting on them only disturbs the device.
	if (!_IsEmbeddedSlot())
		EnableInterrupts(SDHCI_INT_CARD_INS);
}


void
SdhciBus::SetBusWidth(int width)
{
	uint8_t widthBits;
	switch(width) {
		case 1:
			widthBits = HostControl::kDataTransfer1Bit;
			break;
		case 4:
			widthBits = HostControl::kDataTransfer4Bit;
			break;
		case 8:
			widthBits = HostControl::kDataTransfer8Bit;
			break;
		default:
			panic("Incorrect bitwidth value");
			return;
	}
	fRegisters->host_control.SetDataTransferWidth(widthBits);
}


void
SdhciBus::SetCardType(card_type type)
{
	fCardType = type;
}


bool
SdhciBus::PowerOn()
{
	if (!_IsCardPresent()) {
		TRACE("Card not inserted, not powering on for now\n");
		return false;
	}

	uint8_t supportedVoltages = fRegisters->capabilities.SupportedVoltages();
	if ((supportedVoltages & Capabilities::k3v3) != 0)
		fRegisters->power_control.SetVoltage(PowerControl::k3v3);
	else if ((supportedVoltages & Capabilities::k3v0) != 0)
		fRegisters->power_control.SetVoltage(PowerControl::k3v0);
	else if ((supportedVoltages & Capabilities::k1v8) != 0)
		fRegisters->power_control.SetVoltage(PowerControl::k1v8);
	else {
		fRegisters->power_control.PowerOff();
		ERROR("No voltage is supported\n");
		return false;
	}

	return true;
}


void
SdhciBus::PowerOff()
{
	fRegisters->power_control.PowerOff();
}


void
SdhciBus::TerminateBus()
{
	CALLED();

	DisableInterrupts();
	fRegisters->clock_control.DisableSD();
	PowerOff();
	/*
	// Debugging.
	uint8_t powerBits = fRegisters->power_control.Bits();
	uint16_t clockBits = fRegisters->clock_control.Bits();
	if ((powerBits & 0x1) != 0 || (clockBits & (1 << 2)) != 0) {
		ERROR("TerminateBus: Not killed. "
			"(power=%#x, clock=%#x)\n", powerBits, clockBits);
	} else {
		TRACE("TerminateBus: killed. (power=%#x, "
			"clock=%#x)\n", powerBits, clockBits);
	}
	*/
}


void
SdhciBus::RecoverError()
{
	fRegisters->interrupt_signal_enable &= ~(SDHCI_INT_CMD_CMP
		| SDHCI_INT_TRANS_CMP | SDHCI_INT_CARD_INS | SDHCI_INT_CARD_REM);

	if (fRegisters->interrupt_status & 7)
		fRegisters->software_reset.ResetCommandLine();

	int16_t error_status = fRegisters->interrupt_status;
	fRegisters->interrupt_status &= ~(error_status);
}


int32
SdhciBus::HandleInterrupt()
{
#if 0
	// We could use the slot register to quickly see for which slot the
	// interrupt is. But since we have an interrupt handler call for each slot
	// anyway, it's just as simple to let each of them scan its own interrupt
	// status register.
	if ( !(fRegisters->slot_interrupt_status & (1 << fSlot)) ) {
		TRACE("interrupt not for me.\n");
		return B_UNHANDLED_INTERRUPT;
	}
#endif
	
	uint32_t intmask = fRegisters->interrupt_status;

	// Shortcut: exit early if there is no interrupt or if the register is
	// clearly invalid.
	if ((intmask == 0) || (intmask == 0xffffffff)) {
		return B_UNHANDLED_INTERRUPT;
	}

	TRACE("interrupt function called %x\n", intmask);

	// handling card presence interrupts
	if ((intmask & SDHCI_INT_CARD_REM) != 0) {
		// We can get spurious interrupts as the card is inserted or removed,
		// so check the actual state before acting
		// Never power off an embedded device on such an event
		if (!_IsEmbeddedSlot() && !fRegisters->present_state.IsCardInserted())
			fRegisters->power_control.PowerOff();
		else
			TRACE("Card removed interrupt ignored\n");

		fRegisters->interrupt_status = SDHCI_INT_CARD_REM;
		TRACE("Card removal interrupt handled\n");
	}

	if ((intmask & SDHCI_INT_CARD_INS) != 0) {
		// We can get spurious interrupts as the card is inserted or removed,
		// so check the actual state before acting. The clock is not touched
		// here any more: the scan sets it itself, and changing it from the
		// interrupt handler can corrupt a command the scan is sending at the
		// same moment (a corrupted CMD0 left an eMMC device un-reset, see
		// mmc_bus). Embedded slots ignore these events altogether.
		if (!_IsEmbeddedSlot() && fRegisters->present_state.IsCardInserted()) {
			PowerOn();
			release_sem_etc(fScanSemaphore, 1, B_DO_NOT_RESCHEDULE);
		} else
			TRACE("Card insertion interrupt ignored\n");

		fRegisters->interrupt_status = SDHCI_INT_CARD_INS;
		TRACE("Card presence interrupt handled\n");
	}

	// SDIO card interrupt. It is level triggered in the card: mask it until
	// the function driver has cleared the source and enables it again.
	if ((intmask & SDHCI_INT_CARD_STATUS) != 0) {
		fRegisters->interrupt_signal_enable &= ~SDHCI_INT_CARD_STATUS;
		fRegisters->interrupt_status_enable &= ~SDHCI_INT_CARD_STATUS;
		// HandleInterrupt() also runs in the poller thread of a controller
		// without a usable IRQ, with interrupts enabled.
		cpu_status state = disable_interrupts();
		acquire_spinlock(&fCardInterruptLock);
		if (fCardInterruptHandler != NULL)
			fCardInterruptHandler(fCardInterruptCookie);
		release_spinlock(&fCardInterruptLock);
		restore_interrupts(state);
	}

	// handling command interrupt
	if (intmask & SDHCI_INT_CMD_MASK) {
		fCommandResult |= intmask;
			// Save the status before clearing so the thread can handle it

		// The status register is write-1-to-clear: write only the bits seen
		// above. It used to be updated with "|=", a read-modify-write that
		// also cleared any bit set since intmask was read (for example the
		// transfer complete or buffer ready status of a short transfer),
		// without recording it anywhere. The transfer then looked like it
		// never finished.
		fRegisters->interrupt_status = (intmask & SDHCI_INT_CMD_MASK);

		// Notify the thread
		fInterruptNotifier.NotifyAll();
		TRACE("Command complete interrupt handled\n");
	}

	if (intmask & SDHCI_INT_TRANSFER_MASK) {
		fCommandResult |= intmask;
		fRegisters->interrupt_status = (intmask & SDHCI_INT_TRANSFER_MASK);
		fInterruptNotifier.NotifyAll();
		TRACE("Transfer complete interrupt handled\n");
	}

	// handling bus power interrupt
	if (intmask & SDHCI_INT_BUS_POWER) {
		fRegisters->interrupt_status = SDHCI_INT_BUS_POWER;
		TRACE("card is consuming too much power\n");
	}

	// Check that all interrupts have been cleared (we check all the ones we
	// enabled, so that should always be the case)
	intmask = fRegisters->interrupt_status;
	if (intmask != 0) {
		// Bits that arrived while the handler was running are left for the
		// next interrupt (or for the thread polling them), this is expected
		TRACE("Remaining interrupts at end of handler: %x\n", intmask);
	}

	return B_HANDLED_INTERRUPT;
}


status_t
SdhciBus::_WorkerThread(void* cookie) {
	SdhciBus* bus = (SdhciBus*)cookie;
	bigtime_t delay = 50;
	while (bus->fStatus != B_SHUTTING_DOWN) {
		// Exactly what the interrupt handler would do. Checking only for
		// command and transfer complete, as before, missed errors such as a
		// command timeout, so every probe that timed out waited 5 seconds.
		// Poll quickly while there is activity, back off to 1ms when idle.
		if (bus->HandleInterrupt() == B_HANDLED_INTERRUPT)
			delay = 50;
		else if (delay < 1000)
			delay += 50;
		snooze(delay);
	}
	TRACE("poller thread terminating");
	return B_OK;
}


// #pragma mark -


void
uninit_bus(void* bus_cookie)
{
	SdhciBus* bus = (SdhciBus*)bus_cookie;
	delete bus;

	// FIXME do we need to put() the PCI module here?
}


void
bus_removed(void* bus_cookie)
{
	return;
}


static status_t
register_child_devices(void* cookie)
{
	CALLED();
	SdhciDevice* context = (SdhciDevice*)cookie;
	status_t status = B_OK;
	const char* bus;
	device_node* parent = gDeviceManager->get_parent_node(context->fNode);
	status = gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false);
	if (status != B_OK) {
		TRACE("Could not find required attribute device/bus\n");
		return status;
	}

	if (strcmp(bus, "pci") == 0)
		status = register_child_devices_pci(cookie);
	else if (strcmp(bus, "acpi") == 0)
		status = register_child_devices_acpi(cookie);
	else if (strcmp(bus, "fdt") == 0)
		status = register_child_devices_fdt(cookie);
	else
		status = B_BAD_VALUE;

	return status;
}


static status_t
init_device(device_node* node, void** device_cookie)
{
	CALLED();

	SdhciDevice* context = new(std::nothrow)SdhciDevice;
	if (context == NULL)
		return B_NO_MEMORY;
	context->fNode = node;
	*device_cookie = context;

	status_t status = B_OK;
	const char* bus;
	device_node* parent = gDeviceManager->get_parent_node(node);
	status = gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false);
	if (status != B_OK) {
		TRACE("Could not find required attribute device/bus\n");
		return status;
	}

	if (strcmp(bus, "pci") == 0)
		return init_device_pci(node, context);

	return B_OK;
}


static void
uninit_device(void* device_cookie)
{
	SdhciDevice* context = (SdhciDevice*)device_cookie;
	device_node* parent = gDeviceManager->get_parent_node(context->fNode);

	const char* bus;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false) != B_OK) {
		TRACE("Could not find required attribute device/bus\n");
	}

	if (strcmp(bus, "pci") == 0)
		uninit_device_pci(context, parent);

	gDeviceManager->put_node(parent);

	delete context;
}


static status_t
register_device(device_node* parent)
{
	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "SD Host Controller"}},
		{}
	};

	return gDeviceManager->register_node(parent, SDHCI_DEVICE_MODULE_NAME,
		attrs, NULL, NULL);
}


static float
supports_device(device_node* parent)
{
	const char* bus;

	// make sure parent is an ACPI, FDT or PCI SDHCI device node
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
		!= B_OK) {
		TRACE("Could not find required attribute device/bus\n");
		return -1;
	}

	if (strcmp(bus, "pci") == 0)
		return supports_device_pci(parent);
	else if (strcmp(bus, "acpi") == 0)
		return supports_device_acpi(parent);
	else if (strcmp(bus, "fdt") == 0)
		return supports_device_fdt(parent);

	return 0.0f;
}


module_dependency module_dependencies[] = {
	{ MMC_BUS_MODULE_NAME, (module_info**)&gMMCBusController},
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{}
};

status_t
set_clock(void* controller, uint32_t kilohertz)
{
	SdhciBus* bus = (SdhciBus*)controller;

	bus->SetClock(kilohertz, true);
	return B_OK;
}


status_t
execute_command(void* controller, uint8_t command, uint32_t argument,
	uint32_t* response)
{
	SdhciBus* bus = (SdhciBus*)controller;
	return bus->ExecuteCommand(command, argument, response);
}


status_t
do_io(void* controller, uint8_t command, IOOperation* operation,
	bool offsetAsSectors)
{
	SdhciBus* bus = (SdhciBus*)controller;
	return bus->DoIO(command, operation, offsetAsSectors);
}


void
set_scan_semaphore(void* controller, sem_id sem)
{
	SdhciBus* bus = (SdhciBus*)controller;
	return bus->SetScanSemaphore(sem);
}


void
set_bus_width(void* controller, int width)
{
	SdhciBus* bus = (SdhciBus*)controller;
	return bus->SetBusWidth(width);
}


void
set_card_type(void* controller, card_type type)
{
	SdhciBus* bus = (SdhciBus*)controller;
	bus->SetCardType(type);
}


void
terminate_bus(void* controller)
{
	SdhciBus* bus = (SdhciBus*)controller;
	bus->TerminateBus();
}


status_t
read_data(void* controller, uint8_t command, uint32_t argument, void* buffer,
	size_t length)
{
	SdhciBus* bus = (SdhciBus*)controller;
	return bus->ReadData(command, argument, buffer, length);
}


status_t
set_timing(void* controller, int timing, uint32_t flags)
{
	SdhciBus* bus = (SdhciBus*)controller;
	return bus->SetTiming(timing, flags);
}


status_t
transfer_io(void* controller, uint32_t argument, bool isWrite, void* buffer,
	uint32_t blockCount, uint32_t blockSize)
{
	SdhciBus* bus = (SdhciBus*)controller;
	return bus->TransferIO(argument, isWrite, buffer, blockCount, blockSize);
}


void
set_card_interrupt(void* controller, void (*handler)(void*), void* cookie)
{
	SdhciBus* bus = (SdhciBus*)controller;
	bus->SetCardInterrupt(handler, cookie);
}


// Root device that binds to the ACPI, FDT or PCI bus. It will register an mmc_bus_interface
// node for each SD slot in the device.
static driver_module_info sSDHCIDevice = {
	{
		SDHCI_DEVICE_MODULE_NAME,
		0,
		NULL
	},
	supports_device,
	register_device,
	init_device,
	uninit_device,
	register_child_devices,
	NULL,	// rescan
	NULL,	// device removed
};


module_info* modules[] = {
	(module_info* )&sSDHCIDevice,
	(module_info* )&gSDHCIPCIDeviceModule,
	(module_info* )&gSDHCIACPIDeviceModule,
	(module_info* )&gSDHCIFDTDeviceModule,
	NULL
};
