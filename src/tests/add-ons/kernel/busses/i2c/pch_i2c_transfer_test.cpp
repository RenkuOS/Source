/*
    SPDX-License-Identifier: MIT
    Project: RenkuOS PCH I2C, adapted from Haiku terraSound (MIT)
    File: pch_i2c_transfer_test.cpp
    Purpose: Model interrupt timing around the PCH driver's real transfer code.
    Responsibilities: Check lost wakeups, missing STOP, aborts, and quiescence.
    This file intentionally does not model electrical timing,
    AML execution, or DMA.
*/

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>

#ifdef __HAIKU__
#	include <Errors.h>
#endif

#include "pch_i2c_hardware.h"

using uint8 = uint8_t;
using uint16 = uint16_t;
using uint32 = uint32_t;
using int32 = int32_t;
using bigtime_t = int64_t;
using status_t = int32;
using i2c_addr = uint16;
using i2c_op = int;
using i2c_bus_cookie = void*;
using i2c_bus = void*;

// Haiku already defines status codes through the C++ runtime headers.
enum : int8_t {
#ifndef __HAIKU__
	B_NOT_SUPPORTED = -8,
	B_OK = 0, B_ERROR = -1, B_BAD_VALUE = -2, B_BUSY = -3,
	B_TIMED_OUT = -4, B_IO_ERROR = -5, B_BUFFER_OVERFLOW = -6, B_BAD_DATA = -7,
#endif
	B_UNHANDLED_INTERRUPT = 0, B_HANDLED_INTERRUPT = 1,
	B_RELATIVE_TIMEOUT = 1, B_ABSOLUTE_TIMEOUT = 2,
	I2C_OP_READ = 0, I2C_OP_READ_STOP = 1, I2C_OP_WRITE = 2,
	I2C_OP_WRITE_STOP = 3, I2C_OP_READ_BLOCK = 5, I2C_OP_WRITE_BLOCK = 7,
	I2C_SMBUS_BLOCK_MAX = 32
};
#define IS_READ_OP(op) (((op) & 2) == 0)
#define IS_WRITE_OP(op) (((op) & I2C_OP_WRITE) != 0)
#define IS_STOP_OP(op) (((op) & 1) != 0)
#define IS_BLOCK_OP(op) (((op) & 4) != 0)
#define B_PRIu32 PRIu32
#define B_PRIdBIGTIME PRId64
#define B_PRIx32 PRIx32
#define min_c(a, b) std::min(a, b)
#define B_PRIuSIZE "zu"
#define TRACE(...) do {} while (0)
#define ERROR(...) log_error(__VA_ARGS__)
#define CALLED() do {} while (0)

struct ConditionVariableEntry;


// An interrupt raised by unmasking a source can run only after the
// lock is released. A second acquisition would deadlock in the driver.
static void deliver_pending_interrupts();


struct InterruptsSpinLocker {
	explicit InterruptsSpinLocker(int& depth)
		:
		fDepth(depth)
	{
		if (fDepth != 0)
			throw std::runtime_error("recursive interrupt lock");
		fDepth++;
	}

	~InterruptsSpinLocker() noexcept(false)
	{
		fDepth--;
		if (std::uncaught_exceptions() == 0)
			deliver_pending_interrupts();
	}

	int& fDepth;
};


struct WaitQueue {
	unsigned registrations = 0;
	unsigned notifications = 0;

	void Add(ConditionVariableEntry* waiter);
	void NotifyAll() { notifications++; }
};


static status_t
acquire_punit_semaphore()
{
	throw std::runtime_error("unexpected punit");
}


