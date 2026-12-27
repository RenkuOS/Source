/*
 * Copyright 2026, Jason K. Firth <jkfirth@gmail.com>
 * Copyright (c) TerraSound contributors
 * Copyright 2020, Jérôme Duval, jerome.duval@gmail.com.
 * Distributed under the terms of the MIT License.
 */


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ACPI.h>
#include <ByteOrder.h>
#include <bus/PCI.h>

#include <AutoDeleter.h>
#include <driver_settings.h>
#include <util/AutoLock.h>


#include <cpu.h>

#include "pch_i2c.h"


device_manager_info* gDeviceManager;
i2c_for_controller_interface* gI2c;
acpi_module_info* gACPI;
static int32 sACPIUsers;
	// front-ends that hold the ACPI module, see pch_i2c_acpi_std_ops()
static pci_module_info* sPCI;
static int32 sFaultInjected;
	// the fault injection fires once per boot, on whichever bus comes first


//	#pragma mark - P-Unit semaphore (Intel Bay Trail)


// The SoC message bus, reached through the configuration space of the host
// bridge (Atom Z36xxx/Z37xxx datasheet volume 2, 329518, "MCR Description":
// MCR D0h, MDR D4h, MCRX D8h, typically opcode 10h to read and 11h to
// write). The P-Unit is port 04h.
#define MBI_MCR					0xd0
#define MBI_MDR					0xd4
#define MBI_MCRX				0xd8
#define MBI_REG_READ			0x10
#define MBI_REG_WRITE			0x11
#define MBI_UNIT_PUNIT			0x04

// The semaphore that arbitrates the PMIC bus between the host and the
// P-Unit. Bit 0 reads back as "owned by the host", writing bit 1 requests it.
#define PUNIT_SEMAPHORE			0x07
#define PUNIT_SEMAPHORE_OWNED	(1 << 0)
#define PUNIT_SEMAPHORE_REQUEST	(1 << 1)
#define PUNIT_SEMAPHORE_TIMEOUT	500000

static spinlock sMessageBusLock = B_SPINLOCK_INITIALIZER;


static uint32
mbi_command(uint8 opcode, uint8 unit, uint32 offset)
{
	return ((uint32)opcode << 24) | ((uint32)unit << 16)
		| ((offset & 0xff) << 8) | 0xf0;
}


static uint32
mbi_read(uint8 unit, uint32 offset)
{
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sMessageBusLock);
	sPCI->write_pci_config(0, 0, 0, MBI_MCRX, 4, offset & 0xffffff00);
	sPCI->write_pci_config(0, 0, 0, MBI_MCR, 4,
		mbi_command(MBI_REG_READ, unit, offset));
	uint32 value = sPCI->read_pci_config(0, 0, 0, MBI_MDR, 4);
	release_spinlock(&sMessageBusLock);
	restore_interrupts(state);
	return value;
}


static void
mbi_write(uint8 unit, uint32 offset, uint32 value)
{
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sMessageBusLock);
	sPCI->write_pci_config(0, 0, 0, MBI_MDR, 4, value);
	sPCI->write_pci_config(0, 0, 0, MBI_MCRX, 4, offset & 0xffffff00);
	sPCI->write_pci_config(0, 0, 0, MBI_MCR, 4,
		mbi_command(MBI_REG_WRITE, unit, offset));
	release_spinlock(&sMessageBusLock);
	restore_interrupts(state);
}


static void
release_punit_semaphore()
{
	uint32 value = mbi_read(MBI_UNIT_PUNIT, PUNIT_SEMAPHORE);
	mbi_write(MBI_UNIT_PUNIT, PUNIT_SEMAPHORE,
		value & ~(uint32)PUNIT_SEMAPHORE_OWNED);
	cpu_unblock_deep_idle();
}


static status_t
acquire_punit_semaphore()
{
	if (sPCI == NULL)
		return B_NO_INIT;

	// The P-Unit needs this bus to enter C6 and C7; a CPU entering them
	// while the host owns the semaphore hangs the SoC.
	cpu_block_deep_idle();

	mbi_write(MBI_UNIT_PUNIT, PUNIT_SEMAPHORE, PUNIT_SEMAPHORE_REQUEST);

	bigtime_t timeout = system_time() + PUNIT_SEMAPHORE_TIMEOUT;
	while (true) {
		if ((mbi_read(MBI_UNIT_PUNIT, PUNIT_SEMAPHORE)
				& PUNIT_SEMAPHORE_OWNED) != 0) {
			return B_OK;
		}
		if (system_time() > timeout)
			break;
		snooze(1000);
	}

	ERROR("PMIC bus: timed out waiting for the P-Unit semaphore\n");
	release_punit_semaphore();
	return B_TIMED_OUT;
}


/*!	Enables or disables the controller and waits until it has done so.
	A disable only completes once the controller has finished the byte on the
	bus and sent a STOP, so it fails while the bus does not move.
*/
static status_t
set_enabled(pch_i2c_sim_info* bus, bool enable)
{
	uint32 status = enable ? 1 : 0;
	for (int tries = 100; tries >= 0; tries--) {
		write32(bus->registers + PCH_IC_ENABLE, status);
		if ((read32(bus->registers + PCH_IC_ENABLE_STATUS) & 1) == status)
			return B_OK;
		snooze(25);
	}

	return B_TIMED_OUT;
}


// Acknowledge registers clear the evidence. Latch any data loss before
// servicing STOP, including when both events arrive on the same IRQ.
static const uint32 kTransferErrors = PCH_IC_INTR_STAT_TX_ABRT
	| PCH_IC_INTR_STAT_TX_OVER | PCH_IC_INTR_STAT_RX_OVER
	| PCH_IC_INTR_STAT_RX_UNDER;


// The caller holds intr_mask_lock. The handler already owns it while
// acknowledging interrupts, and cleanup holds it through the raw status
// read. Never rearm a failed transfer. TX_EMPTY stays masked throughout.
static void
set_interrupt_mask(pch_i2c_sim_info* bus, uint32 mask)
{
	if (mask == 0 || atomic_get(&bus->error) == B_OK)
		write32(bus->registers + PCH_IC_INTR_MASK, mask);
}


