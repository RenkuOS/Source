/*
 * Copyright 2026, RenkuOS Contributors. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 */


#include "battery_monitor.h"

#include <Beep.h>
#include <Message.h>
#include <Messenger.h>
#include <Notification.h>
#include <Notifications.h>
#include <Roster.h>
#include <Server.h>

#include <power_managment.h>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <syslog.h>
#include <unistd.h>


typedef char check_battery_constants[(kBatteryStateDischarging == BATTERY_DISCHARGING
	&& kBatteryStateCharging == BATTERY_CHARGING
	&& kBatteryStateCritical == BATTERY_CRITICAL_STATE
	&& kBatteryStateNotCharging == BATTERY_NOT_CHARGING
	&& kAcpiBatteryUnitMW == ACPI_BATTERY_UNIT_MW
	&& kAcpiBatteryUnitMA == ACPI_BATTERY_UNIT_MA) ? 1 : -1];

static const char* const kBatteryDeviceDir = "/dev/power/acpi_battery";
static const char* const kAppServerSignature = "application/x-vnd.Haiku-app_server";
static const char* const kMediaServerSignature = "application/x-vnd.Be.media-server";
static const char* const kMediaAddonServerSignature = "application/x-vnd.Be.addon-host";
static const size_t kMaxBatteries = 16;
static const bigtime_t kNotificationSendTimeout = 500000;
static const bigtime_t kCriticalNotificationDisplayTimeout = 30 * 1000000LL;


BatteryMonitor::BatteryMonitor()
	:
	fThread(-1),
	fWakeSem(-1),
	fQuit(0),
	fACStatus(kACStatusUnknown),
	fBeepEventsRegistered(false)
{
}


void
BatteryMonitor::Start()
{
	if (fThread >= B_OK)
		return;
	fWakeSem = create_sem(0, "power_daemon_battery_wake");
	if (fWakeSem < B_OK)
		return;
	fThread = spawn_thread(_MonitorThreadEntry, "_power_daemon_battery_",
		B_LOW_PRIORITY, this);
	if (fThread < B_OK || resume_thread(fThread) < B_OK) {
		if (fThread >= B_OK) {
			kill_thread(fThread);
			fThread = -1;
		}
		delete_sem(fWakeSem);
		fWakeSem = -1;
	}
}


void
BatteryMonitor::SetACOnline(bool online)
{
	atomic_set(&fACStatus, online ? kACStatusOnline : kACStatusOffline);
}


BatteryMonitor::~BatteryMonitor()
{
	atomic_set(&fQuit, 1);
	if (fWakeSem >= B_OK) {
		delete_sem(fWakeSem);
		fWakeSem = -1;
	}
	if (fThread >= B_OK) {
		status_t status;
		wait_for_thread(fThread, &status);
		fThread = -1;
	}
}


void
BatteryMonitor::TriggerCheck()
{
	int32 count = 0;
	if (fWakeSem >= B_OK && get_sem_count(fWakeSem, &count) == B_OK
		&& count <= 0) {
		release_sem_etc(fWakeSem, 1, B_DO_NOT_RESCHEDULE);
	}
}


/*static*/ status_t
BatteryMonitor::_MonitorThreadEntry(void* arg)
{
	static_cast<BatteryMonitor*>(arg)->_MonitorLoop();
	return B_OK;
}


void
BatteryMonitor::_MonitorLoop()
{
	while (atomic_get(&fQuit) == 0) {
		AggregateBatteryStatus status = _ReadAggregateBattery();
		BatteryAlertLevel alert = fTracker.Evaluate(status);
		bool deliveryPending = false;

		if (alert != kBatteryAlertNone) {
			if (SendNotification(alert, status, fBeepEventsRegistered))
				fTracker.MarkNotified(alert);
			else
				deliveryPending = true;
		}

		bigtime_t interval = next_battery_poll_interval_us(status,
			deliveryPending);
		if (acquire_sem_etc(fWakeSem, 1, B_RELATIVE_TIMEOUT, interval)
				== B_BAD_SEM_ID) {
			break;
		}
	}
}


