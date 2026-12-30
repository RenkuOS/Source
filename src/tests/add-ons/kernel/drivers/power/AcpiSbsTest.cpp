/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "sbs_logic.h"

#include <stdio.h>
#include <string.h>


static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)

struct mock_ec {
	uint8	regs[256];
	uint8	base;
	int		pollsUntilDone;
	uint8	finalStatus;
	uint8	replyBytes[32];
	uint8	replyCount;
	int		delayCalls;
	uint8	lastProtocol;
	uint8	lastAddress;
	uint8	lastCommand;
	uint8	lastWriteData[32];
	uint8	lastWriteCount;
	int		lockDepth;
	int		lockCalls;
	int		unlockCalls;
	int		ioCalls;
	bool	ioWhileUnlocked;
	status_t	lockStatus;
};


static status_t
mock_lock(void* context)
{
	mock_ec* ec = (mock_ec*)context;
	ec->lockCalls++;
	if (ec->lockStatus != B_OK)
		return ec->lockStatus;
	ec->lockDepth++;
	return B_OK;
}


static void
mock_unlock(void* context)
{
	mock_ec* ec = (mock_ec*)context;
	ec->unlockCalls++;
	ec->lockDepth--;
}


static status_t
mock_read_byte(void* context, uint8 address, uint8* value)
{
	mock_ec* ec = (mock_ec*)context;
	ec->ioCalls++;
	if (ec->lockDepth <= 0)
		ec->ioWhileUnlocked = true;
	if (address == (uint8)(ec->base + SBS_REG_PROTOCOL)
		&& ec->regs[address] != 0) {
		if (ec->pollsUntilDone > 0) {
			ec->pollsUntilDone--;
		} else {
			ec->regs[address] = 0;
			ec->regs[ec->base + SBS_REG_STATUS] = ec->finalStatus;
			ec->regs[ec->base + SBS_REG_BLOCK_COUNT] = ec->replyCount;
			for (uint8 i = 0; i < ec->replyCount && i < 32; i++)
				ec->regs[ec->base + SBS_REG_DATA + i] = ec->replyBytes[i];
		}
	}
	*value = ec->regs[address];
	return B_OK;
}


static status_t
mock_write_byte(void* context, uint8 address, uint8 value)
{
	mock_ec* ec = (mock_ec*)context;
	ec->ioCalls++;
	if (ec->lockDepth <= 0)
		ec->ioWhileUnlocked = true;
	ec->regs[address] = value;
	if (address == (uint8)(ec->base + SBS_REG_PROTOCOL))
		ec->lastProtocol = value;
	else if (address == (uint8)(ec->base + SBS_REG_ADDRESS))
		ec->lastAddress = value;
	else if (address == (uint8)(ec->base + SBS_REG_COMMAND))
		ec->lastCommand = value;
	else if (address == (uint8)(ec->base + SBS_REG_BLOCK_COUNT))
		ec->lastWriteCount = value;
	else if (address >= ec->base + SBS_REG_DATA
		&& address < ec->base + SBS_REG_DATA + 32) {
		ec->lastWriteData[address - (ec->base + SBS_REG_DATA)] = value;
	}
	return B_OK;
}


static void
mock_delay_ms(void* context, uint32 /*ms*/)
{
	((mock_ec*)context)->delayCalls++;
}


static void
init_mock_ec(mock_ec* ec, sbs_ec_ops* ops, uint8 base)
{
	memset(ec, 0, sizeof(*ec));
	memset(ops, 0, sizeof(*ops));
	ec->base = base;
	ec->finalStatus = SBS_STATUS_DONE | SBS_STATUS_OK;
	ec->lockStatus = B_OK;
	ops->read_byte = mock_read_byte;
	ops->write_byte = mock_write_byte;
	ops->delay_ms = mock_delay_ms;
	ops->lock = mock_lock;
	ops->unlock = mock_unlock;
	ops->context = ec;
}


static void
test_parse_ec_property()
{
	uint8 base = 0;
	uint8 query = 0;
	CHECK(sbs_parse_ec_property(0x2010, &base, &query)
		&& base == 0x20 && query == 0x10);
	CHECK(sbs_parse_ec_property(0xd805, &base, &query)
		&& base == 0xd8 && query == 0x05);
	CHECK(!sbs_parse_ec_property(0xd900, &base, &query));
	CHECK(!sbs_parse_ec_property(0x10000, &base, &query));
	CHECK(!sbs_parse_ec_property(0x2010, NULL, &query));
	CHECK(!sbs_parse_ec_property(0x2010, &base, NULL));
}


