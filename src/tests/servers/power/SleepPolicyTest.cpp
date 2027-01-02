/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sleep_policy.h"


static int sFailures = 0;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, msg); \
			sFailures++; \
		} \
	} while (0)


struct TraceLog {
	const char* events[32];
	uint32 progress[32];
	int count;
	int progressCount;
	bool gpuPaused;
	bool gpuS3Quiesced;
	status_t s3Result;
	status_t s2idleResult;
	bool showProgressOk;
	uint32 lastTimeoutMs;

	TraceLog()
		:
		count(0),
		progressCount(0),
		gpuPaused(true),
		gpuS3Quiesced(false),
		s3Result(B_OK),
		s2idleResult(B_OK),
		showProgressOk(true),
		lastTimeoutMs(0)
	{
		memset(events, 0, sizeof(events));
		memset(progress, 0, sizeof(progress));
	}

	void Add(const char* name)
	{
		if (count < 32)
			events[count++] = name;
	}

	int IndexOf(const char* name) const
	{
		for (int i = 0; i < count; i++) {
			if (strcmp(events[i], name) == 0)
				return i;
		}
		return -1;
	}

	bool Has(const char* name) const { return IndexOf(name) >= 0; }
};


static void trace_suspend_display(void* ctx)
{
	static_cast<TraceLog*>(ctx)->Add("suspend_display");
}

static bool trace_suspend_gpu_s3(void* ctx)
{
	TraceLog* log = static_cast<TraceLog*>(ctx);
	log->Add("suspend_gpu_s3");
	return log->gpuS3Quiesced;
}

static bool trace_pause_gpu(void* ctx)
{
	TraceLog* log = static_cast<TraceLog*>(ctx);
	log->Add("pause_gpu");
	return log->gpuPaused;
}

static void trace_disable_wifi(void* ctx)
{
	static_cast<TraceLog*>(ctx)->Add("disable_wifi");
}

static status_t trace_enter_s3(void* ctx, uint32 timeoutMs)
{
	TraceLog* log = static_cast<TraceLog*>(ctx);
	log->lastTimeoutMs = timeoutMs;
	log->Add("enter_s3");
	return log->s3Result;
}

static status_t trace_enter_s2idle(void* ctx, uint32 timeoutMs)
{
	TraceLog* log = static_cast<TraceLog*>(ctx);
	log->lastTimeoutMs = timeoutMs;
	log->Add("enter_s2idle");
	return log->s2idleResult;
}

static void trace_resume_gpu(void* ctx)
{
	static_cast<TraceLog*>(ctx)->Add("resume_gpu");
}

static void trace_restore_display(void* ctx)
{
	static_cast<TraceLog*>(ctx)->Add("restore_display");
}

static bool trace_show_progress(void* ctx)
{
	TraceLog* log = static_cast<TraceLog*>(ctx);
	log->Add("show_progress");
	return log->showProgressOk;
}

static void trace_update_progress(void* ctx, uint32 percent, const char*)
{
	TraceLog* log = static_cast<TraceLog*>(ctx);
	if (log->progressCount < 32)
		log->progress[log->progressCount++] = percent;
	log->Add("update_progress");
}

static void trace_restore_wifi(void* ctx)
{
	static_cast<TraceLog*>(ctx)->Add("restore_wifi");
}

static void trace_hide_progress(void* ctx)
{
	static_cast<TraceLog*>(ctx)->Add("hide_progress");
}


static SleepCoordinatorOps
make_ops(TraceLog* log)
{
	SleepCoordinatorOps ops;
	ops.context = log;
	ops.suspend_display = trace_suspend_display;
	ops.suspend_gpu_microvm_s3 = trace_suspend_gpu_s3;
	ops.pause_gpu_microvm = trace_pause_gpu;
	ops.disable_wifi = trace_disable_wifi;
	ops.enter_s3 = trace_enter_s3;
	ops.enter_s2idle = trace_enter_s2idle;
	ops.resume_gpu_microvm = trace_resume_gpu;
	ops.restore_display = trace_restore_display;
	ops.show_resume_progress = trace_show_progress;
	ops.update_resume_progress = trace_update_progress;
	ops.restore_wifi = trace_restore_wifi;
	ops.hide_resume_progress = trace_hide_progress;
	return ops;
}


