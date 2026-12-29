/*
 * Copyright 2026, RenkuOS Contributors. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 */
#ifndef _BATTERY_MONITOR_H
#define _BATTERY_MONITOR_H


#include <OS.h>

#include "battery_alert_policy.h"


class BatteryMonitor {
public:
								BatteryMonitor();
								~BatteryMonitor();

			void				Start();
			void				SetACOnline(bool online);
			void				TriggerCheck();

	static	bool				SendNotification(BatteryAlertLevel level,
									const AggregateBatteryStatus& status,
									bool& beepEventsRegistered);

private:
	static	status_t			_MonitorThreadEntry(void* arg);
			void				_MonitorLoop();
			AggregateBatteryStatus
								_ReadAggregateBattery();

			thread_id			fThread;
			sem_id				fWakeSem;
			int32				fQuit;
			int32				fACStatus;
			bool				fBeepEventsRegistered;
			BatteryAlertTracker	fTracker;
};


#endif // _BATTERY_MONITOR_H
