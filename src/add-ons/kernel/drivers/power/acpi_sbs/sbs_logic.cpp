/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure protocol and decoding logic for the ACPI 13.9 EC-based SMBus Host
 * Controller (ACPI0001) and Smart Battery Subsystem (ACPI0002).
 *
 * Register layout and Smart Battery Data Specification 1.1 command numbers
 * were checked against the ACPI specification and Linux's drivers/acpi/sbshc.c
 * and drivers/acpi/sbs.c; no code was taken from Linux.
 */


#include "sbs_logic.h"

#include <stdio.h>
#include <string.h>


static const uint32 kSmbusPollLimit = 500;
static const uint32 kPower10Table[4] = { 1, 10, 100, 1000 };


bool
sbs_parse_ec_property(uint64 ecValue, uint8* baseOffset, uint8* queryBit)
{
	if (baseOffset == NULL || queryBit == NULL || ecValue > 0xffff)
		return false;

	uint32 base = (uint32)((ecValue >> 8) & 0xff);
	if (base + SBS_REG_SPACE_SIZE > 256)
		return false;

	*baseOffset = (uint8)base;
	*queryBit = (uint8)(ecValue & 0xff);
	return true;
}


static status_t
sbs_smbus_transaction_locked(const sbs_ec_ops* ops, uint8 ecBase,
	uint8 protocol, uint8 slaveAddr, uint8 command, uint8* data,
	size_t dataCapacity, size_t* _dataLength)
{
	bool isRead;
	switch (protocol) {
		case SBS_PROTO_WRITE_WORD:
		case SBS_PROTO_WRITE_BLOCK:
			isRead = false;
			break;
		case SBS_PROTO_READ_WORD:
		case SBS_PROTO_READ_BLOCK:
			isRead = true;
			break;
		default:
			return B_BAD_VALUE;
	}

	uint8 protoReg = 0;
	status_t status = ops->read_byte(ops->context,
		(uint8)(ecBase + SBS_REG_PROTOCOL), &protoReg);
	if (status != B_OK)
		return status;
	if (protoReg != 0)
		return B_BUSY;

	status = ops->write_byte(ops->context, (uint8)(ecBase + SBS_REG_COMMAND),
		command);
	if (status != B_OK)
		return status;

	if (!isRead) {
		size_t writeLen = protocol == SBS_PROTO_WRITE_WORD
			? 2 : (_dataLength != NULL ? *_dataLength : 0);
		if (writeLen > SBS_BLOCK_MAX || writeLen > dataCapacity
			|| (writeLen > 0 && data == NULL)) {
			return B_BAD_VALUE;
		}
		if (protocol == SBS_PROTO_WRITE_BLOCK) {
			status = ops->write_byte(ops->context,
				(uint8)(ecBase + SBS_REG_BLOCK_COUNT), (uint8)writeLen);
			if (status != B_OK)
				return status;
		}
		for (size_t i = 0; i < writeLen; i++) {
			status = ops->write_byte(ops->context,
				(uint8)(ecBase + SBS_REG_DATA + i), data[i]);
			if (status != B_OK)
				return status;
		}
	}

	status = ops->write_byte(ops->context, (uint8)(ecBase + SBS_REG_ADDRESS),
		(uint8)(slaveAddr << 1));
	if (status == B_OK) {
		status = ops->write_byte(ops->context,
			(uint8)(ecBase + SBS_REG_PROTOCOL), protocol);
	}
	if (status != B_OK)
		return status;

	for (uint32 poll = 0; poll < kSmbusPollLimit; poll++) {
		status = ops->read_byte(ops->context,
			(uint8)(ecBase + SBS_REG_PROTOCOL), &protoReg);
		if (status != B_OK)
			return status;
		if (protoReg == 0)
			break;
		if (ops->delay_ms != NULL)
			ops->delay_ms(ops->context, 1);
	}
	if (protoReg != 0)
		return B_TIMED_OUT;

	uint8 statusReg = 0;
	status = ops->read_byte(ops->context, (uint8)(ecBase + SBS_REG_STATUS),
		&statusReg);
	if (status != B_OK)
		return status;
	if ((statusReg & SBS_STATUS_DONE) == 0
		|| (statusReg & SBS_STATUS_CODE_MASK) != SBS_STATUS_OK) {
		return B_IO_ERROR;
	}
	if (!isRead)
		return B_OK;

	size_t rawCount = 2;
	if (protocol == SBS_PROTO_READ_BLOCK) {
		uint8 countByte = 0;
		status = ops->read_byte(ops->context,
			(uint8)(ecBase + SBS_REG_BLOCK_COUNT), &countByte);
		if (status != B_OK)
			return status;
		rawCount = countByte > SBS_BLOCK_MAX ? SBS_BLOCK_MAX : countByte;
	}

	size_t toRead = rawCount < dataCapacity ? rawCount : dataCapacity;
	if (toRead > 0 && data == NULL)
		return B_BAD_VALUE;
	for (size_t i = 0; i < toRead; i++) {
		status = ops->read_byte(ops->context,
			(uint8)(ecBase + SBS_REG_DATA + i), &data[i]);
		if (status != B_OK)
			return status;
	}
	if (_dataLength != NULL)
		*_dataLength = toRead;
	return B_OK;
}


