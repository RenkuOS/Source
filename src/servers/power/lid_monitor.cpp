/*
 * Copyright 2013, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2005, Nathan Whitehorn.
 * Copyright 2026, Andrea Bernardi
 *
 * Distributed under the terms of the MIT License.
 */


#include "lid_monitor.h"
#include "resume_progress_window.h"

#include <Accelerant.h>
#include <AppServerLink.h>
#include <FindDirectory.h>
#include <Messenger.h>
#include <NetServer.h>
#include <NetworkDevice.h>
#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <Path.h>
#include <Screen.h>
#include <Server.h>
#include <ServerProtocol.h>

#include <dirent.h>
#include <driver_settings.h>
#include <fcntl.h>
#include <net/if.h>
#include <scheduler.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>


static const bigtime_t kNetServerSendTimeout = 100000;
static const bigtime_t kGUIInitLockTimeout = 500000;


/*!	Switches the screen on or off. The daemon starts without a connection to
	the app_server, which may not run yet then: it connects the first time.
*/
bool
power_ensure_gui_context()
{
	BServer* server = dynamic_cast<BServer*>(be_app);
	if (server == NULL || be_app->LockWithTimeout(kGUIInitLockTimeout) != B_OK)
		return false;
	status_t guiStatus = server->InitGUIContext();
	be_app->Unlock();
	return guiStatus == B_OK;
}


void
power_set_screen_power(bool on)
{
	if (!power_ensure_gui_context())
		return;

	BPrivate::AppServerLink link;
	link.StartMessage(AS_SET_DISPLAY_SUSPENDED);
	link.Attach<bool>(!on);
	status_t status = B_ERROR;
	if (link.FlushWithReply(status) == B_OK && status == B_OK)
		return;

	BScreen screen(B_MAIN_SCREEN_ID);
	if (screen.IsValid())
		screen.SetDPMS(on ? B_DPMS_ON : B_DPMS_OFF);
}


void
power_disable_wireless(BStringList& interfacesDown)
{
	interfacesDown.MakeEmpty();
	BMessenger networkServer(kNetServerSignature);
	BNetworkRoster& roster = BNetworkRoster::Default();
	BNetworkInterface interface;
	uint32 cookie = 0;
	while (roster.GetNextInterface(&cookie, interface) == B_OK) {
		int32 flags = interface.Flags();
		if ((flags & IFF_UP) == 0 || (flags & IFF_LOOPBACK) != 0)
			continue;
		BNetworkDevice device(interface.Name());
		if (!device.IsWireless())
			continue;

		// Ask net_server asynchronously so a busy net_server cannot block
		// _power_daemon_event_loop_ (which also serves the power button).
		status_t status = B_ERROR;
		if (networkServer.IsValid()) {
			BMessage disable(kMsgDisableInterface);
			if (disable.AddString("device", interface.Name()) == B_OK) {
				status = networkServer.SendMessage(&disable,
					(BHandler*)NULL, kNetServerSendTimeout);
			}
		}
		if (status != B_OK) {
			status = interface.SetFlags(flags
				& ~(IFF_UP | IFF_AUTO_CONFIGURED | IFF_CONFIGURING));
		}
		if (status == B_OK)
			interfacesDown.Add(interface.Name());
	}
}


void
power_restore_wireless(BStringList& interfacesDown)
{
	// the network server joins the known networks again, and asks for an
	// address, as at boot
	BMessenger networkServer(kNetServerSignature);
	for (int32 i = 0; i < interfacesDown.CountStrings(); i++) {
		const char* name = interfacesDown.StringAt(i).String();
		status_t status = B_ERROR;
		if (networkServer.IsValid()) {
			BMessage configure(kMsgConfigureInterface);
			BMessage address;
			if (configure.AddString("device", name) == B_OK
				&& address.AddInt32("family", AF_INET) == B_OK
				&& address.AddBool("auto_config", true) == B_OK
				&& configure.AddMessage("address", &address) == B_OK) {
				status = networkServer.SendMessage(&configure, (BHandler*)NULL,
					kNetServerSendTimeout);
			}
		}
		if (status != B_OK) {
			BNetworkInterface interface(name);
			interface.SetFlags(interface.Flags() | IFF_UP);
		}
	}
	interfacesDown.MakeEmpty();
}


static bool
set_internal_panel_power(bool on)
{
	if (!power_ensure_gui_context())
		return false;

	BPrivate::AppServerLink link;
	link.StartMessage(AS_SET_INTERNAL_PANEL_POWER);
	link.Attach<bool>(on);
	status_t status = B_ERROR;
	return link.FlushWithReply(status) == B_OK && status == B_OK;
}


// Each lid driver publishes power/<name>_lid/0 (acpi_lid for ACPI): one
// byte, 0 while the lid is closed, readable when it changed
static const char* const kPowerDevices = "/dev/power";


LidMonitor::LidMonitor()
	:
	fClosed(false),
	fClamshell(false),
	fLowPower(true),
	fDisableWifi(false),
	fSleepOnLidClose(true),
	fEnteredSleep(false),
	fGpuPaused(false),
	fSleepMode(kSleepModeAuto),
	fSchedulerMode(-1),
	fSleepCallback(NULL),
	fSleepCookie(NULL)
{
	DIR* dir = opendir(kPowerDevices);
	if (dir != NULL) {
		dirent* entry;
		while ((entry = readdir(dir)) != NULL) {
			size_t length = strlen(entry->d_name);
			if (length < 4 || strcmp(entry->d_name + length - 4, "_lid") != 0)
				continue;
			BString path;
			path.SetToFormat("%s/%s/0", kPowerDevices, entry->d_name);
			int fd = open(path.String(), O_RDONLY);
			if (fd >= 0)
				fFDs.insert(fd);
		}
		closedir(dir);
	}

	_LoadSettings();
}


