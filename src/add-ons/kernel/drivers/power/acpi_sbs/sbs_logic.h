/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef ACPI_SBS_LOGIC_H
#define ACPI_SBS_LOGIC_H


#include <SupportDefs.h>
#include <stddef.h>

#include <device/power_managment.h>


// ACPI 13.9 EC-based SMBus Host Controller registers (offsets from _EC base)
enum {
	SBS_REG_PROTOCOL = 0x00,	SBS_REG_STATUS = 0x01,
	SBS_REG_ADDRESS = 0x02,		SBS_REG_COMMAND = 0x03,
	SBS_REG_DATA = 0x04,		SBS_REG_BLOCK_COUNT = 0x24,
	SBS_REG_SPACE_SIZE = 0x28,
};

// ACPI 13.9 SMBus protocol IDs and status flags
enum {
	SBS_PROTO_WRITE_WORD = 0x08,	SBS_PROTO_READ_WORD = 0x09,
	SBS_PROTO_WRITE_BLOCK = 0x0a,	SBS_PROTO_READ_BLOCK = 0x0b,
};

#define SBS_STATUS_DONE			0x80u
#define SBS_STATUS_CODE_MASK	0x1fu
#define SBS_STATUS_OK			0x00u

// Smart Battery System 7-bit SMBus addresses and SBS 1.1 command codes
enum {
	SBS_ADDR_MANAGER = 0x0a,
	SBS_ADDR_BATTERY = 0x0b,
};

enum {
	SBS_CMD_ALARM_CAPACITY = 0x01,	SBS_CMD_BATTERY_MODE = 0x03,
	SBS_CMD_VOLTAGE = 0x09,			SBS_CMD_CURRENT = 0x0a,
	SBS_CMD_AVG_CURRENT = 0x0b,		SBS_CMD_REMAINING_CAP = 0x0f,
	SBS_CMD_FULL_CHARGE_CAP = 0x10,	SBS_CMD_BATTERY_STATUS = 0x16,
	SBS_CMD_CYCLE_COUNT = 0x17,		SBS_CMD_DESIGN_CAP = 0x18,
	SBS_CMD_DESIGN_VOLTAGE = 0x19,	SBS_CMD_SPEC_INFO = 0x1a,
	SBS_CMD_SERIAL_NUMBER = 0x1c,	SBS_CMD_MANUFACTURER = 0x20,
	SBS_CMD_DEVICE_NAME = 0x21,		SBS_CMD_CHEMISTRY = 0x22,
};

#define SBS_MODE_CAPACITY_MW	0x8000u
#define SBS_BSTAT_DISCHARGING	0x0040u
#define SBS_BSTAT_FULLY_CHARGED	0x0020u
#define SBS_BSTAT_TERM_DISCH	0x0800u
#define SBS_BLOCK_MAX			32


// Hardware seam for EC register access (mocked in unit tests).
// Optional lock/unlock hooks hold the EC lock (and ACPI _GLK) across the
// entire multi-register SMBus transaction so AML/GPE accesses cannot
// interleave with it.
typedef struct sbs_ec_ops {
	status_t	(*read_byte)(void* context, uint8 address, uint8* value);
	status_t	(*write_byte)(void* context, uint8 address, uint8 value);
	void		(*delay_ms)(void* context, uint32 ms);
	status_t	(*lock)(void* context);
	void		(*unlock)(void* context);
	void*		context;
} sbs_ec_ops;

typedef struct sbs_raw_state {
	uint16	mode;
	uint16	spec;
	uint16	voltage;
	int16	current;
	uint16	remaining_capacity;
	uint16	battery_status;
} sbs_raw_state;

typedef struct sbs_raw_info {
	uint16	mode;
	uint16	spec;
	uint16	design_capacity;
	uint16	full_charge_capacity;
	uint16	design_voltage;
	uint16	alarm_capacity;
	uint16	cycle_count;
	uint16	serial_number;
	char	manufacturer[SBS_BLOCK_MAX + 1];
	char	device_name[SBS_BLOCK_MAX + 1];
	char	chemistry[SBS_BLOCK_MAX + 1];
} sbs_raw_info;


bool		sbs_parse_ec_property(uint64 ecValue, uint8* baseOffset,
				uint8* queryBit);
status_t	sbs_smbus_transaction(const sbs_ec_ops* ops, uint8 ecBase,
				uint8 protocol, uint8 slaveAddr, uint8 command, uint8* data,
				size_t dataCapacity, size_t* _dataLength);
uint32		sbs_scale_power10(uint8 exponent);
void		sbs_decode_battery_info(const sbs_raw_state* raw,
				acpi_battery_info* out);
void		sbs_decode_extended_info(const sbs_raw_info* raw,
				acpi_extended_battery_info* out);


#endif	// ACPI_SBS_LOGIC_H
