/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure Apple SMC key decoding and report-formatting helpers.
 * No kernel or floating-point instructions are used so this module is safe
 * in kernel context and unit-testable on the host.
 */


#include "apple_smc_logic.h"

#include <stdio.h>
#include <string.h>


typedef struct smc_temp_label_entry {
	const char*	key;
	const char*	label;
} smc_temp_label_entry;


static const smc_temp_label_entry kTempSensorLabels[] = {
	{ "TA0P", "Ambient" },
	{ "TA1P", "Ambient 2" },
	{ "TB0T", "Battery" },
	{ "TB1T", "Battery 1" },
	{ "TB2T", "Battery 2" },
	{ "TC0C", "CPU Core 0" },
	{ "TC0D", "CPU Die" },
	{ "TC0E", "CPU Die" },
	{ "TC0F", "CPU Die" },
	{ "TC0H", "CPU Heatsink" },
	{ "TC0P", "CPU Proximity" },
	{ "TC1C", "CPU Core 1" },
	{ "TC2C", "CPU Core 2" },
	{ "TC3C", "CPU Core 3" },
	{ "TCGC", "CPU Graphics" },
	{ "TCSA", "CPU System Agent" },
	{ "TG0D", "GPU Die" },
	{ "TG0H", "GPU Heatsink" },
	{ "TG0P", "GPU Proximity" },
	{ "TH0P", "Drive Bay" },
	{ "TM0P", "Memory Proximity" },
	{ "TM0S", "Memory Slot" },
	{ "TW0P", "Wireless" },
	{ "Th1H", "Fin Stack 1" },
	{ "Th2H", "Fin Stack 2" },
	{ "Tp0P", "Power Supply" },
	{ "Ts0P", "Palm Rest" },
	{ "Ts1P", "Palm Rest 2" },
	{ NULL, NULL }
};


static const smc_temp_label_entry kPowerSensorLabels[] = {
	{ "PSTR", "System Total" },
	{ "PDTR", "DC In" },
	{ "PB0R", "Battery" },
	{ "PPBR", "Battery" },
	{ "PCPC", "CPU Package" },
	{ "PCPG", "CPU Graphics" },
	{ "PCPR", "CPU Package Total" },
	{ "PCPT", "CPU Package" },
	{ "PC0C", "CPU Core" },
	{ "PC0R", "CPU Computing" },
	{ "PCAM", "CPU Core" },
	{ "PG0R", "GPU" },
	{ "PG0C", "GPU Core" },
	{ "PGTR", "GPU Total" },
	{ "PM0R", "Memory" },
	{ "PN0R", "Platform" },
	{ "PS0R", "System" },
	{ "PH0R", "Storage" },
	{ "PL0R", "Display Backlight" },
	{ "PDBR", "Display Backlight" },
	{ NULL, NULL }
};


static bool
is_printable_ascii(uint8_t byte)
{
	return byte >= 0x20 && byte <= 0x7E;
}


int32_t
smc_decode_sp78(const uint8_t data[2])
{
	int16_t raw = (int16_t)(((uint16_t)data[0] << 8) | (uint16_t)data[1]);
	int32_t scaled = (int32_t)raw * 1000;
	if (scaled >= 0)
		return (scaled + 128) / 256;
	return (scaled - 128) / 256;
}


bool
smc_is_valid_temp_mc(int32_t milliCelsius)
{
	return milliCelsius != 0
		&& milliCelsius >= SMC_MIN_VALID_TEMP_MC
		&& milliCelsius <= SMC_MAX_VALID_TEMP_MC;
}


uint32_t
smc_decode_fpe2(const uint8_t data[2])
{
	uint16_t raw = (uint16_t)(((uint16_t)data[0] << 8) | (uint16_t)data[1]);
	return (uint32_t)(raw >> 2);
}


bool
smc_decode_flt_rpm(const uint8_t data[4], uint32_t* outRpm)
{
	if (data == NULL || outRpm == NULL)
		return false;

	uint32_t bits = (uint32_t)data[0]
		| ((uint32_t)data[1] << 8)
		| ((uint32_t)data[2] << 16)
		| ((uint32_t)data[3] << 24);

	uint32_t sign = bits >> 31;
	uint32_t exp = (bits >> 23) & 0xFFU;
	uint32_t frac = bits & 0x7FFFFFU;

	if (exp == 0xFFU)
		return false;
	if (exp == 0) {
		if (sign != 0 && frac != 0)
			return false;
		*outRpm = 0;
		return true;
	}
	if (sign != 0)
		return false;

	int32_t unbiased = (int32_t)exp - 127;
	if (unbiased < 0) {
		*outRpm = 0;
		return true;
	}
	if (unbiased > 20)
		return false;

	uint32_t mantissa = 0x800000U | frac;
	uint32_t rpm = mantissa >> (23 - unbiased);
	if (rpm > SMC_MAX_SANE_RPM)
		return false;

	*outRpm = rpm;
	return true;
}