static int32
pch_i2c_interrupt_handler(void* cookie)
{
	pch_i2c_sim_info* bus = static_cast<pch_i2c_sim_info*>(cookie);

	// A timeout can race an interrupt on another CPU. The transfer owner
	// masks and drains this handler before releasing the controller.
	InterruptsSpinLocker locker(bus->intr_mask_lock);
	int32 handled = B_HANDLED_INTERRUPT;

	// Check if this interrupt is ours
	uint32 enable = read32(bus->registers + PCH_IC_ENABLE);
	if (enable == 0)
		return B_UNHANDLED_INTERRUPT;

	// The IC_CLR_* registers are cleared by reading them (DesignWare
	// databook); a write does nothing and leaves the interrupt pending.
	uint32 status = read32(bus->registers + PCH_IC_INTR_STAT);
	if (status == 0)
		return B_UNHANDLED_INTERRUPT;
	if ((status & PCH_IC_INTR_STAT_TX_ABRT) != 0) {
		// read the source before clearing the abort clears it too
		bus->abort_source = read32(bus->registers + PCH_IC_TX_ABRT_SOURCE);
	}
	if ((status & kTransferErrors) != 0)
		atomic_set(&bus->error, B_IO_ERROR);
	if ((status & PCH_IC_INTR_STAT_RX_UNDER) != 0)
		read32(bus->registers + PCH_IC_CLR_RX_UNDER);
	if ((status & PCH_IC_INTR_STAT_RX_OVER) != 0)
		read32(bus->registers + PCH_IC_CLR_RX_OVER);
	if ((status & PCH_IC_INTR_STAT_TX_OVER) != 0)
		read32(bus->registers + PCH_IC_CLR_TX_OVER);
	if ((status & PCH_IC_INTR_STAT_RD_REQ) != 0)
		read32(bus->registers + PCH_IC_CLR_RD_REQ);
	if ((status & PCH_IC_INTR_STAT_TX_ABRT) != 0)
		read32(bus->registers + PCH_IC_CLR_TX_ABRT);
	if ((status & PCH_IC_INTR_STAT_RX_DONE) != 0)
		read32(bus->registers + PCH_IC_CLR_RX_DONE);
	if ((status & PCH_IC_INTR_STAT_ACTIVITY) != 0)
		read32(bus->registers + PCH_IC_CLR_ACTIVITY);
	if ((status & PCH_IC_INTR_STAT_STOP_DET) != 0)
		read32(bus->registers + PCH_IC_CLR_STOP_DET);
	if ((status & PCH_IC_INTR_STAT_START_DET) != 0)
		read32(bus->registers + PCH_IC_CLR_START_DET);
	if ((status & PCH_IC_INTR_STAT_GEN_CALL) != 0)
		read32(bus->registers + PCH_IC_CLR_GEN_CALL);

	TRACE("pch_i2c_interrupt_handler %" B_PRIx32 "\n", status);

	if ((status & ~PCH_IC_INTR_STAT_ACTIVITY) == 0)
		return handled;
	if ((status & kTransferErrors) != 0) {
		// Mask the source before waking the owner for recovery.
		set_interrupt_mask(bus, 0);
		bus->wait_read.NotifyAll();
		bus->wait_busy.NotifyAll();
	} else if ((status & PCH_IC_INTR_STAT_RX_FULL) != 0) {
		// RX_FULL is a level: it stays up until the waiter reads the FIFO,
		// and reading IC_CLR_INTR does not clear it. Mask it, or it fires
		// again at once and the CPU taking the interrupt does nothing else;
		// if that CPU is the one that would read the FIFO (all I/O
		// interrupts go to CPU 0 on riscv64), the system hangs. The reader
		// unmasks it again before each wait.
		set_interrupt_mask(bus, kTransferErrors);
		bus->wait_read.NotifyAll();
	}
	if ((status & PCH_IC_INTR_STAT_STOP_DET) != 0) {
		atomic_set(&bus->stopped, 1);
		bus->wait_busy.NotifyAll();
	}

	return handled;
}


//	#pragma mark -


static void
set_sim(i2c_bus_cookie cookie, i2c_bus sim)
{
	CALLED();
	pch_i2c_sim_info* bus = (pch_i2c_sim_info*)cookie;
	bus->sim = sim;
}


/*!	Programs the timing, FIFO thresholds and mode of the controller, and
	leaves it disabled with all interrupts masked. Used at attach and after
	the controller was reset.
*/
static status_t
program_controller(pch_i2c_sim_info* bus)
{
	status_t status = set_enabled(bus, false);
	if (status != B_OK)
		return status;

	write32(bus->registers + PCH_IC_SS_SCL_HCNT, bus->ss_hcnt);
	write32(bus->registers + PCH_IC_SS_SCL_LCNT, bus->ss_lcnt);
	write32(bus->registers + PCH_IC_FS_SCL_HCNT, bus->fs_hcnt);
	write32(bus->registers + PCH_IC_FS_SCL_LCNT, bus->fs_lcnt);
	if (bus->hs_hcnt > 0)
		write32(bus->registers + PCH_IC_HS_SCL_HCNT, bus->hs_hcnt);
	if (bus->hs_lcnt > 0)
		write32(bus->registers + PCH_IC_HS_SCL_LCNT, bus->hs_lcnt);
	{
		uint32 reg = read32(bus->registers + PCH_IC_COMP_VERSION);
		if (reg >= PCH_IC_COMP_VERSION_MIN)
			write32(bus->registers + PCH_IC_SDA_HOLD, bus->sda_hold_time);
	}

	{
		bus->tx_fifo_depth = 32;
		bus->rx_fifo_depth = 32;
		uint32 reg = read32(bus->registers + PCH_IC_COMP_PARAM1);
		uint32 rx_fifo_depth = PCH_IC_COMP_PARAM1_RX(reg);
		uint32 tx_fifo_depth = PCH_IC_COMP_PARAM1_TX(reg);
		if (rx_fifo_depth > 1 && rx_fifo_depth < bus->rx_fifo_depth)
			bus->rx_fifo_depth = rx_fifo_depth;
		if (tx_fifo_depth > 1 && tx_fifo_depth < bus->tx_fifo_depth)
			bus->tx_fifo_depth = tx_fifo_depth;
		write32(bus->registers + PCH_IC_RX_TL, 0);
		write32(bus->registers + PCH_IC_TX_TL, bus->tx_fifo_depth / 2);
	}

	bus->masterConfig = PCH_IC_CON_MASTER | PCH_IC_CON_SLAVE_DISABLE |
	    PCH_IC_CON_RESTART_EN | PCH_IC_CON_SPEED_FAST;
	write32(bus->registers + PCH_IC_CON, bus->masterConfig);

	{
		InterruptsSpinLocker locker(bus->intr_mask_lock);
		set_interrupt_mask(bus, 0);
	}
	read32(bus->registers + PCH_IC_CLR_INTR);
	return B_OK;
}