static void release_punit_semaphore() {}
static status_t mutex_lock(int*) { return B_OK; }
static void mutex_unlock(int*) {}
enum { PCH_ATOM, PCH_SKYLAKE };
struct pch_i2c_sim_info {
	int version = PCH_ATOM;
	uint16 ss_hcnt = {}, ss_lcnt = {}, fs_hcnt = {}, fs_lcnt = {};
	uint16 hs_hcnt = {}, hs_lcnt = {};
	uint32 sda_hold_time = {}, masterConfig = {};
	bool failed = {}, recovered = {}, inject_reset = {};
	bigtime_t failed_since = {}, retry_interval = {}, next_retry = {};
	bigtime_t last_summary = {}, inject_time = {};
	uint32 incidents = {}, quiet_incidents = {}, refused = {};
	int lock = {};
	bool punit_semaphore = {};
	uint32 abort_source = {};
	WaitQueue wait_read, wait_busy;
	i2c_bus sim = {};
	uintptr_t registers = {};
	int32 busy = {};
	int32 error = {};
	uint8 tx_fifo_depth = {};
	uint8 rx_fifo_depth = {};
	int intr_mask_lock = {};
	int32 stopped = {};
};

static int32 pch_i2c_interrupt_handler(void* cookie);
enum scenario : uint8 {
	NO_STOP, EARLY_STOP, LATE_STOP, ABORT, SPURIOUS, READ_READY,
	READ_TIMEOUT, ENABLE_FAILURE, READ_NO_STOP, READ_LATE_ABORT, PENDING_ABORT,
	STOP_THEN_ABORT, READ_LEVEL, TX_STUCK
};
static scenario sScenario;
static pch_i2c_sim_info sBus;
static uint32 sRegisters[256];
static uint32 sStopFault;
static uint32 sPendingMask;
static unsigned sWaitCount;
static unsigned sErrorCount;
static unsigned sAborts;
static int32 sFaultInjected;

static void
log_error(const char*, ...)
{
	sErrorCount++;
}

static unsigned sClearReads;
static unsigned sClearWrites;
static unsigned sRxPosition;
static uint32 sCommands[128];
static size_t sCommandCount;
static bool sStopRequested;
static bigtime_t sNow;
static bigtime_t sIdleAt;
static bool sReaderQueued;

static int32 atomic_get(const int32* value) { return *value; }
static void atomic_set(int32* value, int32 next) { *value = next; }
static int32 atomic_test_and_set(int32* value, int32 next, int32 expected)
{
	int32 before = *value;
	if (before == expected)
		*value = next;
	return before;
}
static bigtime_t system_time() { return sNow; }
static void spin(bigtime_t delay) { sNow += delay; }
static status_t
snooze(bigtime_t delay)
{
	// Advance a write by one byte when the owner yields a full FIFO.
	uint32& queued = sRegisters[PCH_IC_TXFLR / 4];
	if (queued != 0 && sScenario != TX_STUCK)
		queued--;
	sNow += delay;
	return B_OK;
}

static uint32
mock_read(uintptr_t offset)
{
	if (offset == PCH_IC_STATUS && sNow < sIdleAt)
		return PCH_IC_STATUS_ACTIVITY;
	if (offset >= PCH_IC_CLR_INTR && offset <= PCH_IC_CLR_GEN_CALL) {
		sClearReads++;
		if (offset == PCH_IC_CLR_INTR) {
			sRegisters[PCH_IC_INTR_STAT / 4] = 0;
			sRegisters[PCH_IC_RAW_INTR_STAT / 4] = 0;
		}
		if (offset == PCH_IC_CLR_RX_OVER)
			sRegisters[PCH_IC_INTR_STAT / 4] &= ~PCH_IC_INTR_STAT_RX_OVER;
		if (offset == PCH_IC_CLR_RX_UNDER)
			sRegisters[PCH_IC_INTR_STAT / 4] &= ~PCH_IC_INTR_STAT_RX_UNDER;
		if (offset == PCH_IC_CLR_TX_OVER)
			sRegisters[PCH_IC_INTR_STAT / 4] &= ~PCH_IC_INTR_STAT_TX_OVER;
		if (offset == PCH_IC_CLR_STOP_DET)
			sRegisters[PCH_IC_INTR_STAT / 4] &= ~PCH_IC_INTR_STAT_STOP_DET;
		if (offset == PCH_IC_CLR_TX_ABRT) {
			sRegisters[PCH_IC_INTR_STAT / 4] &= ~PCH_IC_INTR_STAT_TX_ABRT;
			sRegisters[PCH_IC_RAW_INTR_STAT / 4] &= ~PCH_IC_INTR_STAT_TX_ABRT;
			sRegisters[PCH_IC_TX_ABRT_SOURCE / 4] = 0;
		}
	}
	if (offset == PCH_IC_DATA_CMD && sRegisters[PCH_IC_RXFLR / 4] > 0) {
		sRegisters[PCH_IC_RXFLR / 4]--;
		return sRxPosition++ == 0 ? 0x10 : 0xec;
	}
	return sRegisters[offset / 4];
}

