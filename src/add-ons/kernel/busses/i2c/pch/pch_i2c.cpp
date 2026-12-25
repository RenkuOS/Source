/*
 * Copyright (c) TerraSound contributors
 * Copyright 2020, Jérôme Duval, jerome.duval@gmail.com.
 * Distributed under the terms of the MIT License.
 */


#include <new>
#include <stdio.h>
#include <string.h>

#include <ACPI.h>
#include <ByteOrder.h>
#include <bus/PCI.h>

#include <AutoDeleter.h>
#include <util/AutoLock.h>


#include <cpu.h>

#include "pch_i2c.h"


device_manager_info* gDeviceManager;
i2c_for_controller_interface* gI2c;
acpi_module_info* gACPI;
static int32 sACPIUsers;
	// front-ends that hold the ACPI module, see pch_i2c_acpi_std_ops()
static pci_module_info* sPCI;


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


static status_t
enable_device(pch_i2c_sim_info* bus, bool enable)
{
	uint32 status = enable ? 1 : 0;
	for (int tries = 100; tries >= 0; tries--) {
		write32(bus->registers + PCH_IC_ENABLE, status);
		if ((read32(bus->registers + PCH_IC_ENABLE_STATUS) & 1) == status)
			return B_OK;
		snooze(25);
	}

	ERROR("enable_device failed\n");
	return B_TIMED_OUT;
}


// Acknowledge registers clear the evidence. Latch any data loss before
// servicing STOP, including when both events arrive on the same IRQ.
static const uint32 kTransferErrors = PCH_IC_INTR_STAT_TX_ABRT | PCH_IC_INTR_STAT_TX_OVER
	| PCH_IC_INTR_STAT_RX_OVER | PCH_IC_INTR_STAT_RX_UNDER;


static void
set_transfer_interrupt(pch_i2c_sim_info* bus, uint32 source)
{
	// Serialize phase changes with the handler masking RX_FULL or an error.
	InterruptsSpinLocker locker(bus->irq_lock);
	if (source == 0)
		write32(bus->registers + PCH_IC_INTR_MASK, 0);
	else if (atomic_get(&bus->error) == B_OK)
		write32(bus->registers + PCH_IC_INTR_MASK, source | kTransferErrors);
}


static int32
pch_i2c_interrupt_handler(void* cookie)
{
	pch_i2c_sim_info* bus = static_cast<pch_i2c_sim_info*>(cookie);

	// A timeout can race an interrupt on another CPU. The transfer owner
	// masks and drains this handler before releasing the controller.
	InterruptsSpinLocker locker(bus->irq_lock);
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
		write32(bus->registers + PCH_IC_INTR_MASK, 0);
		bus->wait_read.NotifyAll();
		bus->wait_write.NotifyAll();
		bus->wait_busy.NotifyAll();
	} else if ((status & PCH_IC_INTR_STAT_RX_FULL) != 0) {
		// RX_FULL stays asserted until the reader drains the FIFO.
		// Leave faults enabled while the reader runs.
		write32(bus->registers + PCH_IC_INTR_MASK, kTransferErrors);
		bus->wait_read.NotifyAll();
	}
	if ((status & PCH_IC_INTR_STAT_TX_EMPTY) != 0)
		bus->wait_write.NotifyAll();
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


/*!	Ends a transfer that was left unfinished, so the next one can start.

	When a read times out, the read commands that are still queued never get
	a STOP. The controller then holds SCL low and waits for more commands
	(MST_ON_HOLD), and IC_STATUS keeps reporting activity. Every later transfer
	sees the activity and gives up with B_BUSY, so a device on this bus stops
	working until reboot. Like Linux's __i2c_dw_disable(), abort the transfer
	(the controller sends a STOP and flushes the TX FIFO), drop the bytes left
	in the receive FIFO, then disable the controller.
*/
static void
recover_controller(pch_i2c_sim_info* bus)
{
	set_transfer_interrupt(bus, 0);

	// A NACK may already have stopped the controller.
	if ((read32(bus->registers + PCH_IC_ENABLE_STATUS)
			& PCH_IC_ENABLE_ENABLE) != 0
		&& (read32(bus->registers + PCH_IC_STATUS) & PCH_IC_STATUS_ACTIVITY) != 0) {
		write32(bus->registers + PCH_IC_ENABLE,
			read32(bus->registers + PCH_IC_ENABLE) | PCH_IC_ENABLE_ABORT);
		for (int tries = 100; tries > 0; tries--) {
			if ((read32(bus->registers + PCH_IC_ENABLE)
					& PCH_IC_ENABLE_ABORT) == 0) {
				break;
			}
			snooze(100);
		}
	}

	for (int tries = 64; tries > 0
			&& read32(bus->registers + PCH_IC_RXFLR) > 0; tries--) {
		read32(bus->registers + PCH_IC_DATA_CMD);
	}

	enable_device(bus, false);
	read32(bus->registers + PCH_IC_CLR_INTR);
}