/*!	Resets the controller through the RESETS register of the LPSS private
	space, as at attach, and programs it again. The reset ends whatever state
	the controller is stuck in, but it cannot free a line that the target
	holds low.
*/
static status_t
reset_controller(pch_i2c_sim_info* bus)
{
	if (bus->version < PCH_SKYLAKE)
		return B_NOT_SUPPORTED;

	write32(bus->registers + PCH_SUP_RESETS, 0);
	write32(bus->registers + PCH_SUP_RESETS,
		PCH_SUP_RESETS_FUNC | PCH_SUP_RESETS_IDMA);

	// the controller's registers read as 0 until it is out of reset
	for (int tries = 100; tries > 0; tries--) {
		if (read32(bus->registers + PCH_IC_COMP_TYPE)
				== PCH_IC_COMP_TYPE_VALUE) {
			return program_controller(bus);
		}
		snooze(10);
	}

	return B_TIMED_OUT;
}


/*!	Ends a transfer that was left unfinished, so the next one can start.

	When a read times out, the read commands that are still queued never get
	a STOP. The controller then holds SCL low and waits for more commands
	(MST_ON_HOLD), and IC_STATUS keeps reporting activity. Every later transfer
	sees the activity and gives up with B_BUSY, so a device on this bus stops
	working until reboot. Abort the transfer (the controller sends a STOP and
	flushes the TX FIFO), drop the bytes left in the receive FIFO, then
	disable the controller. The controller ignores ABORT unless ENABLE is set
	with it, and ENABLE is already clear when an earlier disable did not
	complete, so set it again first, as Linux's __i2c_dw_disable() and
	FreeBSD's ig4iic_xfer_abort() do.

	If the controller still does not disable, or still reports activity, it
	is reset and programmed again, as FreeBSD's ig4iic_transfer() does when
	an abort fails.

	Returns B_OK if the controller is idle and disabled afterwards. Logs the
	escalation to a reset only if \a verbose is set.
*/
static status_t
recover_controller(pch_i2c_sim_info* bus, bool verbose)
{
	{
		InterruptsSpinLocker locker(bus->intr_mask_lock);
		set_interrupt_mask(bus, 0);
	}

	if ((read32(bus->registers + PCH_IC_ENABLE_STATUS)
			& PCH_IC_ENABLE_ENABLE) != 0
		|| (read32(bus->registers + PCH_IC_STATUS)
			& PCH_IC_STATUS_ACTIVITY) != 0) {
		if ((read32(bus->registers + PCH_IC_ENABLE)
				& PCH_IC_ENABLE_ENABLE) == 0) {
			// give the controller ten SCL periods at 100 kHz to see it
			write32(bus->registers + PCH_IC_ENABLE, PCH_IC_ENABLE_ENABLE);
			snooze(100);
		}
		write32(bus->registers + PCH_IC_ENABLE,
			PCH_IC_ENABLE_ENABLE | PCH_IC_ENABLE_ABORT);
		for (int tries = 100; tries > 0; tries--) {
			if ((read32(bus->registers + PCH_IC_ENABLE)
					& PCH_IC_ENABLE_ABORT) == 0
				|| (read32(bus->registers + PCH_IC_RAW_INTR_STAT)
					& PCH_IC_INTR_STAT_TX_ABRT) != 0) {
				break;
			}
			snooze(100);
		}
	}

	for (int tries = 64; tries > 0
			&& read32(bus->registers + PCH_IC_RXFLR) > 0; tries--) {
		read32(bus->registers + PCH_IC_DATA_CMD);
	}

	status_t status = set_enabled(bus, false);
	read32(bus->registers + PCH_IC_CLR_INTR);
	if (status == B_OK && (read32(bus->registers + PCH_IC_STATUS)
			& PCH_IC_STATUS_ACTIVITY) == 0) {
		// program it again, in case whatever stopped it also reset it
		return program_controller(bus);
	}

	if (verbose) {
		ERROR("recover: controller %s, status %08" B_PRIx32 ", raw intr stat "
			"%08" B_PRIx32 ", resetting it\n",
			status == B_OK ? "still active" : "does not disable",
			read32(bus->registers + PCH_IC_STATUS),
			read32(bus->registers + PCH_IC_RAW_INTR_STAT));
	}

	status = reset_controller(bus);
	uint32 controllerStatus = read32(bus->registers + PCH_IC_STATUS);
	uint32 enableStatus = read32(bus->registers + PCH_IC_ENABLE_STATUS);
	if (verbose) {
		ERROR("recover: reset %s, status %08" B_PRIx32 ", enable status %08"
			B_PRIx32 "\n", strerror(status), controllerStatus, enableStatus);
	}
	if (status != B_OK)
		return status;
	if ((controllerStatus & PCH_IC_STATUS_ACTIVITY) != 0
		|| (enableStatus & PCH_IC_ENABLE_ENABLE) != 0) {
		return B_BUSY;
	}
	return B_OK;
}


//	#pragma mark - failed bus


// How long a failed bus refuses transfers before the next recovery attempt,
// at first and at most. The interval doubles after each failed attempt.
static const bigtime_t kFirstRetryInterval = 100000;
static const bigtime_t kMaxRetryInterval = 5000000;
// Incidents (stuck or timed out transfers) after the first ones are only
// counted, and reported at most this often.
static const uint32 kLoggedIncidents = 10;
static const bigtime_t kSummaryInterval = 30000000;


/*!	Reports the incidents that were not logged and the transfers that were
	refused, at most every kSummaryInterval.
*/
static void
log_summary(pch_i2c_sim_info* bus)
{
	bigtime_t now = system_time();
	if (now - bus->last_summary < kSummaryInterval)
		return;
	if (bus->failed) {
		ERROR("bus failed for %" B_PRIdBIGTIME " s: %" B_PRIu32 " transfers "
			"refused and %" B_PRIu32 " incidents in %" B_PRIdBIGTIME " s, "
			"retrying every %" B_PRIdBIGTIME " ms, raw intr stat %08" B_PRIx32
			"\n", (now - bus->failed_since) / 1000000, bus->refused,
			bus->quiet_incidents, (now - bus->last_summary) / 1000000,
			bus->retry_interval / 1000,
			read32(bus->registers + PCH_IC_RAW_INTR_STAT));
	} else if (bus->quiet_incidents > 0) {
		ERROR("%" B_PRIu32 " incidents not logged in %" B_PRIdBIGTIME " s, %"
			B_PRIu32 " since boot\n", bus->quiet_incidents,
			(now - bus->last_summary) / 1000000, bus->incidents);
	}
	bus->last_summary = now;
	bus->refused = 0;
	bus->quiet_incidents = 0;
}


