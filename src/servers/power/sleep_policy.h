/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SLEEP_POLICY_H
#define _SLEEP_POLICY_H


#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __HAIKU__
#include <Errors.h>
#include <SupportDefs.h>
#else
#ifndef B_OK
#define B_OK 0
#define B_ERROR (-2147483647 - 1)
#define B_BUSY (-2147483647 + 0x7000 + 14)
#define B_BAD_VALUE (-2147483647 + 0x7000 + 5)
#define B_NOT_SUPPORTED (-2147483647 + 0x7000 + 15)
#define B_TIMED_OUT (-2147483647 + 0x7000 + 9)
#define B_INTERRUPTED (-2147483647 + 0x7000 + 10)
typedef int32_t int32;
typedef uint32_t uint32;
typedef int32_t status_t;
#endif
#endif


enum SleepMode {
	kSleepModeAuto = 0,
	kSleepModeS3Only = 1,
	kSleepModeS2Idle = 2
};


struct SleepResult {
	status_t	status;
	bool		used_s3;
	bool		fallback_s2idle;
	bool		progress_shown;
};


struct SleepCoordinatorOps {
	void*		context;
	void		(*suspend_display)(void* context);
	bool		(*suspend_gpu_microvm_s3)(void* context);
	bool		(*pause_gpu_microvm)(void* context);
	void		(*disable_wifi)(void* context);
	status_t	(*enter_s3)(void* context, uint32 timeoutMs);
	status_t	(*enter_s2idle)(void* context, uint32 timeoutMs);
	void		(*resume_gpu_microvm)(void* context);
	void		(*restore_display)(void* context);
	bool		(*show_resume_progress)(void* context);
	void		(*update_resume_progress)(void* context, uint32 percent,
					const char* stage);
	void		(*restore_wifi)(void* context);
	void		(*hide_resume_progress)(void* context);
};


struct ResumeProgressBarLayout {
	bool	valid;
	int32	window_x;
	int32	window_y;
	int32	window_width;
	int32	window_height;
	int32	bar_x;
	int32	bar_y;
	int32	bar_width;
	int32	bar_height;
	int32	fill_width;
	uint32	clamped_percent;
};