void
LidMonitor::SetSleepCallback(LidSleepRequestFunc callback, void* cookie)
{
	fSleepCallback = callback;
	fSleepCookie = cookie;
}


void
LidMonitor::_LoadSettings()
{
	// "lid_closed_low_power false" in ~/config/settings/power_daemon keeps
	// everything running while the lid is closed.
	// "lid_closed_disable_wifi true" takes down wireless interfaces while the
	// lid is closed; the default (false) keeps Wi-Fi associated for instant
	// wake when the lid reopens.
	// "lid_closed_sleep false" skips kernel sleep and only dims/saves power.
	// "sleep_mode auto|s3|s2idle" selects the sleep strategy (default: auto).
	fLowPower = true;
	fDisableWifi = false;
	fSleepOnLidClose = true;
	fSleepMode = kSleepModeAuto;

	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK
		&& path.Append("power_daemon") == B_OK) {
		void* settings = load_driver_settings(path.Path());
		if (settings != NULL) {
			fLowPower = get_driver_boolean_parameter(settings,
				"lid_closed_low_power", true, true);
			fDisableWifi = get_driver_boolean_parameter(settings,
				"lid_closed_disable_wifi", false, true);
			fSleepOnLidClose = get_driver_boolean_parameter(settings,
				"lid_closed_sleep", true, true);
			const char* modeStr = get_driver_parameter(settings, "sleep_mode",
				"auto", "auto");
			SleepMode parsed = kSleepModeAuto;
			if (power_try_parse_sleep_mode(modeStr, &parsed)) {
				fSleepMode = parsed;
			} else {
				syslog(LOG_WARNING, "power_daemon: invalid sleep_mode '%s', "
					"using 'auto'\n", modeStr);
				fSleepMode = kSleepModeAuto;
			}
			unload_driver_settings(settings);
		}
	}
}


LidMonitor::~LidMonitor()
{
	if (fClosed)
		_LidOpened();

	for (std::set<int>::iterator it = fFDs.begin(); it != fFDs.end(); ++it)
		close(*it);
}


void
LidMonitor::HandleEvent(int fd)
{
	uint8 status;
	if (read(fd, &status, 1) != 1)
		return;

	// 0 when the lid is closed, as ACPI's _LID
	bool closed = status == 0;
	if (closed == fClosed)
		return;
	fClosed = closed;

	syslog(LOG_INFO, "power_daemon: lid %s\n", closed ? "closed" : "open");
	if (closed)
		_LoadSettings();
	if (!fLowPower)
		return;

	if (closed)
		_LidClosed();
	else
		_LidOpened();
}


/*!	While the lid is closed, nobody looks at the screen or types: the screen
	is switched off (DPMS, which also cuts the panel where the driver can),
	the scheduler saves power, and wireless interfaces are optionally taken
	down when lid_closed_disable_wifi is enabled.
*/
void
LidMonitor::_LidClosed()
{
	if (set_internal_panel_power(false)) {
		fClamshell = true;
		syslog(LOG_INFO, "power_daemon: lid closed: clamshell mode "
			"(internal panel off, external display and wireless active)\n");
		return;
	}

	fClamshell = false;
	fEnteredSleep = false;
	if (fSleepOnLidClose && fSleepCallback != NULL) {
		syslog(LOG_INFO, "power_daemon: lid closed: requesting %s sleep\n",
			power_sleep_mode_name(fSleepMode));
		if (fSleepCallback(fSleepCookie, fSleepMode)) {
			fEnteredSleep = true;
			return;
		}
		syslog(LOG_WARNING, "power_daemon: async sleep rejected, falling back "
			"to screen-off low-power mode\n");
	}

	power_set_screen_power(false);
	fGpuPaused = power_pause_gpu_microvm(&fGpuHandle);

	fSchedulerMode = get_scheduler_mode();
	set_scheduler_mode(SCHEDULER_MODE_POWER_SAVING);

	fInterfacesDown.MakeEmpty();
	if (fDisableWifi)
		power_disable_wireless(fInterfacesDown);

	syslog(LOG_INFO, "power_daemon: lid closed: screen off, gpu_paused=%d, "
		"power saving, %" B_PRId32 " wireless interfaces down\n",
		fGpuPaused ? 1 : 0, fInterfacesDown.CountStrings());
}


void
LidMonitor::_LidOpened()
{
	if (fClamshell) {
		fClamshell = false;
		set_internal_panel_power(true);
		power_set_screen_power(true);
		return;
	}

	if (fEnteredSleep) {
		fEnteredSleep = false;
		return;
	}

	bool wasGpuPaused = fGpuPaused;
	if (fGpuPaused) {
		power_resume_gpu_microvm(&fGpuHandle);
		fGpuPaused = false;
	}

	if (fSchedulerMode >= 0) {
		set_scheduler_mode(fSchedulerMode);
		fSchedulerMode = -1;
	}

	// last, as it waits for the app_server
	power_set_screen_power(true);

	ResumeProgressWindow* overlay = wasGpuPaused
		? ResumeProgressWindow::ShowOverlay() : NULL;
	if (overlay != NULL) {
		overlay->UpdateProgress(15, "Waking system");
		snooze(350000);
		overlay->UpdateProgress(50, "Restoring display");
		snooze(250000);
	}

	power_restore_wireless(fInterfacesDown);

	if (overlay != NULL) {
		overlay->UpdateProgress(100, "Ready");
		snooze(450000);
		overlay->Dismiss();
	}
}