/*!	Counts a stuck or timed out transfer, and returns whether to log it. The
	first ones are logged in full; on a failed bus, and after that, they are
	only counted.
*/
static bool
count_incident(pch_i2c_sim_info* bus)
{
	bus->incidents++;
	if (!bus->failed && bus->incidents <= kLoggedIncidents)
		return true;

	bus->quiet_incidents++;
	log_summary(bus);
	return false;
}


/*!	Called after a timed out transfer or a failed recovery, with the status
	of recover_controller(). A recovery is trusted once. If it failed, or the
	bus fails again before any transfer went through, the bus is marked as
	failed: it refuses transfers at once, instead of spending 100 ms in polls
	on each and logging it, and tries to recover only every retry_interval.
*/
static void
note_bus_failure(pch_i2c_sim_info* bus, status_t status)
{
	if (status == B_OK && !bus->recovered && !bus->failed) {
		bus->recovered = true;
		return;
	}

	bigtime_t now = system_time();
	if (!bus->failed) {
		bus->failed = true;
		bus->failed_since = now;
		bus->last_summary = now;
		bus->retry_interval = kFirstRetryInterval;
		ERROR("bus failed (%s), refusing transfers, retrying in %"
			B_PRIdBIGTIME " ms\n",
			status == B_OK ? "again after a recovery" : strerror(status),
			bus->retry_interval / 1000);
	} else {
		bus->retry_interval = min_c(bus->retry_interval * 2,
			kMaxRetryInterval);
		log_summary(bus);
	}
	bus->next_retry = now + bus->retry_interval;
}


/*!	Called when a transfer went through, or was aborted for another reason
	than lost arbitration (a target that does not acknowledge also needs a
	working bus).
*/
static void
note_bus_working(pch_i2c_sim_info* bus)
{
	if (bus->failed) {
		ERROR("bus works again after %" B_PRIdBIGTIME " ms, %" B_PRIu32
			" incidents since boot\n",
			(system_time() - bus->failed_since) / 1000, bus->incidents);
	} else if (bus->recovered && bus->incidents <= kLoggedIncidents)
		ERROR("bus recovered\n");

	bus->failed = false;
	bus->recovered = false;
}


//	#pragma mark - fault injection


/*!	Reads the attended-only fault injection from the driver settings file
	(~/config/settings/kernel/drivers/pch_i2c). It is off unless the file
	says:
		inject_abort_once true
	which ends one read in the middle of a byte, once per boot, so that the
	recovery can be tested. Optional:
		inject_abort_delay 60			seconds after attach (60 by default)
		inject_abort_base 0x80800000	only on the bus at this address
		inject_abort_reset true			reset the controller instead of
										aborting the read
*/
static void
load_fault_injection(pch_i2c_sim_info* bus)
{
	void* settings = load_driver_settings("pch_i2c");
	if (settings == NULL)
		return;

	if (get_driver_boolean_parameter(settings, "inject_abort_once", false,
			false)) {
		const char* base = get_driver_parameter(settings, "inject_abort_base",
			NULL, NULL);
		if (base == NULL || strtoull(base, NULL, 0) == bus->base_addr) {
			const char* delay = get_driver_parameter(settings,
				"inject_abort_delay", "60", "60");
			bus->inject_time = system_time()
				+ strtoll(delay, NULL, 10) * 1000000LL;
			bus->inject_reset = get_driver_boolean_parameter(settings,
				"inject_abort_reset", false, false)
				&& bus->version >= PCH_SKYLAKE;
			ERROR("FAULT INJECTION ARMED on bus 0x%" B_PRIxPHYSADDR ": %s one "
				"read mid-byte in %s s\n", bus->base_addr,
				bus->inject_reset ? "reset the controller during" : "abort",
				delay);
		}
	}

	unload_driver_settings(settings);
}


/*!	Ends the read that was just queued in the middle of its second byte, if
	the fault injection is armed and due. Called before waiting for the
	bytes.
*/
static void
maybe_inject_fault(pch_i2c_sim_info* bus, i2c_addr slaveAddress,
	size_t length)
{
	if (bus->inject_time == 0 || length < 2
		|| system_time() < bus->inject_time) {
		return;
	}
	bus->inject_time = 0;
	if (atomic_test_and_set(&sFaultInjected, 1, 0) != 0)
		return;

	// once the first byte arrived, the second one is on the bus; a byte
	// takes 22.5 us at 400 kHz
	bigtime_t timeout = system_time() + 2000;
	while (read32(bus->registers + PCH_IC_RXFLR) == 0
		&& system_time() < timeout) {
		spin(1);
	}
	spin(10);

	if (bus->inject_reset) {
		write32(bus->registers + PCH_SUP_RESETS, 0);
		write32(bus->registers + PCH_SUP_RESETS,
			PCH_SUP_RESETS_FUNC | PCH_SUP_RESETS_IDMA);
	} else {
		write32(bus->registers + PCH_IC_ENABLE,
			PCH_IC_ENABLE_ENABLE | PCH_IC_ENABLE_ABORT);
	}

	ERROR("FAULT INJECTION: %s a read of %" B_PRIuSIZE " bytes from 0x%x "
		"mid-byte\n", bus->inject_reset ? "reset the controller during"
			: "aborted", length, slaveAddress);
}