static void
test_parse_sleep_mode()
{
	SleepMode out = kSleepModeAuto;
	CHECK(power_try_parse_sleep_mode("auto", &out) && out == kSleepModeAuto,
		"try auto");
	CHECK(power_try_parse_sleep_mode("S3", &out) && out == kSleepModeS3Only,
		"try S3");
	CHECK(power_try_parse_sleep_mode("s2idle", &out)
		&& out == kSleepModeS2Idle, "try s2idle");
	CHECK(!power_try_parse_sleep_mode("hibernate", &out), "reject unknown");
	CHECK(!power_try_parse_sleep_mode("", &out), "reject empty");
	CHECK(!power_try_parse_sleep_mode(NULL, &out), "reject NULL str");
	CHECK(!power_try_parse_sleep_mode("auto", NULL), "reject NULL out");

	CHECK(power_parse_sleep_mode("auto") == kSleepModeAuto, "auto");
	CHECK(power_parse_sleep_mode("AUTO") == kSleepModeAuto, "AUTO");
	CHECK(power_parse_sleep_mode("s3") == kSleepModeS3Only, "s3");
	CHECK(power_parse_sleep_mode("s2idle") == kSleepModeS2Idle, "s2idle");
	CHECK(power_parse_sleep_mode(NULL) == kSleepModeAuto, "NULL -> auto");
	CHECK(power_parse_sleep_mode("hibernate") == kSleepModeAuto,
		"unknown -> auto");

	CHECK(strcmp(power_sleep_mode_name(kSleepModeAuto), "auto") == 0,
		"name auto");
	CHECK(strcmp(power_sleep_mode_name(kSleepModeS3Only), "s3") == 0,
		"name s3");
	CHECK(strcmp(power_sleep_mode_name(kSleepModeS2Idle), "s2idle") == 0,
		"name s2idle");
}


static void
test_lid_kernel_sleep_gate()
{
	CHECK(power_can_lid_enter_kernel_sleep(true, true),
		"lid sleep allowed when kernel can wake without timeout");
	CHECK(!power_can_lid_enter_kernel_sleep(true, false),
		"lid sleep skipped when kernel lacks untimed wake source");
	CHECK(!power_can_lid_enter_kernel_sleep(false, true),
		"lid sleep skipped when disabled in settings");
	CHECK(!power_can_lid_enter_kernel_sleep(false, false),
		"lid sleep skipped when both false");
}


static void
test_should_fallback()
{
	CHECK(power_should_fallback_to_s2idle(kSleepModeAuto, B_NOT_SUPPORTED),
		"auto + B_NOT_SUPPORTED");
	CHECK(power_should_fallback_to_s2idle(kSleepModeAuto, B_ERROR),
		"auto + B_ERROR");
	CHECK(power_should_fallback_to_s2idle(kSleepModeAuto, B_TIMED_OUT),
		"auto + B_TIMED_OUT");
	CHECK(power_should_fallback_to_s2idle(kSleepModeAuto, B_BUSY),
		"auto + B_BUSY");
	CHECK(!power_should_fallback_to_s2idle(kSleepModeAuto, B_OK),
		"auto + B_OK");
	CHECK(!power_should_fallback_to_s2idle(kSleepModeAuto, B_BAD_VALUE),
		"auto + B_BAD_VALUE");
	CHECK(!power_should_fallback_to_s2idle(kSleepModeAuto, B_INTERRUPTED),
		"auto + B_INTERRUPTED");
	CHECK(!power_should_fallback_to_s2idle(kSleepModeS3Only, B_NOT_SUPPORTED),
		"s3 only never falls back");
	CHECK(!power_should_fallback_to_s2idle(kSleepModeS2Idle, B_NOT_SUPPORTED),
		"s2idle never falls back");
}


