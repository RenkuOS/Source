/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "apple_smc_logic.h"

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

#define RUN_TEST(fn) \
	do { \
		sTests++; \
		fn(); \
	} while (0)


static void
test_decode_sp78()
{
	// 47.5 C = 47 * 256 + 128 = 0x2F80
	const uint8_t d1[2] = { 0x2F, 0x80 };
	CHECK(smc_decode_sp78(d1) == 47500);

	// 0.0 C = 0x0000
	const uint8_t d2[2] = { 0x00, 0x00 };
	CHECK(smc_decode_sp78(d2) == 0);

	// 100.25 C = 100 * 256 + 64 = 0x6440
	const uint8_t d3[2] = { 0x64, 0x40 };
	CHECK(smc_decode_sp78(d3) == 100250);

	// -10.5 C = -10.5 * 256 = -2688 = 0xF580
	const uint8_t d4[2] = { 0xF5, 0x80 };
	CHECK(smc_decode_sp78(d4) == -10500);

	// -0.25 C = -64 = 0xFFC0
	const uint8_t d5[2] = { 0xFF, 0xC0 };
	CHECK(smc_decode_sp78(d5) == -250);

	// Max positive: 0x7FFF = 32767 / 256 = 127.996 C -> 127996 mC
	const uint8_t d6[2] = { 0x7F, 0xFF };
	CHECK(smc_decode_sp78(d6) == 127996);

	// Min negative: 0x8000 = -128.0 C
	const uint8_t d7[2] = { 0x80, 0x00 };
	CHECK(smc_decode_sp78(d7) == -128000);

	// Sanity range filter
	CHECK(smc_is_valid_temp_mc(47500));
	CHECK(smc_is_valid_temp_mc(-20000));
	CHECK(smc_is_valid_temp_mc(120000));
	CHECK(!smc_is_valid_temp_mc(0));		// unpopulated/zero sensor
	CHECK(!smc_is_valid_temp_mc(-50000));
	CHECK(!smc_is_valid_temp_mc(160000));
}


static void
test_decode_fpe2()
{
	// 2160 RPM -> 2160 << 2 = 8640 = 0x21C0
	const uint8_t d1[2] = { 0x21, 0xC0 };
	CHECK(smc_decode_fpe2(d1) == 2160);

	// 6156 RPM -> 6156 << 2 = 24624 = 0x6030
	const uint8_t d2[2] = { 0x60, 0x30 };
	CHECK(smc_decode_fpe2(d2) == 6156);

	// 0 RPM
	const uint8_t d3[2] = { 0x00, 0x00 };
	CHECK(smc_decode_fpe2(d3) == 0);

	// Fractional bits truncated cleanly: (2000 << 2) | 3 = 0x1F43 -> 2000
	const uint8_t d4[2] = { 0x1F, 0x43 };
	CHECK(smc_decode_fpe2(d4) == 2000);

	// Max: 0xFFFF -> 16383
	const uint8_t d5[2] = { 0xFF, 0xFF };
	CHECK(smc_decode_fpe2(d5) == 16383);
}