static status_t
wait_for_idle(pch_i2c_sim_info* bus)
{
	if (bus->failed && system_time() < bus->next_retry) {
		bus->refused++;
		log_summary(bus);
		return B_BUSY;
	}

	uint32 status = 0;
	for (int tries = 100; tries >= 0; tries--) {
		status = read32(bus->registers + PCH_IC_STATUS);
		if ((status & PCH_IC_STATUS_ACTIVITY) == 0)
			break;
		snooze(1000);
	}

	if ((status & PCH_IC_STATUS_ACTIVITY) != 0) {
		// a previous transfer was left on hold: end it and look again
		bool verbose = count_incident(bus);
		if (verbose) {
			ERROR("exec_command: bus stuck, raw intr stat %08" B_PRIx32
				", recovering\n",
				read32(bus->registers + PCH_IC_RAW_INTR_STAT));
		}
		status_t recoverStatus = recover_controller(bus, verbose);
		if (recoverStatus != B_OK) {
			note_bus_failure(bus, recoverStatus);
			return B_BUSY;
		}
		// whether it worked is up to this transfer
		bus->recovered = true;
	}

	return B_OK;
}


static status_t
transfer_data(pch_i2c_sim_info* bus, i2c_op op, i2c_addr slaveAddress,
	const void *cmdBuffer, size_t cmdLength, void* dataBuffer,
	size_t dataLength)
{
	TRACE("exec_command: write slave address\n");

	status_t result = set_enabled(bus, false);
	if (result != B_OK)
		return result;

	write32(bus->registers + PCH_IC_CON,
		read32(bus->registers + PCH_IC_CON) & ~PCH_IC_CON_10BIT_ADDR_MASTER);
	write32(bus->registers + PCH_IC_TAR, slaveAddress);

	{
		InterruptsSpinLocker locker(bus->intr_mask_lock);
		set_interrupt_mask(bus, 0);
	}
	read32(bus->registers + PCH_IC_CLR_INTR);

	result = set_enabled(bus, true);
	if (result != B_OK)
		return result;

	read32(bus->registers + PCH_IC_CLR_INTR);

	// Start the timeout after idle, recovery and controller setup.
	// At 100 kHz a byte with its ACK takes 90 us. Allow 100 us per
	// byte in addition to the half second for stalls, up to a full
	// 16-bit HID descriptor. A spurious wakeup cannot renew the wait.
	const size_t bytes = dataLength < 65535 ? dataLength : 65535;
	const bigtime_t deadline = system_time() + 500000 + bytes * 100;

	if (cmdLength > 0) {
		TRACE("exec_command: write command buffer\n");
		uint32 queued = read32(bus->registers + PCH_IC_TXFLR);
		uint32 txLimit = queued < bus->tx_fifo_depth
			? bus->tx_fifo_depth - queued : 0;
		if (cmdLength > txLimit) {
			ERROR("exec_command can't write, cmd too long %" B_PRIuSIZE
				" (max %" B_PRIu32 ")\n", cmdLength, txLimit);
			return B_BAD_VALUE;
		}

		const uint8* buffer = static_cast<const uint8*>(cmdBuffer);
		for (size_t i = 0; i < cmdLength; i++) {
			uint32 cmd = buffer[i];
			if (i == cmdLength - 1 && dataLength == 0 && IS_STOP_OP(op))
				cmd |= PCH_IC_DATA_CMD_STOP;
			write32(bus->registers + PCH_IC_DATA_CMD, cmd);
		}
	}

	TRACE("exec_command: processing buffer %" B_PRIuSIZE " bytes\n",
		dataLength);
	// Each queued read also reserves a slot in the receive FIFO.
	// Refill after draining replies, even on asymmetric controllers.
	uint32 txLimit = 0;
	uint8* buffer = static_cast<uint8*>(dataBuffer);
	size_t readPos = 0;
	size_t i = 0;
	while (i < dataLength) {
		if (txLimit == 0) {
			if (atomic_get(&bus->error) != B_OK)
				return atomic_get(&bus->error);
			if (system_time() >= deadline)
				return B_TIMED_OUT;
			uint32 queued = read32(bus->registers + PCH_IC_TXFLR);
			while (queued >= bus->tx_fifo_depth) {
				if (atomic_get(&bus->error) != B_OK)
					return atomic_get(&bus->error);
				if (system_time() >= deadline)
					return B_TIMED_OUT;
				snooze(25);
				queued = read32(bus->registers + PCH_IC_TXFLR);
			}
			txLimit = bus->tx_fifo_depth - queued;
			if (IS_READ_OP(op) && txLimit > bus->rx_fifo_depth)
				txLimit = bus->rx_fifo_depth;
		}
		uint32 cmd = PCH_IC_DATA_CMD_READ;
		if (IS_WRITE_OP(op))
			cmd = buffer[i];

		if (i == 0 && cmdLength > 0 && IS_READ_OP(op))
			cmd |= PCH_IC_DATA_CMD_RESTART;

		if (i == (dataLength - 1) && IS_STOP_OP(op))
			cmd |= PCH_IC_DATA_CMD_STOP;

		write32(bus->registers + PCH_IC_DATA_CMD, cmd);

		if (IS_READ_OP(op) && IS_BLOCK_OP(op) && readPos == 0)
			txLimit = 1;
		txLimit--;
		i++;

		// here read the data if needed
		while (IS_READ_OP(op) && (txLimit == 0 || i == dataLength)) {
			if (readPos == 0)
				maybe_inject_fault(bus, slaveAddress, dataLength);

			// Sleep until the interrupt handler wakes us up. A wake-up does
			// not mean that bytes arrived: it can come from an RX_FULL that
			// was already drained, and the bytes asked for then reach the
			// FIFO a moment later. Look at the FIFO again after each wake-up,
			// until the deadline.
			uint32 rxBytes;
			status_t waitStatus = B_OK;
			while (true) {
				ConditionVariableEntry waiter;
				bus->wait_read.Add(&waiter);

				rxBytes = read32(bus->registers + PCH_IC_RXFLR);
				if (rxBytes > 0 || atomic_get(&bus->error) != B_OK
					|| waitStatus != B_OK) {
					break;
				}

				// Data arriving since the empty check asserts the level as
				// soon as we unmask it. The waiter is already registered.
				{
					InterruptsSpinLocker locker(bus->intr_mask_lock);
					set_interrupt_mask(bus, PCH_IC_INTR_STAT_RX_FULL
						| kTransferErrors);
				}
				waitStatus = waiter.Wait(B_ABSOLUTE_TIMEOUT, deadline);
			}

			if (atomic_get(&bus->error) != B_OK)
				return atomic_get(&bus->error);
			if (rxBytes == 0)
				return waitStatus != B_OK ? waitStatus : B_TIMED_OUT;

			if (rxBytes > i - readPos)
				return B_IO_ERROR;
			for (; rxBytes > 0; rxBytes--) {
				uint32 read = read32(bus->registers + PCH_IC_DATA_CMD);
				if (readPos < dataLength)
					buffer[readPos++] = (uint8)read;
			}

			if (IS_BLOCK_OP(op) && readPos > 0 && dataLength > buffer[0])
				dataLength = buffer[0] + 1;
			if (readPos >= dataLength)
				break;

			TRACE("exec_command %" B_PRIuSIZE" bytes to be read\n",
				dataLength - readPos);
			if (readPos == i)
				break;
		}
	}

	// Last byte received does not imply STOP. Register before arming the
	// interrupt, then check both flags. A single IRQ can carry both bits.
	if (IS_STOP_OP(op)) {
		TRACE("exec_command: waiting for STOP\n");
		while (true) {
			ConditionVariableEntry waiter;
			bus->wait_busy.Add(&waiter);
			{
				InterruptsSpinLocker locker(bus->intr_mask_lock);
				set_interrupt_mask(bus, PCH_IC_INTR_STAT_STOP_DET
					| kTransferErrors);
			}

			if (atomic_get(&bus->stopped) || atomic_get(&bus->error) != B_OK)
				break;
			result = waiter.Wait(B_ABSOLUTE_TIMEOUT, deadline);
			if (result != B_OK)
				return result;
		}
	}

	return B_OK;
}