static void
test_smbus_read_and_write()
{
	mock_ec ec;
	sbs_ec_ops ops;
	init_mock_ec(&ec, &ops, 0x20);
	ec.pollsUntilDone = 3;
	ec.replyBytes[0] = 0x34;
	ec.replyBytes[1] = 0x12;
	ec.replyCount = 2;

	uint8 buf[2] = { 0, 0 };
	size_t len = 0;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), &len) == B_OK);
	CHECK(len == 2 && buf[0] == 0x34 && buf[1] == 0x12);
	CHECK(ec.lastAddress == (SBS_ADDR_BATTERY << 1)
		&& ec.lastCommand == SBS_CMD_VOLTAGE
		&& ec.lastProtocol == SBS_PROTO_READ_WORD && ec.delayCalls == 3);

	init_mock_ec(&ec, &ops, 0x20);
	uint8 payload[2] = { 0x01, 0x10 };
	len = 2;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_WRITE_WORD,
		SBS_ADDR_MANAGER, 0x01, payload, sizeof(payload), &len) == B_OK);
	CHECK(ec.lastWriteData[0] == 0x01 && ec.lastWriteData[1] == 0x10
		&& ec.lastProtocol == SBS_PROTO_WRITE_WORD);

	init_mock_ec(&ec, &ops, 0x20);
	uint8 blk[3] = { 'A', 'B', 'C' };
	len = 3;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_WRITE_BLOCK,
		SBS_ADDR_BATTERY, 0x20, blk, sizeof(blk), &len) == B_OK);
	CHECK(ec.lastWriteCount == 3 && memcmp(ec.lastWriteData, "ABC", 3) == 0);
}


static void
test_smbus_errors_and_timeouts()
{
	mock_ec ec;
	sbs_ec_ops ops;
	uint8 buf[2];

	init_mock_ec(&ec, &ops, 0x20);
	CHECK(sbs_smbus_transaction(&ops, 0x20, 0x7f, SBS_ADDR_BATTERY, 0,
		buf, sizeof(buf), NULL) == B_BAD_VALUE);

	ec.regs[0x20 + SBS_REG_PROTOCOL] = SBS_PROTO_READ_WORD;
	ec.pollsUntilDone = 1000;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL) == B_BUSY);

	init_mock_ec(&ec, &ops, 0x20);
	ec.finalStatus = SBS_STATUS_DONE | 0x10;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL)
		== B_IO_ERROR);

	init_mock_ec(&ec, &ops, 0x20);
	ec.pollsUntilDone = 100000;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL)
		== B_TIMED_OUT);
}


static void
test_smbus_read_block_bounds()
{
	mock_ec ec;
	sbs_ec_ops ops;
	init_mock_ec(&ec, &ops, 0x20);
	ec.replyCount = 8;
	memcpy(ec.replyBytes, "bq20z451", 8);

	uint8 buf[32];
	size_t len = 0;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_BLOCK,
		SBS_ADDR_BATTERY, SBS_CMD_DEVICE_NAME, buf, sizeof(buf), &len) == B_OK);
	CHECK(len == 8 && memcmp(buf, "bq20z451", 8) == 0);

	// Full 32-byte block (0x20 must NOT be masked down to 0)
	memset(ec.replyBytes, 'X', 32);
	ec.replyCount = 32;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_BLOCK,
		SBS_ADDR_BATTERY, SBS_CMD_DEVICE_NAME, buf, sizeof(buf), &len) == B_OK);
	CHECK(len == 32 && buf[0] == 'X' && buf[31] == 'X');

	// Malformed count (> 32) and small caller buffer must clamp safely
	ec.replyCount = 0xff;
	uint8 smallBuf[4];
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_BLOCK,
		SBS_ADDR_BATTERY, SBS_CMD_DEVICE_NAME, smallBuf, sizeof(smallBuf),
		&len) == B_OK);
	CHECK(len == 4);
}


static void
test_decode_state_and_scaling()
{
	CHECK(sbs_scale_power10(0) == 1 && sbs_scale_power10(3) == 1000
		&& sbs_scale_power10(15) == 1000);

	sbs_raw_state raw;
	memset(&raw, 0, sizeof(raw));
	raw.spec = 0x0031;
	raw.voltage = 12350;
	raw.current = -1450;
	raw.remaining_capacity = 5200;
	raw.battery_status = SBS_BSTAT_DISCHARGING;

	acpi_battery_info info;
	sbs_decode_battery_info(&raw, &info);
	CHECK(info.state == BATTERY_DISCHARGING && info.current_rate == 1450
		&& info.capacity == 5200 && info.voltage == 12350);

	raw.current = 2100;
	raw.battery_status = 0;
	sbs_decode_battery_info(&raw, &info);
	CHECK(info.state == BATTERY_CHARGING && info.current_rate == 2100);

	raw.current = 0;
	raw.battery_status = SBS_BSTAT_FULLY_CHARGED;
	sbs_decode_battery_info(&raw, &info);
	CHECK(info.state == 0 && info.current_rate == 0);

	// Discharging status bit without a non-zero current reading must still
	// report BATTERY_DISCHARGING (e.g. idle/transient zero-current poll).
	raw.current = 0;
	raw.battery_status = SBS_BSTAT_DISCHARGING;
	sbs_decode_battery_info(&raw, &info);
	CHECK(info.state == BATTERY_DISCHARGING && info.current_rate == 0);

	raw.current = -32768;
	raw.battery_status = SBS_BSTAT_DISCHARGING | SBS_BSTAT_TERM_DISCH;
	sbs_decode_battery_info(&raw, &info);
	CHECK(info.state == (BATTERY_DISCHARGING | BATTERY_CRITICAL_STATE)
		&& info.current_rate == 32768);

	// 10 mWh mode with IPSCALE=1 (x10)
	memset(&raw, 0, sizeof(raw));
	raw.mode = SBS_MODE_CAPACITY_MW;
	raw.spec = 0x1031;
	raw.voltage = 11400;
	raw.current = -100;
	raw.remaining_capacity = 500;
	sbs_decode_battery_info(&raw, &info);
	CHECK(info.state == BATTERY_DISCHARGING && info.voltage == 11400
		&& info.capacity == 50000 && info.current_rate == 11400);
}


