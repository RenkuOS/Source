/*
 * Copyright 2005-2007, Axel Dörfler, axeld@pinc-software.de
 * Copyright 2003, Jeff Ward, jeff@r2d2.stcloudstate.edu. All rights reserved.
 *
 * Distributed under the terms of the MIT License.
 */


#include <arch/real_time_clock.h>
#include <arch/x86/timer.h>
#include <boot/kernel_args.h>

#include <real_time_clock.h>
#include <real_time_data.h>

#include <ACPI.h>
#include <debug.h>

#include "acpi.h"


#define CMOS_ADDR_PORT 0x70
#define CMOS_DATA_PORT 0x71

#define CMOS_SECOND_ALARM	0x01
#define CMOS_MINUTE_ALARM	0x03
#define CMOS_HOUR_ALARM		0x05
#define CMOS_STATUS_B		0x0b
#define CMOS_STATUS_C		0x0c

#define CMOS_ALARM_INTERRUPT_ENABLE	0x20
	// in status register B
#define CMOS_ALARM_FLAG				0x20
	// in status register C

typedef struct	{
	uint8 second;
	uint8 minute;
	uint8 hour;
	uint8 day;
	uint8 month;
	uint8 year;
	uint8 century;
} cmos_time;


static uint32
bcd_to_int(uint8 bcd)
{
	uint32 numl;
	uint32 numh;

	numl = bcd & 0x0f;
	numh = (bcd & 0xf0) >> 4;

	return numh * 10 + numl;
}


static uint8
int_to_bcd(uint32 number)
{
	uint8 low;
	uint8 high;

	if (number > 99)
		return 0;

	high = number / 10;
	low = number % 10;

	return (high << 4) | low;
}


static int
same_time(const cmos_time *time1, const cmos_time *time2)
{
	return time1->second == time2->second
		&& time1->minute == time2->minute
		&& time1->hour == time2->hour
		&& time1->day == time2->day
		&& time1->month == time2->month
		&& time1->year == time2->year
		&& time1->century == time2->century;
}


static uint8
cmos_read(uint8 addr)
{
	int waitTime = 10000;

	// Wait until bit 7 of Status Register A (indicating whether or not an update is in
	// progress) is clear if we are reading one of the clock data registers...
	if (addr < 0x0a) {
		out8(0x0a, CMOS_ADDR_PORT);
		while ((in8(CMOS_DATA_PORT) & 0x80) && --waitTime);
	}

	// then read the value.
	out8(addr, CMOS_ADDR_PORT);
	return in8(CMOS_DATA_PORT);
}


static void
cmos_write(uint8 addr, uint8 data)
{
	out8(addr, CMOS_ADDR_PORT);
	out8(data, CMOS_DATA_PORT);
}


static void
set_24_hour_mode(void)
{
	uint8 status_b;

	status_b = cmos_read(0x0b);
	status_b |= 0x02;
	cmos_write(0x0b, status_b);
}


static void
read_cmos_clock(cmos_time *cmos)
{
	set_24_hour_mode();

	cmos->century = cmos_read(0x32);
	cmos->year = cmos_read(0x09);
	cmos->month = cmos_read(0x08);
	cmos->day = cmos_read(0x07);
	cmos->hour = cmos_read(0x04);
	cmos->minute = cmos_read(0x02);
	cmos->second = cmos_read(0x00);
}


static void
write_cmos_clock(cmos_time *cmos)
{
	set_24_hour_mode();

	cmos_write(0x32, cmos->century);
	cmos_write(0x09, cmos->year);
	cmos_write(0x08, cmos->month);
	cmos_write(0x07, cmos->day);
	cmos_write(0x04, cmos->hour);
	cmos_write(0x02, cmos->minute);
	cmos_write(0x00, cmos->second);
}


static uint32
cmos_to_secs(const cmos_time *cmos)
{
	struct tm t;
	t.tm_year = bcd_to_int(cmos->century) * 100 + bcd_to_int(cmos->year)
		- RTC_EPOCH_BASE_YEAR;
	t.tm_mon = bcd_to_int(cmos->month) - 1;
	t.tm_mday = bcd_to_int(cmos->day);
	t.tm_hour = bcd_to_int(cmos->hour);
	t.tm_min = bcd_to_int(cmos->minute);
	t.tm_sec = bcd_to_int(cmos->second);

	return rtc_tm_to_secs(&t);
}


static void
secs_to_cmos(uint64 seconds, cmos_time *cmos)
{
	int wholeYear;

	struct tm t;
	rtc_secs_to_tm(seconds, &t);

	wholeYear = t.tm_year + RTC_EPOCH_BASE_YEAR;

	cmos->century = int_to_bcd(wholeYear / 100);
	cmos->year = int_to_bcd(wholeYear % 100);
	cmos->month = int_to_bcd(t.tm_mon + 1);
	cmos->day = int_to_bcd(t.tm_mday);
	cmos->hour = int_to_bcd(t.tm_hour);
	cmos->minute = int_to_bcd(t.tm_min);
	cmos->second = int_to_bcd(t.tm_sec);
}


//	#pragma mark -


status_t
arch_rtc_init(struct kernel_args *args, struct real_time_data *data)
{
	data->arch_data.system_time_conversion_factor
		= gSystemTimeConversionFactor;
	return B_OK;
}