static void
test_decode_flt()
{
	uint32_t rpm = 9999;

	// 2160.0f in IEEE 754 little-endian: 0x45070000 -> { 0x00, 0x00, 0x07, 0x45 }
	const uint8_t f2160[4] = { 0x00, 0x00, 0x07, 0x45 };
	CHECK(smc_decode_flt_rpm(f2160, &rpm));
	CHECK(rpm == 2160);

	// 0.0f: 0x00000000
	const uint8_t f0[4] = { 0x00, 0x00, 0x00, 0x00 };
	CHECK(smc_decode_flt_rpm(f0, &rpm));
	CHECK(rpm == 0);

	// 0.5f (< 1.0f): 0x3F000000 -> 0 RPM
	const uint8_t fhalf[4] = { 0x00, 0x00, 0x00, 0x3F };
	CHECK(smc_decode_flt_rpm(fhalf, &rpm));
	CHECK(rpm == 0);

	// 6200.75f: 0x45C1C600 -> { 0x00, 0xC6, 0xC1, 0x45 } -> 6200
	const uint8_t f6200[4] = { 0x00, 0xC6, 0xC1, 0x45 };
	CHECK(smc_decode_flt_rpm(f6200, &rpm));
	CHECK(rpm == 6200);

	// 1.0f: 0x3F800000 -> 1
	const uint8_t f1[4] = { 0x00, 0x00, 0x80, 0x3F };
	CHECK(smc_decode_flt_rpm(f1, &rpm));
	CHECK(rpm == 1);

	// Negative (-100.0f = 0xC2C80000): rejected
	const uint8_t fneg[4] = { 0x00, 0x00, 0xC8, 0xC2 };
	CHECK(!smc_decode_flt_rpm(fneg, &rpm));

	// +Inf (0x7F800000): rejected
	const uint8_t finf[4] = { 0x00, 0x00, 0x80, 0x7F };
	CHECK(!smc_decode_flt_rpm(finf, &rpm));

	// NaN (0x7FC00000): rejected
	const uint8_t fnan[4] = { 0x00, 0x00, 0xC0, 0x7F };
	CHECK(!smc_decode_flt_rpm(fnan, &rpm));

	// Huge overflow (1e20f = 0x60AD78EC): rejected (> max sane RPM)
	const uint8_t fhuge[4] = { 0xEC, 0x78, 0xAD, 0x60 };
	CHECK(!smc_decode_flt_rpm(fhuge, &rpm));

	// Subnormal positive (0x00000001): 0 RPM
	const uint8_t fsub[4] = { 0x01, 0x00, 0x00, 0x00 };
	CHECK(smc_decode_flt_rpm(fsub, &rpm));
	CHECK(rpm == 0);
}


static void
test_decode_fan_rpm_dispatch()
{
	uint32_t rpm = 0;

	const uint8_t fpe2Data[2] = { 0x1F, 0x40 }; // 2000 RPM
	CHECK(smc_decode_fan_rpm("fpe2", fpe2Data, 2, &rpm));
	CHECK(rpm == 2000);
	CHECK(!smc_decode_fan_rpm("fpe2", fpe2Data, 1, &rpm));
	CHECK(!smc_decode_fan_rpm("fpe2", fpe2Data, 4, &rpm));

	const uint8_t fltData[4] = { 0x00, 0x00, 0x07, 0x45 }; // 2160 RPM
	CHECK(smc_decode_fan_rpm("flt ", fltData, 4, &rpm));
	CHECK(rpm == 2160);
	CHECK(!smc_decode_fan_rpm("flt ", fltData, 2, &rpm));

	CHECK(!smc_decode_fan_rpm("ui16", fpe2Data, 2, &rpm));
	CHECK(!smc_decode_fan_rpm(NULL, fpe2Data, 2, &rpm));
	CHECK(!smc_decode_fan_rpm("fpe2", NULL, 2, &rpm));
}


static void
test_fan_label_and_key()
{
	// Standard 16-byte F0ID payload: 4 metadata bytes + 12-byte ASCII name
	const uint8_t f0id[16] = {
		0x01, 0x00, 0x02, 0x00,
		'L', 'e', 'f', 't', ' ', 's', 'i', 'd', 'e', ' ', ' ', ' '
	};
	char label[32];
	CHECK(smc_parse_fan_label(f0id, sizeof(f0id), label, sizeof(label)));
	CHECK(strcmp(label, "Left side") == 0);

	// Trailing NULs and control chars stripped
	const uint8_t f1id[16] = {
		0x01, 0x00, 0x02, 0x00,
		'R', 'i', 'g', 'h', 't', '\0', 'X', 'Y', 0x7F, ' ', ' ', ' '
	};
	CHECK(smc_parse_fan_label(f1id, sizeof(f1id), label, sizeof(label)));
	CHECK(strcmp(label, "Right") == 0);

	// Too short payload (< 5 bytes)
	const uint8_t shortId[4] = { 0x01, 0x00, 0x02, 0x00 };
	CHECK(!smc_parse_fan_label(shortId, sizeof(shortId), label, sizeof(label)));
	CHECK(label[0] == '\0');

	// Fan key formatting
	char key[5];
	CHECK(smc_format_fan_key(0, "Ac", key));
	CHECK(strcmp(key, "F0Ac") == 0);
	CHECK(smc_format_fan_key(9, "Mx", key));
	CHECK(strcmp(key, "F9Mx") == 0);
	CHECK(!smc_format_fan_key(10, "Ac", key));
	CHECK(!smc_format_fan_key(0, NULL, key));
}