bool
smc_decode_fan_rpm(const char type[4], const uint8_t* data, uint8_t length,
	uint32_t* outRpm)
{
	if (type == NULL || data == NULL || outRpm == NULL)
		return false;

	if (memcmp(type, "fpe2", 4) == 0) {
		if (length != 2)
			return false;
		*outRpm = smc_decode_fpe2(data);
		return true;
	}

	if (memcmp(type, "flt ", 4) == 0) {
		if (length != 4)
			return false;
		return smc_decode_flt_rpm(data, outRpm);
	}

	return false;
}


bool
smc_parse_fan_label(const uint8_t* data, uint8_t length, char* outLabel,
	size_t outSize)
{
	if (outLabel == NULL || outSize == 0)
		return false;
	outLabel[0] = '\0';

	// Apple SMC F%dID payload has 4 metadata bytes followed by up to 12
	// ASCII label bytes.
	if (data == NULL || length <= 4)
		return false;

	size_t count = 0;
	for (uint8_t i = 4; i < length && count + 1 < outSize; i++) {
		if (data[i] == '\0')
			break;
		if (!is_printable_ascii(data[i]))
			continue;
		outLabel[count++] = (char)data[i];
	}

	// Trim trailing spaces
	while (count > 0 && outLabel[count - 1] == ' ')
		count--;
	outLabel[count] = '\0';
	return count > 0;
}


bool
smc_format_fan_key(uint8_t fanIndex, const char suffix[2], char outKey[5])
{
	if (fanIndex > 9 || suffix == NULL || outKey == NULL)
		return false;
	if (!is_printable_ascii((uint8_t)suffix[0])
		|| !is_printable_ascii((uint8_t)suffix[1])) {
		return false;
	}

	outKey[0] = 'F';
	outKey[1] = (char)('0' + fanIndex);
	outKey[2] = suffix[0];
	outKey[3] = suffix[1];
	outKey[4] = '\0';
	return true;
}


bool
smc_is_temp_key(const char key[4], const char type[4], uint8_t length)
{
	if (key == NULL || type == NULL || length != 2)
		return false;
	if (key[0] != 'T')
		return false;
	if (memcmp(type, "sp78", 4) != 0)
		return false;

	for (int i = 1; i < 4; i++) {
		if (!is_printable_ascii((uint8_t)key[i]))
			return false;
	}
	return true;
}


const char*
smc_temp_sensor_label(const char key[4])
{
	if (key == NULL)
		return NULL;

	for (size_t i = 0; kTempSensorLabels[i].key != NULL; i++) {
		if (memcmp(kTempSensorLabels[i].key, key, 4) == 0)
			return kTempSensorLabels[i].label;
	}
	return NULL;
}


static void
format_temp_tenths(int32_t milliCelsius, char* out, size_t outSize)
{
	bool negative = milliCelsius < 0;
	uint32_t absMc = negative
		? (uint32_t)(-(int64_t)milliCelsius)
		: (uint32_t)milliCelsius;
	uint32_t tenths = (absMc + 50U) / 100U;
	uint32_t whole = tenths / 10U;
	uint32_t frac = tenths % 10U;

	snprintf(out, outSize, "%s%u.%u C",
		(negative && tenths > 0) ? "-" : "",
		(unsigned)whole, (unsigned)frac);
}


static size_t
append_formatted(size_t bufferSize, size_t offset, int written)
{
	if (written < 0)
		return offset;
	if ((size_t)written >= bufferSize - offset)
		return bufferSize - 1;
	return offset + (size_t)written;
}


