/*
 * Copyright 2013, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2014, Rene Gollent, rene@gollent.com.
 * Copyright 2005, Nathan Whitehorn.
 * Copyright 2027, RenkuOS Contributors.
 *
 * Distributed under the terms of the MIT License.
 */


#include "ac_monitor.h"
#include "battery_monitor.h"
#include "gpu_microvm_control.h"
#include "lid_monitor.h"
#include "power_button_monitor.h"
#include "resume_progress_window.h"
#include "sleep_policy.h"

#include <FindDirectory.h>
#include <OS.h>
#include <Path.h>
#include <Server.h>
#include <system_suspend_defs.h>

#include <driver_settings.h>
#include <map>
#include <new>
#include <string.h>
#include <syslog.h>


extern "C" status_t _kern_generic_syscall(const char* subsystem,
	uint32 function, void* buffer, size_t bufferSize);


static const bigtime_t kSleepCooldownUs = 2000000;
static const bigtime_t kResumeDisplayWakeDelayUs = 350000;
static const bigtime_t kResumeStagePaceUs = 250000;
static const bigtime_t kResumeFinalHoldUs = 450000;


struct DaemonSleepContext {
	GpuMicrovmHandle		gpu;
	BStringList				interfacesDown;
	ResumeProgressWindow*	progressWindow;

	DaemonSleepContext()
		:
		progressWindow(NULL)
	{
	}

	~DaemonSleepContext()
	{
		if (progressWindow != NULL) {
			progressWindow->Dismiss();
			progressWindow = NULL;
		}
	}
};


struct SleepFlagGuard {
	int32*	flag;

	explicit SleepFlagGuard(int32* f) : flag(f) {}
	~SleepFlagGuard()
	{
		if (flag != NULL)
			atomic_set(flag, 0);
	}
};


struct SleepWorkerArgs {
	int32*		sleepInProgress;
	int64*		lastSleepEndUs;
	SleepMode	mode;
	uint32		timeoutMs;
	port_id		replyPort;
};


static void
daemon_suspend_display(void*)
{
	power_set_screen_power(false);
}


static bool
daemon_suspend_gpu_s3(void* cookie)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	return power_suspend_gpu_microvm_s3(&ctx->gpu);
}


static bool
daemon_pause_gpu(void* cookie)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	return power_pause_gpu_microvm(&ctx->gpu);
}


static void
daemon_disable_wifi(void* cookie)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	power_disable_wireless(ctx->interfacesDown);
}


static status_t
enter_kernel_sleep(uint32 function, uint32 timeoutMs)
{
	system_suspend_s2idle_args args = {};
	args.timeout_ms = timeoutMs;
	return _kern_generic_syscall(SYSTEM_SUSPEND_SYSCALLS, function, &args,
		sizeof(args));
}


static status_t
daemon_enter_s3(void*, uint32 timeoutMs)
{
	status_t status = enter_kernel_sleep(SYSTEM_SUSPEND_ENTER_S3, timeoutMs);
	syslog(LOG_INFO, "power_daemon: enter S3 returned: %s\n",
		strerror(status));
	return status;
}


static status_t
daemon_enter_s2idle(void*, uint32 timeoutMs)
{
	status_t status = enter_kernel_sleep(SYSTEM_SUSPEND_ENTER_S2IDLE,
		timeoutMs);
	syslog(LOG_INFO, "power_daemon: enter s2idle returned: %s\n",
		strerror(status));
	return status;
}


static void
daemon_resume_gpu(void* cookie)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	power_resume_gpu_microvm(&ctx->gpu);
}


static void
daemon_restore_display(void*)
{
	power_set_screen_power(true);
}


static bool
daemon_show_progress(void* cookie)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	ctx->progressWindow = ResumeProgressWindow::ShowOverlay();
	if (ctx->progressWindow != NULL) {
		ctx->progressWindow->UpdateProgress(15, "Waking system");
		snooze(kResumeDisplayWakeDelayUs);
		return true;
	}
	return false;
}


static void
daemon_update_progress(void* cookie, uint32 percent, const char* stage)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	if (ctx->progressWindow != NULL) {
		ctx->progressWindow->UpdateProgress(percent, stage);
		snooze(kResumeStagePaceUs);
	}
}


