/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef LOCK_SESSION_POLICY_H
#define LOCK_SESSION_POLICY_H


#ifdef __HAIKU__
#include <Errors.h>
#include <OS.h>
#else
#include <limits.h>
#include <stdint.h>
#include <sys/types.h>
typedef int32_t team_id;
typedef int32_t status_t;
#define B_OK					0
#define B_PERMISSION_DENIED		(INT_MIN + 2)
#define B_BAD_VALUE				(INT_MIN + 5)
#define B_BUSY					(INT_MIN + 14)
#define B_NOT_ALLOWED			(INT_MIN + 15)
#endif


class LockSessionState {
public:
	LockSessionState()
		:
		fLocked(false),
		fOwnerTeam(-1)
	{
	}

	bool IsLocked() const
	{
		return fLocked;
	}

	team_id OwnerTeam() const
	{
		return fOwnerTeam;
	}

	status_t TryLock(team_id callerTeam, uid_t callerUid)
	{
		if (callerUid != 0)
			return B_PERMISSION_DENIED;
		if (callerTeam <= 0)
			return B_BAD_VALUE;
		if (fLocked)
			return (fOwnerTeam == callerTeam) ? B_OK : B_BUSY;

		fLocked = true;
		fOwnerTeam = callerTeam;
		return B_OK;
	}

	status_t TryUnlock(team_id callerTeam)
	{
		if (!fLocked)
			return B_NOT_ALLOWED;
		if (callerTeam != fOwnerTeam)
			return B_PERMISSION_DENIED;

		fLocked = false;
		fOwnerTeam = -1;
		return B_OK;
	}

	bool AllowsTeamInput(team_id team) const
	{
		if (!fLocked)
			return true;
		return team > 0 && team == fOwnerTeam;
	}

	bool AllowsWindowActivation(team_id team) const
	{
		return AllowsTeamInput(team);
	}

	bool AllowsWorkspaceSwitch() const
	{
		return !fLocked;
	}

	bool AllowsGlobalShortcut() const
	{
		return !fLocked;
	}

	bool HandleTeamExited(team_id team)
	{
		if (!fLocked || team != fOwnerTeam)
			return false;
		fLocked = false;
		fOwnerTeam = -1;
		return true;
	}

private:
	bool	fLocked;
	team_id	fOwnerTeam;
};


#endif	// LOCK_SESSION_POLICY_H