size_t
smc_format_thermal_report(const smc_temp_reading* readings, size_t count,
	char* buffer, size_t bufferSize)
{
	if (buffer == NULL || bufferSize == 0)
		return 0;
	buffer[0] = '\0';

	if (readings == NULL || count == 0)
		return 0;

	bool hasMax = false;
	int32_t maxMilliC = 0;
	for (size_t i = 0; i < count; i++) {
		if (!readings[i].valid)
			continue;
		if (!hasMax || readings[i].milli_celsius > maxMilliC) {
			maxMilliC = readings[i].milli_celsius;
			hasMax = true;
		}
	}

	if (!hasMax)
		return 0;

	size_t length = 0;
	char tempText[24];
	format_temp_tenths(maxMilliC, tempText, sizeof(tempText));
	length = append_formatted(bufferSize, length,
		snprintf(buffer + length, bufferSize - length,
			"  Current Temperature: %s\n", tempText));

	for (size_t i = 0; i < count && length + 1 < bufferSize; i++) {
		if (!readings[i].valid)
			continue;
		format_temp_tenths(readings[i].milli_celsius, tempText,
			sizeof(tempText));
		const char* label = smc_temp_sensor_label(readings[i].key);
		int written;
		if (label != NULL) {
			written = snprintf(buffer + length, bufferSize - length,
				"  %.4s (%s): %s\n", readings[i].key, label, tempText);
		} else {
			written = snprintf(buffer + length, bufferSize - length,
				"  %.4s: %s\n", readings[i].key, tempText);
		}
		length = append_formatted(bufferSize, length, written);
	}

	buffer[length] = '\0';
	return length;
}


size_t
smc_format_fans_report(const smc_fan_reading* fans, size_t count,
	char* buffer, size_t bufferSize)
{
	if (buffer == NULL || bufferSize == 0)
		return 0;
	buffer[0] = '\0';

	if (fans == NULL || count == 0)
		return 0;

	size_t length = 0;
	for (size_t i = 0; i < count && length + 1 < bufferSize; i++) {
		const smc_fan_reading* fan = &fans[i];
		if (!fan->has_actual)
			continue;

		int written;
		if (fan->label[0] != '\0') {
			written = snprintf(buffer + length, bufferSize - length,
				"  Fan %u (%s): %u RPM", (unsigned)fan->index, fan->label,
				(unsigned)fan->actual_rpm);
		} else {
			written = snprintf(buffer + length, bufferSize - length,
				"  Fan %u: %u RPM", (unsigned)fan->index,
				(unsigned)fan->actual_rpm);
		}
		length = append_formatted(bufferSize, length, written);

		if (fan->has_min || fan->has_max || fan->has_target) {
			bool first = true;
			length = append_formatted(bufferSize, length,
				snprintf(buffer + length, bufferSize - length, " ("));
			if (fan->has_min) {
				length = append_formatted(bufferSize, length,
					snprintf(buffer + length, bufferSize - length,
						"%smin %u", first ? "" : ", ",
						(unsigned)fan->min_rpm));
				first = false;
			}
			if (fan->has_max) {
				length = append_formatted(bufferSize, length,
					snprintf(buffer + length, bufferSize - length,
						"%smax %u", first ? "" : ", ",
						(unsigned)fan->max_rpm));
				first = false;
			}
			if (fan->has_target) {
				length = append_formatted(bufferSize, length,
					snprintf(buffer + length, bufferSize - length,
						"%starget %u", first ? "" : ", ",
						(unsigned)fan->target_rpm));
			}
			length = append_formatted(bufferSize, length,
				snprintf(buffer + length, bufferSize - length, ")"));
		}

		length = append_formatted(bufferSize, length,
			snprintf(buffer + length, bufferSize - length, "\n"));
	}

	buffer[length] = '\0';
	return length;
}


static bool
smc_decode_signed_fp_mw(const uint8_t data[2], uint8_t fracBits,
	uint32_t* outMw)
{
	int16_t raw = (int16_t)(((uint16_t)data[0] << 8) | (uint16_t)data[1]);
	if (raw < 0)
		return false;
	uint32_t half = 1U << (fracBits - 1);
	uint32_t mw = ((uint32_t)raw * 1000U + half) >> fracBits;
	if (mw > SMC_MAX_VALID_POWER_MW)
		return false;
	*outMw = mw;
	return true;
}