static void
fire_interrupt(uint32 bits)
{
	if ((bits & PCH_IC_INTR_STAT_STOP_DET) != 0 && !sStopRequested)
		throw std::runtime_error("STOP interrupt without a STOP command");
	sRegisters[PCH_IC_INTR_STAT / 4] = bits;
	pch_i2c_interrupt_handler(&sBus);
}

static void
mock_write(uintptr_t offset, uint32 value)
{
	if (offset == PCH_IC_INTR_MASK && (value & PCH_IC_INTR_STAT_RX_FULL)
		&& !sReaderQueued)
		throw std::runtime_error("RX_FULL armed before waiter");
	if (offset == PCH_IC_INTR_MASK && sBus.intr_mask_lock == 0)
		throw std::runtime_error("interrupt mask written without lock");
	if (offset == PCH_IC_INTR_MASK && (value & PCH_IC_INTR_STAT_TX_EMPTY) != 0)
		throw std::runtime_error("TX_EMPTY enabled without a writer");
	if (offset >= PCH_IC_CLR_INTR && offset <= PCH_IC_CLR_GEN_CALL)
		sClearWrites++;
	if (offset == PCH_IC_DATA_CMD) {
		if (sCommandCount >= sizeof(sCommands) / sizeof(sCommands[0]))
			throw std::runtime_error("unexpected command count");
		if (sStopRequested)
			throw std::runtime_error("command after STOP");
		uint32& queued = sRegisters[PCH_IC_TXFLR / 4];
		if (queued >= sBus.tx_fifo_depth)
			throw std::runtime_error("transmit FIFO overflow");
		queued++;
		// Read replies consume all preceding command bytes. A final
		// STOP drains the last write before the interrupt is delivered.
		sStopRequested = (value & PCH_IC_DATA_CMD_STOP) != 0;
		if ((value & PCH_IC_DATA_CMD_READ) != 0 || sStopRequested)
			queued = 0;
		sCommands[sCommandCount++] = value;
	}
	if (offset == PCH_IC_ENABLE && (value & PCH_IC_ENABLE_ABORT) != 0) {
		if ((value & PCH_IC_ENABLE_ENABLE) == 0)
			throw std::runtime_error("ABORT without ENABLE");
		sAborts++;
		value = PCH_IC_ENABLE_ENABLE;
	}
	if (offset == PCH_IC_ENABLE && value == 0) {
		sRegisters[PCH_IC_TXFLR / 4] = 0;
		sStopRequested = false;
	}
	sRegisters[offset / 4] = value;
	if (offset == PCH_IC_ENABLE && sScenario != ENABLE_FAILURE)
		sRegisters[PCH_IC_ENABLE_STATUS / 4] = value;
	if (offset == PCH_IC_DATA_CMD
		&& (sScenario == READ_READY || sScenario == READ_NO_STOP
			|| sScenario == READ_LATE_ABORT)
		&& (value & PCH_IC_DATA_CMD_READ) != 0) {
		if (sRegisters[PCH_IC_RXFLR / 4] >= sBus.rx_fifo_depth)
			throw std::runtime_error("receive FIFO overflow");
		sRegisters[PCH_IC_RXFLR / 4]++;
	}
	if (offset == PCH_IC_INTR_MASK)
		sPendingMask = value;
}