static void
test_s3_happy_path_order()
{
	TraceLog log;
	log.gpuPaused = false;
	SleepCoordinatorOps ops = make_ops(&log);
	SleepResult result = power_execute_sleep_sequence(kSleepModeAuto, 3000,
		&ops);

	CHECK(result.status == B_OK, "status B_OK");
	CHECK(result.used_s3, "used_s3 true");
	CHECK(!result.fallback_s2idle, "fallback_s2idle false");
	CHECK(result.progress_shown, "progress_shown true");
	CHECK(log.lastTimeoutMs == 3000, "timeout passed through");
	CHECK(!log.Has("enter_s2idle"), "enter_s2idle not called");
	CHECK(!log.Has("resume_gpu"), "resume_gpu not called when not paused");

	CHECK(log.IndexOf("suspend_display") < log.IndexOf("pause_gpu"),
		"display before gpu pause");
	CHECK(log.IndexOf("pause_gpu") < log.IndexOf("disable_wifi"),
		"gpu pause before wifi off");
	CHECK(log.IndexOf("disable_wifi") < log.IndexOf("enter_s3"),
		"wifi off before s3");
	CHECK(log.IndexOf("enter_s3") < log.IndexOf("restore_display"),
		"s3 before display on");
	CHECK(log.IndexOf("restore_display") < log.IndexOf("show_progress"),
		"display on before progress bar");
	CHECK(log.IndexOf("show_progress") < log.IndexOf("restore_wifi"),
		"progress bar before wifi restore");
	CHECK(log.IndexOf("restore_wifi") < log.IndexOf("hide_progress"),
		"wifi restore before hide progress");

	CHECK(log.progressCount >= 2, "multiple progress updates");
	for (int i = 1; i < log.progressCount; i++) {
		CHECK(log.progress[i] >= log.progress[i - 1],
			"progress updates monotonic");
	}
	CHECK(log.progress[log.progressCount - 1] == 100, "ends at 100%");
}


static void
test_auto_vfio_gpu_uses_s2idle()
{
	TraceLog log;
	log.gpuPaused = true;
	SleepCoordinatorOps ops = make_ops(&log);
	SleepResult result = power_execute_sleep_sequence(kSleepModeAuto, 5000,
		&ops);

	CHECK(result.status == B_OK, "vfio auto s2idle succeeds");
	CHECK(!result.used_s3, "used_s3 false with active vfio gpu");
	CHECK(result.fallback_s2idle, "fallback_s2idle true with active vfio gpu");
	CHECK(result.progress_shown, "progress_shown true");
	CHECK(!log.Has("enter_s3"), "enter_s3 skipped with active vfio gpu");
	CHECK(log.Has("enter_s2idle"), "enter_s2idle entered");
	CHECK(log.IndexOf("pause_gpu") < log.IndexOf("enter_s2idle"),
		"gpu paused before s2idle");
	CHECK(log.IndexOf("enter_s2idle") < log.IndexOf("resume_gpu"),
		"s2idle before gpu resume");
	CHECK(log.IndexOf("resume_gpu") < log.IndexOf("restore_display"),
		"gpu resumed before display on");
	CHECK(log.Has("hide_progress"), "progress hidden");
}