AggregateBatteryStatus
BatteryMonitor::_ReadAggregateBattery()
{
	BatteryReading readings[kMaxBatteries];
	size_t count = 0;

	DIR* dir = opendir(kBatteryDeviceDir);
	if (dir == NULL)
		return aggregate_battery_readings(NULL, 0);

	dirent* entry;
	while (count < kMaxBatteries && (entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;

		char path[B_PATH_NAME_LENGTH];
		snprintf(path, sizeof(path), "%s/%s", kBatteryDeviceDir, entry->d_name);
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;

		uint32 magicId = 0;
		acpi_extended_battery_info extInfo;
		acpi_battery_info batInfo;
		memset(&extInfo, 0, sizeof(extInfo));
		memset(&batInfo, 0, sizeof(batInfo));

		bool ok = ioctl(fd, IDENTIFY_DEVICE, &magicId, sizeof(magicId)) == 0
			&& magicId == kMagicACPIBatteryID
			&& ioctl(fd, GET_EXTENDED_BATTERY_INFO, &extInfo,
				sizeof(extInfo)) == 0
			&& ioctl(fd, GET_BATTERY_INFO, &batInfo, sizeof(batInfo)) == 0;
		close(fd);
		if (!ok)
			continue;

		BatteryReading& reading = readings[count++];
		reading.state = batInfo.state;
		reading.currentRate = batInfo.current_rate;
		reading.capacity = batInfo.capacity;
		reading.lastFullCharge = extInfo.last_full_charge;
		reading.designCapacity = extInfo.design_capacity;
		reading.powerUnit = extInfo.power_unit;
		reading.voltage = batInfo.voltage;
		reading.designVoltage = extInfo.design_voltage;
	}

	closedir(dir);
	ACPowerStatus acStatus = static_cast<ACPowerStatus>(atomic_get(&fACStatus));
	return aggregate_battery_readings(readings, count, acStatus);
}


/*static*/ bool
BatteryMonitor::SendNotification(BatteryAlertLevel level,
	const AggregateBatteryStatus& status, bool& beepEventsRegistered)
{
	if (level == kBatteryAlertNone || be_roster == NULL
		|| !be_roster->IsRunning(kAppServerSignature)) {
		return false;
	}

	BServer* server = dynamic_cast<BServer*>(be_app);
	if (server == NULL
		|| be_app->LockWithTimeout(kNotificationSendTimeout) != B_OK) {
		return false;
	}
	status_t guiStatus = server->InitGUIContext();
	be_app->Unlock();
	if (guiStatus != B_OK)
		return false;

	char title[64];
	char body[256];
	format_battery_alert(level, status, title, sizeof(title), body, sizeof(body));

	BNotification notification(level == kBatteryAlertCritical
		? B_ERROR_NOTIFICATION : B_IMPORTANT_NOTIFICATION);
	notification.SetGroup("Power");
	notification.SetTitle(title);
	notification.SetContent(body);
	notification.SetMessageID("power_daemon_battery");

	BMessage msg(kNotificationMessage);
	if (notification.Archive(&msg) != B_OK)
		return false;
	if (level == kBatteryAlertCritical)
		msg.AddInt64("timeout", kCriticalNotificationDisplayTimeout);

	BMessenger notifServer(kNotificationServerSignature);
	if (!notifServer.IsValid()
		|| notifServer.SendMessage(&msg, (BHandler*)NULL,
			kNotificationSendTimeout) != B_OK) {
		return false;
	}

	syslog(level == kBatteryAlertCritical ? LOG_CRIT : LOG_WARNING,
		"power_daemon: %s: %s\n", title, body);

	if (!beepEventsRegistered && be_roster->IsRunning(kMediaServerSignature)) {
		add_system_beep_event("Battery low");
		add_system_beep_event("Battery critical");
		beepEventsRegistered = true;
	}
	if (be_roster->IsRunning(kMediaAddonServerSignature)) {
		system_beep(level == kBatteryAlertCritical
			? "Battery critical" : "Battery low");
	}
	return true;
}