static bool
smc_decode_flt_mw(const uint8_t data[4], uint32_t* outMw)
{
	uint32_t bits = (uint32_t)data[0]
		| ((uint32_t)data[1] << 8)
		| ((uint32_t)data[2] << 16)
		| ((uint32_t)data[3] << 24);

	uint32_t sign = bits >> 31;
	uint32_t exp = (bits >> 23) & 0xFFU;
	uint32_t frac = bits & 0x7FFFFFU;

	if (exp == 0xFFU)
		return false;
	if (exp == 0) {
		if (sign != 0 && frac != 0)
			return false;
		*outMw = 0;
		return true;
	}
	if (sign != 0)
		return false;

	int32_t unbiased = (int32_t)exp - 127;
	if (unbiased < -14) {
		*outMw = 0;
		return true;
	}
	if (unbiased > 9)
		return false;

	uint64_t mantissa = 0x800000ULL | frac;
	uint64_t scaled = mantissa * 1000ULL;
	int32_t shift = 23 - unbiased;
	uint64_t half = 1ULL << (shift - 1);
	uint64_t mw = (scaled + half) >> shift;
	if (mw > SMC_MAX_VALID_POWER_MW)
		return false;

	*outMw = (uint32_t)mw;
	return true;
}


bool
smc_is_power_key(const char key[4], const char type[4], uint8_t length)
{
	if (key == NULL || type == NULL)
		return false;
	if (key[0] != 'P')
		return false;

	for (int i = 1; i < 4; i++) {
		if (!is_printable_ascii((uint8_t)key[i]))
			return false;
	}

	if (memcmp(type, "flt ", 4) == 0)
		return length == 4;

	if (length != 2)
		return false;

	return memcmp(type, "sp78", 4) == 0
		|| memcmp(type, "sp87", 4) == 0
		|| memcmp(type, "sp96", 4) == 0
		|| memcmp(type, "fp88", 4) == 0;
}


bool
smc_decode_power_mw(const char type[4], const uint8_t* data, uint8_t length,
	uint32_t* outMw)
{
	if (type == NULL || data == NULL || outMw == NULL)
		return false;

	if (memcmp(type, "flt ", 4) == 0) {
		if (length != 4)
			return false;
		return smc_decode_flt_mw(data, outMw);
	}

	if (length != 2)
		return false;

	if (memcmp(type, "sp78", 4) == 0)
		return smc_decode_signed_fp_mw(data, 8, outMw);
	if (memcmp(type, "sp87", 4) == 0)
		return smc_decode_signed_fp_mw(data, 7, outMw);
	if (memcmp(type, "sp96", 4) == 0)
		return smc_decode_signed_fp_mw(data, 6, outMw);
	if (memcmp(type, "fp88", 4) == 0) {
		uint16_t raw = (uint16_t)(((uint16_t)data[0] << 8) | (uint16_t)data[1]);
		uint32_t mw = ((uint32_t)raw * 1000U + 128U) >> 8;
		if (mw > SMC_MAX_VALID_POWER_MW)
			return false;
		*outMw = mw;
		return true;
	}

	return false;
}


const char*
smc_power_sensor_label(const char key[4])
{
	if (key == NULL)
		return NULL;

	for (size_t i = 0; kPowerSensorLabels[i].key != NULL; i++) {
		if (memcmp(kPowerSensorLabels[i].key, key, 4) == 0)
			return kPowerSensorLabels[i].label;
	}
	return NULL;
}


size_t
smc_format_power_report(const smc_power_reading* readings, size_t count,
	char* buffer, size_t bufferSize)
{
	if (buffer == NULL || bufferSize == 0)
		return 0;
	buffer[0] = '\0';

	if (readings == NULL || count == 0)
		return 0;

	size_t length = 0;
	for (size_t i = 0; i < count && length + 1 < bufferSize; i++) {
		if (!readings[i].valid)
			continue;

		uint64_t centiWatts = ((uint64_t)readings[i].milli_watts + 5ULL) / 10ULL;
		uint64_t whole = centiWatts / 100ULL;
		uint64_t frac = centiWatts % 100ULL;
		const char* label = smc_power_sensor_label(readings[i].key);

		int written;
		if (label != NULL) {
			written = snprintf(buffer + length, bufferSize - length,
				"  %.4s (%s): %llu.%02llu W\n", readings[i].key, label,
				(unsigned long long)whole, (unsigned long long)frac);
		} else {
			written = snprintf(buffer + length, bufferSize - length,
				"  %.4s: %llu.%02llu W\n", readings[i].key,
				(unsigned long long)whole, (unsigned long long)frac);
		}
		length = append_formatted(bufferSize, length, written);
	}

	buffer[length] = '\0';
	return length;
}