static void
test_auto_vfio_gpu_s3_quiesced_uses_s3()
{
	TraceLog log;
	log.gpuS3Quiesced = true;
	log.gpuPaused = true;
	SleepCoordinatorOps ops = make_ops(&log);
	SleepResult result = power_execute_sleep_sequence(kSleepModeAuto, 5000,
		&ops);

	CHECK(result.status == B_OK, "quiesced vfio auto s3 succeeds");
	CHECK(result.used_s3, "used_s3 true when guest i915 quiesced");
	CHECK(!result.fallback_s2idle, "no fallback when guest i915 quiesced");
	CHECK(log.Has("suspend_gpu_s3"), "suspend_gpu_s3 called");
	CHECK(!log.Has("pause_gpu"), "pause_gpu skipped when s3 quiesce succeeded");
	CHECK(log.Has("enter_s3"), "enter_s3 called");
	CHECK(!log.Has("enter_s2idle"), "enter_s2idle skipped");
	CHECK(log.IndexOf("suspend_gpu_s3") < log.IndexOf("enter_s3"),
		"guest s3 quiesce before host s3");
	CHECK(log.IndexOf("enter_s3") < log.IndexOf("resume_gpu"),
		"host s3 before guest resume");
	CHECK(log.IndexOf("resume_gpu") < log.IndexOf("restore_display"),
		"guest resume before display on");

	// When s3 quiesce fails, falls back cleanly to pause + s2idle.
	TraceLog fbLog;
	fbLog.gpuS3Quiesced = false;
	fbLog.gpuPaused = true;
	SleepCoordinatorOps fbOps = make_ops(&fbLog);
	SleepResult fbRes = power_execute_sleep_sequence(kSleepModeAuto, 5000,
		&fbOps);
	CHECK(fbRes.status == B_OK && !fbRes.used_s3 && fbRes.fallback_s2idle,
		"failed s3 quiesce falls back to s2idle");
	CHECK(fbLog.Has("suspend_gpu_s3") && fbLog.Has("pause_gpu")
		&& fbLog.Has("enter_s2idle") && fbLog.Has("resume_gpu"),
		"fallback sequence runs pause + s2idle + resume");
}


static void
test_auto_fallback_variants()
{
	TraceLog log;
	log.gpuPaused = false;
	log.s3Result = B_NOT_SUPPORTED;
	SleepCoordinatorOps ops = make_ops(&log);
	SleepResult result = power_execute_sleep_sequence(kSleepModeAuto, 5000,
		&ops);

	CHECK(result.status == B_OK, "fallback succeeds");
	CHECK(!result.used_s3, "used_s3 false");
	CHECK(result.fallback_s2idle, "fallback_s2idle true");
	CHECK(result.progress_shown, "progress_shown true");
	CHECK(log.IndexOf("enter_s3") < log.IndexOf("enter_s2idle"),
		"s3 tried before s2idle");

	// Non-fallback error must NOT fall back to s2idle.
	TraceLog noFbLog;
	noFbLog.gpuPaused = false;
	noFbLog.s3Result = B_BAD_VALUE;
	SleepCoordinatorOps noFbOps = make_ops(&noFbLog);
	SleepResult noFbRes = power_execute_sleep_sequence(kSleepModeAuto, 0,
		&noFbOps);
	CHECK(noFbRes.status == B_BAD_VALUE, "propagates B_BAD_VALUE");
	CHECK(!noFbRes.fallback_s2idle, "no fallback on B_BAD_VALUE");
	CHECK(!noFbLog.Has("enter_s2idle"), "s2idle skipped on B_BAD_VALUE");

	// Both S3 and s2idle failing still unwinds cleanly.
	TraceLog bothFailLog;
	bothFailLog.gpuPaused = false;
	bothFailLog.s3Result = B_NOT_SUPPORTED;
	bothFailLog.s2idleResult = B_TIMED_OUT;
	SleepCoordinatorOps bothFailOps = make_ops(&bothFailLog);
	SleepResult bothFailRes = power_execute_sleep_sequence(kSleepModeAuto,
		1000, &bothFailOps);
	CHECK(bothFailRes.status == B_TIMED_OUT, "propagates s2idle error");
	CHECK(bothFailRes.fallback_s2idle, "fallback flagged");
	CHECK(bothFailLog.Has("hide_progress"), "unwinds progress on failure");

	// B_BUSY from S3 (e.g., active NVMM VM) falls back cleanly in auto mode.
	TraceLog busyLog;
	busyLog.gpuPaused = false;
	busyLog.s3Result = B_BUSY;
	SleepCoordinatorOps busyOps = make_ops(&busyLog);
	SleepResult busyRes = power_execute_sleep_sequence(kSleepModeAuto, 1000,
		&busyOps);
	CHECK(busyRes.status == B_OK && busyRes.fallback_s2idle,
		"B_BUSY falls back to s2idle");

	// Missing enter_s3 hook in auto mode falls back cleanly.
	TraceLog nullS3Log;
	nullS3Log.gpuPaused = false;
	SleepCoordinatorOps nullS3Ops = make_ops(&nullS3Log);
	nullS3Ops.enter_s3 = NULL;
	SleepResult nullS3Res = power_execute_sleep_sequence(kSleepModeAuto, 1000,
		&nullS3Ops);
	CHECK(nullS3Res.status == B_OK && nullS3Res.fallback_s2idle,
		"NULL enter_s3 falls back");
}