static void
deliver_pending_interrupts()
{
	uint32 value = sPendingMask;
	sPendingMask = 0;
	if (value == 0)
		return;
	if (sScenario == PENDING_ABORT
		&& (value & PCH_IC_INTR_STAT_STOP_DET) != 0) {
		fire_interrupt(PCH_IC_INTR_STAT_STOP_DET);
		sRegisters[PCH_IC_RAW_INTR_STAT / 4] = PCH_IC_INTR_STAT_TX_ABRT;
	}
	if (sScenario == STOP_THEN_ABORT) {
		fire_interrupt(PCH_IC_INTR_STAT_STOP_DET);
		fire_interrupt(PCH_IC_INTR_STAT_TX_ABRT);
	}
	if (sScenario == EARLY_STOP && (value & PCH_IC_INTR_STAT_STOP_DET) != 0) {
		if ((sStopFault & value) != sStopFault)
			throw std::runtime_error("FIFO fault masked during STOP");
		fire_interrupt(PCH_IC_INTR_STAT_STOP_DET | sStopFault);
	}
	if (sScenario == READ_READY && sStopRequested
		&& (value & PCH_IC_INTR_STAT_STOP_DET) != 0)
		fire_interrupt(PCH_IC_INTR_STAT_STOP_DET);
	if (sScenario == READ_LATE_ABORT && sRxPosition == 2
		&& (value & PCH_IC_INTR_STAT_TX_ABRT) != 0)
		fire_interrupt(PCH_IC_INTR_STAT_TX_ABRT | PCH_IC_INTR_STAT_STOP_DET);
	if (sScenario == ABORT && (value & PCH_IC_INTR_STAT_TX_ABRT) != 0)
		fire_interrupt(PCH_IC_INTR_STAT_TX_ABRT | PCH_IC_INTR_STAT_STOP_DET);
}

#define read32(address) mock_read(address)
#define write32(address, value) mock_write(address, value)

struct ConditionVariableEntry {
	bool registered = false;

	~ConditionVariableEntry() { sReaderQueued = false; }

	status_t Wait(uint32 flags, bigtime_t timeout)
	{
		if (!registered)
			throw std::runtime_error("wait without queue registration");
		registered = false;
		if (++sWaitCount > 16)
			throw std::runtime_error("controller repeated a timed-out wait");
		if (sScenario == READ_LEVEL) {
			const uint32 mask = sRegisters[PCH_IC_INTR_MASK / 4];
			if (sRxPosition < 2) {
				if ((mask & PCH_IC_INTR_STAT_RX_FULL) == 0)
					throw std::runtime_error("receive interrupt not armed");
				// First deliver a stale wake, then one byte per interrupt.
				if (sWaitCount > 1)
					sRegisters[PCH_IC_RXFLR / 4] = 1;
				fire_interrupt(PCH_IC_INTR_STAT_RX_FULL);
				uint32 after = sRegisters[PCH_IC_INTR_MASK / 4];
				if ((after & PCH_IC_INTR_STAT_RX_FULL) != 0)
					throw std::runtime_error("RX_FULL still armed on return");
				if ((after & PCH_IC_INTR_STAT_TX_ABRT) == 0)
					throw std::runtime_error("receive masked aborts");
			} else {
				if ((mask & PCH_IC_INTR_STAT_STOP_DET) == 0)
					throw std::runtime_error("STOP not armed after read");
				fire_interrupt(PCH_IC_INTR_STAT_STOP_DET);
			}
			return B_OK;
		}
		if (sScenario == LATE_STOP) {
			fire_interrupt(PCH_IC_INTR_STAT_STOP_DET);
			return B_OK;
		}
		const bigtime_t deadline = flags == B_ABSOLUTE_TIMEOUT
			? timeout : sNow + timeout;
		if (sScenario == SPURIOUS && sNow + 100000 < deadline) {
			sNow += 100000;
			return B_OK;
		}
		sNow = deadline;
		return B_TIMED_OUT;
	}
};