static status_t
exec_command_unlocked(pch_i2c_sim_info* bus, i2c_op op, i2c_addr slaveAddress,
	const void* cmdBuffer, size_t cmdLength, void* dataBuffer,
	size_t dataLength)
{
	if (atomic_test_and_set(&bus->busy, 1, 0) != 0)
		return B_BUSY;

	TRACE("exec_command: acquired busy flag\n");
	status_t result = wait_for_idle(bus);
	if (result != B_OK) {
		atomic_set(&bus->busy, 0);
		return result;
	}

	atomic_set(&bus->stopped, 0);
	atomic_set(&bus->error, B_OK);
	bus->abort_source = 0;
	result = transfer_data(bus, op, slaveAddress, cmdBuffer, cmdLength,
		dataBuffer, dataLength);
	uint32 raw;
	{
		InterruptsSpinLocker locker(bus->intr_mask_lock);
		set_interrupt_mask(bus, 0);
		// STOP may wake us just before a pending abort reaches the CPU.
		// Reading raw status also flushes the posted mask write.
		raw = read32(bus->registers + PCH_IC_RAW_INTR_STAT);
		if ((raw & PCH_IC_INTR_STAT_TX_ABRT) != 0) {
			bus->abort_source
				= read32(bus->registers + PCH_IC_TX_ABRT_SOURCE);
			read32(bus->registers + PCH_IC_CLR_TX_ABRT);
		}
		if ((raw & kTransferErrors) != 0 || atomic_get(&bus->error) != B_OK)
			result = B_IO_ERROR;
	}

	// A NACK ends the transfer on its own. Do not abort an idle bus.
	// Lost arbitration, on the other hand, is no evidence of recovery.
	if (result == B_OK || (result == B_IO_ERROR && bus->abort_source != 0)) {
		if ((bus->abort_source & PCH_IC_TX_ABRT_SOURCE_ARB_LOST) == 0)
			note_bus_working(bus);
	} else if (result != B_BAD_VALUE) {
		bool verbose = count_incident(bus);
		if (verbose) {
			ERROR("exec_command: %s, raw intr stat %08" B_PRIx32
				", abort source %08" B_PRIx32 "\n", strerror(result), raw,
				bus->abort_source);
		}
		note_bus_failure(bus, recover_controller(bus, verbose));
	}

	atomic_set(&bus->busy, 0);
	return result;
}


static status_t
exec_command(i2c_bus_cookie cookie, i2c_op op, i2c_addr slaveAddress,
	const void *cmdBuffer, size_t cmdLength, void* dataBuffer,
	size_t dataLength)
{
	CALLED();
	pch_i2c_sim_info* bus = (pch_i2c_sim_info*)cookie;

	if (bus == NULL || bus->tx_fifo_depth == 0 || bus->rx_fifo_depth == 0
		|| (cmdLength > 0 && cmdBuffer == NULL)
		|| (dataLength > 0 && dataBuffer == NULL)
		|| (cmdLength == 0 && dataLength == 0)) {
		return B_BAD_VALUE;
	}

	if (!bus->punit_semaphore) {
		return exec_command_unlocked(bus, op, slaveAddress, cmdBuffer,
			cmdLength, dataBuffer, dataLength);
	}

	status_t status = acquire_punit_semaphore();
	if (status != B_OK)
		return status;
	status = exec_command_unlocked(bus, op, slaveAddress, cmdBuffer,
		cmdLength, dataBuffer, dataLength);
	release_punit_semaphore();
	return status;
}


/*!	A complete transfer for users inside this driver (the ACPI operation
	region): serializes with the I2C bus manager through the bus lock.
*/
status_t
pch_i2c_transfer(pch_i2c_sim_info* bus, i2c_op op, i2c_addr slaveAddress,
	const void* cmdBuffer, size_t cmdLength, void* dataBuffer,
	size_t dataLength)
{
	if (bus == NULL)
		return B_BAD_VALUE;
	status_t status = mutex_lock(&bus->lock);
	if (status != B_OK)
		return status;
	status = exec_command(bus, op, slaveAddress, cmdBuffer, cmdLength,
		dataBuffer, dataLength);
	mutex_unlock(&bus->lock);
	return status;
}


static acpi_status
pch_i2c_scan_parse_callback(ACPI_RESOURCE *res, void *context)
{
	struct pch_i2c_crs* crs = (struct pch_i2c_crs*)context;

	TRACE("scan_parse_callback: res type %x\n", res->Type);

	if (res->Type == ACPI_RESOURCE_TYPE_SERIAL_BUS) {
		TRACE("scan_parse_callback:     serial bus type %x\n", res->Data.CommonSerialBus.Type);
		if (res->Data.CommonSerialBus.Type == ACPI_RESOURCE_SERIAL_TYPE_I2C) {
			crs->i2c_addr = B_LENDIAN_TO_HOST_INT16(
				res->Data.I2cSerialBus.SlaveAddress);
			crs->bus_speed = res->Data.I2cSerialBus.ConnectionSpeed;
			return AE_CTRL_TERMINATE;
		}
	} else if (res->Type == ACPI_RESOURCE_TYPE_IRQ) {
		crs->irq = res->Data.Irq.Interrupts[0];
		crs->irq_triggering = res->Data.Irq.Triggering;
		crs->irq_polarity = res->Data.Irq.Polarity;
		crs->irq_shareable = res->Data.Irq.Shareable;
	} else if (res->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
		crs->irq = res->Data.ExtendedIrq.Interrupts[0];
		crs->irq_triggering = res->Data.ExtendedIrq.Triggering;
		crs->irq_polarity = res->Data.ExtendedIrq.Polarity;
		crs->irq_shareable = res->Data.ExtendedIrq.Shareable;
	}

	return B_OK;
}


