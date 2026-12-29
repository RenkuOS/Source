/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _APPLE_SMC_LOGIC_H
#define _APPLE_SMC_LOGIC_H


#include <stddef.h>
#include <stdint.h>


#define SMC_MAX_FANS			8
#define SMC_MAX_TEMP_SENSORS	64
#define SMC_MAX_POWER_SENSORS	64
#define SMC_MAX_KEYS_SCAN		1024
#define SMC_FAN_LABEL_MAX		16
#define SMC_MAX_SANE_RPM		100000U

// Plausible physical temperature bounds in millidegrees Celsius
#define SMC_MIN_VALID_TEMP_MC	(-40000)
#define SMC_MAX_VALID_TEMP_MC	150000

// Plausible physical power rail upper bound in milliwatts (300 W)
#define SMC_MAX_VALID_POWER_MW	300000U


typedef struct smc_temp_reading {
	char		key[5];
	int32_t		milli_celsius;
	bool		valid;
} smc_temp_reading;


typedef struct smc_power_reading {
	char		key[5];
	uint32_t	milli_watts;
	bool		valid;
} smc_power_reading;


typedef struct smc_fan_reading {
	uint8_t		index;
	char		label[SMC_FAN_LABEL_MAX];
	uint32_t	actual_rpm;
	uint32_t	min_rpm;
	uint32_t	max_rpm;
	uint32_t	target_rpm;
	bool		has_actual;
	bool		has_min;
	bool		has_max;
	bool		has_target;
} smc_fan_reading;


int32_t		smc_decode_sp78(const uint8_t data[2]);
bool		smc_is_valid_temp_mc(int32_t milliCelsius);
uint32_t	smc_decode_fpe2(const uint8_t data[2]);
bool		smc_decode_flt_rpm(const uint8_t data[4], uint32_t* outRpm);
bool		smc_decode_fan_rpm(const char type[4], const uint8_t* data,
				uint8_t length, uint32_t* outRpm);

bool		smc_parse_fan_label(const uint8_t* data, uint8_t length,
				char* outLabel, size_t outSize);
bool		smc_format_fan_key(uint8_t fanIndex, const char suffix[2],
				char outKey[5]);
bool		smc_is_temp_key(const char key[4], const char type[4],
				uint8_t length);
const char*	smc_temp_sensor_label(const char key[4]);
bool		smc_is_power_key(const char key[4], const char type[4],
				uint8_t length);
bool		smc_decode_power_mw(const char type[4], const uint8_t* data,
				uint8_t length, uint32_t* outMw);
const char*	smc_power_sensor_label(const char key[4]);

size_t		smc_format_thermal_report(const smc_temp_reading* readings,
				size_t count, char* buffer, size_t bufferSize);
size_t		smc_format_fans_report(const smc_fan_reading* fans,
				size_t count, char* buffer, size_t bufferSize);
size_t		smc_format_power_report(const smc_power_reading* readings,
				size_t count, char* buffer, size_t bufferSize);


#endif // _APPLE_SMC_LOGIC_H