void
WaitQueue::Add(ConditionVariableEntry* waiter)
{
	if (waiter->registered)
		throw std::runtime_error("duplicate wait queue registration");
	waiter->registered = true;
	sReaderQueued = this == &sBus.wait_read;
	registrations++;
}

/* Generated from the production source by run_pch_i2c_tests.py. */
#include "pch_transfer_core.h"

static void
reset_mock(scenario next)
{
	sScenario = next;
	sStopFault = 0;
	sStopRequested = false;
	sPendingMask = 0;
	sBus = {};
	set_sim(&sBus, &sBus);
	sBus.tx_fifo_depth = sBus.rx_fifo_depth = 16;
	std::memset(sRegisters, 0, sizeof(sRegisters));
	sWaitCount = sClearReads = sClearWrites = sRxPosition = 0;
	sNow = sIdleAt = 0;
	sReaderQueued = false;
	sErrorCount = sAborts = 0;
	sFaultInjected = 0;
	sCommandCount = 0;
}

static void
require(bool condition, const char* message)
{
	if (!condition)
		throw std::runtime_error(message);
}

int
main()
{
	try {
		const scenario cases[] = { NO_STOP, EARLY_STOP, LATE_STOP, ABORT,
			SPURIOUS, READ_READY, READ_TIMEOUT, ENABLE_FAILURE,
			READ_NO_STOP, READ_LATE_ABORT, PENDING_ABORT, STOP_THEN_ABORT };
		for (scenario test : cases) {
			reset_mock(test);
			uint8 reg = 0xfe;
			uint8 data[2] = {};
			const bool reading = test == READ_READY || test == READ_TIMEOUT
				|| test == READ_NO_STOP || test == READ_LATE_ABORT;
			const status_t status = exec_command(&sBus,
				reading ? I2C_OP_READ_STOP : I2C_OP_WRITE_STOP,
				0x1a, &reg, 1, data, sizeof(data));
			status_t expected = B_TIMED_OUT;
			if (test == EARLY_STOP || test == LATE_STOP || test == READ_READY)
				expected = B_OK;
			if (test == ABORT || test == READ_LATE_ABORT
				|| test == PENDING_ABORT || test == STOP_THEN_ABORT)
				expected = B_IO_ERROR;
			require(status == expected, "incorrect transfer result");
			if (test == NO_STOP || test == READ_NO_STOP || test == SPURIOUS)
				require(sErrorCount == 1, "missing STOP diagnostic");
			require(sBus.intr_mask_lock == 0, "interrupt lock still held");
			require(sBus.busy == 0 && sRegisters[PCH_IC_INTR_MASK / 4] == 0,
				"transfer retained ownership or interrupts");
			require(sNow <= 510000, "transfer exceeded its deadline");
			require(sClearWrites == 0, "interrupt was acknowledged by write");
			if (test == EARLY_STOP || test == READ_READY)
				require(sWaitCount == 0, "waited despite completed transfer");
			if (test == READ_READY) {
				require(data[0] == 0x10 && data[1] == 0xec,
					"read data mismatch");
				require(sCommandCount == 3 && sCommands[0] == reg
					&& sCommands[1]
						== (PCH_IC_DATA_CMD_READ | PCH_IC_DATA_CMD_RESTART)
					&& sCommands[2]
						== (PCH_IC_DATA_CMD_READ | PCH_IC_DATA_CMD_STOP),
					"wrong command, repeated START or STOP");
			}
			if (test == EARLY_STOP || test == LATE_STOP || test == ABORT)
				require(sRegisters[PCH_IC_INTR_STAT / 4] == 0,
					"latched interrupt was not cleared");
		}
		uint8 payload[80] = {};
		reset_mock(READ_LEVEL);
		sBus.busy = 1;
		sRegisters[PCH_IC_INTR_MASK / 4] = PCH_IC_INTR_STAT_RX_FULL;
		require(exec_command(&sBus, I2C_OP_READ_STOP, 0x15, NULL, 0,
			payload, 2) == B_BUSY && sBus.busy == 1 && sCommandCount == 0
			&& sRegisters[PCH_IC_INTR_MASK / 4] == PCH_IC_INTR_STAT_RX_FULL,
			"contending transfer disturbed the owner");

		reset_mock(READ_LEVEL);
		require(exec_command(&sBus, I2C_OP_READ_STOP, 0x15, NULL, 0,
			payload, 2) == B_OK && sWaitCount == 4 && sRxPosition == 2
			&& payload[0] == 0x10 && payload[1] == 0xec,
			"read did not recover after a stale receive interrupt");

		uint8 reg = 0x12;
		reset_mock(EARLY_STOP);
		sBus.tx_fifo_depth = 4;
		require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x15, &reg, 1,
			payload, 7) == B_OK && sNow > 0 && sCommandCount == 8
			&& sCommands[7] == PCH_IC_DATA_CMD_STOP,
			"failed to refill transmit FIFO");

		reset_mock(TX_STUCK);
		sIdleAt = 80000;
		sBus.tx_fifo_depth = 4;
		require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x15, &reg, 1,
			payload, 7) == B_TIMED_OUT && sNow == 580700
			&& sCommandCount == 4
			&& sBus.busy == 0 && sRegisters[PCH_IC_INTR_MASK / 4] == 0,
			"stalled transmit FIFO did not time out cleanly");
		sScenario = EARLY_STOP;
		require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x15, &reg, 1,
			NULL, 0) == B_OK && sCommands[4] == (reg | PCH_IC_DATA_CMD_STOP),
			"no recovery after transmit timeout");

		// The ISR acknowledges these conditions by reading their clear
		// registers. A simultaneous STOP must not hide the transfer error.
		const uint32 faults[] = {PCH_IC_INTR_STAT_TX_OVER,
			PCH_IC_INTR_STAT_RX_OVER,
			PCH_IC_INTR_STAT_RX_UNDER};
		for (uint32 fault : faults) {
			reset_mock(EARLY_STOP);
			sStopFault = fault;
			require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x15, NULL, 0,
				payload, 1) == B_IO_ERROR, "FIFO error lost at STOP");
			require(sRegisters[PCH_IC_INTR_STAT / 4] == 0,
				"uncleared FIFO interrupt");
			require(sBus.wait_busy.registrations == 1
				&& sBus.wait_busy.notifications != 0
				&& sBus.wait_read.notifications != 0,
				"controller error did not wake every queue");
		}

		reset_mock(NO_STOP);
		require(exec_command(&sBus, I2C_OP_WRITE, 0x15, &reg, 1, payload, 1)
			== B_OK && sWaitCount == 0 && sCommandCount == 2
			&& (sCommands[1] & PCH_IC_DATA_CMD_STOP) == 0, "unexpected STOP");
		for (scenario fault : {PENDING_ABORT, STOP_THEN_ABORT, ABORT}) {
			reset_mock(fault);
			require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x15, NULL, 0,
				payload, 1) == B_IO_ERROR, "abort lost at completion");
			sScenario = EARLY_STOP;
			require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x15, NULL, 0,
				payload, 1) == B_OK, "controller did not recover after abort");
		}
		reset_mock(READ_READY);
		sBus.rx_fifo_depth = 3;
		require(exec_command(&sBus, I2C_OP_READ_STOP, 0x15, NULL, 0,
			payload, sizeof(payload)) == B_OK && sRxPosition == sizeof(payload),
			"asymmetric FIFO read failed");
		reset_mock(NO_STOP);
		uint8 command[17] = {};
		require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x1a,
			command, sizeof(command), NULL, 0) == B_BAD_VALUE,
			"oversized command was accepted");
		require(sBus.busy == 0 && sRegisters[PCH_IC_INTR_MASK / 4] == 0,
			"rejected command retained interrupts");
		require(exec_command(NULL, I2C_OP_WRITE_STOP, 0x1a, command, 1,
			NULL, 0) == B_BAD_VALUE, "null controller was accepted");
		// A NACK clears the abort source on acknowledgement. Arbitration
		// loss must not be mistaken for a healthy bus during a retry.
		for (scenario fault : {ABORT, PENDING_ABORT}) {
			const uint32 lost = PCH_IC_TX_ABRT_SOURCE_ARB_LOST;
			for (uint32 source : {1u, lost}) {
				reset_mock(fault);
				sBus.failed = true;
				sRegisters[PCH_IC_TX_ABRT_SOURCE / 4] = source;
				require(exec_command(&sBus, I2C_OP_WRITE_STOP, 0x15, NULL, 0,
					payload, 1) == B_IO_ERROR && sBus.abort_source == source
					&& sBus.failed == (source != 1) && sAborts == 0,
					"lost abort source or aborted an idle controller");
			}
		}

		// A disable can clear ENABLE while the target still holds the
		// bus. Allow recovery to re-enable it before requesting ABORT.
		reset_mock(READ_READY);
		sIdleAt = 101050;
		require(exec_command(&sBus, I2C_OP_READ_STOP, 0x15, NULL, 0,
			payload, 2) == B_OK && sAborts == 1 && sBus.incidents == 1
			&& !sBus.recovered && !sBus.failed, "stuck bus did not recover");

		reset_mock(ENABLE_FAILURE);
		sBus.version = PCH_SKYLAKE;
		sRegisters[PCH_IC_COMP_TYPE / 4] = PCH_IC_COMP_TYPE_VALUE;
		sRegisters[PCH_IC_ENABLE_STATUS / 4] = PCH_IC_ENABLE_ENABLE;
		require(reset_controller(&sBus) == B_TIMED_OUT,
			"ignored a failed disable after reset");
		sScenario = READ_READY;
		sBus.fs_hcnt = 123;
		require(reset_controller(&sBus) == B_OK
			&& sRegisters[PCH_IC_FS_SCL_HCNT / 4] == sBus.fs_hcnt,
			"reset did not restore the bus timing");

		reset_mock(READ_TIMEOUT);
		for (int attempt = 0; attempt < 3; attempt++) {
			require(exec_command(&sBus, I2C_OP_READ_STOP, 0x15, NULL, 0,
				payload, 2) == B_TIMED_OUT, "missing bus timeout");
			if (attempt == 0) {
				require(sBus.recovered && !sBus.failed, "first retry refused");
				continue;
			}
			const bigtime_t delay = attempt == 1 ? 100000 : 200000;
			require(sBus.failed && sBus.next_retry == sNow + delay,
				"incorrect recovery interval");
			size_t before = sCommandCount;
			require(exec_command(&sBus, I2C_OP_READ_STOP, 0x15, NULL, 0,
				payload, 2) == B_BUSY && sCommandCount == before
				&& sBus.busy == 0, "transfer during backoff");
			sNow = sBus.next_retry;
		}
		sScenario = READ_READY;
		require(exec_command(&sBus, I2C_OP_READ_STOP, 0x15, NULL, 0,
			payload, 2) == B_OK && !sBus.failed && !sBus.recovered,
			"bus stayed failed after a successful retry");

		std::puts("all PCH I2C transfer checks passed");
	} catch (const std::exception& error) {
		std::printf("FAIL: %s (scenario %d, waits %u)\n", error.what(),
			static_cast<int>(sScenario), sWaitCount);
		return 1;
	}
	return 0;
}

/* end of pch_i2c_transfer_test.cpp */
