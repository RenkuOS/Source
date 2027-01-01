/*
 * Copyright 2005-2026, Haiku, Inc.
 * Distributed under the terms of the MIT license.
 *
 * Authors:
 *		Nathan Whitehorn
 */
#ifndef _LID_MONITOR_H
#define _LID_MONITOR_H


#include <String.h>
#include <StringList.h>

#include "gpu_microvm_control.h"
#include "power_monitor.h"
#include "sleep_policy.h"


typedef bool (*LidSleepRequestFunc)(void* cookie, SleepMode mode);


bool	power_ensure_gui_context();
void	power_set_screen_power(bool on);
void	power_disable_wireless(BStringList& interfacesDown);
void	power_restore_wireless(BStringList& interfacesDown);


class LidMonitor : public PowerMonitor {
public:
								LidMonitor();
	virtual	 					~LidMonitor();

	virtual	void				HandleEvent(int fd);

	virtual	const std::set<int>&
								FDs() const { return fFDs; }

			void				SetSleepCallback(LidSleepRequestFunc callback,
									void* cookie);
private:
			void				_LoadSettings();
			void				_LidClosed();
			void				_LidOpened();

			std::set<int>		fFDs;
			bool				fClosed;
			bool				fClamshell;
			bool				fLowPower;
				// what the settings ask for when the lid closes
			bool				fDisableWifi;
				// whether to disconnect and down Wi-Fi while lid is closed
			bool				fSleepOnLidClose;
				// whether closing the lid enters S3 (with s2idle fallback)
			bool				fEnteredSleep;
				// whether the last lid close was handed to async sleep
			bool				fGpuPaused;
				// whether gpu_microvm was paused in screen-off fallback
			GpuMicrovmHandle	fGpuHandle;
			SleepMode			fSleepMode;
			int32				fSchedulerMode;
				// before the lid closed
			BStringList			fInterfacesDown;
				// the wireless interfaces taken down when it closed
			LidSleepRequestFunc	fSleepCallback;
			void*				fSleepCookie;
};


#endif // _LID_MONITOR_H