static status_t
acpi_GetInteger(acpi_handle acpiCookie,
	const char* path, int64* number)
{
	acpi_data buf;
	acpi_object_type object;
	buf.pointer = &object;
	buf.length = sizeof(acpi_object_type);

	// Assume that what we've been pointed at is an Integer object, or
	// a method that will return an Integer.
	status_t status = gACPI->evaluate_method(acpiCookie, path, NULL, &buf);
	if (status == B_OK) {
		if (object.object_type == ACPI_TYPE_INTEGER)
			*number = object.integer.integer;
		else
			status = B_BAD_VALUE;
	}
	return status;
}


/*!	Some firmware reports a device as absent although it is fitted: the
	Teclast X98 Air III selects no accelerometer (ACCS 3, where its
	KXCJ9000 needs 1). The device's driver checks that the chip answers.
*/
static bool
pch_i2c_hidden_but_fitted(const char* path)
{
	static const char* const kHardwareIDs[] = {
		"KXCJ9000",		// Kionix accelerometer, kionix_accel
	};

	char* hid = NULL;
	if (gACPI->get_device_info(path, &hid, NULL, 0, NULL, NULL) != B_OK
		|| hid == NULL) {
		return false;
	}

	bool fitted = false;
	for (size_t i = 0; i < B_COUNT_OF(kHardwareIDs); i++) {
		if (strcmp(hid, kHardwareIDs[i]) == 0)
			fitted = true;
	}
	free(hid);
	return fitted;
}


/*!	Registers the I2C device that \a object describes, if it is one.

	A device that can not be registered is skipped, and the scan goes on with
	the next one: returning an error would stop the walk over the children of
	the bus, so that a single broken or unrelated child would hide all devices
	that come after it.
*/
acpi_status
pch_i2c_scan_bus_callback(acpi_handle object, uint32 nestingLevel,
	void *context, void** returnValue)
{
	pch_i2c_sim_info* bus = (pch_i2c_sim_info*)context;
	TRACE("pch_i2c_scan_bus_callback %p\n", object);

	acpi_data buffer;
	buffer.pointer = NULL;
	buffer.length = ACPI_ALLOCATE_BUFFER;
	status_t status = gACPI->ns_handle_to_pathname(object, &buffer);
	if (status != B_OK) {
		ERROR("pch_i2c_scan_bus_callback ns_handle_to_pathname failed: %#"
			B_PRIx32 "\n", status);
		return B_OK;
	}
	MemoryDeleter pathDeleter(buffer.pointer);
	const char* path = (const char*)buffer.pointer;

	// skip absent devices
	int64 sta;
	status = acpi_GetInteger(object, "_STA", &sta);
	if (status == B_OK && (sta & ACPI_STA_DEVICE_PRESENT) == 0
		&& !pch_i2c_hidden_but_fitted(path)) {
		return B_OK;
	}

	// Attach devices for I2C resources. Children that are not I2C clients,
	// like an ADAU7002 microphone bridge without any _CRS, are skipped:
	// returning an error here would end the walk before later siblings.
	struct pch_i2c_crs crs = { .i2c_addr = UINT16_MAX };
	status = gACPI->walk_resources(object, (ACPI_STRING)"_CRS",
		pch_i2c_scan_parse_callback, &crs);
	if (status != B_OK) {
		TRACE("%s: no I2C resources (%#" B_PRIx32 "), skipping\n", path,
			status);
		return B_OK;
	}

	if (crs.i2c_addr == UINT16_MAX) {
		TRACE("%s: no I2C address in the device resources, skipping\n",
			path);
		return B_OK;
	}

	TRACE("pch_i2c_scan_bus_callback deviceAddress %x speed %x\n", crs.i2c_addr, crs.bus_speed);

	char* hid = NULL;
	char* cidList[8] = { NULL };
	status = gACPI->get_device_info(path, &hid, (char**)&cidList, 8, NULL,
		NULL);
	if (status != B_OK) {
		ERROR("%s: get_device_info failed: %#" B_PRIx32 "\n", path, status);
		return B_OK;
	}

	status = gI2c->register_device(bus->sim, crs.i2c_addr, hid, cidList,
		object);
	free(hid);
	for (int i = 0; cidList[i] != NULL; i++)
		free(cidList[i]);

	TRACE("pch_i2c_scan_bus_callback registered device: %s\n", strerror(status));
	if (status != B_OK) {
		ERROR("%s: registering the I2C device failed: %s\n", path,
			strerror(status));
	}

	return B_OK;
}


static status_t
scan_bus(i2c_bus_cookie cookie)
{
	CALLED();
	pch_i2c_sim_info* bus = (pch_i2c_sim_info*)cookie;
	if (bus->scan_bus != NULL)
		return bus->scan_bus(bus);
	return B_OK;
}


static status_t
acquire_bus(i2c_bus_cookie cookie)
{
	CALLED();
	pch_i2c_sim_info* bus = (pch_i2c_sim_info*)cookie;
	return mutex_lock(&bus->lock);
}


static void
release_bus(i2c_bus_cookie cookie)
{
	CALLED();
	pch_i2c_sim_info* bus = (pch_i2c_sim_info*)cookie;
	mutex_unlock(&bus->lock);
}


//	#pragma mark -


