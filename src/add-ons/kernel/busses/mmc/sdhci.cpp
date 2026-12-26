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
#include <util/AutoLock.h>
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


SdhciBus::SdhciBus(struct registers* registers, uint8_t irq, bool poll,
	sdhci_controller controller)
	:
	fRegisters(registers),
	fCompletionLock(B_SPINLOCK_INITIALIZER),
	fCommandResult(0),
	fIrq(irq),
	fScanSemaphore(-1),
	fWorkerThread(0),
	fCardType(CARD_TYPE_UNKNOWN),
	fHs200Control(0),
	fLastTuning(0),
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
			fIrq = 0;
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
	const size_t dmaSize = B_PAGE_SIZE + MMC_MAX_TRANSFER_SIZE;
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
	fBounceBuffer = (uint8*)fDmaDescriptors + B_PAGE_SIZE;
	fBouncePhysical = entry.address + B_PAGE_SIZE;
	TRACE("DMA memory: descriptor table at %" B_PRIxPHYSADDR
		", bounce buffer at %" B_PRIxPHYSADDR "\n", fDmaDescriptorsPhysical,
		fBouncePhysical);

	// First of all, we have to make sure we are in a sane state. The easiest
	// way is to reset everything.
	Reset();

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
		"    Base clock frequency: %" PRIu8 " MHz\n"
		"    Timeout clock: %" B_PRIu32 " kHz\n",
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
		fRegisters->capabilities.TimeoutClockFrequency(controller));
	TRACE("Initial host control: %x\n", fRegisters->host_control.Bits());
	TRACE("Initial host control 2: %x\n", fRegisters->host_control_2);

	if (fRegisters->host_controller_version.specVersion > 3) {
		// TODO proper class for manipulating host_control_2
		fRegisters->host_control_2 &= ~(1<<12);
		TRACE("Host control 2 after disabling v4 DMA mode: %x\n", fRegisters->host_control_2);
	}

	// Turn on the power supply to the card, if there is a card inserted
	if (PowerOn()) {
		// Only reset soldered eMMC here, before enabling the card clock.
		if (controller == kBraswellEMMC) {
			fRegisters->power_control.ResetEMMC();
			TRACE_ALWAYS("Braswell eMMC: reset pulse, 1 MHz timeout clock\n");
		}
		fStatus = SetClock(400, false);
		if (fStatus != B_OK) {
			ERROR("cannot set initial 400 kHz clock: %s\n", strerror(fStatus));
			return;
		}
	}

	fRegisters->timeout_control.SetDivider(
		fRegisters->capabilities.TimeoutClockFrequency(controller), 500);

	// Finally, configure some useful interrupts
	EnableInterrupts(SDHCI_INT_CMD_CMP | SDHCI_INT_CARD_REM
		| SDHCI_INT_TRANS_CMP | SDHCI_INT_DATA_TIMEOUT | SDHCI_INT_COMMAND_TIMEOUT);

	// We want to see the other bits in the status register, but not have an
	// interrupt trigger on them (we get a "command complete" interrupt on
	// errors already)
	fRegisters->interrupt_status_enable |= SDHCI_INT_ERROR_MASK | SDHCI_INT_NORMAL_MASK;

	if (poll) {
		// Spawn a polling thread, as the interrupts won't currently work on ACPI.
		fWorkerThread = spawn_kernel_thread(_WorkerThread, "SD bus poller",
			B_NORMAL_PRIORITY, this);
		if (fWorkerThread < B_OK) {
			fStatus = fWorkerThread;
			return;
		}
		status_t status = resume_thread(fWorkerThread);
		// The destructor joins this worker even if it is still
		// suspended. Keep its ID until the join completes.
		if (status != B_OK)
			fStatus = status;
	}
}