static void
daemon_restore_wifi(void* cookie)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	power_restore_wireless(ctx->interfacesDown);
}


static void
daemon_hide_progress(void* cookie)
{
	DaemonSleepContext* ctx = static_cast<DaemonSleepContext*>(cookie);
	if (ctx->progressWindow != NULL) {
		snooze(kResumeFinalHoldUs);
		ctx->progressWindow->Dismiss();
		ctx->progressWindow = NULL;
	}
}


static void
send_sleep_reply(port_id replyPort, const SleepResult& result,
	SleepMode effectiveMode)
{
	if (replyPort < B_OK)
		return;
	power_daemon_sleep_reply reply = {};
	reply.status = result.status;
	reply.effective_mode = (uint32)effectiveMode;
	reply.used_s3 = result.used_s3 ? 1 : 0;
	reply.fallback_s2idle = result.fallback_s2idle ? 1 : 0;
	reply.progress_shown = result.progress_shown ? 1 : 0;
	write_port_etc(replyPort, POWER_DAEMON_MSG_SLEEP_REPLY, &reply,
		sizeof(reply), B_RELATIVE_TIMEOUT, 1000000);
}


static bool
should_disable_wifi_for_sleep()
{
	bool disableWifi = false;
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK
		&& path.Append("power_daemon") == B_OK) {
		void* settings = load_driver_settings(path.Path());
		if (settings != NULL) {
			disableWifi = get_driver_boolean_parameter(settings,
				"lid_closed_disable_wifi", false, true);
			unload_driver_settings(settings);
		}
	}
	return disableWifi;
}


static status_t
sleep_worker_entry(void* cookie)
{
	SleepWorkerArgs* args = static_cast<SleepWorkerArgs*>(cookie);
	SleepFlagGuard flagGuard(args->sleepInProgress);

	bool toggleWifi = should_disable_wifi_for_sleep();
	DaemonSleepContext ctx;
	SleepCoordinatorOps ops;
	memset(&ops, 0, sizeof(ops));
	ops.context = &ctx;
	ops.suspend_display = daemon_suspend_display;
	ops.suspend_gpu_microvm_s3 = daemon_suspend_gpu_s3;
	ops.pause_gpu_microvm = daemon_pause_gpu;
	ops.disable_wifi = toggleWifi ? daemon_disable_wifi : NULL;
	ops.enter_s3 = daemon_enter_s3;
	ops.enter_s2idle = daemon_enter_s2idle;
	ops.resume_gpu_microvm = daemon_resume_gpu;
	ops.restore_display = daemon_restore_display;
	ops.show_resume_progress = daemon_show_progress;
	ops.update_resume_progress = daemon_update_progress;
	ops.restore_wifi = toggleWifi ? daemon_restore_wifi : NULL;
	ops.hide_resume_progress = daemon_hide_progress;

	SleepResult result = power_execute_sleep_sequence(args->mode,
		args->timeoutMs, &ops);
	if (args->lastSleepEndUs != NULL)
		atomic_set64(args->lastSleepEndUs, system_time());
	send_sleep_reply(args->replyPort, result, args->mode);
	delete args;
	return B_OK;
}


class PowerManagementDaemon : public BServer {
public:
								PowerManagementDaemon();
	virtual 					~PowerManagementDaemon();
private:
			void				_EventLoop();
	static	status_t			_EventLooper(void* arg);
			void				_SleepPortLoop();
	static	status_t			_SleepPortLooper(void* arg);
			bool				_DispatchSleep(SleepMode mode,
									uint32 timeoutMs, port_id replyPort,
									bool enforceCooldown);
	static	bool				_OnLidSleepRequest(void* cookie,
									SleepMode mode);

			thread_id			fEventThread;
			thread_id			fSleepPortThread;
			port_id				fSleepPort;
			PowerMonitor*		fPowerMonitors[3];
			uint32				fMonitorCount;
			BatteryMonitor*		fBatteryMonitor;
			int32				fSleepInProgress;
			int64				fLastSleepEndUs;

			bool				fQuitRequested;
};


int
main(void)
{
	new PowerManagementDaemon();
	be_app->Run();
	delete be_app;
	return 0;
}