status_t
sbs_smbus_transaction(const sbs_ec_ops* ops, uint8 ecBase, uint8 protocol,
	uint8 slaveAddr, uint8 command, uint8* data, size_t dataCapacity,
	size_t* _dataLength)
{
	if (ops == NULL || ops->read_byte == NULL || ops->write_byte == NULL)
		return B_BAD_VALUE;
	if ((uint32)ecBase + SBS_REG_SPACE_SIZE > 256)
		return B_BAD_VALUE;

	if (ops->lock != NULL) {
		status_t lockStatus = ops->lock(ops->context);
		if (lockStatus != B_OK)
			return lockStatus;
	}

	status_t status = sbs_smbus_transaction_locked(ops, ecBase, protocol,
		slaveAddr, command, data, dataCapacity, _dataLength);

	if (ops->unlock != NULL)
		ops->unlock(ops->context);

	return status;
}


uint32
sbs_scale_power10(uint8 exponent)
{
	return kPower10Table[exponent > 3 ? 3 : exponent];
}


static uint32
sbs_cap_scale(uint16 mode, uint16 spec)
{
	return ((mode & SBS_MODE_CAPACITY_MW) != 0 ? 10u : 1u)
		* sbs_scale_power10((uint8)((spec >> 12) & 0x0f));
}


void
sbs_decode_battery_info(const sbs_raw_state* raw, acpi_battery_info* out)
{
	memset(out, 0, sizeof(*out));
	if (raw == NULL)
		return;

	bool mwMode = (raw->mode & SBS_MODE_CAPACITY_MW) != 0;
	uint32 vScale = sbs_scale_power10((uint8)((raw->spec >> 8) & 0x0f));
	uint32 ipScale = sbs_scale_power10((uint8)((raw->spec >> 12) & 0x0f));

	if (raw->current < 0)
		out->state = BATTERY_DISCHARGING;
	else if (raw->current > 0)
		out->state = BATTERY_CHARGING;
	else if ((raw->battery_status & SBS_BSTAT_DISCHARGING) != 0)
		out->state = BATTERY_DISCHARGING;
	if ((raw->battery_status & SBS_BSTAT_TERM_DISCH) != 0)
		out->state |= BATTERY_CRITICAL_STATE;

	uint32 voltageMv = (uint32)raw->voltage * vScale;
	uint32 absCurrent = raw->current < 0
		? (uint32)(-(int32)raw->current) : (uint32)raw->current;
	uint64 rateMa = (uint64)absCurrent * ipScale;

	out->voltage = voltageMv;
	out->capacity = (uint32)((uint64)raw->remaining_capacity
		* sbs_cap_scale(raw->mode, raw->spec));
	if (mwMode) {
		uint64 rateMw = (rateMa * voltageMv) / 1000;
		out->current_rate = rateMw > UINT32_MAX ? UINT32_MAX : (uint32)rateMw;
	} else {
		out->current_rate = (uint32)rateMa;
	}
}


void
sbs_decode_extended_info(const sbs_raw_info* raw,
	acpi_extended_battery_info* out)
{
	memset(out, 0, sizeof(*out));
	if (raw == NULL)
		return;

	bool mwMode = (raw->mode & SBS_MODE_CAPACITY_MW) != 0;
	uint32 vScale = sbs_scale_power10((uint8)((raw->spec >> 8) & 0x0f));
	uint32 capScale = sbs_cap_scale(raw->mode, raw->spec);

	out->power_unit = mwMode ? ACPI_BATTERY_UNIT_MW : ACPI_BATTERY_UNIT_MA;
	out->revision = ACPI_BATTERY_REVISION_1;
	out->technology = 1;
	out->design_capacity = (uint32)((uint64)raw->design_capacity * capScale);
	out->last_full_charge
		= (uint32)((uint64)raw->full_charge_capacity * capScale);
	out->design_voltage = (uint32)raw->design_voltage * vScale;
	out->design_capacity_warning
		= (uint32)((uint64)raw->alarm_capacity * capScale);
	out->cycles = raw->cycle_count;

	snprintf(out->serial_number, sizeof(out->serial_number), "%u",
		(unsigned)raw->serial_number);
	strlcpy(out->oem_info, raw->manufacturer, sizeof(out->oem_info));
	strlcpy(out->model_number, raw->device_name, sizeof(out->model_number));
	strlcpy(out->type, raw->chemistry, sizeof(out->type));
}