static status_t
init_bus(device_node* node, void** bus_cookie)
{
	CALLED();
	status_t status = B_OK;

	driver_module_info* driver;
	pch_i2c_sim_info* bus;
	device_node* parent = gDeviceManager->get_parent_node(node);
	gDeviceManager->get_driver(parent, &driver, (void**)&bus);
	gDeviceManager->put_node(parent);

	TRACE_ALWAYS("init_bus() addr 0x%" B_PRIxPHYSADDR " size 0x%" B_PRIx64
		" irq 0x%" B_PRIx32 "\n", bus->base_addr, bus->map_size, bus->irq);

	bus->wait_read.Init(bus, "pch_i2c bus");
	bus->wait_busy.Init(bus, "pch_i2c bus");
	B_INITIALIZE_SPINLOCK(&bus->intr_mask_lock);
	mutex_init(&bus->lock, "pch_i2c");

	bus->registersArea = map_physical_memory("PCHI2C memory mapped registers",
		bus->base_addr, bus->map_size, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void **)&bus->registers);
	if (bus->registersArea < 0) {
		ERROR("init_bus() cannot map the registers\n");
		mutex_destroy(&bus->lock);
		return bus->registersArea;
	}

	// init bus
	uint32 version;

	// The firmware may leave the controller held in reset, where its version
	// can not be read: release it first. An address that nothing decodes
	// reads as all ones and fails the type check.
	if (bus->version >= PCH_SKYLAKE) {
		bus->capabilities = read32(bus->registers + PCH_SUP_CAPABLITIES);
		TRACE_ALWAYS("init_bus() 0x%" B_PRIx32 " (0x%" B_PRIx32 ")\n",
			(bus->capabilities >> PCH_SUP_CAPABLITIES_TYPE_SHIFT) & PCH_SUP_CAPABLITIES_TYPE_MASK,
			bus->capabilities);
		if (((bus->capabilities >> PCH_SUP_CAPABLITIES_TYPE_SHIFT) & PCH_SUP_CAPABLITIES_TYPE_MASK)
			!= 0) {
			status = B_ERROR;
			ERROR("init_bus() device type not supported\n");
			goto err;
		}

		write32(bus->registers + PCH_SUP_RESETS, 0);
		write32(bus->registers + PCH_SUP_RESETS, PCH_SUP_RESETS_FUNC | PCH_SUP_RESETS_IDMA);
	}

	version = read32(bus->registers + PCH_IC_COMP_VERSION);
	TRACE_ALWAYS("version 0x%" B_PRIx32 "\n", version);
	if (version == 0xffffffff) {
		// Nothing decodes this address: the controller is off, hidden, or
		// the firmware gave a stale address. Do not program it.
		status = B_DEVICE_NOT_FOUND;
		ERROR("init_bus() no controller at 0x%" B_PRIxPHYSADDR "\n",
			bus->base_addr);
		goto err;
	}

	if (bus->ss_hcnt == 0)
		bus->ss_hcnt = read32(bus->registers + PCH_IC_SS_SCL_HCNT);
	if (bus->ss_lcnt == 0)
		bus->ss_lcnt = read32(bus->registers + PCH_IC_SS_SCL_LCNT);
	if (bus->fs_hcnt == 0)
		bus->fs_hcnt = read32(bus->registers + PCH_IC_FS_SCL_HCNT);
	if (bus->fs_lcnt == 0)
		bus->fs_lcnt = read32(bus->registers + PCH_IC_FS_SCL_LCNT);
	if (bus->sda_hold_time == 0)
		bus->sda_hold_time = read32(bus->registers + PCH_IC_SDA_HOLD);
	TRACE_ALWAYS("init_bus() 0x%04" B_PRIx16 " 0x%04" B_PRIx16 " 0x%04" B_PRIx16
		" 0x%04" B_PRIx16 " 0x%08" B_PRIx32 "\n", bus->ss_hcnt, bus->ss_lcnt,
		bus->fs_hcnt, bus->fs_lcnt, bus->sda_hold_time);

	status = program_controller(bus);
	if (status != B_OK) {
		ERROR("init_bus() cannot disable the controller\n");
		goto err;
	}
	load_fault_injection(bus);

	status = install_io_interrupt_handler(bus->irq,
		pch_i2c_interrupt_handler, bus, 0);
	if (status != B_OK) {
		ERROR("install interrupt handler failed\n");
		goto err;
	}

	*bus_cookie = bus;
	if (bus->bus_started != NULL)
		bus->bus_started(bus->bus_hook_cookie);
	return status;

err:
	mutex_destroy(&bus->lock);
	if (bus->registersArea >= 0)
		delete_area(bus->registersArea);
	return status;
}


static void
uninit_bus(void* bus_cookie)
{
	pch_i2c_sim_info* bus = (pch_i2c_sim_info*)bus_cookie;

	if (bus->bus_stopping != NULL)
		bus->bus_stopping(bus->bus_hook_cookie);

	mutex_destroy(&bus->lock);
	remove_io_interrupt_handler(bus->irq,
		pch_i2c_interrupt_handler, bus);
	if (bus->registersArea >= 0)
		delete_area(bus->registersArea);
}


/*!	The std_ops of the ACPI and PCI front-ends. Both find the devices on
	their bus through ACPI, so they need the ACPI module, as when it was a
	dependency of the whole driver; a front-end fails to load without it.
	The device tree front-end does not use ACPI, so that the driver also
	loads on platforms that have none.
	The module manager calls this with its lock held, so the count needs no
	lock of its own.
*/
status_t
pch_i2c_acpi_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		{
			acpi_module_info* acpi;
			status_t status = get_module(B_ACPI_MODULE_NAME,
				(module_info**)&acpi);
			if (status != B_OK)
				return status;
			if (sACPIUsers++ == 0)
				gACPI = acpi;
			return B_OK;
		}

		case B_MODULE_UNINIT:
			if (--sACPIUsers == 0)
				gACPI = NULL;
			put_module(B_ACPI_MODULE_NAME);
			return B_OK;
	}

	return B_BAD_VALUE;
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{ I2C_FOR_CONTROLLER_MODULE_NAME, (module_info**)&gI2c },
	{ B_PCI_MODULE_NAME, (module_info**)&sPCI },
	{}
};


static i2c_sim_interface sPchI2cDeviceModule = {
	{
		{
			PCH_I2C_SIM_MODULE_NAME,
			0,
			NULL
		},

		NULL,	// supports device
		NULL,	// register device
		init_bus,
		uninit_bus,
		NULL,	// register child devices
		NULL,	// rescan
		NULL, 	// device removed
	},

	set_sim,
	exec_command,
	scan_bus,
	acquire_bus,
	release_bus,
};


module_info* modules[] = {
	(module_info* )&gPchI2cAcpiDevice,
	(module_info* )&gPchI2cPciDevice,
	(module_info* )&gPchI2cFdtDevice,
	(module_info* )&sPchI2cDeviceModule,
	NULL
};