PowerManagementDaemon::PowerManagementDaemon()
	:
	BServer(POWER_DAEMON_SIGNATURE, false, NULL),
	fEventThread(-1),
	fSleepPortThread(-1),
	fSleepPort(-1),
	fMonitorCount(0),
	fBatteryMonitor(NULL),
	fSleepInProgress(0),
	fLastSleepEndUs(0),
	fQuitRequested(false)
{
	fBatteryMonitor = new BatteryMonitor;

	PowerMonitor* powerButtonMonitor = new PowerButtonMonitor;
	if (powerButtonMonitor->FDs().size() > 0)
		fPowerMonitors[fMonitorCount++] = powerButtonMonitor;
	else
		delete powerButtonMonitor;

	LidMonitor* lidMonitor = new LidMonitor;
	if (lidMonitor->FDs().size() > 0) {
		lidMonitor->SetSleepCallback(_OnLidSleepRequest, this);
		fPowerMonitors[fMonitorCount++] = lidMonitor;
	} else {
		delete lidMonitor;
	}

	PowerMonitor* acMonitor = new ACMonitor(fBatteryMonitor);
	if (acMonitor->FDs().size() > 0)
		fPowerMonitors[fMonitorCount++] = acMonitor;
	else
		delete acMonitor;

	fBatteryMonitor->Start();

	fSleepPort = create_port(8, POWER_DAEMON_SLEEP_PORT_NAME);
	if (fSleepPort >= B_OK) {
		fSleepPortThread = spawn_thread(_SleepPortLooper,
			"_power_daemon_sleep_port_", B_NORMAL_PRIORITY, this);
		if (fSleepPortThread >= B_OK) {
			if (resume_thread(fSleepPortThread) < B_OK) {
				kill_thread(fSleepPortThread);
				fSleepPortThread = -1;
			}
		}
	}

	fEventThread = spawn_thread(_EventLooper, "_power_daemon_event_loop_",
		B_NORMAL_PRIORITY, this);
	if (fEventThread < B_OK)
		return;
	if (resume_thread(fEventThread) < B_OK) {
		kill_thread(fEventThread);
		fEventThread = -1;
		return;
	}
}


PowerManagementDaemon::~PowerManagementDaemon()
{
	fQuitRequested = true;
	if (fSleepPort >= B_OK) {
		delete_port(fSleepPort);
		fSleepPort = -1;
	}
	if (fSleepPortThread >= B_OK) {
		status_t status;
		wait_for_thread(fSleepPortThread, &status);
	}
	for (uint32 i = 0; i < fMonitorCount; i++)
		delete fPowerMonitors[i];
	if (fEventThread >= B_OK) {
		status_t status;
		wait_for_thread(fEventThread, &status);
	}
	delete fBatteryMonitor;
}


bool
PowerManagementDaemon::_DispatchSleep(SleepMode mode, uint32 timeoutMs,
	port_id replyPort, bool enforceCooldown)
{
	if (enforceCooldown) {
		int64 lastEnd = atomic_get64(&fLastSleepEndUs);
		if (lastEnd > 0 && (system_time() - lastEnd) < kSleepCooldownUs) {
			SleepResult busy = { B_BUSY, false, false, false };
			send_sleep_reply(replyPort, busy, mode);
			return false;
		}
	}

	if (atomic_test_and_set(&fSleepInProgress, 1, 0) != 0) {
		SleepResult busy = { B_BUSY, false, false, false };
		send_sleep_reply(replyPort, busy, mode);
		return false;
	}

	SleepWorkerArgs* args = new (std::nothrow) SleepWorkerArgs;
	if (args == NULL) {
		atomic_set(&fSleepInProgress, 0);
		SleepResult oom = { B_NO_MEMORY, false, false, false };
		send_sleep_reply(replyPort, oom, mode);
		return false;
	}

	args->sleepInProgress = &fSleepInProgress;
	args->lastSleepEndUs = &fLastSleepEndUs;
	args->mode = mode;
	args->timeoutMs = timeoutMs;
	args->replyPort = replyPort;

	thread_id worker = spawn_thread(sleep_worker_entry,
		"_power_daemon_sleep_worker_", B_NORMAL_PRIORITY, args);
	if (worker < B_OK || resume_thread(worker) < B_OK) {
		if (worker >= B_OK)
			kill_thread(worker);
		atomic_set(&fSleepInProgress, 0);
		delete args;
		SleepResult err = { B_ERROR, false, false, false };
		send_sleep_reply(replyPort, err, mode);
		return false;
	}
	return true;
}