SdhciBus::~SdhciBus()
{
	TerminateBus();

	// Stop the polling thread first: it reads the registers, which are
	// unmapped below. (This used to happen after unmapping them.)
	atomic_set(&fStatus, B_SHUTTING_DOWN);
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

// Preserve card events and the latched retuning request across command
// cleanup. Retuning has status enabled but does not signal an interrupt.
static const uint32 kClearableStatusBits = ~(uint32)(SDHCI_INT_CARD_INS
	| SDHCI_INT_CARD_REM | SDHCI_INT_CARD_STATUS | SDHCI_INT_RETUNING);

uint32
SdhciBus::_CommandResult()
{
	InterruptsSpinLocker locker(fCompletionLock);
	return fCommandResult;
}


// #pragma mark -
/*
PartA2, SD Host Controller Simplified Specification, Version 4.20
§3.7.1.1 The sequence to issue an SD Command
*/
status_t
SdhciBus::ExecuteCommand(uint8_t command, uint32_t argument, uint32_t* response)
{
	TRACE("ExecuteCommand(%d, %x)\n", command, argument);

	// The data thread can see transfer complete in the registers before
	// the interrupt handler acknowledges it. Finish that acknowledgement
	// before reusing the result and issuing another command.
	{
		InterruptsSpinLocker locker(fCompletionLock);
		fCommandResult = 0;
	}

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

	if (replyType == Command::kR1bType || dataCommand)
		fRegisters->transfer_mode = transferMode;

	fRegisters->command.SendCommand(command, replyType);

	// Wait for command response to be available ("command complete" interrupt)
	TRACE("Wait for command complete...");
	int rounds = 0;
	uint32 commandStatus;
	do {
		status_t result = waiter.Wait(B_RELATIVE_TIMEOUT, 1000000);
		if (result == B_TIMED_OUT) {
			TRACE("Command complete interrupt did not trigger for a while, status %x\n",
				fRegisters->interrupt_status);
			if (++rounds >= 5 && _CommandResult() == 0) {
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
		commandStatus = _CommandResult();
		TRACE("Command status: %x\n", commandStatus);
		TRACE("real status = %x command line busy: %d\n",
			fRegisters->interrupt_status,
			fRegisters->present_state.CommandInhibit());
	} while (commandStatus == 0);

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
	if (!dataCommand && (commandStatus & SDHCI_INT_ERROR) != 0
		&& (commandStatus & SDHCI_INT_CMD_CMP) != 0
		&& (commandStatus & kCommandErrorBits) == 0) {
		static int32 sStaleLogCount = 0;
		if (atomic_add(&sStaleLogCount, 1) < 20) {
			ERROR("command %d: ignoring stale data error %08" B_PRIx32 "\n",
				command, commandStatus);
		}
		fRegisters->interrupt_status = commandStatus & kClearableStatusBits;
		fRegisters->software_reset.ResetDataLine();
		InterruptsSpinLocker locker(fCompletionLock);
		fCommandResult &= ~(SDHCI_INT_ERROR | kDataErrorBits);
		commandStatus = fCommandResult;
	}

	if (commandStatus & SDHCI_INT_ERROR) {
		// TODO is it a good idea to clear interrupts here from outside the interrupt handler?
		// Write-1-to-clear register: write only the bits to acknowledge. A
		// read-modify-write ("|=") would also clear bits that arrived in the
		// meantime, without anybody having seen them.
		fRegisters->interrupt_status = commandStatus & kClearableStatusBits;
		if (commandStatus & SDHCI_INT_COMMAND_TIMEOUT) {
			ERROR("Command execution timed out\n");
			// At this point, the "command inhibit" bit is not set yet, it will be set only after
			// another command is sent while the controller is in the timeout state.
			// But resetting the controller state pre-emptively will allow to send another command.
			//
			// Clear the data line at the same time if it is busy
			fRegisters->software_reset.ResetCommandAndDataLines();
			return B_TIMED_OUT;
		}
		if (commandStatus & SDHCI_INT_COMMAND_CRC) {
			ERROR("CRC error\n");
			return B_BAD_VALUE;
		}
		ERROR("Command execution failed %x\n", commandStatus);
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
			&& (_CommandResult() & SDHCI_INT_TRANSFER_MASK) == 0) {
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


void
SdhciBus::Reset()
{
	if (!fRegisters->software_reset.ResetAll())
		ERROR("SdhciBus::Reset: SoftwareReset timeout\n");
}


status_t
SdhciBus::SetClock(uint32 kilohertz, bool allowAuto)
{
	if (kilohertz == 0)
		return B_BAD_VALUE;

	// Preset values only choose the divider: the clock must already be
	// running. It is not when the slot was empty at startup and a card was
	// inserted later, so set it explicitly then.
	if (allowAuto && (fRegisters->host_controller_version.specVersion > 2)
		&& fRegisters->clock_control.SDEnabled()) {
		TRACE("Ignoring set_clock, controller support presets\n");
		fRegisters->host_control_2 |= (1<<15);
		TRACE("Host control 2 after enabling preset mode: %x\n", fRegisters->host_control_2);
		return B_OK;
	}

	const uint32 baseClock = fRegisters->capabilities.BaseClockFrequency();
	if (baseClock == 0)
		return B_BAD_DATA;

	// Try to get as close to the requested frequency as possible, but not
	// faster: round the divider up. (It used to be rounded down, which went
	// unnoticed for 400kHz and 25MHz, which divide the usual base clocks
	// exactly, but made a 52MHz request run at 100MHz on a 200MHz base.)
	uint32 divider = (baseClock * 1000 - 1) / kilohertz + 1;

	if (fRegisters->host_controller_version.specVersion <= 1) {
		// Old controller only support power of two dividers up to 256,
		// round to next power of two up to 256
		if (divider > 256)
			divider = 256;

		divider--;
		divider |= divider >> 1;
		divider |= divider >> 2;
		divider |= divider >> 4;
		divider++;
	} else if (divider > 2046) {
		// The ten-bit register stores half the requested divider.
		return B_BAD_VALUE;
	}

	// Reject invalid rates before stopping a working card clock.
	fRegisters->clock_control.DisableSD();
	const uint32 actualDivider
		= fRegisters->clock_control.SetDivider(static_cast<uint16>(divider));
	(void)actualDivider;

	// Log the value after possible rounding by SetDivider (only even values
	// are allowed).
	TRACE("SDCLK frequency: requested %" B_PRIu32 "kHz, effective %" B_PRIu32
		"MHz / %" B_PRIu32 " = %" B_PRIu32 "kHz\n", kilohertz, baseClock,
		actualDivider, baseClock * 1000 / actualDivider);

	// We have set the divider, now we can enable the internal clock.
	fRegisters->clock_control.EnableInternal();

	if (!fRegisters->clock_control.WaitStable())
		return B_TIMED_OUT;

	fRegisters->clock_control.EnablePLL();
	if (!fRegisters->clock_control.WaitStable())
		return B_TIMED_OUT;

	// Finally, route the clock to the SD card.
	fRegisters->clock_control.EnableSD();
	return B_OK;
}


// #pragma mark - data transfers


static const uint32 kBlockSize = 512;

// Long enough for 512KB on a single data line at 25MHz (about 170ms), with a
// large margin for slow devices and writes.
static const bigtime_t kTransferTimeout = 5000000;

// The self test only moves 1KB. A short timeout keeps the boot fast when a
// transfer method does not work at all.
static const bigtime_t kSelfTestTimeout = 300000;

// R1 can also report errors from a previous command.
static const uint32 kCardStatusErrorBits = (1u << 31) | (1 << 30) | (1 << 29)
	| (1 << 28) | (1 << 27) | (1 << 26) | (1 << 24) | (1 << 23) | (1 << 22)
	| (1 << 21) | (1 << 20) | (1 << 19) | (1 << 7);

static const char* const kDataModeNames[] = { "adma2", "sdma", "pio" };
static const char* const kStopModeNames[] = { "cmd23", "auto_cmd12", "single" };


/*!	Slot type 1 in the capabilities: a device soldered to the board, such as
	an eMMC. It is always there, card detection means nothing for it.
*/
bool
SdhciBus::_IsEmbeddedSlot()
{
	return fRegisters->capabilities.SlotType() == 1;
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
		if (status != B_OK)
			ERROR("abort: CMD12 failed: %s\n", strerror(status));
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


/*!	Runs one data command and its data phase.
	\a physical is used for DMA. For PIO, the data is copied from/to \a buffer
	if it is not NULL (kernel address), and from/to \a physical otherwise.
*/
status_t
SdhciBus::_TransferChunk(uint8 command, uint32 argument, uint32 blockCount,
	uint32 blockSize, bool isWrite, int dataMode, int stopMode,
	phys_addr_t physical, uint8* buffer, bigtime_t timeout)
{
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
			phys_addr_t address = physical;
			size_t remaining = length;
			while (remaining > 0) {
				if (count >= maxDescriptors)
					return B_BAD_VALUE;
				size_t chunk = std::min(remaining, kAdma2MaxTransferLength);
				adma2_descriptor& descriptor = fDmaDescriptors[count++];
				descriptor.attributes = kAdma2Valid | kAdma2ActTran;
				descriptor.length = chunk;
				descriptor.address = (uint32)address;
				address += chunk;
				remaining -= chunk;
			}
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
		const uint32 bufferEnableBit = isWrite ? (1 << 10) : (1 << 11);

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
				uint32 recorded = _CommandResult();
				intStatus = live | (recorded & kDataErrorBits);
				if ((intStatus & kDataErrorBits) != 0) {
					status = B_IO_ERROR;
					break;
				}
				if ((live & readyBit) != 0
					|| (fRegisters->present_state.Bits() & bufferEnableBit) != 0)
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
			uint32 recorded = _CommandResult();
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
				uint32 again = fRegisters->interrupt_status | _CommandResult();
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
			if (((fRegisters->interrupt_status | _CommandResult())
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
	return B_OK;
}


// An abort can leave ILLEGAL_COMMAND from CMD12 in the next R1. Read
// the status and retry CMD23 once if the card is ready. Never start a
// multiple block transfer without an accepted count in this stop mode.
status_t
SdhciBus::_SetBlockCount(uint32 blockCount)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		uint32 response = 0;
		if (attempt != 0) {
			if (fSelectedRca == 0)
				return B_IO_ERROR;

			status_t status = ExecuteCommand(SEND_STATUS,
				(uint32)fSelectedRca << 16, &response);
			if (status != B_OK)
				return status;

			const uint32 kStateTransfer = 4;
			const uint32 kReadyForData = 1 << 8;
			if (((response >> 9) & 0xf) != kStateTransfer
				|| (response & kReadyForData) == 0) {
				_LogCardStatus("after CMD23", response);
				return B_IO_ERROR;
			}
		}

		// Only set the count. Bit 31 would request a reliable write.
		status_t status = ExecuteCommand(SET_BLOCK_COUNT, blockCount & 0xffff,
			&response);
		if (status != B_OK) {
			ERROR("CMD23 (set block count %" B_PRIu32 ") failed: %s\n",
				blockCount, strerror(status));
			return status;
		}
		if ((response & kCardStatusErrorBits) == 0)
			return B_OK;
		_LogCardStatus("in response to CMD23", response);
	}
	return B_IO_ERROR;
}


status_t
SdhciBus::_TransferBlocks(bool isWrite, uint32 argument, uint32 argumentStep,
	uint32 blockCount, int dataMode, int stopMode, phys_addr_t physical,
	uint8* buffer, bigtime_t timeout)
{
	// Check before CMD23, never between it and the matching data command.
	status_t tuning = _CheckTuning();
	if (tuning != B_OK)
		return tuning;

	if (stopMode == kStopModeSingle) {
		uint8 command = isWrite ? SD_WRITE_SINGLE_BLOCK : SD_READ_SINGLE_BLOCK;
		for (uint32 i = 0; i < blockCount; i++) {
			if (i != 0) {
				tuning = _CheckTuning();
				if (tuning != B_OK)
					return tuning;
			}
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
		status_t status = _SetBlockCount(blockCount);
		if (status != B_OK)
			return status;
	}

	uint8 command = isWrite ? SD_WRITE_MULTIPLE_BLOCKS : SD_READ_MULTIPLE_BLOCKS;
	return _TransferChunk(command, argument, blockCount, kBlockSize, isWrite,
		dataMode, stopMode, physical, buffer, timeout);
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
	while ((fRegisters->present_state.Bits() & (1 << 11)) != 0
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
		fRegisters->host_controller_version.specVersion,
		canSdma ? "yes" : "no", canAdma ? "yes" : "no",
		fRegisters->capabilities.HighSpeed() ? "yes" : "no",
		fRegisters->capabilities.DDR50Support() ? "yes" : "no",
		fRegisters->capabilities.SDR104Support() ? "yes" : "no",
		fRegisters->capabilities.IntelHS400Support() ? "yes" : "no",
		fRegisters->capabilities.BaseClockFrequency(), fCardType,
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
		fRegisters->transfer_mode = (uint16)TransferMode::kRead;

		// While tuning, the controller does not report "command complete":
		// the buffer read ready status is the only sign that the device
		// answered. So the command is sent directly here, and not through
		// ExecuteCommand(), which waits for command complete (that is what
		// made the first version of this give up after 5s, although the
		// tuning block had arrived).
		fRegisters->command.SendCommand(MMC_SEND_TUNING_BLOCK,
			Command::kR1Type | Command::kDataPresent);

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


// Host Control 2 contains the timing mode, signaling voltage and CMD21
// state. Save the mode actually requested by SetTiming() for readback.
static const uint16 kModeAndVoltage = 0xf;
static const uint16 kTuningActive = 1 << 6;
static const uint16 kTunedClock = 1 << 7;


bool
SdhciBus::_TuningModeValid(uint16 control)
{
	// A change of voltage, timing or clock state needs renegotiation
	// with the card. Sending CMD21 in the wrong mode is unsafe.
	return _IsCardPresent()
		&& (control & (kModeAndVoltage | kTuningActive)) == fHs200Control
		&& (fRegisters->host_control.Bits() & HostControl::kHighSpeed) != 0
		&& (fRegisters->clock_control.Bits() & 7) == 7;
}


status_t
SdhciBus::_CheckTuning()
{
	if (fHs200Control == 0)
		return B_OK;

	uint16 control = fRegisters->host_control_2;
	if (!_TuningModeValid(control))
		return B_IO_ERROR;

	// SDHCI timer counts are powers of two in seconds. A count of zero
	// disables the timer, but the host can still request a new sample.
	uint8 count = fRegisters->capabilities.RetuningTimerCount();
	bool expired = count != 0 && system_time() - fLastTuning
		>= (bigtime_t(1) << (count - 1)) * 1000000;
	if (fLastTuning != 0 && !expired && (control & kTunedClock) != 0
		&& (fRegisters->interrupt_status & SDHCI_INT_RETUNING) == 0) {
		return B_OK;
	}

	// Retry the sample, never the data command. Acknowledge only the old
	// request so one arriving during a successful CMD21 stays latched
	// for the next transfer.
	fLastTuning = 0;
	const int kMaxAttempts = 3;
	for (int attempt = 0; attempt < kMaxAttempts; attempt++) {
		fRegisters->interrupt_status = SDHCI_INT_RETUNING;
		status_t status = _ExecuteTuning();
		control = fRegisters->host_control_2;
		if (!_TuningModeValid(control))
			return B_IO_ERROR;
		if (status == B_OK && (control & kTunedClock) != 0) {
			fLastTuning = system_time();
			return B_OK;
		}
	}
	return B_IO_ERROR;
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
	fRegisters->host_control_2 = hostControl2;

	fRegisters->host_control.SetHighSpeed(highSpeed);

	// Also starts the clock to the card again
	status_t clockStatus = SetClock(kilohertz, false);
	if (clockStatus != B_OK)
		return clockStatus;

	const bool signaling18 = (flags & MMC_TIMING_SIGNALING_1V8) != 0;
#ifdef TRACE_SDHCI
	const int baseClock = fRegisters->capabilities.BaseClockFrequency();
	const int divider = (baseClock * 1000 + kilohertz - 1) / kilohertz;
	const int effective = baseClock * 1000
		/ (divider <= 1 ? 1 : (divider + 1) / 2 * 2);
	TRACE("timing %s%s: clock about %d kHz, host control %02x, host "
		"control 2 %04x\n", name, signaling18 ? " (1.8V signaling)" : "",
		effective, fRegisters->host_control.Bits(),
		fRegisters->host_control_2);
#endif

	fHs200Control = 0;
	if (timing == MMC_TIMING_HS200) {
		fHs200Control = hostControl2 & kModeAndVoltage;
		fLastTuning = 0;
		status_t status = _CheckTuning();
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


static bool
sdhci_valid_io_range(off_t offset, generic_size_t length, bool offsetAsSectors)
{
	if (offset < 0 || offset % kBlockSize != 0 || length % kBlockSize != 0)
		return false;

	// The command argument is a 32-bit byte or sector index. Check the
	// available space before adding the length so a wrapped end cannot
	// turn an out-of-range transfer into one at the start of the card.
	const uint64 unit = offsetAsSectors ? kBlockSize : 1;
	const uint64 limit = (uint64(1) << 32) * unit;
	uint64 start = static_cast<uint64>(offset);
	return start <= limit && length <= limit - start;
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

	if (!sdhci_valid_io_range(offset, length, offsetAsSectors))
		return B_BAD_VALUE;

	_SelectTransferMode();

	const generic_io_vec* vecs = operation->Vecs();
	generic_size_t vecOffset = 0;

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
	if (type != fCardType || type == CARD_TYPE_UNKNOWN)
		fHs200Control = 0;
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
	
	uint32 intmask;
	uint32 completed;
	{
		// The poller runs with interrupts enabled. Don't hold this lock
		// across card callbacks or notifications.
		InterruptsSpinLocker locker(fCompletionLock);
		intmask = fRegisters->interrupt_status;
		if (intmask == 0 || intmask == 0xffffffff
			|| intmask == SDHCI_INT_RETUNING) {
			return B_UNHANDLED_INTERRUPT;
		}

		// The controller can report both completions together. Waking
		// the caller between two write-one-to-clear accesses lets our
		// second write clear the next transfer's completion instead.
		completed = intmask & (SDHCI_INT_CMD_MASK | SDHCI_INT_TRANSFER_MASK);
		if (completed != 0) {
			fCommandResult |= intmask;
			fRegisters->interrupt_status = completed;
		}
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

	if (completed != 0) {
		fInterruptNotifier.NotifyAll();
		TRACE("Acknowledged completion bits %x\n", completed);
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
	while (atomic_get(&bus->fStatus) != B_SHUTTING_DOWN) {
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
	if (context->fPCI)
		return register_child_devices_pci(cookie);
	return register_child_devices_acpi(cookie);
}


static status_t
init_device(device_node* node, void** device_cookie)
{
	device_node* parent = gDeviceManager->get_parent_node(node);
	if (parent == NULL)
		return B_NO_INIT;

	const char* bus;
	status_t status = gDeviceManager->get_attr_string(parent, B_DEVICE_BUS,
		&bus, false);
	bool isPCI = status == B_OK && strcmp(bus, "pci") == 0;
	if (status == B_OK && !isPCI && strcmp(bus, "acpi") != 0)
		status = B_BAD_VALUE;
	gDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;

	SdhciDevice* context = new(std::nothrow) SdhciDevice;
	if (context == NULL)
		return B_NO_MEMORY;
	context->fNode = node;
	context->fPCI = isPCI;
	context->fRestoreRicohMode = false;
	if (isPCI) {
		status = init_device_pci(node, context);
		if (status != B_OK) {
			delete context;
			return status;
		}
	}
	*device_cookie = context;
	return B_OK;
}


static void
uninit_device(void* device_cookie)
{
	SdhciDevice* context = (SdhciDevice*)device_cookie;
	if (context->fRestoreRicohMode) {
		device_node* parent = gDeviceManager->get_parent_node(context->fNode);
		if (parent != NULL) {
			uninit_device_pci(context, parent);
			gDeviceManager->put_node(parent);
		}
	}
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

	// make sure parent is either an ACPI or PCI SDHCI device node
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
		!= B_OK) {
		TRACE("Could not find required attribute device/bus\n");
		return -1;
	}

	if (strcmp(bus, "pci") == 0)
		return supports_device_pci(parent);
	else if (strcmp(bus, "acpi") == 0)
		return supports_device_acpi(parent);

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

	return bus->SetClock(kilohertz, true);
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


// Root device that binds to the ACPI or PCI bus. It will register an mmc_bus_interface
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
	NULL
};