static void
test_decode_extended_info()
{
	sbs_raw_info raw;
	memset(&raw, 0, sizeof(raw));
	raw.spec = 0x0031;
	raw.design_capacity = 8440;
	raw.full_charge_capacity = 7120;
	raw.design_voltage = 11260;
	raw.alarm_capacity = 300;
	raw.cycle_count = 412;
	raw.serial_number = 0x1a2b;
	strlcpy(raw.manufacturer, "SMP", sizeof(raw.manufacturer));
	strlcpy(raw.device_name, "bq20z451", sizeof(raw.device_name));
	strlcpy(raw.chemistry, "LION", sizeof(raw.chemistry));

	acpi_extended_battery_info ext;
	sbs_decode_extended_info(&raw, &ext);
	CHECK(ext.power_unit == ACPI_BATTERY_UNIT_MA
		&& ext.design_capacity == 8440 && ext.last_full_charge == 7120
		&& ext.design_voltage == 11260 && ext.design_capacity_warning == 300
		&& ext.cycles == 412 && strcmp(ext.serial_number, "6699") == 0
		&& strcmp(ext.oem_info, "SMP") == 0
		&& strcmp(ext.model_number, "bq20z451") == 0
		&& strcmp(ext.type, "LION") == 0);
}


static void
test_smbus_locking()
{
	mock_ec ec;
	sbs_ec_ops ops;
	uint8 buf[2] = { 0, 0 };

	// Success: lock acquired once, all I/O happens under lock, then unlocked.
	init_mock_ec(&ec, &ops, 0x20);
	ec.replyBytes[0] = 0x11;
	ec.replyBytes[1] = 0x22;
	ec.replyCount = 2;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL) == B_OK);
	CHECK(ec.lockCalls == 1 && ec.unlockCalls == 1 && ec.lockDepth == 0
		&& !ec.ioWhileUnlocked);

	// Busy, IO error, and timeout must all release the lock cleanly.
	init_mock_ec(&ec, &ops, 0x20);
	ec.regs[0x20 + SBS_REG_PROTOCOL] = SBS_PROTO_READ_WORD;
	ec.pollsUntilDone = 1000;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL) == B_BUSY);
	CHECK(ec.lockCalls == 1 && ec.unlockCalls == 1 && ec.lockDepth == 0
		&& !ec.ioWhileUnlocked);

	init_mock_ec(&ec, &ops, 0x20);
	ec.finalStatus = SBS_STATUS_DONE | 0x10;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL)
		== B_IO_ERROR);
	CHECK(ec.lockCalls == 1 && ec.unlockCalls == 1 && ec.lockDepth == 0
		&& !ec.ioWhileUnlocked);

	init_mock_ec(&ec, &ops, 0x20);
	ec.pollsUntilDone = 100000;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL)
		== B_TIMED_OUT);
	CHECK(ec.lockCalls == 1 && ec.unlockCalls == 1 && ec.lockDepth == 0
		&& !ec.ioWhileUnlocked);

	// Lock failure must abort before touching the EC and must not call unlock.
	init_mock_ec(&ec, &ops, 0x20);
	ec.lockStatus = B_TIMED_OUT;
	CHECK(sbs_smbus_transaction(&ops, 0x20, SBS_PROTO_READ_WORD,
		SBS_ADDR_BATTERY, SBS_CMD_VOLTAGE, buf, sizeof(buf), NULL)
		== B_TIMED_OUT);
	CHECK(ec.lockCalls == 1 && ec.unlockCalls == 0 && ec.ioCalls == 0);
}


#define RUN(test) \
	do { \
		sTests++; \
		int before = sFailures; \
		test(); \
		printf("%s %s\n", sFailures == before ? "ok    " : "FAILED", #test); \
	} while (0)


int
main()
{
	RUN(test_parse_ec_property);
	RUN(test_smbus_read_and_write);
	RUN(test_smbus_errors_and_timeouts);
	RUN(test_smbus_read_block_bounds);
	RUN(test_smbus_locking);
	RUN(test_decode_state_and_scaling);
	RUN(test_decode_extended_info);
	printf("%d tests, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
