/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef DISPLAY_POWER_STATE_H
#define DISPLAY_POWER_STATE_H


class DisplayPowerState {
public:
	DisplayPowerState()
		:
		fSuspended(false),
		fHadMode(false)
	{
	}

	/*!	Both suspend and resume hooks must be present together so app_server
		never suspends a display that cannot be resumed.
	*/
	static bool HooksUsable(bool hasSuspend, bool hasResume)
	{
		return hasSuspend && hasResume;
	}

	/*!	Returns true if a suspend transition should invoke the accelerant's
		suspend hook (false if already suspended — idempotent).
	*/
	bool ShouldSuspend() const
	{
		return !fSuspended;
	}

	/*!	Records the result of the accelerant's suspend hook. */
	void RecordSuspend(bool succeeded, bool hasActiveMode)
	{
		if (!succeeded)
			return;

		fSuspended = true;
		fHadMode = hasActiveMode;
	}

	/*!	Returns true if a resume transition should invoke the accelerant's
		resume hook (false if not currently suspended — idempotent).
	*/
	bool ShouldResume() const
	{
		return fSuspended;
	}

	/*!	Records the result of the accelerant's resume hook and returns true if
		app_server should re-apply the saved display mode.
	*/
	bool RecordResume(bool succeeded)
	{
		if (!succeeded || !fSuspended)
			return false;

		bool restoreMode = fHadMode;
		fSuspended = false;
		fHadMode = false;
		return restoreMode;
	}

	bool IsSuspended() const
	{
		return fSuspended;
	}

private:
	bool	fSuspended;
	bool	fHadMode;
};


#endif	// DISPLAY_POWER_STATE_H