static bool
kernel_can_wake_without_timeout()
{
	system_suspend_info info = {};
	status_t status = _kern_generic_syscall(SYSTEM_SUSPEND_SYSCALLS,
		SYSTEM_SUSPEND_GET_INFO, &info, sizeof(info));
	return status == B_OK && info.can_sleep != 0;
}


bool
PowerManagementDaemon::_OnLidSleepRequest(void* cookie, SleepMode mode)
{
	if (!power_can_lid_enter_kernel_sleep(true,
		kernel_can_wake_without_timeout())) {
		syslog(LOG_INFO, "power_daemon: kernel lacks untimed wake source; "
			"keeping lid closed in screen-off low-power state\n");
		return false;
	}
	PowerManagementDaemon* self = static_cast<PowerManagementDaemon*>(cookie);
	return self->_DispatchSleep(mode, 0, -1, false);
}


status_t
PowerManagementDaemon::_SleepPortLooper(void* arg)
{
	PowerManagementDaemon* self = static_cast<PowerManagementDaemon*>(arg);
	self->_SleepPortLoop();
	return B_OK;
}


void
PowerManagementDaemon::_SleepPortLoop()
{
	while (!fQuitRequested) {
		port_message_info info;
		status_t status = get_port_message_info_etc(fSleepPort, &info, 0, 0);
		if (status == B_INTERRUPTED)
			continue;
		if (status != B_OK)
			break;

		int32 code = 0;
		power_daemon_sleep_request req = {};
		ssize_t bytesRead = read_port(fSleepPort, &code, &req, sizeof(req));
		if (bytesRead != (ssize_t)sizeof(req)
			|| code != POWER_DAEMON_MSG_SLEEP) {
			continue;
		}

		// Kernel-verified sender UID: reject unprivileged callers.
		if (info.sender != 0) {
			syslog(LOG_WARNING, "power_daemon: rejected sleep request from "
				"uid %d (team %" B_PRId32 ")\n", (int)info.sender,
				info.sender_team);
			SleepResult denied = { B_PERMISSION_DENIED, false, false, false };
			send_sleep_reply(req.reply_port, denied, kSleepModeAuto);
			continue;
		}

		if (req.mode > POWER_SLEEP_MODE_S2IDLE
			|| req.timeout_ms >= POWER_DAEMON_MAX_SLEEP_TIMEOUT_MS) {
			SleepResult invalid = { B_BAD_VALUE, false, false, false };
			send_sleep_reply(req.reply_port, invalid, kSleepModeAuto);
			continue;
		}

		_DispatchSleep((SleepMode)req.mode, req.timeout_ms, req.reply_port,
			true);
	}
}


status_t
PowerManagementDaemon::_EventLooper(void* arg)
{
	PowerManagementDaemon* self = (PowerManagementDaemon*)arg;
	self->_EventLoop();
	return B_OK;
}


void
PowerManagementDaemon::_EventLoop()
{
	if (fMonitorCount == 0)
		return;

	std::map<int, PowerMonitor*> descriptorMap;

	size_t fdCount = 0;
	for (uint32 i = 0; i < fMonitorCount; i++)
		fdCount += fPowerMonitors[i]->FDs().size();

	object_wait_info info[fdCount];
	uint32 index = 0;
	for (uint32 i = 0; i < fMonitorCount; i++) {
		const std::set<int>& fds = fPowerMonitors[i]->FDs();
		for (std::set<int>::iterator it = fds.begin(); it != fds.end(); ++it) {
			info[index].object = *it;
			info[index].type = B_OBJECT_TYPE_FD;
			info[index].events = B_EVENT_READ;
			descriptorMap[*it] = fPowerMonitors[i];
			++index;
		}
	}
	while (!fQuitRequested) {
		if (wait_for_objects(info, fdCount) < B_OK)
			continue;
		// handle events and reset events
		for (uint32 i = 0; i < fdCount; i++) {
			if (info[i].events & B_EVENT_READ)
				descriptorMap[info[i].object]->HandleEvent(info[i].object);
			else
				info[i].events = B_EVENT_READ;
		}
	}
}
