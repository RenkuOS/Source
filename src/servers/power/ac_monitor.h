/*
 * Copyright 2005-2013, Haiku, Inc.
 * Distributed under the terms of the MIT license.
 *
 * Authors:
 *		Nathan Whitehorn
 */
#ifndef _AC_MONITOR_H
#define _AC_MONITOR_H


#include "power_monitor.h"


class BatteryMonitor;
class LidMonitor;


class ACMonitor : public PowerMonitor {
public:
								ACMonitor(BatteryMonitor* batteryMonitor = NULL,
									LidMonitor* lidMonitor = NULL);
	virtual	 					~ACMonitor();

	virtual	void				HandleEvent(int fd);

	virtual	const std::set<int>&
								FDs() const { return fFDs; }

			void				ApplySchedulerMode();
			bool				RefreshAutoSchedulerEnabled();
			bool				HasStatus() const { return fHasStatus; }
			bool				IsOnline() const { return fACOnline; }

private:
			void				_LoadSettings();

			std::set<int>		fFDs;
			BatteryMonitor*		fBatteryMonitor;
			LidMonitor*			fLidMonitor;
			bool				fAutoSchedulerMode;
			bool				fACOnline;
			bool				fHasStatus;
};


#endif // _AC_MONITOR_H
