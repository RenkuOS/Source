/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef DISPLAY_POWER_STATE_H
#define DISPLAY_POWER_STATE_H


#ifndef __cplusplus
#	include <stdbool.h>
#endif
#include <stddef.h>


typedef struct {
	bool	suspended;
	bool	had_mode;
} display_power_state;


/*!	Both suspend and resume hooks must be present together so app_server
	never suspends a display that cannot be resumed.
*/
static inline bool
display_power_hooks_usable(bool hasSuspend, bool hasResume)
{
	return hasSuspend && hasResume;
}


/*!	Returns true if a suspend transition should invoke the accelerant's
	suspend hook (false if already suspended — idempotent).
*/
static inline bool
display_power_should_suspend(const display_power_state* state)
{
	return state != NULL && !state->suspended;
}


/*!	Records the result of the accelerant's suspend hook. */
static inline void
display_power_record_suspend(display_power_state* state, bool succeeded,
	bool hasActiveMode)
{
	if (state == NULL || !succeeded)
		return;

	state->suspended = true;
	state->had_mode = hasActiveMode;
}


/*!	Returns true if a resume transition should invoke the accelerant's
	resume hook (false if not currently suspended — idempotent).
*/
static inline bool
display_power_should_resume(const display_power_state* state)
{
	return state != NULL && state->suspended;
}


/*!	Records the result of the accelerant's resume hook and returns true if
	app_server should re-apply the saved display mode.
*/
static inline bool
display_power_record_resume(display_power_state* state, bool succeeded)
{
	if (state == NULL || !succeeded || !state->suspended)
		return false;

	bool restoreMode = state->had_mode;
	state->suspended = false;
	state->had_mode = false;
	return restoreMode;
}


#endif	// DISPLAY_POWER_STATE_H