static void
test_s3_only_failure_unwinds()
{
	TraceLog log;
	log.s3Result = B_NOT_SUPPORTED;
	SleepCoordinatorOps ops = make_ops(&log);
	SleepResult result = power_execute_sleep_sequence(kSleepModeS3Only, 0,
		&ops);

	CHECK(result.status == B_NOT_SUPPORTED, "propagates B_NOT_SUPPORTED");
	CHECK(!result.used_s3, "used_s3 false");
	CHECK(!result.fallback_s2idle, "no fallback");
	CHECK(!log.Has("enter_s2idle"), "enter_s2idle skipped");
	CHECK(log.Has("resume_gpu"), "gpu still resumed");
	CHECK(log.Has("restore_display"), "display still restored");
	CHECK(log.Has("restore_wifi"), "wifi still restored");
	CHECK(log.Has("hide_progress"), "progress still hidden");
}


static void
test_s2idle_direct_and_no_gpu_microvm()
{
	TraceLog log;
	log.gpuPaused = false;
	log.showProgressOk = false;
	SleepCoordinatorOps ops = make_ops(&log);
	SleepResult result = power_execute_sleep_sequence(kSleepModeS2Idle, 0,
		&ops);

	CHECK(result.status == B_OK, "s2idle ok");
	CHECK(!result.used_s3, "used_s3 false");
	CHECK(!result.fallback_s2idle, "not a fallback");
	CHECK(!result.progress_shown, "progress not shown");
	CHECK(!log.Has("enter_s3"), "s3 skipped");
	CHECK(log.Has("enter_s2idle"), "s2idle entered");
	CHECK(!log.Has("resume_gpu"), "gpu not resumed when not paused");
	CHECK(!log.Has("hide_progress"), "hide skipped when not shown");
	CHECK(log.Has("restore_display"), "display restored");
	CHECK(log.Has("restore_wifi"), "wifi restored");

	// Opt-in Wi-Fi teardown: NULL wifi hooks keep Wi-Fi associated cleanly.
	TraceLog keepWifiLog;
	SleepCoordinatorOps keepWifiOps = make_ops(&keepWifiLog);
	keepWifiOps.disable_wifi = NULL;
	keepWifiOps.restore_wifi = NULL;
	SleepResult keepWifiRes = power_execute_sleep_sequence(kSleepModeS2Idle, 0,
		&keepWifiOps);
	CHECK(keepWifiRes.status == B_OK, "keep-wifi s2idle ok");
	CHECK(keepWifiRes.progress_shown, "keep-wifi progress shown");
	CHECK(!keepWifiLog.Has("disable_wifi"), "wifi disable skipped");
	CHECK(!keepWifiLog.Has("restore_wifi"), "wifi restore skipped");
}


static void
test_null_ops_guard()
{
	SleepResult result = power_execute_sleep_sequence(kSleepModeAuto, 1000,
		NULL);
	CHECK(result.status == B_BAD_VALUE, "NULL ops returns B_BAD_VALUE");
}