static inline bool
power_str_eq_ci(const char* a, const char* b)
{
	if (a == NULL || b == NULL)
		return false;
	while (*a != '\0' && *b != '\0') {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return false;
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}


static inline bool
power_try_parse_sleep_mode(const char* mode, SleepMode* _out)
{
	if (mode == NULL || _out == NULL)
		return false;
	if (power_str_eq_ci(mode, "auto")) {
		*_out = kSleepModeAuto;
		return true;
	}
	if (power_str_eq_ci(mode, "s3")) {
		*_out = kSleepModeS3Only;
		return true;
	}
	if (power_str_eq_ci(mode, "s2idle")) {
		*_out = kSleepModeS2Idle;
		return true;
	}
	return false;
}


static inline SleepMode
power_parse_sleep_mode(const char* mode)
{
	SleepMode parsed = kSleepModeAuto;
	if (power_try_parse_sleep_mode(mode, &parsed))
		return parsed;
	return kSleepModeAuto;
}


static inline const char*
power_sleep_mode_name(SleepMode mode)
{
	switch (mode) {
		case kSleepModeS3Only:
			return "s3";
		case kSleepModeS2Idle:
			return "s2idle";
		case kSleepModeAuto:
		default:
			return "auto";
	}
}


static inline bool
power_can_lid_enter_kernel_sleep(bool sleepOnLidClose,
	bool kernelCanWakeWithoutTimeout)
{
	return sleepOnLidClose && kernelCanWakeWithoutTimeout;
}


static inline bool
power_should_fallback_to_s2idle(SleepMode mode, status_t s3Status)
{
	if (mode != kSleepModeAuto)
		return false;
	return s3Status == B_NOT_SUPPORTED || s3Status == B_ERROR
		|| s3Status == B_TIMED_OUT || s3Status == B_BUSY;
}


static inline SleepResult
power_execute_sleep_sequence(SleepMode mode, uint32 timeoutMs,
	const SleepCoordinatorOps* ops)
{
	SleepResult result;
	result.status = B_BAD_VALUE;
	result.used_s3 = false;
	result.fallback_s2idle = false;
	result.progress_shown = false;

	if (ops == NULL)
		return result;

	if (ops->suspend_display != NULL)
		ops->suspend_display(ops->context);

	bool gpuS3Quiesced = false;
	if (mode != kSleepModeS2Idle && ops->suspend_gpu_microvm_s3 != NULL)
		gpuS3Quiesced = ops->suspend_gpu_microvm_s3(ops->context);

	bool gpuPaused = false;
	if (!gpuS3Quiesced && ops->pause_gpu_microvm != NULL)
		gpuPaused = ops->pause_gpu_microvm(ops->context);

	if (ops->disable_wifi != NULL)
		ops->disable_wifi(ops->context);

	if (mode == kSleepModeS2Idle) {
		result.status = ops->enter_s2idle != NULL
			? ops->enter_s2idle(ops->context, timeoutMs) : B_NOT_SUPPORTED;
	} else if (mode == kSleepModeAuto && gpuPaused && !gpuS3Quiesced) {
		// Active VFIO GPU (gpu_microvm) retains display scanout through VT-d
		// while the guest i915 driver is still live; use s2idle safely.
		result.status = ops->enter_s2idle != NULL
			? ops->enter_s2idle(ops->context, timeoutMs) : B_NOT_SUPPORTED;
		result.fallback_s2idle = true;
	} else {
		status_t s3Status = ops->enter_s3 != NULL
			? ops->enter_s3(ops->context, timeoutMs) : B_NOT_SUPPORTED;
		if (s3Status == B_OK) {
			result.status = B_OK;
			result.used_s3 = true;
		} else if (power_should_fallback_to_s2idle(mode, s3Status)
			&& ops->enter_s2idle != NULL) {
			result.status = ops->enter_s2idle(ops->context, timeoutMs);
			result.fallback_s2idle = true;
		} else {
			result.status = s3Status;
		}
	}

	if ((gpuS3Quiesced || gpuPaused) && ops->resume_gpu_microvm != NULL)
		ops->resume_gpu_microvm(ops->context);

	if (ops->restore_display != NULL)
		ops->restore_display(ops->context);

	if (ops->show_resume_progress != NULL)
		result.progress_shown = ops->show_resume_progress(ops->context);

	if (result.progress_shown && ops->update_resume_progress != NULL)
		ops->update_resume_progress(ops->context, 35, "Restoring display");

	if (result.progress_shown && ops->update_resume_progress != NULL)
		ops->update_resume_progress(ops->context, 65, "Reconnecting network");

	if (ops->restore_wifi != NULL)
		ops->restore_wifi(ops->context);

	if (result.progress_shown && ops->update_resume_progress != NULL)
		ops->update_resume_progress(ops->context, 100, "Ready");

	if (result.progress_shown && ops->hide_resume_progress != NULL)
		ops->hide_resume_progress(ops->context);

	return result;
}


static inline ResumeProgressBarLayout
power_compute_resume_bar_layout(int32 screenWidth, int32 screenHeight,
	uint32 percent)
{
	ResumeProgressBarLayout layout;
	memset(&layout, 0, sizeof(layout));
	if (screenWidth <= 0 || screenHeight <= 0)
		return layout;

	uint32 clamped = percent > 100 ? 100 : percent;
	int32 winW = screenWidth >= 2000 ? 520 : 380;
	int32 winH = screenWidth >= 2000 ? 128 : 96;
	if (winW > screenWidth)
		winW = screenWidth;
	if (winH > screenHeight)
		winH = screenHeight;

	int32 padX = winW >= 320 ? 28 : 12;
	int32 barW = winW - padX * 2;
	if (barW < 1)
		barW = 1;
	int32 barH = screenWidth >= 2000 ? 10 : 8;
	if (barH > winH / 3)
		barH = winH / 3 > 0 ? winH / 3 : 1;

	layout.valid = true;
	layout.window_width = winW;
	layout.window_height = winH;
	layout.window_x = (screenWidth - winW) / 2;
	layout.window_y = (screenHeight - winH) / 2;
	layout.bar_x = padX;
	layout.bar_y = winH - (winH / 3);
	layout.bar_width = barW;
	layout.bar_height = barH;
	layout.fill_width = (int32)(((int64_t)barW * (int64_t)clamped) / 100);
	layout.clamped_percent = clamped;
	return layout;
}


static inline bool
power_parse_pid_buffer(const char* buffer, int32* _pid)
{
	if (buffer == NULL || _pid == NULL)
		return false;

	const char* p = buffer;
	while (*p != '\0' && isspace((unsigned char)*p))
		p++;
	if (*p == '\0' || !isdigit((unsigned char)*p))
		return false;

	errno = 0;
	char* end = NULL;
	unsigned long val = strtoul(p, &end, 10);
	if (errno != 0 || end == p || val <= 1 || val > (unsigned long)INT32_MAX)
		return false;

	while (*end != '\0' && isspace((unsigned char)*end))
		end++;
	if (*end != '\0')
		return false;

	*_pid = (int32)val;
	return true;
}


#endif	// _SLEEP_POLICY_H