uint64
arch_rtc_get_hw_time(void)
{
	int waitTime;
	cmos_time cmos1;
	cmos_time cmos2;

	waitTime = 1000;

	// We will read the clock twice and make sure both reads are equal.  This will prevent
	// problems that would occur if the clock is read during an update (e.g. if we read the hour
	// at 8:59:59, the clock gets changed, and then we read the minute and second, we would
	// be off by a whole hour)
	do {
		read_cmos_clock(&cmos1);
		read_cmos_clock(&cmos2);
	} while (!same_time(&cmos1, &cmos2) && --waitTime);

	// Convert the CMOS data to seconds since 1970.
	return cmos_to_secs(&cmos1);
}


void
arch_rtc_set_hw_time(uint64 seconds)
{
	cmos_time cmos;

	secs_to_cmos(seconds, &cmos);
	write_cmos_clock(&cmos);
}


void
arch_rtc_set_system_time_offset(struct real_time_data *data, bigtime_t offset)
{
	atomic_set64(&data->arch_data.system_time_offset, offset);
}


bigtime_t
arch_rtc_get_system_time_offset(struct real_time_data *data)
{
	return atomic_get64(&data->arch_data.system_time_offset);
}


//	#pragma mark - wake alarm


static acpi_module_info* sWakeAlarmACPI;
static bool sWakeAlarmFired;


static uint32
wake_alarm_handler(void* /*context*/)
{
	sWakeAlarmFired = true;
	return ACPI_INTERRUPT_HANDLED;
}


/*!	Turns the RTC's alarm interrupt off and clears its flags, so that IRQ 8
	is no longer asserted. Returns whether the alarm had gone off.
*/
static bool
disable_cmos_alarm(void)
{
	cmos_write(CMOS_STATUS_B,
		cmos_read(CMOS_STATUS_B) & ~CMOS_ALARM_INTERRUPT_ENABLE);
	return (cmos_read(CMOS_STATUS_C) & CMOS_ALARM_FLAG) != 0;
}


/*!	Has the RTC wake the system from suspend to RAM after \a seconds
	(at least 1, less than a day). The alarm compares the time of day, plus
	the day and month where the FADT says the RTC has alarm registers for
	them. It goes off when the RTC's seconds tick over to the target, so
	the system wakes between \a seconds - 1 and \a seconds from now.

	The wake goes through the ACPI RTC fixed event; its status is cleared
	when the system enters the sleep state, so an alarm that goes off
	before that is lost. The caller should give itself some leeway.
*/
status_t
arch_rtc_set_wake_alarm(uint32 seconds)
{
	if (seconds == 0 || seconds >= 24 * 60 * 60)
		return B_BAD_VALUE;

	if (sWakeAlarmACPI == NULL) {
		if (get_module(B_ACPI_MODULE_NAME, (module_info**)&sWakeAlarmACPI)
				!= B_OK) {
			sWakeAlarmACPI = NULL;
			return B_NOT_SUPPORTED;
		}
	}

	uint8 dayAlarm = 0;
	uint8 monthAlarm = 0;
	ACPI_TABLE_FADT* fadt;
	if (sWakeAlarmACPI->get_table(ACPI_SIG_FADT, 0, (void**)&fadt) == B_OK) {
		dayAlarm = fadt->DayAlarm;
		monthAlarm = fadt->MonthAlarm;
	}

	disable_cmos_alarm();

	cmos_time alarm;
	secs_to_cmos(arch_rtc_get_hw_time() + seconds, &alarm);
	cmos_write(CMOS_SECOND_ALARM, alarm.second);
	cmos_write(CMOS_MINUTE_ALARM, alarm.minute);
	cmos_write(CMOS_HOUR_ALARM, alarm.hour);
	if (dayAlarm != 0)
		cmos_write(dayAlarm, alarm.day);
	if (monthAlarm != 0)
		cmos_write(monthAlarm, alarm.month);

	cmos_write(CMOS_STATUS_B,
		cmos_read(CMOS_STATUS_B) | CMOS_ALARM_INTERRUPT_ENABLE);

	// A status left over from before must not count as this alarm.
	sWakeAlarmFired = false;
	sWakeAlarmACPI->reset_fixed_event(ACPI_EVENT_RTC);
	if (sWakeAlarmACPI->install_fixed_event_handler(ACPI_EVENT_RTC,
			&wake_alarm_handler, NULL) != B_OK) {
			// this also enables the event
		disable_cmos_alarm();
		return B_NOT_SUPPORTED;
	}

	dprintf("rtc: wake alarm set for %02x:%02x:%02x, in %" B_PRIu32 " s\n",
		alarm.hour, alarm.minute, alarm.second, seconds);
	return B_OK;
}


/*!	Disarms the alarm set by arch_rtc_set_wake_alarm(), and returns whether
	it went off, that is, whether it woke the system.
*/
bool
arch_rtc_clear_wake_alarm(void)
{
	if (sWakeAlarmACPI == NULL)
		return false;

	// The handler may have run already when the SCI came after the wake;
	// otherwise the status is still set.
	bool fired = sWakeAlarmFired
		|| (sWakeAlarmACPI->fixed_event_status(ACPI_EVENT_RTC)
			& ACPI_EVENT_FLAG_STATUS_SET) != 0;

	sWakeAlarmACPI->remove_fixed_event_handler(ACPI_EVENT_RTC,
		&wake_alarm_handler);
		// this also disables the event
	sWakeAlarmACPI->reset_fixed_event(ACPI_EVENT_RTC);
	disable_cmos_alarm();
	sWakeAlarmFired = false;

	return fired;
}