static void
test_resume_bar_layout()
{
	ResumeProgressBarLayout std = power_compute_resume_bar_layout(1024, 768,
		50);
	CHECK(std.valid, "1024x768 valid");
	CHECK(std.window_width > 0 && std.window_width <= 1024,
		"std width bounds");
	CHECK(std.window_height > 0 && std.window_height <= 768,
		"std height bounds");
	CHECK(std.fill_width > 0 && std.fill_width < std.bar_width, "50% fill");
	CHECK(std.clamped_percent == 50, "50% unclamped");

	ResumeProgressBarLayout hidpi = power_compute_resume_bar_layout(2880, 1800,
		150);
	CHECK(hidpi.valid, "2880x1800 valid");
	CHECK(hidpi.clamped_percent == 100, "150 clamped to 100");
	CHECK(hidpi.fill_width == hidpi.bar_width, "full bar at 100%");
	CHECK(hidpi.window_x >= 0 && hidpi.window_x + hidpi.window_width <= 2880,
		"hidpi centered horizontally");
	CHECK(hidpi.window_y >= 0 && hidpi.window_y + hidpi.window_height <= 1800,
		"hidpi centered vertically");

	ResumeProgressBarLayout zero = power_compute_resume_bar_layout(1024, 768,
		0);
	CHECK(zero.valid && zero.fill_width == 0 && zero.clamped_percent == 0,
		"0% empty bar");

	ResumeProgressBarLayout bad = power_compute_resume_bar_layout(0, 0, 50);
	CHECK(!bad.valid, "zero screen invalid");

	ResumeProgressBarLayout tiny = power_compute_resume_bar_layout(160, 80,
		25);
	CHECK(tiny.valid, "tiny screen clamped cleanly");
	CHECK(tiny.window_width <= 160 && tiny.window_height <= 80,
		"tiny fits screen");
}


static void
test_parse_pid_buffer()
{
	int32 pid = 0;
	CHECK(power_parse_pid_buffer("166\n", &pid) && pid == 166, "166\\n");
	CHECK(power_parse_pid_buffer("  42  \t\r\n", &pid) && pid == 42,
		"whitespace around pid");
	CHECK(power_parse_pid_buffer("2147483647\n", &pid) && pid == INT32_MAX,
		"INT32_MAX accepted");
	CHECK(!power_parse_pid_buffer("2147483648\n", &pid),
		"INT32_MAX+1 rejected");
	CHECK(!power_parse_pid_buffer("+42\n", &pid), "reject leading +");
	CHECK(!power_parse_pid_buffer("0x10\n", &pid), "reject hex");
	CHECK(!power_parse_pid_buffer("1\n", &pid), "reject pid 1");
	CHECK(!power_parse_pid_buffer("0\n", &pid), "reject pid 0");
	CHECK(!power_parse_pid_buffer("-5\n", &pid), "reject negative");
	CHECK(!power_parse_pid_buffer("99999999999999999999\n", &pid),
		"reject overflow");
	CHECK(!power_parse_pid_buffer("123abc\n", &pid),
		"reject trailing garbage");
	CHECK(!power_parse_pid_buffer("", &pid), "reject empty");
	CHECK(!power_parse_pid_buffer(NULL, &pid), "reject NULL buffer");
	CHECK(!power_parse_pid_buffer("166\n", NULL), "reject NULL out");
}


int
main()
{
	test_parse_sleep_mode();
	test_lid_kernel_sleep_gate();
	test_should_fallback();
	test_s3_happy_path_order();
	test_auto_vfio_gpu_uses_s2idle();
	test_auto_vfio_gpu_s3_quiesced_uses_s3();
	test_auto_fallback_variants();
	test_s3_only_failure_unwinds();
	test_s2idle_direct_and_no_gpu_microvm();
	test_null_ops_guard();
	test_resume_bar_layout();
	test_parse_pid_buffer();

	if (sFailures != 0) {
		fprintf(stderr, "SleepPolicyTest: FAIL (%d failures)\n", sFailures);
		return 1;
	}
	printf("SleepPolicyTest: PASS (12/12 suites)\n");
	return 0;
}