static void
test_temp_key_and_labels()
{
	CHECK(smc_is_temp_key("TC0P", "sp78", 2));
	CHECK(smc_is_temp_key("TB0T", "sp78", 2));
	CHECK(!smc_is_temp_key("F0Ac", "sp78", 2));
	CHECK(!smc_is_temp_key("TC0P", "ui16", 2));
	CHECK(!smc_is_temp_key("TC0P", "sp78", 4));
	CHECK(!smc_is_temp_key("T\x01" "0P", "sp78", 2));

	CHECK(smc_temp_sensor_label("TC0P") != NULL);
	CHECK(smc_temp_sensor_label("TB0T") != NULL);
	CHECK(smc_temp_sensor_label("Th1H") != NULL);
	CHECK(smc_temp_sensor_label("TZ9Z") == NULL);
}


static void
test_format_thermal_report()
{
	smc_temp_reading readings[4];
	memset(readings, 0, sizeof(readings));

	memcpy(readings[0].key, "TC0P", 5);
	readings[0].milli_celsius = 47500;
	readings[0].valid = true;

	memcpy(readings[1].key, "Th1H", 5);
	readings[1].milli_celsius = 52300;
	readings[1].valid = true;

	// Invalid / disconnected sensor should be skipped
	memcpy(readings[2].key, "TG0P", 5);
	readings[2].milli_celsius = 0;
	readings[2].valid = false;

	// Negative temperature formatting
	memcpy(readings[3].key, "TZ9Z", 5);
	readings[3].milli_celsius = -5500;
	readings[3].valid = true;

	char buf[512];
	size_t len = smc_format_thermal_report(readings, 4, buf, sizeof(buf));
	CHECK(len > 0 && len < sizeof(buf));
	CHECK(strstr(buf, "Current Temperature: 52.3 C\n") != NULL);
	CHECK(strstr(buf, "TC0P (CPU Proximity): 47.5 C\n") != NULL);
	CHECK(strstr(buf, "Th1H (Fin Stack 1): 52.3 C\n") != NULL);
	CHECK(strstr(buf, "TG0P") == NULL);
	CHECK(strstr(buf, "TZ9Z: -5.5 C\n") != NULL);

	// Small buffer truncation safety
	char tiny[16];
	size_t tinyLen = smc_format_thermal_report(readings, 4, tiny, sizeof(tiny));
	CHECK(tinyLen < sizeof(tiny));
	CHECK(tiny[tinyLen] == '\0');

	// Empty list
	size_t emptyLen = smc_format_thermal_report(readings, 0, buf, sizeof(buf));
	CHECK(emptyLen == 0);
	CHECK(buf[0] == '\0');
}


static void
test_format_fans_report()
{
	smc_fan_reading fans[2];
	memset(fans, 0, sizeof(fans));

	fans[0].index = 0;
	snprintf(fans[0].label, sizeof(fans[0].label), "%s", "Left side");
	fans[0].actual_rpm = 2160;
	fans[0].min_rpm = 2160;
	fans[0].max_rpm = 6156;
	fans[0].target_rpm = 2160;
	fans[0].has_actual = true;
	fans[0].has_min = true;
	fans[0].has_max = true;
	fans[0].has_target = true;

	fans[1].index = 1;
	fans[1].label[0] = '\0';
	fans[1].actual_rpm = 2001;
	fans[1].has_actual = true;

	char buf[512];
	size_t len = smc_format_fans_report(fans, 2, buf, sizeof(buf));
	CHECK(len > 0 && len < sizeof(buf));
	CHECK(strstr(buf,
		"Fan 0 (Left side): 2160 RPM (min 2160, max 6156, target 2160)\n") != NULL);
	CHECK(strstr(buf, "Fan 1: 2001 RPM\n") != NULL);

	// Truncation safety
	char tiny[12];
	size_t tinyLen = smc_format_fans_report(fans, 2, tiny, sizeof(tiny));
	CHECK(tinyLen < sizeof(tiny));
	CHECK(tiny[tinyLen] == '\0');
}


int
main()
{
	RUN_TEST(test_decode_sp78);
	RUN_TEST(test_decode_fpe2);
	RUN_TEST(test_decode_flt);
	RUN_TEST(test_decode_fan_rpm_dispatch);
	RUN_TEST(test_fan_label_and_key);
	RUN_TEST(test_temp_key_and_labels);
	RUN_TEST(test_format_thermal_report);
	RUN_TEST(test_format_fans_report);

	printf("AppleSmcTest: %d tests run, %d failures\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