static status_t
transfer_data(pch_i2c_sim_info* bus, i2c_op op, i2c_addr slaveAddress,
	const void *cmdBuffer, size_t cmdLength, void* dataBuffer,
	size_t dataLength)
{
	// A wakeup can be spurious. A single half-second budget covers the
	// data and STOP interrupts, even for a read spanning several FIFOs.
	const bigtime_t deadline = system_time() + 500000;

	uint32 status = 0;
	for (int tries = 100; tries >= 0; tries--) {
		status = read32(bus->registers + PCH_IC_STATUS);
		if ((status & PCH_IC_STATUS_ACTIVITY) == 0)
			break;
		snooze(1000);
	}

	if ((status & PCH_IC_STATUS_ACTIVITY) != 0) {
		// a previous transfer was left on hold: end it and look again
		ERROR("exec_command: bus stuck, raw intr stat %08" B_PRIx32
			", recovering\n", read32(bus->registers + PCH_IC_RAW_INTR_STAT));
		recover_controller(bus);
		status = read32(bus->registers + PCH_IC_STATUS);
		if ((status & PCH_IC_STATUS_ACTIVITY) != 0)
			return B_BUSY;
	}

	TRACE("exec_command: write slave address\n");

	status_t result = enable_device(bus, false);
	if (result != B_OK)
		return result;

	atomic_set(&bus->stopped, 0);
	atomic_set(&bus->error, B_OK);
	bus->abort_source = 0;
	write32(bus->registers + PCH_IC_CON,
		read32(bus->registers + PCH_IC_CON) & ~PCH_IC_CON_10BIT_ADDR_MASTER);
	write32(bus->registers + PCH_IC_TAR, slaveAddress);

	set_transfer_interrupt(bus, 0);
	read32(bus->registers + PCH_IC_CLR_INTR);

	result = enable_device(bus, true);
	if (result != B_OK)
		return result;

	read32(bus->registers + PCH_IC_CLR_INTR);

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
				set_transfer_interrupt(bus, PCH_IC_INTR_STAT_RX_FULL);
				waitStatus = waiter.Wait(B_ABSOLUTE_TIMEOUT, deadline);
			}

			if (atomic_get(&bus->error) != B_OK) {
				TRACE("exec_command: aborted, source %08" B_PRIx32 "\n",
					bus->abort_source);
				return atomic_get(&bus->error);
			}
			if (rxBytes == 0) {
				ERROR("exec_command timed out reading %" B_PRIuSIZE " bytes. "
					"Raw intr stat %08" B_PRIx32 " TX ABORT SOURCE %08"
					B_PRIx32 "\n", dataLength - readPos,
					read32(bus->registers + PCH_IC_RAW_INTR_STAT),
					read32(bus->registers + PCH_IC_TX_ABRT_SOURCE));
				return waitStatus != B_OK ? waitStatus : B_TIMED_OUT;
			}

			if (rxBytes > i - readPos)
				return B_IO_ERROR;
			for (; rxBytes > 0; rxBytes--) {
				uint32 read = read32(bus->registers + PCH_IC_DATA_CMD);
				if (readPos < dataLength)
					buffer[readPos++] = (uint8)read;
			}

			if (IS_BLOCK_OP(op) && readPos == 1) {
				// The first byte counts the following payload. Do not
				// truncate a block and report a successful transaction.
				if (buffer[0] == 0 || buffer[0] > I2C_SMBUS_BLOCK_MAX)
					return B_BAD_DATA;
				if (buffer[0] >= dataLength)
					return B_BUFFER_OVERFLOW;
				dataLength = (size_t)buffer[0] + 1;
			}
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
		while (true) {
			ConditionVariableEntry waiter;
			bus->wait_busy.Add(&waiter);
			set_transfer_interrupt(bus, PCH_IC_INTR_STAT_STOP_DET);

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
	const void* cmdBuffer, size_t cmdLength, void* dataBuffer, size_t dataLength)
{
	if (atomic_test_and_set(&bus->busy, 1, 0) != 0)
		return B_BUSY;

	atomic_set(&bus->error, B_OK);
	status_t result = transfer_data(bus, op, slaveAddress, cmdBuffer,
		cmdLength, dataBuffer, dataLength);
	{
		InterruptsSpinLocker locker(bus->irq_lock);
		write32(bus->registers + PCH_IC_INTR_MASK, 0);
		// STOP may wake us just before a pending abort reaches the CPU.
		// Reading raw status also flushes the posted mask write.
		uint32 raw = read32(bus->registers + PCH_IC_RAW_INTR_STAT);
		if ((raw & kTransferErrors) != 0)
			result = B_IO_ERROR;
		if (atomic_get(&bus->error) != B_OK)
			result = atomic_get(&bus->error);
	}

	// Recovery may sleep. No interrupt can still be updating this command.
	if (result != B_OK && result != B_BUSY)
		recover_controller(bus);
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

	// The I2C API passes only payload bytes on SMBus writes. Unlike an
	// SMBus controller, DesignWare needs the count on the wire explicitly.
	uint8 blockCommand[2];
	if (IS_BLOCK_OP(op)) {
		if (cmdLength != 1 || dataLength == 0)
			return B_BAD_VALUE;
		if (IS_WRITE_OP(op)) {
			if (dataLength > I2C_SMBUS_BLOCK_MAX)
				return B_BAD_VALUE;
			blockCommand[0] = *static_cast<const uint8*>(cmdBuffer);
			blockCommand[1] = (uint8)dataLength;
			cmdBuffer = blockCommand;
			cmdLength = sizeof(blockCommand);
		}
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
		crs->SetInterrupt(res->Data.Irq);
	} else if (res->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
		crs->SetInterrupt(res->Data.ExtendedIrq);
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
	void* cookie = NULL;
	device_node* parent = gDeviceManager->get_parent_node(node);
	if (parent == NULL)
		return B_ENTRY_NOT_FOUND;
	status = gDeviceManager->get_driver(parent, &driver, &cookie);
	gDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;
	pch_i2c_sim_info* bus = static_cast<pch_i2c_sim_info*>(cookie);
	if (bus == NULL || bus->base_addr == 0 || (bus->base_addr & 3) != 0
		|| bus->map_size > SIZE_MAX
		|| bus->map_size < PCH_IC_COMP_VERSION + sizeof(uint32)
		|| bus->map_size - 1 > ~(phys_addr_t)0 - bus->base_addr
		|| (bus->version >= PCH_SKYLAKE
			&& bus->map_size < PCH_SUP_CAPABLITIES + sizeof(uint32))) {
		return B_BAD_DATA;
	}

	TRACE_ALWAYS("init_bus() addr 0x%" B_PRIxPHYSADDR " size 0x%" B_PRIx64
		" irq 0x%" B_PRIx32 "\n", bus->base_addr, bus->map_size, bus->irq);

	B_INITIALIZE_SPINLOCK(&bus->irq_lock);
	bus->wait_read.Init(bus, "pch_i2c bus");
	bus->wait_write.Init(bus, "pch_i2c bus");
	bus->wait_busy.Init(bus, "pch_i2c bus");
	mutex_init(&bus->lock, "pch_i2c");

	void* registers = NULL;
	bus->registersArea = map_physical_memory("PCHI2C memory mapped registers",
		bus->base_addr, bus->map_size, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &registers);
	if (bus->registersArea < 0) {
		ERROR("init_bus() cannot map the registers\n");
		mutex_destroy(&bus->lock);
		return bus->registersArea;
	}

	bus->registers = reinterpret_cast<addr_t>(registers);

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

	status = enable_device(bus, false);
	if (status != B_OK)
		goto err;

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

	set_transfer_interrupt(bus, 0);
	read32(bus->registers + PCH_IC_CLR_INTR);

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
